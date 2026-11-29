/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * System OS module
 */
#include "cpu.h"
#include "timer.h"
#include "sched.h"
#include "loader.h"
#include "libmem.h"
#include "mm.h"
#ifdef MM64
#include "mm64.h"
#endif
#include "dma.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>

/* The DMA (Verilator RTL + system bus) is built in with -DUSE_DMA */
#ifdef USE_DMA
#include "sysbus.h"
#include "dpi_rtl.h"
#endif

#define PATH_LEN 200

static int time_slot;
static int num_cpus;
/* Written by the loader thread, read by CPU threads: must be atomic */
static atomic_int done = 0;
static struct krnl_t os;

#ifdef MM_PAGING
static unsigned long memramsz;
static unsigned long memswpsz[PAGING_MAX_MMSWP];

struct mmpaging_ld_args {
	/* A dispatched argument struct to compact many-fields passing to loader */
	int vmemsz;
	struct memphy_struct *mram;
	struct memphy_struct **mswp;
	struct memphy_struct *active_mswp;
	int active_mswp_id;
	struct timer_id_t  *timer_id;
};
#endif

static struct ld_args {
	char **path;
	unsigned long *start_time;
#ifdef MLQ_SCHED
	unsigned long *prio;
#endif
} ld_processes;
int num_processes;

struct cpu_args {
	struct timer_id_t *timer_id;
	int id;
};

/* Release everything a finished process owns (defined after the DMA
 * service). cpu_id: the CPU doing it, -1 for the OS at shutdown. */
static void proc_cleanup(struct pcb_t *proc, int cpu_id, int dma_failed);

/* ------------------------------------------------------------------------
 * DMA service: a queue of copy requests and ONE worker thread that drives
 * the RTL simulation. A CPU only queues a request (dma_submit) and goes on
 * with its next instruction.
 *
 * Completion is interrupt driven (spec Figure 8):
 *   1. the worker (DMA controller) runs the copy, then RAISES AN IRQ: it
 *      appends the finished request to the interrupt queue and returns to
 *      the next request. It does no completion work itself.
 *   2. every CPU checks the interrupt queue between instructions (once per
 *      slot, dma_handle_irqs) and
 *   3. runs the interrupt handler: logs the event, calls the request's
 *      completion function (unpins its frames, clears the region busy
 *      marks), updates the per process accounting and wakes the process if
 *      it was blocked on a busy region (dma_block).
 *
 * The worker is not a timer device: the RTL has its own clock and runs at
 * its own pace, so the simulated slots do not wait for it, and no CPU ever
 * waits for the DMA. A process that ends while some of its requests are in
 * flight is PARKED (dma_process_exit): the CPU moves on to another process
 * and the handler of the process's last IRQ releases its memory, so its
 * frames are never reused while the RTL may still write them.
 * ------------------------------------------------------------------------ */
#ifdef USE_DMA

struct dma_req {
	uint64_t id;                /* request number, for the logs */
	uint32_t pid;
	uint64_t src;
	uint64_t dst;
	uint64_t len;
	dma_done_fn done;
	void *ctx;
	int status;                 /* set by the worker: 0 copied, -1 failed */
	struct dma_req *next;
};

/* Per process bookkeeping */
struct dma_acct {
	uint32_t pid;
	int pending;                /* IRQ not handled yet */
	int failed;                 /* finished with an error */
	struct pcb_t *parked;       /* ended process waiting for its IRQs */
	struct pcb_t *blocked;      /* process waiting for a busy region */
	struct dma_acct *next;
};

static pthread_mutex_t dma_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dma_work = PTHREAD_COND_INITIALIZER;     /* worker: a request or stop */
static atomic_int dma_waiting = 0;          /* parked + blocked processes */
static struct dma_req *dma_head = NULL;     /* requests waiting for the worker */
static struct dma_req *dma_tail = NULL;
static struct dma_req *irq_head = NULL;     /* raised IRQs waiting for a CPU */
static struct dma_req *irq_tail = NULL;
static atomic_int irq_count = 0;            /* length of the IRQ queue (lock-free check) */
static uint64_t dma_next_id = 1;
static struct dma_acct *dma_accts = NULL;
static int dma_running = 0;
static int dma_stop = 0;
static pthread_t dma_thread;

/* dma_lock must be held */
static struct dma_acct *dma_acct_find(uint32_t pid, int create)
{
	struct dma_acct *a;

	for (a = dma_accts; a != NULL; a = a->next)
		if (a->pid == pid)
			return a;
	if (!create)
		return NULL;
	a = (struct dma_acct *)calloc(1, sizeof(struct dma_acct));
	if (a == NULL)
		return NULL;
	a->pid = pid;
	a->next = dma_accts;
	dma_accts = a;
	return a;
}

/* Unlink and free a. dma_lock must be held */
static void dma_acct_remove(struct dma_acct *a)
{
	struct dma_acct **pp;

	for (pp = &dma_accts; *pp != NULL; pp = &(*pp)->next) {
		if (*pp == a) {
			*pp = a->next;
			free(a);
			return;
		}
	}
}

int dma_submit(uint32_t pid, uint64_t source, uint64_t destination, uint64_t length,
	       dma_done_fn done, void *ctx)
{
	struct dma_req *req = (struct dma_req *)calloc(1, sizeof(struct dma_req));
	struct dma_acct *acct;

	if (req == NULL)
		return -1;
	req->pid = pid;
	req->src = source;
	req->dst = destination;
	req->len = length;
	req->done = done;
	req->ctx = ctx;

	pthread_mutex_lock(&dma_lock);
	acct = (dma_running && !dma_stop) ? dma_acct_find(pid, 1) : NULL;
	if (acct == NULL) {
		pthread_mutex_unlock(&dma_lock);
		free(req);
		return -1;
	}
	acct->pending++;
	req->id = dma_next_id++;
	if (dma_tail != NULL)
		dma_tail->next = req;
	else
		dma_head = req;
	dma_tail = req;
	pthread_cond_signal(&dma_work);
	pthread_mutex_unlock(&dma_lock);
	return 0;
}

int dma_pending_for(uint32_t pid)
{
	struct dma_acct *a;
	int n = 0;

	pthread_mutex_lock(&dma_lock);
	a = dma_acct_find(pid, 0);
	if (a != NULL)
		n = a->pending;
	pthread_mutex_unlock(&dma_lock);
	return n;
}

/*
 * Interrupt handler of the DMA, run on CPU cpu_id (-1: the OS itself, at
 * shutdown). Handles every IRQ raised so far, in order. Called with no lock
 * held. Returns the number of IRQs handled.
 */
int dma_handle_irqs(int cpu_id)
{
	int n = 0;

	/* Cheap check, done by every CPU every slot */
	if (atomic_load(&irq_count) == 0)
		return 0;

	while (1) {
		struct dma_req *req;
		struct dma_acct *a;

		pthread_mutex_lock(&dma_lock);
		req = irq_head;
		if (req == NULL) {
			pthread_mutex_unlock(&dma_lock);
			break;
		}
		irq_head = req->next;
		if (irq_head == NULL)
			irq_tail = NULL;
		atomic_fetch_sub(&irq_count, 1);
		pthread_mutex_unlock(&dma_lock);

		if (cpu_id >= 0)
			printf("\tCPU %d: IRQ DMA #%llu (PID %2u, %llu bytes) %s -> handler\n",
			       cpu_id, (unsigned long long)req->id, req->pid,
			       (unsigned long long)req->len,
			       req->status == 0 ? "done" : "FAILED");
		else
			printf("\tOS: IRQ DMA #%llu (PID %2u, %llu bytes) %s -> handler\n",
			       (unsigned long long)req->id, req->pid,
			       (unsigned long long)req->len,
			       req->status == 0 ? "done" : "FAILED");

		/* Completion work of the request (unpin its frames) */
		if (req->done != NULL)
			req->done(req->ctx, req->status);

		/* Accounting. A process blocked on a busy region is woken (its
		 * regions may be free now: it retries its instruction). If this
		 * was the last IRQ of a parked (ended) process, take it: this
		 * handler releases its memory now. */
		struct pcb_t *reap = NULL;
		struct pcb_t *wake = NULL;
		int reap_failed = 0;

		pthread_mutex_lock(&dma_lock);
		a = dma_acct_find(req->pid, 0);
		if (a != NULL) {
			a->pending--;
			if (req->status != 0)
				a->failed++;
			if (a->blocked != NULL) {
				wake = a->blocked;
				a->blocked = NULL;
			}
			if (a->pending == 0 && a->parked != NULL) {
				reap = a->parked;
				reap_failed = a->failed;
				dma_acct_remove(a);
			}
		}
		pthread_mutex_unlock(&dma_lock);

		free(req);
		n++;

		if (wake != NULL) {
			if (cpu_id >= 0)
				printf("\tCPU %d: wake PID %2d (DMA IRQ), back to ready queue\n",
				       cpu_id, wake->pid);
			add_proc(wake);
			atomic_fetch_sub(&dma_waiting, 1);
		}
		if (reap != NULL) {
			proc_cleanup(reap, cpu_id, reap_failed);
			/* only now: an idle CPU must not stop before the cleanup */
			atomic_fetch_sub(&dma_waiting, 1);
		}
	}
	return n;
}

int dma_block(struct pcb_t *proc, int cpu_id)
{
	struct dma_acct *a;

	pthread_mutex_lock(&dma_lock);
	a = dma_acct_find(proc->pid, 0);
	if (a == NULL || a->pending == 0) {
		/* Every IRQ of the process was handled meanwhile, so its
		 * regions are free: no wait, the instruction is retried. */
		pthread_mutex_unlock(&dma_lock);
		return 0;
	}
	/* pending > 0 under dma_lock: an IRQ of this process is still to be
	 * handled, and its handler (which takes dma_lock) will wake us. */
	finish_proc(proc);              /* leave the running list first */
	a->blocked = proc;
	atomic_fetch_add(&dma_waiting, 1);
	printf("\tCPU %d: PID %2d blocked, waits for DMA IRQ (%d pending)\n",
	       cpu_id, proc->pid, a->pending);
	pthread_mutex_unlock(&dma_lock);
	return DMA_BLOCKED;
}

int dma_process_exit(struct pcb_t *proc, int cpu_id)
{
	struct dma_acct *a;
	int failed = 0;

	pthread_mutex_lock(&dma_lock);
	a = dma_acct_find(proc->pid, 0);
	if (a != NULL && a->pending > 0) {
		/* Requests still in flight: park the process, do not wait.
		 * Decided under dma_lock, so the last IRQ cannot be missed:
		 * either it is handled before (pending == 0, cleaned up here)
		 * or after (its handler sees "parked" and cleans up). */
		finish_proc(proc);      /* leave the running list BEFORE the
					 * handler may free the PCB */
		a->parked = proc;
		atomic_fetch_add(&dma_waiting, 1);
		if (cpu_id >= 0)
			printf("\tCPU %d: PID %2d ended, waits for %d DMA IRQ(s): parked\n",
			       cpu_id, proc->pid, a->pending);
		pthread_mutex_unlock(&dma_lock);
		return DMA_PARKED;
	}
	if (a != NULL) {
		failed = a->failed;
		dma_acct_remove(a);
	}
	pthread_mutex_unlock(&dma_lock);
	return failed;
}

int dma_waiting_count(void)
{
	return atomic_load(&dma_waiting);
}

/* The only thread that touches the RTL simulation */
static void *dma_worker(void *arg)
{
	(void)arg;

	while (1) {
		struct dma_req *req;

		pthread_mutex_lock(&dma_lock);
		while (dma_head == NULL && !dma_stop)
			pthread_cond_wait(&dma_work, &dma_lock);
		if (dma_head == NULL) {
			/* stop requested and nothing left to do */
			pthread_mutex_unlock(&dma_lock);
			break;
		}
		req = dma_head;
		dma_head = req->next;
		if (dma_head == NULL)
			dma_tail = NULL;
		pthread_mutex_unlock(&dma_lock);

		req->status = do_dma(NULL, req->src, req->dst, req->len);

		/* Raise the IRQ: hand the finished request to the CPUs. Its
		 * frames stay pinned until a CPU runs the handler. */
		req->next = NULL;
		pthread_mutex_lock(&dma_lock);
		if (irq_tail != NULL)
			irq_tail->next = req;
		else
			irq_head = req;
		irq_tail = req;
		atomic_fetch_add(&irq_count, 1);
		pthread_mutex_unlock(&dma_lock);
	}
	return NULL;
}

/* Initialise the RTL simulation, then start the worker */
static int dma_service_start(void)
{
	if (rtl_dma_init_simulation() != 0) {
		printf("Cannot initialize RTL simulation\n");
		return -1;
	}
	pthread_mutex_lock(&dma_lock);
	dma_stop = 0;
	dma_running = 1;
	pthread_mutex_unlock(&dma_lock);
	if (pthread_create(&dma_thread, NULL, dma_worker, NULL) != 0) {
		printf("Cannot start the DMA worker\n");
		pthread_mutex_lock(&dma_lock);
		dma_running = 0;
		pthread_mutex_unlock(&dma_lock);
		rtl_dma_cleanup_simulation();
		return -1;
	}
	return 0;
}

/* Let the worker finish what is queued, join it, release the RTL */
static void dma_service_stop(void)
{
	struct dma_acct *a;

	if (!dma_running)
		return;
	pthread_mutex_lock(&dma_lock);
	dma_stop = 1;
	pthread_cond_broadcast(&dma_work);
	pthread_mutex_unlock(&dma_lock);
	pthread_join(dma_thread, NULL);

	/* The CPUs stop only when no process is parked, so normally nothing
	 * is left; handle stragglers anyway (this also cleans up a process
	 * still parked) so that no frame stays pinned. */
	dma_handle_irqs(-1);

	pthread_mutex_lock(&dma_lock);
	dma_running = 0;
	while (dma_accts != NULL) {
		a = dma_accts;
		dma_accts = a->next;
		free(a);
	}
	pthread_mutex_unlock(&dma_lock);
	rtl_dma_cleanup_simulation();
}

#else /* !USE_DMA: no DMA, requests are refused */

int dma_submit(uint32_t pid, uint64_t source, uint64_t destination, uint64_t length,
	       dma_done_fn done, void *ctx)
{
	(void)pid; (void)source; (void)destination; (void)length;
	(void)done; (void)ctx;
	return -1;
}

int dma_pending_for(uint32_t pid)
{
	(void)pid;
	return 0;
}

int dma_handle_irqs(int cpu_id)
{
	(void)cpu_id;
	return 0;
}

int dma_process_exit(struct pcb_t *proc, int cpu_id)
{
	(void)proc;
	(void)cpu_id;
	return 0;
}

int dma_block(struct pcb_t *proc, int cpu_id)
{
	(void)proc;
	(void)cpu_id;
	return 0;
}

int dma_waiting_count(void)
{
	return 0;
}

static void dma_service_stop(void)
{
}

#endif /* USE_DMA */

/*
 * proc_cleanup - release a process that ran its last instruction and has no
 * DMA request left (called by the CPU that ran it, or by the DMA interrupt
 * handler that handled its last IRQ). Prints "Processed .. has finished".
 * Order (API_CONTRACT §4.5): unregister -> kernel regions -> user memory
 * -> mm -> running list -> PCB.
 */
static void proc_cleanup(struct pcb_t *proc, int cpu_id, int dma_failed)
{
	if (dma_failed > 0)
		printf("\tCPU %d: PID %2d: %d DMA request(s) failed\n",
		       cpu_id, proc->pid, dma_failed);

	/* 1. Unregister: syscalls can no longer find this PCB */
	pthread_mutex_lock((pthread_mutex_t *)proc->krnl->registry_lock);
	for (int j = 0; j < MAX_PROCESS_REGISTRY; j++) {
		if (proc->krnl->proc_registry[j] == proc) {
			proc->krnl->proc_registry[j] = NULL;
			break;
		}
	}
	pthread_mutex_unlock((pthread_mutex_t *)proc->krnl->registry_lock);
#ifdef MM_PAGING
	/* Memory statistics of the process, while its page table exists */
	print_proc_mem_stats(proc);

	/* 2. Kernel regions owned by the process */
	for (int k = 0; k < PAGING_MAX_SYMTBL_SZ; k++) {
		if (proc->kmap_slot[k] != -1)
			__kfree(proc, 0, k);
	}

	/* 3. User memory, then the mm itself */
	if (proc->mm != NULL) {
		/* frames, swap slots, page table, FIFO, vm areas */
		free_pcb_memph(proc);
		free(proc->mm);
		proc->mm = NULL;
	}
#endif
	if (cpu_id >= 0)
		printf("\tCPU %d: Processed %2d has finished\n", cpu_id, proc->pid);
	else
		printf("\tOS: Processed %2d has finished\n", proc->pid);
	/* 4. Leave the scheduler's running list, then free the PCB */
	finish_proc(proc);
	free(proc->code->text);
	free(proc->code);
	free(proc->page_table); /* legacy field, may be NULL */
	free(proc);
}

/*
 * CPU thread. Rules for the timer:
 *  - every slot, this thread must call next_slot() exactly once
 *  - when it exits, it must call detach_event()
 */
static void *cpu_routine(void *args)
{
	struct timer_id_t *timer_id = ((struct cpu_args *)args)->timer_id;
	int id = ((struct cpu_args *)args)->id;
	int time_left = 0;
	struct pcb_t *proc = NULL;

	while (1) {
		/* 0. Interrupt check between instructions (spec Figure 8):
		 *    run the handler of every IRQ the DMA raised since the
		 *    last slot, then go on with the current process. */
		dma_handle_irqs(id);

		/* 1. Handle the current process, if any */
		if (proc != NULL) {
			if (proc->pc == proc->code->size) {
				/* Last instruction done. With DMA requests still in
				 * flight the process is parked (its memory must stay
				 * until the RTL is done) and the handler of its last IRQ
				 * cleans it up; this CPU does not wait. */
				int dma_failed = dma_process_exit(proc, id);

				/* DMA_PARKED: proc may already be freed by a handler on
				 * another CPU, do not touch it */
				if (dma_failed != DMA_PARKED)
					proc_cleanup(proc, id, dma_failed);
				proc = NULL;
			} else if (time_left == 0) {
				/* The process used up its time slice */
				printf("\tCPU %d: Put process %2d to run queue\n",
				       id, proc->pid);
				put_proc(proc);
				proc = NULL;
			}
		}

		/* 2. No process: ask the scheduler for a new one */
		if (proc == NULL) {
			/* Read "done" BEFORE get_proc(): if the loader adds the
			 * last process and sets done between the two calls, we
			 * must not exit and miss that process. */
			int finished = atomic_load(&done);

			proc = get_proc();
			if (proc == NULL) {
				/* Stop only when no process is parked or blocked: an
				 * idle CPU keeps ticking to handle their IRQs (step 0).
				 * The handler re-queues a woken process before it
				 * lowers the count, so it cannot be missed here. */
				if (finished && dma_waiting_count() == 0) {
					printf("\tCPU %d stopped\n", id);
					break;
				}
				/* Maybe new processes arrive in later slots */
				next_slot(timer_id);
				continue;
			}
			printf("\tCPU %d: Dispatched process %2d\n",
			       id, proc->pid);
			time_left = time_slot;
		}

		/* 3. Run one instruction in this slot. A failing instruction is
		 * reported and the process goes on with the next one. An
		 * instruction that hits a region still used by a queued DMA copy
		 * did nothing (pc rewound): the PROCESS is blocked until a DMA
		 * IRQ wakes it, and this CPU takes another process next slot. */
		if (proc->pc < proc->code->size) {
			int rc = run(proc);

			if (rc == LIBMEM_DMA_BUSY) {
				if (dma_block(proc, id) == DMA_BLOCKED)
					proc = NULL;    /* now owned by the handler */
				/* else: the DMA finished meanwhile, retry next slot */
			} else if (rc != 0) {
				printf("\tCPU %d: PID %2d: instruction at pc=%u failed\n",
				       id, proc->pid, proc->pc - 1);
			}
		}
		time_left--;
		next_slot(timer_id);
	}
	detach_event(timer_id);
	pthread_exit(NULL);
}

static void *ld_routine(void *args)
{
#ifdef MM_PAGING
	struct memphy_struct *mram = ((struct mmpaging_ld_args *)args)->mram;
	struct memphy_struct **mswp = ((struct mmpaging_ld_args *)args)->mswp;
	struct memphy_struct *active_mswp = ((struct mmpaging_ld_args *)args)->active_mswp;
	int active_mswp_id = ((struct mmpaging_ld_args *)args)->active_mswp_id;
	struct timer_id_t *timer_id = ((struct mmpaging_ld_args *)args)->timer_id;
#else
	struct timer_id_t *timer_id = (struct timer_id_t *)args;
#endif
	int i = 0;

#ifdef MM_PAGING
	os.mram = mram;
	os.mswp = mswp;
	os.active_mswp = active_mswp;
	os.active_mswp_id = active_mswp_id;
	/* Shared kernel address space: init_mm(.., NULL) creates its root. */
	os.mm = (struct mm_struct *)calloc(1, sizeof(struct mm_struct));
	if (os.mm == NULL || init_mm(os.mm, NULL) != 0) {
		printf("Cannot initialize kernel address space\n");
		exit(1);
	}
#ifdef MM64
	/* Borrowed alias of the kernel root: never allocated/freed separately */
	os.krnl_pgd = os.mm->pgd;
	os.krnl_p4d = NULL;
	os.krnl_pud = NULL;
	os.krnl_pmd = NULL;
	os.krnl_pt = NULL;
#else
	os.krnl_pgd = (uint32_t *)calloc(PAGING_MAX_PGN, sizeof(uint32_t));
#endif
#endif
	printf("ld_routine\n");

	while (i < num_processes) {
		struct pcb_t *proc = load(ld_processes.path[i]);

		for (int k = 0; k < PAGING_MAX_SYMTBL_SZ; k++) proc->kmap_slot[k] = -1;
		proc->krnl = &os;

#ifdef MLQ_SCHED
		if (ld_processes.prio[i] >= MAX_PRIO) {
			printf("\tInvalid priority %lu for %s, clamp to %d\n",
			       ld_processes.prio[i], ld_processes.path[i],
			       MAX_PRIO - 1);
			ld_processes.prio[i] = MAX_PRIO - 1;
		}
		proc->prio = ld_processes.prio[i];
#endif
		/* Wait until the start time of this process */
		while (current_time() < ld_processes.start_time[i]) {
			next_slot(timer_id);
		}
#ifdef MM_PAGING
		proc->mm = (struct mm_struct *)calloc(1, sizeof(struct mm_struct));
		if (proc->mm == NULL || init_mm(proc->mm, proc) != 0) {
			printf("Cannot initialize address space of %s\n",
			       ld_processes.path[i]);
			exit(1);
		}
#endif
		/* Đăng ký tiến trình vào Kernel Registry sau khi đã khởi tạo xong mm */
		pthread_mutex_lock((pthread_mutex_t *)os.registry_lock);
		for (int j = 0; j < MAX_PROCESS_REGISTRY; j++) {
			if (os.proc_registry[j] == NULL) {
				os.proc_registry[j] = proc;
				break;
			}
		}
		pthread_mutex_unlock((pthread_mutex_t *)os.registry_lock);
		
#ifdef MLQ_SCHED
		printf("\tLoaded a process at %s, PID: %d PRIO: %lu\n",
		       ld_processes.path[i], proc->pid, ld_processes.prio[i]);
#else
		printf("\tLoaded a process at %s, PID: %d\n",
		       ld_processes.path[i], proc->pid);
#endif
		add_proc(proc);
		free(ld_processes.path[i]);
		i++;
		next_slot(timer_id);
	}
	free(ld_processes.path);
	free(ld_processes.start_time);
#ifdef MLQ_SCHED
	free(ld_processes.prio);
#endif
	atomic_store(&done, 1);
	detach_event(timer_id);
	pthread_exit(NULL);
}

#if defined(MM_PAGING) && !defined(MM_FIXED_MEMSZ)
/* Memory used when a config file has no memory line (scheduler-only
 * configs such as sched*, os_1_singleCPU_mlq): same sizes as the
 * paging configs that run the same processes (os_1_singleCPU_mlq_paging). */
#define CFG_DEFAULT_RAMSZ  1048576UL   /* 1 MiB  */
#define CFG_DEFAULT_SWP0SZ 16777216UL  /* 16 MiB */

/*
 * read_memsz_line - read the optional memory line of a config file
 *   MEM_RAM_SZ MEM_SWP0_SZ MEM_SWP1_SZ MEM_SWP2_SZ MEM_SWP3_SZ
 * (size 0 = swap device not used).
 * The line is recognised by its shape: exactly 5 unsigned numbers. A
 * process line ("start_time path [prio]") has a non-numeric second token.
 * Without a memory line the default sizes are used and the file position
 * is restored, so the line is read again as the first process line.
 */
static void read_memsz_line(FILE *file)
{
	char line[256];
	unsigned long sz[1 + PAGING_MAX_MMSWP];
	char extra[2];
	long pos = ftell(file);
	int sit;

	if (fgets(line, sizeof(line), file) != NULL &&
	    sscanf(line, "%lu %lu %lu %lu %lu %1s", &sz[0], &sz[1], &sz[2],
		   &sz[3], &sz[4], extra) == 1 + PAGING_MAX_MMSWP) {
		memramsz = sz[0];
		for (sit = 0; sit < PAGING_MAX_MMSWP; sit++)
			memswpsz[sit] = sz[1 + sit];
		return;
	}

	/* No memory line: defaults, and re-read this line as a process */
	memramsz = CFG_DEFAULT_RAMSZ;
	memswpsz[0] = CFG_DEFAULT_SWP0SZ;
	for (sit = 1; sit < PAGING_MAX_MMSWP; sit++)
		memswpsz[sit] = 0;
	if (pos < 0 || fseek(file, pos, SEEK_SET) != 0) {
		printf("Bad configure file: cannot re-read line 2\n");
		exit(1);
	}
}
#endif

static void read_config(const char *path)
{
	FILE *file;
	int i;

	if ((file = fopen(path, "r")) == NULL) {
		printf("Cannot find configure file at %s\n", path);
		exit(1);
	}
	if (fscanf(file, "%d %d %d\n", &time_slot, &num_cpus,
		   &num_processes) != 3) {
		printf("Bad configure file: expected "
		       "[time slice] [N CPU] [M processes]\n");
		exit(1);
	}
	ld_processes.path = (char **)malloc(sizeof(char *) * num_processes);
	ld_processes.start_time = (unsigned long *)
		malloc(sizeof(unsigned long) * num_processes);
#ifdef MM_PAGING
	int sit;
#ifdef MM_FIXED_MEMSZ
	/* Backward compatible with the legacy config file (one line only) */
	memramsz = 0x100000000;
	memswpsz[0] = 0x1000000;
	for (sit = 1; sit < PAGING_MAX_MMSWP; sit++)
		memswpsz[sit] = 0;
#else
	/* Optional memory line; scheduler-only configs have none */
	(void)sit;
	read_memsz_line(file);
#endif
#endif

#ifdef MLQ_SCHED
	ld_processes.prio = (unsigned long *)
		malloc(sizeof(unsigned long) * num_processes);
#endif
	for (i = 0; i < num_processes; i++) {
		char proc[100];
		int n;

		ld_processes.path[i] = (char *)malloc(PATH_LEN);
#ifdef MLQ_SCHED
		n = fscanf(file, "%lu %99s %lu\n", &ld_processes.start_time[i],
			   proc, &ld_processes.prio[i]);
		if (n != 3) {
#else
		n = fscanf(file, "%lu %99s\n", &ld_processes.start_time[i],
			   proc);
		if (n != 2) {
#endif
			printf("Bad configure file at process line %d\n", i);
			exit(1);
		}
		snprintf(ld_processes.path[i], PATH_LEN, "input/proc/%s", proc);
	}
	fclose(file);
}

int main(int argc, char *argv[])
{
	char path[PATH_LEN];
	int i;

	/* Read config */
	if (argc != 2) {
		printf("Usage: os [path to configure file]\n");
		return 1;
	}
	snprintf(path, sizeof(path), "input/%s", argv[1]);
	read_config(path);

	pthread_t *cpu = (pthread_t *)malloc(num_cpus * sizeof(pthread_t));
	struct cpu_args *args =
		(struct cpu_args *)malloc(sizeof(struct cpu_args) * num_cpus);
	pthread_t ld;

	/* Init timer: one event per thread (each CPU + loader) */
	for (i = 0; i < num_cpus; i++) {
		args[i].timer_id = attach_event();
		args[i].id = i;
	}
	struct timer_id_t *ld_event = attach_event();
	start_timer();

#ifdef MM_PAGING
	/* Init all MEMPHY: 1 MEMRAM and n of MEMSWP. Zero them first: a swap
	 * device of size 0 is not formatted and must not hold garbage lists. */
	int rdmflag = 1; /* random access memory */

	struct memphy_struct mram;
	struct memphy_struct mswp[PAGING_MAX_MMSWP];
	/* krnl_t.mswp is an array of POINTERS to the devices */
	struct memphy_struct *mswp_ptr[PAGING_MAX_MMSWP];
	int sit;

#ifdef MM64
	/* A PTE can only address PAGING64_MAX_RAMSZ of RAM (16-bit FPN) and
	 * PAGING64_MAX_SWPSZ per swap device: larger devices are clamped. */
	if (memramsz > PAGING64_MAX_RAMSZ) {
		printf("RAM size %lu exceeds the %llu bytes a PTE can address, "
		       "clamped\n", memramsz, PAGING64_MAX_RAMSZ);
		memramsz = PAGING64_MAX_RAMSZ;
	}
	for (sit = 0; sit < PAGING_MAX_MMSWP; sit++) {
		if (memswpsz[sit] > PAGING64_MAX_SWPSZ) {
			printf("SWAP%d size %lu exceeds %llu bytes, clamped\n",
			       sit, memswpsz[sit], PAGING64_MAX_SWPSZ);
			memswpsz[sit] = PAGING64_MAX_SWPSZ;
		}
	}
#endif

	if (init_memphy(&mram, memramsz, rdmflag) != 0) {
		printf("Cannot initialize RAM of %lu bytes\n", memramsz);
		exit(1);
	}

	/* init_memphy() fully resets each device (size 0 = valid empty device) */
	for (sit = 0; sit < PAGING_MAX_MMSWP; sit++) {
		if (init_memphy(&mswp[sit], memswpsz[sit], rdmflag) != 0) {
			printf("Cannot initialize SWAP%d of %lu bytes\n",
			       sit, memswpsz[sit]);
			exit(1);
		}
		mswp_ptr[sit] = &mswp[sit];
	}

#ifdef USE_DMA
	/* The DMA reads and writes the OS RAM directly through the system bus */
	if (mram.maxsz <= 0 ||
	    memory_bank_attach(mram.storage, (size_t)mram.maxsz) == MEMORY_BANK_INVALID) {
		printf("Cannot attach the RAM (%lu bytes) to the DMA bus\n", memramsz);
		return 1;
	}
	if (dma_service_start() != 0)
		return 1;
#endif

	/* In paging mode, system memory is passed to each PCB via the loader */
	struct mmpaging_ld_args *mm_ld_args =
		(struct mmpaging_ld_args *)calloc(1, sizeof(struct mmpaging_ld_args));

	mm_ld_args->timer_id = ld_event;
	mm_ld_args->mram = &mram;
	mm_ld_args->mswp = mswp_ptr;
	mm_ld_args->active_mswp = &mswp[0];
	mm_ld_args->active_mswp_id = 0;
#endif

	/*Khởi tạo Process Registry cho Kernel*/
	os.registry_lock = malloc(sizeof(pthread_mutex_t));
    pthread_mutex_init((pthread_mutex_t *)os.registry_lock, NULL);
    for (int j = 0; j < MAX_PROCESS_REGISTRY; j++) {
        os.proc_registry[j] = NULL;
    }

	/* Init scheduler */
	init_scheduler();

	/* Run loader and CPUs */
#ifdef MM_PAGING
	pthread_create(&ld, NULL, ld_routine, (void *)mm_ld_args);
#else
	pthread_create(&ld, NULL, ld_routine, (void *)ld_event);
#endif
	for (i = 0; i < num_cpus; i++) {
		pthread_create(&cpu[i], NULL, cpu_routine, (void *)&args[i]);
	}

	/* Wait for CPUs and loader to finish */
	for (i = 0; i < num_cpus; i++) {
		pthread_join(cpu[i], NULL);
	}
	pthread_join(ld, NULL);

	/* Every process has ended, and a process only ends after its DMA
	 * requests completed, so the DMA has nothing left to do. */
	dma_service_stop();
#ifdef USE_DMA
	memory_bank_cleanup();
#endif
#ifdef MM_PAGING
	/* every process has ended: totals, swap traffic, kernel page table */
	print_mem_stats_summary(&os);
#endif

	/* Stop timer */
	stop_timer();
	finish_scheduler();     /* every queue is empty: release them */

	free(cpu);
	free(args);
#ifdef MM_PAGING
	/* RAM and swap contents: every thread is done with them */
	free(mram.storage);
	for (sit = 0; sit < PAGING_MAX_MMSWP; sit++)
		free(mswp[sit].storage);
	free(mm_ld_args);
#endif
	return 0;
}
