/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * CPU and co-processor module
 */
#include "cpu.h"
#include "mem.h"
#include "mm.h"
#include "syscall.h"
#include "libmem.h"

/*
 * NOTE: the legacy helpers below are called cpu_read/cpu_write, NOT read/write.
 * A global function named write() in this program replaces the C library write():
 * Verilator calls ::write() to flush rtl_trace.vcd, and that call used to land here
 * (backtrace: write(proc=0x3, ...) at cpu.c) and crash the OS at exit.
 */
int calc(struct pcb_t *proc)
{
	return ((unsigned long)proc & 0UL);
}

int alloc(struct pcb_t *proc, uint32_t size, uint32_t reg_index)
{
	addr_t addr = alloc_mem(size, proc);
	if (addr == 0)
	{
		return 1;
	}
	else
	{
		proc->regs[reg_index] = addr;
		return 0;
	}
}

int free_data(struct pcb_t *proc, uint32_t reg_index)
{
	return free_mem(proc->regs[reg_index], proc);
}

int cpu_read(
	struct pcb_t *proc, // Process executing the instruction
	uint32_t source,	// Index of source register
	uint32_t offset,	// Source address = [source] + [offset]
	uint32_t destination)
{ // Index of destination register

	BYTE data;
	if (read_mem(proc->regs[source] + offset, proc, &data))
	{
		proc->regs[destination] = data;
		return 0;
	}
	else
	{
		return 1;
	}
}

int cpu_write(
	struct pcb_t *proc,	// Process executing the instruction
	BYTE data,		// Data to be wrttien into memory
	uint32_t destination, // Index of destination register
	uint32_t offset)
{ // Destination address =
	// [destination] + [offset]
	return write_mem(proc->regs[destination] + offset, proc, data);
}

int run(struct pcb_t *proc)
{
	/* Check if Program Counter point to the proper instruction */
	if (proc->pc >= proc->code->size)
	{
		return 1;
	}

	struct inst_t ins = proc->code->text[proc->pc];
	proc->pc++;
	int stat = 1;
switch (ins.opcode)
	{
	case CALC:
		stat = calc(proc);
		break;
	case ALLOC:
#ifdef MM_PAGING
		stat = liballoc(proc, ins.arg_0, ins.arg_1);
#else
		stat = alloc(proc, ins.arg_0, ins.arg_1);
#endif
		break;
#ifdef MM_PAGING		
	case KMALLOC:
		stat = libkmem_malloc(proc, ins.arg_0, ins.arg_1);
		break;
	case COPY_FROM_USER:
		stat = libkmem_copy_from_user(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
		break;
	case COPY_TO_USER:
		stat = libkmem_copy_to_user(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
		break;
	case DMA_MEMCPY:
		stat = libmem_dma_memcpy(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
		break;
#endif
	case FREE:
#ifdef MM_PAGING
		stat = libfree(proc, ins.arg_0);
#else
		stat = free_data(proc, ins.arg_0);
#endif
		break;
	case READ:
#ifdef MM_PAGING
	{
		/* libread() stores the byte it read through its last argument.
		 * ins is a local copy and arg_2 is the destination register
		 * INDEX, so pass a temporary and write proc->regs[] ourselves.
		 * The loader does not bound arg_2 in paging mode (course programs
		 * use e.g. "read 1 20 20"): store only into a real register. */
		uint32_t val = 0;
		const arg_t nregs = sizeof(proc->regs) / sizeof(proc->regs[0]);

		stat = libread(proc, ins.arg_0, ins.arg_1, &val);
		if (stat == 0 && ins.arg_2 < nregs)
			proc->regs[ins.arg_2] = val;
	}
#else
		stat = cpu_read(proc, ins.arg_0, ins.arg_1, ins.arg_2);
#endif
		break;
	case WRITE:
#ifdef MM_PAGING
		stat = libwrite(proc, ins.arg_0, ins.arg_1, ins.arg_2);
#else
		stat = cpu_write(proc, ins.arg_0, ins.arg_1, ins.arg_2);
#endif
		break;
	case SYSCALL:
		stat = libsyscall(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
		break;
	default:
		stat = 1;
	}

#ifdef MM_PAGING
    if (ins.opcode == ALLOC || ins.opcode == FREE) {
    struct vm_area_struct *vma = proc->mm->mmap;
    unsigned int rgid = ins.opcode == ALLOC ? ins.arg_1 : ins.arg_0;
    struct vm_rg_struct *rg = &proc->mm->symrgtbl[rgid];

    printf("[MEM] PID=%u pc=%u %s rgid=%u rc=%d"
           " region=[" FORMAT_ADDR ", " FORMAT_ADDR ")"
           " sbrk=" FORMAT_ADDR " vm_end=" FORMAT_ADDR "\n",
           proc->pid, proc->pc - 1,
           ins.opcode == ALLOC ? "alloc" : "free", rgid, stat,
           rg->rg_start, rg->rg_end, vma->sbrk, vma->vm_end);

    printf("      free list:");
    for (struct vm_rg_struct *node = vma->vm_freerg_list;
         node != NULL; node = node->rg_next) {
        if (node->rg_start < node->rg_end) {
            printf(" [" FORMAT_ADDR ", " FORMAT_ADDR ")",
                   node->rg_start, node->rg_end);
        }
    }
    putchar('\n');
}
#endif
	return stat;
}
