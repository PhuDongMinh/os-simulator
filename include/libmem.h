/*
 * Copyright (C) 2025 pdnguyen of HCMC University of Technology VNU-HCM
 */

/* Sierra release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 */

#ifndef LIBMEM_H
#define LIBMEM_H

#include "common.h"

/* C linkage for C++ users (dpi_rtl.cpp, tests/check_mm64_types.py):
 * without it, these clash with the extern "C" declarations in mm.h. */
#ifdef __cplusplus
extern "C" {
#endif

#define SYSMEM_MAP_OP 1
#define SYSMEM_INC_OP 2
#define SYSMEM_SWP_OP 3
#define SYSMEM_IO_READ 4
#define SYSMEM_IO_WRITE 5

/*
 * Returned by liballoc/libfree/libread/libwrite/libkmem_copy_* when the
 * instruction touches a region that a queued DMA copy still reads or writes
 * (RAW / WAR / WAW hazard). Nothing was done: run() rewinds pc so that the
 * instruction is executed again, and the CPU blocks the PROCESS until the
 * DMA interrupt handler wakes it (dma_block); the CPU itself never waits.
 */
#define LIBMEM_DMA_BUSY 2

extern struct vm_area_struct *get_vma_by_num(struct mm_struct *mm, int vmaid);
int liballoc(struct pcb_t *, addr_t, uint32_t);
int libfree(struct pcb_t *, uint32_t);
int libread(struct pcb_t*, uint32_t, addr_t, uint32_t*);
int libwrite(struct pcb_t*, BYTE, uint32_t, addr_t);
int libkmem_malloc(struct pcb_t*, uint32_t, uint32_t);
int libkmem_free(struct pcb_t*, uint32_t);
int libkmem_copy_from_user(struct pcb_t*, uint32_t, uint32_t, uint32_t, uint32_t);
int libkmem_copy_to_user(struct pcb_t*, uint32_t, uint32_t, uint32_t, uint32_t);
int libmem_dma_memcpy(struct pcb_t*, uint32_t, uint32_t, uint32_t, uint32_t);

int __kfree(struct pcb_t *caller, int vmaid, int rgid);

/* Memory statistics (spec 3.2): accesses, page-table walks and storage.
 * print_proc_mem_stats: one process that ended (before its mm is freed);
 * print_mem_stats_summary: totals of the run, swap traffic, kernel table. */
void print_proc_mem_stats(struct pcb_t *proc);
void print_mem_stats_summary(struct krnl_t *krnl);

#ifdef __cplusplus
}
#endif

#endif /* LIBMEM_H */
