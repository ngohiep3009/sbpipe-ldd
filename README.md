# sbpipe — Linux Character Device Driver

Dự án cuối kỳ môn Lập trình điều khiển thiết bị (LDD), hiện thực character device driver **`sbpipe`** gồm hai thiết bị độc lập `/dev/sbpipe0` và `/dev/sbpipe1` hoạt động như pipe vòng (ring buffer) an toàn đa luồng.

## 1. Môi trường kiểm thử
- **Nền tảng:** Ubuntu `x86-64`
- **Phiên bản kernel:** `Linux 7.0.0-44-generic` (`uname -r`)
- **Số CPU:** `12` (`nproc`)
- **Công cụ biên dịch:** GCC, Make, `/lib/modules/7.0.0-44-generic/build`

## 2. Cấu trúc thư mục
- `sbpipe.c` — Mã nguồn kernel module.
- `sbpipe_test.c` — Bộ 21 test case C (`TC01`–`TC21`).
- `run_tests.sh` — Script tự động nạp/gỡ module, chạy `TC01`–`TC21` và `TM01`–`TM04`, giám sát `dmesg` và xuất log vào `logs/`.
- `Makefile` — Biên dịch module đúng (`sbpipe.ko`), chương trình test (`sbpipe_test`) và 2 bản cố ý lỗi (`sbpipe_bug_*.ko`).
- `logs/` — Kết quả log và `dmesg` từ các lần chạy chính thức.

## 3. Cách biên dịch
    make KDIR=/lib/modules/$(uname -r)/build
    make test
    make bugs KDIR=/lib/modules/$(uname -r)/build

## 4. Cách chạy kiểm thử
    chmod +x run_tests.sh
    sudo ./run_tests.sh
    sudo STRESS_SECS=10 ./run_tests.sh
    sudo ONLY="TC09 TC20" ./run_tests.sh ./sbpipe_bug_nolock_write.ko

## 5. Kết quả kiểm thử tóm tắt
- **Bản đúng (`./sbpipe.ko`, stress 60s, kernel `7.0.0-44-generic`, 12 CPU):** `PASS=28 FAIL=0`, `TM04 PASS dmesg toàn bộ sạch`, `TC20` đạt `total records=85966080 missing=0 duplicate=0 corrupted=0 phantom=0` (log: `logs/run_20261220_094331.log`, `logs/dmesg_20261220_094331.log`).
- **Bản cố ý lỗi (`./sbpipe_bug_nolock_write.ko`, kernel `7.0.0-44-generic`, 12 CPU):** `TC09` phát hiện lỗi mất/xen kẽ record (`writer 0`: 14,100,032 records, `reader saw` 7,862,180 records) (log: `logs/run_20261220_111252.log`, `logs/dmesg_20261220_111252.log`).
