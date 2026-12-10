# Build và kiểm thử driver sbpipe trên QEMU

Build `sbpipe.ko` trên WSL, chép module và chương trình kiểm thử vào máy ảo QEMU, rồi nạp và chạy test trong máy ảo.

## 1. Môi trường thực nghiệm

| Môi trường | Cấu hình |
|---|---|
| WSL2 dùng để build | Ubuntu x86-64, kernel `6.6.87.2-microsoft-standard-WSL2` |
| CPU WSL2 nhìn thấy | AMD Ryzen 7 7435HS, 8 nhân và 16 CPU logic |
| Công cụ mặc định trên WSL2 | GNU Make 4.4.1, GCC 15.2.0 và G++ 15.2.0 |
| Trình biên dịch dùng để build module | GCC 14, cùng phiên bản chính với trình biên dịch của kernel đích |
| Máy ảo kiểm thử | QEMU x86-64, kernel `5.15.163-edu`, 4 vCPU, RAM 1024 MiB |
| Kết nối SSH | Cổng 2222 trên WSL chuyển tiếp đến cổng 22 của máy ảo |

Có thể ghi lại thông tin môi trường build trên WSL bằng các lệnh sau:

```bash
uname -a
lscpu
make --version
gcc --version
gcc-14 --version
g++ --version
```

## 2. Build module trên WSL

Đặt `sbpipe.c`, `Makefile`, `test_case.c` và `run_tests.sh` cùng thư mục. Với cấu trúc dưới đây, Makefile mặc định dùng thư mục cha làm kernel build tree.

```text
~/linux-5.15.163/
├── arch/x86/boot/bzImage
└── project/
    ├── Makefile
    ├── sbpipe.c
    ├── test_case.c
    └── run_tests.sh
```

Chạy trên WSL:

```bash
cd ~/linux-5.15.163/project
make CC=gcc-14
ls -lh sbpipe.ko
modinfo -F vermagic ./sbpipe.ko
```

Sau khi build thành công, `sbpipe.ko` xuất hiện trong `project`. Trường đầu tiên của `vermagic` phải khớp với `uname -r` **trong QEMU**. Với cấu hình thực nghiệm này, giá trị là `5.15.163-edu`. Nếu kernel build tree nằm ở vị trí khác, chỉ định nó bằng `make KERNEL_DIR="/đường/dẫn/kernel-build" CC=gcc-14`.

## 3. Khởi động QEMU và chép file

Từ WSL, khởi động máy ảo bằng ảnh kernel đã build và đĩa `~/rootfs.img`:

```bash
qemu-system-x86_64 \
  -m 1024 -smp 4 \
  -kernel ~/linux-5.15.163/arch/x86/boot/bzImage \
  -drive file="$HOME/rootfs.img",format=raw,if=virtio \
  -append "root=/dev/vda rw console=ttyS0" \
  -device virtio-net,netdev=n1 \
  -netdev user,id=n1,hostfwd=tcp::2222-:22 \
  -nographic
```

Giữ QEMU đang chạy. Khi máy ảo đã khởi động và dịch vụ SSH sẵn sàng, mở một tab WSL khác để tạo thư mục đích và chép các file:

```bash
cd ~/linux-5.15.163/project
ssh -p 2222 student@localhost 'mkdir -p ~/project'
scp -P 2222 sbpipe.ko run_tests.sh test_case.c student@localhost:~/project/
ssh -p 2222 student@localhost
```

Các lệnh còn lại chạy **trong QEMU**, qua phiên SSH trên hoặc qua console của QEMU. Kiểm tra cấu hình thực tế của guest:

```bash
cd ~/project
uname -r
uname -m
getconf _NPROCESSORS_ONLN
```

Kết quả mong đợi là `5.15.163-edu`, `x86_64` và `4`. Máy ảo cần có trình biên dịch C (`cc`), Bash và các lệnh hệ thống mà script sử dụng, gồm `dmesg`, `timeout`, `awk` và `tee`.

## 4. Nạp và kiểm tra module

Kiểm tra module có đang được nạp hay không:

```bash
lsmod | grep '^sbpipe '
```

Nếu có dòng `sbpipe`, đóng các chương trình đang dùng thiết bị rồi chạy `sudo rmmod sbpipe`. Sau khi gỡ thành công, hoặc nếu module chưa được nạp, chạy:

```bash
sudo insmod ./sbpipe.ko capacity=4096
ls -l /dev/sbpipe0 /dev/sbpipe1
cat /sys/module/sbpipe/parameters/capacity
```

Kết quả mong đợi là có hai character device và dung lượng `4096` byte mỗi thiết bị. Nếu `insmod` báo lỗi, xem `sudo dmesg | tail -n 30`.

Bắt đầu kiểm thử khi hai ring buffer rỗng và các chương trình khác đã đóng thiết bị. Nạp mới module để đưa hai buffer về trạng thái ban đầu nếu vừa chạy một ca bị lỗi.

## 5. Chạy riêng từng ca

Biên dịch chương trình kiểm thử trong QEMU. Biên dịch lại mỗi khi chép phiên bản mới của `test_case.c`.

```bash
cc -std=c11 -O2 -Wall -Wextra -Werror -pthread test_case.c -o /tmp/sbpipe_test
```

Ví dụ chạy T01 và lưu cả đầu ra lẫn mã thoát bằng Bash:

```bash
set -o pipefail
sudo /tmp/sbpipe_test T01 2>&1 | tee T01.log
echo "Mã thoát: $?"
```

Thay `T01` bằng mã ca muốn chạy. Các dòng `expected` và `actual` cho biết kết quả mong đợi và số byte, dữ liệu, mã lỗi hoặc sự kiện thực tế. Mã thoát `0` nghĩa là ca đạt. Nếu chạy riêng T10, ca này sẽ **gỡ module** sau khi xác nhận kernel từ chối gỡ lúc còn file mở.

Xem [HUONG_DAN_TEST.txt](HUONG_DAN_TEST.txt) để đối chiếu từng mã ca với đặc tả và ghi kết quả thực nghiệm.

## 6. Chạy toàn bộ và xem log

Trong máy ảo, khi bản gốc vừa được nạp và hai ring buffer đang rỗng:

```bash
cd ~/project
sudo bash ./run_tests.sh
echo "Mã thoát: $?"
```

Script tự biên dịch chương trình C và chạy T01–T16. Hai ca stress T15 và T16 cần ít nhất 60 giây mỗi ca. T10 chạy sau các ca còn lại để gỡ module ở cuối. Lượt chạy đạt khi các ca đều `PASS`, có dòng `[dmesg] PASS` và script trả mã `0`.

Sau khi chạy, script in đường dẫn thư mục sau dòng `Logs:`. Thay đường dẫn trong ví dụ sau bằng đường dẫn thực tế:

```bash
LOG_DIR="$HOME/project/sbpipe-results.XXXXXX"
cat "$LOG_DIR/tests.log"
cat "$LOG_DIR/dmesg.test-window.log"
```

| File | Nội dung |
|---|---|
| `tests.log` | Đầu vào, kết quả mong đợi, kết quả thực tế và PASS/FAIL của từng ca |
| `dmesg.raw.log` | Toàn bộ kernel log tại thời điểm script thu thập |
| `dmesg.test-window.log` | Kernel log giữa hai mốc `START` và `END` của lần test |
| `dmesg.diagnostics.log` | Các dòng cảnh báo hoặc lỗi được phát hiện trong cửa sổ kiểm thử |

Nếu `[dmesg] FAIL`, xem `dmesg.diagnostics.log` và kiểm tra hai mốc của lần chạy. Để xem trực tiếp trong lúc test, có thể mở thêm một phiên SSH vào cùng máy ảo và chạy `sudo dmesg -W | tee dmesg-live.log`. Script vẫn tự lưu log khi bạn chạy từ một console QEMU duy nhất.

Nếu chỉ chạy các ca riêng và chưa chạy T10, đóng các chương trình dùng thiết bị rồi gỡ module bằng `sudo rmmod sbpipe`. Kiểm tra lại với `lsmod | grep '^sbpipe '` và `ls -l /dev/sbpipe0 /dev/sbpipe1`. Sau khi gỡ, `lsmod` không còn dòng `sbpipe` và hai node đã biến mất.
