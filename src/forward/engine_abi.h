#ifndef LAPLACE_ENGINE_ABI_H
#define LAPLACE_ENGINE_ABI_H

#include "laplace/laplace.h"
#include "laplace/consensus.h"
#include "laplace/envelope.h"
#include <stddef.h>
#include <stdint.h>

#ifndef LP_ENGINE_API
#  ifdef _WIN32
#    ifdef LP_ENGINE_ABI_EXPORTS
#      define LP_ENGINE_API __declspec(dllexport)
#    else
#      define LP_ENGINE_API __declspec(dllimport)
#    endif
#  else
#    define LP_ENGINE_API __attribute__((visibility("default")))
#  endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LpEngineHandle LpEngineHandle;
typedef struct {
    uint32_t capacity, active, waiting, peak;
    uint32_t by_class[4]; /* interactive, turn, background, chess */
    uint64_t leases;
    uint64_t cache_hits, cache_misses, path_hits, path_misses;
    uint64_t salience_hits, registry_hits, cache_bytes, cache_entries, evictions;
} LpEnginePoolStatus;
LP_ENGINE_API int32_t lp_engine_pool_status(LpEngineHandle *,LpEnginePoolStatus *);

typedef struct {
    const lp_id *witnesses;
    uint32_t     nwitnesses;
    int32_t      scoped;
    uint32_t     capabilities;
    int32_t      disposition;
    double       min_trust;
    int32_t      allow_write;
    int32_t      reserved;
} LpEngineAuthorityScope;

typedef struct {
    const char *role;
    const char *content;
} LpEngineChatMessage;

typedef struct {
    const char                   *firmware_path;
    const char                   *model_name;
    const char                   *prompt;
    const LpEngineChatMessage    *messages;
    uint32_t                      nmessages;
    const char                   *system_prompt;
    const char                   *user;
    const char                   *session;
    int32_t                       read_only;
    int32_t                       max_tokens;
    double                        temperature;
    const char *const            *stop_sequences;
    uint32_t                      nstop_sequences;
    int64_t                       seed;
    const LpEngineAuthorityScope *authority;
    const lp_envelope            *envelope;
    const char                   *code_path;
    const char                   *code_text;
    size_t                        code_len;
    const char                   *code_lang;
    const char                   *verify_cmd;
    int32_t                       ooda_rounds;
    int32_t                       write_file;
} LpEngineTurnRequest;

typedef struct {
    lp_id    witness;
    double   trust;
    double   fisher_info;
    uint64_t games;
    int32_t  share_bp;
    int32_t  reserved;
} LpEngineWitnessShare;

typedef struct {
    int32_t  step;
    int32_t  continuity;
    lp_id    entity_id;
    double   grounds;
    double   confidence;
    char     kind[16];
    char    *text;
    size_t   text_len;
} LpEngineTurnStep;

typedef struct {
    int32_t               status_code;
    int32_t               ooda_verified;
    int32_t               ooda_unverified;
    int32_t               ooda_rounds_run;
    lp_id                 firmware_id;
    lp_id                 program_id;
    lp_id                 decision_id;
    lp_id                 prompt_id;
    lp_id                 response_id;
    lp_id                 turn_id;
    lp_id                 culprit_id;
    double                culprit_contrast;
    double                top_salience;
    double                mean_confidence;
    lp_work_counters      work;
    char                 *text;
    size_t                text_len;
    char                 *patched_code;
    size_t                patched_len;
    char                  disposition[160];
    char                  error[512];
    LpEngineWitnessShare *shares;
    uint32_t              nshares;
    int32_t               ordinal;
    int32_t               turns_before;
    uint32_t              nsteps;
    LpEngineTurnStep     *steps;
} LpEngineTurnResponse;

typedef struct {
    const char                   *fen;
    const char                   *variant;
    const LpEngineAuthorityScope *authority;
    int32_t                       max_depth;
    int32_t                       quiesce_depth;
    uint64_t                      max_nodes;
    uint64_t                      max_wall_us; /* 0 firmware, UINT64_MAX untimed, otherwise caller deadline */
} LpEngineChessRequest;

typedef struct {
    int32_t  status_code;
    int32_t  score_cp;
    int32_t  depth_reached;
    int32_t  syzygy_wdl;
    int32_t  from_syzygy;
    int32_t  reserved;
    uint64_t nodes_searched;
    uint64_t wall_us;
    uint64_t db_probes;
    lp_id    position_id;
    lp_id    move_id;
    lp_id    next_position_id;
    lp_id    claim_id;
    char     best_uci[8];
    char     best_san[16];
    char     source[24];
    char     error[256];
} LpEngineChessResponse;

/* Preserve the original chess entry point for callers deployed during
 * an upgrade. Moves start at the supplied FEN and must be legal in order. */
typedef struct {
    LpEngineChessRequest base;
    double temperature;
    int64_t seed;
    const char *const *uci_moves;
    uint32_t nuci_moves;
    volatile int32_t *cancel_flag;
} LpEngineChessRequestV2;
typedef struct {
    LpEngineChessResponse base;
    uint32_t npv;
    char pv[32][8];
} LpEngineChessResponseV2;

typedef struct {
    const char                   *out_path;
    const char                   *model_name;
    const LpEngineAuthorityScope *authority;
    uint32_t                      max_vocab;
    uint32_t                      hidden_dim;
    uint32_t                      n_layers;
    uint32_t                      n_heads;
    int32_t                       f16_weights;
    int32_t                       format;           /* 0 = GGUF, 1 = SafeTensors */
    uint32_t                      n_kv_heads;       /* 0 = default n_heads */
    uint32_t                      ffn_dim;          /* 0 = default 4 * hidden_dim */
    int32_t                       tied_embeddings;  /* 0 = untied output/lm_head, 1 = tied */
    int32_t                       mode;             /* 0=auto, 1=causal, 2=reranker, 3=handle, 4=qa, 5=qa-handle */
    const char                   *recipe_json;      /* optional full laplace.recipe JSON */
    const char                   *recipe_id_prefix; /* optional stored Model_Recipe entity ID prefix */
} LpEngineMoldRequest;

typedef struct {
    int32_t  status_code;
    uint32_t n_vocab;
    uint32_t n_edges;
    uint32_t hidden_dim;
    uint64_t raw_weight_bytes_retained;
    char     out_path[512];
    char     error[256];
} LpEngineMoldResponse;

typedef struct {
    const char *config_path;
    const char *profile;
    const char *conninfo;
    const char *tier0_path;
    const char *flags_path;
    const char *highway_path;
    const char *chess_path;
    const char *recipes_path;
    const char *grammars_path;
    const char *firmware_path;
    const char *chess_firmware_path;
    const char *manifest_path;
    const char *ucd_path;
    const char *syzygy_path;
    const char *data_path;
    const char *work_path;
    int32_t     threads;
    int32_t     abi_trace;
} LpEngineConfig;

LP_ENGINE_API LpEngineHandle *lp_engine_init(const char *conninfo, char *err, size_t err_cap);
LP_ENGINE_API LpEngineHandle *lp_engine_init_config(const LpEngineConfig *cfg, char *err, size_t err_cap);
/* A transport with local tools can start before PostgreSQL. Database
 * operations still require a connection and a valid snapshot on their lane. */
LP_ENGINE_API LpEngineHandle *lp_engine_init_deferred(const LpEngineConfig *cfg, char *err, size_t err_cap);
typedef int32_t (*LpEngineCancelled)(void *context);
/* Each operation uses the same installed reader as the CLI. No executable,
 * connection, or firmware path can be selected through the operands. */
typedef struct {
    int32_t count;
    const char *const *tokens;
    char *text;
    size_t bytes;
} LpEngineQuery;
/* Submit a single declared source or absolute file to the configured
 * application queue. A receipt identifies admission, never completion. */
LP_ENGINE_API int32_t lp_engine_ingest_submit(LpEngineHandle *,const char *operand,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,char *queue_id,size_t,char *,size_t);
LP_ENGINE_API int32_t lp_engine_query_batch(LpEngineHandle *,LpEngineQuery *,int32_t,
    LpEngineCancelled,void *,char *,size_t);
LP_ENGINE_API void lp_engine_queries_free(LpEngineQuery *,int32_t);
LP_ENGINE_API int32_t lp_engine_describe(char **,size_t *);
LP_ENGINE_API void lp_engine_description_free(char *);
/* Trusted host paths only. Free the inspection result with lp_engine_description_free.
 * A file admission publishes one complete DAG, registration and series atomically. */
LP_ENGINE_API int32_t lp_engine_firmware_info(LpEngineHandle *,const char *path,char **,size_t *,
    LpEngineCancelled,void *,char *,size_t);
typedef struct {
    lp_id file, witness;
    uint64_t bytes, entities, paths, attestations;
} LpEnginePublication;
LP_ENGINE_API int32_t lp_engine_witness_file(LpEngineHandle *,const char *root,const char *path,
    const char *name,const char *trust_class,const char *lineage,const char *declared_source,
    LpEnginePublication *,LpEngineCancelled,void *,char *,size_t);
LP_ENGINE_API int32_t lp_engine_forget_trunk(LpEngineHandle *,const lp_id *,
    LpEngineCancelled,void *,char *,size_t);
typedef struct {
    char *receipt;
    size_t receipt_bytes;
    char *trace;
    size_t trace_bytes;
} LpEngineDiagnostics;
/* Invoke once. Both channels belong to this invocation and have explicit lengths. */
LP_ENGINE_API int32_t lp_engine_turn_diagnostics(LpEngineHandle *,const LpEngineTurnRequest *,
    LpEngineTurnResponse *,LpEngineCancelled,void *,LpEngineDiagnostics *);
LP_ENGINE_API void lp_engine_diagnostics_free(LpEngineDiagnostics *);
LP_ENGINE_API int32_t lp_engine_turn_cancelable(LpEngineHandle *, const LpEngineTurnRequest *,
    LpEngineTurnResponse *, LpEngineCancelled, void *);
LP_ENGINE_API int32_t lp_engine_turn(LpEngineHandle *h, const LpEngineTurnRequest *req, LpEngineTurnResponse *out);
LP_ENGINE_API void    lp_engine_turn_response_free(LpEngineTurnResponse *out);
typedef struct {
    const char *fen, *variant;
    const char *const *uci_moves;
    int32_t nuci_moves, limit;
    double deviation_multiplier;
} LpEnginePositionQuery;
typedef struct {
    lp_id move, next, claim;
    char uci[8], san[16];
    int64_t games;
    double rating, deviation, confidence;
} LpEngineContinuation;
typedef struct {
    lp_id position, variant;
    lp_mask256 form;
    LpEngineContinuation *moves;
    int32_t count, legal, supported, side, outcome, tagged;
} LpEnginePosition;
LP_ENGINE_API int32_t lp_engine_chess_explore(LpEngineHandle *,const LpEnginePositionQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEnginePosition **,int32_t *,char *,size_t);
LP_ENGINE_API int32_t lp_engine_chess_position_audit(LpEngineHandle *,const LpEnginePositionQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEnginePosition **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_positions_free(LpEnginePosition *,int32_t);
/* Zero indicates missing or invalid trajectory limits in the active chess firmware. */
LP_ENGINE_API int32_t lp_engine_chess_trajectory_cap(void);

/* One JSON document per chess read. The response owns its bytes until free.
 * status is the transport-neutral operation status (200, 400, 404 or 5xx).
 * The function return describes the read transaction itself. */
typedef struct { char *json; size_t bytes; int32_t status; } LpEngineChessDocument;
LP_ENGINE_API int32_t lp_engine_chess_document(LpEngineHandle *,const char *operation,const char *input,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineChessDocument *,char *,size_t);
LP_ENGINE_API void lp_engine_chess_document_free(LpEngineChessDocument *);
LP_ENGINE_API int32_t lp_engine_chess_play(LpEngineHandle *h, const LpEngineChessRequest *req, LpEngineChessResponse *out);
/* Synchronous callback on the calling thread. The contiguous 8-byte UCI
 * slots are borrowed until the callback returns. Each reports a complete
 * iteration, including its cumulative node, time and probe counters. */
typedef void (*LpEngineChessProgress)(void *,int32_t,int32_t,uint64_t,uint64_t,uint64_t,const char *,uint32_t);
LP_ENGINE_API int32_t lp_engine_chess_prepare(LpEngineHandle *,const char *,const char *,
    LpEngineCancelled,void *,char *,size_t);
LP_ENGINE_API int32_t lp_engine_chess_analyse(LpEngineHandle *,const LpEngineChessRequestV2 *,
    LpEngineChessResponseV2 *,LpEngineChessProgress,void *);
LP_ENGINE_API int32_t lp_engine_chess_play_v2(LpEngineHandle *, const LpEngineChessRequestV2 *, LpEngineChessResponseV2 *);
LP_ENGINE_API int32_t lp_engine_mold_checkpoint(LpEngineHandle *h, const LpEngineMoldRequest *req, LpEngineMoldResponse *out);
/* Read-only comparison. The caller owns the returned JSON until released.
 * Exactly one of a scoped selection or an unrestricted read with explicit
 * IDs is required. No file paths or executable callbacks cross this API. */
LP_ENGINE_API int32_t lp_engine_contrast(LpEngineHandle *h, const char *witness_ids,
    const char *relation, const char *object, const char *subject_ids, int32_t paths,
    const LpEngineAuthorityScope *authority, char **json, char *error, size_t error_cap);
LP_ENGINE_API void lp_engine_contrast_free(char *json);
typedef struct {
    lp_id subject, claim, relation, object;
    double confidence;
    int64_t matches;
    char *text;
    size_t length;
    int16_t tier;
} LpEngineSubject;
typedef struct {
    lp_id source, target, claim, relation;
    char *source_label, *target_label, *relation_label;
    size_t source_bytes, target_bytes, relation_bytes;
    double rating, deviation, volatility, distance;
    int64_t matches, witnesses;
    int32_t *origins, *targets;
    lp_id *bindings;
    int32_t round, occurrence, norigins, ntargets, nbindings;
    int16_t route, tier;
    uint8_t has_source, has_claim, has_relation, rated, has_distance, has_direction, outbound;
} LpEngineField;
LP_ENGINE_API int32_t lp_engine_response_field(LpEngineHandle *, const lp_id *seeds,
    int32_t count, int32_t keep, int32_t rounds, int32_t nearest, const char *language, const char *snapshot,
    const LpEngineAuthorityScope *, LpEngineCancelled, void *, LpEngineField **, int32_t *,
    char *error, size_t capacity);
LP_ENGINE_API int32_t lp_engine_shared_targets(LpEngineHandle *, const lp_id *seeds,
    int32_t count, int32_t keep, const char *language, const char *snapshot,
    const LpEngineAuthorityScope *, LpEngineCancelled, void *, LpEngineField **, int32_t *,
    char *error, size_t capacity);
LP_ENGINE_API void lp_engine_response_field_free(LpEngineField *, int32_t);

/* Only selected subjects are rendered. A failure never returns a partial
 * page. The caller owns the returned page and must free it with its count. */
LP_ENGINE_API int32_t lp_engine_claim_subjects(LpEngineHandle *h,
    const lp_id *members, int32_t n, const lp_id *relations, int32_t nr,
    const lp_id *excluded, int32_t nx, int32_t limit, int32_t offset,
    const LpEngineAuthorityScope *authority, LpEngineCancelled cancelled, void *context,
    LpEngineSubject **page, int32_t *count, char *error, size_t capacity);
LP_ENGINE_API void lp_engine_claim_subjects_free(LpEngineSubject *page, int32_t count);
typedef struct {
    lp_id root;
    lp_id *variants, *members;
    int32_t nvariants, nmembers;
} LpEngineNameKeys;
/* Use on an initialized Engine. No database access. */
LP_ENGINE_API int32_t lp_engine_name_keys(const uint8_t *text,size_t bytes,int32_t discover,
    LpEngineNameKeys *keys,char *error,size_t capacity);
LP_ENGINE_API void lp_engine_name_keys_free(LpEngineNameKeys *keys);

/* The byte length is authoritative, including embedded NULs. Label storage
 * and all rows belong to the returned page until lp_engine_names_free. */
typedef struct {
    lp_id id, matched;
    uint64_t entity_mask;
    lp_mask256 path_mask;
    lp_rating rating;
    double confidence;
    int64_t matches, total;
    char *text;
    size_t length;
    int16_t tier, kind;
    uint8_t has_entity_mask, has_path, has_standing, truncated;
} LpEngineName;
typedef struct {
    const lp_id *root, *variants, *members;
    const int16_t *tiers;
    const int32_t *entity_bits;
    const lp_mask256 *required;
    const int64_t *hilbert; /* optional inclusive pair */
    int32_t nvariants, nmembers, ntiers, nbits, discover;
    int32_t limit, offset, capacity;
} LpEngineNameQuery;
LP_ENGINE_API int32_t lp_engine_names(LpEngineHandle *h, const LpEngineNameQuery *query,
    const LpEngineAuthorityScope *authority, LpEngineCancelled cancelled, void *context,
    LpEngineName **page, int32_t *count, int64_t *total, char *error, size_t capacity);
LP_ENGINE_API void lp_engine_names_free(LpEngineName *page, int32_t count);
typedef struct {
    lp_id kind, name, source;
    char *kind_text, *name_text, *source_text;
    size_t kind_bytes, name_bytes, source_bytes;
} LpEngineDeclaration;
typedef struct {
    lp_id file;
    char *path, *source;
    size_t source_bytes;
    LpEngineDeclaration *declarations;
    int32_t ordinal, count;
} LpEngineCodeFile;
typedef struct {
    lp_id file, unit, excerpt;
    int64_t matched_keys, total_hits;
    char *path, *snippet;
    size_t snippet_bytes;
    int16_t tier;
} LpEngineCodeHit;
LP_ENGINE_API int32_t lp_engine_code_symbols(LpEngineHandle *,const lp_id *files,int32_t n,
    int32_t include_text,const lp_id *declaration,const char *snapshot,const LpEngineAuthorityScope *,
    LpEngineCancelled,void *,LpEngineCodeFile **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_code_symbols_free(LpEngineCodeFile *,int32_t);
LP_ENGINE_API int32_t lp_engine_code_search(LpEngineHandle *,const lp_id *terms,int32_t n,
    const char *filter,int32_t limit,int32_t offset,int32_t preview_bytes,const char *snapshot,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineCodeHit **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_code_search_free(LpEngineCodeHit *,int32_t);
typedef struct {
    lp_id id;
    char *text;
    size_t bytes;
} LpEngineLabel;

typedef struct {
    lp_id term;
    int32_t limit, edition;
} LpEngineSenseQuery;
typedef struct {
    lp_id sense;
    LpEngineLabel lemma, language, synset, gloss;
    double confidence;
    int64_t witnesses, arity;
} LpEngineSense;
LP_ENGINE_API int32_t lp_engine_lexical_senses(LpEngineHandle *,const LpEngineSenseQuery *,const char *snapshot,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineSense **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_senses_free(LpEngineSense *,int32_t);
typedef struct {
    const int32_t *bands;
    const char *language;
    int32_t count, per_band;
} LpEngineBands;
typedef struct {
    lp_id claim;
    char *name, *parts, *trajectory;
    double confidence;
    int64_t witnesses;
    int32_t band;
} LpEngineBandRow;
LP_ENGINE_API int32_t lp_engine_band_leaders(LpEngineHandle *,const LpEngineBands *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineBandRow **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_band_leaders_free(LpEngineBandRow *,int32_t);

typedef struct {
    LpEngineLabel source, relation, target, claim;
    lp_mask256 mask;
    lp_rating rating;
    double confidence, cost, complete_weight;
    int64_t matches, witnesses;
    int32_t hops, parent;
    int16_t tier;
    uint8_t has_path, forward, refuted, truncated;
} LpEngineEdge;

typedef struct {
    const lp_id *predicates;
    const lp_mask256 *required;
    int64_t minimum;
    int32_t count, limit, offset, by_matches;
    int16_t tier;
} LpEngineLeaderQuery;

typedef struct {
    lp_id seed;
    const lp_id *relations;
    double hop_tax;
    int32_t nrelations, depth, breadth, limit, directed;
} LpEngineWalkQuery;

typedef struct {
    lp_id seed, member, trajectory;
    double hop_tax;
    int32_t hops, fanout, max_nodes;
} LpEngineWebQuery;

typedef struct {
    const lp_id *keys, *fide;
    const int16_t *tiers;
    const int32_t *bits;
    const lp_mask256 *required;
    const int64_t *hilbert;
    int32_t nkeys, ntiers, nbits, limit, offset, capacity;
} LpEngineRosterQuery;

typedef struct {
    LpEngineLabel name, digits, title;
    lp_id fide;
    int64_t games, total;
    uint8_t registered, truncated;
} LpEnginePlayer;

typedef struct { lp_id source; int32_t limit; } LpEngineSourceQuery;
typedef struct { const lp_id *claims; int32_t count; } LpEngineAttributionQuery;
typedef struct {
    char *fingerprint, *estate_json;
    int32_t has_entities, has_standings;
} LpEngineInventory;
LP_ENGINE_API int32_t lp_engine_inventory(LpEngineHandle *,LpEngineCancelled,void *,
    LpEngineInventory *,char *,size_t);
LP_ENGINE_API void lp_engine_inventory_free(LpEngineInventory *);
typedef struct { int64_t registrations; int32_t registry_ready,mask_present; } LpEngineHealth;
LP_ENGINE_API int32_t lp_engine_health(LpEngineHandle *,LpEngineCancelled,void *,
    LpEngineHealth *,char *,size_t);
LP_ENGINE_API int32_t lp_engine_source_roster(LpEngineHandle *,const LpEngineSourceQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineEdge **,int32_t *,char *,size_t);
LP_ENGINE_API int32_t lp_engine_witness_attribution_bp(LpEngineHandle *,const LpEngineAttributionQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineWitnessShare **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_witness_shares_free(LpEngineWitnessShare *,int32_t);

LP_ENGINE_API int32_t lp_engine_leaderboard(LpEngineHandle *,const LpEngineLeaderQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineEdge **,int32_t *,char *,size_t);
LP_ENGINE_API int32_t lp_engine_graph_walk(LpEngineHandle *,const LpEngineWalkQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineEdge **,int32_t *,char *,size_t);
LP_ENGINE_API int32_t lp_engine_entity_web(LpEngineHandle *,const LpEngineWebQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineEdge **,int32_t *,char *,size_t);
typedef struct {
    lp_id seed;
    int32_t limit, path_budget, preview_bytes; /* zero budget = operator default */
} LpEnginePeerQuery;
typedef struct {
    LpEngineLabel peer;
    double salience;
    int64_t paths, examined, total, clipped;
    int32_t truncated;
} LpEnginePeer;
typedef struct {
    LpEngineWebQuery web;
    int32_t vertices, peers, path_budget, preview_bytes;
} LpEngineEntityQuery;
typedef struct {
    LpEngineLabel child;
    uint32_t run, said;
} LpEngineVertex;
typedef struct {
    LpEngineLabel entity;
    lp_mask256 path_mask;
    int64_t mask, hilbert, matches, vertex_total;
    double x, y, z, m, rating, deviation, volatility;
    LpEngineVertex *vertices;
    LpEnginePeer *peers;
    LpEngineEdge *edges;
    int32_t nvertices, npeers, nedges;
    int16_t tier, has_standing;
} LpEngineEntity;
LP_ENGINE_API int32_t lp_engine_cooccurrence(LpEngineHandle *,const LpEnginePeerQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEnginePeer **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_peers_free(LpEnginePeer *,int32_t);
LP_ENGINE_API int32_t lp_engine_explore_entity(LpEngineHandle *,const LpEngineEntityQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineEntity **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_entities_free(LpEngineEntity *,int32_t);

/* During the callback, projections on this thread using the supplied
 * snapshot share its lease. No SQL or connection crosses the ABI. */
typedef int32_t (*LpEngineVisitSnapshot)(void *,const char *,const lp_id *);
enum {
    LP_PAGE_ENTITY_FACETS_DETAIL = 1,
    LP_PAGE_EVIDENCE_COUNT = 2,
    LP_PAGE_ENTITY_PHYSICALITIES = 3,
    LP_PAGE_CONSENSUS_OUT_LABELED = 4,
    LP_PAGE_CONSENSUS_IN_LABELED = 5,
    LP_PAGE_TRAJECTORY = 6,
    LP_PAGE_EVIDENCE_SERIES_RECEIPT = 7,
    LP_PAGE_CLAIM_SPIDERS_BY_CLAIMS = 8,
    LP_PAGE_SALIENT_FACTS = 9,
    LP_PAGE_LEXICON_RELATIONS = 10,
    LP_PAGE_LEXICON_READINGS = 11,
    LP_PAGE_LEXICON_DESCRIPTIONS = 12,
    LP_PAGE_MESH_POSITION = 13,
    LP_PAGE_ENTITY_RECORD = 14,
    LP_PAGE_CONTRAST = 15,
    LP_PAGE_GRAPH_WALK = 16,
    LP_PAGE_GRAPH_WALK_FILTERED = 17,
    LP_PAGE_GRAPH_POINTS = 18,
    LP_PAGE_PREVIEW_LABELS = 19,
    LP_PAGE_RESOLVE_REFS = 20,
    LP_PAGE_DISPLAY_LABELS = 21,
    LP_PAGE_WITNESS_INVENTORY = 22,
    LP_PAGE_LEADERBOARD = 23, /* limit, fanout=offset, nodes=by_matches, minimum=tier, language */
    LP_PAGE_WALK_BRANCHES = 24, /* prompt, entity, relation terms and limit, fanout, nodes=depth */
};
LP_ENGINE_API int32_t lp_engine_visit_snapshot(LpEngineHandle *,const LpEngineAuthorityScope *,
    LpEngineCancelled,void *,LpEngineVisitSnapshot,void *,char *,size_t);
typedef struct {
    const lp_id *ids;
    const char *const *terms;
    const char *language;
    int64_t witnesses;
    int32_t section,nids,nterms,limit,fanout,nodes,minimum,maximum;
} LpEngineSectionQuery;
typedef struct {
    const char **values;
    int32_t *lengths;
    int32_t columns;
    void *owner;
} LpEngineSectionRow;
LP_ENGINE_API int32_t lp_engine_entity_section(LpEngineHandle *,const LpEngineSectionQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineSectionRow **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_section_free(LpEngineSectionRow *,int32_t);
LP_ENGINE_API void lp_engine_edges_free(LpEngineEdge *,int32_t);
LP_ENGINE_API int32_t lp_engine_chess_players(LpEngineHandle *,const LpEngineRosterQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEnginePlayer **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_chess_players_free(LpEnginePlayer *,int32_t);
/* The edition registry is selected by the authenticated lineage. A root is
 * returned only when the very same witness supplies its testimony. */
typedef struct {
    const char *lineage,*project;
    const lp_id *witness;
} LpEngineEditionQuery;
typedef struct {
    lp_id lineage,witness,root;
    LpEngineLabel title;
    double trust;
    char project[33];
} LpEngineEdition;
/* One placement per returned tier, or one realized UTF-8 value per
 * requested handle. Ordinals are zero-based offsets in the input. */
typedef struct { const lp_id *ids; int32_t count, text; } LpEngineRecordQuery;
typedef struct {
    lp_id id;
    uint8_t *data;
    size_t bytes;
    int32_t ordinal, tier;
} LpEngineRecord;
LP_ENGINE_API int32_t lp_engine_records(LpEngineHandle *,const LpEngineRecordQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineRecord **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_records_free(LpEngineRecord *,int32_t);
LP_ENGINE_API int32_t lp_engine_writer_edition_read(LpEngineHandle *,const LpEngineEditionQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineEdition **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_editions_free(LpEngineEdition *,int32_t);

/* ROM inventory contains no assertion about database presence or standing. */
typedef struct {
    const char *name,*description,*bank,*identifier;
    lp_id entity;
    uint32_t slots,slot;
} LpEngineDivision;
LP_ENGINE_API int32_t lp_engine_highway_divisions(const char *,int32_t,int32_t,
    LpEngineDivision **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_highway_divisions_free(LpEngineDivision *,int32_t);

typedef struct { const lp_id *ids; int32_t count; } LpEngineOccurrenceQuery;
typedef struct {
    lp_id id;
    int64_t df,total;
    double info_bits,span_lift,loss_contrast,salience;
    int32_t ordinal;
    int16_t tier;
} LpEngineSalience;
LP_ENGINE_API int32_t lp_engine_salience(LpEngineHandle *,const LpEngineOccurrenceQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineSalience **,int32_t *,char *,size_t);
LP_ENGINE_API void lp_engine_salience_free(LpEngineSalience *,int32_t);

typedef struct { const uint8_t *text; size_t bytes; } LpEngineUtf8;
typedef struct { LpEngineUtf8 query; const LpEngineUtf8 *documents; int32_t count,limit; } LpEngineRankQuery;
typedef struct { int32_t index,shared; double coverage,frechet; uint64_t bytes; } LpEngineRank;
LP_ENGINE_API int32_t lp_engine_rerank(LpEngineHandle *,const LpEngineRankQuery *,const char *,
    const LpEngineAuthorityScope *,LpEngineCancelled,void *,LpEngineRank **,int32_t *,char *,size_t);
/* The first curve is the reference. Remaining inputs are exact witnessed
 * surfaces in nomination order. All buffers belong to the caller. */
typedef struct { int32_t offset, length; int64_t witnesses; } LpEngineForm;
typedef struct {
    int32_t ordinal, edits;
    int64_t witnesses;
    double frechet;
    uint64_t hilbert_gap;
    int32_t break_edits;
} LpEngineFormMatch;
LP_ENGINE_API int32_t lp_engine_rank_forms(const lp_coord *,const uint32_t *,int32_t,
    const LpEngineForm *,int32_t,LpEngineFormMatch *);
LP_ENGINE_API double lp_engine_rank_score(double coverage,double frechet);
LP_ENGINE_API void lp_engine_rerank_free(LpEngineRank *,int32_t);

/* Preorder syntax including anonymous terminals, extras and recovery nodes.
 * Byte offsets address the caller's original buffer. The grammar registry
 * owns type names. The caller releases the nodes with lp_engine_ast_free. */
typedef struct {
    const char *type;
    uint32_t symbol, start, end, parent;
    uint8_t error, missing, named, extra;
} LpEngineAstNode;
typedef struct {
    LpEngineAstNode *nodes;
    uint32_t count, named, errors, missing, root_error;
} LpEngineAst;
LP_ENGINE_API int32_t lp_engine_has_grammar(const char *grammar);
LP_ENGINE_API int32_t lp_engine_parse_ast(const char *grammar,const uint8_t *source,size_t bytes,
                                        LpEngineAst *out,char *error,size_t capacity);
LP_ENGINE_API void lp_engine_ast_free(LpEngineAst *ast);

/* Lossless substrate media probe & realization (images, audio, video frames). */
typedef struct {
    int32_t  found;       /* 0 = not media, 1 = image, 2 = audio, 3 = video */
    uint32_t width;
    uint32_t height;
    uint32_t channels;
    uint32_t sample_rate;
    uint32_t reserved;
    uint64_t frame_count;
    char     mime_type[64];
    char     codec[32];
} LpEngineMediaInfo;

typedef struct {
    LpEngineMediaInfo info;
    uint8_t *data;
    size_t   bytes;
} LpEngineMediaBlob;

LP_ENGINE_API int32_t lp_engine_probe_media(LpEngineHandle *h,const lp_id *id,const char *snapshot,
    const LpEngineAuthorityScope *scope,LpEngineCancelled cancel,void *ctx,
    LpEngineMediaInfo *out,char *error,size_t capacity);
LP_ENGINE_API int32_t lp_engine_realize_media(LpEngineHandle *h,const lp_id *id,int64_t frame_index,
    const char *snapshot,const LpEngineAuthorityScope *scope,LpEngineCancelled cancel,void *ctx,
    LpEngineMediaBlob *out,char *error,size_t capacity);
LP_ENGINE_API void lp_engine_media_free(LpEngineMediaBlob *blob);

LP_ENGINE_API void    lp_engine_free(LpEngineHandle *h);

#ifdef __cplusplus
}
#endif
#endif
