/* model.h - a very small language model. The same design as the big ones. */
#ifndef MODEL_H
#define MODEL_H
#include <stdint.h>

#define VOCAB  34
#define DIM    64
#define HEADS  4
#define LAYERS 3
#define CONTEXT 384                  /* longest text of one request, in tokens */

/* For every token it has read, the model keeps two vectors per layer, a "key"
 * and a "value". To write the next token it looks at ALL of them again. This
 * "KV cache" is the memory of a running request. It grows with every token,
 * and nobody knows in advance how large it gets. Does that sound like a heap?
 *
 * We store it in pages of 16 tokens. One frame is room for one page. */
#define PAGE 16
typedef struct {
    float key[LAYERS][PAGE][DIM];
    float value[LAYERS][PAGE][DIM];
} frame;                             /* 24 KB here. In a 7B model about 8 MB. */

void model_load(const char *path);

/* Read one token at position `pos`. pages[i] holds the tokens 16*i to 16*i+15.
 * Writes the key and value of this token into its page, and into `scores` how
 * likely each character is to come next. */
void model_step(int token, int pos, frame *const *pages, float *scores);

int  token_of(char c);               /* characters <-> tokens; unknown characters become a space */
char char_of(int token);
#define END_TOKEN 0                  /* the line break: "I am done" */
#endif
