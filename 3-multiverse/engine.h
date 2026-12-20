/* engine.h - what main.c and the tests need from engine.c */
#ifndef ENGINE_H
#define ENGINE_H
#include <stddef.h>
#include <stdio.h>
#include "mv.h"

#define MAX_STEPS 2000               /* a longer timeline counts as "runs forever" */

typedef enum { ENDED_WELL, CHECK_FAILED, DEADLOCK, TOO_LONG, REDUNDANT } ending;

typedef struct { int tid, line; char text[40]; } step;
typedef struct {                     /* what happened in one timeline */
    ending how;
    int line, depth, nsteps;
    char why[160];
    step steps[MAX_STEPS];
} result;

/* One decision: who could run, who did, and which options were tried before. */
typedef struct {
    int enabled, tried, sleeping;    /* bit sets of threads */
    int pick, current, current_yields, preemptions;
} node;

typedef struct {
    /* settings */
    int bound;                       /* most preemptions allowed in one timeline */
    int use_sleep_sets;              /* skip timelines that only swap independent steps */
    long max_runs;
    /* progress */
    node path[MAX_STEPS];
    int length, complete;
    long runs, redundant, steps;
    result *out;
} explorer;

typedef struct { int seen; char text[200]; } race_note;
extern race_note race_found;
extern unsigned long long outcomes_seen;

int  explore(explorer *x, const mv_case *c, result *failure);   /* 1 = no failure found */
int  replay(explorer *x, const mv_case *c, const char *schedule, result *out);
void explain_stuck(FILE *f);         /* after a deadlock: who waits for what */
const char *thread_name(int t);
int  thread_count(void);
#endif
