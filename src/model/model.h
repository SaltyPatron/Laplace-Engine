#ifndef LAPLACE_MODEL_H
#define LAPLACE_MODEL_H

#include "laplace/laplace.h"
#include <stddef.h>
#include <stdint.h>

typedef struct {
    lp_id  id;
    char  *text;
    double residual;
} LpModelDiffEntry;

typedef struct {
    size_t            n_shared;
    size_t            dim;
    double            scale;
    double            frobenius_rel;
    double            mean_residual;
    double            median_residual;
    LpModelDiffEntry *entries;
} LpModelDiffReport;

/* Decode a raw vocabulary piece (GPT-2 byte-level BPE, including Latin-1 high bytes 0xA1..0xFF without >= 0x100
 * codepoints, or SentencePiece U+2581) into canonical UTF-8 text. Sets *is_raw_byte_out = 1 when a byte-level BPE
 * subword piece decodes to an incomplete UTF-8 byte sequence rather than valid text. */
char *lp_model_decode_vocab_piece(const char *s, size_t len, int force_gpt2, int *is_raw_byte_out);

/* Procrustes alignment (lp_procrustes, det R = +1) across shared canonical entity.id anchors between two checkpoints
 * or substrate states ("substrate" or "witness:<name_or_id>"), returning pointwise residuals ||s A_i R - B_i||_2
 * sorted descending. Returns 0 on success, nonzero on error. */
int  lp_model_diff(const char *src_a, const char *src_b, const char *conninfo,
                   int layers, size_t max_dim, LpModelDiffReport *out);
void lp_model_diff_free(LpModelDiffReport *rep);

/* CLI entry point for `laplace mold` (implemented in mold_query.c). */
int cmd_mold(int argc, char **argv);

#endif
