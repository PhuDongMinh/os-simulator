## 1. Tổ chức thư mục mã nguồn

```text
os-simulator/
├── include/            # Các tệp header định nghĩa cấu trúc dữ liệu
├── src/                # Mã nguồn các module hệ điều hành và driver DMA/RTL
│   ├── os.c            # Hàm main, khởi tạo hệ thống, luồng CPU, luồng loader và dọn dẹp tài nguyên
│   ├── cpu.c           # Thực thi tập lệnh tiến trình 
│   ├── sched.c         # Bộ lập lịch MLQ và quản lý hàng đợi tiến trình
│   ├── queue.c         # Cài đặt cấu trúc hàng đợi ưu tiên
│   ├── libmem.c        # Thư viện quản lý bộ nhớ User/Kernel, sao chép User-Kernel và DMA memcpy
│   ├── mm64.c          # Phân trang 5 cấp 64-bit và dịch địa chỉ ảo - vật lý
│   ├── mm-vm.c         # Quản lý vùng nhớ ảo 
│   ├── mm-memphy.c     # Quản lý bộ nhớ vật lý 
│   ├── sys_mem.c       # Trình xử lý system call và tra cứu PCB theo PID
│   └── ...             # Các tệp hỗ trợ khác
├── input/              # Các tệp cấu hình mô phỏng
    └── proc/           # Chương trình tiến trình mẫu
├── output/             # Kết quả đầu ra tham khảo
├── tests/              # Các kịch bản kiểm thử đơn vị và tích hợp 
├── Makefile            # Kịch bản biên dịch toàn bộ chương trình mô phỏng
└── README.md           # Tài liệu hướng dẫn biên dịch và sử dụng
```

---

## 3. Hướng dẫn biên dịch và chạy mô phỏng

### Yêu cầu môi trường
* Hệ điều hành Linux hoặc WSL (Ubuntu) có sẵn trình biên dịch `gcc`/`g++`, `make`, thư viện `pthread` và môi trường Verilator

### Bước 1: Biên dịch mã nguồn
Từ thư mục gốc, chạy lệnh sau để dọn dẹp bản build cũ và biên dịch toàn bộ hệ thống:

```bash
make clean && make all
```

Sau khi biên dịch thành công, tệp thực thi `./os` sẽ được tạo tại thư mục gốc.

### Bước 2: Chạy các kịch bản mô phỏng
Cú pháp chạy trình mô phỏng với tệp cấu hình nằm trong thư mục `input/`:

```bash
./os <ten_file_cau_hinh>
```

Một số kịch bản tiêu biểu:
```bash
# Kiểm thử lập lịch MLQ và phân trang 5 cấp trên đa CPU
./os os_0_mlq_paging
./os os_1_mlq_paging

# Kiểm thử bộ nhớ Kernel (kmalloc/kfree), sao chép User-Kernel và DMA trên 4 CPU và 1 CPU
./os os_2_mlq_paging
./os os_2_singleCPU_mlq_paging

# Kiểm thử giao diện System Call
./os os_syscall
./os os_syscall_list
```

### Bước 3: Chạy các bộ kiểm thử tự động (`tests/`)
Chạy toàn bộ script kiểm thử trong `tests/`:
```Bash
for test_sh in tests/*.sh; do
  [ -f "$test_sh" ] || continue
  echo "=== Running: $test_sh ==="
  bash "$test_sh"
  rc=$?
  echo "-> $test_sh exited with code: $rc"
done
```
Chạy riêng từng nhóm script theo tên:
```bash
bash tests/<ten_script_kiem_thu>.sh
```

Ví dụ một số script kiểm thử tự động cho từng phần:
```bash
# Kiểm thử cấp phát/thu hồi bộ nhớ Kernel liên tục và tái sử dụng vùng trống
bash tests/run_kmem_tests.sh

# Kiểm thử quản lý frame vật lý (MEMPHY)
bash tests/run_memphy_tests.sh

# Kiểm thử thu hồi tài nguyên khi tiến trình kết thúc (Teardown)
bash tests/run_mm_teardown_tests.sh
```

---

## 4. Lưu ý về kết quả thực thi và đối chiếu log

* **Tính bất định trong môi trường đa luồng:** Do các luồng CPU, luồng nạp tiến trình (`ld_routine`) và luồng nền `DMA worker` chạy đồng thời, thứ tự điều phối tiến trình hoặc mốc `Time slot` có thể thay đổi giữa các lần chạy mà vẫn đảm bảo tính đúng đắn về mặt lý thuyết.
* **Khác biệt so với các tệp `.output` tham khảo cũ:** Phiên bản hiện tại đã tích hợp đầy đủ phân trang 5 cấp 64-bit (`P4D`), bố cục vùng nhớ bắt đầu từ `0x1000` (tránh `__PAGEZERO`), cơ chế kiểm tra biên/bảo vệ truy cập User–Kernel, mô phỏng `Memory bank [0]` / `dma_rtl` và bảng thống kê cuối phiên chạy (`[STAT]`), do đó nhật ký thực thi sẽ hiển thị chi tiết hơn các tệp mẫu ban đầu.
* **Kịch bản kiểm tra lỗi có chủ đích:** Một số chương trình mẫu (như `m2s` hoặc cấu hình RAM giới hạn `os_1_mlq_paging_small_1K`, `os_syscall`) có chứa các lệnh truy cập ngoài vùng cấp phát hoặc vượt quá dung lượng RAM; hệ thống sẽ từ chối an toàn các lệnh này và tiếp tục thực thi cho đến khi toàn bộ CPU dừng sạch (`stopped`).
