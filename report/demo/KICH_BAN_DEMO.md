# Kịch bản demo: Simple OS + DMA co-processor

Kiểm tra trên commit `20935aa`, nhánh `code2811-merge`, ngày 10/12/2026. Môi trường: WSL Ubuntu, GCC 15.2, Verilator 5.032, gdb 17.1, 16 luồng CPU.
Mọi output trích ở đây là **kết quả đã chạy thật**, trừ chỗ ghi rõ "dự kiến".

## Chuẩn bị trước buổi demo

```sh
sudo apt install build-essential verilator gdb      # gdb là bắt buộc cho 3 trong 5 kịch bản
sh report/demo/kit/setup.sh                         # chạy trong WSL, từ thư mục gốc repo
cd ~/ossim-demo
```

`setup.sh` chép project sang `~/ossim-demo`, thêm input demo, build, chạy thử cả 5 kịch bản và lưu log vào `golden/`. Repo gốc không bị sửa.

| Lệnh trong `~/ossim-demo` | Thực chất chạy | Thời gian |
|---|---|---|
| `sh run.sh mlq` | `./os demo_mlq` | 0,03 s |
| `sh run.sh vm` | `gdb -q -batch -x probe.gdb --args ./os demo_vm` | 1 s |
| `sh run.sh prot` | như trên, `demo_prot` | 1 s |
| `sh run.sh async` | `./os demo_dma`, **không có gdb** | 0,03 s |
| `sh run.sh bus` | gdb + `demo_dma`, lọc lấy dòng địa chỉ | 1 s |

**Vì sao cần gdb?** Lệnh `read` không in giá trị đọc được ra màn hình, nó chỉ ghi vào `proc->regs[]`. Vì vậy `./os` một mình không chứng minh được dữ liệu đúng. `probe.gdb` đặt `dprintf` chỉ đọc: source và binary giữ nguyên. Nếu thầy hỏi, hãy nói thẳng như vậy.

**Máy demo cần ít nhất 2 lõi.** Ép chạy trên 1 lõi, dữ liệu vẫn đúng 30/30 lần, nhưng cảnh "process bị block chờ DMA" chỉ xuất hiện 8/30 lần. Trên máy nhiều lõi là 30/30.

---

# Phase 1. Kiểm tra implementation

## 1.1 Bảng trạng thái

| Module | Chức năng | File/hàm | Bằng chứng | Trạng thái |
|---|---|---|---|---|
| Scheduler | MLQ, slot = 140 − prio, reset khi hết slot | [sched.c:78](../../src/sched.c#L78) `get_mlq_proc` | `demo_mlq`: cùng một thứ tự dispatch trong 200/200 lần | VERIFIED |
| Scheduler | Time slice, nhiều CPU, kết thúc process | [os.c:559](../../src/os.c#L559) `cpu_routine` | `sched` (2 CPU), 14/14 config có sẵn thoát mã 0 | VERIFIED |
| M1 | Cấp/trả frame, frame liên tục | [mm-memphy.c:105](../../src/mm-memphy.c#L105) | `run_memphy_tests.sh`: 10/10 nhóm | VERIFIED |
| M1 | Cây bảng trang 5 cấp, cấp phát theo nhu cầu | [mm64.c:98](../../src/mm64.c#L98) `pt_walk_locked` | `run_mm64_pt_tests.sh`, `demo_vm` | VERIFIED |
| M1 | Swap-out/in, FIFO toàn cục | [libmem.c:401](../../src/libmem.c#L401) `pg_getpage`, [mm64.c:698](../../src/mm64.c#L698) `mm64_fifo_victim` | `run_swap_tests.sh`: 7/7; `demo_vm`: 6 lượt out, 4 lượt in | VERIFIED |
| M1 | Cùng VA, dữ liệu độc lập | Mỗi process một `mm->pgd` | `demo_vm`: 30/30 lần | VERIFIED |
| M1 | Thu hồi khi process kết thúc | [libmem.c:1847](../../src/libmem.c#L1847) `free_pcb_memph` | `run_mm_teardown_tests.sh` | VERIFIED |
| M1 | Xóa frame trước khi cấp cho process khác | (không có) | PID 2 đọc được byte 88 do PID 1 ghi trước khi kết thúc | **BROKEN** |
| M2 | ALLOC/FREE, tái dùng, gộp vùng trống | [libmem.c:186](../../src/libmem.c#L186), [:103](../../src/libmem.c#L103) | Hai vùng 304 + 112 byte gộp lại, cấp được 416 byte tại 0x1000 | VERIFIED |
| M2 | Mở rộng VMA qua syscall INC | [mm-vm.c:140](../../src/mm-vm.c#L140) `inc_vma_limit` | `demo_vm` | VERIFIED |
| M2 | Chặn offset ngoài region | [libmem.c:567](../../src/libmem.c#L567), [:639](../../src/libmem.c#L639) | `demo_prot`, lệnh cuối | VERIFIED |
| M2 | `alloc` hai lần cùng `rgid` | `__alloc` không kiểm tra | Vùng cũ thành mồ côi tới khi process kết thúc | **BROKEN** (nhẹ) |
| M3 | Syscall truyền PID, không truyền PCB | [syscall.c](../../src/syscall.c), [sys_mem.c](../../src/sys_mem.c) `get_pcb_by_pid` | `demo_vm`, syscall lạ trả ENOSYS | VERIFIED |
| M3 | `kmalloc` lấy frame vật lý liên tục | [libmem.c:780](../../src/libmem.c#L780) | `run_kmem_tests.sh` | VERIFIED |
| M3 | READ/WRITE vào region kernel bị từ chối; `copy_*` | [libmem.c:1450](../../src/libmem.c#L1450), [:1511](../../src/libmem.c#L1511) | `demo_prot`: 30/30 lần | VERIFIED |
| M3 | `kmalloc`, `copy_*` đi qua bảng syscall | CPU gọi thẳng `libkmem_*` | Đọc code: không qua `_syscall` | PARTIALLY VERIFIED |
| M3 | User không chạm được RAM của kernel | `SYSCALL 17` không kiểm tra quyền | `syscall 17 5 4096 99` **ghi đè được frame kernel** | **BROKEN** |
| M4 | RTL Verilator chạy thật trên RAM của OS | [os.c:917](../../src/os.c#L917) `memory_bank_attach`, [dpi_rtl.cpp](../../src/dpi_rtl.cpp) | VCD: đúng 128 word ghi vào PA 0x3700–0x38ff | VERIFIED |
| M4 | Bất đồng bộ, block/wake/park | [os.c:171](../../src/os.c#L171), [:223](../../src/os.c#L223), [:307](../../src/os.c#L307) | `demo_dma`: 30/30 lần trên máy nhiều lõi | VERIFIED |
| M4 | DMA qua page có frame không liền nhau | [libmem.c:1233](../../src/libmem.c#L1233) `dma_build_runs` | `demo_dma`: 2 run | VERIFIED |
| M4 | DMA khi page đang ở swap | `dma_vtop` từ chối | Lệnh fail, không tự swap-in | Giới hạn thiết kế |
| M4 | Xử lý transfer hỏng giữa chừng | [os.c](../../src/os.c) `req->status` | Có code, chưa tạo được lỗi để thử | PARTIALLY VERIFIED |

Kiểm tra thêm bằng sanitizer trên cả 14 config và 4 config demo:

- **AddressSanitizer:** không có lỗi truy cập. Có rò khoảng 100 KB khi thoát, là các node của danh sách frame RAM/SWAP không được `free` lúc tắt máy. Config RAM 256 MB rò 1,6 MB. Không ảnh hưởng khi chạy.
- **ThreadSanitizer:** còn data race tại [sched.c:111-113](../../src/sched.c#L111-L113) và 127-129. Nhiều CPU cùng gán lại *cùng một giá trị* con trỏ bên ngoài lock, nên kết quả không sai. Cảnh báo còn lại nằm trong thư viện Verilator.

## 1.2 Luồng gọi thực tế

| Lệnh | Đường đi |
|---|---|
| `alloc` | `run` → `liballoc` → `__alloc` → `_syscall(17, INC)` → `inc_vma_limit` → `vm_map_ram` → `alloc_pages_range` → PTE |
| `read`/`write` | `run` → `libread` → `__read` (kiểm region, offset) → `pg_getval` → `pg_getpage` (đi 5 cấp, swap-in nếu cần) → `_syscall(17, IO_READ)` → `MEMPHY_read` |
| `kmalloc` | `run` → `libkmem_malloc` → `__kmalloc` → `MEMPHY_get_freefp_range`, **không qua syscall** |
| `dma_memcpy` | `run` → `libmem_dma_memcpy` → `dma_build_runs` (VA→PA, pin frame) → `dma_submit` → trả về ngay. Luồng worker: `do_dma` → `dpi_rtl_dma_copy` → RTL → `dpi_bank_read32/write32` → `ch_done` → hàng đợi IRQ → `dma_handle_irqs` |

## 1.3 Khác biệt so với đề, cần nói đúng

| Đề / phân công | Thực tế | Câu nên nói |
|---|---|---|
| IRQ là chân ra của chip (Bảng 3) | RTL được phát gán cứng `intr_en = 0`, chân `irq` **luôn bằng 0** trong VCD | "Chip không bật chân irq, nên nhóm phát hiện hoàn tất bằng `ch_done` rồi tạo ngắt bằng phần mềm" |
| `KERNEL_BASE_ADDR` trong config | Không hỗ trợ. Config có dòng này làm simulator thoát: `Cannot find process description` | "Base kernel cố định 0xFF00000000000000" |
| `mode_bit` trong `vm_rg_struct` | Không có | "Tách bằng hai bảng symbol và hai cây bảng trang, không dùng mode bit" |
| FPN 13 bit | MM64 dùng 16 bit (0–15) | "Mở rộng để đánh địa chỉ 256 MB RAM" |
| Dirty bit | Có định nghĩa nhưng không được set | "Luôn ghi page ra swap khi bị đuổi" |
| Truy cập qua ranh giới page | Mỗi `read`/`write` chỉ 1 byte, nên *region* vắt qua page chứ không phải một lệnh. `copy_*` và DMA mới thực sự copy xuyên page | Nói "region trải trên hai page" |

---

# Deliverable 1. Đánh giá kỹ thuật

**Mức hoàn thiện:** đủ để demo toàn bộ 7 điểm. Cả bốn module và scheduler chạy được end-to-end.

**Nên demo trực tiếp:** MLQ, dịch địa chỉ 5 cấp, swap + cô lập process, `copy_*`, DMA bất đồng bộ, DMA bus address.

**Không demo trực tiếp:**

- `os_syscall` và `os_1_mlq_paging_small_1K`: RAM 2048 byte nhỏ hơn một page 4 KB, nên có 0 frame và mọi `alloc` đều fail.
- `m2s` có sẵn: cố ý dùng region chưa cấp phát, in nhiều dòng "failed".
- DMA cùng lúc với RAM chật: lệnh DMA có thể fail vì page ở swap.
- Đọc vùng nhớ chưa ghi: sẽ thấy dữ liệu của process trước.
- Config có dòng `KERNEL_BASE_ADDR`.

**Hai lỗ hổng phải chuẩn bị trả lời:**

1. Chương trình user gọi `syscall 17 5 <PA> <giá trị>` ghi được vào bất kỳ địa chỉ vật lý nào, kể cả frame kernel.
2. Frame không được xóa khi đổi chủ, nên dữ liệu cũ bị lộ sang process khác.

**Nếu nhóm đồng ý sửa code trước buổi demo**, thứ tự ưu tiên:

1. Từ chối `syscall 17` đến từ lệnh `SYSCALL` của user. Thư viện vẫn gọi `_syscall` như cũ.
2. Xóa frame về 0 khi ánh xạ page mới.
3. Bỏ dấu `//` ở hai dòng `printf` IO_READ/IO_WRITE trong `sys_mem.c` (dòng 85 và 89). Đã thử trên bản sao: in ra `IO_READ pid=1 addr=113 value=66`, nhờ đó không cần gdb để thấy giá trị.

---

# Deliverable 2. Cấu trúc demo

```
Scheduler ──> VMA + region ──> 5 cấp + swap ──> user/kernel ──> DMA async ──> DMA bus address
 (2 đ)        └────────── MMU và user/kernel: 2 đ ─────────┘     (1 đ)          (2 đ)
 ai chạy?      VA hợp lệ?        VA nằm ở PA nào?   ai được chạm?  CPU có chờ?    chip dùng PA nào?
```

Mỗi phần trả lời câu hỏi mà phần trước để lại. DMA đặt cuối vì nó cần mọi thứ trước đó: scheduler để CPU có việc khác làm, VMA để kiểm region, bảng trang để có PA, và pin để FIFO không đuổi mất frame.

Hai ý của DMA được chứng minh bằng **hai lần chạy riêng của cùng một config**:

- `async` chạy không gdb, để không ai nói debugger làm chậm DMA.
- `bus` chạy có đầu dò, để thấy địa chỉ và giá trị.

---

# Deliverable 3. Kịch bản chi tiết (khoảng 9 phút)

Trước giờ: mở terminal tại `~/ossim-demo`, cỡ chữ lớn; mở sẵn VS Code tại `input/proc/d_dma`, `src/sched.c:78`, `src/mm64.c:98`, `src/libmem.c:1233`.

| Thời gian | Người | Hành động | Lệnh / file | Output cần chỉ | Kiến thức | Điểm |
|---|---|---|---|---|---|---|
| 0:00–0:30 | ??? | Giới thiệu kiến trúc + kiến trúc hệ thống | `ls input/demo_*` | – | Vai trò 4 module | – |
| 0:30–2:00 | Ngân | Chạy MLQ, vẽ Gantt | `sh run.sh mlq`; `input/demo_mlq` | Slot 1, 4, 7: P1, P1, P2. Slot 18 nạp PID 3, slot 19 mới chạy | Slot theo queue, time slice, không chiếm quyền giữa lát | Scheduler 2đ |
| 2:00–3:00 | Huyền | Chạy `vm`, giải thích alloc | `sh run.sh vm`; `input/proc/d_vm_a` | Hai dòng `[ALLOC]` cùng `[0x1000000000, 0x1000002000)`; ghi ở 0x…0fff và 0x…1000 | VMA, region, `sbrk`, 2 page | MMU |
| 3:00–4:45 | Phú | Cuộn cùng output | như trên; `mm64.c:98` | `idx[0.0.64.0.0]`; PA 0xfff giữ 65 rồi 97; `[SWAP]`; READ ra 65 66 / 97 98 | 5 cấp, FIFO, page fault, cô lập | MMU, bus (phía CPU) |
| 4:45–6:00 | Ngân | Bảo vệ kernel | `sh run.sh prot`; `input/proc/d_prot` | Hai dòng `Lỗi Bảo Mật`, rồi `[MMU]`/`[KMEM]` xen kẽ | Tách user/kernel, `copy_*` | User/kernel |
| 6:00–7:15 | Phước | DMA bất đồng bộ | `sh run.sh async`; `input/proc/d_dma` | `queued` → nhiều `Dispatched` → `IRQ` → `wake` | Interrupt-driven I/O | Async 1đ |
| 7:15–8:45 | Phước, Phú | DMA bus address | `sh run.sh bus`; `libmem.c:1233` | `src PA 0xf00`, `src PA 0x2000`; READ ra 17, 34 | VA liền, PA rời; chip không có MMU | Bus 2đ |
| 8:45–9:15 | Phú | Chốt bằng thống kê | Phần `[STAT]` cuối của `vm` | `5 table(s), 18488 B` | Lợi ích bảng trang nhiều cấp | Đề mục 3.2 |

## 3.1 Scheduler (Ngân)

`input/demo_mlq`, dùng lại chương trình có sẵn `s0` (15 calc), `s1` (7), `s4` (7):

```
3 1 3
1048576 16777216 0 0 0
1 s0 138
2 s1 139
18 s4 0
```

Output thật, giống nhau 200/200 lần. Thứ tự dispatch `1 1 2 1 1 2 3 3 3 1 2`:

```
Slot    1–3   4–6   7–9  10–12 13–15 16–18  19–25   26–28  29
CPU 0    P1    P1    P2    P1    P1    P2     P3      P1    P2
prio    138   138   139   138   138   139      0     138   139
                    └ hết slot 138   ↑ slot 18: nạp P3 (prio 0)
```

> "Hệ thống có 140 mức ưu tiên. Queue 138 được 140 trừ 138, tức 2 lượt; queue 139 được 1 lượt. Nếu là Round-Robin thì phải là 1-2-1-2. Nếu là ưu tiên tuyệt đối thì P2 phải đợi P1 xong. Ở đây là 1-1-2: ưu tiên cao được nhiều lượt hơn, nhưng mức thấp không bị bỏ đói."
>
> "P3 có ưu tiên cao nhất, đến ở slot 18 nhưng slot 19 mới chạy: CPU chỉ đổi process ở ranh giới time slice."

## 3.2 Cấp phát vùng nhớ (Huyền)

`input/demo_vm`: RAM chỉ 8192 byte, tức 2 frame, trong khi hai process cần 4 page.

```
2 1 2
8192 16777216 0 0 0
1 d_vm_a 5
2 d_vm_b 5
```

`input/proc/d_vm_a` (bản `d_vm_b` giống hệt, thay 65→97 và 66→98):

```
1 8
alloc 8192 1
write 65 1 4095
write 66 1 4096
calc
read 1 4095 2
read 1 4096 3
free 1
alloc 8192 2
```

> "8192 byte thuộc zone MEDIUM theo layout kiểu macOS. Không có vùng trống nên thư viện gọi syscall INC để nâng `sbrk` và ánh xạ thêm 2 page. Byte 4095 là byte cuối page đầu, 4096 là byte đầu page sau: region liền về địa chỉ ảo nhưng nằm trên hai page. Hai process nhận **cùng địa chỉ ảo**; Phú sẽ giải thích vì sao không đụng nhau."

Cuối log, sau `free 1`, `alloc 8192 2` nhận lại đúng `[0x1000000000, 0x1000002000)`: vùng trống được dùng lại, không tăng `sbrk`.

## 3.3 Dịch địa chỉ, swap, cô lập (Phú)

```
[MMU] PID 1 WRITE VA 0x1000000fff idx[0.0.64.0.0] off 0xfff -> FPN 0 -> PA 0xfff : value 65
[SWAP] device(8192 B) frame 0 ==> device(16777216 B) frame 0
[SWAP] device(8192 B) frame 1 ==> device(16777216 B) frame 1
[MMU] PID 2 WRITE VA 0x1000000fff idx[0.0.64.0.0] off 0xfff -> FPN 0 -> PA 0xfff : value 97
...
[SWAP] device(16777216 B) frame 0 ==> device(8192 B) frame 1
[MMU] PID 1 READ  VA 0x1000000fff idx[0.0.64.0.0] off 0xfff -> FPN 1 -> PA 0x1fff : value 65
[MMU] PID 2 READ  VA 0x1000000fff idx[0.0.64.0.0] off 0xfff -> FPN 0 -> PA 0xfff : value 97
```

> "Năm số này là chỉ số PGD, P4D, PUD, PMD, PT, mỗi cấp 9 bit. 0x1000000000 chia cho 1 GB bằng 64, nên PUD là 64."
>
> "Cùng địa chỉ ảo, và **cùng một ô vật lý 0xfff** lần lượt giữ 65 rồi 97. PID 1 không mất dữ liệu vì page của nó đã ra swap. Khi đọc lại, page về **frame khác**, từ 0 thành 1, mà giá trị vẫn là 65: chương trình không hề biết."
>
> "Nạn nhân chọn theo FIFO toàn cục. PID 2 vừa ghi page 0 xong vẫn bị đuổi, vì FIFO xét thứ tự nạp chứ không xét lần dùng gần nhất."

Dòng chốt: `swap traffic: 6 page(s) out to swap, 4 page(s) back in`.

## 3.4 User/kernel (Ngân)

`input/demo_prot`:

```
2 1 1
1048576 16777216 0 0 0
1 d_prot 5
```

`input/proc/d_prot`:

```
1 11
alloc 100 1
write 65 1 0
write 66 1 1
kmalloc 200 2
read 2 0 0
write 99 2 0
copy_from_user 1 2 0 2
alloc 100 3
copy_to_user 2 3 0 2
read 3 1 4
write 7 1 100
```

```
[User Read]  Lỗi Bảo Mật: Vùng nhớ (rgid=2) không hợp lệ.
[User Write] Lỗi Bảo Mật: Vùng nhớ (rgid=2) không hợp lệ.
[MMU]  PID 1 READ  VA 0x1000 ... -> PA 0x0 : value 65
[KMEM] PID 1 write VA 0xff00000000000000 -> FPN 1 -> PA 0x1000 : value 65
...
[MMU]  PID 1 READ  VA 0x1071 ... -> PA 0x71 : value 66
[User Write] Lỗi: Offset vượt quá giới hạn vùng nhớ.
```

> "Region 2 do `kmalloc` tạo, nằm ở nửa địa chỉ kernel 0xFF. Lệnh READ/WRITE của user chỉ tra bảng region của chính process, nên region kernel không tồn tại với nó và lệnh bị từ chối. Ba lệnh báo `failed` là chủ đích; process vẫn chạy tiếp."
>
> "Đường hợp lệ là `copy_from_user`: đọc qua bảng trang user, ghi qua bảng trang kernel. Byte 66 đi user → kernel → user và đọc lại đúng."

**Không nói** "user không có cách nào chạm kernel": xem lỗ hổng `syscall 17`.

## 3.5 DMA bất đồng bộ (Phước)

`input/demo_dma`, **chỉ 1 CPU** để không ai nói một CPU khác đang chờ hộ:

```
2 1 2
1048576 16777216 0 0 0
1 d_dma 5
2 d_load 5
```

`input/proc/d_dma` (`d_load` là `1 30` và 30 dòng `calc`):

```
1 14
alloc 2048 1
kmalloc 100 2
alloc 6144 3
alloc 6144 4
write 17 3 2047
write 34 3 2048
dma_memcpy 3 4 1792 512
calc
calc
calc
read 4 2047 5
read 4 2048 6
read 3 2047 7
calc
```

```
Time slot  13  [DMA] PID 1 queued 512 bytes: user rg3 -> user rg4 (offset 1792, 2 run(s))
Time slot  15  CPU 0: Dispatched process  2          <- CPU làm việc khác
Time slot  17  CPU 0: Dispatched process  1          <- chính PID 1 cũng chạy tiếp
Time slot  21  [DMA] PID 1: user rg4 is busy ... / PID 1 blocked, waits for DMA IRQ (2 pending)
Time slot  22  CPU 0: Dispatched process  2          <- block process, không block CPU
Time slot  26  CPU 0: IRQ DMA #1 ... -> handler / wake PID 1
Time slot  40  CPU 0: IRQ DMA #2 ... -> handler / wake PID 1
```

> "Yêu cầu vào hàng đợi ở đây, còn ngắt cuối về tận dưới này. Giữa hai mốc đó CPU duy nhất vẫn chạy PID 2, và chính PID 1 chạy tiếp ba lệnh `calc`. Đó là bất đồng bộ."
>
> "Khi PID 1 đọc vùng đích lúc DMA chưa xong, kernel block **process** chứ không block CPU. IRQ về thì đánh thức nó và chạy lại lệnh. Có hai run nên có hai ngắt; sau ngắt đầu vùng đích vẫn bận nên PID 1 bị block lần nữa."

Số slot thay đổi theo máy (đo được 18–43 slot từ lúc xếp hàng đến ngắt cuối). Chỉ nói về **thứ tự** các dòng, không hứa con số.

## 3.6 DMA bus address (Phước, Phú hỗ trợ)

```
[MMU] PID 1 WRITE VA 0x1000000fff ... -> FPN 0 -> PA 0xfff  : value 17
[MMU] PID 1 WRITE VA 0x1000001000 ... -> FPN 2 -> PA 0x2000 : value 34
[DMA] PID 1 queued 512 bytes: user rg3 -> user rg4 (offset 1792, 2 run(s))
[BUS] RTL DMA: src PA 0xf00  -> dst PA 0x3700, 256 bytes
[BUS] RTL DMA: src PA 0x2000 -> dst PA 0x3800, 256 bytes
[MMU] PID 1 READ  VA 0x10000027ff ... -> FPN 3 -> PA 0x37ff : value 17
[MMU] PID 1 READ  VA 0x1000002800 ... -> FPN 3 -> PA 0x3800 : value 34
```

> **Phú:** "Hai byte kề nhau trong địa chỉ ảo, 0xfff và 0x1000, lại nằm ở PA 0xfff và 0x2000. Frame 1 đã bị `kmalloc` chiếm nên page sau rơi vào frame 2."
>
> **Phước:** "CPU đi qua MMU: đưa VA, nhận PA. Chip DMA không có MMU, chỉ hiểu địa chỉ vật lý trên bus. Nếu đưa cho nó một PA đầu và độ dài 512 thì nửa sau sẽ đọc nhầm frame 1 của **kernel**. Vì vậy `dma_build_runs` dịch từng page và cắt thành hai run. Hai frame được pin để FIFO không đuổi khi chip còn đang ghi."
>
> "17 và 34 ở vùng đích do chip RTL ghi, không phải CPU: trong `[STAT]`, PID 1 chỉ ghi đúng 2 byte."

**Nếu còn thời gian**, mở `rtl_trace.vcd` bằng GTKWave: `dma_addr = 0x37fc` có `dma_wdata = 0x11000000` (0x11 = 17), và `dma_addr = 0x3800` có `0x00000022` (0x22 = 34). Đây là bằng chứng mạnh nhất rằng RTL thực hiện copy.

## 3.7 Chốt (Phú)

> "Mỗi process ở đây chỉ dùng 5 bảng, 18 KB, thay vì 128 TB nếu dùng bảng phẳng cho không gian 57 bit. Đổi lại, mỗi lần dịch tốn 5 lượt đọc bảng và nhóm chưa có TLB."

## Phiên bản rút gọn (5 phút)

| Thời gian | Lệnh | Người | Giữ lại |
|---|---|---|---|
| 0:00–0:45 | `sh run.sh mlq` | Ngân | Thứ tự 1-1-2 |
| 0:45–2:00 | `sh run.sh vm` | Phú | Cùng VA, PA 0xfff giữ 65 rồi 97 |
| 2:00–2:45 | `sh run.sh prot` | Ngân | Hai dòng bị từ chối + `copy_*` |
| 2:45–3:45 | `sh run.sh async` | Phước | `queued` → `Dispatched` → `IRQ` |
| 3:45–5:00 | `sh run.sh bus` | Phước | Hai PA nguồn rời nhau, 17 và 34 |

Huyền trả lời câu hỏi về VMA trong bản rút gọn.

---

# Deliverable 4. Phân công

| Người | Phần chính | Phải trả lời được |
|---|---|---|
| Ngân | Scheduler, user/kernel | `get_mlq_proc`, `get_pcb_by_pid`, `__kmalloc`, hai hàm `copy_*`, lỗ hổng `syscall 17` |
| Huyền | Alloc, VMA, region | `__alloc`, `inc_vma_limit`, `enlist_vm_freerg_list`, ba zone SMALL/MEDIUM/LARGE |
| Phú | 5 cấp, swap, cô lập; hỗ trợ scheduler | `pt_walk_locked`, `pg_getpage`, `mm64_fifo_victim`, `free_pcb_memph` |
| Phước | DMA, mở đầu | `dma_build_runs`, `dma_submit`, `dma_handle_irqs`, `dpi_rtl_dma_copy` |

**Vì sao Ngân nhận Scheduler?** Phước đã có 3 điểm DMA, Phú có phần khó nhất của MMU, còn phần user/kernel ngắn. Theo `git blame`, `queue.c` có phần của Ngân; `sched.c` đứng tên Phú, nên Phú ngồi cạnh để trả lời câu hỏi sâu. Nếu Ngân thấy nặng, đổi Scheduler cho Huyền, vì Huyền chỉ nói 1 phút.

**Câu chuyển tiếp:**

- Ngân → Huyền: "Scheduler quyết định ai chạy. Khi chạy, process cần bộ nhớ."
- Huyền → Phú: "Hai process cùng địa chỉ ảo. Vậy dữ liệu thật nằm ở đâu?"
- Phú → Ngân: "Process không thấy nhau. Còn giữa process và kernel thì sao?"
- Ngân → Phước: "`copy_from_user` bắt CPU chép từng byte. DMA làm việc đó thay CPU."

---

# Deliverable 5. Output mong đợi và giải thích

Tất cả là **observed result**.

| Scenario | Trạng thái đầu | Sự kiện | Điều chứng minh là đúng | Thành phần |
|---|---|---|---|---|
| MLQ | Queue 138 có 2 slot, 139 có 1 | P1 hết 2 slot thì đến P2; mọi queue có việc hết slot thì reset | Thứ tự 1-1-2 khác cả RR lẫn ưu tiên tuyệt đối | `sched.c`, `timer.c` |
| Cô lập | Hai `pgd` riêng, cùng VA | Cùng ghi VA 0x1000000fff | PID 1 đọc 65, PID 2 đọc 97 | `mm64.c` |
| Swap | 2 frame RAM, 4 page cần dùng | Alloc và truy cập đuổi page cũ nhất | 6 out / 4 in, 4 page fault, cả 4 giá trị đọc lại đúng | `pg_getpage`, `MEMPHY` |
| Bảo vệ | rg1 user, rg2 kernel | READ/WRITE rg2 bị từ chối, `copy_*` chạy | 3 lệnh fail có chủ đích, byte 66 quay về đúng | `libmem.c` |
| DMA async | 1 CPU, 2 process | Lệnh trả về ngay, IRQ đến sau | Có `Dispatched` giữa `queued` và `IRQ` | `os.c`, RTL |
| DMA bus | rg3 nằm ở frame 0 và 2, frame 1 của kernel | Cắt thành 2 run | PA nguồn 0xf00 và 0x2000; đích có 17 và 34 | `dma_build_runs`, `sysbus.c` |

---

# Deliverable 6. Phương án dự phòng

Mọi phương án dưới đây đã chạy thử.

| Sự cố | Làm gì |
|---|---|
| Build thất bại | Không build tại chỗ: dùng `~/ossim-demo` đã build từ trước. Nếu thiếu `verilated.cpp`: `make os VERILATOR_ROOT=<đường dẫn>` |
| gdb không chạy | Dữ liệu và swap: `sh tests/run_swap_tests.sh` (1,8 s), chỉ `test_two_processes_same_va` và `test_small_ram_keeps_data`. Địa chỉ DMA: lệnh trace bên dưới |
| Một process không chạy | `cat golden/<tên>.log`, nói rõ đây là log đã lưu. Loader in `Loader error: file:dòng` nếu input sai |
| Swap không phát sinh | Kiểm tra dòng 2 của `demo_vm` là `8192`. Nếu vẫn lỗi, chạy `run_swap_tests.sh` |
| DMA chạy quá nhanh, không thấy `blocked` | Đúng cả về lý thuyết: DMA xong trước khi PID 1 đọc. Chạy lại, hoặc mở `golden/async.log` |
| DMA không hoàn thành hoặc callback lỗi | `./dma_testbench`: chip độc lập với OS, in `RESULT : PASS`. Khoanh vùng lỗi là chip hay phần tích hợp |
| Output khác dự kiến | So với `golden/`. Số slot khác là bình thường; giá trị `value` khác là lỗi thật, dừng và chuyển sang log |

Xem địa chỉ DMA mà không cần gdb, không sửa source (build lại khoảng 10 s):

```sh
touch src/dma_c_testbench.cpp && make os DEBUG="-g -DDMA_TRACE=1"
./os demo_dma | grep -e do_dma -e '\[DMA\]'
# do_dma: src=0xf00 dst=0x3700 len=256
# do_dma: src=0x2000 dst=0x3800 len=256
```

---

# Deliverable 7. Câu hỏi của giảng viên

**1. Vì sao cần 5 cấp?** Một bảng phẳng cho 57 bit cần 2^45 PTE × 4 byte = 128 TB mỗi process. Cây 5 cấp chỉ tạo nhánh đã dùng: demo tốn 18.488 byte. → `pt_walk_locked`, [mm64.c:98](../../src/mm64.c#L98)

**2. Một lần dịch tốn bao nhiêu lượt truy cập bộ nhớ?** 5 lượt đọc bảng cộng 1 lượt dữ liệu. Chưa có TLB nên không giảm được. `[STAT]` in `5.00 per walk`.

**3. Bảng trang nằm trong RAM mô phỏng không?** Không, nó nằm trên heap của máy host. Số lượt đọc được đếm, nhưng bảng không chiếm frame của RAM mô phỏng. Đây là đơn giản hóa.

**4. PTE chứa gì?** 32 bit: bit 31 present, bit 30 swapped, bit 28 dirty. Nếu ở RAM: FPN 16 bit thấp. Nếu ở swap: loại swap 5 bit, offset 21 bit. → `init_pte`, [mm64.c:341](../../src/mm64.c#L341)

**5. Vì sao hai process cùng VA không đụng nhau?** Mỗi process có `pgd` riêng nên cùng chỉ số dẫn tới PTE khác. Trong demo, PA 0xfff lần lượt thuộc về cả hai, dữ liệu vẫn đúng nhờ swap.

**6. Kernel có chung cho mọi process không?** Có. `krnl->mm` là một cây duy nhất, tách khỏi cây của user. CPU chọn cây theo loại lệnh.

**7. FIFO chọn nạn nhân thế nào?** Một danh sách toàn cục cho mọi process. Lấy page cũ nhất đang ở RAM và không bị DMA pin. Page kernel không bao giờ vào danh sách. → [mm64.c:698](../../src/mm64.c#L698)

**8. Sao không dùng LRU?** FIFO không cần ghi nhận mỗi lần truy cập. Nhược điểm thấy ngay trong demo: page vừa ghi vẫn bị đuổi, và FIFO có thể gặp nghịch lý Belady.

**9. VMA và region khác nhau ra sao?** VMA là vùng lớn lên bằng `sbrk`; nhóm có ba VMA theo cỡ cấp phát. Region là một lần `alloc`, được đánh chỉ số bằng `rgid`.

**10. `free` có trả frame về RAM không?** Không. Vùng ảo vào danh sách trống, gộp với vùng kề; page vẫn được ánh xạ để dùng lại. Frame chỉ trả khi process kết thúc. Đề mục 2.2.4 mô tả đúng như vậy.

**11. Nếu user đọc vùng chưa ghi thì sao?** Có thể thấy dữ liệu cũ, kể cả của process đã kết thúc, vì nhóm chưa xóa frame khi cấp lại. OS thật phải cấp page đã xóa về 0. Đây là điểm cần sửa.

**12. User có thật sự không chạm được kernel không?** Qua READ/WRITE thì không. Nhưng `syscall 17` với IO_WRITE nhận địa chỉ vật lý trực tiếp và chưa kiểm tra quyền, nên còn đường vòng. Cách sửa: chỉ cho thư viện dùng IO_READ/IO_WRITE, từ chối khi gọi từ lệnh `SYSCALL`. *Nên tự thừa nhận, đừng chờ thầy tìm ra.*

**13. Vì sao syscall truyền PID chứ không truyền PCB?** User không được đưa con trỏ cho kernel tin theo. Kernel tra PID trong `proc_registry` có lock, không thấy thì từ chối. → `get_pcb_by_pid`, `sys_mem.c`. Hạn chế: `kmalloc` và `copy_*` hiện được gọi qua hàm thư viện, chưa qua bảng syscall.

**14. Vì sao `kmalloc` cần frame liên tục?** Để thiết bị dùng địa chỉ vật lý có thể truy cập một mạch. Giá phải trả là phân mảnh ngoài: đủ frame trống nhưng rời rạc thì vẫn fail. → [libmem.c:780](../../src/libmem.c#L780)

**15. DMA lấy bus address ở đâu?** `dma_vtop` tra PTE, tính `FPN × 4096 + offset`. RAM của OS được gắn làm bank 0 của bus, nên PA chính là offset trên bus. → [libmem.c:1188](../../src/libmem.c#L1188), [os.c:917](../../src/os.c#L917)

**16. Đây là chip thật hay `memcpy`?** RTL Verilator thật. Chip đọc/ghi từng word 32 bit qua hai callback DPI; VCD có đúng 128 word cho 512 byte. Ngoại lệ: nếu độ dài không chia hết cho 4, 1–3 byte cuối do phần mềm chép, vì RTL sẽ ghi lố. Demo dùng 512 nên toàn bộ do RTL.

**17. Ngắt có phải do chip phát không?** Chân `irq` của RTL được phát luôn bằng 0 vì `intr_en` gán cứng 0. Luồng điều khiển thiết bị thấy `ch_done` rồi đưa vào hàng đợi IRQ; CPU kiểm tra giữa hai lệnh, đúng Hình 8 của đề.

**18. Đồng bộ khác bất đồng bộ thế nào ở đây?** `copy_from_user` đồng bộ: CPU chép hết rồi mới sang lệnh sau. `dma_memcpy` chỉ xếp hàng rồi trả về; dữ liệu chưa có ở đích cho đến khi nhận IRQ.

**19. Nếu bỏ đồng bộ thì hỏng gì?** Bỏ đánh dấu bận: PID 1 đọc đích trước khi DMA ghi, nhận giá trị cũ. Bỏ pin: FIFO đuổi frame, chip ghi vào page của process khác. Bỏ `memphy_lock`: hai CPU lấy cùng một frame. → [libmem.c:73](../../src/libmem.c#L73), [:1027](../../src/libmem.c#L1027)

**20. Process kết thúc khi DMA chưa xong thì sao?** Process được "park": CPU đi làm việc khác, bộ nhớ chưa trả. Handler của IRQ cuối mới dọn dẹp, nên chip không bao giờ ghi vào frame đã đổi chủ. → `dma_process_exit`, [os.c:330](../../src/os.c#L330)

**21. MLQ có bỏ đói không?** Không hoàn toàn: queue cao hết slot thì queue thấp được chạy. Nhưng prio 0 có 140 lượt, nên với tải ngắn nó trông như ưu tiên tuyệt đối, đúng như P3 trong demo. Không có aging vì đề không yêu cầu feedback.
