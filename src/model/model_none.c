/* laplace model, in a build without MKL. */
#include "engine.h"
#include "model.h"
#include <stdio.h>

char *lp_model_decode_vocab_piece(const char *s, size_t len, int force_gpt2, int *is_raw_byte_out){
    (void)s; (void)len; (void)force_gpt2;
    if (is_raw_byte_out) *is_raw_byte_out = 0;
    return NULL;
}

int lp_model_diff(const char *src_a, const char *src_b, const char *conninfo,
                  int layers, size_t max_dim, LpModelDiffReport *out){
    (void)src_a; (void)src_b; (void)conninfo; (void)layers; (void)max_dim; (void)out;
    fprintf(stderr, "laplace model diff needs MKL and OpenMP: build with the oneAPI environment (MKLROOT) set\n");
    return 1;
}

void lp_model_diff_free(LpModelDiffReport *rep){
    (void)rep;
}

int cmd_model(int argc, char **argv){
    (void)argc; (void)argv;
    fprintf(stderr, "laplace model needs MKL and OpenMP: build with the oneAPI environment (MKLROOT) set\n");
    return 1;
}
