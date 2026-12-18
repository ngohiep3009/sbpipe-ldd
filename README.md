# sbpipe — Linux Character Device Driver

Dự án cuối kỳ môn Lập trình điều khiển thiết bị (LDD), hiện thực character device driver **`sbpipe`** gồm hai thiết bị độc lập `/dev/sbpipe0` và `/dev/sbpipe1` hoạt động như pipe vòng (ring buffer) an toàn đa luồng.

## 1. Môi trường kiểm thử
- **Nền tảng:** QEMU `x86-64` (`-smp 4`, `-m 2G`)
- **Phiên bản kernel:** `Linux 6.18.68` (`uname -r`)
- **Số CPU:** `4` (`nproc`)
- **Công cụ biên dịch:** GCC, Make, `linux-6.18.68` source tree

## 2. Cấu trúc thư mục
- `sbpipe.c` — Mã nguồn kernel module.
- `sbpipe_test.c` — Bộ 21 test case C (`TC01`–`TC21`).
- `run_tests.sh` — Script tự động nạp/gỡ module, chạy `TC01`–`TC21` và `TM01`–`TM04`, giám sát `dmesg` và xuất log vào `logs/`.
- `Makefile` — Biên dịch module đúng (`sbpipe.ko`), chương trình test (`sbpipe_test`) và 2 bản cố ý lỗi (`sbpipe_bug_*.ko`).
- `logs/` — Kết quả log và `dmesg` từ lần chạy chính thức.

## 3. Cách biên dịch (trên máy host)
    make KDIR=~/linux-6.18.68
    make test
    make bugs KDIR=~/linux-6.18.68

## 4. Cách chạy kiểm thử (trên máy ảo QEMU)
    chmod +x run_tests.sh
    sudo ./run_tests.sh
    sudo STRESS_SECS=10 ./run_tests.sh
    sudo ONLY="TC09 TC20" ./run_tests.sh ./sbpipe_bug_nolock_write.ko

## 5. Kết quả kiểm thử tóm tắt
- **Bản đúng (`./sbpipe.ko`, stress 60s):** `PASS=28 FAIL=0`, `TM04 PASS dmesg toàn bộ sạch` (log: `logs/run_20261218_131848.log`, `logs/dmesg_20261218_131848.log`).
- **Bản cố ý lỗi (`./sbpipe_bug_nolock_write.ko`):** `TC09` phát hiện lỗi mất/xen kẽ record (writer 0 ghi 3,627,776 records nhưng reader chỉ nhận được 1,168,121 records).
