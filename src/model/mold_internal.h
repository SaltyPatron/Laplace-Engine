#ifndef LAPLACE_MOLD_INTERNAL_H
#define LAPLACE_MOLD_INTERNAL_H

#include "forward/engine_abi.h"
#include "forward/program_internal.h"
#include "codecs/codecs.h"
#include "model/model.h"
#include "laplace/highway.h"
#include "laplace/linalg.h"
#include "laplace/os.h"

enum {
    MOLD_CORE_MAX = 512,
    MOLD_CHAIN_HORIZON = 6,
    LP_MOLD_MODE_AUTO = 0,
    LP_MOLD_MODE_CAUSAL = 1,
    LP_MOLD_MODE_RERANKER = 2,
    LP_MOLD_MODE_HANDLE = 3,
    LP_MOLD_MODE_QA = 4,
    LP_MOLD_MODE_QA_HANDLE = 5
};

#define MAX_MOLD_PLANES 128
#define MAX_MOLD_LAYERS 64
#define MAX_MOLD_HEADS  64
#define MAX_MOLD_SEEDS  256

typedef struct { int r, c; double w; } MoldEdge;

typedef struct {
    LpMoldPlaneKind kind;
    const char     *tag;
    MoldEdge       *ed;
    size_t          ne;
    double         *row_abs;
    double         *row_pos;
    double         *col_abs;
    size_t          n_features;
    double          plane_weight;
} CompactPlane;

typedef struct {
    LpMoldPlaneKind kind;
    char            tag[96];
    char            subtype[64];
    int             is_inhibitory;
} PlaneDef;

typedef struct {
    char     name[128];
    uint32_t hidden_dim;
    uint32_t n_layers;
    uint32_t n_heads;
    uint32_t n_kv_heads;
    uint32_t ffn_dim;
    double rms_eps, rope_base;
    int      tied_embeddings;
    uint32_t vocab_size;
    int      vocab_hops;
    int      vocab_fanout;
    char     seeds[MAX_MOLD_SEEDS][96];
    size_t   n_seeds;

    PlaneDef planes[MAX_MOLD_PLANES];
    size_t   n_planes;
    size_t   layer_heads[MAX_MOLD_LAYERS][MAX_MOLD_HEADS];
    size_t   layer_nheads[MAX_MOLD_LAYERS];
    size_t   layer_nkv[MAX_MOLD_LAYERS];
    size_t   layer_ffn[MAX_MOLD_LAYERS];
    size_t   lm_head_plane;
    int      lm_head_set_mode;
    double   lm_head_max_outside_prob;
    int      has_explicit_layers;
    int      mode; /* LP_MOLD_MODE_* */
    char     firmware_path[512];
} RecipeSchedule;

typedef struct {
    int    *rows;
    int    *cols;
    double *weights;
    char  **witnesses;
    char  **lineages;
    lp_id  *claim_ids;
    size_t  n;
    size_t  cap;
    size_t  n_features;
} EdgeBuf;

typedef struct {
    lp_id   gloss_id;
    lp_id   claim_id;
    int     src_vidx;
    uint8_t inlang;
    uint8_t ok;
    size_t  plen;
    double  w;
} DefCand;

typedef struct { double **points; size_t *lengths; } MoldCurves;
bool lp_mold_project_curves(MoldCurves *,Reader *,const lp_id *,size_t);
bool lp_mold_vocab_refs(const LpMoldSpec *,const lp_tier0_record *,uint8_t *,double *);
int lp_mold_export_prepared(const LpMoldSpec *,const MoldCurves *);

/* mold_spectral.c */
CompactPlane lp_mold_compact_plane_from_raw(LpMoldPlaneKind kind, const char *tag,
                                            const int *rows, const int *cols, const double *weights,
                                            size_t n_edges, size_t n_vocab, size_t n_features);
void lp_mold_compact_plane_free(CompactPlane *cp);
void lp_mold_compute_fisher_bp(const LpMoldSpec *spec, char ***witnesses_out,
                               int32_t **bp_out, size_t *count_out);
void lp_mold_sparse_apply_plane(const CompactPlane *pl, size_t eos_id,
                                const double *Y_in, double *Y_out, size_t n, size_t D);
void lp_mold_build_multiplane_embedding(const LpMoldSpec *spec, const CompactPlane *planes, size_t n_planes,
                                        const lp_tier0_record *t0, size_t n, size_t D,
                                        const double *anchors4d, float *E_out, size_t *rank_out, const MoldCurves *curves);

/* mold_recipe.c */
size_t lp_mold_schedule_add_plane(RecipeSchedule *rs, LpMoldPlaneKind kind, const char *subtype);
int    lp_mold_parse_recipe(const char *json, RecipeSchedule *rs);
int    lp_mold_valid_geometry(const LpMoldSpec *spec);
void   lp_mold_eb_push_full(EdgeBuf *eb, int r, int c, double w, const lp_id *claim_id, const char *wit, const char *lin);
void   lp_mold_eb_push(EdgeBuf *eb, int r, int c, double w, const lp_id *claim_id, const char *wit);
void   lp_mold_eb_coalesce(EdgeBuf *eb);
void   lp_mold_eb_free(EdgeBuf *eb);
size_t lp_mold_resolve_relation_predicates(lp_text *tx, const char *subtype, lp_id out[8]);
int    lp_mold_is_valid_vocab_entity(const lp_tier0_record *t0, const lp_highway *hw, const lp_id *id);
int    lp_mold_is_separator_entity(const lp_tier0_record *t0, const lp_id *id);
int    lp_mold_is_refused_predicate(const Firmware *fw, int has_fw, const lp_id *pred);
int    lp_mold_predicate_allowed(const Firmware *fw, int has_fw, const lp_id *pred);
int    lp_mold_is_negate_relation(const Firmware *fw, int has_fw, const lp_id *pred);
double lp_mold_firmware_strand_weight(const Firmware *fw, int has_fw, const lp_id *tuple, size_t n);
double lp_mold_firmware_plane_weight(const Firmware *fw, int has_fw, const PlaneDef *pd);
int    lp_mold_is_refused_witness(const Firmware *fw, int has_fw, const lp_id *wit_id, const char *wit_name);
double lp_mold_signed_claim_conductance(const lp_rating *r, double fw_k, int force_inhibitory);
int    lp_mold_load_firmware(const RecipeSchedule *,const char *,Firmware *,char *,size_t);
bool   lp_mold_build_metric_plane(EdgeBuf *eb, const char *subtype, Reader *rd,
                                  const lp_id *ids, const double *coords4d,
                                  size_t seeded_count, size_t nv, MoldCurves *cache);
void   lp_mold_free_curves(MoldCurves *,size_t);
bool   lp_mold_realize_tokens(Reader *,const lp_id *,char **,size_t,size_t,bool);
int    lp_mold_cmp_def_cand(const void *a, const void *b);

/* mold_query.c */
int    lp_engine_mold_execute_fw(PGconn *pg, const LpEngineMoldRequest *req, const char *firmware_override, LpEngineMoldResponse *out);
int    lp_engine_mold_execute(PGconn *pg, const LpEngineMoldRequest *req, LpEngineMoldResponse *out);

/* mold_qa.c */
void   lp_mold_qa_seed_framing(PGconn *pg, lp_text *tx, const Firmware *fw, int has_fw,
                               lp_idmap *vmap, uint32_t max_vocab);
bool   lp_mold_qa_literal(Reader *,const lp_id *);
void   lp_mold_qa_collect_facts(PGconn *pg, lp_text *tx, const lp_tier0_record *t0, const lp_highway *hw,
                                const Firmware *fw, int has_fw,
                                const lp_id *wscope, int nwscope, int scoped,
                                lp_idmap *vmap, uint32_t max_vocab,
                                size_t seeded_count, size_t n_seed_anchors,
                                const lp_idmap *seed_langs,
                                const EdgeBuf *def_ebuf,
                                lp_idmap *touched_claims, EdgeBuf *attr_ebuf,
                                LpMoldFact **facts_out, size_t *n_facts_out);
double *lp_mold_qa_compute_salience(PGconn *pg, const lp_highway *hw, const Firmware *fw, int has_fw,
                                    const lp_id *token_ids, size_t nv,
                                    size_t bos_id, size_t eos_id);

#endif
