#ifndef LAPLACE_MODEL_INTERNAL_H
#define LAPLACE_MODEL_INTERNAL_H

#include "engine.h"
#include "codecs.h"
#include "model.h"
#include "laplace/json.h"
#include "laplace/linalg.h"
#include "laplace/os.h"
#include "laplace/tensor.h"

typedef struct {
    char            path[4096];
    const uint8_t  *base;
    size_t          size;
    lp_safetensors *st;
} STShard;

typedef struct {
    char           dir[4096];
    int            is_gguf;
    lp_gguf       *gguf;
    const uint8_t *gguf_base;
    size_t         gguf_size;
    STShard        shard[64];
    int            nshard;
    char          *idx_buf;
    lp_json       *idx;
    uint32_t       wmap;
} Ckpt;

typedef struct {
    lp_dtype       dtype;
    size_t         shape[LP_TENSOR_MAX_DIMS];
    uint32_t       nd;
    const uint8_t *data;
    size_t         n_elements;
} Tensor;

typedef struct {
    char *text;
    int   kind;
    lp_id id;
    Ref   ref;
} Tok;

typedef struct {
    float  z_pos;
    float  z_neg;
    double excess_pos;
    double excess_neg;
    double r_eff;
} TwoSidedCal;

/* model_ckpt.c */
char   *lp_model_slurp(const char *path, size_t *len);
int     lp_model_ckpt_open_checked(const char *path, Ckpt *out);
Ckpt    lp_model_ckpt_open(const char *path);
void    lp_model_ckpt_close(Ckpt *c);
int     lp_model_ckpt_find_tensor(Ckpt *c, const char *hf_name, Tensor *out);
Tensor  lp_model_ckpt_get(Ckpt *c, const char *hf_name);
float  *lp_model_decode_f32(const Tensor *t);
Ref     lp_model_blocks_of(Ref *r, size_t n);
Tok    *lp_model_load_vocab(const Ckpt *c, const char *dir, lp_text *tx, int do_ingest, size_t *nv, Ref *vocab_trunk);
int     lp_model_read_ckpt_geometry(Ckpt *ckpt, const char *dir,
                                    size_t *D, size_t *NH, size_t *NKV, size_t *NL, size_t *FF, size_t *HD, double *eps);
void    lp_model_rmsnorm_rows(const float *x, float *y, size_t m, size_t d, const float *g, double eps);
void    lp_model_unit_rows(float *x, size_t m, size_t d);
void    lp_model_mm_abt(const float *A, const float *B, float *C, size_t m, size_t n, size_t k);
void    lp_model_cols(const float *src, size_t m, size_t ld, size_t c0, size_t w, float *dst);
size_t  lp_model_orthonormalize_factor_basis(double *V, size_t m, size_t d);
void    lp_model_ffn_connected(const float *X, const float *Wg, const float *Wu, const float *Wd,
                               float *Y, size_t NT, size_t D, size_t FF);
int     lp_model_cmp_f64_asc(const void *a, const void *b);

/* model_diff.c */
int     lp_cmd_model_diff(int argc, char **argv);

#endif
