/* main.c - experiments. Each command answers one question from the book.
 *
 *   pagedmind ask "what is a page fault"    talk to the tiny model
 *   pagedmind demo       watch four requests share the GPU and its memory
 *   pagedmind sched      which scheduler is best?                      (ch 7, 8, 9)
 *   pagedmind slice      how long should a time slice be?              (ch 7.7)
 *   pagedmind evict      which page should leave?                      (ch 22)
 *   pagedmind share      why copy what is equal?                       (ch 16.4, 23.5)
 *   pagedmind tickets    can one user get three times as much?         (ch 9)
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "sched.h"

static request req[MAX_REQUESTS], saved[MAX_REQUESTS];
static int n;

static const char *questions[] = {
    "q: what is a page fault? a:", "q: why did the thread sleep? a:", "q: what is a deadlock? a:", "q: is the cache fast? a:",
    "q: why do we need pages? a:", "q: what is a zombie? a:", "q: why is the disk slow? a:", "q: what is a process? a:",
    "q: why did nobody wake up? a:", "q: what is a journal? a:", "q: why do threads need locks? a:", "q: what is a context switch? a:",
};

/* ---------- preparing a workload ---------------------------------------------- */

/* Run every request alone. That gives us the right answers to compare with, and
 * the lengths, which only the unrealistic scheduler STCF is allowed to use. */
static void measure_lengths(void) {
    for (int i = 0; i < n; i++) {
        static request one;
        one = req[i]; one.fork_of = -1; one.arrival = 0;
        mem_start((mem_config){ .frames = PAGES + 1, .evict = LRU });
        sched_run(&one, 1, (sched_config){ .how = FCFS }, NULL);
        req[i].length = one.ntokens;
    }
    memcpy(saved, req, sizeof req);
}
static sched_stats run(sched_config s, mem_config m, void (*watch)(const request *, long, long)) {
    memcpy(req, saved, sizeof req);
    mem_start(m);
    return sched_run(req, n, s, watch);
}

/* A normal day: a few people want long stories, many ask short questions. */
static void mixed_workload(void) {
    n = 0;
    for (int i = 0; i < 4; i++, n++) request_init(&req[n], (char)('A' + n), i * 100000L, "story: one night", 100 + (unsigned)i);
    for (int i = 0; i < 12; i++, n++) request_init(&req[n], (char)('a' + i), 1000000L + i * 1500000L, questions[i], 200 + (unsigned)i);
    measure_lengths();
}

/* One page of a 7B model is about 8 MB. Ordinary RAM is reached over PCIe with
 * about 25 GB/s, an SSD gives about 3 GB/s. */
#define RAM_US 330
#define SSD_US 2700
static const mem_config plenty = { .frames = 400, .evict = LRU, .page_us = RAM_US };
#define SLICE (8 * DECODE_US)
static const sched_config mlfq = { .how = MLFQ, .slice = SLICE, .boost = 10000000 };

/* ---------- commands ------------------------------------------------------------ */

static void print_text(const request *r) {
    printf("  %c  ", r->letter);
    for (int i = 0; i < r->ntokens - 1; i++) putchar(char_of(r->tokens[i]));
    printf("\n");
}

static void ask(const char *q) {
    char prompt[CONTEXT] = "q: ";
    size_t k = 3;
    for (; *q && k < 200; q++) prompt[k++] = (char)tolower((unsigned char)*q);
    if (prompt[k - 1] != '?') prompt[k++] = '?';
    strcpy(prompt + k, " a:");
    if (!strncmp(prompt, "q: story", 8)) strcpy(prompt, "story: one night");
    n = 1;
    request_init(&req[0], 'A', 0, prompt, (unsigned)time(NULL));
    memcpy(saved, req, sizeof req);
    run((sched_config){ .how = FCFS }, plenty, NULL);
    print_text(&req[0]);
    for (size_t i = 0; i < sizeof questions / sizeof questions[0]; i++) if (!strcmp(prompt, questions[i])) return;
    if (prompt[0] == 'q') {
        printf("\n  (Nonsense? The model has 180,000 numbers, not 180 billion, and knows 18 questions. Some of them:\n");
        for (size_t i = 0; i < sizeof questions / sizeof questions[0]; i++)
            printf("%s%.*s", i % 3 ? " | " : "\n     ", (int)strlen(questions[i]) - 6, questions[i] + 3);
        printf(" )\n");
    }
}

static char gantt[MAX_REQUESTS][101]; static long per_column;
static void draw(const request *r, long start, long end) {
    for (long t = start; t < end; t += per_column / 4 + 1) { long c = t / per_column; if (c < 100) gantt[r - req][c] = '#'; }
}
static int map_lines; static long next_map;
static void draw_map(const request *r, long start, long end) {
    (void)r; (void)start;
    if (end < next_map || map_lines-- <= 0) return;
    char map[512];
    mem_map(map);
    printf("  %5.1f s  %s\n", (double)end / 1e6, map);
    next_map += 1500000;
}

static void demo(void) {
    n = 0;
    request_init(&req[n++], 'A', 0, "story: one night", 1);
    request_init(&req[n++], 'B', 200000, "story: one night the kernel", 5);
    request_init(&req[n++], 'C', 1500000, questions[0], 3);
    request_init(&req[n++], 'D', 3000000, questions[1], 4);
    measure_lengths();
    mem_config small = { .frames = 22, .evict = FARTHEST, .share = 1, .page_us = RAM_US };

    for (int i = 0; i < n; i++) { memset(gantt[i], ' ', 70); gantt[i][70] = 0; }
    sched_stats s = run(mlfq, small, NULL);
    per_column = s.clock / 70 + 1;
    run(mlfq, small, draw);
    printf("Who has the GPU? (MLFQ, %.1f seconds from left to right)\n", (double)s.clock / 1e6);
    for (int i = 0; i < n; i++) printf("  %c |%s|\n", req[i].letter, gantt[i]);
    printf("\nWho is in which of the 22 frames? ( . free, * shared, - kept for reuse )\n");
    map_lines = 20; next_map = 1000000;
    run(mlfq, small, draw_map);
    printf("\nWhat they wrote:\n");
    for (int i = 0; i < n; i++) print_text(&req[i]);
    printf("\n%ld page faults, %ld pages written to swap, %ld writes saved by the dirty bit, %ld context switches\n",
           mem_count.faults, mem_count.moved_out, mem_count.saved_moves, s.switches);
}

static void averages(int from, int to, double *response, double *turnaround) {
    *response = *turnaround = 0;
    for (int i = from; i < to; i++) {
        *response += (double)(req[i].first - req[i].arrival) / 1e6 / (to - from);
        *turnaround += (double)(req[i].finish - req[i].arrival) / 1e6 / (to - from);
    }
}

static void sched(void) {
    mixed_workload();
    printf("4 long stories and 12 short questions, enough memory. Times in seconds.\n\n");
    printf("           first character after     complete after\n");
    printf("           questions   stories       questions   stories    switches\n");
    for (int h = 0; h < NSCHED; h++) {
        double r1, t1, r2, t2;
        sched_stats s = run((sched_config){ .how = (discipline)h, .slice = SLICE, .boost = mlfq.boost }, plenty, NULL);
        averages(4, n, &r1, &t1); averages(0, 4, &r2, &t2);
        printf("  %-6s   %9.2f %9.2f       %9.2f %9.2f    %8ld%s\n", sched_names[h], r1, r2, t1, t2, s.switches,
               h == STCF ? "   (cheats: knows the lengths)" : "");
    }
}

static void slice(void) {
    mixed_workload();
    printf("Round robin with different time slices. Memory for about 2 long requests, so\n"
           "a context switch moves pages to swap and back.\n\n");
    printf("                          swap in RAM                  swap on an SSD\n");
    printf("  tokens per       first      time spent          first      time spent\n");
    printf("    slice       character     moving pages     character     moving pages     switches\n");
    for (int t = 1; t <= 128; t *= 2) {
        printf("  %7d  ", t);
        long switches = 0;
        for (int ssd = 0; ssd <= 1; ssd++) {
            double r, unused;
            mem_config m = { .frames = 36, .evict = LRU, .page_us = ssd ? SSD_US : RAM_US };
            sched_stats s = run((sched_config){ .how = RR, .slice = t * DECODE_US }, m, NULL);
            averages(4, n, &r, &unused);
            printf("     %6.2f s      %6.1f %%   ", r, 100.0 * (double)s.moving / (double)s.clock);
            switches = s.switches;
        }
        printf("     %6ld\n", switches);
    }
}

static void evict(void) {
    n = 0;
    for (int i = 0; i < 6; i++, n++) request_init(&req[n], (char)('A' + i), 0, "story: one night", 300 + (unsigned)i);
    measure_lengths();
    int need = 0;
    for (int i = 0; i < n; i++) need += (req[i].length + PAGE - 1) / PAGE;
    printf("6 stories take turns (round robin, 4 tokens each). Together they fill %d pages,\nbut not all at the same time.\n", need);
    printf("Page faults:\n\n  frames ");
    for (int p = 0; p < NPOLICIES; p++) printf("%10s", policy_names[p]);
    printf("\n");
    for (int frames = 30; frames <= 80; frames += 10) {
        printf("  %6d ", frames);
        for (int p = 0; p < NPOLICIES; p++) {
            mem_config m = { .frames = frames, .evict = (policy)p, .page_us = RAM_US };
            run((sched_config){ .how = RR, .slice = 4 * DECODE_US }, m, NULL);
            printf("%10ld", mem_count.faults);
        }
        printf("\n");
    }
}

static void share(void) {
    /* Every chat product puts the same long instructions before your question. */
    static const char *same = "q: what is a frame? a: a piece of real memory.\nq: why is the cache fast? a: because it is small and near.\n"
                              "q: what is a thread? a: a place in the code that runs.\n";
    char prompt[CONTEXT];
    printf("1. Ten questions, each behind the same %zu characters of instructions\n\n", strlen(same));
    for (int on = 0; on <= 1; on++) {
        n = 0;
        for (int i = 0; i < 10; i++, n++) {
            snprintf(prompt, sizeof prompt, "%s%s", same, questions[i]);
            request_init(&req[n], (char)('A' + i), i * 100000L, prompt, 400 + (unsigned)i);
        }
        memcpy(saved, req, sizeof req);
        mem_config m = plenty; m.share = on;
        run(mlfq, m, NULL);
        double r, t;
        averages(0, n, &r, &t);
        printf("   sharing %-3s   %3ld frames at the peak   %4ld tokens not computed again   first character after %.2f s\n",
               on ? "on" : "off", mem_count.peak_pages, mem_count.reused_tokens, r);
    }

    printf("\n2. Reserve the maximum for everyone, or hand out pages as needed?\n\n");
    mixed_workload();
    run(mlfq, plenty, NULL);
    int used = 0;
    for (int i = 0; i < n; i++) used += req[i].ntokens;
    printf("   reserved at once:  %3d tokens per request, %2.0f %% of it is never used (ch 16.1)\n", CONTEXT, 100.0 - 100.0 * used / (n * CONTEXT));
    int pages_ = 0;
    for (int i = 0; i < n; i++) pages_ += (req[i].ntokens + PAGE - 2) / PAGE;
    printf("   pages of %d:       %2.0f %% is not used, only the rest of each last page (ch 18.1)\n", PAGE, 100.0 - 100.0 * used / (pages_ * PAGE));

    printf("\n3. fork(): five different answers to one prompt, copy-on-write\n\n");
    n = 5;
    snprintf(prompt, sizeof prompt, "%sq: why", same);
    for (int i = 0; i < n; i++) { request_init(&req[i], (char)('A' + i), 0, prompt, 500 + 77 * (unsigned)i); req[i].fork_of = i ? 0 : -1; }
    memcpy(saved, req, sizeof req);
    run(mlfq, plenty, NULL);
    for (int i = 0; i < n; i++) {
        printf("   %c  why", req[i].letter);
        for (int t = req[i].nprompt; t < req[i].ntokens - 1; t++) putchar(char_of(req[i].tokens[t]));
        printf("\n");
    }
    int separate = 0;
    for (int i = 0; i < n; i++) separate += (req[i].ntokens + PAGE - 2) / PAGE;
    printf("\n   %d pages if each had its own, %ld used at the peak, only %ld page%s had to be copied\n", separate, mem_count.peak_pages,
           mem_count.copies, mem_count.copies == 1 ? "" : "s");
}

static long used_time[MAX_REQUESTS], until;
static void count_time(const request *r, long start, long end) { if (end <= until) used_time[r - req] += end - start; }
static void tickets(void) {
    n = 3;
    for (int i = 0; i < n; i++) { request_init(&req[i], (char)('A' + i), 0, "story: one night", 600 + (unsigned)i); req[i].tickets = i == 0 ? 3 : 1; }
    memcpy(saved, req, sizeof req);
    until = 6000000;
    memset(used_time, 0, sizeof used_time);
    run((sched_config){ .how = FAIR, .slice = 2 * DECODE_US }, plenty, count_time);
    long sum = used_time[0] + used_time[1] + used_time[2];
    printf("A pays for 3 tickets, B and C for 1 each. GPU time in the first %ld seconds:\n\n", until / 1000000);
    for (int i = 0; i < n; i++) printf("  %c  %d ticket%s  %4.1f %%   (should be %d %%)\n", req[i].letter, req[i].tickets, req[i].tickets > 1 ? "s" : " ",
                                       100.0 * (double)used_time[i] / (double)sum, req[i].tickets * 20);
}

int main(int argc, char **argv) {
    const char *weights = getenv("PAGEDMIND_MODEL"), *c = argc > 1 ? argv[1] : "";
    model_load(weights ? weights : "model.bin");
    if (!strcmp(c, "ask") && argc > 2) ask(argv[2]);
    else if (!strcmp(c, "demo")) demo();
    else if (!strcmp(c, "sched")) sched();
    else if (!strcmp(c, "slice")) slice();
    else if (!strcmp(c, "evict")) evict();
    else if (!strcmp(c, "share")) share();
    else if (!strcmp(c, "tickets")) tickets();
    else { fprintf(stderr, "usage: pagedmind ask \"...\" | demo | sched | slice | evict | share | tickets\n"); return 2; }
    return 0;
}
