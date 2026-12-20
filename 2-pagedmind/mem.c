/* mem.c - the memory manager. Read mem.h first.
 *
 * Reading order: part 1 what we keep track of, part 2 evicting, part 3 the
 * page fault, part 4 sharing. mem_prepare() in part 3 ties it all together.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"

const char *const policy_names[] = { "FIFO", "LRU", "clock", "random", "farthest" };
mem_stats mem_count;

/* ---------- part 1: pages and frames -------------------------------------- */

#define MAX_PAGES 4096
typedef struct {
    int users;                       /* how many page tables point here; 0 = kept only for reuse */
    int exists;
    int frame;                       /* where it is now, or -1: not present */
    frame *swapped;                  /* its copy in swap, or NULL */
    int dirty;                       /* changed since that copy was made (ch 22.9) */
    long loaded, used;               /* when it came in, when it was last needed */
    int referenced;                  /* the "use bit" of the clock algorithm (ch 22.8) */
    long pinned;                     /* == step: needed right now, do not evict */
    int nprefix;                     /* > 0: holds the end of this text, others may reuse it */
    uint8_t prefix[CONTEXT];
} page;

static mem_config config;
static page pages[MAX_PAGES];
static frame *frames;                /* "physical memory" */
static int *page_in;                 /* which page is in this frame, or -1 */
static long step;                    /* counts calls of mem_prepare: our clock */
static int clock_hand;
static unsigned dice = 1;
static space *spaces[256]; static int nspaces;

void mem_start(mem_config c) {
    for (int i = 0; i < MAX_PAGES; i++) free(pages[i].swapped);
    memset(pages, 0, sizeof pages);
    free(frames); free(page_in);
    config = c;
    frames = calloc((size_t)c.frames, sizeof *frames);
    page_in = malloc((size_t)c.frames * sizeof *page_in);
    if (!frames || !page_in) { perror("memory"); exit(1); }
    for (int f = 0; f < c.frames; f++) page_in[f] = -1;
    mem_count = (mem_stats){ 0 };
    step = 0; clock_hand = 0; dice = 1; nspaces = 0;
}

int mem_in_use(void) {
    int n = 0;
    for (int f = 0; f < config.frames; f++) n += page_in[f] >= 0 && pages[page_in[f]].users > 0;
    return n;
}

static void destroy(int p) {
    if (pages[p].frame >= 0) page_in[pages[p].frame] = -1;
    free(pages[p].swapped);
    memset(&pages[p], 0, sizeof pages[p]);
}

/* ---------- part 2: no free frame, so who has to leave? (OSTEP ch 22) ------ */

/* How long until somebody needs this page? Belady's optimal policy wants to
 * know the future, and a normal OS does not. But here the scheduler has a
 * queue, and the queue IS the future. */
static int turns_until_needed(int p) {
    int soonest = 1 << 30;
    for (int i = 0; i < nspaces; i++)
        for (int v = 0; v < PAGES; v++)
            if (spaces[i]->page[v] == p && spaces[i]->turn < soonest) soonest = spaces[i]->turn;
    return soonest;
}

static int may_leave(int f) { return pages[page_in[f]].pinned != step; }

static int choose_victim(void) {                        /* returns a frame */
    int best = -1;
    /* First the pages that nobody uses. They are only kept in case the same
     * text comes again, like the page cache of Linux. */
    for (int f = 0; f < config.frames; f++)
        if (may_leave(f) && !pages[page_in[f]].users && (best < 0 || pages[page_in[f]].used < pages[page_in[best]].used)) best = f;
    if (best >= 0) return best;

    if (config.evict == CLOCK)
        for (int tries = 0; tries < 2 * config.frames + 1; tries++) {
            int f = clock_hand;
            clock_hand = (clock_hand + 1) % config.frames;
            if (!may_leave(f)) continue;
            if (!pages[page_in[f]].referenced) return f;
            pages[page_in[f]].referenced = 0;           /* second chance */
        }
    if (config.evict == RANDOM)
        for (int tries = 0; tries < 10000; tries++) {
            dice = dice * 1103515245u + 12345u;
            int f = (int)((dice >> 16) % (unsigned)config.frames);
            if (may_leave(f)) return f;
        }
    long best_score = 0;
    for (int f = 0; f < config.frames; f++) {
        if (!may_leave(f)) continue;
        const page *p = &pages[page_in[f]];
        long score = config.evict == FIFO ? -p->loaded : config.evict == LRU ? -p->used : turns_until_needed(page_in[f]);
        if (best < 0 || score > best_score) { best = f; best_score = score; }
    }
    if (best < 0) { fprintf(stderr, "out of memory: one request needs more than %d frames\n", config.frames); exit(1); }
    return best;
}

static int get_frame(long *us) {
    for (int f = 0; f < config.frames; f++) if (page_in[f] < 0) return f;
    int f = choose_victim();
    page *p = &pages[page_in[f]];
    if (!p->users) { destroy(page_in[f]); return f; }   /* can be computed again, so just drop it */
    if (p->dirty || !p->swapped) {
        if (!p->swapped && !(p->swapped = malloc(sizeof(frame)))) { perror("swap"); exit(1); }
        memcpy(p->swapped, &frames[f], sizeof(frame));
        p->dirty = 0;
        mem_count.moved_out++; *us += config.page_us;
    } else mem_count.saved_moves++;                     /* the copy in swap is still good */
    p->frame = -1;                                      /* the "present bit" goes off (ch 21.2) */
    page_in[f] = -1;
    memset(&frames[f], 0xff, sizeof(frame));            /* NaN everywhere: using it by mistake will show */
    return f;
}

/* ---------- part 3: page faults (OSTEP ch 21) ------------------------------ */

static int new_page(long *us) {
    int p = 0;
    while (p < MAX_PAGES && pages[p].exists) p++;
    if (p == MAX_PAGES) { fprintf(stderr, "too many pages\n"); exit(1); }
    int f = get_frame(us);
    pages[p] = (page){ .exists = 1, .users = 1, .frame = f, .dirty = 1, .loaded = step, .used = step, .referenced = 1, .pinned = step };
    page_in[f] = p;
    return p;
}

static long page_fault(int p) {                         /* the page exists, but it is in swap */
    long us = 0;
    int f = get_frame(&us);
    memcpy(&frames[f], pages[p].swapped, sizeof(frame));
    pages[p].frame = f; pages[p].loaded = step; pages[p].dirty = 0;
    page_in[f] = p;
    mem_count.faults++; mem_count.moved_in++;
    return us + config.page_us;
}

/* On a CPU, the hardware finds a missing page in the middle of a program and
 * the OS jumps in. A GPU cannot be interrupted like that. But we know exactly
 * which pages the next step reads: all of them. So we do the work before. */
long mem_prepare(space *s, int pos, frame **out) {
    long us = 0;
    int last = pos / PAGE;
    step++;
    for (int v = 0; v <= last; v++) if (s->page[v] >= 0) pages[s->page[v]].pinned = step;
    for (int v = 0; v <= last; v++) if (s->page[v] >= 0 && pages[s->page[v]].frame < 0) us += page_fault(s->page[v]);

    int old = s->page[last];
    if (old < 0) s->page[last] = new_page(&us);         /* the address space grows by one page */
    else if (pages[old].users > 1) {                    /* copy-on-write: we share it and want to write (ch 23.5) */
        int mine = new_page(&us);
        memcpy(&frames[pages[mine].frame], &frames[pages[old].frame], sizeof(frame));
        pages[old].users--;
        s->page[last] = mine;
        mem_count.copies++;
    }
    pages[s->page[last]].dirty = 1;

    for (int v = 0; v <= last; v++) {
        page *p = &pages[s->page[v]];
        p->used = step; p->referenced = 1;
        out[v] = &frames[p->frame];                     /* the address translation */
    }
    int n = mem_in_use();
    if (n > mem_count.peak_pages) mem_count.peak_pages = n;
    return us;
}

/* ---------- part 4: sharing ------------------------------------------------- */

/* Keys and values depend only on the text so far. If two requests begin with
 * the same text, then their first pages are equal, bit for bit. Every chat
 * with the same instructions at the top can use the same pages, as all C
 * programs use the same libc (ch 16.4). */
int mem_open(space *s, const uint8_t *tokens, int n) {
    for (int v = 0; v < PAGES; v++) s->page[v] = -1;
    s->turn = 0;
    spaces[nspaces++] = s;
    int have = 0;
    /* Always leave one token to compute, otherwise there is no prediction. */
    while (config.share && have + PAGE < n) {
        int p, want = have + PAGE;
        for (p = 0; p < MAX_PAGES; p++)
            if (pages[p].exists && pages[p].nprefix == want && !memcmp(pages[p].prefix, tokens, (size_t)want)) break;
        if (p == MAX_PAGES) break;
        pages[p].users++;
        s->page[have / PAGE] = p;
        have = want;
    }
    mem_count.reused_tokens += have;
    return have;
}

void mem_page_is_full(space *s, int v, const uint8_t *tokens) {
    int n = (v + 1) * PAGE;
    if (!config.share || pages[s->page[v]].nprefix) return;
    for (int p = 0; p < MAX_PAGES; p++)                 /* somebody else wrote the same text: keep the first one */
        if (pages[p].exists && pages[p].nprefix == n && !memcmp(pages[p].prefix, tokens, (size_t)n)) return;
    pages[s->page[v]].nprefix = n;
    memcpy(pages[s->page[v]].prefix, tokens, (size_t)n);
}

void mem_fork(space *child, space *parent) {
    *child = *parent;
    spaces[nspaces++] = child;
    for (int v = 0; v < PAGES; v++) if (child->page[v] >= 0) pages[child->page[v]].users++;
}

void mem_close(space *s) {
    for (int v = 0; v < PAGES; v++) {
        int p = s->page[v];
        if (p < 0) continue;
        if (--pages[p].users == 0 && (!pages[p].nprefix || pages[p].frame < 0)) destroy(p);
        s->page[v] = -1;
    }
    for (int i = 0; i < nspaces; i++) if (spaces[i] == s) { spaces[i] = spaces[--nspaces]; break; }
}

/* ---------- for pictures and tests ------------------------------------------- */

void mem_map(char *out) {
    for (int f = 0; f < config.frames; f++) {
        int p = page_in[f], owner = -1, count = 0;
        if (p >= 0) for (int i = 0; i < nspaces; i++) for (int v = 0; v < PAGES; v++) if (spaces[i]->page[v] == p) { owner = spaces[i]->letter; count++; }
        out[f] = p < 0 ? '.' : !count ? '-' : count > 1 ? '*' : (char)owner;
    }
    out[config.frames] = 0;
}

void mem_check(void) {
    for (int p = 0; p < MAX_PAGES; p++) {
        int n = 0;
        for (int i = 0; i < nspaces; i++) for (int v = 0; v < PAGES; v++) n += spaces[i]->page[v] == p;
        if (n != pages[p].users || (n && !pages[p].exists)) { fprintf(stderr, "page %d has %d users, but says %d\n", p, n, pages[p].users); abort(); }
        if (pages[p].exists && pages[p].frame < 0 && !pages[p].swapped) { fprintf(stderr, "page %d is nowhere\n", p); abort(); }
        if (pages[p].exists && pages[p].frame >= 0 && page_in[pages[p].frame] != p) { fprintf(stderr, "two pages in one frame\n"); abort(); }
    }
}
