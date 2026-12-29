#pragma once
#include "program_internal.h"

/* Hold paths borrow the binary result until the entire wave is reduced. */
typedef struct { PGresult *owner; lp_vec(PGresult *) attached; Hold *rows; int n; } EndpointRows;
EndpointRows read_endpoints(State *, const lp_id *, int, bool need_matches);
EndpointRows read_incoming_edges(State *st, const lp_idmap *labels, const lp_idmap *subjects);
EndpointRows read_layer_endpoints(State *, const lp_id *, int, const lp_id *, int, bool, const Ids *);
EndpointRows read_generalize_out(State *, const lp_id *, int);
EndpointRows read_filtered_endpoints(State *, const lp_id *keys, int nk, const lp_id *only_preds, int nonly);
EndpointRows read_subject_predicates(State *, const lp_id *, int, const lp_id *, int);
EndpointRows read_subject_targets(State *, const lp_id *, int, const lp_id *, int, const lp_idmap *);
void catalog_qualifiers(State *, const EndpointRows *);
static inline bool catalog_statement(const Hold *row,lp_claim_parts *p){
    return row->claim && row->stood && row->r.rating>LP_GLICKO_RATING &&
           lp_claim_decode(lp_path_of(row->path,(size_t)row->path_len),p) && p->arity==3;
}
int catalog_time(const State *, const lp_id *, const Bits *, Bits *);
size_t catalog_dates_proof(State *,size_t,const lp_id *);
void catalog_types(State *, Field *, const Bits *);
size_t catalog_append(State *, size_t, lp_id);
EndpointRows read_opposite_endpoints(State *, const lp_id *keys, int nk, const lp_id *goals, int ngoal);
EndpointRows read_equivalences(State *, const lp_id *, int);
EndpointRows read_goal_endpoints(State *, const lp_id *, int, const lp_id *goal);
void release_endpoint_rows(EndpointRows *);

typedef struct { lp_id word, entity; int language, src, claim; } LexicalRow;
typedef struct { LexicalRow *rows; int n; } LexicalRows;
/* The tuple identifies the reading. Its sense claim carries the evidence. */
static inline lp_id lexical_sense_claim(const State *st, const LexicalRow *row){
    lp_id v[3] = {row->word, st->lexical.sense, row->entity}, proof;
    lp_id_compose(v, 3, &proof);
    return proof;
}
LexicalRows read_lexical_rows_langs(State *, const lp_id *concepts, int count, const lp_id *langs, int nlang);
LexicalRows read_lexical_rows(State *, const lp_id *concepts, int count);

typedef struct {
    LexicalRow row;
    lp_id proof;
    lp_rating rating;
    int64_t usage;
    double confidence;
} AttestedReading;
typedef lp_vec(AttestedReading) AttestedReadings;
AttestedReadings read_attested_readings(State *,const lp_id *,int);
int lexicalize_concept(State *,lp_id,AttestedReading *);
void lp_program_language_matches(State *,const lp_id *,size_t,uint8_t *);

/* Store only fields shared by the consumers. The source key is already
 * known. Relation is the second logical operand, including a leading run.
 * Consumers that need interior positions borrow the original packed path. */
typedef struct {
    lp_id to, relation;
    int n, other, property;
    uint32_t rel_deg, src_deg;
    double confidence, weight;
} Endpoint;
typedef struct { Endpoint *rows; int refused; } EndpointBatch;
static inline lp_path endpoint_path(const Hold *row){
    return lp_path_of(row->path,(size_t)row->path_len);
}
EndpointBatch project_endpoints(State *, const lp_id *, int, const Hold *, int, const int *, int, const char *);
void release_endpoints(EndpointBatch *);
void walk_seed_batch(State *, const lp_id *, int, const Hold *, int, const int *, const EndpointBatch *);
