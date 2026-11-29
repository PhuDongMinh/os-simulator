/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * System Library
 * Memory Module Library libmem.c
 */

// #ifdef MM_PAGING

#include "string.h"
#include "mm64.h"
#include "syscall.h"
#include "libmem.h"
#include "dma.h"
#include <stdlib.h>
#include <stdio.h>
#include <limits.h>
#include <unistd.h>
#include <pthread.h>

/* Lock order when both are needed (libmem_dma_memcpy only):
 * mmvm_lock -> kmm_lock -> pgd->lock -> memphy_lock.
 * Never take mmvm_lock while holding kmm_lock. */
static pthread_mutex_t mmvm_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t kmm_lock = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------------
 * Regions busy with DMA (hazard tracking)
 *
 * libmem_dma_memcpy marks, for every queued run, its source region as
 * "read by the DMA" and its destination region as "written by the DMA"
 * (pcb_t.dma_rd_busy / dma_wr_busy); the DMA interrupt handler clears the
 * marks of the run (dma_unpin_cb). Until then an instruction of the process
 * must not:
 *   - read a region the DMA writes                   (RAW: stale data)
 *   - write/free/realloc a region the DMA reads      (WAR: corrupt source)
 *   - write/free/realloc a region the DMA writes     (WAW / freed target)
 * Such an instruction returns LIBMEM_DMA_BUSY without doing anything and
 * the process is blocked (os.c, dma_block) - not the CPU.
 * Two dma_memcpy never conflict: the single DMA worker runs them in order.
 * dma_busy_lock is a leaf lock (nothing is called while holding it).
 * ------------------------------------------------------------------------ */
#define DMA_SP_USER   0
#define DMA_SP_KERNEL 1

static pthread_mutex_t dma_busy_lock = PTHREAD_MUTEX_INITIALIZER;

/* Add delta to the read (write == 0) or write mark of region rgid */
static void dma_rg_mark(struct pcb_t *p, int sp, uint32_t rgid, int write, int delta)
{
  int *cnt;

  if (p == NULL || rgid >= PAGING_MAX_SYMTBL_SZ)
    return;
  pthread_mutex_lock(&dma_busy_lock);
  cnt = write ? &p->dma_wr_busy[sp][rgid] : &p->dma_rd_busy[sp][rgid];
  *cnt += delta;
  if (*cnt < 0)
    *cnt = 0;
  pthread_mutex_unlock(&dma_busy_lock);
}

/*
 * May the process access region rgid of space sp? for_write: the
 * instruction modifies or frees the region. Returns 1 (and prints why) if
 * a queued DMA run still uses it in a conflicting way, 0 otherwise.
 */
static int dma_rg_busy(struct pcb_t *p, int sp, uint32_t rgid, int for_write)
{
  int wr, rd;

  if (p == NULL || rgid >= PAGING_MAX_SYMTBL_SZ)
    return 0;
  pthread_mutex_lock(&dma_busy_lock);
  wr = p->dma_wr_busy[sp][rgid];
  rd = p->dma_rd_busy[sp][rgid];
  pthread_mutex_unlock(&dma_busy_lock);

  if (wr > 0 || (for_write && rd > 0)) {
    printf("\t[DMA] PID %2u: %s rg%u is busy (DMA %s it), the instruction waits\n",
           p->pid, sp == DMA_SP_KERNEL ? "kernel" : "user", rgid,
           wr > 0 ? "writes" : "reads");
    return 1;
  }
  return 0;
}

/*enlist_vm_freerg_list - give a free region back to its vm area
 *@mm: address space
 *@rg_elmt: free region; rg_elmt->vmaid names the area (zone) it belongs to
 *
 * The free list of the area is kept sorted by address and adjacent free
 * blocks are merged, so freed space can serve bigger requests later (no
 * creeping fragmentation inside a zone). Empty placeholder regions are
 * dropped. rg_elmt is consumed (linked in, or freed when merged).
 * Return 0, or -1 (rg_elmt not consumed) for an empty region / no area.
 */
int enlist_vm_freerg_list(struct mm_struct *mm, struct vm_rg_struct *rg_elmt)
{
  struct vm_area_struct *vma;
  struct vm_rg_struct **link, *prev = NULL, *cur;

  if (rg_elmt->rg_start >= rg_elmt->rg_end)
    return -1;
  vma = get_vma_by_num(mm, rg_elmt->vmaid);
  if (vma == NULL || vma->vm_id != (unsigned long)rg_elmt->vmaid)
    return -1;

  /* drop empty placeholders, find the sorted insertion point */
  link = &vma->vm_freerg_list;
  while ((cur = *link) != NULL) {
    if (cur->rg_start >= cur->rg_end) {
      *link = cur->rg_next;
      free(cur);
      continue;
    }
    if (cur->rg_start > rg_elmt->rg_start)
      break;
    prev = cur;
    link = &cur->rg_next;
  }
  rg_elmt->rg_next = *link;
  *link = rg_elmt;

  /* merge with the next block, then with the previous one */
  cur = rg_elmt->rg_next;
  if (cur != NULL && rg_elmt->rg_end == cur->rg_start) {
    rg_elmt->rg_end = cur->rg_end;
    rg_elmt->rg_next = cur->rg_next;
    free(cur);
  }
  if (prev != NULL && prev->rg_end == rg_elmt->rg_start) {
    prev->rg_end = rg_elmt->rg_end;
    prev->rg_next = rg_elmt->rg_next;
    free(rg_elmt);
  }
  return 0;
}

/*get_symrg_byid - get mem region by region ID
 *@mm: memory region
 *@rgid: region ID act as symbol index of variable
 *
 */
struct vm_rg_struct *get_symrg_byid(struct mm_struct *mm, int rgid)
{
  if (rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return NULL;

  return &mm->symrgtbl[rgid];
}

/* Bytes reserved for @size bytes in area @vmaid: the size rounded up to the
 * zone quantum (MM64 macOS layout, mm64.h); the size itself otherwise. */
static addr_t zone_block(int vmaid, addr_t size)
{
#ifdef MM64
  return mm64_zone_block(vmaid, size);
#else
  (void)vmaid;
  return size;
#endif
}

/*__alloc - allocate a region memory
 *@caller: caller
 *@vmaid: ID vm area (zone) to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: allocated size
 *@alloc_addr: address of allocated memory region
 *
 * The region is [start, start + size); a block of zone_block() bytes is
 * reserved for it (the rest of the quantum stays unused until free).
 * 1. first fit in the free list of the zone (space returned by free);
 * 2. otherwise raise the zone's break by the block size (syscall INC):
 *    only the pages not yet mapped are mapped, so SMALL / MEDIUM blocks
 *    share pages instead of taking one page each.
 * Return 0, or -1 if the zone is full or memory cannot be mapped (nothing
 * is recorded then).
 */
int __alloc(struct pcb_t *caller, int vmaid, int rgid, addr_t size, addr_t *alloc_addr)
{
  struct vm_rg_struct rgnode;
  struct vm_area_struct *cur_vma;
  addr_t block, old_sbrk;

  if (caller == NULL || caller->mm == NULL || size == 0 ||
      rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return -1;
  block = zone_block(vmaid, size);

  /*Allocate at the toproof */
  pthread_mutex_lock(&mmvm_lock);
  cur_vma = get_vma_by_num(caller->mm, vmaid);
  if (cur_vma == NULL)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  if (get_free_vmrg_area(caller, vmaid, block, &rgnode) == 0)
  {
    old_sbrk = rgnode.rg_start;
  }
  else
  {
    /* No free block: increase the limit of the zone to get space */
    struct sc_regs regs;

    old_sbrk = cur_vma->sbrk;
    regs.a1 = SYSMEM_INC_OP;
    regs.a2 = vmaid;
#ifdef MM64
    regs.a3 = block;
#else
    regs.a3 = PAGING_PAGE_ALIGNSZ(size);
#endif
    if (_syscall(caller->krnl, caller->pid, 17, &regs) != 0) /* SYSCALL 17 sys_memmap */
    {
      printf("[ALLOC] PID %u rg%d: no memory for %llu bytes\n",
             caller->pid, rgid, (unsigned long long)size);
      pthread_mutex_unlock(&mmvm_lock);
      return -1;
    }
  }

  caller->mm->symrgtbl[rgid].rg_start = old_sbrk;
  caller->mm->symrgtbl[rgid].rg_end = old_sbrk + size;
  caller->mm->symrgtbl[rgid].vmaid = vmaid;
  *alloc_addr = old_sbrk;

  pthread_mutex_unlock(&mmvm_lock);
  return 0;
}

/*__free - remove a region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: allocated size
 *
 */
int __free(struct pcb_t *caller, int vmaid, int rgid)
{
  (void)vmaid;                  /* the region knows its own zone */
  if (caller == NULL || caller->mm == NULL ||
      rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return -1;

  pthread_mutex_lock(&mmvm_lock);

  struct vm_rg_struct *rgnode = get_symrg_byid(caller->mm, rgid);

  if (rgnode->rg_start == 0 && rgnode->rg_end == 0)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }
  struct vm_rg_struct *freerg_node = malloc(sizeof(struct vm_rg_struct));
  if (freerg_node == NULL)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }
  /* give back the whole block reserved by __alloc */
  freerg_node->vmaid = rgnode->vmaid;
  freerg_node->rg_start = rgnode->rg_start;
  freerg_node->rg_end = rgnode->rg_start +
                        zone_block(rgnode->vmaid, rgnode->rg_end - rgnode->rg_start);
  freerg_node->rg_next = NULL;

  rgnode->rg_start = rgnode->rg_end = 0;
  rgnode->vmaid = 0;
  rgnode->rg_next = NULL;

  /*enlist the obsoleted memory region (sorted, merged with neighbours) */
  if (enlist_vm_freerg_list(caller->mm, freerg_node) != 0)
    free(freerg_node);

  pthread_mutex_unlock(&mmvm_lock);
  return 0;
}

/*liballoc - PAGING-based allocate a region memory
 *@proc:  Process executing the instruction
 *@size: allocated size
 *@reg_index: memory region ID (used to identify variable in symbole table)
 */
int liballoc(struct pcb_t *proc, addr_t size, uint32_t reg_index)
{
  addr_t  addr;

  /* re-binding the id would hide a region the DMA still uses */
  if (dma_rg_busy(proc, DMA_SP_USER, reg_index, 1))
    return LIBMEM_DMA_BUSY;

  /* macOS-style layout: the size class picks the zone (vm area) */
#ifdef MM64
  int zone = mm64_zone_of_size(size);
#else
  int zone = 0;
#endif
  int val = __alloc(proc, zone, reg_index, size, &addr);
  if (val == -1)
  {
    return -1;
  }
#ifdef MM64
  printf("[ALLOC] PID %u rg%u: %s zone [0x%llx, 0x%llx) size %llu, block %llu\n",
         proc->pid, reg_index, mm64_zone_name(zone),
         (unsigned long long)addr, (unsigned long long)(addr + size),
         (unsigned long long)size, (unsigned long long)zone_block(zone, size));
#endif
#ifdef IODUMP
#ifdef PAGETBL_DUMP
  print_pgtbl(proc, 0, -1); // print max TBL
#endif
#endif

  return val;
}

/*libfree - PAGING-based free a region memory
 *@proc: Process executing the instruction
 *@size: allocated size
 *@reg_index: memory region ID (used to identify variable in symbole table)
 */

int libfree(struct pcb_t *proc, uint32_t reg_index)
{
  /* Same lookup rule as dma_memcpy: the user region of this id first;
   * when there is none but a kernel region (kmalloc) has this id, free
   * the kernel region (instead of keeping it until the process ends). */
  if (reg_index < PAGING_MAX_SYMTBL_SZ && proc->mm != NULL &&
      !(proc->mm->symrgtbl[reg_index].rg_start != 0 &&
        proc->mm->symrgtbl[reg_index].rg_start < proc->mm->symrgtbl[reg_index].rg_end) &&
      proc->kmap_slot[reg_index] != -1)
  {
    /* the DMA may still read or write that kernel region */
    if (dma_rg_busy(proc, DMA_SP_KERNEL, reg_index, 1))
      return LIBMEM_DMA_BUSY;
    return (libkmem_free(proc, reg_index) == 0) ? 0 : -1;
  }

  /* the freed range could be reallocated while the DMA still uses it */
  if (dma_rg_busy(proc, DMA_SP_USER, reg_index, 1))
    return LIBMEM_DMA_BUSY;

#ifdef MM64
  /* remembered for the log line: __free clears the region */
  struct vm_rg_struct old = {0};
  if (reg_index < PAGING_MAX_SYMTBL_SZ)
    old = proc->mm->symrgtbl[reg_index];
#endif
  int val = __free(proc, 0, reg_index);
  if (val == -1)
  {
    return -1;
  }
#ifdef MM64
  printf("[FREE]  PID %u rg%u: %s zone [0x%llx, 0x%llx) back to the zone free list\n",
         proc->pid, reg_index, mm64_zone_name(old.vmaid),
         (unsigned long long)old.rg_start, (unsigned long long)old.rg_end);
#endif
#ifdef IODUMP
#ifdef PAGETBL_DUMP
  print_pgtbl(proc, 0, -1); // print max TBL
#endif
#endif
  return 0;//val;
}

#ifdef MM64
static struct memphy_struct *swap_dev_of(struct krnl_t *krnl, addr_t typ);
#endif

/*pg_getpage - get the page in ram
 *@mm: address space (must be caller->mm; NULL means caller->mm)
 *@pgn: page number
 *@fpn: return FPN
 *@caller: caller
 *
 * Make page @pgn of the caller's user space resident and return its frame.
 * - PRESENT: nothing to do.
 * - SWAPPED: swap-in.  A free RAM frame is used if there is one; otherwise
 *   the oldest evictable page of the global FIFO krnl->fifo_pgn (any
 *   process; mm64_fifo_victim: resident, not DMA-pinned) is copied to the
 *   active swap with syscall SYSMEM_SWP_OP, its owner's PTE marked swapped,
 *   and its frame reused.  The target is then copied in from its own swap
 *   device, mapped, its swap slot released and it enters the FIFO.
 * - Never mapped (PTE without PRESENT/SWAPPED, e.g. 0): -1, invalid access.
 * Kernel memory is never paged (its own path, __read/__write_kernel_mem):
 * any other mm is refused.  On failure the target page and the FIFO are
 * unchanged.  Caller holds mmvm_lock.
 */
int pg_getpage(struct mm_struct *mm, addr_t pgn, int *fpn, struct pcb_t *caller)
{
#ifdef MM64
  if (caller == NULL || caller->krnl == NULL || caller->krnl->mram == NULL ||
      fpn == NULL)
    return -1;
  if (mm == NULL)
    mm = caller->mm;
  if (mm == NULL || mm != caller->mm)
    return -1;

  struct krnl_t *krnl = caller->krnl;
  struct memphy_struct *ram = krnl->mram;
  addr_t pte = pte_get_entry(mm, pgn, caller);

  if (PAGING_PAGE_PRESENT(pte) && !(pte & PAGING_PTE_SWAPPED_MASK)) {
    *fpn = (int)PAGING_FPN(pte);
    return 0;
  }
  if (!(pte & PAGING_PTE_SWAPPED_MASK))
    return -1;                                  /* never mapped */

  /* Page is not online, make it actively living */
  struct memphy_struct *src = swap_dev_of(
      krnl, GETVAL(pte, PAGING_PTE_SWPTYP_MASK, PAGING_PTE_SWPTYP_LOBIT));
  addr_t srcoff = PAGING_PTE_SWP(pte);
  addr_t tgtfpn;
  if (src == NULL)
    return -1;

  if (MEMPHY_get_freefp(ram, &tgtfpn) != 0) {
    /* RAM full: evict a victim to the active swap */
    addr_t vicfpn, swpfpn;
    struct pgn_t **link = mm64_fifo_victim(&krnl->fifo_pgn, &vicfpn);
    if (link == NULL || krnl->active_mswp == NULL ||
        MEMPHY_get_freefp(krnl->active_mswp, &swpfpn) != 0)
      return -1;                                /* nothing changed */

    /* SWP(vicfpn -> swpfpn) through SYSCALL 17 sys_memmap */
    struct sc_regs regs;
    regs.a1 = SYSMEM_SWP_OP;
    regs.a2 = vicfpn;
    regs.a3 = swpfpn;
    if (_syscall(krnl, caller->pid, 17, &regs) != 0) {
      MEMPHY_put_freefp(krnl->active_mswp, swpfpn);
      return -1;                                /* victim still resident */
    }

    /* Commit the victim (maybe another process's page): it now lives in
     * swap, its frame is ours */
    struct pgn_t *vic = *link;
    *link = vic->pg_next;
    pte_set_swap_mm(vic->owner, vic->pgn, (int)krnl->active_mswp_id, swpfpn);
    mm64_stat_swap(1);
    free(vic);
    tgtfpn = vicfpn;
  }

  /* Copy the target in, then map it.  On failure the frame goes back to
   * RAM and the target stays in swap (its slot is kept). */
  if (__swap_cp_page(src, srcoff, ram, tgtfpn) != 0 ||
      pte_set_fpn(mm, pgn, tgtfpn, caller) != 0) {
    MEMPHY_put_freefp(ram, tgtfpn);
    return -1;
  }
  MEMPHY_put_freefp(src, srcoff);               /* swap slot is free again */
  mm64_stat_swap(0);
  caller->mstat.page_faults++;
  if (enlist_pgn_node(&krnl->fifo_pgn, pgn) == 0)
    krnl->fifo_pgn->owner = mm;
  else
    printf("[mm] WARNING: page %llu is resident but not in the FIFO\n",
           (unsigned long long)pgn);

  *fpn = (int)tgtfpn;
  return 0;
#else
  (void)mm; (void)pgn; (void)fpn; (void)caller;
  return -1;                                    /* 32-bit paging: mm.c */
#endif
}

/*pg_getval - read value at given offset
 *@mm: memory region
 *@addr: virtual address to acess
 *@value: value
 *
 */
int pg_getval(struct mm_struct *mm, addr_t addr, BYTE *data, struct pcb_t *caller)
{
#ifdef MM64
  addr_t pgn = addr >> PAGING64_ADDR_PT_SHIFT;
  int off = (addr_t)addr & (PAGING64_PAGESZ - 1);
#else
  addr_t pgn = PAGING_PGN(addr);
  int off = PAGING_OFFST(addr);
#endif
  int fpn;

  if (pg_getpage(mm, pgn, &fpn, caller) != 0)
    return -1; /* invalid page access */

//int phyaddr = ...
#ifdef MM64
  int phyaddr = (fpn << PAGING64_ADDR_PT_SHIFT) + off;
#else
  int phyaddr = (fpn << PAGING_ADDR_FPN_LOBIT) + off;
#endif

  struct sc_regs regs;
  regs.a1 = SYSMEM_IO_READ;
  regs.a2 = phyaddr;
  regs.a3 = 0;
  if (_syscall(caller->krnl, caller->pid, 17, &regs) != 0)
    return -1;
  *data = (BYTE)regs.a3;
  caller->mstat.user_reads++;

  return 0;
}

/*pg_setval - write value to given offset
 *@mm: memory region
 *@addr: virtual address to acess
 *@value: value
 *
 */
int pg_setval(struct mm_struct *mm, addr_t addr, BYTE value, struct pcb_t *caller)
{
#ifdef MM64
  addr_t pgn = addr >> PAGING64_ADDR_PT_SHIFT;
  int off = (addr_t)addr & (PAGING64_PAGESZ - 1);
#else
  addr_t pgn = PAGING_PGN(addr);
  int off = PAGING_OFFST(addr);
#endif
  int fpn;

  /* Get the page to MEMRAM, swap from MEMSWAP if needed */
  if (pg_getpage(mm, pgn, &fpn, caller) != 0)
    return -1; /* invalid page access */

#ifdef MM64
  int phyaddr = (fpn << PAGING64_ADDR_PT_SHIFT) + off;
#else
  int phyaddr = (fpn << PAGING_ADDR_FPN_LOBIT) + off;
#endif
  struct sc_regs regs;
  regs.a1 = SYSMEM_IO_WRITE;
  regs.a2 = phyaddr;
  regs.a3 = value;
  if (_syscall(caller->krnl, caller->pid, 17, &regs) != 0)
    return -1;
  caller->mstat.user_writes++;

  return 0;
}

/*__read - read value in region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@offset: offset to acess in memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: allocated size
 *
 */
int __read(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE *data)
{
  if (caller == NULL || caller->mm == NULL || data == NULL) return -1;
  pthread_mutex_lock(&mmvm_lock);

  /* 1. NGaN TRUY CẬP KERNEL: Bắt buộc lấy thông tin vùng nhớ từ caller->mm (User Space) */
  struct vm_rg_struct *currg = get_symrg_byid(caller->mm, rgid);
  struct vm_area_struct *cur_vma = get_vma_by_num(caller->mm, vmaid);

  /* 2. Kiểm tra tính hợp lệ (Tránh con trỏ rác hoặc vùng nhớ chưa cấp phát) */
  if (currg == NULL || cur_vma == NULL || currg->rg_start == 0 || currg->rg_start >= currg->rg_end) {
    printf("[User Read] Lỗi Bảo Mật: Vùng nhớ (rgid=%d) không hợp lệ.\n", rgid);
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  /* 3. Kiểm tra tràn viền (Out-of-bounds) chống tràn số nguyen không dấu */
  if (offset >= (currg->rg_end - currg->rg_start)) {
    printf("[User Read] Lỗi: Offset vượt quá giới hạn vùng nhớ.\n");
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  /* 4. Kiểm tra dải địa chỉ Canonical User Space (Chặn __PAGEZERO và Kernel Space) */
  addr_t vaddr = currg->rg_start + offset;
  if (vaddr < USER_SPACE_START || vaddr > USER_SPACE_END) {
    printf("[User Read] Lỗi Bảo Mật: Địa chỉ ảo không thuộc User Space.\n");
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  /* 5. Truy cập vật lý thông qua bảng phân trang của User (caller->mm) */
  int ret = pg_getval(caller->mm, vaddr, data, caller);

  pthread_mutex_unlock(&mmvm_lock);
  return ret;
}

/*libread - PAGING-based read a region memory */
int libread(
    struct pcb_t *proc, // Process executing the instruction
    uint32_t source,    // Index of source register
    addr_t offset,    // Source address = [source] + [offset]
    uint32_t* destination)
{
  BYTE data;

  /* RAW: the DMA has not written the region yet */
  if (dma_rg_busy(proc, DMA_SP_USER, source, 0))
    return LIBMEM_DMA_BUSY;
printf("%s:%d\n",__func__,__LINE__);
  int val = __read(proc, 0, source, offset, &data);

  if (val == 0)
    *destination = data;
#ifdef IODUMP
#ifdef PAGETBL_DUMP
  print_pgtbl(proc, 0, -1); // print max TBL
#endif
#endif

  return val;
}

/*__write - write a region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@offset: offset to acess in memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: allocated size
 *
 */
int __write(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE value)
{
  if (caller == NULL || caller->mm == NULL) return -1;
  pthread_mutex_lock(&mmvm_lock);
  
  /* 1. NGaN TRUY CẬP KERNEL: Bắt buộc lấy thông tin vùng nhớ từ caller->mm (User Space) */
  struct vm_rg_struct *currg = get_symrg_byid(caller->mm, rgid);
  struct vm_area_struct *cur_vma = get_vma_by_num(caller->mm, vmaid);

  if (currg == NULL || cur_vma == NULL || currg->rg_start == 0 || currg->rg_start >= currg->rg_end) /* Invalid memory identify */
  {
    printf("[User Write] Lỗi Bảo Mật: Vùng nhớ (rgid=%d) không hợp lệ.\n", rgid);
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  /* 3. Kiểm tra tràn viền */
  if (offset >= (currg->rg_end - currg->rg_start))
  {
    printf("[User Write] Lỗi: Offset vượt quá giới hạn vùng nhớ.\n");
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  addr_t vaddr = currg->rg_start + offset;

  /* 4. Chốt chặn phân quyền: Cấm truy cập __PAGEZERO (< 0x1000) và Kernel Space (>= 0xFF00...) */
  if (vaddr < USER_SPACE_START || vaddr > USER_SPACE_END)
  {
    printf("[User Write] Lỗi Bảo Mật: Địa chỉ 0x%lx nằm ngoài User Space.\n", (unsigned long)vaddr);
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  /* 5. Ghi vật lý thông qua bảng phân trang của User (caller->mm) */
  int ret = pg_setval(caller->mm, vaddr, value, caller);

  pthread_mutex_unlock(&mmvm_lock);
  return ret;
}

/*libwrite - PAGING-based write a region memory */
int libwrite(
    struct pcb_t *proc,   // Process executing the instruction
    BYTE data,            // Data to be wrttien into memory
    uint32_t destination, // Index of destination register
    addr_t offset)
{
  /* WAR / WAW with a queued DMA copy */
  if (dma_rg_busy(proc, DMA_SP_USER, destination, 1))
    return LIBMEM_DMA_BUSY;

  int val = __write(proc, 0, destination, offset, data);
  if (val == -1)
  {
    return -1;
  }
#ifdef IODUMP
#ifdef PAGETBL_DUMP
  print_pgtbl(proc, 0, -1); // print max TBL
#endif
#endif

  return val;
}

/* Hàm hỗ trợ: Tìm và lấy N frame vật lý liên tục từ MEMPHY (RAM).
 * Đi qua MEMPHY_get_freefp_range: giữ memphy_lock và chuyển node sang
 * used_fp_list, nhờ vậy MEMPHY_put_freefp mới trả frame về được.
 * Không sửa free_fp_list trực tiếp. */
int MEMPHY_get_freefp_contig(struct memphy_struct *mp, int num_pages, int *ret_fpn)
{
  addr_t first;
  if (ret_fpn == NULL) return -1;

  /* maxsz is int, so every valid FPN also fits in int. */
  if (MEMPHY_get_freefp_range(mp, num_pages, &first) != 0) return -1;
  *ret_fpn = (int)first;
  return 0;
}

/*libkmem_malloc- alloc region memory in kmem
 *@caller: caller
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: memory size
 */

int libkmem_malloc(struct pcb_t * caller, uint32_t size, uint32_t reg_index)
{
  addr_t  addr;
  int val = __kmalloc(caller, 0, reg_index, size, &addr);
  if (val != 0) return -1; // Cấp phát thất bại
  return 0; 
}


/* Map one kernel page @pgn -> RAM frame @fpn. kmm_lock held. 0 / -1. */
static int kmem_map_page(struct pcb_t *caller, addr_t pgn, addr_t fpn)
{
#ifdef MM64
  return pte_set_fpn(caller->krnl->mm, pgn, fpn, caller);
#else
  if (pgn >= PAGING_MAX_PGN)
    return -1;
  caller->krnl->krnl_pgd[pgn] =
      ((uint32_t)fpn << PAGING_PTE_FPN_LOBIT) | PAGING_PTE_PRESENT_MASK;
  return 0;
#endif
}

/* Clear the kernel PTE of @pgn (does not release the frame). kmm_lock held. */
static void kmem_unmap_page(struct pcb_t *caller, addr_t pgn)
{
#ifdef MM64
  pte_clear_entry(caller->krnl->mm, pgn, caller);
#else
  if (pgn < PAGING_MAX_PGN)
    caller->krnl->krnl_pgd[pgn] = 0;
#endif
}

/* Return @fpn to RAM; a failure means the frame was not checked out, i.e.
 * a frame-accounting bug somewhere: report it instead of hiding it. */
static void kmem_put_frame(struct pcb_t *caller, addr_t fpn)
{
  if (MEMPHY_put_freefp(caller->krnl->mram, fpn) != 0)
    printf("[kmem] WARNING: pid %u cannot return frame %llu to RAM\n",
           caller->pid, (unsigned long long)fpn);
}

/*kmalloc - alloc region memory in kmem
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: memory size
 *@alloc_addr: allocated address
 *
 * Kernel memory: physically CONTIGUOUS frames (MEMPHY_get_freefp_range),
 * mapped in the shared kernel mm, never put in the FIFO (never swapped).
 * Either everything succeeds or nothing changes (frames, PTEs, vma, tables).
 */
addr_t __kmalloc(struct pcb_t *caller, int vmaid, int rgid, addr_t size, addr_t *alloc_addr)
{
  if (caller == NULL || caller->krnl == NULL || caller->krnl->mm == NULL ||
      caller->krnl->mram == NULL || alloc_addr == NULL ||
      rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ || size == 0)
    return -1;

  struct mm_struct *kmm = caller->krnl->mm;

  /* Page-aligned size; reject sizes whose alignment overflows or whose page
   * count does not fit in int (MEMPHY_get_freefp_range takes an int). */
  addr_t aligned_sz = OS_PAGE_ALIGN(size);
  if (aligned_sz < size || aligned_sz / OS_PAGESZ > (addr_t)INT_MAX)
    return -1;
  int num_pages = (int)(aligned_sz / OS_PAGESZ);

  pthread_mutex_lock(&kmm_lock);

  /* 1. rgid of the process must not already hold a kernel region */
  if (caller->kmap_slot[rgid] != -1) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  /* 2. Free slot in the shared kernel symbol table */
  int kslot = -1;
  for (int s = 0; s < PAGING_MAX_SYMTBL_SZ; s++) {
    if (kmm->symrgtbl[s].rg_start == 0 && kmm->symrgtbl[s].rg_end == 0) {
      kslot = s;
      break;
    }
  }
  struct vm_area_struct *cur_vma = get_vma_by_num(kmm, vmaid);
  if (kslot == -1 || cur_vma == NULL) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  /* 3. Choose the virtual range, but do NOT commit it yet:
   *    a) first fit in the free-region list (space returned by __kfree);
   *    b) otherwise grow the kernel vma at its break. init_mm() leaves the
   *       kernel free list with one EMPTY region, so (b) is the normal path. */
  struct vm_rg_struct *hole = NULL;
  addr_t vaddr = 0;
  for (struct vm_rg_struct *rgit = cur_vma->vm_freerg_list; rgit != NULL;
       rgit = rgit->rg_next) {
    addr_t cand = OS_PAGE_ALIGN(rgit->rg_start);
    if (cand >= rgit->rg_start && cand >= KERNEL_SPACE_START &&
        cand <= rgit->rg_end && rgit->rg_end - cand >= aligned_sz) {
      hole = rgit;
      vaddr = cand;
      break;
    }
  }
  if (hole == NULL) {
    addr_t brk = OS_PAGE_ALIGN(cur_vma->sbrk);
    /* stay in kernel space; strict '<' keeps vaddr + aligned_sz from
     * wrapping to 0 at the very top of the address space */
    if (brk < cur_vma->sbrk || brk < KERNEL_SPACE_START ||
        KERNEL_SPACE_END - brk < aligned_sz) {
      pthread_mutex_unlock(&kmm_lock);
      return -1;
    }
    vaddr = brk;
  }

  /* 4. Contiguous physical frames (memphy moves them to used_fp_list) */
  addr_t start_fpn = 0;
  if (MEMPHY_get_freefp_range(caller->krnl->mram, num_pages, &start_fpn) != 0) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  /* 5. Map every page. pte_set_fpn can fail (lazy table allocation):
   *    then undo the PTEs already written and return all frames. */
  int mapped = 0;
  while (mapped < num_pages &&
         kmem_map_page(caller, OS_VADDR_PGN(vaddr + (addr_t)mapped * OS_PAGESZ),
                       start_fpn + (addr_t)mapped) == 0)
    mapped++;

  if (mapped < num_pages) {
    for (int i = 0; i < mapped; i++)
      kmem_unmap_page(caller, OS_VADDR_PGN(vaddr + (addr_t)i * OS_PAGESZ));
    for (int i = 0; i < num_pages; i++)
      kmem_put_frame(caller, start_fpn + (addr_t)i);
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  /* 6. Commit: nothing can fail from here on */
  if (hole != NULL) {
    hole->rg_start = vaddr + aligned_sz;
  } else {
    cur_vma->sbrk = vaddr + aligned_sz;
    if (cur_vma->vm_end < cur_vma->sbrk)
      cur_vma->vm_end = cur_vma->sbrk;
  }

  /* Exact bounds [vaddr, vaddr + size) so copy_from/to_user check precisely */
  kmm->symrgtbl[kslot].rg_start = vaddr;
  kmm->symrgtbl[kslot].rg_end = vaddr + size;
  kmm->symrgtbl[kslot].rg_next = NULL;
  caller->kmap_slot[rgid] = kslot;
  *alloc_addr = vaddr;

  printf("[Kernel__kmalloc] Thành công: Size = %llu bytes, VAddr = %llu, Physical Start Frame = %llu\n",
         (unsigned long long)size,
         (unsigned long long)vaddr,
         (unsigned long long)start_fpn);

  pthread_mutex_unlock(&kmm_lock);
  return 0;
}

int __kfree(struct pcb_t *caller, int vmaid, int rgid)
{
  if (caller == NULL || caller->krnl == NULL || caller->krnl->mm == NULL ||
      rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return -1;

  pthread_mutex_lock(&kmm_lock);

  int kslot = caller->kmap_slot[rgid];
  if (kslot < 0 || kslot >= PAGING_MAX_SYMTBL_SZ) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  struct vm_rg_struct *rgnode = get_symrg_byid(caller->krnl->mm, kslot);
  if (rgnode == NULL || rgnode->rg_start == 0 || rgnode->rg_start >= rgnode->rg_end) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  addr_t aligned_sz = OS_PAGE_ALIGN(rgnode->rg_end - rgnode->rg_start);
  int num_pages = (int)(aligned_sz / OS_PAGESZ);

  /* Return each frame (via MEMPHY_put_freefp only), then clear its PTE */
  for (int i = 0; i < num_pages; i++) {
    addr_t pgn = OS_VADDR_PGN(rgnode->rg_start + (addr_t)i * OS_PAGESZ);
#ifdef MM64
    addr_t pte = pte_get_entry(caller->krnl->mm, pgn, caller);
#else
    uint32_t pte = (pgn < PAGING_MAX_PGN) ? caller->krnl->krnl_pgd[pgn] : 0;
#endif
    if (PAGING_PAGE_PRESENT(pte))
      kmem_put_frame(caller, PAGING_FPN(pte));
    kmem_unmap_page(caller, pgn);
  }

  /* Give the virtual range back to the kernel vma for reuse by __kmalloc */
  struct vm_rg_struct *freerg_node = malloc(sizeof(struct vm_rg_struct));
  if (freerg_node != NULL) {
    freerg_node->vmaid = 0;     /* the kernel has one area */
    freerg_node->rg_start = rgnode->rg_start;
    freerg_node->rg_end = rgnode->rg_start + aligned_sz;
    freerg_node->rg_next = NULL;
    if (enlist_vm_freerg_list(caller->krnl->mm, freerg_node) != 0)
      free(freerg_node);
  } else {
    /* frames and PTEs are released; only this virtual range is lost */
    printf("[kmem] WARNING: cannot record the freed kernel range\n");
  }

  rgnode->rg_start = rgnode->rg_end = 0;
  rgnode->rg_next = NULL;
  caller->kmap_slot[rgid] = -1;

  printf("[Kernel__kfree] Thành công: pid=%d rgid=%d kslot=%d pages=%d\n",
         caller->pid, rgid, kslot, num_pages);
  
  pthread_mutex_unlock(&kmm_lock);
  return 0;
}

/*libkmem_free - OS level management kmem free
 *@caller: caller
 *@reg_index: memory region ID
 */
int libkmem_free(struct pcb_t *caller, uint32_t reg_index)
{
  int val = __kfree(caller, 0, reg_index);
  if (val != 0) return -1;
  return 0; 
}

/* ------------------------------------------------------------------------
 * DMA memcpy support
 *
 * libmem_dma_memcpy() turns "copy SIZE bytes at OFFSET from region SRC to
 * region DST" into a list of PHYSICAL copies and queues them for the DMA
 * worker (dma_submit). It returns as soon as they are queued: the process
 * does not wait for the copy.
 *
 *  - SRC and DST are region ids of the calling process: a user region
 *    (alloc) or, when the id has no user region, a kernel region (kmalloc),
 *    so user<->kernel and kernel<->kernel copies work (see dma_resolve_rg).
 *  - Both regions must exist and OFFSET + SIZE must fit in both.
 *  - A copy is cut at every page boundary of the source and of the
 *    destination (consecutive virtual pages may sit in distant frames);
 *    cuts that turn out to be physically contiguous on both sides are
 *    merged back, so one RTL run covers as much as possible.
 *  - Every page involved must be in RAM. A page that is swapped out makes
 *    the instruction fail (swap-in is not done here).
 *  - The frames of every queued copy are PINNED until the DMA completes, so
 *    the page replacement code must not evict a frame for which
 *    dma_frame_pinned() is true.
 * ------------------------------------------------------------------------ */
#ifdef MM64
#define DMA_PAGESZ ((addr_t)PAGING64_PAGESZ)
#else
#define DMA_PAGESZ ((addr_t)PAGING_PAGESZ)
#endif

/* Frames a PTE can address: MM64 has a 16-bit FPN (65536 frames = 256 MiB,
 * os.c clamps the RAM to that); the 32-bit layout a 13-bit one (8192). */
#ifdef MM64
#define DMA_MAX_FRAMES ((addr_t)PAGING64_MAX_RAM_FRAMES)
#else
#define DMA_MAX_FRAMES 8192
#endif
/* More than the RAM can hold, so such a copy could not be fully resident */
#define DMA_MAX_COPY (DMA_MAX_FRAMES * DMA_PAGESZ)
/* Longest single RTL transfer. dpi_rtl_dma_copy() gives up after 100000
 * cycles, which the RTL reaches near 32 KiB; contiguous pages (LARGE zone)
 * are merged into runs of at most this length. */
#define DMA_MAX_RUN ((addr_t)16 * 1024)

struct dma_run {
  addr_t src;                   /* physical */
  addr_t dst;                   /* physical */
  addr_t len;
};

struct dma_ctx {                /* what one queued run holds until its IRQ */
  addr_t sfirst, slast;         /* pinned frames */
  addr_t dfirst, dlast;
  struct pcb_t *proc;           /* owner of the busy marks; a process is
                                 * released only after all its IRQs */
  uint32_t src, dst;            /* region ids marked busy */
  int ssp, dsp;                 /* their spaces (DMA_SP_USER / _KERNEL) */
};

static unsigned dma_pin_count[DMA_MAX_FRAMES];
static pthread_mutex_t dma_pin_lock = PTHREAD_MUTEX_INITIALIZER;

static void dma_pin_range(addr_t first, addr_t last, int delta)
{
  addr_t f;

  pthread_mutex_lock(&dma_pin_lock);
  for (f = first; f <= last && f < DMA_MAX_FRAMES; f++)
  {
    if (delta > 0)
      dma_pin_count[f]++;
    else if (dma_pin_count[f] > 0)
      dma_pin_count[f]--;
  }
  pthread_mutex_unlock(&dma_pin_lock);
}

/* Is frame fpn in use by a queued or running DMA copy? (for page replacement) */
int dma_frame_pinned(uint64_t fpn)
{
  int pinned = 0;

  if (fpn < DMA_MAX_FRAMES)
  {
    pthread_mutex_lock(&dma_pin_lock);
    pinned = dma_pin_count[fpn] > 0;
    pthread_mutex_unlock(&dma_pin_lock);
  }
  return pinned;
}

static void dma_run_frames(const struct dma_run *r, struct dma_ctx *c)
{
  c->sfirst = r->src / DMA_PAGESZ;
  c->slast = (r->src + r->len - 1) / DMA_PAGESZ;
  c->dfirst = r->dst / DMA_PAGESZ;
  c->dlast = (r->dst + r->len - 1) / DMA_PAGESZ;
}

static void dma_pin_run(const struct dma_run *r, int delta)
{
  struct dma_ctx c;

  dma_run_frames(r, &c);
  dma_pin_range(c.sfirst, c.slast, delta);
  dma_pin_range(c.dfirst, c.dlast, delta);
}

/* Completion of a queued run: called by the DMA interrupt handler
 * (dma_handle_irqs, on a CPU thread) once the run's IRQ is handled */
static void dma_unpin_cb(void *ctx, int status)
{
  struct dma_ctx *c = (struct dma_ctx *)ctx;

  (void)status;
  dma_pin_range(c->sfirst, c->slast, -1);
  dma_pin_range(c->dfirst, c->dlast, -1);
  /* the regions are free for the process again (the handler then wakes
   * the process if it was blocked on them) */
  dma_rg_mark(c->proc, c->ssp, c->src, 0, -1);
  dma_rg_mark(c->proc, c->dsp, c->dst, 1, -1);
  free(c);
}

/*
 * A dma_memcpy operand: a region of the caller's user space or a kernel
 * region the caller obtained with kmalloc. Region ids are looked up in this
 * order:
 *   1. the user symbol table caller->mm->symrgtbl[rgid];
 *   2. otherwise the kernel region caller->kmap_slot[rgid] -> krnl->mm.
 * So "dma_memcpy 1 2 0 4" after "alloc 100 1" and "kmalloc 200 2" copies
 * user region 1 into kernel region 2. The DMA is a kernel device: it may
 * reach kernel memory, unlike the user READ/WRITE instructions.
 */
struct dma_rg {
  struct mm_struct *mm;         /* address space whose page table maps it */
  addr_t start;                 /* virtual, [start, end) */
  addr_t end;
  int kernel;                   /* 1: kernel region, 0: user region */
};

/*
 * Page table lookup used to translate addresses: returns the PTE of page
 * pgn in address space mm (the caller's own mm, or the shared kernel mm).
 * It is a hook so that tests can substitute it.
 * MM64: pte_get_entry() walks the five-level tree (a missing path reads as
 * 0, i.e. "not in RAM"). Safe under mmvm_lock/kmm_lock (-> pgd->lock).
 * 32-bit layout: kernel pages are read from krnl_pgd; user pages still need
 * -DDMA_REAL_PTE, without it every user lookup fails and dma_memcpy is
 * refused instead of copying garbage.
 */
static int dma_pte_default(struct pcb_t *caller, struct mm_struct *mm,
                           addr_t pgn, addr_t *pte)
{
  if (caller == NULL || mm == NULL)
    return -1;
#ifdef MM64
  *pte = pte_get_entry(mm, pgn, caller);
  return 0;
#else
  if (caller->krnl != NULL && mm == caller->krnl->mm)
  {
    if (caller->krnl->krnl_pgd == NULL || pgn >= PAGING_MAX_PGN)
      return -1;
    *pte = caller->krnl->krnl_pgd[pgn];
    return 0;
  }
#if defined(DMA_REAL_PTE)
  *pte = pte_get_entry(mm, pgn, caller);
  return 0;
#else
  (void)pgn;
  (void)pte;
  return -1;
#endif
#endif
}

static int (*dma_pte_lookup)(struct pcb_t *, struct mm_struct *, addr_t, addr_t *) =
    dma_pte_default;

/* Replace the page table lookup (used by tests); NULL restores the default */
void dma_set_pte_lookup(int (*fn)(struct pcb_t *, struct mm_struct *, addr_t, addr_t *))
{
  dma_pte_lookup = (fn != NULL) ? fn : dma_pte_default;
}

/*
 * Find region rgid of the caller (user first, then kernel; see struct
 * dma_rg). mmvm_lock and kmm_lock held. 0, or -1 if no such region.
 */
static int dma_resolve_rg(struct pcb_t *caller, uint32_t rgid, struct dma_rg *out)
{
  struct vm_rg_struct *rg = &caller->mm->symrgtbl[rgid];
  int kslot;

  if (rg->rg_start != 0 && rg->rg_start < rg->rg_end)
  {
    if (rg->rg_start < USER_SPACE_START || rg->rg_end - 1 > USER_SPACE_END)
      return -1;
    out->mm = caller->mm;
    out->start = rg->rg_start;
    out->end = rg->rg_end;
    out->kernel = 0;
    return 0;
  }

  kslot = caller->kmap_slot[rgid];
  if (kslot < 0 || kslot >= PAGING_MAX_SYMTBL_SZ || caller->krnl->mm == NULL)
    return -1;
  rg = &caller->krnl->mm->symrgtbl[kslot];
  if (rg->rg_start == 0 || rg->rg_start >= rg->rg_end ||
      rg->rg_start < KERNEL_SPACE_START || rg->rg_end - 1 > KERNEL_SPACE_END)
    return -1;
  out->mm = caller->krnl->mm;
  out->start = rg->rg_start;
  out->end = rg->rg_end;
  out->kernel = 1;
  return 0;
}

/* Virtual address va of region r -> physical offset in RAM.
 * mmvm_lock and kmm_lock held. */
static int dma_vtop(struct pcb_t *caller, const struct dma_rg *r, addr_t va, addr_t *pa)
{
  addr_t pgn = va / DMA_PAGESZ;
  addr_t pte = 0;
  addr_t fpn;
  addr_t nframes;

  if (dma_pte_lookup(caller, r->mm, pgn, &pte) != 0)
  {
    printf("libmem_dma_memcpy: page table lookup is not available\n");
    return -1;
  }
  if (!PAGING_PAGE_PRESENT(pte) || (pte & PAGING_PTE_SWAPPED_MASK))
  {
    printf("libmem_dma_memcpy: %s page %llu is not in RAM\n",
           r->kernel ? "kernel" : "user", (unsigned long long)pgn);
    return -1;
  }

  fpn = GETVAL(pte, PAGING_PTE_FPN_MASK, PAGING_PTE_FPN_LOBIT);
  nframes = (addr_t)(caller->krnl->mram->maxsz / (int)DMA_PAGESZ);
  if (fpn >= nframes || fpn >= DMA_MAX_FRAMES)
  {
    printf("libmem_dma_memcpy: frame %llu of page %llu is outside the RAM\n",
           (unsigned long long)fpn, (unsigned long long)pgn);
    return -1;
  }

  *pa = fpn * DMA_PAGESZ + va % DMA_PAGESZ;
  return 0;
}

/* Append run r to the list and pin its frames */
static void dma_add_run(struct dma_run *runs, int *nruns, const struct dma_run *r)
{
  runs[*nruns] = *r;
  (*nruns)++;
  dma_pin_run(r, +1);
}

/*
 * Build the list of physical runs for the copy of srg -> drg. On failure
 * nothing stays pinned. mmvm_lock (user page tables, symrgtbl) and kmm_lock
 * (kernel regions) must be held.
 */
static int dma_build_runs(struct pcb_t *caller, const struct dma_rg *srg,
                          const struct dma_rg *drg, addr_t offset, addr_t size,
                          struct dma_run *runs, int *nruns)
{
  struct dma_run cur = {0, 0, 0};
  int have = 0;
  addr_t slen, dlen, sva, dva, left;
  int i;

  *nruns = 0;

  slen = srg->end - srg->start;
  dlen = drg->end - drg->start;
  if (offset > slen || size > slen - offset || offset > dlen || size > dlen - offset)
  {
    printf("libmem_dma_memcpy: offset %llu + size %llu does not fit in the regions\n",
           (unsigned long long)offset, (unsigned long long)size);
    return -1;
  }

  sva = srg->start + offset;
  dva = drg->start + offset;
  left = size;

  while (left > 0)
  {
    addr_t spa, dpa;
    addr_t seg = left;
    addr_t sroom = DMA_PAGESZ - sva % DMA_PAGESZ;
    addr_t droom = DMA_PAGESZ - dva % DMA_PAGESZ;

    if (seg > sroom)
      seg = sroom;
    if (seg > droom)
      seg = droom;

    if (dma_vtop(caller, srg, sva, &spa) != 0 || dma_vtop(caller, drg, dva, &dpa) != 0)
      goto fail;

    if (have && cur.src + cur.len == spa && cur.dst + cur.len == dpa &&
        cur.len + seg <= DMA_MAX_RUN)
    {
      cur.len += seg;                 /* contiguous on both sides: extend */
    }
    else
    {
      if (have)
        dma_add_run(runs, nruns, &cur);
      cur.src = spa;
      cur.dst = dpa;
      cur.len = seg;
      have = 1;
    }

    sva += seg;
    dva += seg;
    left -= seg;
  }
  if (have)
    dma_add_run(runs, nruns, &cur);

  return 0;

fail:
  for (i = 0; i < *nruns; i++)
    dma_pin_run(&runs[i], -1);
  *nruns = 0;
  return -1;
}

/*libmem_dma_memcpy - DMA memcpy
 *@caller: caller
 *@src: source region
 *@dst: destination region
 *@offset: memory offset
 *@size: copied data size
 *
 * Returns 0 once the copy is QUEUED (the data is not there yet), -1 if it
 * was refused: nothing is queued and nothing stays pinned.
 */
int libmem_dma_memcpy(struct pcb_t *caller, uint32_t src, uint32_t dst, uint32_t offset, uint32_t size)
{
  struct dma_run *runs;
  struct dma_rg srg, drg;
  int nruns = 0;
  int i, rc;
  addr_t maxruns;

  if (size == 0)
    return 0;

  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL ||
      caller->krnl->mram == NULL)
    return -1;

  /* get_symrg_byid() lets rgid == PAGING_MAX_SYMTBL_SZ through, so check here */
  if (src >= PAGING_MAX_SYMTBL_SZ || dst >= PAGING_MAX_SYMTBL_SZ)
  {
    printf("libmem_dma_memcpy: invalid region id %u or %u\n", src, dst);
    return -1;
  }
  if (size > DMA_MAX_COPY)
  {
    printf("libmem_dma_memcpy: %u bytes is more than the RAM can hold\n", size);
    return -1;
  }

  /* cuts happen at the page boundaries of the source AND of the destination */
  maxruns = (addr_t)size / DMA_PAGESZ * 2 + 3;
  runs = (struct dma_run *)calloc(maxruns, sizeof(struct dma_run));
  if (runs == NULL)
    return -1;

  /* Lock order: mmvm_lock -> kmm_lock (no other path nests the two) */
  pthread_mutex_lock(&mmvm_lock);
  pthread_mutex_lock(&kmm_lock);
  if (dma_resolve_rg(caller, src, &srg) != 0 || dma_resolve_rg(caller, dst, &drg) != 0)
  {
    printf("libmem_dma_memcpy: region %u or %u is not allocated\n", src, dst);
    rc = -1;
  }
  else
  {
    rc = dma_build_runs(caller, &srg, &drg, offset, size, runs, &nruns);
  }
  if (rc == 0 && srg.start == drg.start)
  {
    /* same region, same offset: nothing to move */
    for (i = 0; i < nruns; i++)
      dma_pin_run(&runs[i], -1);
    nruns = 0;
  }
  pthread_mutex_unlock(&kmm_lock);
  pthread_mutex_unlock(&mmvm_lock);

  if (rc != 0)
  {
    free(runs);
    return -1;
  }

  for (i = 0; i < nruns; i++)
  {
    struct dma_ctx *ctx = (struct dma_ctx *)malloc(sizeof(struct dma_ctx));
    int j;

    if (ctx != NULL)
    {
      dma_run_frames(&runs[i], ctx);
      ctx->proc = caller;
      ctx->src = src;
      ctx->dst = dst;
      ctx->ssp = srg.kernel ? DMA_SP_KERNEL : DMA_SP_USER;
      ctx->dsp = drg.kernel ? DMA_SP_KERNEL : DMA_SP_USER;
      /* mark BEFORE submitting: the IRQ may be handled at once */
      dma_rg_mark(caller, ctx->ssp, src, 0, +1);
      dma_rg_mark(caller, ctx->dsp, dst, 1, +1);
      if (dma_submit(caller->pid, runs[i].src, runs[i].dst, runs[i].len,
                     dma_unpin_cb, ctx) == 0)
        continue;
      dma_rg_mark(caller, ctx->ssp, src, 0, -1);
      dma_rg_mark(caller, ctx->dsp, dst, 1, -1);
      free(ctx);
    }

    /* could not queue run i: release the pins of the runs not queued */
    printf("libmem_dma_memcpy: cannot queue the copy\n");
    for (j = i; j < nruns; j++)
      dma_pin_run(&runs[j], -1);
    free(runs);
    return -1;
  }

  caller->mstat.dma_bytes += size;
  caller->mstat.dma_runs += (unsigned long)nruns;
  printf("[DMA] PID %u queued %u bytes: %s rg%u -> %s rg%u (offset %u, %d run(s))\n",
         caller->pid, size, srg.kernel ? "kernel" : "user", src,
         drg.kernel ? "kernel" : "user", dst, offset, nruns);
  free(runs);
  return 0;
}


/* Is region id rgid allocated in the caller's user space (alloc)? */
static int copy_user_rg_ok(struct pcb_t *caller, uint32_t rgid)
{
  struct vm_rg_struct *rg = get_symrg_byid(caller->mm, rgid);
  return rg != NULL && rg->rg_start != 0 && rg->rg_start < rg->rg_end;
}

/* Is region id rgid a kernel region of the caller (kmalloc)? */
static int copy_kernel_rg_ok(struct pcb_t *caller, uint32_t rgid)
{
  int kslot = (rgid < PAGING_MAX_SYMTBL_SZ) ? caller->kmap_slot[rgid] : -1;
  struct vm_rg_struct *rg = (kslot >= 0) ? get_symrg_byid(caller->krnl->mm, kslot) : NULL;
  return rg != NULL && rg->rg_start != 0 && rg->rg_start < rg->rg_end;
}

/*
 * Say exactly which operand of copy_from_user / copy_to_user is missing:
 * its role (Nguồn / Đích), its space, its id, the instruction that should
 * have created it, and whether the id exists in the OTHER space instead
 * (a common mistake: passing a kmalloc id where a user id is expected).
 */
static void copy_report_missing(struct pcb_t *caller, const char *op,
                                const char *role, int kernel, uint32_t rgid)
{
  printf("[Copy] Lỗi %s (PID %u): %s %s rg%u chưa được cấp phát, %s %u trước",
         op, caller->pid, role, kernel ? "kernel" : "user", rgid,
         kernel ? "kmalloc" : "alloc", rgid);
  if (kernel && copy_user_rg_ok(caller, rgid))
    printf("; rg%u là region user (alloc), không phải kernel", rgid);
  else if (!kernel && copy_kernel_rg_ok(caller, rgid))
    printf("; rg%u là region kernel (kmalloc), không phải user", rgid);
  printf("\n");
}

int libkmem_copy_from_user(struct pcb_t *caller, uint32_t source, uint32_t destination, uint32_t offset, uint32_t size)
{
  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL ||
      caller->krnl->mm == NULL || size == 0)
    return -1;

  if (source >= PAGING_MAX_SYMTBL_SZ || destination >= PAGING_MAX_SYMTBL_SZ)
    return -1;

  /* reads a user region, writes a kernel region */
  if (dma_rg_busy(caller, DMA_SP_USER, source, 0) ||
      dma_rg_busy(caller, DMA_SP_KERNEL, destination, 1))
    return LIBMEM_DMA_BUSY;

  // 1. Lấy thông tin vùng nhớ Nguồn (User Space) và Đích (Kernel Space)
  struct vm_rg_struct *src_rg = get_symrg_byid(caller->mm, source);
  int dst_kslot = caller->kmap_slot[destination];
  struct vm_rg_struct *dst_rg = (dst_kslot >= 0) ? get_symrg_byid(caller->krnl->mm, dst_kslot) : NULL;

  // Kiểm tra sự tồn tại của vùng nhớ (báo rõ từng toán hạng thiếu)
  int src_ok = src_rg != NULL && src_rg->rg_start != 0 && src_rg->rg_start < src_rg->rg_end;
  int dst_ok = dst_rg != NULL && dst_rg->rg_start != 0 && dst_rg->rg_start < dst_rg->rg_end;
  if (!src_ok || !dst_ok) {
    if (!src_ok)
      copy_report_missing(caller, "copy_from_user", "Nguồn", 0, source);
    if (!dst_ok)
      copy_report_missing(caller, "copy_from_user", "Đích", 1, destination);
    return -1;
  }

  if (src_rg->rg_start < USER_SPACE_START || src_rg->rg_end - 1 > USER_SPACE_END ||
      dst_rg->rg_start < KERNEL_SPACE_START || dst_rg->rg_end - 1 > KERNEL_SPACE_END) {
    printf("[Copy] Lỗi Bảo Mật: Địa chỉ Nguồn/Đích không thuộc đúng không gian User/Kernel.\n");
    return -1;
  }

  // Kiểm tra tràn viền (Out of bounds) trước khi thực sự copy
  addr_t src_len = src_rg->rg_end - src_rg->rg_start;
  addr_t dst_len = dst_rg->rg_end - dst_rg->rg_start;

  if (offset > src_len || size > src_len - offset) {
    printf("[Copy] Lỗi: Nguồn (User) không đủ dữ liệu theo size yêu cầu.\n");
    return -1;
  }
  if (offset > dst_len || size > dst_len - offset) {
    printf("[Copy] Lỗi: Đích (Kernel) không đủ sức chứa.\n");
    return -1;
  }

  // 2. Thực hiện copy byte-by-byte từ User sang Kernel
  BYTE data;
  for (uint32_t i = 0; i < size; i++) {
    // vmaid mặc định là 0
    if (__read_user_mem(caller, 0, source, offset + i, &data) != 0) return -1;
    if (__write_kernel_mem(caller, 0, destination, offset + i, data) != 0) return -1;
  }

  printf("[Copy] Thành công: Chép %u bytes từ User (rgid=%u) vào Kernel (rgid=%u)\n", size, source, destination);
  return 0;
}

int libkmem_copy_to_user(struct pcb_t *caller, uint32_t source, uint32_t destination, uint32_t offset, uint32_t size)
{

  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL ||
      caller->krnl->mm == NULL || size == 0)
    return -1;

  if (source >= PAGING_MAX_SYMTBL_SZ || destination >= PAGING_MAX_SYMTBL_SZ)
    return -1;

  /* reads a kernel region, writes a user region */
  if (dma_rg_busy(caller, DMA_SP_KERNEL, source, 0) ||
      dma_rg_busy(caller, DMA_SP_USER, destination, 1))
    return LIBMEM_DMA_BUSY;

  // 1. Lấy thông tin vùng nhớ Nguồn (Kernel Space) và Đích (User Space)
  int src_kslot = caller->kmap_slot[source];
  struct vm_rg_struct *src_rg = (src_kslot >= 0) ? get_symrg_byid(caller->krnl->mm, src_kslot) : NULL;
  struct vm_rg_struct *dst_rg = get_symrg_byid(caller->mm, destination);

  // Kiểm tra sự tồn tại (báo rõ từng toán hạng thiếu)
  int src_ok = src_rg != NULL && src_rg->rg_start != 0 && src_rg->rg_start < src_rg->rg_end;
  int dst_ok = dst_rg != NULL && dst_rg->rg_start != 0 && dst_rg->rg_start < dst_rg->rg_end;
  if (!src_ok || !dst_ok) {
    if (!src_ok)
      copy_report_missing(caller, "copy_to_user", "Nguồn", 1, source);
    if (!dst_ok)
      copy_report_missing(caller, "copy_to_user", "Đích", 0, destination);
    return -1;
  }

  if (src_rg->rg_start < KERNEL_SPACE_START || src_rg->rg_end - 1 > KERNEL_SPACE_END ||
      dst_rg->rg_start < USER_SPACE_START || dst_rg->rg_end - 1 > USER_SPACE_END) {
    printf("[Copy] Lỗi Bảo Mật: Địa chỉ Nguồn/Đích không thuộc đúng không gian Kernel/User.\n");
    return -1;
  }

  // Kiểm tra tràn viền 
  addr_t src_len = src_rg->rg_end - src_rg->rg_start;
  addr_t dst_len = dst_rg->rg_end - dst_rg->rg_start;

  if (offset > src_len || size > src_len - offset) {
    printf("[Copy] Lỗi: Nguồn (Kernel) không đủ dữ liệu theo size yêu cầu.\n");
    return -1;
  }
  if (offset > dst_len || size > dst_len - offset) {
    printf("[Copy] Lỗi: Đích (User) không đủ sức chứa.\n");
    return -1;
  }

  // 2. Thực hiện copy byte-by-byte từ Kernel sang User
  BYTE data;
  for (uint32_t i = 0; i < size; i++) {
    // Đọc từ Kernel
    if (__read_kernel_mem(caller, 0, source, offset + i, &data) != 0) return -1;
    // Ghi xuống User
    if (__write_user_mem(caller, 0, destination, offset + i, data) != 0) return -1;
  }

  printf("[Copy] Thành công: Chép %u bytes từ Kernel (rgid=%u) vào User (rgid=%u)\n", size, source, destination);
  return 0; // Thành công
}


/*__read_kernel_mem - read value in kernel region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@offset: offset to acess in memory region
 *@value: data value
 */
int __read_kernel_mem(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE *data)
{
  if (caller == NULL || caller->krnl == NULL || caller->krnl->mm == NULL ||
      data == NULL || rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ) 
    return -1;

  pthread_mutex_lock(&kmm_lock);
  
  // 1. TTim vung nho ao Kernel
  int kslot = caller->kmap_slot[rgid];
  if (kslot < 0 || kslot >= PAGING_MAX_SYMTBL_SZ) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  struct vm_rg_struct *currg = get_symrg_byid(caller->krnl->mm, kslot);
  if (currg == NULL || currg->rg_start == 0 || currg->rg_start >= currg->rg_end) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  // 2. Kiem tra bien va trich xuat Page Number, Offset
  if (offset >= (currg->rg_end - currg->rg_start)) {
    pthread_mutex_unlock(&kmm_lock);
    return -1; 
  }

  addr_t vaddr = currg->rg_start + offset;
  if (vaddr < KERNEL_SPACE_START) {
    pthread_mutex_unlock(&kmm_lock);
    return -1; //Dia chi khong nam trong khong gian kernel
  }

  addr_t pgn = OS_VADDR_PGN(vaddr);
  addr_t off = OS_VADDR_OFF(vaddr);
  addr_t fpn;

  // 3. Dich Virtual Address -> Physical Address tu bang phan trang Kernel
#ifdef MM64
  addr_t pte = pte_get_entry(caller->krnl->mm, pgn, caller);
  if (!PAGING_PAGE_PRESENT(pte)) {
    pthread_mutex_unlock(&kmm_lock);
    return -1; 
  }
  fpn = PAGING_FPN(pte); 
#else
  uint32_t pte = caller->krnl->krnl_pgd[pgn];
  if (!PAGING_PAGE_PRESENT(pte)) { 
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }
  fpn = PAGING_FPN(pte);
#endif

  // 4. Truy xuat vao RAM vat ly
  addr_t phyaddr = (fpn * OS_PAGESZ) + off;
  int ret = MEMPHY_read(caller->krnl->mram, phyaddr, data);
  if (ret == 0)
    caller->mstat.kern_reads++;

  pthread_mutex_unlock(&kmm_lock);
  return ret;
}

/*__write_kernel_mem - write a kernel region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@offset: offset to acess in memory region
 *@value: data value
 */
int __write_kernel_mem(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE value)
{
  if (caller == NULL || caller->krnl == NULL || caller->krnl->mm == NULL ||
      rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return -1;

  pthread_mutex_lock(&kmm_lock);

  int kslot = caller->kmap_slot[rgid];
  if (kslot < 0 || kslot >= PAGING_MAX_SYMTBL_SZ) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  struct vm_rg_struct *currg = get_symrg_byid(caller->krnl->mm, kslot);
  if (currg == NULL || currg->rg_start == 0 || currg->rg_start >= currg->rg_end) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  if (offset >= currg->rg_end - currg->rg_start) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  addr_t vaddr = currg->rg_start + offset;
  if (vaddr < KERNEL_SPACE_START || vaddr > KERNEL_SPACE_END) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }

  addr_t pgn = OS_VADDR_PGN(vaddr);
  addr_t off = OS_VADDR_OFF(vaddr);
  addr_t fpn;

#ifdef MM64
  // Trích xuất PTE 64-bit bằng cách duyệt qua bảng phân trang của Kernel
  addr_t pte = pte_get_entry(caller->krnl->mm, pgn, caller);
  if (!PAGING_PAGE_PRESENT(pte)) {
    // Vùng nhớ Kernel luôn phải nằm trên RAM (được cấp phát cứng qua __kmalloc)
    // Nếu không có mặt (Present = 0), đây là lỗi truy cập bộ nhớ nghiêm trọng
    pthread_mutex_unlock(&kmm_lock);
    return -1; // Page của Kernel luôn phải nằm trên RAM, không được swap
  }
  fpn = PAGING_FPN(pte); // Lấy Frame Number từ 64-bit PTE (tự khớp FPN 16-bit)
#else
  uint32_t pte = caller->krnl->krnl_pgd[pgn];
  if (!PAGING_PAGE_PRESENT(pte)) {
    pthread_mutex_unlock(&kmm_lock);
    return -1;
  }
  fpn = PAGING_FPN(pte);
#endif

  addr_t phyaddr = (fpn * OS_PAGESZ) + off;
  int ret = MEMPHY_write(caller->krnl->mram, phyaddr, value);
  if (ret == 0)
    caller->mstat.kern_writes++;

  pthread_mutex_unlock(&kmm_lock);
  return ret;
}

/*__read_user_mem - read value in user region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@offset: offset to acess in memory region
 *@value: data value
 */
int __read_user_mem(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE *data)
{
  if (caller == NULL || caller->mm == NULL || data == NULL ||
      rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return -1;

  pthread_mutex_lock(&mmvm_lock);
  
  // Trỏ về không gian mm của tiến trình User
  struct vm_rg_struct *currg = get_symrg_byid(caller->mm, rgid);
  if (currg == NULL || currg->rg_start == 0 || currg->rg_start >= currg->rg_end) {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  // Kiểm tra biên chống tràn số nguyên không dấu
  if (offset >= (currg->rg_end - currg->rg_start)) {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  // Kiểm tra dải địa chỉ Canonical User Space (Chặn __PAGEZERO và Kernel Space)
  addr_t vaddr = currg->rg_start + offset;
  if (vaddr < USER_SPACE_START || vaddr > USER_SPACE_END) {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  // pg_getval sẽ tự động đọc User Page Table và nạp Frame từ Swap lên nếu cần
  int ret = pg_getval(caller->mm, vaddr, data, caller);
  
  pthread_mutex_unlock(&mmvm_lock);
  return ret;
}

/*__write_user_mem - write a user region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@offset: offset to acess in memory region
 *@value: data value
 */
int __write_user_mem(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE value)
{
  if (caller == NULL || caller->mm == NULL)
    return -1;

  pthread_mutex_lock(&mmvm_lock);

  struct vm_rg_struct *currg = get_symrg_byid(caller->mm, rgid);
  if (currg == NULL || currg->rg_start == 0 || currg->rg_start >= currg->rg_end) {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  /* Kiểm tra tràn viền chống tràn số nguyên không dấu */
  if (offset >= (currg->rg_end - currg->rg_start)) {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  addr_t vaddr = currg->rg_start + offset;

  /* Chốt chặn dải địa chỉ Canonical User Space (chặn __PAGEZERO và Kernel Space) */
  if (vaddr < USER_SPACE_START || vaddr > USER_SPACE_END) {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  // pg_setval xử lý quá trình nạp trang/chuyển Swap trong không gian User
  int ret = pg_setval(caller->mm, vaddr, value, caller);

  pthread_mutex_unlock(&mmvm_lock);
  return ret;
}


#ifdef MM64
struct release_ctx {
  struct krnl_t *krnl;
  int failed;                   /* frames/slots MEMPHY refused to take back */
};

/* Swap device a swapped PTE points to (its SWPTYP field) */
static struct memphy_struct *swap_dev_of(struct krnl_t *krnl, addr_t typ)
{
  if (typ >= PAGING_MAX_MMSWP)
    return NULL;
  if (krnl->mswp != NULL)
    return krnl->mswp[typ];
  return (typ == krnl->active_mswp_id) ? krnl->active_mswp : NULL;
}

/* mm64_pt_foreach callback: give one page's frame or swap slot back */
static void release_page(addr_t pgn, addr_t pte, void *arg)
{
  struct release_ctx *rc = (struct release_ctx *)arg;
  int r = 0;
  (void)pgn;

  if (pte & PAGING_PTE_SWAPPED_MASK) {
    struct memphy_struct *dev = swap_dev_of(
        rc->krnl, GETVAL(pte, PAGING_PTE_SWPTYP_MASK, PAGING_PTE_SWPTYP_LOBIT));
    r = (dev != NULL) ? MEMPHY_put_freefp(dev, PAGING_PTE_SWP(pte)) : -1;
  } else if (PAGING_PAGE_PRESENT(pte)) {
    r = MEMPHY_put_freefp(rc->krnl->mram, PAGING_FPN(pte));
  }
  if (r != 0)
    rc->failed++;
}
#endif

/*free_pcb_memph - release the whole user address space of a process
 *@caller: finished process; its DMA requests must be done (os.c waits)
 *
 * MM64: every RAM frame and swap slot referenced by caller->mm's PTEs goes
 * back to its device (only through MEMPHY_put_freefp), then the page-table
 * tree, the FIFO, the vm areas and their free-region lists are freed.
 * The mm_struct itself stays (os.c frees it).  The kernel mm is never
 * touched: kernel regions are released by __kfree.
 * Return 0; -1 for invalid arguments or if some frame/slot was refused
 * (e.g. a vmap_pgd_memset debug pattern, which owns no frame): everything
 * is freed anyway.
 */
int free_pcb_memph(struct pcb_t *caller)
{
#ifdef MM64
  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL ||
      caller->krnl->mram == NULL || caller->mm == caller->krnl->mm)
    return -1;

  struct mm_struct *mm = caller->mm;
  struct release_ctx rc = {caller->krnl, 0};

  pthread_mutex_lock(&mmvm_lock);

  /* 1. Frames and swap slots, then the tree itself */
  mm64_pt_foreach(mm, release_page, &rc);
  mm64_pgd_destroy(mm);

  /* 2. FIFO: its pages leave the global list (and the legacy per-mm list,
   * normally empty) */
  mm64_fifo_drop(&caller->krnl->fifo_pgn, mm);
  while (mm->fifo_pgn != NULL) {
    struct pgn_t *next = mm->fifo_pgn->pg_next;
    free(mm->fifo_pgn);
    mm->fifo_pgn = next;
  }

  /* 3. vm areas and their free-region lists */
  while (mm->mmap != NULL) {
    struct vm_area_struct *vma = mm->mmap;
    while (vma->vm_freerg_list != NULL) {
      struct vm_rg_struct *next = vma->vm_freerg_list->rg_next;
      free(vma->vm_freerg_list);
      vma->vm_freerg_list = next;
    }
    mm->mmap = vma->vm_next;
    free(vma);
  }

  /* 4. Symbol table entries are embedded: just forget them */
  memset(mm->symrgtbl, 0, sizeof(mm->symrgtbl));

  pthread_mutex_unlock(&mmvm_lock);

  if (rc.failed > 0)
    printf("[mm] WARNING: pid %u: %d frame(s)/swap slot(s) could not be returned\n",
           caller->pid, rc.failed);
  return (rc.failed > 0) ? -1 : 0;
#else
  pthread_mutex_lock(&mmvm_lock);
  int pagenum, fpn;
  uint32_t pte;

  for (pagenum = 0; pagenum < PAGING_MAX_PGN; pagenum++)
  {
    pte = caller->mm->pgd[pagenum];

    if (PAGING_PAGE_PRESENT(pte))
    {
      fpn = PAGING_FPN(pte);
      MEMPHY_put_freefp(caller->krnl->mram, fpn);
    }
    else
    {
      fpn = PAGING_SWP(pte);
      MEMPHY_put_freefp(caller->krnl->active_mswp, fpn);
    }
  }

  pthread_mutex_unlock(&mmvm_lock);
  return 0;
#endif
}


/*find_victim_page - find victim page
 *@caller: caller
 *@pgn: return page number
 *
 */
int find_victim_page(struct pcb_t *caller, struct mm_struct **vicmm, addr_t *retpgn)
{
  /* Global FIFO: the oldest page of any process that can be evicted
   * (resident, not pinned by the DMA), the same policy as
   * alloc_pages_range and pg_getpage.  Its node leaves the FIFO; the
   * caller swaps the page out of *vicmm.  Caller holds mmvm_lock. */
  addr_t vicfpn;
  if (caller == NULL || caller->krnl == NULL || vicmm == NULL || retpgn == NULL)
    return -1;
  struct pgn_t **link = mm64_fifo_victim(&caller->krnl->fifo_pgn, &vicfpn);
  if (link == NULL)
    return -1;

  struct pgn_t *vic = *link;
  *link = vic->pg_next;
  *vicmm = vic->owner;
  *retpgn = vic->pgn;
  free(vic);
  return 0;
}

/*get_free_vmrg_area - get a free vm region
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@size: allocated size
 *
 */
int get_free_vmrg_area(struct pcb_t *caller, int vmaid, addr_t size, struct vm_rg_struct *newrg)
{
  struct vm_area_struct *cur_vma = get_vma_by_num(caller->mm, vmaid);

  struct vm_rg_struct *rgit = cur_vma->vm_freerg_list;

  if (rgit == NULL)
    return -1;

  /* Probe unintialized newrg */
  newrg->rg_start = newrg->rg_end = -1;

  /* Traverse on list of free vm region to find a fit space */
  while (rgit != NULL)
  {
    if (size <= rgit->rg_end - rgit->rg_start)
    { /* Current region has enough space */
      newrg->rg_start = rgit->rg_start;
      newrg->rg_end = rgit->rg_start + size;

      /* Update left space in chosen region */
      if (rgit->rg_start + size < rgit->rg_end)
      {
        rgit->rg_start = rgit->rg_start + size;
      }
      else
      { /*Use up all space, remove current node */
        /*Clone next rg node */
        struct vm_rg_struct *nextrg = rgit->rg_next;

        /*Cloning */
        if (nextrg != NULL)
        {
          rgit->rg_start = nextrg->rg_start;
          rgit->rg_end = nextrg->rg_end;

          rgit->rg_next = nextrg->rg_next;

          free(nextrg);
        }
        else
        {                                /*End of free list */
          rgit->rg_start = rgit->rg_end; // dummy, size 0 region
          rgit->rg_next = NULL;
        }
      }
      break;
    }
    else
    {
      rgit = rgit->rg_next; // Traverse next rg
    }
  }

  if (newrg->rg_start == -1) // new region not found
    return -1;

  return 0;
}

// #endif

/* ------------------------------------------------------------------------
 * Memory statistics (spec 3.2: number of memory accesses and size of the
 * multi-level paging storage)
 *
 * Per process, printed when it ends (print_proc_mem_stats, from os.c):
 *   - data accesses: bytes read/written in user and kernel regions, page
 *     faults (swap-in), DMA traffic (pcb_t.mstat);
 *   - translation cost: page-table walks and table entries read (5 per
 *     complete walk: there is no TLB) (mm64_pt_get_stats);
 *   - page-table storage: tables per level and their bytes, compared with
 *     a flat one-level table.
 * For the whole run (print_mem_stats_summary, at shutdown): the totals,
 * the swap traffic and the shared kernel page table.
 * ------------------------------------------------------------------------ */
static pthread_mutex_t mstat_lock = PTHREAD_MUTEX_INITIALIZER;
static struct proc_mstat mstat_total;
static int mstat_nproc;
#ifdef MM64
static struct mm64_pt_stats pt_total;   /* user page tables, summed */

/* "<n> B (<x> KiB/MiB/...)" */
static const char *mstat_bytes(unsigned long long b, char *buf, size_t n)
{
  static const char *unit[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
  double v = (double)b;
  int u = 0;

  while (v >= 1024.0 && u < 5) {
    v /= 1024.0;
    u++;
  }
  if (u == 0)
    snprintf(buf, n, "%llu B", b);
  else
    snprintf(buf, n, "%llu B (%.1f %s)", b, v, unit[u]);
  return buf;
}

static void mstat_print_pt(const char *who, const struct mm64_pt_stats *st)
{
  char b1[64], b2[64], b3[64];
  unsigned long ntables = st->tables[0] + st->tables[1] + st->tables[2] +
                          st->tables[3] + st->tables[4];
  /* a flat table has one PTE per page of the 57-bit space: 2^45 PTEs */
  unsigned long long flat_all = (1ULL << (PAGING64_CPU_BUS_WIDTH - PAGING64_ADDR_PT_SHIFT)) *
                                sizeof(mm_pte_t);
  unsigned long long flat_span = st->span_pages * sizeof(mm_pte_t);

  printf("[STAT] %s translation: %lu page-table walk(s), %lu table read(s)",
         who, st->walks, st->level_reads);
  if (st->walks > 0)
    printf(" (%.2f per walk, 5 levels, no TLB)", (double)st->level_reads / st->walks);
  printf("\n");
  printf("[STAT] %s page table: PGD %lu + P4D %lu + PUD %lu + PMD %lu + PT %lu = %lu table(s), %s;"
         " %lu page(s) in RAM, %lu in swap\n",
         who, st->tables[0], st->tables[1], st->tables[2], st->tables[3],
         st->tables[4], ntables, mstat_bytes(st->table_bytes, b1, sizeof(b1)),
         st->ptes_present, st->ptes_swapped);
  printf("[STAT] %s flat 1-level table instead: whole 57-bit space %s;"
         " only the used span (%llu page(s)) %s\n",
         who, mstat_bytes(flat_all, b2, sizeof(b2)), st->span_pages,
         mstat_bytes(flat_span, b3, sizeof(b3)));
}
#endif

static void mstat_print_access(const char *who, const struct proc_mstat *m)
{
  printf("[STAT] %s accesses: user R/W %lu/%lu B, kernel R/W %lu/%lu B,"
         " page faults %lu, DMA %lu B in %lu run(s)\n",
         who, m->user_reads, m->user_writes, m->kern_reads, m->kern_writes,
         m->page_faults, m->dma_bytes, m->dma_runs);
}

/* Print the statistics of a process that ended (its mm must still exist)
 * and add them to the totals. */
void print_proc_mem_stats(struct pcb_t *proc)
{
  char who[32];

  if (proc == NULL)
    return;
  snprintf(who, sizeof(who), "PID %u", proc->pid);

  pthread_mutex_lock(&mstat_lock);
  mstat_print_access(who, &proc->mstat);
#ifdef MM64
  struct mm64_pt_stats st;
  if (proc->mm != NULL && mm64_pt_get_stats(proc->mm, &st) == 0) {
    mstat_print_pt(who, &st);
    pt_total.walks += st.walks;
    pt_total.level_reads += st.level_reads;
    for (int i = 0; i < 5; i++)
      pt_total.tables[i] += st.tables[i];
    pt_total.table_bytes += st.table_bytes;
    pt_total.ptes_present += st.ptes_present;
    pt_total.ptes_swapped += st.ptes_swapped;
    pt_total.span_pages += st.span_pages;
  }
#endif
  mstat_total.user_reads += proc->mstat.user_reads;
  mstat_total.user_writes += proc->mstat.user_writes;
  mstat_total.kern_reads += proc->mstat.kern_reads;
  mstat_total.kern_writes += proc->mstat.kern_writes;
  mstat_total.page_faults += proc->mstat.page_faults;
  mstat_total.dma_bytes += proc->mstat.dma_bytes;
  mstat_total.dma_runs += proc->mstat.dma_runs;
  mstat_nproc++;
  pthread_mutex_unlock(&mstat_lock);
}

/* Print the totals of the run, the swap traffic and the kernel page table */
void print_mem_stats_summary(struct krnl_t *krnl)
{
  pthread_mutex_lock(&mstat_lock);
  printf("[STAT] ===== Memory statistics of the run: %d process(es) =====\n",
         mstat_nproc);
  mstat_print_access("TOTAL", &mstat_total);
#ifdef MM64
  char b[64];
  unsigned long outs, ins;
  unsigned long ntables = pt_total.tables[0] + pt_total.tables[1] +
                          pt_total.tables[2] + pt_total.tables[3] + pt_total.tables[4];

  printf("[STAT] TOTAL user page tables (at exit): %lu walk(s), %lu table read(s),"
         " %lu table(s), %s\n",
         pt_total.walks, pt_total.level_reads, ntables,
         mstat_bytes(pt_total.table_bytes, b, sizeof(b)));
  mm64_swap_counts(&outs, &ins);
  printf("[STAT] swap traffic: %lu page(s) out to swap, %lu page(s) back in\n",
         outs, ins);

  struct mm64_pt_stats kst;
  if (krnl != NULL && krnl->mm != NULL && mm64_pt_get_stats(krnl->mm, &kst) == 0)
    mstat_print_pt("KERNEL (shared)", &kst);
#else
  (void)krnl;
#endif
  pthread_mutex_unlock(&mstat_lock);
}
