obj-m += sbpipe.o
ccflags-y += $(EXTRA_DEFS)

KDIR ?= /lib/modules/$(shell uname -r)/build

all: modules

modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules EXTRA_DEFS="$(EXTRA_DEFS)"

test: sbpipe_test

sbpipe_test: sbpipe_test.c
	$(CC) -O2 -g -Wall -Wextra -std=gnu11 -pthread -o $@ $<

# Build hai phiên bản driver có lỗi để kiểm tra
# Mỗi phiên bản được build trong một thư mục riêng
bugs:
	for v in nolock_write:SB_BUG_NOLOCK_WRITE sleep_lock:SB_BUG_SLEEP_LOCK; do \
	  n=$${v%%:*}; d=$${v##*:}; \
	  rm -rf build_$$n; mkdir build_$$n; cp sbpipe.c Makefile build_$$n/; \
	  $(MAKE) -C build_$$n EXTRA_DEFS=-D$$d modules && cp build_$$n/sbpipe.ko sbpipe_bug_$$n.ko || exit 1; \
	done

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -rf sbpipe_test build_nolock_write build_sleep_lock sbpipe_bug_*.ko

.PHONY: all modules test bugs clean
