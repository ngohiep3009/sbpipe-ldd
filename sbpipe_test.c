#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond, ...) do { if (!(cond)) { \
	printf("    FAIL (line %d): ", __LINE__); printf(__VA_ARGS__); printf("\n"); \
	return 1; } } while (0)
#define INFO(...) do { printf("    "); printf(__VA_ARGS__); printf("\n"); } while (0)

static int dopen(int idx, int flags)
{
	char p[64];

	snprintf(p, sizeof p, "/dev/sbpipe%d", idx);
	return open(p, flags);
}

static unsigned get_capacity(void)
{
	unsigned c = 0;
	FILE *f = fopen("/sys/module/sbpipe/parameters/capacity", "r");

	if (f) {
		if (fscanf(f, "%u", &c) != 1)
			c = 0;
		fclose(f);
	}
	return c;
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void msleep(int ms) { usleep((useconds_t)ms * 1000); }

static int setnb(int fd, int on)
{
	int fl = fcntl(fd, F_GETFL);

	if (fl < 0)
		return -1;
	fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
	return fcntl(fd, F_SETFL, fl);
}

static uint8_t pat(uint64_t i) { return (uint8_t)(i * 7 + 3); }

static void fillpat(uint8_t *b, uint64_t start, size_t n)
{
	for (size_t i = 0; i < n; i++)
		b[i] = pat(start + i);
}

static int fill(int wfd, uint64_t from, size_t n)
{
	uint8_t b[256];
	size_t done = 0;

	while (done < n) {
		size_t k = n - done;
		ssize_t r;

		if (k > sizeof b)
			k = sizeof b;
		fillpat(b, from + done, k);
		r = write(wfd, b, k);
		if (r <= 0)
			return -1;
		done += (size_t)r;
	}
	return 0;
}

static ssize_t drain_verify(int rfd, uint64_t from)
{
	uint8_t b[300];
	size_t tot = 0;

	for (;;) {
		ssize_t r = read(rfd, b, sizeof b);

		if (r < 0) {
			if (errno == EAGAIN)
				break;
			return -1;
		}
		if (r == 0)
			break;
		for (ssize_t i = 0; i < r; i++)
			if (b[i] != pat(from + tot + i))
				return -2;
		tot += (size_t)r;
	}
	return (ssize_t)tot;
}

static int pollev(int fd, short ev, int ms)
{
	struct pollfd p = { .fd = fd, .events = ev };
	int rc = poll(&p, 1, ms);

	if (rc < 0)
		return -1;
	return rc ? p.revents : 0;
}

struct dly {
	int fd;
	int ms;
	size_t len;
	const void *data;
	pthread_t target;
};

static void *th_write(void *a)
{
	struct dly *d = a;
	ssize_t r;

	msleep(d->ms);
	r = write(d->fd, d->data, d->len);
	(void)r;
	return NULL;
}

static void *th_read(void *a)
{
	struct dly *d = a;
	uint8_t b[512];
	ssize_t r;

	msleep(d->ms);
	r = read(d->fd, b, d->len > sizeof b ? sizeof b : d->len);
	(void)r;
	return NULL;
}

static void *th_close(void *a)
{
	struct dly *d = a;

	msleep(d->ms);
	close(d->fd);
	return NULL;
}

static void *th_kill(void *a)
{
	struct dly *d = a;

	msleep(d->ms);
	pthread_kill(d->target, SIGUSR1);
	return NULL;
}

static volatile sig_atomic_t g_sig;
static void on_usr1(int s) { (void)s; g_sig = 1; }

static int install_usr1(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_usr1;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	return sigaction(SIGUSR1, &sa, NULL);
}

static int tc01(void)
{
	struct stat s0, s1;
	char line[256];
	bool found = false;
	FILE *f;

	CHECK(stat("/dev/sbpipe0", &s0) == 0, "stat sbpipe0: %s", strerror(errno));
	CHECK(stat("/dev/sbpipe1", &s1) == 0, "stat sbpipe1: %s", strerror(errno));
	CHECK(S_ISCHR(s0.st_mode) && S_ISCHR(s1.st_mode), "not char devices");
	CHECK(major(s0.st_rdev) == major(s1.st_rdev), "different majors");
	CHECK(minor(s0.st_rdev) != minor(s1.st_rdev), "same minor");
	INFO("sbpipe0=%u:%u sbpipe1=%u:%u", major(s0.st_rdev), minor(s0.st_rdev),
	     major(s1.st_rdev), minor(s1.st_rdev));
	CHECK(access("/sys/class/sbpipe/sbpipe0", F_OK) == 0 &&
	      access("/sys/class/sbpipe/sbpipe1", F_OK) == 0, "missing /sys/class/sbpipe/*");
	f = fopen("/proc/devices", "r");
	CHECK(f != NULL, "cannot open /proc/devices");
	while (fgets(line, sizeof line, f))
		if (strstr(line, " sbpipe"))
			found = true;
	fclose(f);
	CHECK(found, "sbpipe not listed in /proc/devices");
	CHECK(access("/dev/sbpipe2", F_OK) != 0, "unexpected third device");
	return 0;
}

static int tc02(void)
{
	char c = 'x';
	int fd = dopen(0, O_RDWR);

	CHECK(fd >= 0, "open: %s", strerror(errno));
	CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE, "SEEK_SET errno=%d", errno);
	CHECK(lseek(fd, 0, SEEK_CUR) == -1 && errno == ESPIPE, "SEEK_CUR errno=%d", errno);
	CHECK(lseek(fd, 0, SEEK_END) == -1 && errno == ESPIPE, "SEEK_END errno=%d", errno);
	CHECK(pread(fd, &c, 1, 0) == -1 && errno == ESPIPE, "pread errno=%d", errno);
	CHECK(pwrite(fd, &c, 1, 0) == -1 && errno == ESPIPE, "pwrite errno=%d", errno);
	return 0;
}

static int tc03(void)
{
	uint8_t b[128];
	ssize_t n;
	int w = dopen(0, O_WRONLY), r = dopen(0, O_RDONLY | O_NONBLOCK);

	CHECK(w >= 0 && r >= 0, "open: %s", strerror(errno));
	CHECK(write(w, "hello world", 11) == 11, "write");
	n = read(r, b, 5);
	CHECK(n == 5 && !memcmp(b, "hello", 5), "first read n=%zd", n);
	n = read(r, b, 100);
	CHECK(n == 6 && !memcmp(b, " world", 6), "second read n=%zd (want 6)", n);
	n = read(r, b, 10);
	CHECK(n < 0 && errno == EAGAIN, "bytes were not removed: n=%zd", n);
	CHECK(write(w, "ab", 2) == 2, "write2");
	n = read(r, b, 1);
	CHECK(n == 1 && b[0] == 'a', "partial read");
	n = read(r, b, 1);
	CHECK(n == 1 && b[0] == 'b', "no duplicate / order");
	return 0;
}

static int tc04(void)
{
	uint8_t b[16];
	pthread_t t;
	struct dly d = { 0 };
	int w = dopen(0, O_WRONLY), r = dopen(0, O_RDONLY);
	double t0, dt;
	ssize_t n;

	CHECK(w >= 0 && r >= 0, "open: %s", strerror(errno));
	d.fd = w; d.ms = 300; d.len = 1; d.data = "X";
	pthread_create(&t, NULL, th_write, &d);
	t0 = now_ms();
	n = read(r, b, sizeof b);
	dt = now_ms() - t0;
	pthread_join(t, NULL);
	INFO("read returned %zd after %.0f ms", n, dt);
	CHECK(n == 1 && b[0] == 'X', "wrong data n=%zd", n);
	CHECK(dt >= 200 && dt < 3000, "did not sleep until data arrived (dt=%.0f)", dt);
	return 0;
}

static int tc05(void)
{
	uint8_t b[16];
	pthread_t t;
	struct dly d = { 0 };
	ssize_t n;
	double t0, dt;
	int r, w;

	r = dopen(0, O_RDONLY);
	CHECK(r >= 0, "open: %s", strerror(errno));
	n = read(r, b, sizeof b);
	CHECK(n == 0, "(a) want 0 got %zd", n);
	close(r);

	w = dopen(0, O_WRONLY);
	r = dopen(0, O_RDONLY);
	CHECK(w >= 0 && r >= 0, "open");
	CHECK(write(w, "abc", 3) == 3, "write");
	close(w);
	n = read(r, b, 2);
	CHECK(n == 2, "(b) first read %zd", n);
	n = read(r, b, 10);
	CHECK(n == 1 && b[0] == 'c', "(b) second read %zd", n);
	n = read(r, b, 10);
	CHECK(n == 0, "(b) EOF expected, got %zd", n);
	n = read(r, b, 10);
	CHECK(n == 0, "(b) EOF must repeat, got %zd", n);
	close(r);

	w = dopen(0, O_WRONLY);
	r = dopen(0, O_RDONLY);
	CHECK(w >= 0 && r >= 0, "open");
	d.fd = w; d.ms = 300;
	pthread_create(&t, NULL, th_close, &d);
	t0 = now_ms();
	n = read(r, b, sizeof b);
	dt = now_ms() - t0;
	pthread_join(t, NULL);
	INFO("(c) read returned %zd after %.0f ms", n, dt);
	CHECK(n == 0 && dt >= 200 && dt < 3000, "(c) reader not woken at last close");
	return 0;
}

static int tc06(void)
{
	unsigned cap = get_capacity();
	uint8_t b[512];
	ssize_t n;
	int w, r;

	CHECK(cap >= 256, "need capacity >= 256 (got %u)", cap);
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	r = dopen(0, O_RDONLY | O_NONBLOCK);
	CHECK(w >= 0 && r >= 0, "open: %s", strerror(errno));

	fillpat(b, 0, 100);
	n = write(w, b, 100);
	CHECK(n == 100, "write(100) on empty returned %zd", n);
	CHECK(drain_verify(r, 0) == 100, "read back of 100 bytes");

	CHECK(fill(w, 0, cap - 10) == 0, "fill");
	fillpat(b, cap - 10, 100);
	n = write(w, b, 100);
	CHECK(n == 10, "write(100) with 10 free returned %zd (want 10)", n);
	n = write(w, b, 100);
	CHECK(n < 0 && errno == EAGAIN, "write on full: n=%zd errno=%d", n, errno);
	CHECK(drain_verify(r, 0) == (ssize_t)cap, "stream content/length mismatch");
	return 0;
}

static int tc07(void)
{
	unsigned cap = get_capacity();
	uint8_t b[128];
	pthread_t t;
	struct dly d = { 0 };
	double t0, dt;
	ssize_t n;
	int w, r;

	CHECK(cap >= 128, "need capacity >= 128");
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	r = dopen(0, O_RDONLY | O_NONBLOCK);
	CHECK(w >= 0 && r >= 0, "open");
	CHECK(fill(w, 0, cap) == 0, "fill to full");
	setnb(w, 0);
	fillpat(b, cap, sizeof b);

	d.fd = r; d.ms = 300; d.len = 10;
	pthread_create(&t, NULL, th_read, &d);
	t0 = now_ms();
	n = write(w, b, 10);
	dt = now_ms() - t0;
	pthread_join(t, NULL);
	INFO("(a) write(10) returned %zd after %.0f ms", n, dt);
	CHECK(n == 10 && dt >= 200 && dt < 3000, "(a) writer did not sleep/wake properly");

	pthread_create(&t, NULL, th_read, &d);
	t0 = now_ms();
	n = write(w, b, 100);
	dt = now_ms() - t0;
	pthread_join(t, NULL);
	INFO("(b) write(100) returned %zd after %.0f ms", n, dt);
	CHECK(n == 10 && dt >= 200 && dt < 3000, "(b) want 10 after sleeping");
	return 0;
}

struct dly2 { int fd; int ms1, ms2; size_t len; };

static void *th_read2(void *a)
{
	struct dly2 *d = a;
	uint8_t b[64];
	ssize_t r;

	msleep(d->ms1);
	r = read(d->fd, b, d->len);
	msleep(d->ms2 - d->ms1);
	r = read(d->fd, b, d->len);
	(void)r;
	return NULL;
}

static int tc08(void)
{
	unsigned cap = get_capacity();
	uint8_t b64[64], b30[30];
	struct dly2 d;
	pthread_t t;
	double t0, dt;
	ssize_t n;
	int w, r;

	CHECK(cap >= 128, "need capacity >= 128");
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	r = dopen(0, O_RDONLY | O_NONBLOCK);
	CHECK(w >= 0 && r >= 0, "open");

	CHECK(fill(w, 0, cap - 30) == 0, "fill");
	fillpat(b64, cap - 30, 64);
	n = write(w, b64, 64);
	CHECK(n < 0 && errno == EAGAIN, "write(64) with 30 free: n=%zd errno=%d", n, errno);
	fillpat(b30, cap - 30, 30);
	n = write(w, b30, 30);
	CHECK(n == 30, "30 bytes must still fit (a partial store happened?) n=%zd", n);
	CHECK(drain_verify(r, 0) == (ssize_t)cap, "content mismatch after (a)");

	CHECK(fill(w, 0, cap - 30) == 0, "fill 2");
	setnb(w, 0);
	d.fd = r; d.ms1 = 200; d.ms2 = 500; d.len = 17;
	pthread_create(&t, NULL, th_read2, &d);
	fillpat(b64, cap - 30, 64);
	t0 = now_ms();
	n = write(w, b64, 64);
	dt = now_ms() - t0;
	pthread_join(t, NULL);
	INFO("(b) write(64) returned %zd after %.0f ms", n, dt);
	CHECK(n == 64, "write(64) returned %zd", n);
	CHECK(dt >= 450, "write completed before 64 bytes were free (dt=%.0f)", dt);
	CHECK(drain_verify(r, 34) == (ssize_t)cap, "content mismatch after (b)");
	return 0;
}

#define T9_NW 4
struct t9w { int fd, id; double end; uint64_t recs, bytes; int err; };
struct t9r { int fd; uint64_t recs[T9_NW], viol, bytes; };

static void *t9_writer(void *a)
{
	struct t9w *w = a;
	uint8_t b[64];
	unsigned seed = (unsigned)w->id * 7919u + 1;
	uint64_t it = 0;

	for (;;) {
		size_t L;
		ssize_t n;

		if ((it++ & 63) == 0 && now_ms() >= w->end)
			break;
		L = 2 + (size_t)(rand_r(&seed) % 63);
		b[0] = (uint8_t)L;
		memset(b + 1, 100 + w->id, L - 1);
		n = write(w->fd, b, L);
		if (n != (ssize_t)L) {
			w->err++;
			break;
		}
		w->recs++;
		w->bytes += L;
	}
	close(w->fd);
	return NULL;
}

static void *t9_reader(void *a)
{
	struct t9r *r = a;
	uint8_t b[200];
	unsigned seed = 12345;
	int remaining = 0, cur = -1;

	for (;;) {
		size_t want = 1 + (size_t)(rand_r(&seed) % 200);
		ssize_t n = read(r->fd, b, want);

		if (n == 0)
			break;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			r->viol++;
			break;
		}
		r->bytes += (uint64_t)n;
		for (ssize_t i = 0; i < n; i++) {
			uint8_t c = b[i];

			if (remaining == 0) {
				if (c < 2 || c > 64) { r->viol++; continue; }
				remaining = c - 1;
				cur = -1;
			} else {
				if (c < 100 || c >= 100 + T9_NW) { r->viol++; remaining = 0; continue; }
				if (cur < 0)
					cur = c - 100;
				else if (c != 100 + cur) { r->viol++; remaining = 0; continue; }
				if (--remaining == 0)
					r->recs[cur]++;
			}
		}
	}
	return NULL;
}

static int tc09(void)
{
	const char *s = getenv("TC09_SECS");
	int secs = s ? atoi(s) : 10;
	struct t9w w[T9_NW];
	struct t9r r;
	pthread_t tw[T9_NW], tr;
	uint64_t total_w = 0;
	int rfd, i;

	memset(&r, 0, sizeof r);
	memset(w, 0, sizeof w);
	for (i = 0; i < T9_NW; i++) {
		w[i].fd = dopen(0, O_WRONLY);
		w[i].id = i;
		w[i].end = now_ms() + secs * 1000.0;
		CHECK(w[i].fd >= 0, "open writer: %s", strerror(errno));
	}
	rfd = dopen(0, O_RDONLY);
	CHECK(rfd >= 0, "open reader");
	r.fd = rfd;
	pthread_create(&tr, NULL, t9_reader, &r);
	for (i = 0; i < T9_NW; i++)
		pthread_create(&tw[i], NULL, t9_writer, &w[i]);
	for (i = 0; i < T9_NW; i++)
		pthread_join(tw[i], NULL);
	pthread_join(tr, NULL);

	for (i = 0; i < T9_NW; i++) {
		INFO("writer %d: %llu records, reader saw %llu", i,
		     (unsigned long long)w[i].recs, (unsigned long long)r.recs[i]);
		CHECK(w[i].err == 0, "writer %d: short/failed write", i);
		CHECK(w[i].recs == r.recs[i], "writer %d: record count mismatch (lost/mixed)", i);
		total_w += w[i].bytes;
	}
	INFO("violations=%llu bytes written=%llu read=%llu", (unsigned long long)r.viol,
	     (unsigned long long)total_w, (unsigned long long)r.bytes);
	CHECK(r.viol == 0, "%llu interleaving violations", (unsigned long long)r.viol);
	CHECK(total_w == r.bytes, "bytes written != bytes read");
	return 0;
}

static int tc10(void)
{
	uint8_t b[16];
	ssize_t n;
	int w = dopen(0, O_WRONLY), r = dopen(0, O_RDONLY | O_NONBLOCK);

	CHECK(w >= 0 && r >= 0, "open");
	n = read(r, b, sizeof b);
	CHECK(n < 0 && errno == EAGAIN, "want EAGAIN, n=%zd errno=%d", n, errno);
	close(w);
	n = read(r, b, sizeof b);
	CHECK(n == 0, "no writer left: want 0 (EOF), got %zd errno=%d", n, errno);
	return 0;
}

static int tc11(void)
{
	unsigned cap = get_capacity();
	uint8_t b[128], c;
	ssize_t n;
	int w, r;

	CHECK(cap >= 128, "need capacity >= 128");
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	r = dopen(0, O_RDONLY | O_NONBLOCK);
	CHECK(w >= 0 && r >= 0, "open");
	CHECK(fill(w, 0, cap) == 0, "fill");
	memset(b, 'z', sizeof b);
	n = write(w, b, 100);
	CHECK(n < 0 && errno == EAGAIN, "full, write(100): n=%zd errno=%d", n, errno);
	n = write(w, b, 10);
	CHECK(n < 0 && errno == EAGAIN, "full, write(10): n=%zd errno=%d", n, errno);
	n = write(w, b, 64);
	CHECK(n < 0 && errno == EAGAIN, "full, write(64): n=%zd errno=%d", n, errno);
	CHECK(read(r, &c, 1) == 1, "read 1");
	n = write(w, b, 10);
	CHECK(n < 0 && errno == EAGAIN, "1 free, write(10) must be EAGAIN (atomic): n=%zd", n);
	n = write(w, b, 100);
	CHECK(n == 1, "1 free, write(100) must store 1: n=%zd", n);
	return 0;
}

static int tc12(void)
{
	uint8_t b[16];
	pthread_t t;
	struct dly d = { 0 };
	double t0, dt;
	ssize_t n;
	int w, r;

	CHECK(install_usr1() == 0, "sigaction");
	w = dopen(0, O_WRONLY);
	r = dopen(0, O_RDONLY);
	CHECK(w >= 0 && r >= 0, "open");
	d.target = pthread_self(); d.ms = 300;
	g_sig = 0;
	pthread_create(&t, NULL, th_kill, &d);
	t0 = now_ms();
	n = read(r, b, sizeof b);
	dt = now_ms() - t0;
	pthread_join(t, NULL);
	INFO("read returned %zd errno=%d (%s) after %.0f ms", n, errno, strerror(errno), dt);

	CHECK(n < 0 && errno == EINTR && g_sig == 1, "want EINTR (from -ERESTARTSYS)");
	CHECK(dt >= 200 && dt < 3000, "dt=%.0f", dt);

	CHECK(write(w, "ok", 2) == 2, "device unusable after signal (lock leaked?)");
	n = read(r, b, 2);
	CHECK(n == 2 && !memcmp(b, "ok", 2), "readback after signal");
	return 0;
}

static int tc13(void)
{
	unsigned cap = get_capacity();
	uint8_t b[16] = { 0 };
	pthread_t t;
	struct dly d = { 0 };
	double t0, dt;
	ssize_t n;
	int w, r;

	CHECK(cap >= 128, "need capacity >= 128");
	CHECK(install_usr1() == 0, "sigaction");
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	r = dopen(0, O_RDONLY | O_NONBLOCK);
	CHECK(w >= 0 && r >= 0, "open");
	CHECK(fill(w, 0, cap) == 0, "fill");
	setnb(w, 0);
	d.target = pthread_self(); d.ms = 300;
	g_sig = 0;
	pthread_create(&t, NULL, th_kill, &d);
	t0 = now_ms();
	n = write(w, b, 10);
	dt = now_ms() - t0;
	pthread_join(t, NULL);
	INFO("write returned %zd errno=%d after %.0f ms", n, errno, dt);
	CHECK(n < 0 && errno == EINTR && g_sig == 1, "want EINTR (from -ERESTARTSYS)");
	CHECK(dt >= 200 && dt < 3000, "dt=%.0f", dt);
	CHECK(drain_verify(r, 0) == (ssize_t)cap, "buffer changed by interrupted write");
	return 0;
}

static int tc14(void)
{
	void *volatile badptr = (void *)1;
	uint8_t b[16];
	uint8_t *none, *base, *edge;
	ssize_t n;
	int w = dopen(0, O_WRONLY | O_NONBLOCK), r = dopen(0, O_RDONLY | O_NONBLOCK);

	CHECK(w >= 0 && r >= 0, "open");
	none = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	base = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(none != MAP_FAILED && base != MAP_FAILED, "mmap");
	CHECK(mprotect(base + 4096, 4096, PROT_NONE) == 0, "mprotect");
	edge = base + 4096 - 4;

	CHECK(write(w, "0123456789", 10) == 10, "write");
	n = read(r, none, 10);
	CHECK(n < 0 && errno == EFAULT, "PROT_NONE page: n=%zd errno=%d", n, errno);
	n = read(r, badptr, 10);
	CHECK(n < 0 && errno == EFAULT, "pointer 1: n=%zd errno=%d", n, errno);
	n = read(r, edge, 10);
	CHECK(n < 0 && errno == EFAULT, "straddling page: n=%zd errno=%d", n, errno);
	n = read(r, b, 10);
	CHECK(n == 10 && !memcmp(b, "0123456789", 10), "buffer changed by failed read (n=%zd)", n);
	return 0;
}

static int tc15(void)
{
	void *volatile badptr = (void *)1;
	uint8_t b[16];
	uint8_t *none, *base, *edge;
	ssize_t n;
	int w = dopen(0, O_WRONLY | O_NONBLOCK), r = dopen(0, O_RDONLY | O_NONBLOCK);

	CHECK(w >= 0 && r >= 0, "open");
	none = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	base = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(none != MAP_FAILED && base != MAP_FAILED, "mmap");
	CHECK(mprotect(base + 4096, 4096, PROT_NONE) == 0, "mprotect");
	edge = base + 4096 - 4;

	n = write(w, none, 64);
	CHECK(n < 0 && errno == EFAULT, "PROT_NONE, 64: n=%zd errno=%d", n, errno);
	n = write(w, badptr, 10);
	CHECK(n < 0 && errno == EFAULT, "pointer 1: n=%zd errno=%d", n, errno);
	n = write(w, edge, 30);
	CHECK(n < 0 && errno == EFAULT, "straddling, 30: n=%zd errno=%d", n, errno);
	n = write(w, edge, 100);
	CHECK(n < 0 && errno == EFAULT, "straddling, 100: n=%zd errno=%d", n, errno);
	n = read(r, b, sizeof b);
	CHECK(n < 0 && errno == EAGAIN, "failed writes left data in buffer: n=%zd", n);

	CHECK(write(w, "AB", 2) == 2, "write AB");
	n = write(w, none, 64);
	CHECK(n < 0 && errno == EFAULT, "bad write with data present");
	n = read(r, b, sizeof b);
	CHECK(n == 2 && !memcmp(b, "AB", 2), "buffer changed (n=%zd)", n);
	return 0;
}

static int tc16(void)
{
	unsigned cap = get_capacity();
	uint8_t c;
	int w, r, ev;

	CHECK(cap >= 64, "capacity");
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	r = dopen(0, O_RDONLY | O_NONBLOCK);
	CHECK(w >= 0 && r >= 0, "open");

	CHECK(pollev(r, POLLIN, 100) == 0, "empty buffer: POLLIN must not be set");
	ev = pollev(w, POLLOUT, 100);
	CHECK(ev > 0 && (ev & POLLOUT), "empty buffer: POLLOUT expected");
	CHECK(write(w, "x", 1) == 1, "write");
	ev = pollev(r, POLLIN, 100);
	CHECK(ev > 0 && (ev & POLLIN), "has data: POLLIN expected");
	CHECK(read(r, &c, 1) == 1, "read");

	CHECK(fill(w, 0, cap) == 0, "fill");
	CHECK(pollev(w, POLLOUT, 100) == 0, "full buffer: POLLOUT must not be set");
	ev = pollev(r, POLLIN, 100);
	CHECK(ev > 0 && (ev & POLLIN), "full buffer: POLLIN expected");
	CHECK(read(r, &c, 1) == 1, "read 1");
	ev = pollev(w, POLLOUT, 100);
	CHECK(ev > 0 && (ev & POLLOUT), "1 byte free: POLLOUT expected");

	CHECK(drain_verify(r, 1) == (ssize_t)cap - 1, "drain");
	close(w);
	ev = pollev(r, POLLIN, 100);
	CHECK(ev > 0 && (ev & POLLHUP) && !(ev & POLLIN), "empty + no writer: POLLHUP only (ev=0x%x)", ev);
	return 0;
}

static int tc17(void)
{
	unsigned cap = get_capacity();
	pthread_t t;
	struct dly d = { 0 };
	double t0, dt;
	int w, r, ev;
	uint8_t c;

	CHECK(cap >= 128, "capacity");
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	r = dopen(0, O_RDONLY | O_NONBLOCK);
	CHECK(w >= 0 && r >= 0, "open");

	d.fd = w; d.ms = 300; d.len = 1; d.data = "X";
	pthread_create(&t, NULL, th_write, &d);
	t0 = now_ms(); ev = pollev(r, POLLIN, 5000); dt = now_ms() - t0;
	pthread_join(t, NULL);
	INFO("(a) poll returned 0x%x after %.0f ms", ev, dt);
	CHECK((ev & POLLIN) && dt >= 200 && dt < 3000, "(a) POLLIN wakeup");
	CHECK(read(r, &c, 1) == 1, "read");

	CHECK(fill(w, 0, cap) == 0, "fill");
	d.fd = r; d.ms = 300; d.len = 10;
	pthread_create(&t, NULL, th_read, &d);
	t0 = now_ms(); ev = pollev(w, POLLOUT, 5000); dt = now_ms() - t0;
	pthread_join(t, NULL);
	INFO("(b) poll returned 0x%x after %.0f ms", ev, dt);
	CHECK((ev & POLLOUT) && dt >= 200 && dt < 3000, "(b) POLLOUT wakeup");

	CHECK(drain_verify(r, 10) >= 0, "drain");
	d.fd = w; d.ms = 300;
	pthread_create(&t, NULL, th_close, &d);
	t0 = now_ms(); ev = pollev(r, POLLIN, 5000); dt = now_ms() - t0;
	pthread_join(t, NULL);
	INFO("(c) poll returned 0x%x after %.0f ms", ev, dt);
	CHECK((ev & POLLHUP) && dt >= 200 && dt < 3000, "(c) POLLHUP wakeup");
	return 0;
}

static int tc18(void)
{
	unsigned cap = get_capacity();
	uint8_t b[8];
	ssize_t n;
	int w0, r0, w1, r1;

	CHECK(cap >= 64, "capacity");
	w0 = dopen(0, O_WRONLY | O_NONBLOCK); r0 = dopen(0, O_RDONLY | O_NONBLOCK);
	w1 = dopen(1, O_WRONLY | O_NONBLOCK); r1 = dopen(1, O_RDONLY | O_NONBLOCK);
	CHECK(w0 >= 0 && r0 >= 0 && w1 >= 0 && r1 >= 0, "open");

	CHECK(fill(w0, 0, cap) == 0, "fill dev0");
	n = read(r1, b, sizeof b);
	CHECK(n < 0 && errno == EAGAIN, "dev1 sees data of dev0 (n=%zd)", n);
	CHECK(write(w1, "B", 1) == 1, "dev1 must be writable while dev0 is full");
	n = read(r1, b, sizeof b);
	CHECK(n == 1 && b[0] == 'B', "dev1 readback");
	n = read(r0, b, 4);
	CHECK(n == 4 && b[0] == pat(0) && b[3] == pat(3), "dev0 content damaged by dev1");
	close(w0);
	n = read(r1, b, sizeof b);
	CHECK(n < 0 && errno == EAGAIN, "dev1 EOF state affected by dev0 (n=%zd)", n);
	return 0;
}

static int tc19(void)
{
	unsigned cap = get_capacity();
	uint64_t wpos = 0, rpos = 0;
	unsigned seed = 42;
	uint8_t b[128];
	int w, r;

	CHECK(cap >= 64, "capacity");
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	r = dopen(0, O_RDONLY | O_NONBLOCK);
	CHECK(w >= 0 && r >= 0, "open");

	for (long it = 0; it < 300000; it++) {
		bool heavy_w = (it / 1000) % 2;
		bool dow = (rand_r(&seed) % 10) < (heavy_w ? 8 : 2);
		size_t n = 1 + (size_t)(rand_r(&seed) % 100);
		size_t used = (size_t)(wpos - rpos), fr = cap - used;
		ssize_t k;

		if (dow) {
			size_t want = (n <= 64) ? (fr >= n ? n : 0) : (fr > 0 ? (n < fr ? n : fr) : 0);

			fillpat(b, wpos, n);
			k = write(w, b, n);
			if (want == 0)
				CHECK(k < 0 && errno == EAGAIN, "it=%ld write(%zu) free=%zu: k=%zd", it, n, fr, k);
			else
				CHECK(k == (ssize_t)want, "it=%ld write(%zu) free=%zu: k=%zd want %zu", it, n, fr, k, want);
			if (k > 0)
				wpos += (uint64_t)k;
		} else {
			size_t want = used ? (n < used ? n : used) : 0;

			k = read(r, b, n);
			if (want == 0) {
				CHECK(k < 0 && errno == EAGAIN, "it=%ld read(%zu) empty: k=%zd", it, n, k);
			} else {
				CHECK(k == (ssize_t)want, "it=%ld read(%zu) used=%zu: k=%zd", it, n, used, k);
				for (ssize_t i = 0; i < k; i++)
					CHECK(b[i] == pat(rpos + i), "it=%ld byte %llu corrupted", it,
					      (unsigned long long)(rpos + i));
				rpos += (uint64_t)k;
			}
		}
	}
	CHECK(drain_verify(r, rpos) == (ssize_t)(wpos - rpos), "final drain");
	INFO("wrote and verified %llu bytes through a %u-byte ring", (unsigned long long)wpos, cap);
	return 0;
}

#define NW 4
#define NR 4
#define REC 48
#define MAXSEQ (1ULL << 27)
#define MAGIC 0x53425031u

struct rec { uint32_t magic; uint32_t wid; uint64_t seq; uint8_t pl[32]; };
_Static_assert(sizeof(struct rec) == REC, "record must be 48 bytes");

static uint64_t *bitmap[NW];
static _Atomic uint64_t sent_live[NW];
static uint64_t sent[NW];
static _Atomic uint64_t s_dup, s_bad, s_unal, s_rbytes, s_werr, s_rerr;

static uint8_t plb(uint64_t seq, uint32_t wid, int i)
{
	return (uint8_t)(seq * 31 + wid * 7 + (unsigned)i * 13 + 1);
}

struct sw { int fd, id; double end; };
struct sr { int fd, use_poll; unsigned seed; };

static void *st_writer(void *a)
{
	struct sw *s = a;
	struct rec r;
	uint64_t seq = 0;

	while (seq < MAXSEQ) {
		ssize_t n;

		if ((seq & 255) == 0 && now_ms() >= s->end)
			break;
		r.magic = MAGIC; r.wid = (uint32_t)s->id; r.seq = seq;
		for (int i = 0; i < 32; i++)
			r.pl[i] = plb(seq, r.wid, i);
		n = write(s->fd, &r, REC);
		if (n != REC) {
			if (n < 0 && errno == EINTR)
				continue;
			atomic_fetch_add(&s_werr, 1);
			break;
		}
		seq++;
		atomic_store_explicit(&sent_live[s->id], seq, memory_order_relaxed);
	}
	sent[s->id] = seq;
	close(s->fd);
	return NULL;
}

static void *st_reader(void *a)
{
	struct sr *s = a;
	uint8_t buf[REC * 16];

	for (;;) {
		size_t want = REC * (1 + (size_t)(rand_r(&s->seed) % 16));
		ssize_t n;

		if (s->use_poll) {
			struct pollfd p = { .fd = s->fd, .events = POLLIN };

			if (poll(&p, 1, -1) < 0 && errno != EINTR)
				break;
		}
		n = read(s->fd, buf, want);
		if (n == 0)
			break;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			atomic_fetch_add(&s_rerr, 1);
			break;
		}
		atomic_fetch_add(&s_rbytes, (uint64_t)n);
		if (n % REC)
			atomic_fetch_add(&s_unal, 1);
		for (size_t off = 0; off + REC <= (size_t)n; off += REC) {
			struct rec *r = (struct rec *)(buf + off);
			bool ok = r->magic == MAGIC && r->wid < NW && r->seq < MAXSEQ;

			for (int i = 0; ok && i < 32; i++)
				if (r->pl[i] != plb(r->seq, r->wid, i))
					ok = false;
			if (!ok) {
				atomic_fetch_add(&s_bad, 1);
				continue;
			}
			uint64_t bit = 1ULL << (r->seq & 63);
			uint64_t old = __atomic_fetch_or(&bitmap[r->wid][r->seq >> 6], bit, __ATOMIC_RELAXED);

			if (old & bit)
				atomic_fetch_add(&s_dup, 1);
		}
	}
	return NULL;
}

static int tc20(void)
{
	const char *e = getenv("STRESS_SECS");
	int secs = e ? atoi(e) : 60;
	struct sw sw[NW];
	struct sr sr[NR];
	pthread_t tw[NW], tr[NR];
	uint64_t total = 0, missing = 0, phantom = 0;
	double start, last;
	int i;

	for (i = 0; i < NW; i++) {
		bitmap[i] = calloc(MAXSEQ / 64, sizeof(uint64_t));
		CHECK(bitmap[i] != NULL, "calloc");
	}
	start = now_ms();
	for (i = 0; i < NW; i++) {
		sw[i].fd = dopen(0, O_WRONLY);
		sw[i].id = i;
		sw[i].end = start + secs * 1000.0;
		CHECK(sw[i].fd >= 0, "open writer: %s", strerror(errno));
	}
	for (i = 0; i < NR; i++) {
		sr[i].fd = dopen(0, O_RDONLY);
		sr[i].use_poll = (i % 2);
		sr[i].seed = 1000u + (unsigned)i;
		CHECK(sr[i].fd >= 0, "open reader: %s", strerror(errno));
	}
	INFO("stress: %d writers + %d readers, %d s, record=%d bytes", NW, NR, secs, REC);
	for (i = 0; i < NR; i++)
		pthread_create(&tr[i], NULL, st_reader, &sr[i]);
	for (i = 0; i < NW; i++)
		pthread_create(&tw[i], NULL, st_writer, &sw[i]);

	last = start;
	while (now_ms() < start + secs * 1000.0) {
		msleep(200);
		if (now_ms() - last >= 10000) {
			uint64_t t = 0;

			for (i = 0; i < NW; i++)
				t += atomic_load(&sent_live[i]);
			INFO("  t=%3.0fs records written so far: %llu, read bytes: %llu",
			     (now_ms() - start) / 1000, (unsigned long long)t,
			     (unsigned long long)atomic_load(&s_rbytes));
			last = now_ms();
		}
	}
	for (i = 0; i < NW; i++)
		pthread_join(tw[i], NULL);
	for (i = 0; i < NR; i++)
		pthread_join(tr[i], NULL);

	for (i = 0; i < NW; i++) {
		uint64_t s = sent[i], q;

		total += s;
		for (q = 0; q < s; q++)
			if (!(bitmap[i][q >> 6] & (1ULL << (q & 63))))
				missing++;
		for (q = s; q < MAXSEQ; q++) {
			if ((q & 63) == 0 && bitmap[i][q >> 6] == 0) { q += 63; continue; }
			if (bitmap[i][q >> 6] & (1ULL << (q & 63)))
				phantom++;
		}
		INFO("writer %d sent %llu records", i, (unsigned long long)s);
	}
	INFO("total records=%llu missing=%llu duplicate=%llu corrupted=%llu phantom=%llu",
	     (unsigned long long)total, (unsigned long long)missing,
	     (unsigned long long)atomic_load(&s_dup), (unsigned long long)atomic_load(&s_bad),
	     (unsigned long long)phantom);
	INFO("bytes written=%llu read=%llu unaligned_reads=%llu write_errors=%llu read_errors=%llu",
	     (unsigned long long)(total * REC), (unsigned long long)atomic_load(&s_rbytes),
	     (unsigned long long)atomic_load(&s_unal), (unsigned long long)atomic_load(&s_werr),
	     (unsigned long long)atomic_load(&s_rerr));
	CHECK(atomic_load(&s_werr) == 0 && atomic_load(&s_rerr) == 0, "I/O errors");
	CHECK(missing == 0, "%llu bytes/records LOST", (unsigned long long)missing);
	CHECK(atomic_load(&s_dup) == 0, "%llu records read TWICE", (unsigned long long)atomic_load(&s_dup));
	CHECK(atomic_load(&s_bad) == 0, "%llu records CORRUPTED/MIXED", (unsigned long long)atomic_load(&s_bad));
	CHECK(phantom == 0, "%llu records that were never sent", (unsigned long long)phantom);
	CHECK(atomic_load(&s_unal) == 0, "%llu unaligned reads (atomicity broken)", (unsigned long long)atomic_load(&s_unal));
	CHECK(total * REC == atomic_load(&s_rbytes), "bytes written != bytes read");
	CHECK(total > 0, "nothing was transferred");
	return 0;
}

static int tc21(void)
{
	unsigned cap = get_capacity();
	uint8_t b[64];
	ssize_t n;
	int w, r;

	CHECK(cap >= 64, "capacity");
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	r = dopen(0, O_RDONLY | O_NONBLOCK);
	CHECK(w >= 0 && r >= 0, "open");
	INFO("capacity=%u", cap);

	CHECK(fill(w, 0, cap) == 0, "could not store exactly capacity bytes");
	n = write(w, "x", 1);
	CHECK(n < 0 && errno == EAGAIN, "more than capacity accepted (n=%zd)", n);
	CHECK(drain_verify(r, 0) == (ssize_t)cap, "readback != capacity");

	CHECK(write(w, b, 37) == 37 && read(r, b, 37) == 37, "shift head");
	CHECK(fill(w, 0, cap) == 0, "fill after wrap");
	n = write(w, "x", 1);
	CHECK(n < 0 && errno == EAGAIN, "more than capacity accepted after wrap");
	CHECK(drain_verify(r, 0) == (ssize_t)cap, "readback after wrap");
	return 0;
}

struct test { const char *id; const char *name; int (*fn)(void); int timeout; };

static struct test tests[] = {
	{ "TC01", "2 thiet bi, major dong, class/sysfs", tc01, 20 },
	{ "TC02", "lseek/pread/pwrite -> ESPIPE (stream)", tc02, 20 },
	{ "TC03", "read co du lieu: <=count, cu nhat truoc, xoa khoi buffer", tc03, 20 },
	{ "TC04", "read khi rong + con writer: ngu den khi co du lieu", tc04, 30 },
	{ "TC05", "read khi rong + het writer: tra 0 (EOF)", tc05, 30 },
	{ "TC06", "write >64 byte con cho: luu toi da, tra so byte da luu", tc06, 20 },
	{ "TC07", "write khi day: ngu den khi reader giai phong cho", tc07, 30 },
	{ "TC08", "write <=64 byte: tat ca hoac khong gi (1 luong)", tc08, 30 },
	{ "TC09", "write <=64 byte khong xen ke (4 writer x 1 reader)", tc09, 120 },
	{ "TC10", "O_NONBLOCK read -> -EAGAIN", tc10, 20 },
	{ "TC11", "O_NONBLOCK write -> -EAGAIN", tc11, 20 },
	{ "TC12", "signal khi read dang ngu", tc12, 30 },
	{ "TC13", "signal khi write dang ngu", tc13, 30 },
	{ "TC14", "read voi con tro user sai -> -EFAULT", tc14, 20 },
	{ "TC15", "write voi con tro user sai -> -EFAULT", tc15, 20 },
	{ "TC16", "poll: POLLIN/POLLOUT/POLLHUP dung trang thai", tc16, 30 },
	{ "TC17", "poll dang cho duoc danh thuc", tc17, 40 },
	{ "TC18", "hai thiet bi doc lap", tc18, 20 },
	{ "TC19", "ring buffer wrap-around, doi chieu mo hinh", tc19, 120 },
	{ "TC20", "STRESS 4 writer + 4 reader (tu kiem chung)", tc20, 0 },
	{ "TC21", "dung luong dung bang tham so capacity", tc21, 20 },
};

int main(int argc, char **argv)
{
	size_t i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2 || !strcmp(argv[1], "list")) {
		for (i = 0; i < sizeof tests / sizeof tests[0]; i++)
			printf("%s\t%s\n", tests[i].id, tests[i].name);
		return 0;
	}
	for (i = 0; i < sizeof tests / sizeof tests[0]; i++) {
		if (strcmp(argv[1], tests[i].id))
			continue;
		int tmo = tests[i].timeout;
		int rc;

		if (!tmo) {
			const char *e = getenv("STRESS_SECS");

			tmo = (e ? atoi(e) : 60) + 120;
		}
		alarm((unsigned)tmo);
		printf("[%s] %s\n", tests[i].id, tests[i].name);
		rc = tests[i].fn();
		printf("[%s] %s\n", tests[i].id, rc ? "FAIL" : "PASS");
		return rc ? 1 : 0;
	}
	fprintf(stderr, "unknown test %s\n", argv[1]);
	return 2;
}
