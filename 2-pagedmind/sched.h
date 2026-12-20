/* sched.h - who gets the GPU next? (OSTEP ch 7 to 9)
 *
 *   job                a request
 *   time slice         a few tokens
 *   response time      how long until the first character appears ("time to first token")
 *   turnaround time    how long until the answer is complete
 */
#ifndef SCHED_H
#define SCHED_H
#include "mem.h"

#define MAX_REQUESTS 64
#define LEVELS 3

typedef enum { FCFS, STCF, RR, MLFQ, FAIR, NSCHED } discipline;
extern const char *const sched_names[];

typedef struct {
    /* what the user sent */
    char letter;
    long arrival;                    /* all times are in microseconds */
    int  tickets;                    /* share of the GPU, for FAIR */
    unsigned seed;                   /* for choosing among likely characters */
    int  fork_of;                    /* -1, or: answer the same prompt as that request, sharing its memory */
    uint8_t tokens[CONTEXT + 1];     /* the prompt, and behind it the answer as it is written */
    int  nprompt, ntokens;
    int  length;                     /* the final number of tokens. Only STCF may look: nobody knows it. */
    /* what we keep for it: the "process control block" (ch 4.5) */
    enum { NOT_HERE, READY, DONE } state;
    space mem;
    int  pos;                        /* tokens processed so far: the program counter */
    int  level;                      /* MLFQ queue, 0 is the best */
    long slice_used, queued;         /* time used in this slice; number drawn when joining the queue */
    double vruntime;                 /* FAIR: time used, divided by tickets */
    long first, finish;              /* when the first character came, when the last one */
} request;

typedef struct {
    discipline how;
    long slice;                      /* time slice. MLFQ doubles it on every lower level */
    long boost;                      /* MLFQ: every so often all go back to the top (ch 8.3) */
} sched_config;

typedef struct { long clock, moving, switches, steps; } sched_stats;

/* How long things take. These are rough numbers for a 7B model on one consumer
 * GPU. The scheduler runs on this simulated clock, so that results are the
 * same on every computer. The model itself is real and really computes. */
#define DECODE_US 20000L             /* writing one token */
#define PROMPT_US 500L               /* reading one token of the prompt (they go in bundles) */

void request_init(request *r, char letter, long arrival, const char *prompt, unsigned seed);
/* Runs all requests to the end. `watch` may be NULL; it is called after every token. */
sched_stats sched_run(request *r, int n, sched_config c, void (*watch)(const request *running, long start, long end));
#endif
