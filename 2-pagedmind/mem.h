/* mem.h - virtual memory for language models (OSTEP ch 13 to 23).
 *
 *   a process          a request that is being answered
 *   address space      the tokens of that request, 0, 1, 2, ...
 *   page               16 tokens of KV cache
 *   physical memory    a fixed number of frames on the GPU
 *   swap               ordinary RAM or an SSD: large, but slow to reach
 */
#ifndef MEM_H
#define MEM_H
#include "model.h"

#define PAGES (CONTEXT / PAGE)       /* pages in one address space: 24 */

typedef enum { FIFO, LRU, CLOCK, RANDOM, FARTHEST, NPOLICIES } policy;
extern const char *const policy_names[];

typedef struct {
    int page[PAGES];                 /* the page table: virtual page -> page, or -1 */
    char letter;                     /* a name for the pictures */
    int turn;                        /* the scheduler writes here how many others run before this one */
} space;

typedef struct {
    int frames;
    policy evict;
    int share;                       /* reuse pages of requests that begin with the same text */
    long page_us;                    /* time to move one page between GPU and swap */
} mem_config;

typedef struct { long faults, moved_in, moved_out, saved_moves, copies, reused_tokens, peak_pages; } mem_stats;
extern mem_stats mem_count;

void mem_start(mem_config c);

/* A new request. Returns how many of its tokens are in memory already,
 * because another request began with exactly the same text. */
int  mem_open(space *s, const uint8_t *tokens, int n);
void mem_fork(space *child, space *parent);             /* share everything, copy later */
void mem_close(space *s);

/* Get ready to process position `pos`: every page of the request is brought
 * into a frame, and the page that will be written belongs to it alone.
 * `frames` receives the translation. Returns the time spent moving pages. */
long mem_prepare(space *s, int pos, frame **frames);
void mem_page_is_full(space *s, int page, const uint8_t *tokens);      /* from now on others may reuse it */

int  mem_in_use(void);               /* frames that hold something */
void mem_map(char *out);             /* one character per frame, for the pictures */
void mem_check(void);                /* stop the program if the bookkeeping is wrong */
#endif
