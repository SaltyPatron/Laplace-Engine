#ifndef LAPLACE_PROGRAM_INTERNAL_H
#define LAPLACE_PROGRAM_INTERNAL_H

#include "query.h"
#include "laplace/highway.h"
#include "laplace/linalg.h"
#include "blake3.h"
#include <arpa/inet.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <string.h>

#include "occurrences.h"

/* Canonical frozen UPOS bank slot indices from Laplace-Native/manifest/slots/upos.tsv */
#define LP_UPOS_SLOT_ADJ   0u
#define LP_UPOS_SLOT_ADP   1u
#define LP_UPOS_SLOT_ADV   2u
#define LP_UPOS_SLOT_AUX   3u
#define LP_UPOS_SLOT_CCONJ 4u
#define LP_UPOS_SLOT_DET   5u
#define LP_UPOS_SLOT_INTJ  6u
#define LP_UPOS_SLOT_NOUN  7u
#define LP_UPOS_SLOT_NUM   8u
#define LP_UPOS_SLOT_PART  9u
#define LP_UPOS_SLOT_PRON  10u
#define LP_UPOS_SLOT_PROPN 11u
#define LP_UPOS_SLOT_PUNCT 12u
#define LP_UPOS_SLOT_SCONJ 13u
#define LP_UPOS_SLOT_VERB  15u
#define LP_UPOS_SLOT_X     16u

#define LP_NOVELTY_DIM 64

extern int lp_program_cli_times;

enum { R_CLAIM, R_FOLLOWS, R_DISCOURSE, R_SCAN, R_CONTAIN, R_LAYER, R_KINDS };
typedef struct {
    int subject, predicate, object;
    int classifier, marker;
    lp_id classifier_entry, classifier_sense, classifier_concept, marker_role;
    lp_id definition, description, activity, phrase;
    lp_id subject_form, object_form, predicate_form, example_form;
    lp_id subject_entry, subject_sense, subtype;
    lp_id object_entry, object_sense, generalization, category_entry, category_sense;
    lp_id membership, example_membership;
} ActivityProof;

/* One-based immutable indices into the turn's taxonomy proof DAG. */
typedef struct {
    size_t prior, source;
    lp_id claim, sense;
    int direction;
} TaxonProof;

typedef struct { size_t previous; lp_id claim; } CatalogProof;
/* Alternatives that bind the same value occupy one immutable list. The
 * subject proof and occurrence positions distinguish homonymous readings. */
typedef struct {
    size_t previous;
    lp_id operand, predicate, label, statement;
    Bits positions;
    size_t dates;
} CatalogBinding;
typedef struct { size_t previous; lp_id claim; int year; bool end,known; } CatalogDate;
typedef struct { int occurrence, year; } YearPosition;

typedef struct {
    lp_id id;
    double force, cost, chain_conf;
    int64_t best_uses;
    uint64_t best_pos;
    Bits support, neg_support, direct_support;
    int routes[R_KINDS];
    lp_id via, rel, claim_id;
    /* The best navigation rating can belong to a different claim from the
     * edge that supported an answer. Never export it as evidence by default. */
    lp_id evidence;
    lp_id binding_claim;
    lp_id trajectory[2];
    /* Concept origins and selected terminal proofs are independent. */
    lp_id origin_claim, origin_sense;
    const ActivityProof *activity_origin, *activity_evidence;
    size_t spec_trace, gen_trace, taxon_origin, taxon_evidence;
    size_t catalog_proof, catalog_bindings;
    lp_id lexical_source, lexical_from, lexical_to, lexical_concept;
    lp_id reading_claim, reading_concept;
    Bits lexical_support, lexical_occs;
    double lexical_conf;
    /* Bidirectional taxonomic provenance for multi-anchor concept intersection
     * and directed subsumption (gen(A) ∩ spec(B) => A <= B). */
    Bits spec_support;
    double spec_conf;
    lp_id spec_claim;
    Bits gen_support;
    double gen_conf;
    lp_id gen_claim;
    Bits trajectory_support, evidence_support;
    double evidence_conf;
    int evidence_predicate;
    lp_rating r;
    int has_r, hub, shared, segment, bridge, tier, lateral_hop, inlang, traj_votes;
    /* Cached entity.mask (upos flags / claim enum) + lossless RAM bitsets of observed
     * lexfile/wnframe claims and posting count for O(1) bank gating & hub filtering. */
    uint64_t mask;
    uint64_t lexfile_bits, wnframe_bits;
    int64_t label_df; /* join planning only */
    uint8_t has_mask;
    /* Unified catalog/label origin metadata (firmware `label_predicate` [E, label|alias, [lang, surf]]). */
    uint8_t label_origin, label_indirect, label_projected, label_primary;
    Bits label_support;
    double label_conf;
    lp_id label_claim;
    /* How this cell was reached, independently of which standing wins. */
    enum { ROUTE_UNSET, ROUTE_PROPERTY, ROUTE_OPEN } onward;
    int layer;
    lp_id first_head, *more_heads;
    size_t nheads, head_capacity;
} Cell;
typedef struct { Cell *c; int n; size_t cap; lp_idmap *m; } Field;
typedef struct { const Hold *row; size_t next; } PredicateHit;
typedef struct { lp_id id; int begin, end; uint8_t tier; } PromptParent;
typedef struct { lp_id id; char *prior; bool projected; } RejectedDecision;
typedef lp_vec(PromptParent) PromptParents;
typedef struct { lp_id id; size_t offset, length; uint8_t tier; unsigned sentence; } PromptSegment;
typedef lp_vec(PromptSegment) PromptSegments;
int lp_program_text_parts(Ctx *,const uint8_t *,size_t,int,Ref *,PromptSegments *,PromptParents *);

/* Parameter-free spider-web conductance algebra in [0, 1]:
 *   series:   a * b  (chained independent steps; costs -ln(c) add)
 *   parallel: 1 - (1 - a) * (1 - b)  (independent parallel strands/witnesses; associative & bounded in [0, 1]) */
static inline double lp_clamp01(double x){
    return !(x > 0.0) ? 0.0 : (x >= 1.0 ? 1.0 : x);
}
static inline double lp_cond_series(double a, double b){
    return lp_clamp01(a) * lp_clamp01(b);
}
static inline double lp_cond_parallel(double a, double b){
    double ca = lp_clamp01(a), cb = lp_clamp01(b);
    return 1.0 - (1.0 - ca) * (1.0 - cb);
}

/* Steering reserves features [56,60) for spectral coordinates. This
 * fixes the projection width, never the number of nodes or edges. */
#define LP_SPEC_FEATURES 4
typedef struct {
    int       ready;
    int       n;
    int       k;
    double    fiedler_gap;
    double    lambda[LP_SPEC_FEATURES];
    double    dom_basin;
    double    basin_pos;
    double    basin_neg;
    int       fiedler_mode;
    lp_idmap *idx_of;
    double   *Y;
} SpectralField;

static inline Cell *cell(Field *f, const lp_id *id){
    if (!f->m) f->m = lp_idmap_new();
    bool fresh;
    size_t i = lp_idmap_put(f->m, id, &fresh);
    if (!fresh) return &f->c[i];
    lp_reserve((void **)&f->c, &f->cap, (size_t)f->n + 1, sizeof(Cell));
    Cell *x = &f->c[f->n++];
    memset(x, 0, sizeof *x);
    x->id = *id;
    x->cost = INFINITY;
    return x;
}
static inline Cell *cell_find(const Field *f, const lp_id *id){
    int64_t i = lp_idmap_find(f->m, id);
    return i < 0 ? NULL : &f->c[i];
}
/* Election counts distinct predicates. Steering folds those very same
 * IDs in first-observation order. Keep a singleton in the cell itself so
 * adding one relation per reached ID needs no per-cell allocation. */
static inline const lp_id *cell_head(const Cell *x, size_t i){
    return i ? &x->more_heads[i-1] : &x->first_head;
}
static inline void cell_note_head(Cell *x, const lp_id *rel){
    for (size_t i=0; i<x->nheads; i++)
        if (lp_id_eq(cell_head(x,i),rel)) return;
    if (!x->nheads) {
        x->first_head=*rel;
    } else {
        if (!x->more_heads) {
            x->head_capacity=1;
            x->more_heads=lp_alloc(sizeof *x->more_heads);
        }
        lp_reserve((void **)&x->more_heads,&x->head_capacity,x->nheads,sizeof *x->more_heads);
        x->more_heads[x->nheads-1]=*rel;
    }
    x->nheads++;
}
static inline void field_free(Field *f){
    for (int i=0;i<f->n;i++) lp_free(f->c[i].more_heads);
    lp_free(f->c);
    lp_idmap_free(f->m);
    memset(f, 0, sizeof *f);
}

/* Occurrence ranges are half open, in original prompt coordinates. */
typedef enum { LP_SPAN_WINDOW, LP_SPAN_ALTERNATIVE, LP_SPAN_ANCHOR, LP_SPAN_PARENT, LP_SPAN_PACKED } SpanSource;
typedef struct { lp_id id; int begin,end; SpanSource source; } PromptWindow;
typedef struct { int slot,begin,end; SpanSource source; } SpanAddress;
typedef struct {
    lp_id id;
    Bits support, native_starts, window_starts, alternative_starts;
    int start, length, flat;
    SpanSource source;
} PromptOperand;

typedef struct {
    const Firmware *fw; PGconn *pg; Reader *rd; lp_text *c;
    const DbReadCounts *read_counts;
    DbReadCounts read_start;
    Lexicalization lexical;
    lp_vec(ActivityProof *) activities;
    lp_vec(TaxonProof) taxon;
    lp_vec(CatalogProof) catalog;
    lp_vec(CatalogBinding) bindings;
    lp_idmap *catalog_dates;
    lp_vec(CatalogDate) boundaries;
    lp_vec(YearPosition) years;
    lp_idmap *registered_sources, *testimony_scope, *path_testimony;
    lp_idmap *occurrence_keys; /* identity and form variants -> all matching prompt positions */
    lp_idmap *witness_positions; /* position masks for directed evidence, including spans */
    lp_idmap *terminal_confidence; /* scoped by this turn's witness selection */
    lp_idmap *predicate_ends; /* endpoints joined against non-saturated prompt predicates during EXPAND */
    lp_vec(PredicateHit) predicate_hits;
    Ids missing_predicates; /* Unread middles must be joined to each layer's eligible operands. */
    lp_idmap *forms; /* witnessed alternate handle -> prompt occurrence bits */
    lp_id prompt, handle, program_id;
    const uint8_t *prompt_text; size_t prompt_len;
    OccPool *pool;
    lp_id *occ; int nocc; double *role; int *composed;
    int8_t *polarity;
    lp_id *role_read, *role_claim, *role_arc; double *role_confidence;
    double *role_lower, *role_tied, *role_upper, *possible_weight;
    int roles_resolved;
    Ids disc;
    size_t stored_start, stored_count;
    uint8_t *stored_assistant;
    Ids traj; int ntraj, path_error;
    uint64_t scan_depth_stops;
    Bits open;
    Bits predicate_obligations;
    uint64_t trips;
    uint64_t admitted;
    uint64_t refused;
    uint8_t seed[32];
    int npos;
    Ids pass, emitted, emitted_claims, binding_claims, emitted_parts;
    lp_id *lang; size_t lang_cap; int nlang;
    lp_id *source_lang; size_t source_lang_cap; int nsource_lang;
    Bits source_lang_support;
    lp_id source_lang_claim;
    double source_lang_conf;
    lp_id *target_lang; size_t target_lang_cap; int ntarget_lang;
    Bits target_lang_support;
    lp_id target_lang_claim;
    double target_lang_conf;
    /* SQL bigint stays 64-bit on LLP64 hosts, including in receipts. */
    int64_t *df, df_max; int df_ready;
    lp_idmap **walk_visits; uint64_t walk_steps, walk_homes; int walk_read;
    lp_idmap *walk_am; struct Adj_ *walk_adj; size_t walk_acap; int walk_nadj;
    lp_vec(lp_idmap *) context_maps;
    lp_idmap **ctx; int *ctx_n, *ctx_hub; lp_idmap *ctx_all; int ctx_total;
    lp_idmap *heads, *ctx_obs, *internal_heads, *pred_bridge;
    lp_vec(RejectedDecision) ooda_rejected;
    const lp_id *witness_scope; int nwitness_scope, witness_scoped;
    lp_id *lang_witnesses; int nlang_witnesses;
    const lp_envelope *envelope; lp_work_counters work; double t_start_s;
    double *salience, max_salience; LpSalienceRow *salience_rows; int nsalience;
    bool unary_normalization;
    double *info_bits, max_info_bits;
    int64_t substrate_total;
    lp_id *owned_witness_scope;
    SpectralField spectral;
    int spectral_error;
    size_t *occ_off, *occ_len;
    unsigned *sentence;
    uint8_t *occ_tier, prompt_tier;
    int64_t *df_exact;
    lp_id *occ_lower; int *has_occ_lower;
    uint8_t *occ_interrogative;
    uint64_t *occ_mask; uint8_t *has_occ_mask;
    uint8_t *oov_occ;
    /* Canonical parents retain their own nesting and half-open segment ranges. */
    PromptParents parents;
    PromptOperand *spans;
    lp_vec(PromptWindow) windows;
    lp_vec(SpanAddress) span_addresses;
    lp_idmap *span_present, *entity_masks;
    lp_vec(Bits) span_readings;
    size_t span_cap; int nspans;
    FILE *trace_out;
} State;

static inline size_t taxon_append(State *st, size_t prior, size_t source, lp_id claim, lp_id sense, int direction){
    lp_push(&st->taxon, ((TaxonProof){prior,source,claim,sense,direction}));
    return st->taxon.n;
}

static inline void lp_morph_scope(const State *st, const lp_id **w, int *nw, int *scoped){
    if (st->witness_scoped) {
        *w = st->witness_scope; *nw = st->nwitness_scope; *scoped = 1;
    } else if (st->nlang_witnesses > 0) {
        *w = st->lang_witnesses; *nw = st->nlang_witnesses; *scoped = 1;
    } else {
        *w = NULL; *nw = 0; *scoped = 0;
    }
}

/* Observation sources can supply code and case material but cannot
 * contribute an independent vote on a factual proposition. */
static inline bool lp_witness_selected(const State *st,const lp_id *source,const lp_id *selectors,int n){
    const RegisteredWitness *w=st->registered_sources ? lp_idmap_lookup(st->registered_sources,source) : NULL;
    for (int i=0;i<n;i++)
        if (lp_id_eq(source,selectors+i) || (w && w->has_record && lp_id_eq(&w->record,selectors+i))) return true;
    return false;
}
static inline bool lp_observation_source(const State *st,const lp_id *source){
    return lp_witness_selected(st,source,st->fw->observation_witness_id,st->fw->nobservation_witness);
}
bool lp_program_testimony_scope(State *st,const lp_id **ids,int *count,int *scoped);
void lp_program_testimony_paths(State *st,lp_idmap *paths);
const lp_idmap *lp_program_witnesses(State *st);
void lp_program_positions(State *st, int count);
void lp_program_positions_free(State *st);
static inline int position_words(const State *st){
    return st->nocc / 64 + (st->nocc % 64 != 0);
}

/* One batch indexes prompt occurrences at nonnegative positions. Negative
 * positions encode prompt (-1), discourse (-2), spans (-3-i) and then case
 * variants. Both ends use the finalized span count for this turn. */
static inline int case_slot_base(const State *st){ return 3 + st->nspans; }

/* Classify predicate heads once per batch, independently of traversal. */
void lp_index_internal_heads(State *st, const Hold *holds, int count);
static inline int internal_head(const State *st, const lp_id *id){
    return st->internal_heads && lp_idmap_find(st->internal_heads, id) >= 0;
}

static inline int lp_ordered_evidence(const Cell *x, lp_id proof){
    return x && x->traj_votes >= 2 && lp_id_eq(&proof, &x->trajectory[0]) &&
        !lp_id_eq(&proof, &(lp_id){{0}}) && !lp_id_eq(&x->trajectory[1], &(lp_id){{0}}) &&
        !lp_id_eq(&proof, &x->trajectory[1]);
}

/* The preferred navigation edge need not be an answer source. */
static inline lp_id lp_answer_attribution(const Cell *x, lp_id terminal){
    if (x && lp_id_eq(&terminal, &(lp_id){{0}}) && !lp_ordered_evidence(x, x->evidence)) return x->evidence;
    return terminal;
}

typedef struct {
    Bits positions, span, exact_positions;
    size_t first, count; /* ordered operand readings in State.span_readings */
    int first_exact; /* one-based, zero when only a span or alternate form */
} WitnessPositions;
void lp_index_span_readings(State *st, lp_idmap *map, int slot);
static inline WitnessPositions *position_entry(lp_idmap *map, const lp_id *id){
    bool fresh;
    WitnessPositions *entry = lp_idmap_get(map, id, &fresh);
    if (fresh) memset(entry, 0, sizeof *entry);
    return entry;
}
static inline lp_idmap *index_witness_positions(State *st){
    lp_idmap *map = lp_idmap_sized(sizeof(WitnessPositions));
    for (int i=0; i<st->nocc; i++) {
        WitnessPositions *entry = position_entry(map, &st->occ[i]);
        if (!entry->first_exact) entry->first_exact=i+1;
        bit_set(st->pool,&entry->exact_positions,i);
        if (!st->composed[i] || !(st->role[i] > 0.0) || st->polarity[i] < 0) continue;
        bit_set(st->pool, &entry->positions,i);
        if (st->has_occ_lower[i]) bit_set(st->pool, &position_entry(map,&st->occ_lower[i])->positions,i);
    }
    for (int i=0; i<st->nspans; i++) lp_index_span_readings(st,map,i);
    /* COUPLE probes the root independently of its interior spans. An
     * attested edge whose operand is that exact composition witnesses its
     * positive positions, including repeated words. A different container
     * that happens to contain those words cannot match this handle. */
    if (st->nocc>1 && st->prompt_tier>0) {
        WitnessPositions *root=position_entry(map,&st->prompt);
        for (int i=0;i<st->nocc;i++)
            if (st->composed[i] && st->role[i]>0.0 && st->polarity[i]>=0)
                bit_set(st->pool,&root->span,i);
        root->first=st->span_readings.n;
        root->count=1;
        lp_push(&st->span_readings,root->span);
    }
    return map;
}

/* Match packed operands against a frozen index. One vertex satisfies at
 * most one repeated word position, or its recorded multi-position span. */
typedef struct { const lp_id *ids; size_t count; lp_path packed; } TupleRuns;
static inline TupleRuns tuple_ids(const lp_id *ids, size_t n){ return (TupleRuns){.ids=ids,.count=n}; }
static inline TupleRuns tuple_packed(lp_path path){ return (TupleRuns){.packed=path,.count=path.n}; }
static inline lp_id tuple_key(TupleRuns t, size_t i){ return t.ids ? t.ids[i] : lp_path_id(t.packed,i); }
static inline size_t tuple_repeats(TupleRuns t, size_t i){ return t.ids ? 1 : lp_path_run(t.packed,i); }
static inline int tuple_support_runs(const State *st, const lp_id *target, const lp_id *via,
                                     TupleRuns tuple, Bits *covered){
    int linked = 0;
    *covered = (Bits){0};
    if (!st->witness_positions) return 0;
    for (size_t p = 0; p < tuple.count; p++) {
        lp_id key = tuple_key(tuple,p);
        if (lp_id_eq(&key,target)) continue;
        const WitnessPositions *entry = lp_idmap_lookup(st->witness_positions,&key);
        if (!entry) continue;
        size_t left = tuple_repeats(tuple,p);
        size_t next=0;
        while (left--) {
            int taken = 0;
            for (int w=0; w<position_words(st); w++) {
                uint64_t remaining = bit_word(&entry->positions, w) & ~bit_word(covered, w);
                if (!taken && remaining) {
                    bit_write(st->pool, covered, w, bit_word(covered, w) | (remaining & (0 - remaining)));
                    taken = 1;
                    break;
                }
            }
            /* A repeated phrase consumes one eligible interval per run. */
            while (!taken && next < entry->count) {
                const Bits *part=&st->span_readings.v[entry->first+next++];
                if (bit_count_and(covered,part)==bit_count_and(part,part)) continue;
                bit_union(st->pool,covered,part);
                taken=1;
            }
            if (!taken) break;
            if (lp_id_eq(&key,via)) linked=1;
        }
    }
    return linked;
}
static inline int tuple_support(const State *st, const lp_id *target, const lp_id *via,
                                const lp_id *tuple, size_t n, Bits *covered){
    return tuple_support_runs(st,target,via,tuple_ids(tuple,n),covered);
}

/* A lookup key can occur on both sides of a negation. Navigation preserves
 * both sets. Only tuple_support_runs can consume them as answer evidence. */
static inline void lp_route_positions(const State *st, Cell *x, Bits hits, const Bits *negative,
                                      int flip, int direct){
    if (!bit_any(&hits)) return;
    Bits neg={0};
    if (bit_count_and(&hits,negative)){
        neg=hits;
        bit_intersect(st->pool,&neg,negative);
        bit_clear(st->pool,&hits,&neg);
    }
    const Bits *positive=flip ? &neg : &hits;
    bit_union(st->pool,&x->support,positive);
    bit_union(st->pool,&x->neg_support,flip ? &hits : &neg);
    if (direct) bit_union(st->pool,&x->direct_support,positive);
}

/* Keep coverage attached to one eligible edge. Accumulated navigation
 * votes cannot add coverage to the testimony used for attribution. */
static inline int retain_tuple_support(const State *st, Cell *x, lp_id claim, int predicate,
                                        double confidence, Bits covered){
    int coverage = bit_count_and(&covered, &st->open);
    int previous = bit_count_and(&x->evidence_support, &st->open);
    if (coverage < previous || (coverage == previous && predicate < x->evidence_predicate)) return 0;
    if (coverage == previous && predicate == x->evidence_predicate &&
        (confidence < x->evidence_conf || (confidence == x->evidence_conf &&
         memcmp(claim.b, x->evidence.b, sizeof claim.b) >= 0))) return 0;
    x->binding_claim = (lp_id){{0}};
    x->activity_evidence = NULL;
    x->taxon_evidence = 0;
    x->catalog_proof = 0;
    x->lexical_source = x->lexical_to = (lp_id){{0}};
    x->evidence = claim;
    x->evidence_support = covered;
    x->evidence_predicate = predicate;
    x->evidence_conf = confidence;
    return 1;
}

static inline void note_run_evidence(const State *st, Cell *x, lp_id claim, lp_id via, lp_id rel,
                                      int lateral, int predicate, double confidence, TupleRuns tuple){
    if (lateral || internal_head(st, &rel) || !(confidence > 0.0)) return;
    Bits covered;
    if (!tuple_support_runs(st, &x->id, &via, tuple, &covered) && !predicate) return;
    retain_tuple_support(st, x, claim, predicate, confidence, covered);
}

static inline void note_tuple_evidence(const State *st, Cell *x, lp_id claim, lp_id via, lp_id rel,
                                      int lateral, int predicate, double confidence,
                                      const lp_id *tuple, size_t n){
    note_run_evidence(st,x,claim,via,rel,lateral,predicate,confidence,tuple_ids(tuple,n));
}

static inline void note_evidence(const State *st, Cell *x, lp_id claim, lp_id via, lp_id rel,
                                 int lateral, int predicate, double confidence){
    const lp_id path[] = {via, rel};
    note_tuple_evidence(st, x, claim, via, rel, lateral, predicate, confidence, path, 2);
}

static inline double lp_obligation_mass(const State *st, const Bits *support, const Bits *open){
    double s = 0;
    for (int w=0; w<position_words(st); w++) {
        uint64_t m = bit_word(support, w) & bit_word(open, w);
        while (m) {
            int b = __builtin_ctzll(m), idx = w * 64 + b;
            s += (idx < st->nocc && st->role[idx] > 0.0) ? st->role[idx] : 1.0;
            m &= m - 1;
        }
    }
    return s;
}

static inline int lp_owed(const State *st, const Bits *support, const Bits *open){
    return (int)(lp_obligation_mass(st, support, open) * 1000 + 0.5);
}

static inline int lp_reading_of(const lp_highway *h, const lp_id *id, int *list, uint32_t *slot){
    /* record_of and lp_highway_contains use the same active by-ID index.
     * An absent ID cannot occur in any individual list. */
    if (!lp_highway_contains(h,id)) return 0;
    for (size_t l = 0; l < h->nlists; l++) {
        int bank = 0;
        for (size_t k = 0; k < h->nbanks; k++) bank |= h->bank[k].list == &h->list[l];
        if (bank) continue;
        int64_t s = lp_highway_slot(h, &h->list[l], id);
        if (s >= 0) { *list = (int)l; *slot = (uint32_t)s; return 1; }
    }
    return 0;
}

/* The same bytes can identify a surface, a grammatical tag and a concept.
 * Structural recognition uses lp_reading_of. Only concept namespaces can
 * bind an occurrence or supply a semantic crosswalk in the forward pass. */
static inline int32_t lp_concept_stratum(const lp_list *l){
    int32_t s = lp_highway_list_stratum(l->name);
    if (s == LP_STRATUM_FRAME || s == LP_STRATUM_SYNSET ||
        (s == LP_STRATUM_INTERLINGUAL && strcmp(l->name, "language") != 0)) return s;
    return LP_STRATUM_UNCLASSIFIED;
}

static inline int lp_concept_reading(const lp_highway *h, const lp_id *id, int *list, uint32_t *slot){
    if (!lp_highway_contains(h, id)) return 0;
    int best = -1;
    int32_t authority = LP_STRATUM_UNCLASSIFIED;
    for (size_t i = 0; i < h->nlists; i++) {
        const lp_list *l = &h->list[i];
        int32_t s = lp_concept_stratum(l);
        if (!s || (best >= 0 && s >= authority)) continue;
        int64_t at = lp_highway_slot(h, l, id);
        if (at < 0) continue;
        best = (int)i;
        *slot = (uint32_t)at;
        authority = s;
        if (s == LP_STRATUM_INTERLINGUAL) break;
    }
    if (best < 0) return 0;
    *list = best;
    return 1;
}

static inline double draw(const State *st, uint32_t a, uint32_t b, uint32_t c){
    blake3_hasher h; blake3_hasher_init(&h); blake3_hasher_update(&h, st->seed, 32);
    uint32_t v[3] = { a, b, c }; blake3_hasher_update(&h, v, sizeof v);
    uint8_t o[8]; blake3_hasher_finalize(&h, o, 8);
    uint64_t x; memcpy(&x, o, 8);
    return (double)(x >> 11) * 0x1.0p-53;
}
static inline int envelope_hit(State *st){
    /* Reconcile at every budget check, including the final receipt.
     * Charge a logical projection equally on a cache hit or a transfer. */
    if (st->read_counts) {
        if(st->read_counts->failed)st->path_error=1;
        st->work.db_probes=st->read_counts->probes-st->read_start.probes;
        st->work.rows_scanned=st->read_counts->rows-st->read_start.rows;
    }
    st->work.wall_us = (uint64_t)((now() - st->t_start_s) * 1e6);
    return st->spectral_error || st->path_error || st->work.truncated || (st->envelope && lp_work_exceeded(st->envelope, &st->work) != LP_LIMIT_NONE);
}
/* A local call without an explicit resource contract uses the firmware's
 * search policy. Explicit API and tenant envelopes are passed through. */
static inline lp_envelope lp_default_turn_envelope(void){
    /* No caller contract means no second hop, emission or time policy.
     * The selected firmware still specifies the search and output scope. */
    return lp_envelope_preset(LP_ENVELOPE_UNLIMITED);
}
/* A depth allowance is inclusive. Testing the next required crossing
 * avoids truncating a search that finished exactly at the allowance. */
static inline int require_depth(State *st, uint32_t depth){
    if (!st->envelope || !st->envelope->max_hops || depth<=st->envelope->max_hops) return 1;
    if (!st->work.truncated) {
        st->work.truncated=1;
        st->work.exhausted_reason=LP_LIMIT_HOPS;
    }
    return 0;
}
static inline int can_spend_probes(State *st, uint64_t need){
    if (envelope_hit(st)) return 0;
    if (st->envelope && st->envelope->max_db_probes > 0 &&
        need > st->envelope->max_db_probes - st->work.db_probes) return 0;
    return 1;
}
/* Coordinate batches can be entirely local, or require several transport
 * windows. Count the actual calls before spending the next probe. */
static inline int program_coords(State *st, const lp_id *ids, int n, double *out, uint8_t *has){
    if (envelope_hit(st)) { if (n>0) memset(has,0,(size_t)n); return 0; }
    uint64_t budget = UINT64_MAX, rows = 0;
    if (st->envelope && st->envelope->max_db_probes) {
        uint64_t max = st->envelope->max_db_probes;
        budget = max > st->work.db_probes ? max - st->work.db_probes : 0;
    }
    int probes = coords_bounded(st->pg, ids, n, out, has, budget, &rows);
    if (probes < 0) {
        st->work.truncated=1;
        st->work.exhausted_reason=LP_LIMIT_DB_PROBES;
        return 0;
    }
    st->work.rows_scanned += rows;
    st->trips += (uint64_t)probes;
    st->work.db_probes += (uint64_t)probes;
    return 1;
}
/* Optional probes can be skipped. If required evidence would exceed the
 * envelope, stop before the read and record why even at the exact ceiling. */
static inline int require_probes(State *st, uint64_t need){
    if (can_spend_probes(st, need)) return 1;
    if (st->work.truncated || st->path_error || st->spectral_error) return 0;
    int reason = lp_work_exceeded(st->envelope, &st->work);
    st->work.truncated = 1;
    st->work.exhausted_reason = reason == LP_LIMIT_NONE ? LP_LIMIT_DB_PROBES : reason;
    return 0;
}
static inline PGresult *call_st(State *st, LpSqlId id, Args *a){
    st->trips++; st->work.db_probes++;
    PGresult *r = db_call(st->pg, id, a);
    if (r) st->work.rows_scanned += (uint64_t)PQntuples(r);
    else st->path_error=1;
    return r;
}
/* The firmware selects predicate IDs. A structural label may describe a
 * witnessed relation without being a realizable answer in its own right. */
static inline int head_read(const Firmware *fw, const lp_id *v, size_t n){
    if (lp_tuple_middle_any(v, n, fw->id.refuse, (size_t)fw->nrefuse_predicate)) return 0;
    return !fw->nonly_predicate || lp_tuple_middle_any(v, n, fw->id.only, (size_t)fw->nonly_predicate);
}
/* Firmware-declared sense & gloss predicates (zero hardcoded English relation names in C). */
static inline int is_lexical_sense_rel(const State *st, const lp_id *rel){
    if (!st || !rel) return 0;
    if (st->lexical.np > 0 && lp_id_eq(rel, &st->lexical.sense)) return 1;
    if (st->fw) {
        for (int u = 0; u < st->fw->nup; u++) if (lp_id_eq(rel, &st->fw->id.up[u])) return 1;
        if (st->fw->nsense_predicate > 0 && lp_id_eq(rel, &st->fw->id.sense_rel[0])) return 1;
    }
    return 0;
}
/* Keep all directed readings allowed by the current firmware and
 * witness scope. No spelling transformation creates a form edge. */
static inline void lp_program_index_occurrences(State *st){
    st->occurrence_keys=lp_idmap_sized(sizeof(Bits));
    for (int j=0; j<st->nocc; j++) {
        for (int v=0; v<=!!st->has_occ_lower[j]; v++) {
            bool fresh;
            Bits *positions=lp_idmap_get(st->occurrence_keys,v?&st->occ_lower[j]:&st->occ[j],&fresh);
            if (fresh) memset(positions,0,sizeof *positions);
            if (st->composed[j]) bit_set(st->pool, positions,j);
        }
    }
    st->witness_positions=index_witness_positions(st);
}

static inline Bits lp_open_unknowns(const State *st){
    Bits unknown={0};
    for (int i=0;i<st->nocc;i++)
        if (st->composed[i] && st->oov_occ[i] && st->polarity[i]>=0 && bit_test(&st->open,i))
            bit_set(st->pool,&unknown,i);
    return unknown;
}

/* A new joint path can add support only for its actual vertices and the
 * attested forms they index. Preserve all direct, span and discourse hits
 * even if their cells have not acquired a standing yet. A missing count
 * or a scoped reading cannot prove absence from the whole substrate. */
static inline Bits lp_unreachable_by_joint(const State *st,const Field *fd){
    Bits pending={0};
    if (!st->df_ready || st->witness_scoped) return pending;
    pending=lp_open_unknowns(st);
    if (!bit_any(&pending)) return pending;
    for (int i=0;i<st->nocc;i++){
        if (!bit_test(&pending,i)) continue;
        if (st->df_exact[i]!=0 || st->df[i]!=0 || st->has_occ_lower[i] || st->has_occ_mask[i]) {
            int w=i>>6;
            bit_write(st->pool,&pending,w,bit_word(&pending,w)&~(UINT64_C(1)<<(i&63)));
        }
    }
    if (st->forms)
        for (size_t i=0;bit_any(&pending) && i<lp_idmap_count(st->forms);i++)
            bit_clear(st->pool,&pending,lp_idmap_at(st->forms,i));
    for (int z=0;bit_any(&pending) && z<fd->n;z++){
        bit_clear(st->pool,&pending,&fd->c[z].support);
        bit_clear(st->pool,&pending,&fd->c[z].neg_support);
    }
    return pending;
}
static inline void lp_program_note_form_gated(State *st, const Hold *h, const lp_id *tuple, size_t n, double best_lemma_conf){
    const Firmware *fw = st->fw;
    if (n != 3 || fw->nsense_predicate <= 2 || !h->claim || !h->stood ||
        h->matches <= 0 || !(h->r.rating > LP_GLICKO_RATING) ||
        !lp_id_eq(&tuple[1],&fw->id.sense_rel[2]) || lp_id_eq(&tuple[0],&tuple[2]) ||
        !head_read(fw,tuple,n)) return;
    /* When a word already has a settled Glicko-2 consensus lemma (e.g.
     * [Holmes, lemma, Holmes] with lower bound > 1500), reject single-witness
     * uncertain outliers (e.g. WSD named-entity placeholder [Holmes, lemma, person]
     * at conf=0.085) so unrelated class labels never alias proper nouns. */
    if (best_lemma_conf >= 0.5 && lp_confidence(&h->r, fw->k) < best_lemma_conf * 0.5) return;
    /* Only subject positions establish this directed reading. */
    const Bits *subject=lp_idmap_lookup(st->occurrence_keys,&tuple[0]);
    if (!subject || !bit_count_and(subject,subject)) return;
    if (!st->forms) st->forms=lp_idmap_sized(sizeof(Bits));
    bool fresh;
    Bits *forms=lp_idmap_get(st->forms,&tuple[2],&fresh);
    if (fresh) *forms=*subject;
    else bit_union(st->pool, forms, subject);
}
static inline void lp_program_note_form(State *st, const Hold *h, const lp_id *tuple, size_t n){
    lp_program_note_form_gated(st, h, tuple, n, 0.0);
}
static inline int lp_program_form_match(const State *st, int occurrence, const lp_id *word){
    if (lp_id_eq(&st->occ[occurrence],word) ||
        (st->has_occ_lower[occurrence] && lp_id_eq(&st->occ_lower[occurrence],word))) return 1;
    const Bits *b = st->forms ? lp_idmap_lookup(st->forms,word) : NULL;
    return b && bit_test(b, occurrence);
}
static inline int is_gloss_rel(const State *st, const lp_id *rel){
    if (!st || !rel) return 0;
    if (st->lexical.has_gloss && lp_id_eq(rel, &st->lexical.gloss)) return 1;
    if (st->fw) {
        for (int i = 0; i < st->fw->ngloss_predicate; i++) {
            if (lp_id_eq(rel, &st->fw->id.gloss_rel[i])) return 1;
        }
    }
    return 0;
}
/* A declared property describes its subject. Its value may still answer
 * a question or be named directly. The restriction belongs to this
 * directed assignment, never the identity or its global posting count. */
static inline int lp_property_edge(const Firmware *fw,const lp_highway *hw,
                                   const lp_id *subject,const lp_id *rel,size_t n,int other,TupleRuns tuple){
    if (!fw->nproperty || n<2 || other<=0 || (size_t)other>=n) return 0;
    for (int i=0;i<fw->nproperty/2;i++) {
        size_t pos=fw->slot[i].position;
        if (fw->slot[i].binary) {
            if (n!=2 || !tuple.count) continue;
            lp_id value=tuple_key(tuple,tuple.count-1);
            if (!lp_id_eq(&fw->slot[i].predicate,&value)) continue;
        } else if (!pos) {
            if (n!=3 || other!=2 || !lp_id_eq(&fw->slot[i].predicate,rel)) continue;
        } else if ((size_t)other<pos) continue; /* Every field after the typed axis, including interior values. */
        if (!fw->slot[i].any_subject && lp_highway_slot(hw,fw->slot[i].subjects,subject)<0) continue;
        if (!pos) return i+1;
        /* Axis ordinals are logical and one-based. A repeated packed
         * vertex can span the tested position without being expanded. */
        for (size_t v=0;v<tuple.count;v++) {
            size_t run=tuple_repeats(tuple,v);
            if (pos>run) { pos-=run; continue; }
            lp_id id=tuple_key(tuple,v);
            if (lp_highway_slot(hw,fw->slot[i].axis,&id)>=0) return i+1;
            break;
        }
    }
    return 0;
}
/* A record can end at its typed axis with no following values. In that
 * case the last vertex is the tag itself. The same ID in a different
 * position or on an untyped subject retains its independent routes. */
static inline int lp_property_endpoint(const Firmware *fw,const lp_highway *hw,
                                       const lp_id *subject,const lp_id *rel,size_t n,int other,TupleRuns tuple){
    if (other<=0 || (size_t)other+1!=n || !tuple.count) return 0;
    /* The packed role on a directed binary assignment denotes a composite
     * value. Reserve its own incidence key beyond the declared property
     * rules. A predicate-bearing arrival or a named origin remains open. */
    if (n==2 && !tuple.ids && lp_path_said(tuple.packed,tuple.count-1)==LP_SAID_TUPLE)
        return fw->nproperty/2+1;
    if (!fw->nproperty) return 0;
    int rule=lp_property_edge(fw,hw,subject,rel,n,other,tuple);
    if (rule) return rule;
    for (int i=0;i<fw->nproperty/2;i++) {
        if (fw->slot[i].position!=n) continue;
        lp_id tag=tuple_key(tuple,tuple.count-1);
        if (lp_highway_slot(hw,fw->slot[i].axis,&tag)>=0 &&
            lp_highway_slot(hw,fw->slot[i].subjects,subject)>=0) return i+1;
    }
    return 0;
}
static inline void lp_note_onward(Cell *cell,int lateral,int property){
    if (!lateral && cell->onward!=ROUTE_OPEN)
        cell->onward=property ? ROUTE_PROPERTY : ROUTE_OPEN;
}
static inline int lp_prompt_first(const State *st, const lp_id *id){
    const WitnessPositions *entry=lp_idmap_lookup(st->witness_positions,id);
    return entry ? entry->first_exact-1 : -1;
}
static inline int is_lateral_hop_rel(const State *st, const lp_id *rel){
    if (!st || !rel || !st->fw) return 0;
    if (lp_prompt_first(st,rel)>=0) return 0;
    if (st->fw->nlateral_relation > 0) {
        for (int i = 0; i < st->fw->nlateral_relation; i++) {
            if (lp_id_eq(rel, &st->fw->id.lateral[i])) return 1;
        }
    }
    return 0;
}
static inline int is_specialize_rel(const State *st, const lp_id *rel){
    if (!st || !rel || !st->fw) return 0;
    for (int i = 0; i < st->fw->nspecialize_relation; i++)
        if (lp_id_eq(rel, &st->fw->id.specialize[i])) return 1;
    return 0;
}
static inline int is_generalize_rel(const State *st, const lp_id *rel){
    if (!st || !rel || !st->fw) return 0;
    for (int i = 0; i < st->fw->ngeneralize_relation; i++)
        if (lp_id_eq(rel, &st->fw->id.generalize[i])) return 1;
    return 0;
}
static inline int is_attribute_predicate_rel(const State *st, const lp_id *rel){
    if (!st || !rel || !st->fw) return 0;
    for (int i = 0; i < st->fw->nattribute_predicate; i++)
        if (lp_id_eq(rel, &st->fw->id.attribute[i])) return 1;
    return 0;
}
static inline int is_neg_rel(const State *st, const lp_id *rel){
    if (!st || !st->fw || !rel) return 0;
    for (int i = 0; i < st->fw->nnegate_relation; i++)
        if (lp_id_eq(&st->fw->id.negate_relation[i], rel)) return 1;
    return 0;
}
static inline int lp_is_negate_op_occ(const State *st, int i){
    if (!st || !st->fw || i < 0 || i >= st->nocc) return 0;
    for (int k = 0; k < st->fw->nnegate; k++)
        if (lp_id_eq(&st->occ[i], &st->fw->id.negate[k])) return 1;
    return 0;
}
static inline int is_language_rel(const State *st, const lp_id *rel){
    if (!st || !rel) return 0;
    if (st->fw) {
        for (int i = 0; i < 2; i++)
            if (st->fw->language[i][0] && lp_id_eq(rel, &st->fw->id.language[i])) return 1;
    }
    for (int i = 0; i < st->lexical.neq; i++)
        if (lp_id_eq(rel, &st->lexical.eq[i])) return 1;
    return 0;
}
static inline int is_activity_rel(const State *st, const lp_id *rel){
    if (!st || !st->fw || !rel) return 0;
    for (int i = 0; i < st->fw->nactivity; i++)
        if (lp_id_eq(rel, &st->fw->id.activity[i])) return 1;
    return 0;
}
static inline lp_id lp_metadata_tag(lp_text *c){
    static _Thread_local int init = 0;
    static _Thread_local lp_id tag = { { 0 } };
    if (!init) {
        tag = lp_text_decompose(c, (const uint8_t *)"compiled reference binding v1", 29, NULL, NULL).id;
        init = 1;
    }
    return tag;
}
static inline int lp_is_metadata_path(const lp_id *tag, const uint8_t *path, size_t path_len){
    if (!path || !path_len) return 0;
    lp_path p = lp_path_of(path, path_len);
    if (p.n == 0) return 0;
    if (lp_path_said(p, 0) == LP_SAID_METADATA) return 1;
    if (p.n == 2 && lp_path_said(p, 0) == LP_SAID_TUPLE) return 1;
    lp_id first = lp_path_id(p, 0);
    return lp_id_eq(&first, tag);
}
static inline int lp_is_internal_metadata_path(lp_text *c, const uint8_t *path, size_t path_len){
    lp_id tag=lp_metadata_tag(c);
    return lp_is_metadata_path(&tag,path,path_len);
}
/* Use the same layout rule as laplace_salience for observations, prior
 * messages and recoupling. A symbol can carry information without being
 * a lexical word. CRLF is one composite UAX segment. */
static inline int lp_program_crlf(const lp_id *id){
    static _Thread_local lp_id crlf;
    static _Thread_local int ready;
    if (!ready) {
        lp_id pair[2];
        lp_id_codepoint('\r',pair);
        lp_id_codepoint('\n',pair+1);
        lp_id_compose(pair,2,&crlf);
        ready=1;
    }
    return lp_id_eq(id,&crlf);
}
static inline int lp_program_content_id(const lp_id *id){
    int64_t cp=lp_tier0_codepoint(T0,id);
    return cp<0 ? !lp_program_crlf(id) : !lp_is_separator_cp(lp_flags_map(NULL),(uint32_t)cp);
}
/* A structured relational claim [subj, rel, obj] carries a content predicate
 * at logical position 1 and never interleaves bare separator atoms between
 * words like an attested prose sentence ("Pure Evil is What's..."). */
static inline int lp_ids_is_prose_sequence(const lp_id *v, size_t n){
    if (n < 3) return 0;
    if (!lp_program_content_id(&v[1])) return 1;
    if (n >= 4) {
        const lp_layout *fl = lp_flags_map(NULL);
        for (size_t i = 1; i + 1 < n; i++) {
            int64_t cp = lp_tier0_codepoint(T0, &v[i]);
            if (cp >= 0 && lp_is_separator_cp(fl, (uint32_t)cp)) return 1;
        }
    }
    return 0;
}
static inline int lp_path_is_prose_sequence(lp_path p){
    if (p.n < 3) return 0;
    lp_id v1 = lp_path_id(p, 1);
    if (!lp_program_content_id(&v1)) return 1;
    if (p.n >= 4) {
        const lp_layout *fl = lp_flags_map(NULL);
        for (size_t i = 1; i + 1 < p.n; i++) {
            lp_id vi = lp_path_id(p, i);
            int64_t cp = lp_tier0_codepoint(T0, &vi);
            if (cp >= 0 && lp_is_separator_cp(fl, (uint32_t)cp)) return 1;
        }
    }
    return 0;
}
/* UAX #29 lexical word test over Tier-0 flags across all scripts. */
static inline int lp_is_uax29_word_atom_id(const lp_id *id){
    int64_t cp = lp_tier0_codepoint(T0, id);
    if (cp < 0) return !lp_program_crlf(id);
    const lp_layout *fl = lp_flags_map(NULL);
    if (!fl) return 0;
    const lp_field *alpha = lp_flags_field(fl, "Alphabetic");
    if (alpha && lp_flags_get(fl, (uint32_t)cp, alpha)) return 1;
    const lp_field *gc = lp_flags_field(fl, "General_Category");
    int32_t nd = gc ? lp_flags_value(fl, gc, "Nd") : -1;
    return (gc && nd >= 0 && lp_flags_get(fl, (uint32_t)cp, gc) == (uint32_t)nd) ? 1 : 0;
}
static inline void pass_add(State *st, const lp_id *id){
    if (!lp_program_content_id(id)) return;
    lp_push(&st->pass,*id);
}
static inline double lp_mean_composed_role(const State *st){
    if (!st || st->nocc <= 0) return 0.0;
    double sum = 0.0;
    int cnt = 0;
    for (int i = 0; i < st->nocc; i++) {
        if (st->composed[i] && st->role[i] > 0.0) { sum += st->role[i]; cnt++; }
    }
    return cnt > 0 ? (sum / (double)cnt) : 0.0;
}
/* A clause-initial attested interrogative (PronType=Int at sentence start or
 * immediately following CCONJ/ADP/PUNCT, never a metalinguistic mention after a
 * lexical verb/AUX such as "Define where") asks which participant or role to
 * project rather than naming a literal entity that must appear inside a claim. */
static inline int lp_occ_is_interrogative_head(const State *st, int i){
    if (!st || i < 0 || i >= st->nocc || !st->composed[i] ||
        !st->occ_interrogative || !st->occ_interrogative[i]) return 0;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_bank *upos = hw ? lp_highway_bank(hw, "upos") : NULL;
    const lp_tier0_record *cconj = upos && upos->list ? lp_highway_at(hw, upos->list, LP_UPOS_SLOT_CCONJ) : NULL;
    const lp_tier0_record *adp = upos && upos->list ? lp_highway_at(hw, upos->list, LP_UPOS_SLOT_ADP) : NULL;
    const lp_tier0_record *punct = upos && upos->list ? lp_highway_at(hw, upos->list, LP_UPOS_SLOT_PUNCT) : NULL;
    for (int k = i - 1; k >= 0 && st->sentence[k] == st->sentence[i]; k--) {
        if (!st->composed[k]) continue;
        if ((cconj && lp_id_eq(&st->role_read[k], &cconj->id)) ||
            (punct && lp_id_eq(&st->role_read[k], &punct->id)))
            break;
        if (adp && lp_id_eq(&st->role_read[k], &adp->id)) continue;
        return 0;
    }
    return 1;
}
/* The occurrence weight already incorporates the firmware's role,
 * information and context evidence. A second threshold derived from its
 * neighbours can erase an operand when an unrelated word changes. */
static inline int lp_independent_anchor_occ(const State *st,int i){
    if (!st || i < 0 || i >= st->nocc || !st->composed[i] || !(st->role[i] > 0.0)) return 0;
    if (lp_occ_is_interrogative_head(st, i)) return 0;
    return bit_test(&st->predicate_obligations, i) || !st->fw || st->role[i]>=st->fw->salience_floor;
}
static inline int lp_is_anchor_occ(const State *st, int i, double mean_role){
    (void)mean_role;
    if (lp_independent_anchor_occ(st,i)) return 1;
    if (lp_occ_is_interrogative_head(st, i)) return 0;
    return st && st->fw && i>=0 && i<st->nocc && st->composed[i] && st->role[i]>0.0 &&
           st->possible_weight && st->possible_weight[i]>=st->fw->salience_floor;
}
static inline int visits(const State *st, const lp_id *id, int o){
    if (!st->walk_visits || (unsigned)o >= (unsigned)st->nocc) return 0;
    lp_idmap *by_id = st->walk_visits[o];
    int64_t i = lp_idmap_find(by_id, id);
    return i < 0 ? 0 : (int)*lp_idmap_value(by_id, (size_t)i);
}
static inline int beside(const State *st, int i, const lp_id *id){
    if (!st->ctx[i]) return 0;
    int64_t k = lp_idmap_find(st->ctx[i], id);
    return k < 0 ? 0 : (int)*lp_idmap_value(st->ctx[i], (size_t)k);
}
typedef struct {
    int matched, negated;
    Bits sup, nsup;
    double pull, frechet;
} PredBridgeHit;

static inline int lp_match_predicate_runs(const State *st, TupleRuns tuple, Bits *sup_out, Bits *nsup_out, double *pull_io){
    int hit = 0;
    for (size_t p = 0; p < tuple.count; p++) {
        size_t run=tuple_repeats(tuple,p), ends=(p==0)+(p+1==tuple.count);
        if (run<=ends) continue;
        lp_id key=tuple_key(tuple,p);
        const Bits *positions=lp_idmap_lookup(st->occurrence_keys,&key);
        if (positions) {
            /* Repeated contributions to the pull are order-sensitive. Only
             * membership tests are idempotent. Preserve every numeric fold. */
            size_t repeats=pull_io ? run-ends : 1;
            while (repeats--) for (int w=0; w<position_words(st); w++) {
                for (uint64_t live=bit_word(positions, w); live; live&=live-1) {
                    int j=64*w+__builtin_ctzll(live);
                    if (!(st->role[j]>0.0)) continue;
                    if (st->polarity[j]<0) { if (nsup_out) bit_set(st->pool, nsup_out,j); }
                    else if (sup_out) bit_set(st->pool, sup_out,j);
                    if (pull_io) *pull_io=lp_cond_parallel(*pull_io,st->role[j]);
                    hit=1;
                }
            }
        } else if (st->pred_bridge) {
            const PredBridgeHit *bh = lp_idmap_lookup(st->pred_bridge, &key);
            if (bh && bh->matched) {
                if (sup_out) bit_union(st->pool, sup_out, &bh->sup);
                if (nsup_out) bit_union(st->pool, nsup_out, &bh->nsup);
                if (pull_io && bh->pull > 0.0) *pull_io = lp_cond_parallel(*pull_io, bh->pull);
                hit = 1;
            }
        }
    }
    return hit;
}

static inline int lp_match_prompt_predicate_occ(const State *st, const lp_id *v, size_t n, Bits *sup_out, Bits *nsup_out, double *pull_io){
    if (!st || !v || n < 3) return 0;
    return lp_match_predicate_runs(st,tuple_ids(v,n),sup_out,nsup_out,pull_io);
}

typedef struct { lp_id id; double d; lp_id *v; int nv; } Curve;
typedef struct { long strands; double force; Bits support; } HeadStat;
typedef struct { lp_id id, path; int64_t times; int len; } Next;
typedef struct {
    lp_id to, entity, relation;
    double w, cumulative;
    uint32_t arity, position;
    int tag;
    uint32_t property; /* stable rule, independent of each walk's transient slot index */
} Hop_;
typedef struct Adj_ { Hop_ *h; int n; size_t cap; int complete, indexed; } Adj;
void lp_program_walk_index(Adj *);

enum { P_FOLLOW, P_CHAIN, P_SHAPE, P_BOUND, P_COMPUTED };
enum { CH_STRAND, CH_WALK, CH_BESIDE };
typedef struct {
    lp_id id;
    lp_id chain_claim, ordered_path, lexical_concept;
    int kind, grounds, cont;
    double conf, force, path_cost;
    int64_t meeting_df, target_df, source_uses;
    uint64_t best_pos;
    int64_t times;
    int occ, agree;
    long cooc, walk;
    Bits by[3];
    double shape;
    size_t heads, bindings, binding_proof;
    int inlang, lexical;
} Prop;

static inline int lp_verified_follow(const Prop *p){
    return p->kind==P_FOLLOW && p->times>0 && p->cont>0 &&
           !lp_id_eq(&p->ordered_path,&(lp_id){{0}});
}
/* The trajectory length excludes the proposed successor. Only prompt
 * ordinals inside the matched suffix can be discharged by this step. */
static inline Bits lp_follow_positions(const State *st,int length,int matched){
    Bits covered={0};
    if (matched<=0 || matched>length) return covered;
    for (int i=length-matched;i<st->nocc;i++)
        if (bit_test(&st->open,i)) bit_set(st->pool,&covered,i);
    return covered;
}

/* A projection from an attested construction keeps the local participant
 * distinct from the corpus example. No new testimony is written. */
typedef struct {
    int active, ordinal;
    Prop proposal;
    const char *reason;
    int prior_stored, attested_surface;
    lp_id polar_lexical_claim, polar_explanation;
    int ring2_tainted;
    lp_id ring2_source_id;
    Ids operation_claims;
    char *prior_answer;
    size_t prior_length;
} FrameProjection;
void lp_program_history_admit(State *,const LpForwardRequest *,lp_id,const char *,size_t);
void lp_program_history_free(struct LpHistoryIndex *);
struct FrameInput;
FrameProjection lp_program_discover(State *,const LpForwardRequest *);
FrameProjection lp_program_frames(State *, struct FrameInput *, int stored, FILE *);
static inline int lp_has_open_adv_interrogative(const State *st, const lp_highway *hw){
    if (!st || !st->occ_interrogative || !hw) return 0;
    const lp_bank *upos = lp_highway_bank(hw, "upos");
    const lp_tier0_record *adv = upos && upos->list ? lp_highway_at(hw, upos->list, LP_UPOS_SLOT_ADV) : NULL;
    if (!adv) return 0;
    for (int i = 0; i < st->nocc; i++) {
        if (st->composed[i] && bit_test(&st->open, i) &&
            st->occ_interrogative[i] && lp_id_eq(&st->role_read[i], &adv->id))
            return 1;
    }
    return 0;
}
FrameProjection lp_program_order(State *, FILE *);
FrameProjection lp_program_observation(State *,const Hold *,int,FILE *);
FrameProjection lp_program_self_identity(State *, const LpForwardRequest *);
FrameProjection lp_program_epistemic(State *, const LpForwardRequest *, const Field *);
FrameProjection lp_program_reply(State *, const struct FrameInput *, Field *, const Hold *, int, const lp_idmap *, const int *, FILE *);
void lp_program_role_vote(const Firmware *, int, lp_id, const lp_rating *, lp_id *, lp_id *, double *, double *, double *, double *);

typedef struct { int cell, occ, list; uint32_t slot; } Cand;
typedef struct { int ncand, choice, level, capped; double score; } Bind;
typedef struct { const lp_highway *h; Cand *cand; int nc, *first; } Readings;

#define resolve_roles lp_program_resolve_roles
#define resolve_salience lp_program_resolve_salience
#define resolve_polarity lp_program_resolve_polarity
#define contextual_salience_lift lp_program_contextual_salience_lift
#define layer_round lp_program_layer_round
#define heads_say lp_program_heads_say
#define couple lp_program_couple
#define couple_ingest_holds lp_program_couple_ingest_holds
#define shape_measured lp_program_shape_measured
#define follows lp_program_follows
#define shape_near lp_program_shape_near
#define walk_seed_holds lp_program_walk_seed_holds
#define context lp_program_context
#define beside_grounds lp_program_beside_grounds
#define langs_of lp_program_langs_of
#define resolve_prompt_langs lp_program_resolve_prompt_langs
#define chain_from lp_program_chain_from
#define state_free lp_program_state_free

/* program_resolve.c */
void resolve_roles(State *st);
void lp_program_window_masks(State *,const lp_id *,size_t,lp_mask *,uint8_t *);
void lp_program_collect_spans(State *st);
int lp_program_packed_spans(State *st, lp_idmap *keys, const Hold *h, int n);
const lp_bank *lp_program_candidate_roles(State *st, const lp_highway *hw,
    const lp_id *ids, int n, lp_mask *masks);
size_t lp_program_decompose(State *st, Ctx *ctx, const uint8_t *text, size_t bytes, Ref *root);
int resolve_salience(State *st);
void resolve_polarity(State *st);
void contextual_salience_lift(State *st, const Field *fd);
void lp_program_roles_fallback(State *st, const Hold *h, int nh, const lp_id *keys, const int *key_to_occ, int nk);
typedef struct { bool known, matches; } WordLanguage;
void word_languages(State *st, const lp_id *w, int n, WordLanguage *out);
void lp_program_posting_stats(State *,const lp_id *,size_t,lp_mask *,uint8_t *,LpPostingStats *);
void lp_program_entity_masks(State *,const lp_id *,size_t,lp_mask *,uint8_t *);
void expand_lang_equivalences(State *st, lp_id **langs, size_t *cap, int *nlang);
void lp_program_resolve_lang_witnesses(State *st, bool need_lexical);
void resolve_prompt_langs(State *st, Field *fd);
void state_free(State *st);
void lp_program_join_claims(State *, Field *, const Hold *, int, const lp_idmap *, const int *);
int lp_program_case_key(State *, int, int, lp_id *);

/* program_couple.c / program_shape.c / program_follows.c */
static inline LpFormFilter program_form(const Firmware *fw){
    return (LpFormFilter){fw->min_tier,fw->max_tier,
        fw->nrequire_mask ? &fw->id.require_mask_bits : NULL,
        fw->nforbid_mask ? &fw->id.forbid_mask_bits : NULL};
}

static inline bool hold_passes_fw_filters(const Firmware *fw,const Hold *h){
    if (fw->min_tier>0 && h->tier<fw->min_tier) return false;
    if (fw->max_tier>0 && (h->tier<0 || h->tier>fw->max_tier)) return false;
    if (!fw->nrequire_mask && !fw->nforbid_mask) return true;
    if (!h->has_mask) return false;
    for(int w=0; w<LP_MASK256_WORDS; w++){
        uint64_t required=fw->id.require_mask_bits.w[w];
        if ((h->form.w[w]&required)!=required || (h->form.w[w]&fw->id.forbid_mask_bits.w[w])) return false;
    }
    return true;
}
typedef enum { COUPLE_ALL, COUPLE_SCAN, COUPLE_STRANDS } CoupleProjection;
PGresult *lp_program_couple_query(State *,const lp_id *,int,int,CoupleProjection);
typedef enum { LP_SOURCE_PROMPT, LP_SOURCE_SHAPE } LpInputSource;
enum { LP_INPUT_COMPLETE=0, LP_INPUT_SATURATED=1, LP_INPUT_CONTEXT=2, LP_INPUT_UNPROBED=3 };
static inline bool lp_input_probed(int status){
    return status==LP_INPUT_COMPLETE || status==LP_INPUT_SATURATED;
}
ForwardHolders lp_program_inputs(State *,const lp_id *,int,int *,int,LpInputSource);
void lp_program_prepare_sources(const State *,const lp_id *,int,int *,LpInputSource);
int lp_program_shape_measured(State *st, const lp_id *ids, int n, const int *occ_of, const Hold *h0, int nh0, Curve **result);
int couple(State *st, Field *fd, const lp_id *ids, int n, const int *occ_of, int kind, Curve *near, int keep);
bool lp_first_claim_credit(lp_strmap *credited, const lp_id *source, const lp_id *claim);
void couple_ingest_holds(State *st, Field *fd, const Hold *h, int nh, const int *hub, const lp_id *keys, const int *of, int nk, const int *occ_of, int kind);
int lp_program_couple_labels(State *st, Field *fd, const lp_highway *hw);
int lp_program_couple_concepts(State *st, Field *fd, const lp_highway *hw);
void lp_program_prepare_predicate_bridge(State *st, const lp_id *rels, size_t nrels);
int lp_program_resolve_predicate_rels(State *st, const Field *fd, lp_idmap *out_rels);
int lp_program_codepoint_frechet_eq(const uint8_t *a, size_t na, const uint8_t *b, size_t nb, double *frechet_out);
FrameProjection lp_program_polar(State *st, Field *fd, const lp_highway *hw, FILE *receipt_out,
                                 const Hold *rows, int nrows);
void lp_program_couple_joint_anchors(State *st, Field *fd,
                                    lp_idmap *probed, const int *hub, const Hold *rows, int nrows);
int lp_program_relation_words(State *,const Field *,const lp_highway *,const int *,const uint8_t *,
                              int,int,int,const lp_idmap *,const lp_idmap *,lp_idmap **);
int lp_program_couple_dag_context(State *st, Field *fd, lp_idmap *probed, const int *hub,
                                  const Hold *rows, int nrows, const LpForwardRequest *req);
void lp_program_context_fill(State *st, int from, int to, const int *at, int nk, const Hold *h, int nh, const int *hub, const lp_id *keys);
int lp_program_joint_first(const State *, Bits, Bits *, Bits *, int *);
bool lp_program_suffix_plan(const State *, Bits, int *first);
uint64_t lp_program_record_place(const Hold *,const lp_id *,const lp_id *);
int lp_program_suffix_counts(lp_idmap *,lp_path,lp_id,int,const lp_id *,const uint8_t *,int,int,Ids *);
int follows(State *st, Next **result, int first);
void lp_program_shape_proposals(State *,Prop *,int);
int shape_near(State *st, const lp_id *ids, int n, Curve **result);
int lp_program_shape_relax(State *st, Field *fd, lp_idmap *distances, const Bits *target_occ,
                           const Hold *form_rows, int nform_rows);
void context(State *st, int from, int to);
int beside_grounds(const State *st, int i, const lp_id *id);

/* program_session.c */
Ref lp_program_session_handle(const char *user, const char *session, Ref *who);
Claim *lp_program_session_turns(PGconn *pg, const Firmware *fw, const lp_id *handle, int *nturn, int *ordinal);
struct Retrieval;
void lp_program_receipt_resolve(FILE *R, const lp_id *firmware_id, const lp_id *program_id, const lp_id *prompt, const lp_id *response, const char *user, const char *session, int ordinal, int nturn, const State *st, const struct Retrieval *batch);
void lp_program_receipt_obligations(FILE *, int, const State *, const Bits *, const Bits *,
                                    const Bits *, const Cell *, const Prop *, int, int, double, double);
void lp_program_receipt_step(FILE *R, const State *st, int step, const char *kind, const Prop *sel, const lp_id *claim, const lp_id *attribution, const Cell *cell, const char *text);
void lp_program_receipt_realize(FILE *R, const lp_id *firmware_id, const lp_id *program_id, const lp_id *decision_id, const char *text, const char *disposition);
void lp_program_receipt_witnessed(FILE *R, const lp_id *turn, const lp_id *response, int ordinal, unsigned long long entities);
void lp_program_receipt_unwitnessed(FILE *R, const lp_id *turn, int held, const char *reason);
lp_id lp_program_compute_program_id(lp_text *c, const lp_id *prompt, const lp_id *firmware_id, const lp_id *handle, int ordinal);

typedef struct { lp_id concept, definition, description; double confidence; } Description;
double lp_program_alignment(State *, const lp_id *, const Bits *, Bits *);
void lp_program_activities(State *, Field *, const lp_highway *, Bits, const Description *, size_t);
int lp_program_activity_possible(State *,const lp_highway *,Bits);
void lp_program_predicate_obligations(State *,const lp_highway *);
int lp_program_lexical_coverage(const State *,const Field *,Bits);
/* program_layer.c */
void lp_layer_sort_cells(const State *st, const Field *fd, const Cell **sorted);
lp_idmap *lp_layer_predicate_ends(State *,const lp_idmap *,const int *,const Hold *,int,Ids *);
int layer_round(State *st, Field *fd, int round, lp_idmap *heads_out);
int lp_program_layer_round_sliced(State *st, Field *fd, int round, lp_idmap *heads_out, const Bits *target_occ);
void heads_say(State *st, lp_idmap *hm, const char *label);
void walk_seed_holds(State *st, const lp_id *keys, int nk, const Hold *hh, int nh, const int *hub);
void lp_program_walk(State *st, int from, int to);
int chain_from(State *st, const lp_id *word, const lp_id *reading, lp_id *answer, ClaimStanding *last);
void lp_spectral_edge(lp_strmap *pairs,int a,int b,double contribution);
void lp_spectral_solve(State *st,lp_idmap *nodes,lp_strmap *pairs);
void lp_spectral_field_build(State *st, const Field *fd);
void lp_spectral_field_free(SpectralField *sf);
double lp_spectral_commute_cond(const SpectralField *sf, const lp_id *a, const lp_id *b);
double lp_spectral_basin_align(const SpectralField *sf, const lp_id *id);

/* program_orient.c */
void lp_program_apply_refuse_witness_scope(State *st);
void lp_program_scan(State *st, Field *fd, const lp_id *centre, int nc, const Bits *req_ops, int coordinated);
void lp_program_readings_build(State *st, Field *fd, Bind *bind, Readings *R);
int lp_program_orient(State *st, Field *fd, Bind *bind, const Readings *R, int *nambig);

/* program_steer.c */
void lp_program_set_elect_ctx(const Firmware *fw);
void lp_program_weigh_prop(const State *st, const Field *fd, const lp_highway *hw, const Bits *content_mask, int multi_anc_prompt, Prop *p);
void lp_program_prefetch_proposals(const State *, const Field *, Prop *, size_t, lp_id *);
int lp_program_elect(const void *a, const void *b);
int lp_program_tied_before(const Prop *x, const Prop *y, const Firmware *fw, int stop_key);
int lp_program_cannot_tell(const Prop *x, const Prop *y, const Firmware *fw);
void lp_program_append_out(char **out, size_t *outn, const char *tx, int is_follow, int combine_clauses);
int lp_program_is_prompt_echo(const uint8_t *prompt_text, size_t prompt_len, const char *tx, size_t tl, int is_follow);
int lp_program_should_stop_enough(int sel_is_follow, int require_anchors, double rem, double owed0, double enough, int open_anchors);
int lp_program_continue_proposals(const State *, const Field *, Prop *, int, Bits, int);
int lp_program_format_claim_clause(const char *via_tx, const char *rel_tx, const char *val_tx, char *buf, size_t cap);
int lp_program_joint_proposals(const State *st, const Field *fd, Prop *pp, int np, Bits anchors);

int lp_program_prompt_anchors_coordinated(const State *st, const lp_highway *hw, int first_anc, int last_anc);
int lp_program_anchors_coordinated(const State *st, const void *hw_ptr);
int lp_program_is_realizable_id(const State *st, const lp_highway *hw, const lp_id *id);
int lp_program_is_raw_uri_artifact(const char *tx, size_t tl, const uint8_t *prompt_text, size_t prompt_len);
const char *lp_program_answer_exclusion(const State *, const lp_highway *, const Cell *);
void lp_program_receipt_watch(const LpForwardRequest *, const State *, const Field *,
                              const char *, int, const Hold *, int, const Prop *, int);
void lp_program_receipt_frontier(FILE *, const State *, const Field *, const lp_highway *, const Bind *);
int lp_program_is_realizable_answer_cell(const State *st, const lp_highway *hw, const Cell *x);
int lp_program_is_lexical_tuple_id(const State *st, const lp_highway *hw, const lp_id *id);
int lp_program_build_prop_novelty_vec(const State *st, const Field *fd, const Prop *p, double out[LP_NOVELTY_DIM]);
double lp_program_novelty_qr_residual(const double *basis_Q, int n_basis, const double v[LP_NOVELTY_DIM]);
void lp_program_novelty_qr_append(double *basis_raw, double *basis_Q, int *n_basis, const double v[LP_NOVELTY_DIM]);

#endif
