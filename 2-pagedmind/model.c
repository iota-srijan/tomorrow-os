/* model.c - the transformer. This is the "program" that our OS runs.
 *
 * For the OS ideas only one thing matters here, the loop marked (*): to
 * process ONE token, the model reads EVERY page of the request.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "model.h"

static const char CHARS[] = "\n abcdefghijklmnopqrstuvwxyz.,:?'-";
#define TRAINED_CONTEXT 512

typedef struct {
    float norm1[DIM], q[DIM][DIM], k[DIM][DIM], v[DIM][DIM], o[DIM][DIM];
    float norm2[DIM], up[4 * DIM][DIM], down[DIM][4 * DIM];
} layer;
static struct {
    float token[VOCAB][DIM], position[TRAINED_CONTEXT][DIM];
    layer layers[LAYERS];
    float norm[DIM], out[VOCAB][DIM];
} w;                                 /* the weights, in the order train.py writes them */

void model_load(const char *path) {
    int32_t head[5];
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    if (fread(head, sizeof head, 1, f) != 1 || head[0] != 0x444E494D || head[1] != VOCAB || head[2] != TRAINED_CONTEXT
        || head[3] != DIM || head[4] != LAYERS || fread(&w, sizeof w, 1, f) != 1) {
        fprintf(stderr, "%s does not fit this program\n", path); exit(1);
    }
    fclose(f);
}

int token_of(char c) {
    const char *p = c ? strchr(CHARS, c) : NULL;
    return p ? (int)(p - CHARS) : 1;
}
char char_of(int t) { return CHARS[t]; }

static void times(int rows, int cols, const float m[rows][cols], const float *x, float *out) {
    for (int r = 0; r < rows; r++) {
        float s = 0;
        for (int c = 0; c < cols; c++) s += m[r][c] * x[c];
        out[r] = s;
    }
}
static void normalize(const float *x, const float *weight, float *out) {
    float s = 0;
    for (int i = 0; i < DIM; i++) s += x[i] * x[i];
    s = 1.0f / sqrtf(s / DIM + 1e-5f);
    for (int i = 0; i < DIM; i++) out[i] = x[i] * s * weight[i];
}

void model_step(int token, int pos, frame *const *pages, float *scores) {
    float x[DIM], h[DIM], q[DIM], mixed[DIM], wide[4 * DIM], weight[CONTEXT];
    const int size = DIM / HEADS;
    frame *mine = pages[pos / PAGE];
    for (int i = 0; i < DIM; i++) x[i] = w.token[token][i] + w.position[pos][i];

    for (int l = 0; l < LAYERS; l++) {
        const layer *L = &w.layers[l];
        normalize(x, L->norm1, h);
        times(DIM, DIM, L->q, h, q);
        times(DIM, DIM, L->k, h, mine->key[l][pos % PAGE]);
        times(DIM, DIM, L->v, h, mine->value[l][pos % PAGE]);

        memset(mixed, 0, sizeof mixed);
        for (int head = 0; head < HEADS; head++) {
            const int at = head * size;
            float max = -1e30f, sum = 0;
            /* (*) Compare with every earlier token. The position is a virtual
             * address: the upper part picks the page, the lower part the place
             * inside it (OSTEP ch 18.1). One translation serves 16 tokens. */
            for (int page = 0, t = 0; t <= pos; page++) {
                const frame *f = pages[page];
                for (int offset = 0; offset < PAGE && t <= pos; offset++, t++) {
                    float s = 0;
                    for (int i = 0; i < size; i++) s += q[at + i] * f->key[l][offset][at + i];
                    weight[t] = s / sqrtf((float)size);
                    if (weight[t] > max) max = weight[t];
                }
            }
            for (int t = 0; t <= pos; t++) sum += weight[t] = expf(weight[t] - max);
            for (int t = 0; t <= pos; t++) {
                const float *value = pages[t / PAGE]->value[l][t % PAGE];
                for (int i = 0; i < size; i++) mixed[at + i] += weight[t] / sum * value[at + i];
            }
        }
        times(DIM, DIM, L->o, mixed, h);
        for (int i = 0; i < DIM; i++) x[i] += h[i];

        normalize(x, L->norm2, h);
        times(4 * DIM, DIM, L->up, h, wide);
        for (int i = 0; i < 4 * DIM; i++) if (wide[i] < 0) wide[i] = 0;
        times(DIM, 4 * DIM, L->down, wide, h);
        for (int i = 0; i < DIM; i++) x[i] += h[i];
    }
    normalize(x, w.norm, h);
    times(VOCAB, DIM, w.out, h, scores);
}
