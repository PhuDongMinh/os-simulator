
#ifndef QUEUE_H
#define QUEUE_H

#include "common.h"

/* Initial capacity of a queue. It is not a limit any more: enqueue() grows
 * the array, so no process is ever dropped because a queue is "full". */
#define MAX_QUEUE_SIZE 50

/* A zero-initialized queue_t (static storage, calloc, or {0}) is a valid
 * empty queue: proc is allocated by the first enqueue(). */
struct queue_t {
	struct pcb_t ** proc;   /* proc[0 .. size-1], capacity cap */
	int size;
	int cap;
};

/* Append proc. Returns 0, or -1 (and prints why) if proc could not be
 * queued: NULL argument or no host memory to grow the queue. */
int enqueue(struct queue_t * q, struct pcb_t * proc);

/* Release the array of an EMPTY or abandoned queue (size and cap -> 0) */
void queue_release(struct queue_t * q);

struct pcb_t * dequeue(struct queue_t * q);

struct pcb_t *purgequeue(struct queue_t *q, struct pcb_t *proc);

int empty(struct queue_t * q);

#endif

