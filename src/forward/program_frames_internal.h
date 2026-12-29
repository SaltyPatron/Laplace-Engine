#ifndef LAPLACE_PROGRAM_FRAMES_INTERNAL_H
#define LAPLACE_PROGRAM_FRAMES_INTERNAL_H
#include "program_evidence.h"

typedef struct {
    int pos, occ;
    const Strand *arg;
    lp_id first, last, marker_claim, marker_tag, marker_source, post_marker;
    double marker_weight;
    int marker_occ;
} Argument;
typedef struct {
    lp_id sense, example;
    const Strand *predicate, *sense_link, *lemma;
    int verb, n, before, passive, sov;
    Argument args[FW_CHAIN];
} Frame;
typedef lp_vec(Frame) Frames;
typedef struct {
    int *word, n, focus, passive, predicate, auxiliary;
    const int *raw_word;
    int raw_count;
    lp_id predicate_id, stem_claim;
    lp_id aux_claim, voice_claim, agent_claim, case_claim;
    lp_id *det_claims;
    int ndet;
} Clause;

typedef struct {
    int occ;
    int clause_idx;
    int is_subject;
} DiscourseAlt;

static inline lp_id clause_pred_id(const Evidence *e, const Clause *c){
    return !missing(c->predicate_id) ? c->predicate_id : (c->predicate >= 0 ? e->words[c->predicate].id : (lp_id){{0}});
}

/* A predicate split across adjacent UAX segments has the same codepoint
 * composition as the recorded form. Build candidates locally from the
 * actual prompt. Each consumed segment must contribute to that stem. */
typedef struct {
    size_t test;
    lp_id stem;
    int clause, start, end;
} Stem;

typedef struct {
    int answer, focus, ambiguous;
    lp_id answer_id;
    Frame premise, query;
    Strands evidence;
    lp_id support[FW_CHAIN*8];
    int nsupport;
    double strength, weakest;
} Solution;

static inline void lp_pf_rely(Solution *m, const Strand *x){
    if (!x) return;
    for (size_t i = 0; i < m->evidence.n; i++) if (eq(m->evidence.v[i].id, x->id)) return;
    lp_push(&m->evidence, *x);
    m->weakest = fmin(m->weakest, x->confidence);
    m->strength = lp_cond_series(m->strength, lp_cond_series(x->confidence, x->policy_weight));
}
static inline void lp_pf_rely_annotation(const Evidence *e, Solution *m, lp_id id){
    if (missing(id)) return;
    for (size_t i = 0; i < e->annotations.n; i++) if (eq(e->annotations.v[i].id, id)) {
        lp_pf_rely(m, &e->annotations.v[i]);
        return;
    }
}
static inline void lp_pf_use_analysis_at(const Evidence *e, Solution *m, const Clause *c, int pred){
    lp_pf_rely_annotation(e, m, c->aux_claim);
    lp_pf_rely_annotation(e, m, c->voice_claim);
    lp_pf_rely_annotation(e, m, c->agent_claim);
    lp_pf_rely_annotation(e, m, c->case_claim);
    /* A copula or independently resolved motion predicate can win even
     * when the clause has no lexical predicate. Cite only that reading. */
    if (pred >= 0)
        lp_pf_rely_annotation(e, m, pred == c->predicate && !missing(c->stem_claim)
                                  ? c->stem_claim : e->words[pred].role_claim);
    for (int i = 0; i < c->ndet; i++) lp_pf_rely_annotation(e, m, c->det_claims[i]);
}
static inline void lp_pf_use_analysis(const Evidence *e, Solution *m, const Clause *c){
    lp_pf_use_analysis_at(e, m, c, c->predicate);
}

void lp_pf_resolve_predicates(Evidence *e, Clause *cs, int nc);
void lp_pf_index_examples(Evidence *e, Clause *clauses, int nc);
void lp_pf_crosswalks(Evidence *e);
void lp_pf_index_roles(Evidence *e, Ids *scratch);
void lp_pf_case_markers(Evidence *e, Frames *patterns, const Clause *cs, int nc);
void lp_pf_role_frames(Evidence *e, const Clause *cs, int nc);
void lp_pf_templates(Evidence *e, Frames *out);
size_t lp_pf_clause_tests(Evidence *e, Clause *c, lp_id *ids);
int lp_pf_analyze(Evidence *e, Clause *c, int question, const lp_id *ids, const uint8_t *ok);
void lp_pf_bind_passives(Evidence *e, Clause *cs, int nc);
int lp_pf_bind_frame(Evidence *e, const Clause *c, const Frame *pattern, Frame *bound);
const Strand *lp_pf_slot_of(const Evidence *e, lp_id sense, lp_id slot);
int lp_pf_try_kinship_graph(Evidence *e, int total, int focus, lp_id *out_word_id, double *out_conf, int *out_ambig);
int lp_pf_try_structural_analogy(Evidence *e, const Clause *cs, int nc, int focus,
                                 const Frames *patterns, const Frames *questions, Solution *out);

#endif
