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

typedef struct {
    lp_id  pred_id;
    char   label[64];
    char  *full_text;
    size_t full_len;
    size_t total_pairs;
    int    text_exact;
} ModelPredInfo;

typedef struct {
    uint32_t r;
    uint32_t c;
    uint32_t pred_idx;
} ModelPairEdge;

typedef enum {
    LP_HEAD_UNBOUND      = 0,
    LP_HEAD_ALIGNED      = 1,
    LP_HEAD_STRUCTURAL   = 2,
    LP_HEAD_PRUNED_FORM  = 3,
    LP_HEAD_PRUNED_SINK  = 4,
    LP_HEAD_PRUNED_NOISE = 5
} ModelHeadStatus;

typedef struct {
    int             layer;
    int             head;
    char            plane[16];
    double          r_eff;
    float           z_pos;
    size_t          raw_pos;
    size_t          raw_neg;
    size_t          emitted_claims;
    size_t          emitted_trajs;
    double          form_frac;
    double          sink_share;
    double          overall_lift;
    double          best_lift;
    size_t          best_hits;
    int             best_pred_idx;
    char            best_rel[64];
    ModelHeadStatus status;
} ModelHeadReport;

typedef struct {
    int              enabled;
    size_t           n_vocab_raw;
    size_t           n_text_raw;
    size_t           n_active;
    uint32_t        *active_to_raw;
    uint64_t        *active_mask;
    double          *active_coords4;
    uint8_t         *in_probe;
    size_t           n_probe;
    ModelPredInfo   *preds;
    size_t           n_preds;
    ModelPairEdge   *edges;
    size_t           n_edges;
    size_t           n_unique_pairs;
    ModelHeadReport *reports;
    size_t           n_reports;
    size_t           cap_reports;
} ModelCal;

/* model_calibrate.c */
int              lp_model_cal_init(ModelCal *mc, const char *conninfo, const Tok *V, size_t NV,
                                   lp_text *tx, int require_db);
void             lp_model_cal_free(ModelCal *mc);
ModelHeadReport *lp_model_cal_evaluate(ModelCal *mc, const char *plane, int layer, int head,
                                       const lp_rowsig_hit *pos, size_t npos,
                                       const lp_rowsig_hit *neg, size_t nneg,
                                       const TwoSidedCal *cal);
void             lp_model_cal_print_matrix(const ModelCal *mc, size_t layer_flow_trajs);
const char      *lp_model_head_status_name(ModelHeadStatus st);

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
                                    size_t *D, size_t *NH, size_t *NKV, size_t *NL, size_t *FF, size_t *HD, double *eps, double *rope);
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
