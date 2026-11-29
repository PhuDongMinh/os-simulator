#ifndef COMMON_H
#define COMMON_H

/* Define structs and routine could be used by every source files */

/* Configuration must come first: the MM64 test below depends on it. */
#include "os-cfg.h"
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>


#ifndef OSCFG_H
#include "os-cfg.h"
#endif

#ifndef OSMM_H
#include "os-mm.h"
#endif

#ifdef MM64
/* Single source of truth: mm64.h (PAGING64_USER_* / PAGING64_KERNEL_*).
 * User   [0x0000000000001000, 0x00FFFFFFFFFFFFFF] (page 0 left unmapped)
 * Kernel [0xFF00000000000000, 0xFFFFFFFFFFFFFFFF]
 * Like OS_PAGESZ below, these expand only where mm64.h is included. */
#define USER_SPACE_START   PAGING64_USER_START
#define USER_SPACE_END     PAGING64_USER_END
#define KERNEL_SPACE_START PAGING64_KERNEL_START
#define KERNEL_SPACE_END   PAGING64_KERNEL_END

#define OS_PAGESZ          ((addr_t)PAGING64_PAGESZ)
#define OS_PAGE_ALIGN(sz)  ((addr_t)PAGING64_PAGE_ALIGNSZ(sz))
#define OS_VADDR_PGN(addr) ((addr_t)(addr) >> PAGING64_ADDR_PT_SHIFT)
#define OS_VADDR_OFF(addr) ((addr_t)(addr) & (OS_PAGESZ - 1))
#else
#define USER_SPACE_START   0x00000100U
#define USER_SPACE_END     0x003FFFFFU
#define KERNEL_SPACE_START 0x80000000U
#define KERNEL_SPACE_END   0xFFFFFFFFU

#define OS_PAGESZ          ((addr_t)PAGING_PAGESZ)
#define OS_PAGE_ALIGN(sz)  ((addr_t)PAGING_PAGE_ALIGNSZ(sz))
#define OS_VADDR_PGN(addr) ((addr_t)PAGING_PGN(addr))
#define OS_VADDR_OFF(addr) ((addr_t)PAGING_OFFST(addr))
#endif

#define ADDRESS_SIZE 20
#define OFFSET_LEN 10
#define FIRST_LV_LEN 5
#define SECOND_LV_LEN 5
#define SEGMENT_LEN FIRST_LV_LEN
#define PAGE_LEN SECOND_LV_LEN
#define MAX_PROCESS_REGISTRY 128

#define NUM_PAGES (1 << (ADDRESS_SIZE - OFFSET_LEN))
#define PAGE_SIZE (1 << OFFSET_LEN)

/* 
 * @bksysnet: long address mode of 64bit argument support
 */

#ifdef MM64
#define ARG_TYPE uint64_t
#else
#define ARG_TYPE uint32_t
#endif

typedef ARG_TYPE arg_t;

/* 
 * @bksysnet: the format string need to be redefined
 *            based on the address mode
 */
#ifdef MM64
#define FORMAT_ARG "%lu"
#else
#define FORMAT_ARG "%u"
#endif


enum ins_opcode_t
{
	CALC,  // Just perform calculation, only use CPU
	ALLOC, // Allocate memory
	FREE,  // Deallocated a memory block
	READ,  // Write data to a byte on memory
	WRITE, // Read data from a byte on memory
	KMALLOC,           // Allocate kernel memory
	COPY_FROM_USER,    // Copy data from user memregion to kernel memregion
	COPY_TO_USER,      // Copy data from kernel memregion to user memregion
	DMA_MEMCPY, // Create kernel cache pool
	SYSCALL,
};

/* instructions executed by the CPU */
struct inst_t
{
	enum ins_opcode_t opcode;
	arg_t arg_0; // Argument lists for instructions
	arg_t arg_1;
	arg_t arg_2;
	arg_t arg_3;
};

struct code_seg_t
{
	struct inst_t *text;
	uint32_t size;
};

struct trans_table_t
{
	/* A row in the page table of the second layer */
	struct
	{
		addr_t v_index; // The index of virtual address
		addr_t p_index; // The index of physical address
	} table[1 << SECOND_LV_LEN];
	int size;
};

/* Mapping virtual addresses and physical ones */
struct page_table_t
{
	/* Translation table for the first layer */
	struct
	{
		addr_t v_index; // Virtual index
		struct trans_table_t *next_lv;
	} table[1 << FIRST_LV_LEN];
	int size; // Number of row in the first layer
};

/* PCB, describe information about a process */
struct pcb_t
{
	uint32_t pid;		 // PID
	uint32_t priority;	 // Default priority, this legacy process based (FIXED)
	char path[100];
	struct code_seg_t *code; // Code segment
	addr_t regs[10];	 // Registers, store address of allocated regions
	uint32_t pc;		 // Program pointer, point to the next instruction
#ifdef MLQ_SCHED
	// Priority on execution (if supported), on-fly aka. changeable
	// and this vale overwrites the default priority when it existed
	uint32_t prio;
#endif
	struct mm_struct *mm;
	struct krnl_t *krnl;	
	struct page_table_t *page_table; // Page table
	uint32_t bp;			 // Break pointer

	int kmap_slot[PAGING_MAX_SYMTBL_SZ];   //Anh xa rgid cua proc -> slot trong os.mm->symrgtbl (-1 neu trong)

	/* DMA busy marks of this process's regions, by rgid:
	 * [0] user region (alloc), [1] kernel region (kmalloc).
	 * rd: queued DMA runs that READ the region, wr: runs that WRITE it.
	 * Set by libmem_dma_memcpy, cleared by the DMA interrupt handler;
	 * protected by dma_busy_lock (libmem.c). */
	int dma_rd_busy[2][PAGING_MAX_SYMTBL_SZ];
	int dma_wr_busy[2][PAGING_MAX_SYMTBL_SZ];

	/* Memory statistics of the process (spec 3.2), printed when it ends
	 * (libmem.c: print_proc_mem_stats). Only the process's own
	 * instructions update them, so no lock is needed. */
	struct proc_mstat {
		unsigned long user_reads;   /* bytes read from user regions */
		unsigned long user_writes;  /* bytes written to user regions */
		unsigned long kern_reads;   /* bytes read from kernel regions */
		unsigned long kern_writes;  /* bytes written to kernel regions */
		unsigned long page_faults;  /* accesses to a page in swap (swap-in) */
		unsigned long dma_bytes;    /* bytes copied by the DMA for it */
		unsigned long dma_runs;     /* DMA transfers (runs) queued */
	} mstat;
};

/* Kernel structure */
struct krnl_t
{
	struct queue_t *ready_queue;
	struct queue_t *running_list;
	
	struct pcb_t *proc_registry[MAX_PROCESS_REGISTRY];
    void *registry_lock;

#ifdef MLQ_SCHED
	struct queue_t *mlq_ready_queue;
#endif
#ifdef MM_PAGING
	struct mm_struct *mm;
	// struct vm_rg_struct symrgtbl[PAGING_MAX_SYMTBL_SZ];
	struct memphy_struct *mram;
	struct memphy_struct **mswp;
	struct memphy_struct *active_mswp;
	uint32_t active_mswp_id;
	struct kcache_pool_struct *kcpooltbl;

	/* Global FIFO of resident-or-swapped USER pages of every process
	 * (Module 1 page replacement): newest at the head, oldest at the tail,
	 * each node names its owner mm. Kernel pages are never in it.
	 * Protected by mmvm_lock (libmem.c). */
	struct pgn_t *fifo_pgn;

#ifdef MM64
	/* Borrowed alias of mm->pgd; never allocate/free a second kernel root
	 * (os.c: krnl_pgd = os.mm->pgd after init_mm(os.mm, NULL)). */
	struct pt_pgd *krnl_pgd;
	/* Legacy compatibility placeholders; keep NULL in MM64. */
	addr_t *krnl_p4d;
	addr_t *krnl_pud;
	addr_t *krnl_pmd;
	addr_t *krnl_pt;
#else
	uint32_t *krnl_pgd;
#endif
#endif
};


#endif
