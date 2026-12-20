/* sched.c - the scheduler. Read sched.h first, then sched_run() at the bottom. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "sched.h"

const char *const sched_names[] = { "FCFS", "STCF", "RR", "MLFQ", "FAIR" };

static sched_config config;
static request *all; static int count;
static long tickets_drawn;           /* queue numbers, like at the bank */

void request_init(request *r, char letter, long arrival, const char *prompt, unsigned seed) {
    memset(r, 0, sizeof *r);
    r->letter = letter; r->arrival = arrival; r->seed = seed; r->tickets = 1; r->fork_of = -1;
    for (const char *p = prompt; *p && r->nprompt < CONTEXT - 1; p++) r->tokens[r->nprompt++] = (uint8_t)token_of(*p);
    r->ntokens = r->nprompt;
}

/* ---------- the policies ------------------------------------------------------ */

static long slice_of(const request *r) {
    switch (config.how) {
    case RR: case FAIR: return config.slice;
    case MLFQ: return config.slice << r->level;
    default: return 1L << 60;        /* FCFS, STCF: no time limit */
    }
}

/* Should `a` run before `b`? Every scheduler in this project is one line here. */
static int before(const request *a, const request *b) {
    switch (config.how) {
    case FCFS: case RR: break;       /* only the queue counts */
    case STCF: { int x = a->length - a->pos, y = b->length - b->pos; if (x != y) return x < y; break; }
    case MLFQ: if (a->level != b->level) return a->level < b->level; break;
    case FAIR: if (a->vruntime != b->vruntime) return a->vruntime < b->vruntime; break;
    default: break;
    }
    return a->queued < b->queued;
}

static request *pick(request *current) {
    request *best = NULL;
    for (int i = 0; i < count; i++)
        if (all[i].state == READY && (!best || before(&all[i], best))) best = &all[i];
    /* FAIR would like to switch after every token. A started time slice forbids
     * it. (slice_used is 0 when the slice has just ended.) */
    if (config.how == FAIR && current && current->state == READY && current->slice_used > 0) return current;
    return best;
}

/* The time slice is over: to the back of the queue. */
static void slice_over(request *r) {
    if (config.how == MLFQ && r->level < LEVELS - 1) r->level++;    /* you look like a long job (ch 8, rule 4) */
    r->queued = ++tickets_drawn;
    r->slice_used = 0;
}

static void enter(request *r) {
    double least = -1;
    for (int i = 0; i < count; i++)
        if (all[i].state == READY && (least < 0 || all[i].vruntime < least)) least = all[i].vruntime;
    r->vruntime = least < 0 ? 0 : least;                /* a newcomer gets no credit for the time before it came */
    r->state = READY; r->queued = ++tickets_drawn;
}

/* ---------- one token ------------------------------------------------------------ */

static int choose_token(const float *scores, unsigned *seed) {
    float p[VOCAB], max = scores[0], sum = 0;
    for (int i = 1; i < VOCAB; i++) if (scores[i] > max) max = scores[i];
    for (int i = 0; i < VOCAB; i++) sum += p[i] = expf((scores[i] - max) / 0.6f);
    *seed = *seed * 1103515245u + 12345u;
    float dice = (float)(*seed >> 16) / 65536.0f * sum;
    for (int i = 0; i < VOCAB; i++) if ((dice -= p[i]) < 0) return i;
    return 1;
}

static void add_token(request *r, const float *scores, long now) {
    int t = choose_token(scores, &r->seed);
    if (r->ntokens == r->nprompt) r->first = now;
    r->tokens[r->ntokens++] = (uint8_t)t;
    if (t == END_TOKEN || r->ntokens == CONTEXT) { r->state = DONE; r->finish = now; mem_close(&r->mem); }
}

static long one_step(request *r, long now, long *moving) {
    frame *frames[PAGES]; float scores[VOCAB];
    long us = mem_prepare(&r->mem, r->pos, frames);     /* page faults happen here */
    *moving += us;
    us += r->pos < r->nprompt - 1 ? PROMPT_US : DECODE_US;
    model_step(r->tokens[r->pos], r->pos, frames, scores);
    r->pos++;
    if (r->pos % PAGE == 0) mem_page_is_full(&r->mem, r->pos / PAGE - 1, r->tokens);
    if (r->pos < r->ntokens) return us;                 /* still reading the prompt */

    if (r->pos == r->nprompt)                           /* the prompt is read: now the copies can split off */
        for (int i = 0; i < count; i++)
            if (all[i].fork_of == r - all && all[i].state == NOT_HERE) {
                mem_fork(&all[i].mem, &r->mem);
                all[i].mem.letter = all[i].letter;
                all[i].pos = r->pos;
                enter(&all[i]);
                add_token(&all[i], scores, now + us);
            }
    add_token(r, scores, now + us);
    return us;
}

/* ---------- the main loop ---------------------------------------------------------- */

sched_stats sched_run(request *requests, int n, sched_config c, void (*watch)(const request *, long, long)) {
    sched_stats s = { 0 };
    request *current = NULL;
    long next_boost = c.boost;
    config = c; all = requests; count = n; tickets_drawn = 0;

    for (;;) {
        long next_arrival = -1; int ready = 0;
        for (int i = 0; i < n; i++) {                   /* who came in since we last looked? */
            request *r = &all[i];
            if (r->state == NOT_HERE && r->fork_of < 0) {
                if (r->arrival <= s.clock) {
                    r->pos = mem_open(&r->mem, r->tokens, r->nprompt);
                    r->mem.letter = r->letter;
                    enter(r);
                } else if (next_arrival < 0 || r->arrival < next_arrival) next_arrival = r->arrival;
            }
            ready += r->state == READY;
        }
        if (!ready) {
            if (next_arrival < 0) return s;             /* all done */
            s.clock = next_arrival;                     /* idle until the next one comes */
            continue;
        }
        if (c.how == MLFQ && c.boost && s.clock >= next_boost) {        /* rule 5: nobody starves */
            for (int i = 0; i < n; i++) all[i].level = 0;
            next_boost = s.clock + c.boost;
        }

        request *r = pick(current);
        s.switches += current != NULL && r != current;
        current = r;
        for (int i = 0; i < n; i++) {                   /* tell the memory manager what comes next */
            all[i].mem.turn = 0;
            for (int j = 0; j < n; j++)
                all[i].mem.turn += all[i].state == READY && all[j].state == READY && before(&all[j], &all[i]);
        }

        long us = one_step(r, s.clock, &s.moving);
        if (watch) watch(r, s.clock, s.clock + us);
        s.clock += us; s.steps++;
        r->slice_used += us;
        r->vruntime += (double)us / r->tickets;
        if (r->slice_used >= slice_of(r)) slice_over(r);
    }
}
