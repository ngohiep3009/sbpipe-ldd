#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/minmax.h>

#define NDEVS          2
#define SB_ATOMIC_MAX  64
#define SB_CAP_MAX     (1U << 20)

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "ring buffer size per device in bytes (64..1048576), default 4096");

struct sbpipe_dev {
	u8 *buf;
	size_t head;
	size_t count;
	unsigned int nreaders;
	unsigned int nwriters;
	struct mutex lock;
	wait_queue_head_t rq;
	wait_queue_head_t wq;
	struct cdev cdev;
};

static struct sbpipe_dev devs[NDEVS];
static dev_t base_dev;
static struct class *sb_class;

static dev_t sb_devt(int i)
{
	return MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
}

#ifdef SB_BUG_NOLOCK_WRITE
#define WLOCK(d)   (0)
#define WUNLOCK(d) do { } while (0)
#else
#define WLOCK(d)   mutex_lock_interruptible(&(d)->lock)
#define WUNLOCK(d) mutex_unlock(&(d)->lock)
#endif

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *d = container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	stream_open(inode, file);

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;
	file->private_data = d;
	if (file->f_mode & FMODE_READ)
		d->nreaders++;
	if (file->f_mode & FMODE_WRITE)
		d->nwriters++;
	mutex_unlock(&d->lock);
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *d = file->private_data;
	bool last_writer = false;

	mutex_lock(&d->lock);
	if (file->f_mode & FMODE_READ)
		d->nreaders--;
	if (file->f_mode & FMODE_WRITE) {
		d->nwriters--;
		last_writer = (d->nwriters == 0);
	}
	mutex_unlock(&d->lock);

	if (last_writer)
		wake_up_interruptible(&d->rq);
	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *ubuf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *d = file->private_data;
	size_t n, first;

	if (count == 0)
		return 0;

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;

	while (d->count == 0) {
		if (d->nwriters == 0) {
			mutex_unlock(&d->lock);
			return 0;
		}
		if (file->f_flags & O_NONBLOCK) {
			mutex_unlock(&d->lock);
			return -EAGAIN;
		}
#ifdef SB_BUG_SLEEP_LOCK
		if (wait_event_interruptible(d->rq,
				READ_ONCE(d->count) > 0 || READ_ONCE(d->nwriters) == 0)) {
			mutex_unlock(&d->lock);
			return -ERESTARTSYS;
		}
#else
		mutex_unlock(&d->lock);
		if (wait_event_interruptible(d->rq,
				READ_ONCE(d->count) > 0 || READ_ONCE(d->nwriters) == 0))
			return -ERESTARTSYS;
		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
#endif
	}

	n = min_t(size_t, count, d->count);
	first = min_t(size_t, n, capacity - d->head);
	if (copy_to_user(ubuf, d->buf + d->head, first) ||
	    (n > first && copy_to_user(ubuf + first, d->buf, n - first))) {
		mutex_unlock(&d->lock);
		return -EFAULT;
	}
	d->head = (d->head + n) % capacity;
	d->count -= n;
	mutex_unlock(&d->lock);

	wake_up_interruptible(&d->wq);
	return n;
}

static ssize_t sbpipe_write(struct file *file, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *d = file->private_data;
	size_t need, n, tail, first;

	if (count == 0)
		return 0;

	need = (count <= SB_ATOMIC_MAX) ? count : 1;

	if (WLOCK(d))
		return -ERESTARTSYS;

	while (capacity - d->count < need) {
		if (file->f_flags & O_NONBLOCK) {
			WUNLOCK(d);
			return -EAGAIN;
		}
		WUNLOCK(d);
		if (wait_event_interruptible(d->wq,
				capacity - READ_ONCE(d->count) >= need))
			return -ERESTARTSYS;
		if (WLOCK(d))
			return -ERESTARTSYS;
	}

	n = min_t(size_t, count, capacity - d->count);
	tail = (d->head + d->count) % capacity;
	first = min_t(size_t, n, capacity - tail);
	if (copy_from_user(d->buf + tail, ubuf, first) ||
	    (n > first && copy_from_user(d->buf, ubuf + first, n - first))) {
		WUNLOCK(d);
		return -EFAULT;
	}
	d->count += n;
	WUNLOCK(d);

	wake_up_interruptible(&d->rq);
	return n;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_dev *d = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &d->rq, wait);
	poll_wait(file, &d->wq, wait);

	mutex_lock(&d->lock);
	if (file->f_mode & FMODE_READ) {
		if (d->count > 0)
			mask |= EPOLLIN | EPOLLRDNORM;
		else if (d->nwriters == 0)
			mask |= EPOLLHUP;
	}
	if ((file->f_mode & FMODE_WRITE) && d->count < capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&d->lock);
	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
};

static void sb_free_bufs(void)
{
	int i;

	for (i = 0; i < NDEVS; i++) {
		kfree(devs[i].buf);
		devs[i].buf = NULL;
	}
}

static int __init sbpipe_init(void)
{
	struct device *dev;
	int ret, i;

	pr_info("init started (capacity=%u)\n", capacity);
	if (capacity < SB_ATOMIC_MAX || capacity > SB_CAP_MAX) {
		pr_err("capacity must be in [%u, %u]\n", SB_ATOMIC_MAX, SB_CAP_MAX);
		return -EINVAL;
	}

	for (i = 0; i < NDEVS; i++) {
		devs[i].buf = kzalloc(capacity, GFP_KERNEL);
		if (!devs[i].buf) {
			ret = -ENOMEM;
			goto err_bufs;
		}
		devs[i].head = 0;
		devs[i].count = 0;
		devs[i].nreaders = 0;
		devs[i].nwriters = 0;
		mutex_init(&devs[i].lock);
		init_waitqueue_head(&devs[i].rq);
		init_waitqueue_head(&devs[i].wq);
	}

	ret = alloc_chrdev_region(&base_dev, 0, NDEVS, "sbpipe");
	if (ret)
		goto err_bufs;

	sb_class = class_create("sbpipe");
	if (IS_ERR(sb_class)) {
		ret = PTR_ERR(sb_class);
		goto err_unregister;
	}

	for (i = 0; i < NDEVS; i++) {
		cdev_init(&devs[i].cdev, &sbpipe_fops);
		devs[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&devs[i].cdev, sb_devt(i), 1);
		if (ret)
			goto err_devices;
		dev = device_create(sb_class, NULL, sb_devt(i), NULL, "sbpipe%d", i);
		if (IS_ERR(dev)) {
			ret = PTR_ERR(dev);
			goto err_cdev;
		}
	}

	pr_info("loaded: major %u, minors %u..%u\n", MAJOR(base_dev),
		MINOR(base_dev), MINOR(base_dev) + NDEVS - 1);
	return 0;

err_cdev:
	cdev_del(&devs[i].cdev);
err_devices:
	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
	}
	class_destroy(sb_class);
err_unregister:
	unregister_chrdev_region(base_dev, NDEVS);
err_bufs:
	sb_free_bufs();
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i = NDEVS;

	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
	}
	class_destroy(sb_class);
	unregister_chrdev_region(base_dev, NDEVS);
	sb_free_bufs();
	pr_info("unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("sbpipe: multi-process pipe-like character device");
