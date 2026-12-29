/* The Engine's reader: the database as the engine speaks to it (pg.c), containment and identity reads (read.c,
 * read_ids.c), entities back to their text (read_text.c). The library Laplace::engine_reader, installed with the
 * Engine package (LaplaceEngine) for the readers that link it (Laplace-MCP); engine.h includes it. */
#ifndef LAPLACE_READER_H
#define LAPLACE_READER_H

#include "laplace/laplace.h"
#include "laplace/consensus.h"
#include <libpq-fe.h>
#include <stdint.h>
#include <stddef.h>
#include "laplace/os.h"
#include "pg_plan.h"

typedef struct Reader Reader;

/* Connections (pg.c), the one way a program that links the reader opens the database. */
void db_conninfo_default(const char *conninfo);      /* the program's built-in conninfo, set once at its start */
void db_conninfo_override(const char *conninfo);     /* explicit CLI -d override (bare dbname or full conninfo) */
const char *laplace_db(void);                        /* resolved conninfo: CLI -d, config/env, else built-in default */
PGconn *db_connect(const char *conninfo);            /* exits with the server's message if it cannot */
void db_connect_many(const char *conninfo, int n, PGconn **out);   /* n of them, opened together */
const char *db_noted(void);                          /* the conninfo of the last db_connect (or db_note) */
void db_note(const char *conninfo);                  /* note a conninfo the program opened by its own means */
PGconn *db_read(const char *conninfo);               /* db_connect for a read: one world, a repeatable-read snapshot every connection of the command shares */
PGconn *db_try(const char *conninfo);                /* a connection, or NULL when there is none to be had: for what can do without */
PGconn *db_try_err(const char *conninfo, char *err, size_t err_cap);
PGconn *db_connect_admin(const char *conninfo, const char *admin_db, char *dbname_out, size_t dbname_cap, char *err, size_t err_cap);
PGconn *db_connect_journal(const char *substrate_conninfo, int is_overridden_db, int *configured_out, char *err, size_t err_cap);

/* ---- the database, as the engine speaks to it (pg.c): a statement's parameters, its columns read back, COPY */
void   id_text(const lp_id *id, char out[33]);                        /* 32 hexadecimal digits */
typedef struct { lp_id *id; int n; } Run;                               /* a trajectory's constituents in order, runs written out */
Run run_of(const uint8_t *ewkb, size_t len);                            /* ... from a path as the database sends it (lp_path_ids) */
/* Connection-owned indexed containment through the Native PostgreSQL owner.
 * each = 0: the path holds every key (src is 0). each = 1: the path holds one key, src is that key's place.
 * standing = 1: typed consensus, read by the shared indexed ID frontier. claim is mask bit 0.
 * floor < 0 reads every tier. The caller frees the paths. */
typedef struct {
    lp_id entity; int src; int16_t tier; uint8_t claim, stood, has_mask;
    union { uint64_t mask; lp_mask256 form; };
    uint8_t *path; int path_len; lp_rating r; int64_t matches;
} Hold;
Hold *holds_above(PGconn *pg,const lp_id *keys, int nkeys, int floor, int each, int standing, int *nout);
Hold *holds_claims_above(PGconn *pg,const lp_id *keys, int nkeys, int *nout);
/* Union of keys with an additional required member; src is -1. */
Hold *holds_pair(PGconn *pg,const lp_id *keys,int nkeys,const lp_id *with,int standing,int *nout);
/* Per-key holders with an additional required member; src is its input position. */
Hold *holds_both(PGconn *pg,const lp_id *keys,int nkeys,const lp_id *with,int *nout);
Hold *holds_any(PGconn *pg,const lp_id *keys,int nkeys,int *nout);
void holds_free(Hold *h,int n);
int hold_order(const void *,const void *);
/* Complete sets or hubs, separately for claims and observations. kinds: 1/2/3.
 * hub[2*k] is the claim overflow; hub[2*k+1] is the observation overflow. */
Hold *holds_capped(PGconn *pg,const lp_id *keys,int nkeys,int cap,int standing,int kinds,int *hub,int *nout);
Hold *holds_endpoint(PGconn *pg,const lp_id *keys,int nkeys,int cap,int standing,int kinds,int endpoint,int *hub,int *nout);
Hold *holds_ends_scoped(PGconn *pg,const lp_id *keys,int n,int cap,
                         const lp_id *witnesses,int nwitnesses,int scoped,int *hub,int *nout);
Hold *holds_trajectory_union(PGconn *,const lp_id *,int,const lp_id *,int,int,int *);
Hold *holds_capped_scoped(PGconn *pg,const lp_id *keys,int nkeys,int cap,int standing,int kinds,
                          const lp_id *witnesses,int nwitnesses,int scoped,int *hub,int *nout);
Hold *holds_relations_scoped(PGconn *,const lp_id *,int,const lp_id *,
                              const lp_id *,int,int,int *);
/* Paths are owned by the result and live until forward_holders_free. */
typedef struct { PGresult *owner; Hold *rows; int n; lp_vec(PGresult *) elected; } ForwardHolders;
typedef struct {
    int min_tier, max_tier;
    const lp_mask256 *required, *forbidden;
} LpFormFilter;
ForwardHolders forward_holders(PGconn *,const lp_id *,int,int,const lp_id *,int,int,int *,int,LpFormFilter);
ForwardHolders elected_holders(PGconn *,const lp_id *,int,const lp_id *,int,int,LpFormFilter);
void forward_holders_free(ForwardHolders *);
Hold *holds_both_scoped(PGconn *pg,const lp_id *keys,int nkeys,const lp_id *with,
                        const lp_id *witnesses,int nwitnesses,int scoped,int *nout);
Hold *holds_both_obs_scoped(PGconn *pg,const lp_id *keys,int nkeys,const lp_id *with,int cap,
                            const lp_id *witnesses,int nwitnesses,int scoped,int *nout);
/* Joint path bytes borrow the returned result until the join has finished. */
Hold *joint_holders(PGconn *pg,const lp_id *keys,int nkeys,int kinds,
                    const lp_id *witnesses,int nwitnesses,int scoped,int *nout,PGresult **owner);
typedef struct {
    int32_t ord;
    int16_t tier;
    lp_id   id;
    int64_t df, total;
    double  info_bits, span_lift, loss_contrast, salience;
} LpSalienceRow;
LpSalienceRow *salience_of(PGconn *pg,const lp_id *occ,int nocc,const lp_id *scope,int nscope,int *nout);
/* One row per occurrence, in input order. Variant counts are separate from the trajectory. */
LpSalienceRow *salience_with_variants_of(PGconn *pg,const lp_id *occ,int nocc,const lp_id *scope,int nscope,int scoped,
                                         const lp_id *variants,int nvariants,int64_t *variant_df,const lp_idmap *exclude,
                                         bool claim_endpoints,const unsigned *sentences,bool inline_windows,int *nout);
LpSalienceRow *salience_df_of(PGconn *pg,const lp_id *ids,int nids,int *nout);
void holder_claim_counts_of(PGconn *pg,const lp_id *ids,int n,int64_t *claims_out);
typedef struct { int64_t df, total; double info_bits; } LpPostingStats;
void posting_stats_of(PGconn *pg,const lp_id *ids,int n,uint64_t *masks,uint8_t *has,LpPostingStats *counts);
void standings_ids_of(PGconn *pg,const lp_id *ids,int n,lp_rating *ratings,int64_t *matches,uint8_t *has);
typedef struct {
    const int16_t *tiers;
    size_t ntiers;
    const int32_t *entity_bits;
    size_t nbits;
    const lp_mask256 *required;
    const int64_t *hilbert; /* optional inclusive [lo,hi] */
    int limit, offset, cap;
} LpNameFilters;
typedef struct {
    LpNameFilters filters;
    const lp_id *root, *variants, *members;
    size_t nvariants, nmembers;
    bool discover;
} LpNameQuery;
typedef struct {
    lp_id id, matched;
    uint64_t entity_mask;
    lp_mask256 path_mask;
    lp_rating rating;
    double confidence;
    int64_t matches, total;
    int16_t tier, kind;
    bool has_entity_mask, has_path, has_standing, truncated;
} LpNameRow;
/* A zero capacity is legal only for unbounded discovery. Total includes
 * every qualified hit, even for count-only and exhausted pages. */
int lp_read_names(PGconn *,const LpNameQuery *,LpNameRow *out,int64_t *total,char *err,size_t errsz);
typedef struct {
    LpNameFilters filters;
    /* NULL with no FIDE node lists all players. Non-NULL with zero keys
     * describes an empty name search, never an unfiltered roster. */
    const lp_id *keys, *fide;
    size_t nkeys;
} LpRosterQuery;
typedef struct {
    lp_id name, fide, digits, title;
    int64_t games, total;
    bool registered, has_fide, has_title, truncated;
} LpRosterRow;
int lp_read_players(PGconn *,const LpRosterQuery *,LpRosterRow *out,char *err,size_t errsz);
typedef struct {
    lp_id seed, member, trajectory;
    int hops, fanout, max_nodes;
    double hop_tax;
} LpWebQuery;
typedef struct {
    lp_id source, relation, target, claim;
    lp_rating rating;
    lp_mask256 mask;
    int64_t witnesses, matches;
    double confidence, complete_weight, cost;
    int16_t hop;
    bool refuted, truncated;
} LpWebRow;
/* max_nodes includes the seed. The output holds up to max_nodes-1 edges.
 * An optional reader retains the validated winning paths for realization. */
int lp_read_web(PGconn *,Reader *,const LpWebQuery *,LpWebRow *,char *err,size_t errsz);
typedef struct {
    lp_id seed;
    const lp_id *relations;
    size_t nrelations;
    int depth, breadth, limit;
    bool directed;
    double hop_tax;
} LpWalkQuery;
typedef struct {
    lp_id target, predecessor, claim, relation;
    lp_rating rating;
    lp_mask256 mask;
    int64_t witnesses, matches;
    double confidence, cost;
    int hops, parent; /* earlier output index, or -1 at the seed */
    bool forward, has_relation, truncated;
} LpWalkRow;
/* Return complete cost ties at the requested boundary. Release *out with lp_free. */
int lp_read_walk(PGconn *,Reader *,const LpWalkQuery *,LpWalkRow **out,char *err,size_t errsz);
typedef struct {
    lp_id claim, predicate, subject, object;
    lp_rating rating;
    int64_t matches;
    double confidence;
    lp_mask256 mask;
    int16_t tier;
    bool has_predicate, has_parts, has_path;
} LpLeaderRow;
typedef struct {
    lp_id subject, claim, relation, object;
    double confidence;
    int64_t matches;
    int16_t tier;
} LpSubjectProof;
/* Supply space for limit proofs. All members must occur in the subject.
 * Only the decoded predicate and object satisfy the two claim filters. */
int lp_read_claim_subjects(PGconn *, const lp_id *members, size_t member_count,
                           const lp_id *relations, size_t relation_count,
                           const lp_id *excluded, size_t excluded_count,
                           int limit, int offset, LpSubjectProof *out, char *err, size_t errsz);
/* NULL predicates selects all standings. A non-NULL empty set selects none.
 * Supply space for limit rows. A negative result is a contract/query error. */
int lp_read_leaders(PGconn *, const lp_id *predicates, size_t count,
                    const lp_mask256 *required, int16_t tier, int64_t minimum,
                    int limit, int offset, bool by_matches, LpLeaderRow *out,
                    char *err, size_t errsz);
void standings_of_ids(PGconn *pg,const lp_id *ids,int n,const lp_id *witnesses,int nwitnesses,int scoped,
                      lp_rating *out_r,int64_t *out_matches,uint8_t *has);
void standings_into_reader(PGconn *,Reader *,const lp_id *,int,const lp_id *,int,int,
                           lp_rating *,int64_t *,uint8_t *);
int reader_needs_path(Reader *,const lp_id *);
void coords_of(PGconn *pg,const lp_id *ids,int n,double *out,uint8_t *has);
/* Negative if the complete miss set cannot fit. No partial SQL fetch. */
int coords_bounded(PGconn *pg,const lp_id *ids,int n,double *out,uint8_t *has,uint64_t budget,uint64_t *returned);
void tiers_of(PGconn *pg,const lp_id *ids,int n,int *tiers); /* -1 for absent IDs */
Hold *paths_of(PGconn *pg,const lp_id *ids,int n,int *nout);
Hold *paths_into_reader(PGconn *,Reader *,const lp_id *,int,int *);
void reader_store_path(Reader *,const lp_id *,lp_path,lp_mask256);
/* Each recorded ID's first and last constituents and its length (runs written out), without its path: src its place in
 * ids. The caller frees the rows. */
typedef struct { lp_id entity, first, last; int64_t length; size_t src; } Ends;
Ends *ends_of(PGconn *pg,const lp_id *ids,size_t n,size_t *nout);
/* All-member count remains in PostgreSQL. kind: 0 observations, 1 claims, -1 both. */
long holds_count(PGconn *pg,const lp_id *keys,int nkeys,int kind);
/* Up the container index from keys to the files that hold them (read.c): one indexed frontier a level. A holder whose
 * first vertex is the OS's record of a file is that file, and the walk stops there. by = HELD_CONTENT: through every
 * path that holds a node as content, never through a file's record (a name held only as metadata, a file called so, is
 * no occurrence). by = HELD_NAME: through the record only: up from a name to the files whose record holds it, and a file
 * reached through its content is not one. Each node carries the keys below it (bit k: keys[k], for k < 64), propagated
 * up as they arrive, so the lowest node holding a set of keys is their common ancestor. node[k] is keys[k] (the keys are
 * distinct); an edge is parent and child by node index. cap >= 0: a key with more direct holders of a kind than cap is
 * a hub, its bit is set in hub, and its holders of that kind are not walked (cap < 0 walks every key). max_nodes bounds
 * the walk: cut says it stopped there. */
enum { HELD_CONTENT = 0, HELD_NAME = 1 };
typedef struct { lp_id id; uint64_t keys; uint8_t file; } Held;
typedef struct { uint32_t parent, child; uint8_t said; } HeldEdge;   /* said: the child's role in the parent's path (LP_SAID_*) */
typedef struct { Held *node; size_t n; HeldEdge *edge; size_t ne; uint64_t hub; int levels, cut; } HeldUp;
void held_up(PGconn *pg,const lp_id *keys,int nkeys,int by,int cap,int32_t max_nodes,HeldUp *out);
void held_up_free(HeldUp *);
/* The same walk by content, read inside PostgreSQL in one call (laplace_held_files): the files that hold the keys,
 * each with the keys below it (bit k: keys[k], k < 64), under trunk when it is given (NULL: any file); and each file's
 * unit, the lowest node of its content holding all of them, with its path length (constituents, runs counted), its tier
 * (height: a whole file's path is only its record and its content) and how many times each key stands below it
 * (count[k], k < 64). cap and max_nodes as held_up's; *hubs, *levels and *cut as
 * it reports them. The caller frees the files. */
typedef struct { lp_id file, unit; uint64_t keys; int64_t length; int tier; uint64_t count[64]; } HeldFile;
HeldFile *held_in(PGconn *pg,const lp_id *trunk,const lp_id *keys,int nkeys,int64_t cap,int64_t max_nodes,
                  uint64_t *hubs,int *levels,int *cut,size_t *nout);
HeldFile *held_in_scoped(PGconn *pg,const lp_id *scope,int nscope,int scoped,
                  const lp_id *keys,int nkeys,int64_t cap,int64_t max_nodes,
                  uint64_t *hubs,int *levels,int *cut,size_t *nout);
int tier_max(PGconn *pg,const lp_id *ids,int n);
enum { SQL_TEXT=0, SQL_BIN=1, SQL_ID_ARRAY=2, SQL_NULL=3 }; /* binary payload whose element OID binds at execution */
typedef struct { lp_buf b; int binary; } SqlArg;
typedef struct Args { SqlArg *a; size_t cap; int n, used; } Args;                    /* zeroed to begin; args_free when done */
void arg_ids(Args *, const lp_id *ids, size_t n);                     /* a blake3[], in binary */
void arg_text(Args *, const char *s);                                 /* a value as text: the server casts it */
void arg_raw(Args *, const void *bytes, size_t n);                    /* bytes already in the binary form */
SqlArg *arg_slot(Args *, int binary);
void args_reset(Args *);                                              /* empty, its buffers kept for the next statement */
void args_free(Args *);
/* One transport grain, independent of admitted set size. Binary ID arrays
 * have a 20-byte header and one length word per fixed-width identity. */
enum { DB_TRANSPORT_BYTES=1u<<22, DB_ID_WINDOW=(DB_TRANSPORT_BYTES-20)/(sizeof(lp_id)+sizeof(uint32_t)) };
/* A column of a row, as the database sends it in binary. */
static inline const lp_id *col_id(const PGresult *q, int r, int c){ return (const lp_id *)PQgetvalue(q, r, c); }
static inline double col_f64(const PGresult *q, int r, int c){ return lp_be_f64(PQgetvalue(q, r, c)); }
static inline lp_path col_path(const PGresult *q, int r, int c){ return lp_path_of((const uint8_t *)PQgetvalue(q, r, c), (size_t)PQgetlength(q, r, c)); }
static inline lp_rating col_rating(const PGresult *q, int r, int c){ lp_rating x = { col_f64(q, r, c), col_f64(q, r, c + 1), col_f64(q, r, c + 2) }; return x; }
/* A COPY ... FROM STDIN (FORMAT binary) begun on the connection: rows with Native's lp_copy_*, flushed as it fills. */
void copy_open(lp_copy *, PGconn *, const char *sql);
void copy_next(lp_copy *);                                          /* finish this stream and enter the next COPY in the same command */
void copy_close(lp_copy *);                                           /* the trailer, the last flush, the server's answer: exits on a failure */
#include "pg_contract.h"
void arg_form_mask(Args *args, const lp_mask256 *mask);
void arg_form_bounds(Args *args, LpFormFilter filter, bool include_required);

/* ---- a command's options: each its flag, what it holds ('s' a string, 'i' an int, 'u' unsigned, 'l' long long, 'd' a
 * double, 'b' a flag that is there or not, 'v' an int set to val) and where; the list ends with { NULL }. Returns where
 * the command's own arguments begin: at the first that is not one of its options. */
typedef struct { const char *flag; char kind; void *at; int val; } Opt;
int opts(int argc, char **argv, const Opt *o);
typedef lp_vec(lp_id) Ids;
/* A path's constituents in order, its runs written out, into ids: one array kept and refilled row after row. */
static inline size_t path_into(Ids *ids, lp_path p){ size_t n = lp_path_len(p); lp_vec_reserve(ids, n ? n : 1); return ids->n = lp_path_expand(p, ids->v, n); }
/* 32 hexadecimal digits back to the ID, ending the field: 0 when they are not. */
static inline int id_parse(const char *s, lp_id *out){ return lp_id_unhex(s, out) && (s[32] == 0 || s[32] == '\t' || s[32] == '\n'); }

typedef struct {
    char *pathname;
    char *filename;
    char *syntax;
    int   is_file;
} ReaderFileMeta;
void reader_file_meta_free(ReaderFileMeta *m);

/* Entities back to their text: paths fetched one level at a time for every entity at once, expanded here down to tier 0. */
Reader *reader_new(PGconn *pg);
/* Project a staging table onto the same text walker. Supply is called only
 * between walks, when the arena may grow. Nonlocal IDs use a lazy underlying
 * Reader, whose child spans are borrowed for the duration of each walk. */
typedef int (*ReaderSupply)(Reader *,const lp_id *);
typedef Reader *(*ReaderBacking)(void *);
lp_realize_child *reader_stage_children(Reader *,const lp_id *,size_t);
char *reader_staged_text(const lp_tier0_record *,const lp_id *,size_t *,ReaderSupply,ReaderBacking,void *);
/* Borrow a caller-owned diagnostic buffer for fallible reads. On failure
 * discard the complete page and release the reader. */
void reader_error_buffer(Reader *, char *error, size_t capacity);
/* Called once per nonempty transport window, after ROM and cache hits. */
void reader_probe_guard(Reader *, int (*allow)(void *), void *context);
void    reader_free(Reader *);
void    reader_want(Reader *, const lp_id *id);                       /* queue an entity; fetched by the next reader_text */
void    reader_prefetch(Reader *, const lp_id *ids, size_t count, size_t limit); /* selected display prefixes, one shared frontier at a time */
void    reader_prefetch_direct(Reader *, const lp_id *ids, size_t count); /* fetch 1-level direct path children only (zero recursive text expansion) */
typedef struct { lp_id trunk, record; int has_record; } RegisteredWitness;
/* One entry per registration, in query order. The caller frees the array. */
RegisteredWitness *reader_witness_records(Reader *, const PGresult *);
lp_ref  reader_cache_input(Reader *,lp_text *,const uint8_t *,size_t);
void    reader_prefetch_closure(Reader *, const lp_id *ids, size_t count, int max_depth, uint32_t said_skip_mask); /* BFS prefetch of child subtrees skipping said bits */
/* No I/O. False means the set read did not cover this key. A known
 * absent key or virtual codepoint has an empty span. */
int reader_cached_children(Reader *,const lp_id *,const lp_realize_child **,size_t *);
char   *reader_full_text_masked(Reader *,const lp_id *,size_t *,uint32_t said_skip_mask);
char   *reader_full_text(Reader *,const lp_id *,size_t *length);     /* raw byte length, NULL on a missing path */
char   *reader_preview(Reader *,const lp_id *,size_t,size_t *);
char   *reader_text(Reader *, const lp_id *id, size_t limit);         /* its text (malloc'd), cut at limit bytes with an ellipsis */
char   *reader_text_masked(Reader *, const lp_id *id, size_t limit, uint32_t said_skip_mask); /* realize text skipping custom LP_SAID_* bits */
uint64_t reader_trips(const Reader *);                                /* round trips made */
uint64_t reader_render_trips(const Reader *);
int     reader_is_tuple(Reader *, const lp_id *id);
/* Views borrow the packed child arena. Finish prefetching the closure before
 * keeping a view across another lookup. A run cursor costs O(vertices) for
 * traversal and never materializes repeated IDs or discards vertex roles. */
typedef struct {
    const lp_realize_child *v;
    size_t nv, count, at, start;
} ReaderSpan;
size_t reader_span(Reader *,const lp_id *,ReaderSpan *,lp_mask256 *);
const lp_realize_child *reader_occurrence(ReaderSpan *,size_t ordinal);
size_t reader_entry_count(const Reader *);
int reader_entry(const Reader *,size_t index,lp_id *,ReaderSpan *);
const lp_realize_child *reader_children(Reader *, const lp_id *id, size_t *out_n, lp_mask256 *out_mask); /* full raw (id, run, said) children & full path mask */
/* The direct reader stores physical runs. Field indices refer to logical
 * children in the same projection as reader_parts, without expanding runs. */
static inline int reader_part_visible(const lp_realize_child *c){
    return c->said!=LP_SAID_CLAIM && c->said!=LP_SAID_VOICE;
}
int reader_field(Reader *,const lp_id *,size_t arity,size_t ordinal,lp_id *out);
size_t  reader_parts(Reader *, const lp_id *id, lp_id *out, size_t cap); /* an entity's constituents, runs written out; 0 for an atom or nothing recorded */
int     reader_file_meta_many(Reader *, const lp_id *ids, size_t count, ReaderFileMeta *out);
int     reader_file_meta(Reader *, const lp_id *id, ReaderFileMeta *out); /* unwrap file -> metadata -> packaging -> pathname/filename/syntax */

#endif
