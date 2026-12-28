/* Shared scoped evidence reads for construction and lexical projection. */
#ifndef LAPLACE_PROGRAM_EVIDENCE_H
#define LAPLACE_PROGRAM_EVIDENCE_H
#include "program_internal.h"

/* Terminal trust and path conductance have different units. Collect the
 * former by proof identity before evaluating a set of candidates. */
int lp_terminal_proposals(State *, const Field *, Prop *, int);
double lp_terminal_trust(const State *, const Cell *, lp_id);
int lp_terminal_admitted(const State *, const Cell *, lp_id);
int lp_terminal_field(State *, const Field *, const Bits *);

typedef struct {
    lp_id id, a, rel, b;
    double confidence, policy_weight;
    size_t bridge; /* one-based index, zero for a direct claim */
} Strand;
typedef struct { Strand source, peer; } LexicalBridge;
typedef struct {
    lp_id id, role, role_claim, source_id;
    double confidence, lower;
    lp_mask mask;
    const uint8_t *bytes;
    const char *source_label;
    const lp_id *scalars;
    size_t nscalars;
    size_t len, message, sentence;
    int composed, polarity, tier, interrogative, assistant;
    uint8_t ring, person1;
} FrameWord;
typedef lp_vec(FrameWord) FrameWords;
typedef struct FrameInput {
    FrameWords words;
    Ids roots, parents;
    struct LpHistoryIndex *local_index;
    size_t reused, rebuilt;
    int current;
} FrameInput;
typedef lp_vec(Strand) Strands;
typedef struct {
    const Strand *label, *role, *class_link, *mapping;
    int alias;
} RolePath;
typedef struct {
    lp_id word, frame, lu_claim, inherit_claim;
} WordFrame;
typedef struct {
    State *st;
    FrameWord *words;
    const lp_id *schema;
    const lp_bank *upos;
    const lp_highway *hw;
    Strands lemmas, senses, slots, links, predicates, mappings, pairs, annotations;
    lp_vec(LexicalBridge) bridges;
    lp_vec(WordFrame) word_frames;
    lp_id focus_claim;
    lp_vec(RolePath) roles;
    int exhausted, saturated;
    int ring2_target_active;
    lp_id ring2_target_id;
} Evidence;
int lp_program_frame_message(lp_text *,FrameWords *,Ids *,const uint8_t *,size_t,size_t,lp_id *);
int lp_program_history_project(State *,const LpForwardRequest *,FrameInput *);
lp_id lp_program_dialogue_id(State *,const LpForwardRequest *,const FrameInput *);
int lp_program_history_input(State *,const LpForwardRequest *,FrameInput *);
int lp_program_frame_input(Evidence *,FrameInput *);
void lp_program_frame_input_free(FrameInput *);

static inline int eq(lp_id a, lp_id b){ return lp_id_eq(&a, &b); }
static inline int missing(lp_id id){ return eq(id, (lp_id){{0}}); }
static inline uint8_t lp_pf_word_ring(const FrameWord *w){ return (w && w->ring) ? w->ring : LP_RING_USER; }
static inline int lp_pf_premise_word_allowed(const Evidence *e, int occ){
    if (!e || !e->words || occ < 0) return 0;
    uint8_t r = lp_pf_word_ring(&e->words[occ]);
    if (e->ring2_target_active)
        return r == LP_RING_OBSERVED && eq(e->words[occ].source_id, e->ring2_target_id);
    return r != LP_RING_OBSERVED;
}
static inline int lp_pf_person1_compatible(const FrameWord *wa, const FrameWord *wb){
    if (!wa || !wb || !wa->person1 || !wb->person1) return 1;
    uint8_t ra = lp_pf_word_ring(wa), rb = lp_pf_word_ring(wb);
    if (ra != rb) return 0;
    if (ra == LP_RING_OBSERVED && !eq(wa->source_id, wb->source_id)) return 0;
    return 1;
}
static inline lp_id pair_id(lp_id a, lp_id b){
    lp_id parts[2] = {a,b}, id;
    lp_id_compose(parts, 2, &id);
    return id;
}
static inline lp_id triple_id(lp_id a, lp_id r, lp_id b){
    lp_id parts[3] = {a,r,b}, id;
    lp_id_compose(parts, 3, &id);
    return id;
}
static inline int allowed(const Evidence *e, lp_id rel){
    lp_id parts[3] = { {{0}}, rel, {{0}} };
    return head_read(e->st->fw, parts, 3) && strand_weight(e->st->fw, e->st->fw->id.weigh, parts, 3) > 0;
}
static inline int tag(const Evidence *e, int i, unsigned slot){
    const lp_tier0_record *r = lp_highway_at(e->hw, e->upos->list, slot);
    return r && eq(e->words ? e->words[i].role : e->st->role_read[i], r->id);
}
static inline int possible(const Evidence *e, int i, unsigned slot){
    if (e->words) return tag(e,i,slot) || lp_mask_has(e->words[i].mask,e->upos,slot);
    return tag(e, i, slot) || (e->st->has_occ_mask[i] && lp_mask_has(e->st->occ_mask[i], e->upos, slot));
}
static inline int room(Evidence *e){
    if (!e->exhausted && !require_probes(e->st, 1)) e->exhausted = 1;
    return !e->exhausted;
}

/* An indexed probe, batched by operand. Keep the exact claim behind every
 * usable edge. A restricted turn never falls back to global standings. */
static inline void collect(Evidence *e, lp_idmap *keys, const lp_id *rel, Strands *dest){
    State *st = e->st;
    int nk = (int)lp_idmap_count(keys);
    if (!nk || (rel && !allowed(e, *rel)) || !room(e)) return;
    int nh = 0;
    const lp_id *wscope = st->witness_scope;
    int nwscope = st->nwitness_scope, is_scoped = st->witness_scoped;
    if (rel && !st->witness_scoped && st->nlang_witnesses > 0 &&
        st->fw->nframe >= FB_LEMMA + 1 && eq(*rel, st->fw->id.frame[FB_LEMMA])) {
        lp_morph_scope(st, &wscope, &nwscope, &is_scoped);
    }
    Hold *h = holds_relations_scoped(st->pg, lp_idmap_keys(keys), nk, rel,
        wscope, nwscope, is_scoped, &nh);
    st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh;
    for (int i = 0; i < nh; i++) {
        if (!h[i].claim || !h[i].stood || h[i].matches <= 0 || h[i].r.rating <= LP_GLICKO_RATING) continue;
        lp_path p = lp_path_of(h[i].path, (size_t)h[i].path_len);
        if (p.n != 2 && p.n != 3) continue;
        lp_id v[3];
        for (uint32_t j = 0; j < p.n; j++) v[j] = lp_path_id(p, j);
        if (!head_read(st->fw, v, p.n) || (rel && (p.n != 3 || !eq(v[1], *rel)))) continue;
        double w = strand_weight(st->fw, st->fw->id.weigh, v, (int)p.n);
        if (!(w > 0)) continue;
        Strand x = { h[i].entity, v[0], p.n == 3 ? v[1] : (lp_id){{0}}, v[p.n-1],
                     lp_confidence(&h[i].r, st->fw->k), w, 0 };
        lp_push(dest, x);
    }
    holds_free(h, nh);
}
static inline void remember_annotation(Evidence *e,lp_id claim, const lp_rating *rating){
    Strand s={.id=claim,.confidence=lp_confidence(rating,e->st->fw->k),.policy_weight=1};
    lp_push(&e->annotations,s);
}
static inline void probe(Evidence *e, const lp_id *ids, int n, uint8_t *yes){
    State *st = e->st;
    memset(yes, 0, (size_t)n);
    if (!n || !room(e)) return;
    lp_rating *rs = malloc((size_t)n * sizeof *rs);
    standings_of_ids(st->pg, ids, n, st->witness_scope, st->nwitness_scope, st->witness_scoped, rs, NULL, yes);
    st->work.db_probes++; st->trips++;
    for (int i = 0; i < n; i++) {
        if (yes[i]) st->work.rows_scanned++;
        if (!yes[i] || !(rs[i].rating > LP_GLICKO_RATING)) yes[i] = 0;
        else remember_annotation(e,ids[i],&rs[i]);
    }
    free(rs);
}
static inline void probe_conf(Evidence *e, const lp_id *ids, int n, double *conf){
    State *st = e->st;
    for (int i = 0; i < n; i++) conf[i] = 0.0;
    if (!n || !room(e)) return;
    lp_rating *rs = malloc((size_t)n * sizeof *rs);
    uint8_t *yes = malloc((size_t)n);
    const lp_id *wscope = NULL; int nwscope = 0, is_scoped = 0;
    lp_morph_scope(st, &wscope, &nwscope, &is_scoped);
    standings_of_ids(st->pg, ids, n, wscope, nwscope, is_scoped, rs, NULL, yes);
    st->work.db_probes++; st->trips++;
    for (int i = 0; i < n; i++) {
        if (yes[i]) st->work.rows_scanned++;
        if (yes[i] && rs[i].rating > LP_GLICKO_RATING) {
            double c = lp_confidence(&rs[i], st->fw->k);
            if (c > 0.0) {
                conf[i] = c;
                remember_annotation(e, ids[i], &rs[i]);
            }
        }
    }
    free(yes);
    free(rs);
}

static inline const Strand *edge(const Strands *set, lp_id a, lp_id r, lp_id b){
    for (size_t i = 0; i < set->n; i++) {
        const Strand *x = &set->v[i];
        if (eq(x->a,a) && eq(x->rel,r) && eq(x->b,b)) return x;
    }
    return NULL;
}

static inline void write_id(FILE *r,const char *k,lp_id id){
    char h[33]; lp_id_hex(&id,h);
    fprintf(r,",\"%s\":\"%s\"",k,h);
}

#endif
