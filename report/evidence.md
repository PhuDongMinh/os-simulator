# Evidence for report sections 1 and 3.2

Supporting notes for `OS_Simulator_Physical_Memory_Report.docx`. This file is not a report chapter.

- **Code version:** branch `code2811-merge`, commit `34b05c4`, plus the uncommitted working-tree changes present on 2026-11-29 (listed in §1). No production code was changed while writing the report.
- **Spec:** `hk261_ossim_demacOprx.pdf` (Oct 17, 2026), §2.2, §3.2, §3.3. The two questions answered are on p. 18 (N-level paging) and p. 19 (paging vs. contiguous allocation).
- **Environment:** WSL Ubuntu, GCC 15.2.0, Verilator from `/usr/share/verilator`.

## 1. What changed since the previous report (commit `90adbef`)

| Change | Where | Effect on the report |
|---|---|---|
| macOS-style user layout: `__PAGEZERO` + SMALL (≤ 1 KiB, quantum 16 B), MEDIUM (≤ 32 KiB, 512 B), LARGE (> 32 KiB, whole pages) | `mm64.h`, `init_mm` in `mm64.c`, `liballoc`/`__alloc`/`__free` in `libmem.c` | New layout in Fig. 3.2-1; allocation flow in 3.2.3; zone cost in Table 3.2-3 (E7) |
| `inc_vma_limit` implemented: grows the zone through `SYSMEM_INC_OP`, maps only new pages, refuses to cross `vm_limit` | `mm-vm.c` | The old "stub" limitation is removed; the flow now matches spec Fig. 7 |
| LARGE zone takes physically contiguous frames first (`alloc_pages_contig`) | `mm64.c` | 3.2.3; E7 |
| Built-in statistics: `st_walks`/`st_level_reads` in `struct pt_pgd`, `mm64_pt_get_stats`, swap counters, `pcb_t.mstat`, `[STAT]` lines printed at process exit and at shutdown | `mm64.c`, `mm64-internal.h`, `libmem.c`, `os.c` | Measured counts now also come from the simulator; the root grows from 4136 B to 4152 B, so every storage number changed |
| DMA: kernel-region lookup (`dma_resolve_rg`), IRQ queue handled by a CPU at slot start (`dma_handle_irqs`), process parked instead of the CPU waiting, region-busy blocking (`LIBMEM_DMA_BUSY`) | `libmem.c`, `os.c`, `cpu.c` | Overview text and Fig. 1-1 (IRQ path) |
| Syscall trace lines in `sys_memmap` commented out | `sys_mem.c` | The old SWAP/IO log excerpt can no longer be reproduced |
| **Uncommitted:** `libfree` frees the kernel region when an id has no user region | `libmem.c` | Not discussed (kernel-memory owner's area) |
| **Uncommitted:** syscall 440 (`sys_xxxhandler.c`), ENOSYS for unknown numbers, growable scheduler queues | `syscall.c`, `syscall.tbl`, `queue.c`, `sched.c` | Only the ENOSYS message is cited (`sc2` calls syscall 101) |

Unchanged: `mm-memphy.c`, the PTE format, `pt_walk_locked` traversal, FIFO victim policy, `free_pcb_memph`. The `KERNEL_BASE_ADDR` config line is still not parsed.

## 2. Source files read

| Area | Files |
|---|---|
| Configuration and types | `include/os-cfg.h`, `include/os-mm.h`, `include/mm.h`, `include/mm64.h`, `include/common.h`, `include/libmem.h`, `src/mm64-internal.h` |
| Physical memory | `src/mm-memphy.c` |
| Page table, mapping, replacement, statistics | `src/mm64.c` |
| User/kernel memory paths, swap-in, DMA translation, teardown, `[STAT]` printing | `src/libmem.c`, `src/mm-vm.c`, `src/sys_mem.c` |
| Overview only (read, not tested in depth) | `src/os.c` (`cpu_routine`, `proc_cleanup`, DMA park/IRQ), `src/cpu.c`, `src/sched.c`, `src/syscall.c`, `include/sysbus.h` |

## 3. Unit tests (all pass)

Command, from the repository root in WSL (working tree as is):

```sh
for t in memphy mm64_pt mm64_map swap mm_teardown kmem; do sh tests/run_${t}_tests.sh; done
```

| Suite | Result | Sanitizers |
|---|---|---|
| `memphy` | 10/10 groups PASS | ASan + UBSan |
| `mm64_pt` | ALL PASS (spec index example, 5 table boundaries, two mm same pgn, `init_mm` with 3 zones) | ASan + UBSan |
| `mm64_map` | 9/9 PASS | ASan + UBSan |
| `swap` | 7/7 PASS | ASan + UBSan |
| `mm_teardown` | 3/3 PASS (the `[mm] WARNING ... 2 frame(s)` line is expected in `test_empty_and_pattern`) | ASan + UBSan |
| `kmem` | 4/4 PASS | none (the script compiles with `-O0 -Wall` only) |

## 4. Full simulator runs

The build used a copy of the working tree, so the repository was not modified:

```sh
tar --exclude=./obj --exclude=./.git --exclude=./report -cf - . | tar -xf - -C /tmp/ossim_eval2
cd /tmp/ossim_eval2 && make all
for c in os_0_mlq_paging os_1_mlq_paging os_1_mlq_paging_small_1K os_1_mlq_paging_small_4K \
         os_2_mlq_paging os_1_singleCPU_mlq_paging os_2_singleCPU_mlq_paging os_syscall; do
  ./os $c > runs/$c.log; done
```

| Config | Loaded / finished | "failed" lines | Cause |
|---|---|---|---|
| os_0_mlq_paging | 5 / 5 | 8 | `p0s` uses regions 2 and 3, which it never allocates |
| os_1_mlq_paging | 8 / 8 | 5 | Same, plus `m0s` `write 1 2 1000` (offset beyond its 100 B region) |
| os_1_mlq_paging_small_1K | 8 / 8 | 23 | RAM 2048 B = 0 frames of 4 KiB: every `alloc` fails |
| os_1_mlq_paging_small_4K | 8 / 8 | 5 | RAM = 1 frame; swapping happens |
| os_2_mlq_paging | 6 / 6 | 6 | `m2s` calls `copy_*_user` on regions that were never `kmalloc`ed |
| os_1_singleCPU_mlq_paging | 8 / 8 | 1 | `m0s` offset beyond its region |
| os_2_singleCPU_mlq_paging | 5 / 5 | 6 | Same as os_2 |
| os_syscall | 1 / 1 | 5 | RAM 2048 B (0 frames), and `sc2` calls syscall 101 (ENOSYS) |

`[STAT]` excerpts (from `os_1_mlq_paging_small_4K`; PID 1 = `p0s`):

```
[STAT] PID 1 accesses: user R/W 1/1 B, kernel R/W 0/0 B, page faults 2, DMA 0 B in 0 run(s)
[STAT] PID 1 translation: 12 page-table walk(s), 60 table read(s) (5.00 per walk, 5 levels, no TLB)
[STAT] PID 1 page table: PGD 1 + P4D 1 + PUD 1 + PMD 1 + PT 1 = 5 table(s), 18488 B (18.1 KiB); 0 page(s) in RAM, 1 in swap
[STAT] PID 3 page table: PGD 1 + P4D 0 + PUD 0 + PMD 0 + PT 0 = 1 table(s), 4152 B (4.1 KiB); ...
[STAT] TOTAL user page tables (at exit): 22 walk(s), 110 table read(s), 20 table(s), 76224 B (74.4 KiB)
[STAT] swap traffic: 5 page(s) out to swap, 3 page(s) back in
```

From `os_2_mlq_paging`:

```
[STAT] KERNEL (shared) translation: 14 page-table walk(s), 70 table read(s) (5.00 per walk, 5 levels, no TLB)
[STAT] KERNEL (shared) page table: ... = 5 table(s), 18488 B (18.1 KiB); 0 page(s) in RAM, 0 in swap
```

Across all eight logs:

- Every `translation` line with at least one walk reports `5.00 per walk` (20 lines).
- Every per-process tree ends with either 1 table (4152 B) or 5 tables (18,488 B).
- `os_syscall` reports 5 tables although its `alloc` failed: path nodes built before the frame request failed are kept, as the comment on `pt_walk_locked` says.

**How to read the walk counter:** a tree's `st_walks` counts every `pt_walk_locked` call on that tree. That includes PTE updates made while mapping, and the walks other processes make on it while scanning the global FIFO for a victim. So walks per data access cannot be derived from `[STAT]` alone (PID 1 above: 2 data accesses, 12 walks).

## 5. Measurement harness (E1–E7)

- **Source:** `report/tools/measure.c`. Run it with `sh report/tools/run_measure.sh` (WSL).
- **Build:** the script snapshots the working tree (uncommitted changes included, build outputs excluded), regenerates `src/syscalltbl.lst`, and compiles the unmodified sources plus the harness with ASan/UBSan. The run exits 0 with no leak report.

**Method:**

- **Page-table walks:** `pthread_mutex_lock` calls on a root lock (`-Wl,--wrap`). Each `pte_*`/`pt_reserve` call locks the root once per walk.
- **Data accesses:** `MEMPHY_read`/`MEMPHY_write` calls (`--wrap`), split by device.
- **Storage:** the harness walks the tree with the private layout in `mm64-internal.h`. Simulated bytes are the real `sizeof` values (root 4152, intermediate 4096, leaf 2048). Hardware bytes assume 4096 B per table.
- **Cross-check:** after E1, `mm64_pt_get_stats` reports 608 walks, equal to the harness count (600 byte accesses + 8 walks to map 4 pages), with 5.00 level reads per walk.

Raw output (abridged):

```
E1 write/read: 300 accesses each -> walks/access=1.00 data/access=1.00
E1 alloc 1 page (free RAM): walks=2
E1 built-in counters: walks=608 level_reads=3040 (5.00 per walk) tables=1+1+1+1+1 bytes=18488
E2 R=2  faults=12 corrupt=0 walks/fault=5.00  data/fault=16385.0
E2 R=8  faults=48 corrupt=0 walks/fault=11.00 data/fault=16385.0
E2 R=15 faults=90 corrupt=0 walks/fault=18.00 data/fault=16385.0   (after exit: ram_used=0 swp_used=0)
E3 1 page / contiguous 1 MiB  nodes=5   host=18488  hw=20480
E3 contiguous 2 MiB+4K        nodes=6   host=20536  hw=24576
E3 contiguous 64 MiB          nodes=37  host=84024  hw=151552
E3 sparse 64 pages / 2 MiB    nodes=68  host=147512 hw=278528
E3 sparse 64 pages / 1 GiB    nodes=131 host=405560 hw=536576
E3 sparse 64 pages / 512 GiB  nodes=194 host=663608 hw=794624
E4 p0s (liballoc 300, 300, free, 100): ptes=1 host=18488 regions rg4=[0x1130,0x125c) rg1=[0x1000,0x1064)
E4 kernel tree after kmalloc(100) at 0xff00000000000000: 1 PTE; user tree unchanged
E4 sizeof pt_pgd=4152 pt_p4d=4096 pt_pud=4096 pt_pmd=4096 pt_leaf=2048 mm_pte_t=4
E6 va=0x39ffe1d9c9abc PGD=0x3 P4D=0x13f PUD=0x1f8 PMD=0xec PT=0x1c9 off=0xabc pte=0x8000002a pa=0x2aabc nodes=5
E6 non-canonical set rc=-1; kernel VA 0xff00000000000000 -> PGD=256; swapped pte(type=1,off=77)=0x400009a1
E7 100 B   -> SMALL  [0x1000,0x1064)             block=112   PUD=0
E7 4096 B  -> MEDIUM [0x1000000000,0x1000001000) block=4096  PUD=64
E7 64 KiB  -> LARGE  [0x2000000000,0x2000010000) block=65536 PUD=128
E7 LARGE 16 pages, frames 2..17 contiguous=1
E7 tree with 3 zones: 18 PTEs, nodes=9 (1/1/3/3) host=30776 hw=36864; after exit ram_used=0
```

## 6. Spec vs. implementation differences stated in the report

1. **PTE FPN width:** the spec's FPN field is bits 0–12. MM64 uses bits 0–15, giving 256 MiB of addressable RAM.
2. **`mm_struct`:** the spec lists `pgd`/`p4d`/`pud`/`pmd`/`pt`. The implementation uses one root pointer; the other four fields are NULL placeholders.
3. **Swap copies:** the swap-in copy and the PTE updates in `pg_getpage` are called directly from `libmem`. Only the swap-out uses `SYSMEM_SWP_OP`. Eviction during allocation now runs inside the `SYSMEM_INC_OP` handler.
4. **Dirty bit:** defined but never set (`init_pte` callers pass `drt = 0`).
5. **`[KERNEL_BASE_ADDR]` config line:** not parsed. The kernel base is fixed at `0xFF00000000000000`.
6. **Page size:** 4 KiB, while the spec's Table 1 configurations use 256/512 B pages. `small_1K` and `os_syscall` (2048 B RAM) therefore have 0 frames.
7. **Device size limit:** `maxsz` is `int`, so a device cannot exceed about 2 GiB, although the swap-offset field allows 8 GiB.

## 7. Not verified / limits of the evidence

- **259 walks per fault at 256 frames:** extrapolated from the measured `R + 3` (R ≤ 15). It was not measured.
- **Data integrity inside the full simulator:** not visible in the logs any more (the IO syscall trace is commented out, and `read` does not print the value). Integrity rests on the unit tests and harness E2 (0 corrupt bytes in 150 faults).
- **Simulator `[STAT]` numbers:** from one run per configuration. Thread interleaving can change per-PID walk counts between runs; the per-walk ratio (5.00) and table sizes do not depend on it.
- **MEDIUM and LARGE zones:** no course program allocates more than 300 B, so these zones are exercised only by harness E7 and the unit tests, not by the simulator inputs.
- **Hashed/inverted page tables (Table 3.2-4):** theoretical figures (Silberschatz ch. 9). The "hardware bytes" column is a model.
- **Overview claims about scheduler, DMA IRQ handling and the system bus:** based on reading the code and on the runs completing (DMA runs and IRQs appear in the `os_2*` logs). They were not tested in isolation.
- **Reference [3]:** the Intel 5-level paging white paper is cited from memory for the 8-byte-entry / 4 KiB-table model. It was not re-fetched.
- **Report length:** 9 A4 pages in Word, longer than the 5–7 page target.
