#ifndef LAPLACE_CODECS_H
#define LAPLACE_CODECS_H

#include "engine.h"

/* Native grammars registered in grammars.c NATIVE[] */
extern const NativeGrammar image_grammar;
extern const NativeGrammar audio_grammar;
extern const NativeGrammar video_grammar;
extern const NativeGrammar git_grammar;
#define PDF_MEDIA_TYPE "application/pdf"
extern const NativeGrammar pdf_grammar;

/* Binary input decoders registered in grammars.c DECODERS[] */
extern const InputDecoder parquet_decoder;
extern const InputDecoder shapefile_decoder;

/* G_DELIMITED quotes the next byte literally. Backslash followed by a
 * letter would change a tab or newline into text before hashing. */
static inline void codec_tsv_field(lp_buf *out, const char *s, size_t n){
    size_t begin = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] != '\\' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') continue;
        if (i > begin) lp_buf_put(out, s + begin, i - begin);
        lp_buf_byte(out, '\\');
        begin = i;
    }
    if (n > begin) lp_buf_put(out, s + begin, n - begin);
}

/* Shared process-wide scalar table (256 u8 + lazy u16/i16 decimal compositions) */
lp_scalars *codecs_scalars(void);

/* Hybrid local-table + PostgreSQL Reader DAG accessor for lossless media realization */
typedef struct {
    const lp_tier0_record *t0;
    Reader                *rd;
    PGconn                *owned_pg;
    int                    owned_rd;
    int                    tried_auto_db;
    lp_idmap              *u8_map;
    lp_idmap              *i16_map;
} LpCodecReader;

Ref lp_codec_blocks(Ref *items, size_t n);
Ref lp_codec_bytes(const lp_scalars *, const uint8_t *bytes, size_t n);
int lp_codec_unpack_bytes(LpCodecReader *, const lp_id *id, size_t total_len, uint8_t *dst);

void    lp_codec_reader_init(LpCodecReader *cr, const lp_tier0_record *t0, Reader *rd);
void    lp_codec_reader_close(LpCodecReader *cr);
Reader *lp_codec_reader_db(LpCodecReader *cr);
void    lp_codec_reader_prefetch_dag(LpCodecReader *cr, const lp_id *root, int max_levels);
int     lp_codec_node_runs(LpCodecReader *cr, const lp_id *id, lp_realize_child **out_runs, size_t *out_n);
int     lp_codec_realize_text_cr(LpCodecReader *cr, const lp_id *id, char **out, size_t *len);
int     lp_codec_decode_u64_cr(LpCodecReader *cr, const lp_id *id, uint64_t *val);
int     lp_codec_decode_u8_cr(LpCodecReader *cr, const lp_id *id, uint8_t *val);
int     lp_codec_decode_i16_cr(LpCodecReader *cr, const lp_id *id, int16_t *val);
int     lp_rgba_encode_png(const uint8_t *rgba, uint32_t w, uint32_t h, uint8_t **png_out, size_t *png_len);

/* Lossless DAG realizers (local memory table fast-path + automatic/explicit DB Reader fallback) */
int lp_image_realize_png(const lp_id *root, const lp_tier0_record *t0,
                         uint8_t **png_out, size_t *png_len);
int lp_image_realize_png_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                uint8_t **png_out, size_t *png_len);
int lp_image_realize_thumb_png_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                      uint8_t **png_out, size_t *png_len);
int lp_image_realize(const lp_id *root, const lp_tier0_record *t0,
                     uint8_t **png_out, size_t *png_len);
int lp_image_realize_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                            uint8_t **png_out, size_t *png_len);

int lp_audio_realize_wav(const lp_id *root, const lp_tier0_record *t0,
                         uint8_t **wav_out, size_t *wav_len);
int lp_audio_realize_wav_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                uint8_t **wav_out, size_t *wav_len);
int lp_audio_realize_opus(const lp_id *root, const lp_tier0_record *t0,
                          uint8_t **opus_out, size_t *opus_len);
int lp_audio_realize_opus_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                 uint8_t **opus_out, size_t *opus_len);
int lp_audio_realize(const lp_id *root, const lp_tier0_record *t0,
                     uint8_t **audio_out, size_t *audio_len);
int lp_audio_realize_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                            uint8_t **audio_out, size_t *audio_len);
const char *lp_audio_recipe_refers(const Recipe *r, int i);

int lp_video_realize_frame_png(const lp_id *root, const lp_tier0_record *t0, uint64_t frame_index,
                               uint8_t **png_out, size_t *png_len);
int lp_video_realize_frame_png_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                      uint64_t frame_index, uint8_t **png_out, size_t *png_len);
int lp_video_realize_y4m(const lp_id *root, const lp_tier0_record *t0,
                         uint8_t **y4m_out, size_t *y4m_len);
int lp_video_realize_y4m_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                uint8_t **y4m_out, size_t *y4m_len);
int lp_video_realize_ivf(const lp_id *root, const lp_tier0_record *t0,
                         uint8_t **ivf_out, size_t *ivf_len);
int lp_video_realize_ivf_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                                uint8_t **ivf_out, size_t *ivf_len);
int lp_video_realize(const lp_id *root, const lp_tier0_record *t0,
                     uint8_t **video_out, size_t *video_len);
int lp_video_realize_reader(const lp_id *root, const lp_tier0_record *t0, Reader *rd,
                            uint8_t **video_out, size_t *video_len);

/* Realize any leaf/composite text entity via local node table or DB Reader into a malloc'd NUL string */
int lp_codec_realize_text(const lp_id *id, const lp_tier0_record *t0, char **out, size_t *len);
int lp_codec_realize_text_reader(const lp_id *id, const lp_tier0_record *t0, Reader *rd, char **out, size_t *len);

/* Emit claim events and attach an LP_SAID_RECORD envelope to f->said so claims persist in physicality. */
void lp_codec_emit_claim_record(File *f, const Ref *subject, const Ref *claims, size_t nclaims);

/* Deterministic toolchain execution witness (ToolchainVerification = 0.90) */
typedef struct {
    PGconn *pg;                 /* borrowed, NULL for construction only */
    const char *witness_name;   /* e.g. "icx", "ctest", "psql" */
    const char *target_label;   /* file / symbol / test identifier */
    const Ref  *subject;        /* AST / delta / test entity being verified */
    const Ref  *constituents;   /* optional failing/passing child entities for salience */
    size_t      nconstituents;
    int         passed;         /* nonzero -> WIN (1.0), 0 -> LOSS (0.0) */
    uint32_t    position;       /* monotonic ordinal inside witness stream */
    const char *outcome_relation, *outcome_object;
    const char *protocol;       /* digest of the declared verification context, never the command */
    lp_id *trunk_out;
} LpToolchainReport;

int lp_toolchain_witness(const LpToolchainReport *rep, lp_id *claim_out, LoadStats *stats);

/* Native C CPU Mold-a-Model export (mold.c) and GGUF/Safetensors ingestion (model.c) */
int cmd_model_export(int argc, char **argv);

typedef enum {
    LP_MOLD_PLANE_TRAJECTORY = 0, /* physicality.path precedes/contains/co-occurs */
    LP_MOLD_PLANE_RELATION   = 1, /* typed attested claims (signed Glicko-2) */
    LP_MOLD_PLANE_METRIC     = 2, /* 4D entity.coord angular / Fréchet curves */
    LP_MOLD_PLANE_UNARY      = 3  /* per-token attested unary properties / features */
} LpMoldPlaneKind;

typedef struct {
    LpMoldPlaneKind kind;
    const char     *tag;          /* e.g. "trajectory", "relation:hypernym", "metric:angular", "unary" */
    size_t          n_edges;
    const int      *rows;         /* token index [0..n_vocab-1] */
    const int      *cols;         /* token index [0..n_vocab-1] (or feature index for UNARY) */
    const double   *weights;      /* signed weight (excitatory > 0, inhibitory < 0 for RELATION/UNARY) */
    const char    **witnesses;    /* optional witness trunk label per edge */
    const char    **lineages;     /* optional causal lineage per edge */
    size_t          n_features;   /* for UNARY: number of feature columns */
    double          plane_weight; /* firmware-derived plane weight (<=0 defaults to 1.0) */
} LpMoldPlane;

typedef struct {
    size_t        n_heads;
    size_t        n_kv_heads;
    const size_t *head_planes;    /* length n_heads: plane index driving each head [h*HD..(h+1)*HD) */
    size_t        ffn_plane;      /* plane index driving this layer's SwiGLU FFN */
} LpMoldLayerSpec;

typedef struct {
    int     subj;
    int     pred; /* -1 for single-anchor K=1 definition binding */
    int     obj;
    double  weight;
    uint8_t hop;
    lp_id   claim_id;
} LpMoldFact;

typedef struct {
    const char *name;
    const char *out_path;
    size_t      n_vocab;
    const char **tokens;        /* n_vocab UTF-8 token strings */
    const lp_id *token_ids;     /* optional canonical lp_id per token (computed via TX if NULL) */
    const double *coords4d;     /* optional n_vocab * 4 anchors in [-1, 1]^4 (computed if NULL) */
    int         bos_id;
    int         eos_id;
    size_t      n_edges;
    const int  *rows;           /* n_edges source token indices (legacy single-plane fallback when n_planes == 0) */
    const int  *cols;           /* n_edges target token indices */
    const double *weights;      /* n_edges edge/trajectory weights */
    const char **edge_witnesses;/* optional witness label per edge (length n_edges) */
    const char **edge_lineages; /* optional causal lineage per edge (length n_edges, Fisher dedup) */
    size_t      hidden_dim;     /* embedding width D (D > 6, rank > 4 when n_vocab > 6) */
    size_t      n_layers;
    size_t      n_heads;
    size_t      n_kv_heads;
    size_t      ffn_dim;
    double      rms_eps;
    double      rope_base;
    int         f16_weights;    /* 0: F32, 1: F16 weights */
    int         format;         /* 0: GGUF, 1: SafeTensors */
    int         tied_embeddings;/* 0: untied output/lm_head, 1: tied */
    /* Multi-plane per-layer/per-head operator schedule (Export.md §25.2-25.5) */
    size_t                 n_planes;
    const LpMoldPlane     *planes;
    const LpMoldLayerSpec *layer_specs;      /* optional length n_layers */
    size_t                 lm_head_plane;    /* plane index driving lm_head */
    int                    lm_head_set_mode; /* 0 = weighted log-odds, 1 = set scoring */
    double                 lm_head_max_outside_prob; /* delta for M = log((V-K)*(1-delta)/(K*delta)) */
    const char            *mode;             /* optional "auto", "causal", "reranker", "handle", "qa", or "qa-handle" */
    const double          *token_salience;   /* optional n_vocab substrate salience * role_weight in [0, 1] */
    const LpMoldFact      *facts;            /* optional attested (S, R) -> O and unary S -> def bindings */
    size_t                 n_facts;
    const char            *firmware_id;      /* optional BLAKE3-128 hex of governing personality firmware */
    const char            *firmware_name;    /* optional basename of governing personality firmware */
    double                 fw_lambda;        /* optional firmware hop tax lambda (0 = unweighted default) */
    double                 fw_salience_floor;/* optional firmware salience floor (0 = default 0.20) */
    double                 fw_enough;        /* optional firmware completeness threshold (0 = default 0.30) */
    double                 fw_bin_plane_w;   /* optional firmware weight for binary semantic facts (<=0 -> 1.0) */
    double                 fw_def_plane_w;   /* optional firmware weight for unary definition facts (<=0 -> 1.0) */
} LpMoldSpec;

int lp_mold_export(const LpMoldSpec *spec);
int lp_mold_export_qa(const LpMoldSpec *spec);

#endif
