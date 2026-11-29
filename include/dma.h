/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * DMA Interface Header
 */

#ifndef __DMA_H__
#define __DMA_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declaration */
struct pcb_t;

/*
 * do_dma - perform DMA function, synchronously (implemented in
 *          dma_c_testbench.cpp). Only the DMA worker calls it.
 * caller: process control block (not used)
 * source: PHYSICAL source offset, in the OS RAM
 * destination: PHYSICAL destination offset, in the OS RAM
 * length: number of bytes to copy
 * Returns 0 on success, -1 on failure.
 */
int do_dma(struct pcb_t *caller, uint64_t source, uint64_t destination, uint64_t length);

/*
 * Asynchronous DMA requests (implemented in os.c).
 *
 * A request is queued and executed later by the DMA worker thread, so the
 * CPU that submits it does not wait for the RTL simulation.
 */

/*
 * Completion function of a request (status 0 = copied, -1 = failed). It is
 * the place to unpin the frames used by the request. It is called by the
 * DMA interrupt handler, on the CPU thread that handles the IRQ (see
 * dma_handle_irqs), with no OS lock held; it must be short.
 */
typedef void (*dma_done_fn)(void *ctx, int status);

/*
 * dma_submit - queue a copy of PHYSICAL offsets, on behalf of process pid.
 * done may be NULL. Returns 0 if queued, -1 if the DMA service is not
 * running or memory is short. Never blocks for the copy.
 */
int dma_submit(uint32_t pid, uint64_t source, uint64_t destination, uint64_t length,
               dma_done_fn done, void *ctx);

/* Number of requests of process pid whose IRQ has not been handled yet. */
int dma_pending_for(uint32_t pid);

/*
 * dma_handle_irqs - DMA interrupt handler. When the DMA finishes a request
 * it raises an IRQ (queues the request); a CPU calls this between two
 * instructions to handle every raised IRQ: log, completion function,
 * accounting. cpu_id is the handling CPU (-1: the OS at shutdown).
 * Call with no lock held. Returns the number of IRQs handled.
 */
int dma_handle_irqs(int cpu_id);

/* dma_process_exit() result: the process was parked */
#define DMA_PARKED (-1)

/*
 * dma_process_exit - called by CPU cpu_id when process proc has run its
 * last instruction. Never blocks.
 *  - No request left: drops its bookkeeping and returns how many of its
 *    requests failed (>= 0); the caller releases the process now.
 *  - Requests still in flight: PARKS the process and returns DMA_PARKED.
 *    The caller must not touch it any more: the interrupt handler that
 *    handles its last IRQ releases it (its frames stay valid until then).
 */
int dma_process_exit(struct pcb_t *proc, int cpu_id);

/* dma_block() result: the process was blocked */
#define DMA_BLOCKED 1

/*
 * dma_block - called by CPU cpu_id when the current instruction of proc
 * returned LIBMEM_DMA_BUSY (it touches a region a queued DMA copy still
 * uses; pc is already rewound). Never blocks the CPU.
 *  - Some DMA IRQ of the process is still to be handled: the process leaves
 *    the running list, becomes BLOCKED and DMA_BLOCKED is returned; the
 *    caller must drop it. The handler of its next IRQ puts it back in the
 *    ready queue, and it retries the instruction.
 *  - Otherwise (all its IRQs handled meanwhile): returns 0, the caller
 *    keeps the process and the instruction is retried next slot.
 */
int dma_block(struct pcb_t *proc, int cpu_id);

/* Number of processes waiting for DMA IRQs (parked + blocked). A CPU must
 * not stop while it is non-zero: it has to handle those IRQs. */
int dma_waiting_count(void);

#ifdef __cplusplus
}
#endif

#endif /* __DMA_H__ */
