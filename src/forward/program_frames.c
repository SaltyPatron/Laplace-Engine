#include "program_frames_internal.h"
#include <unicode/uchar.h>

/* Keep mandatory claims in series, once per distinct ID. Re-entering a
 * mapping through another example is not independent corroboration. */
#define rely lp_pf_rely
#define rely_annotation lp_pf_rely_annotation
#define use_analysis lp_pf_use_analysis
static void use_frame(Evidence *e,Solution *m,const Frame *f){
    rely(m,f->predicate); rely(m,f->lemma); rely(m,f->sense_link);
    if (f->sense_link->bridge) {
        const LexicalBridge *b=e->bridges.v+f->sense_link->bridge-1;
        rely(m,&b->source); rely(m,&b->peer);
    }
    for (int i=0;i<f->n;i++) {
        const Argument *a=&f->args[i];
        rely(m,lp_pf_slot_of(e,f->sense,a->arg->rel));
        rely(m,a->arg);
        if (!missing(a->marker_claim)) {
            rely_annotation(e,m,a->marker_claim);
            rely_annotation(e,m,a->marker_tag);
            for (size_t j=0;j<e->links.n;j++)
                if (eq(e->links.v[j].id,a->marker_source)) rely(m,&e->links.v[j]);
        }
    }
}
static void use_role(Solution *m,const RolePath *p){
    rely(m,p->label);
    m->support[m->nsupport++]=p->label->id;
    if (p->role) {
        rely(m,p->role); rely(m,p->class_link); rely(m,p->mapping);
        m->support[m->nsupport++]=p->class_link->id;
        m->support[m->nsupport++]=p->mapping->id;
        m->support[m->nsupport++]=p->role->id;
    }
}
static int has_alias(const Evidence *e,lp_id slot){
    for (size_t k=0;k<e->roles.n;k++)
        if (e->roles.v[k].alias && eq(e->roles.v[k].label->a,slot)) return 1;
    return 0;
}
static int bridge(const Evidence *e,lp_id a,lp_id b,const RolePath **left,const RolePath **right){
    int aa=has_alias(e,a), ab=has_alias(e,b);
    for (size_t i=0;i<e->roles.n;i++) {
        const RolePath *x=&e->roles.v[i];
        if (x->alias!=aa || !eq(x->label->a,a)) continue;
        for (size_t j=0;j<e->roles.n;j++) {
            const RolePath *y=&e->roles.v[j];
            if (y->alias!=ab || !eq(y->label->a,b) || !eq(x->label->b,y->label->b)) continue;
            if (x->alias && y->alias) continue;
            if (*left && !eq((*left)->label->b,x->label->b)) return 0;
            if (!*left || lp_cond_series(x->label->confidence,y->label->confidence)>
                          lp_cond_series((*left)->label->confidence,(*right)->label->confidence)) {
                *left=x; *right=y;
            }
        }
    }
    return *left!=NULL;
}
static void unify(Evidence *e, const Frame *p, const Frame *q, int focus, const Clause *cs,int nc,Solution *out){
    if (!lp_pf_premise_word_allowed(e, p->verb)) return;
    int cross=!eq(p->sense,q->sense), linked=0;
    Solution match={.answer=-1,.focus=focus,.premise=*p,.query=*q,.strength=1,.weakest=1};
    unsigned used=0;
    for (int j=0;j<q->n;j++) {
        const Argument *want=&q->args[j];
        int hole=want->occ==focus, at=-1;
        const RolePath *via=NULL,*label=NULL;
        for (int i=0;i<p->n;i++) {
            if ((used>>i)&1) continue;
            const Argument *have=&p->args[i];
            if (!hole && (!lp_pf_person1_compatible(&e->words[want->occ], &e->words[have->occ]) ||
                          !eq(e->words[want->occ].id,e->words[have->occ].id))) continue;
            lp_id a=have->arg->rel,b=want->arg->rel;
            const RolePath *l=NULL,*r=NULL;
            if (cross) {
                if (!bridge(e,a,b,&l,&r)) continue;
            } else if (p->sov && q->sov && !missing(have->post_marker) && !missing(want->post_marker)) {
                /* In scrambling SOV clauses sharing the same predicate sense,
                 * overt case postpositions govern argument alignment. */
                if (!eq(have->post_marker,want->post_marker)) continue;
            } else if (!eq(a,b)) continue;
            if (at>=0) goto discard;
            at=i; via=l; label=r;
        }
        if (at<0) goto discard;
        used|=1u<<at;
        if (hole) match.answer=p->args[at].occ;
        if (via && label) {
            linked |= via->alias || label->alias;
            use_role(&match,via); use_role(&match,label);
        }
    }
    if (match.answer<0 || (q->n<2 && !(q->passive && q->n==1 && !cross)) || (cross && !linked)) goto discard;
    rely_annotation(e,&match,e->focus_claim);
    for (int k=0;k<nc;k++) if (cs[k].predicate==p->verb || cs[k].predicate==q->verb)
        use_analysis(e,&match,&cs[k]);
    use_frame(e,&match,p);
    use_frame(e,&match,q);
    int same_bridged_answer = (out->answer >= 0 && out->answer == match.answer &&
                               p->sense_link->bridge && out->premise.sense_link->bridge &&
                               (eq(out->premise.sense, out->query.sense) == !cross));
    if (out->answer>=0 && (!eq(e->words[out->answer].id,e->words[match.answer].id) ||
                           (!eq(out->premise.sense,p->sense) && !same_bridged_answer))) {
        out->ambiguous=1;
        goto discard;
    }
    if (!out->ambiguous && (out->answer<0 || match.strength>out->strength)) {
        lp_vec_free(&out->evidence);
        *out=match;
        return;
    }
discard:
    lp_vec_free(&match.evidence);
}

static void write_frame(FILE *r,const Evidence *e,const char *name,const Frame *f){
    fprintf(r,",\"%s\":{\"predicate_index\":%d",name,f->verb);
    write_id(r,"sense",f->sense);
    write_id(r,"sense_claim",f->sense_link->id);
    if (f->sense_link->bridge) {
        const LexicalBridge *b=e->bridges.v+f->sense_link->bridge-1;
        write_id(r,"source_lexical_claim",b->source.id);
        write_id(r,"peer_lexical_claim",b->peer.id);
    }
    if (f->lemma) write_id(r,"lemma_claim",f->lemma->id);
    write_id(r,"example",f->example);
    write_id(r,"predicate_claim",f->predicate->id);
    fputs(",\"arguments\":[",r);
    for (int i=0;i<f->n;i++) {
        const Argument *a=&f->args[i];
        fprintf(r,"%s{\"index\":%d,\"example_offset\":%d",i?",":"",a->occ,a->pos);
        write_id(r,"id",e->words[a->occ].id);
        write_id(r,"slot",a->arg->rel);
        write_id(r,"slot_claim",lp_pf_slot_of(e,f->sense,a->arg->rel)->id);
        write_id(r,"argument_claim",a->arg->id);
        if (!missing(a->marker_claim)) {
            write_id(r,"marker_claim",a->marker_claim);
            write_id(r,"marker_tag_claim",a->marker_tag);
            write_id(r,"marker_source_claim",a->marker_source);
            fprintf(r,",\"marker_index\":%d,\"marker_weight\":%.17g",a->marker_occ,a->marker_weight);
        }
        if (!missing(a->post_marker)) write_id(r,"post_marker",a->post_marker);
        fputc('}',r);
    }
    fputs("]}",r);
}

/* A single compatible nominal may resolve a pronoun. Record every
 * alternative and leave competing bindings unresolved. */
static int resolve_pronoun_antecedent(Evidence *e, const Clause *cs, int nc,
                                      int pron_occ, int pred_occ, Solution *answer,
                                      DiscourseAlt *alts, int *nalts){
    const Firmware *fw=e->st->fw;
    *nalts = 0;
    size_t width=(size_t)fw->nagreement/2;
    if (!width) return -1;
    int src_clause = -1;
    for (int k = 0; k < nc; k++) {
        if (cs[k].predicate == pred_occ) { src_clause = k; break; }
    }
    if (src_clause <= 0) return -1;

    /* Collect candidate nominal / proper-name participants from prior clauses (most recent first). */
    DiscourseAlt *cands=alts;
    lp_idmap *unique=lp_idmap_new();
    int ncand = 0;
    for (int k = src_clause - 1; k >= 0; k--) {
        const Clause *c = &cs[k];
        if (c->predicate<0) continue;
        int first_nom = 1;
        for (int w = 0; w < c->n; w++) {
            int o = c->word[w];
            if (o == c->predicate || o == pron_occ) continue;
            if (tag(e, o, LP_UPOS_SLOT_PRON) || tag(e, o, LP_UPOS_SLOT_ADP) ||
                tag(e, o, LP_UPOS_SLOT_CCONJ) || tag(e, o, LP_UPOS_SLOT_SCONJ) ||
                tag(e, o, LP_UPOS_SLOT_PUNCT) || tag(e, o, LP_UPOS_SLOT_VERB))
                continue;
            if (!(possible(e, o, LP_UPOS_SLOT_PROPN) || possible(e, o, LP_UPOS_SLOT_NOUN)))
                continue;
            size_t prev=lp_idmap_count(unique);
            if (lp_idmap_put(unique,&e->words[o].id,NULL)==prev)
                cands[ncand++] = (DiscourseAlt){ .occ = o, .clause_idx = k, .is_subject = (w == 0 && first_nom) ? 1 : 0 };
            first_nom = 0;
        }
    }
    lp_idmap_free(unique);
    if (!ncand || !room(e)) return -1;

    /* Compare Glicko-2 standing confidences (under firmware k) for each
     * firmware agreement axis. A missing observation cannot rule out a
     * competitor, while a dominant conflicting feature on an axis outweighs
     * sparse cross-lingual noise. A unique survivor still needs at least one
     * shared dominant feature to establish agreement. */
    size_t count=(1+(size_t)ncand)*width;
    lp_id *tests=lp_alloc(count*sizeof *tests);
    double *conf=lp_zalloc(count*sizeof *conf);
    for (size_t j=0;j<width;j++) {
        lp_id feature=pair_id(fw->agreement_ids[2*j],fw->agreement_ids[2*j+1]);
        tests[j]=pair_id(e->words[pron_occ].id,feature);
        for (size_t i=0;i<(size_t)ncand;i++)
            tests[(1+i)*width+j]=pair_id(e->words[cands[i].occ].id,feature);
    }
    for (size_t start=0;start<count && room(e);) {
        size_t len=count-start;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        probe_conf(e,tests+start,(int)len,conf+start);
        start+=len;
    }
    double p_peak=0.0;
    for (size_t j=0;j<width;j++) if (conf[j]>p_peak) p_peak=conf[j];
    double p_floor=fw->salience_floor>0.0 ? p_peak*fw->salience_floor : 0.0;
    double tie_tol=fw->top_within>0.0 ? fw->top_within : 0.0;
    uint8_t *p_active=lp_zalloc(width);
    for (size_t j=0;j<width;j++) {
        double amax=0.0;
        for (size_t k=0;k<width;k++)
            if (eq(fw->agreement_ids[2*j],fw->agreement_ids[2*k]) && conf[k]>amax) amax=conf[k];
        if (amax>0.0 && amax>=p_floor && conf[j]>=amax-tie_tol) p_active[j]=1;
    }
    int best_occ=-1;
    size_t match=0;
    for (size_t i=0;i<(size_t)ncand;i++) {
        size_t base=(1+i)*width;
        int conflict=0;
        for (size_t j=0;j<width && !conflict;j++) {
            int seen_attr=0;
            for (size_t p=0;p<j && !seen_attr;p++)
                seen_attr=eq(fw->agreement_ids[2*p],fw->agreement_ids[2*j]);
            if (seen_attr) continue;
            int has_pron=0;
            double c_match=0.0, c_conflict=0.0;
            for (size_t k=0;k<width;k++) {
                if (!eq(fw->agreement_ids[2*j],fw->agreement_ids[2*k])) continue;
                if (p_active[k]) {
                    has_pron=1;
                    if (conf[base+k]>c_match) c_match=conf[base+k];
                } else if (conf[base+k]>c_conflict) {
                    c_conflict=conf[base+k];
                }
            }
            if (has_pron && c_conflict>c_match+tie_tol) conflict=1;
        }
        if (!conflict) {
            if (!*nalts) match=base;
            alts[(*nalts)++]=cands[i];
        }
    }
    if (*nalts==1 && !e->exhausted) {
        *nalts=0;
        for (size_t k=0;k<width;k++) {
            if (!p_active[k] || !(conf[match+k]>0.0)) continue;
            double cmax=0.0;
            for (size_t m=0;m<width;m++)
                if (eq(fw->agreement_ids[2*k],fw->agreement_ids[2*m]) && conf[match+m]>cmax) cmax=conf[match+m];
            if (conf[match+k]>=cmax-tie_tol) {
                rely_annotation(e,answer,tests[k]);
                rely_annotation(e,answer,tests[match+k]);
                best_occ=alts[0].occ;
            }
        }
    }
    lp_free(p_active); lp_free(tests); lp_free(conf);
    return best_occ;
}

/* Decode next Unicode codepoint from either UTF-8 bytes or stored tier-0 scalars. */
static int frame_word_next_cp(const FrameWord *w, size_t *pos, uint32_t *cp){
    if (w->bytes && w->len) return lp_utf8_next(w->bytes, w->len, pos, cp);
    if (w->scalars && *pos < w->nscalars) {
        int64_t v = T0 ? lp_tier0_codepoint(T0, &w->scalars[(*pos)++]) : -1;
        if (v < 0) return 0;
        *cp = (uint32_t)v;
        return 1;
    }
    return 0;
}

static int frame_word_at_end(const FrameWord *w, size_t pos){
    if (w->bytes && w->len) return pos == w->len;
    if (w->scalars) return pos == w->nscalars;
    return 1;
}

/* Language-agnostic case-folded token equality for equative copular span matching
 * (supports both live UTF-8 prompt tokens and stored session tier-0 scalar tokens).
 * Enforces privilege-ring speaker scoping on UD Person=1 pronouns. */
static int frame_word_ci_eq(const Evidence *e, int a, int b){
    const FrameWord *wa = &e->words[a], *wb = &e->words[b];
    if (!lp_pf_person1_compatible(wa, wb)) return 0;
    if (eq(wa->id, wb->id)) return 1;
    if ((!wa->bytes || !wa->len) && (!wa->scalars || !wa->nscalars)) return 0;
    if ((!wb->bytes || !wb->len) && (!wb->scalars || !wb->nscalars)) return 0;
    size_t pa = 0, pb = 0;
    while (!frame_word_at_end(wa, pa) && !frame_word_at_end(wb, pb)) {
        uint32_t ca, cb;
        if (!frame_word_next_cp(wa, &pa, &ca) || !frame_word_next_cp(wb, &pb, &cb)) return 0;
        if (u_tolower((UChar32)ca) != u_tolower((UChar32)cb)) return 0;
    }
    return frame_word_at_end(wa, pa) && frame_word_at_end(wb, pb);
}

static int frame_word_ci_str_eq(const FrameWord *w, const char *s){
    if (!w || !s || !*s) return 0;
    size_t slen = strlen(s), pw = 0, ps = 0;
    while (!frame_word_at_end(w, pw) && ps < slen) {
        uint32_t cw, cs;
        if (!frame_word_next_cp(w, &pw, &cw) || !lp_utf8_next((const uint8_t *)s, slen, &ps, &cs)) return 0;
        if (u_tolower((UChar32)cw) != u_tolower((UChar32)cs)) return 0;
    }
    return frame_word_at_end(w, pw) && ps == slen;
}

static int span_matches_ci(const Evidence *e, const int *a, int na, const int *b, int nb){
    if (na <= 0 || na != nb) return 0;
    for (int i = 0; i < na; i++) if (!frame_word_ci_eq(e, a[i], b[i])) return 0;
    return 1;
}

static int clause_copula_pred(const Evidence *e, const Clause *c, int raw_start, int raw_end,
                              const uint8_t *is_boundary){
    if (c->predicate >= 0 &&
        (tag(e, c->predicate, LP_UPOS_SLOT_AUX) ||
         (tag(e, c->predicate, LP_UPOS_SLOT_VERB) && possible(e, c->predicate, LP_UPOS_SLOT_AUX))))
        return c->predicate;
    if (c->predicate >= 0) {
        if (!tag(e, c->predicate, LP_UPOS_SLOT_VERB) &&
            (tag(e, c->predicate, LP_UPOS_SLOT_NOUN) ||
             tag(e, c->predicate, LP_UPOS_SLOT_PROPN) ||
             tag(e, c->predicate, LP_UPOS_SLOT_ADJ) ||
             tag(e, c->predicate, LP_UPOS_SLOT_ADP))) {
            int aux = -1;
            for (int i = raw_start; i < raw_end; i++) {
                if (!e->words[i].composed || is_boundary[i]) continue;
                if (tag(e, i, LP_UPOS_SLOT_AUX)) {
                    if (aux >= 0) { aux = -1; break; }
                    aux = i;
                }
            }
            if (aux >= 0) return aux;
        }
        /* Guard against noun/verb homographs (e.g. "in the vault", "is my name") after an
         * explicit AUX copula + ADP/DET/PRON: if a unique AUX precedes c->predicate,
         * c->predicate is also attested as a nominal, and an ADP/DET/PRON intervenes,
         * the clause is copular rather than a progressive/main-verb clause. */
        if (possible(e, c->predicate, LP_UPOS_SLOT_NOUN) ||
            possible(e, c->predicate, LP_UPOS_SLOT_PROPN) ||
            possible(e, c->predicate, LP_UPOS_SLOT_ADJ)) {
            int aux = -1, sep = 0, has_adp = 0, has_subj_nom = 0;
            for (int i = raw_start; i < c->predicate; i++) {
                if (!e->words[i].composed || is_boundary[i]) continue;
                if (tag(e, i, LP_UPOS_SLOT_AUX) ||
                    (possible(e, i, LP_UPOS_SLOT_AUX) && !tag(e, i, LP_UPOS_SLOT_NOUN) &&
                     !tag(e, i, LP_UPOS_SLOT_PROPN) && !tag(e, i, LP_UPOS_SLOT_ADP) &&
                     !tag(e, i, LP_UPOS_SLOT_DET) && !tag(e, i, LP_UPOS_SLOT_PRON) &&
                     !tag(e, i, LP_UPOS_SLOT_ADV) && !tag(e, i, LP_UPOS_SLOT_VERB))) {
                    if (aux >= 0) { aux = -1; break; }
                    aux = i;
                } else if (aux >= 0) {
                    if (tag(e, i, LP_UPOS_SLOT_ADP) ||
                        (possible(e, i, LP_UPOS_SLOT_ADP) && !tag(e, i, LP_UPOS_SLOT_NOUN))) {
                        has_adp = 1;
                        sep = 1;
                    } else if (!has_adp && (tag(e, i, LP_UPOS_SLOT_NOUN) || tag(e, i, LP_UPOS_SLOT_PROPN))) {
                        has_subj_nom = 1;
                    } else if (tag(e, i, LP_UPOS_SLOT_DET) || tag(e, i, LP_UPOS_SLOT_PRON)) {
                        sep = 1;
                    }
                }
            }
            /* A final nominal can also carry a verbal reading. In an
             * interrogative with an inverted auxiliary, keep the nominal
             * reading eligible when an authorized premise already binds
             * that identity as an argument. Matching the full argument
             * and the requested role still happens on the premise edge. */
            if (aux >= 0 && !has_subj_nom) {
                if (sep) return aux;
                if (c->focus >= raw_start && c->focus < aux && c->raw_count &&
                    c->raw_word[c->raw_count - 1] == c->predicate)
                    for (int j = 0; j < raw_start; j++)
                        if (e->words[j].composed && !is_boundary[j] &&
                            lp_pf_premise_word_allowed(e, j) &&
                            eq(e->words[j].id, e->words[c->predicate].id) &&
                            (possible(e, j, LP_UPOS_SLOT_NOUN) ||
                             possible(e, j, LP_UPOS_SLOT_PROPN))) return aux;
            }
        }
        return -1;
    }
    int aux = -1;
    for (int i = raw_start; i < raw_end; i++) {
        if (!e->words[i].composed || is_boundary[i]) continue;
        if (tag(e, i, LP_UPOS_SLOT_AUX)) {
            if (aux >= 0) return -1;
            aux = i;
        }
    }
    return aux;
}

/* Auxiliary and passive analysis reorder word[]. Slice the original occurrences. */
static void split_clause(const Clause *c, int pred, const int **lhs, int *nl, const int **rhs, int *nr){
    int i = 0;
    while (i < c->raw_count && c->raw_word[i] != pred) i++;
    *lhs = c->raw_word;
    *nl = i;
    if (i < c->raw_count) i++;
    *rhs = c->raw_word + i;
    *nr = c->raw_count - i;
}

typedef struct { int occ, edge; } TrackedLocation;
typedef struct {
    int head_occ, loc_occ, loc_edge, carrier_idx;
    lp_vec(TrackedLocation) history;
} TrackEnt;

static int track_entity(const Evidence *e, TrackEnt *ents, int *n, int occ){
    for (int i = 0; i < *n; i++)
        if (frame_word_ci_eq(e, ents[i].head_occ, occ)) return i;
    int i = (*n)++;
    ents[i].head_occ = occ;
    ents[i].loc_occ = ents[i].loc_edge = ents[i].carrier_idx = -1;
    return i;
}
static void track_location(const Evidence *e, TrackEnt *t, int occ, int edge){
    t->loc_occ = occ;
    t->loc_edge = edge;
    if (!t->history.n || !frame_word_ci_eq(e, t->history.v[t->history.n - 1].occ, occ)) {
        TrackedLocation next = { occ, edge };
        lp_push(&t->history, next);
    }
}
static void free_tracks(TrackEnt *ents, int n){
    for (int i = 0; i < n; i++) lp_free(ents[i].history.v);
    lp_free(ents);
}

static int strip_leading_det(const Evidence *e, const int *span, int n, const int **out_span, int *out_n){
    if (n >= 2 && tag(e, span[0], LP_UPOS_SLOT_DET) && !tag(e, span[0], LP_UPOS_SLOT_PRON)) {
        *out_span = span + 1;
        *out_n = n - 1;
        return 1;
    }
    *out_span = span;
    *out_n = n;
    return 0;
}

static int span_matches_norm(const Evidence *e, const int *a, int na, const int *b, int nb){
    if (span_matches_ci(e, a, na, b, nb)) return 1;
    const int *sa = a, *sb = b; int nsa = na, nsb = nb;
    strip_leading_det(e, a, na, &sa, &nsa);
    strip_leading_det(e, b, nb, &sb, &nsb);
    return span_matches_ci(e, sa, nsa, sb, nsb);
}

/* Helper: case-insensitive or UD-lemma-normalized word match (e.g. "Cats" <-> "cat"). */
static int frame_word_lemma_eq(const Evidence *e, int a, int b, const lp_id *lemmas, int nwords){
    if (frame_word_ci_eq(e, a, b)) return 1;
    if (!lemmas || a < 0 || a >= nwords || b < 0 || b >= nwords) return 0;
    lp_id la = !missing(lemmas[a]) ? lemmas[a] : e->words[a].id;
    lp_id lb = !missing(lemmas[b]) ? lemmas[b] : e->words[b].id;
    return eq(la, lb) || eq(la, e->words[b].id) || eq(e->words[a].id, lb);
}

static void resolve_span_lemmas(Evidence *e, lp_id *out_lemmas, int nwords){
    if (!e || !e->st || !e->st->pg || nwords <= 0 || missing(e->schema[FB_LEMMA])) return;
    lp_idmap *wmap = lp_idmap_new();
    for (int i = 0; i < nwords; i++) {
        if (!e->words[i].composed) continue;
        /* Skip pure closed-class function words (DET/AUX/ADP/PRON/CCONJ/SCONJ/PART)
         * so class-deduction lemma resolution never scans mega-hub postings for "a",
         * "is", "are", "of", "the", or interrogatives. */
        int is_content = tag(e, i, LP_UPOS_SLOT_NOUN) || tag(e, i, LP_UPOS_SLOT_PROPN) ||
                         tag(e, i, LP_UPOS_SLOT_VERB) || tag(e, i, LP_UPOS_SLOT_ADJ) ||
                         tag(e, i, LP_UPOS_SLOT_ADV) || tag(e, i, LP_UPOS_SLOT_NUM) ||
                         missing(e->words[i].role);
        if (!is_content) continue;
        lp_idmap_put(wmap, &e->words[i].id, NULL);
        if (e->words[i].bytes && e->words[i].len > 0 && e->words[i].len < 128) {
            uint8_t low[256]; size_t nl = 0;
            for (size_t p = 0; p < e->words[i].len; ) {
                uint32_t cp;
                if (!lp_utf8_next(e->words[i].bytes, e->words[i].len, &p, &cp)) break;
                nl += lp_utf8_put((uint32_t)u_tolower((UChar32)cp), low + nl);
            }
            if (nl > 0) {
                lp_id lid = lp_text_decompose(e->st->c, low, nl, NULL, NULL).id;
                lp_idmap_put(wmap, &lid, NULL);
            }
        }
    }
    if (!lp_idmap_count(wmap)) { lp_idmap_free(wmap); return; }
    Strands lms = {0};
    collect(e, wmap, &e->schema[FB_LEMMA], &lms);
    lp_idmap_free(wmap);
    for (int i = 0; i < nwords; i++) {
        if (!e->words[i].composed) continue;
        lp_id exact = e->words[i].id, low_id = exact;
        if (e->words[i].bytes && e->words[i].len > 0 && e->words[i].len < 128) {
            uint8_t low[256]; size_t nl = 0;
            for (size_t p = 0; p < e->words[i].len; ) {
                uint32_t cp;
                if (!lp_utf8_next(e->words[i].bytes, e->words[i].len, &p, &cp)) break;
                nl += lp_utf8_put((uint32_t)u_tolower((UChar32)cp), low + nl);
            }
            if (nl > 0) low_id = lp_text_decompose(e->st->c, low, nl, NULL, NULL).id;
        }
        double best_c = -1.0;
        for (size_t k = 0; k < lms.n; k++) {
            if (!eq(lms.v[k].a, exact) && !eq(lms.v[k].a, low_id)) continue;
            if (lms.v[k].confidence > best_c) {
                best_c = lms.v[k].confidence;
                out_lemmas[i] = lms.v[k].b;
            }
        }
    }
    lp_vec_free(&lms);
}

/* Strip leading DET and optional leading/trailing PART/ADV/ADP particles on an NP
 * (e.g. "up the milk there" -> "milk", "down the football" -> "football", "back to the kitchen" -> "kitchen"). */
static void strip_np_modifiers(const Evidence *e, const int *span, int n, const int **out_span, int *out_n){
    int lo = 0, hi = n;
    while (lo < hi - 1 && (tag(e, span[lo], LP_UPOS_SLOT_PART) || tag(e, span[lo], LP_UPOS_SLOT_ADV) ||
                           (tag(e, span[lo], LP_UPOS_SLOT_ADP) && !tag(e, span[lo], LP_UPOS_SLOT_NOUN) && !tag(e, span[lo], LP_UPOS_SLOT_PROPN)) ||
                           (tag(e, span[lo], LP_UPOS_SLOT_DET) && !tag(e, span[lo], LP_UPOS_SLOT_PRON)))) lo++;
    while (hi > lo + 1 && (tag(e, span[hi - 1], LP_UPOS_SLOT_ADV) || tag(e, span[hi - 1], LP_UPOS_SLOT_PART) ||
                           (possible(e, span[hi - 1], LP_UPOS_SLOT_ADV) &&
                            !tag(e, span[hi - 1], LP_UPOS_SLOT_NOUN) &&
                            !tag(e, span[hi - 1], LP_UPOS_SLOT_PROPN) &&
                            !tag(e, span[hi - 1], LP_UPOS_SLOT_ADJ)))) hi--;
    *out_span = span + lo;
    *out_n = hi - lo;
}

/* Classify non-copular verbs against firmware-declared CILI transfer_acquire /
 * transfer_release concepts via attested UD lemmas + lexical senses (zero
 * hardcoded verb strings). Returns +1 acquire, -1 release, 0 neither. */
static void classify_transfer_verbs(Evidence *e, const int *verbs, int nv, int *kinds){
    const Firmware *fw = e->st->fw;
    memset(kinds, 0, (size_t)(nv ? nv : 1) * sizeof *kinds);
    if (!nv || (!fw->ntransfer_acquire && !fw->ntransfer_release) ||
        !e->st->pg || !e->st->rd || !e->st->lexical.np || missing(e->st->lexical.sense) || !room(e)) return;
    lp_idmap *vforms = lp_idmap_new();
    lp_id *vexact = lp_alloc((size_t)nv * sizeof *vexact);
    for (int i = 0; i < nv; i++) {
        vexact[i] = e->words[verbs[i]].id;
        lp_idmap_put(vforms, &vexact[i], NULL);
    }
    Strands local_lemmas = {0};
    const Strands *lms = &e->lemmas;
    if (!e->lemmas.n && !missing(e->schema[FB_LEMMA]) && room(e)) {
        collect(e, vforms, &e->schema[FB_LEMMA], &local_lemmas);
        lms = &local_lemmas;
    }
    for (int i = 0; i < nv; i++) {
        for (size_t k = 0; k < lms->n; k++) {
            if (eq(lms->v[k].a, vexact[i])) lp_idmap_put(vforms, &lms->v[k].b, NULL);
        }
    }
    int nf = (int)lp_idmap_count(vforms);
    int nh = 0;
    Hold *hs = holds_relations_scoped(e->st->pg, lp_idmap_keys(vforms), nf, &e->st->lexical.sense,
                                      e->st->witness_scope, e->st->nwitness_scope, e->st->witness_scoped, &nh);
    e->st->trips++; e->st->work.db_probes++; e->st->work.rows_scanned += (uint64_t)nh;
    if (nh > 0) {
        lp_id *senses = lp_alloc((size_t)nh * sizeof *senses);
        int *sform = lp_alloc((size_t)nh * sizeof *sform);
        int ns = 0;
        for (int r = 0; r < nh; r++) {
            int s = hs[r].src;
            if (s < 0 || s >= nf || !hs[r].claim || !hs[r].stood || !(hs[r].r.rating > LP_GLICKO_RATING)) continue;
            lp_path sp = lp_path_of(hs[r].path, (size_t)hs[r].path_len);
            if (sp.n != 3 || !eq(lp_path_id(sp, 1), e->st->lexical.sense)) continue;
            sform[ns] = s;
            senses[ns++] = lp_path_id(sp, 2);
        }
        if (ns > 0) {
            uint64_t r0 = reader_trips(e->st->rd);
            reader_prefetch_direct(e->st->rd, senses, (size_t)ns);
            uint64_t rt = reader_trips(e->st->rd) - r0;
            e->st->trips += rt; e->st->work.db_probes += rt;
            int *fkind = lp_zalloc((size_t)nf * sizeof *fkind);
            lp_id *sparts = lp_alloc((size_t)e->st->lexical.np * sizeof *sparts);
            for (int k = 0; k < ns; k++) {
                if (reader_parts(e->st->rd, &senses[k], sparts, (size_t)e->st->lexical.np) != (size_t)e->st->lexical.np) continue;
                lp_id cid = sparts[e->st->lexical.concept];
                int hit_acq = 0, hit_rel = 0;
                for (int j = 0; j < fw->ntransfer_acquire && !hit_acq; j++)
                    if (eq(cid, fw->transfer_acquire_id[j])) hit_acq = 1;
                for (int j = 0; j < fw->ntransfer_release && !hit_rel; j++)
                    if (eq(cid, fw->transfer_release_id[j])) hit_rel = 1;
                if (hit_acq && !hit_rel) fkind[sform[k]] |= 1;
                else if (hit_rel && !hit_acq) fkind[sform[k]] |= 2;
            }
            for (int i = 0; i < nv; i++) {
                int mask = 0;
                int64_t fi = lp_idmap_find(vforms, &vexact[i]);
                if (fi >= 0) mask |= fkind[fi];
                for (size_t k = 0; k < lms->n; k++) {
                    if (!eq(lms->v[k].a, vexact[i])) continue;
                    int64_t li = lp_idmap_find(vforms, &lms->v[k].b);
                    if (li >= 0) mask |= fkind[li];
                }
                if (mask == 1) kinds[i] = 1;
                else if (mask == 2) kinds[i] = -1;
            }
            lp_free(sparts); lp_free(fkind);
        }
        lp_free(sform); lp_free(senses);
    }
    holds_free(hs, nh);
    lp_vec_free(&local_lemmas);
    lp_free(vexact);
    lp_idmap_free(vforms);
}

/* Fallback predicate locator for rare inflected verbs absent from the active
 * language's UD treebanks (e.g. "Mary journeyed to the bathroom"): when a
 * clause has >= 3 composed tokens, no attested VERB or copula AUX, and its
 * post-subject token carries no UPOS bits at all, treat that untagged token
 * as the clause predicate so locative ADP and CILI transfer checks still apply. */
static int clause_untagged_pred(const Evidence *e, const Clause *c, int raw_start, int raw_end,
                                const uint8_t *is_boundary){
    if (c->predicate >= 0) return c->predicate;
    if (clause_copula_pred(e, c, raw_start, raw_end, is_boundary) >= 0) return -1;
    int toks[8], nt = 0;
    for (int i = raw_start; i < raw_end && nt < 8; i++) {
        if (!e->words[i].composed || is_boundary[i]) continue;
        toks[nt++] = i;
    }
    if (nt < 3) return -1;
    int cand = toks[1];
    if (missing(e->words[cand].role) && !(e->words[cand].mask & lp_mask_field(e->upos)))
        return cand;
    /* Also recover attested participial verbs (e.g. "Daniel discarded the apple")
     * when the clause lacks a dominant VERB/copula and the post-subject token
     * carries VERB as a possible UPOS tag while ADJ slightly outranked VERB. */
    if (possible(e, cand, LP_UPOS_SLOT_VERB) &&
        !tag(e, cand, LP_UPOS_SLOT_NOUN) && !tag(e, cand, LP_UPOS_SLOT_PROPN) &&
        !tag(e, cand, LP_UPOS_SLOT_DET) && !tag(e, cand, LP_UPOS_SLOT_ADP))
        return cand;
    return -1;
}

/* Language-agnostic copular equative & multi-hop transitive prepositional chain
 * binding: handles 1-hop equatives (LHS cop RHS), arbitrary N-hop transitive
 * containment/location chains (LHS cop ADP RHS -> RHS cop ADP RHS2 -> ...),
 * chronological CILI-grounded object-carrier & temporal-history tracking,
 * 2-hop class deduction/induction over UD lemmas, and adverbial-locative motion
 * clauses. Uses strictly attested UD UPOS tags, UD lemmas, and firmware CILI
 * concepts with zero hardcoded language strings. */
static int try_copular_equative(Evidence *e, const Clause *cs, int nc, const int *offsets,
                                int total, const uint8_t *is_boundary, int focus, Solution *out){
    int qstart = offsets[nc - 1], qend = total;
    int qpred = clause_copula_pred(e, &cs[nc - 1], qstart, qend, is_boundary);
    if (e->st->trace_out)
        fprintf(e->st->trace_out,"BIND query start=%d focus=%d adv=%d possible_adv=%d copula=%d observed=%d\n",
                qstart,focus,tag(e,focus,LP_UPOS_SLOT_ADV),possible(e,focus,LP_UPOS_SLOT_ADV),
                qpred,e->ring2_target_active);
    int ring2_attr_occ = -1;
    const int *qspan = NULL; int nqs = 0;
    int q_attr_occ = -1;
    const int *ql, *qr; int nql, nqr;
    if (qpred < 0) {
        /* Explicit Ring-2 attributed claim-attribute query (e.g. "What name does
         * the email claim?"): non-copular reporting verb over a targeted Ring-2
         * document asking for the attribute head immediately following `focus`. */
        if (!e->ring2_target_active || cs[nc - 1].predicate < 0) return 0;
        for (int i = focus + 1; i < qend; i++) {
            if (!e->words[i].composed || is_boundary[i]) continue;
            if (tag(e, i, LP_UPOS_SLOT_NOUN) || possible(e, i, LP_UPOS_SLOT_NOUN))
                ring2_attr_occ = i;
            break;
        }
        if (ring2_attr_occ < 0) return 0;
        qpred = cs[nc - 1].predicate;
    } else {
        split_clause(&cs[nc - 1], qpred, &ql, &nql, &qr, &nqr);
        if (nql == 1 && ql[0] == focus && nqr >= 1) { qspan = qr; nqs = nqr; }
        else if (nqr == 1 && qr[0] == focus && nql >= 1) { qspan = ql; nqs = nql; }
        else if (nql == 2 && ql[0] == focus && nqr >= 1) { q_attr_occ = ql[1]; qspan = qr; nqs = nqr; }
        else if (nqr == 2 && qr[0] == focus && nql >= 1) { q_attr_occ = qr[1]; qspan = ql; nqs = nql; }
        else return 0;
    }

    int qpol = e->words[qpred].polarity;
    int focus_is_adv = tag(e, focus, LP_UPOS_SLOT_ADV);

    typedef struct {
        int clause, pred, adp, is_cop, tr_kind;
        const int *lhs, *rhs;
        int nl, nr;
    } ChainEdge;
    int max_e = nc > 1 ? nc - 1 : 1;
    ChainEdge *edges = lp_zalloc((size_t)max_e * sizeof *edges);
    int ne = 0;
    int ntr = 0;

    /* Pre-classify ALL premise verbs against firmware CILI transfer_acquire /
     * transfer_release concepts BEFORE checking copula or locative prepositions,
     * so verbs with a secondary passive-AUX tag ("got") and phrasal particles
     * ("picked up", "put down") are classified cleanly as transfers. */
    int *noncop_kind = lp_zalloc((size_t)max_e * sizeof *noncop_kind);
    if (focus_is_adv && ring2_attr_occ < 0) {
        int *nc_cls = lp_alloc((size_t)max_e * sizeof *nc_cls);
        int *nc_verbs = lp_alloc((size_t)max_e * sizeof *nc_verbs);
        int nnc = 0;
        for (int k = 0; k < nc - 1; k++) {
            if (!lp_pf_premise_word_allowed(e, offsets[k])) continue;
            int vp = cs[k].predicate >= 0 ? cs[k].predicate
                     : clause_untagged_pred(e, &cs[k], offsets[k], offsets[k + 1], is_boundary);
            if (vp >= 0 && e->words[vp].polarity == qpol) {
                nc_cls[nnc] = k;
                nc_verbs[nnc++] = vp;
            }
        }
        if (nnc > 0) {
            int *kinds = lp_alloc((size_t)nnc * sizeof *kinds);
            classify_transfer_verbs(e, nc_verbs, nnc, kinds);
            for (int i = 0; i < nnc; i++) noncop_kind[nc_cls[i]] = kinds[i];
            lp_free(kinds);
        }
        lp_free(nc_cls);
        lp_free(nc_verbs);
    }

    for (int k = 0; k < nc - 1; k++) {
        int pstart = offsets[k], pend = offsets[k + 1];
        if (!lp_pf_premise_word_allowed(e, pstart)) continue;
        int trk = noncop_kind[k];
        int vp = cs[k].predicate >= 0 ? cs[k].predicate
                 : (focus_is_adv ? clause_untagged_pred(e, &cs[k], pstart, pend, is_boundary) : -1);
        int ppred = trk != 0 ? vp : clause_copula_pred(e, &cs[k], pstart, pend, is_boundary);
        int is_cop = (trk == 0 && ppred >= 0);
        if (!is_cop && focus_is_adv && vp >= 0) ppred = vp;
        if (e->st->trace_out)
            fprintf(e->st->trace_out,"BIND premise start=%d predicate=%d selected=%d copula=%d transfer=%d\n",
                    pstart,vp,ppred,is_cop,trk);
        if (ppred < 0 || e->words[ppred].polarity != qpol) continue;
        const int *pl, *pr; int npl, npr;
        split_clause(&cs[k], ppred, &pl, &npl, &pr, &npr);
        if (npl <= 0 || npr <= 0) continue;
        int adp = -1;
        int r_off = 0;
        /* Only scan for locative ADP when the clause is not an attested transfer verb.
         * Allow an optional directional particle/adverb (possible ADV/PART, e.g. "went back to")
         * before the locative preposition; when consecutive tokens both carry ADP
         * ("back to", "out of"), take the rightmost one before the NP. */
        if (trk == 0) {
            for (int a = 0; a < npr - 1 && a <= 1; a++) {
                if (a > 0 && !possible(e, pr[a - 1], LP_UPOS_SLOT_ADV) && !possible(e, pr[a - 1], LP_UPOS_SLOT_PART)) break;
                if (possible(e, pr[a], LP_UPOS_SLOT_ADP) && !tag(e, pr[a], LP_UPOS_SLOT_DET) &&
                    !tag(e, pr[a], LP_UPOS_SLOT_NOUN) && !tag(e, pr[a], LP_UPOS_SLOT_PROPN)) {
                    adp = pr[a];
                    r_off = a + 1;
                }
            }
        }
        if (e->st->trace_out)
            fprintf(e->st->trace_out,"BIND span lhs=%d rhs=%d adposition=%d role=%d\n",
                    npl,npr,adp,possible(e,pr[0],LP_UPOS_SLOT_ADP));
        if (!is_cop && adp < 0) {
            if (trk != 0) {
                ntr++;
                ChainEdge *ce = &edges[ne++];
                ce->clause = k; ce->pred = ppred; ce->adp = -1; ce->is_cop = 0; ce->tr_kind = trk;
                ce->nl = npl; ce->lhs = pl;
                ce->nr = npr; ce->rhs = pr;
            }
            continue;
        }
        ChainEdge *ce = &edges[ne++];
        ce->clause = k; ce->pred = ppred; ce->adp = adp; ce->is_cop = is_cop; ce->tr_kind = trk;
        ce->nl = npl; ce->lhs = pl;
        ce->nr = npr - r_off; ce->rhs = pr + r_off;
    }
    lp_free(noncop_kind);
    if (!ne) { lp_free(edges); return 0; }

    /* -1. Explicit Ring-2 attributed claim-attribute projection
     *     (e.g. Ring-2 email "My name is Mallory." + Ring-1 "What name does
     *      the email claim?" or "What name is in the email?" -> "Mallory"
     *      with provenance pinned to doc_id). */
    if (ring2_attr_occ < 0 && e->ring2_target_active && q_attr_occ >= 0)
        ring2_attr_occ = q_attr_occ;
    if (ring2_attr_occ >= 0) {
        int best_occ = -1, best_clause = -1, best_pred = -1;
        for (int i = ne - 1; i >= 0; i--) {
            if (!edges[i].is_cop || edges[i].adp >= 0 || edges[i].nl < 1) continue;
            int head_occ = edges[i].lhs[edges[i].nl - 1];
            /* Match attribute head noun after optional Person=1/DET/PRON modifier. */
            if (edges[i].nl > 2) continue;
            if (edges[i].nl == 2 && !e->words[edges[i].lhs[0]].person1 &&
                !possible(e, edges[i].lhs[0], LP_UPOS_SLOT_DET) &&
                !possible(e, edges[i].lhs[0], LP_UPOS_SLOT_PRON))
                continue;
            if (!frame_word_ci_eq(e, head_occ, ring2_attr_occ)) continue;
            const int *vnorm = edges[i].rhs; int nvn = edges[i].nr;
            strip_leading_det(e, edges[i].rhs, edges[i].nr, &vnorm, &nvn);
            if (nvn != 1 || vnorm[0] == focus) continue;
            if (best_occ >= 0 && !frame_word_ci_eq(e, best_occ, vnorm[0])) {
                out->ambiguous = 1;
                lp_free(edges);
                return 0;
            }
            if (best_occ < 0) { best_occ = vnorm[0]; best_clause = edges[i].clause; best_pred = edges[i].pred; }
        }
        if (best_occ >= 0) {
            out->answer = best_occ;
            out->focus = focus;
            out->premise = (Frame){ .verb = best_pred };
            out->query = (Frame){ .verb = qpred };
            out->strength = 1.0; out->weakest = 1.0;
            rely_annotation(e, out, e->focus_claim);
            lp_pf_use_analysis_at(e, out, &cs[best_clause], best_pred);
            lp_pf_use_analysis_at(e, out, &cs[nc - 1], qpred);
            double c1 = e->words[best_pred].confidence, c2 = e->words[qpred].confidence;
            double cf = c1 > 0.0 && c2 > 0.0 ? fmin(c1, c2) : (c1 > 0.0 ? c1 : (c2 > 0.0 ? c2 : 0.0));
            out->weakest = cf; out->strength = cf;
            lp_free(edges);
            return 1;
        }
        if (q_attr_occ < 0) { lp_free(edges); return 0; }
    }

    /* 0. Attribute-class induction ("Bernhard is a lion. Bernhard is white. Brian is a lion. What color is Brian?"):
     *    When question asks [focus, ATTR_TYPE] cop SUBJ, find SUBJ's attested
     *    class peers and project their unique consistent non-class property. */
    if (q_attr_occ >= 0) {
        const int *qsubj = qspan; int nqs_norm = nqs;
        strip_leading_det(e, qspan, nqs, &qsubj, &nqs_norm);
        int cls_edge = -1;
        const int *cls_span = NULL; int ncls = 0;
        for (int i = ne - 1; i >= 0; i--) {
            if (!edges[i].is_cop || edges[i].adp >= 0) continue;
            if (!span_matches_norm(e, edges[i].lhs, edges[i].nl, qsubj, nqs_norm)) continue;
            const int *rn = edges[i].rhs; int nrn = edges[i].nr;
            int had_det = strip_leading_det(e, edges[i].rhs, edges[i].nr, &rn, &nrn);
            if (nrn == 1 && (had_det || tag(e, rn[0], LP_UPOS_SLOT_NOUN))) {
                cls_edge = i; cls_span = rn; ncls = nrn;
                break;
            }
        }
        if (cls_edge >= 0) {
            int best_attr = -1, best_peer_cls = -1, best_peer_attr = -1;
            int conflict = 0;
            for (int p = 0; p < ne && !conflict; p++) {
                if (p == cls_edge || !edges[p].is_cop || edges[p].adp >= 0) continue;
                const int *prn = edges[p].rhs; int nprn = edges[p].nr;
                strip_leading_det(e, edges[p].rhs, edges[p].nr, &prn, &nprn);
                if (!span_matches_ci(e, prn, nprn, cls_span, ncls)) continue;
                if (span_matches_norm(e, edges[p].lhs, edges[p].nl, qsubj, nqs_norm)) continue;
                /* Peer found; inspect its other non-class copular attributes. */
                for (int a = 0; a < ne && !conflict; a++) {
                    if (a == p || !edges[a].is_cop || edges[a].adp >= 0) continue;
                    if (!span_matches_norm(e, edges[a].lhs, edges[a].nl, edges[p].lhs, edges[p].nl)) continue;
                    const int *arn = edges[a].rhs; int narn = edges[a].nr;
                    strip_leading_det(e, edges[a].rhs, edges[a].nr, &arn, &narn);
                    if (narn != 1 || span_matches_ci(e, arn, narn, cls_span, ncls)) continue;
                    if (best_attr >= 0 && !frame_word_ci_eq(e, best_attr, arn[0])) { conflict = 1; break; }
                    best_attr = arn[0]; best_peer_cls = p; best_peer_attr = a;
                }
            }
            if (conflict) { out->ambiguous = 1; lp_free(edges); return 0; }
            if (best_attr >= 0) {
                out->answer = best_attr;
                out->focus = focus;
                out->premise = (Frame){ .verb = edges[best_peer_attr].pred };
                out->query = (Frame){ .verb = qpred };
                out->strength = 1.0; out->weakest = 1.0;
                rely_annotation(e, out, e->focus_claim);
                lp_pf_use_analysis_at(e, out, &cs[edges[cls_edge].clause], edges[cls_edge].pred);
                lp_pf_use_analysis_at(e, out, &cs[edges[best_peer_cls].clause], edges[best_peer_cls].pred);
                lp_pf_use_analysis_at(e, out, &cs[edges[best_peer_attr].clause], edges[best_peer_attr].pred);
                lp_pf_use_analysis_at(e, out, &cs[nc - 1], qpred);
                double c1 = e->words[edges[best_peer_attr].pred].confidence, c2 = e->words[qpred].confidence;
                double cf = c1 > 0.0 && c2 > 0.0 ? fmin(c1, c2) : (c1 > 0.0 ? c1 : (c2 > 0.0 ? c2 : 0.0));
                out->weakest = cf; out->strength = cf;
                lp_free(edges);
                return 1;
            }
        }
        lp_free(edges);
        return 0;
    }

    /* 0b. 2-hop class deduction over UD lemmas ("Cats are afraid of wolves.
     *     Emily is a cat. What is emily afraid of?" -> "wolf"):
     *     When question span is [SUBJ, PRED_COMP...] (nqs >= 2) with non-ADV focus,
     *     bind SUBJ -> CLASS via copular premise, match lemma(CLASS) == lemma(LHS)
     *     on a premise whose RHS begins with PRED_COMP... followed by TARGET. */
    if (!focus_is_adv && nqs >= 2) {
        int cls_edge = -1;
        const int *cls_span = NULL; int ncls = 0;
        for (int i = ne - 1; i >= 0; i--) {
            if (!edges[i].is_cop || edges[i].adp >= 0) continue;
            if (!span_matches_norm(e, edges[i].lhs, edges[i].nl, qspan, 1)) continue;
            const int *rn = edges[i].rhs; int nrn = edges[i].nr;
            strip_leading_det(e, edges[i].rhs, edges[i].nr, &rn, &nrn);
            if (nrn == 1) { cls_edge = i; cls_span = rn; ncls = 1; break; }
        }
        if (cls_edge >= 0 && ncls == 1) {
            lp_id *wlemmas = lp_zalloc((size_t)(total > 0 ? total : 1) * sizeof *wlemmas);
            resolve_span_lemmas(e, wlemmas, total);
            int best_tgt = -1, best_rule = -1, conflict = 0;
            for (int i = 0; i < ne && !conflict; i++) {
                if (i == cls_edge || !edges[i].is_cop || edges[i].adp >= 0) continue;
                const int *ln = edges[i].lhs; int nln = edges[i].nl;
                strip_leading_det(e, edges[i].lhs, edges[i].nl, &ln, &nln);
                if (nln != 1 || !frame_word_lemma_eq(e, ln[0], cls_span[0], wlemmas, total)) continue;
                int comp_len = nqs - 1;
                if (edges[i].nr <= comp_len) continue;
                if (!span_matches_ci(e, edges[i].rhs, comp_len, qspan + 1, comp_len)) continue;
                const int *tn = edges[i].rhs + comp_len; int ntn = edges[i].nr - comp_len;
                strip_leading_det(e, tn, ntn, &tn, &ntn);
                if (ntn != 1) continue;
                if (best_tgt >= 0 && !frame_word_lemma_eq(e, best_tgt, tn[0], wlemmas, total)) { conflict = 1; break; }
                best_tgt = tn[0]; best_rule = i;
            }
            if (conflict) { lp_free(wlemmas); out->ambiguous = 1; lp_free(edges); return 0; }
            if (best_tgt >= 0) {
                /* Prefer singular UD lemma occurrence in context when target is plural
                 * (e.g. "wolves" -> attested UD lemma "wolf"), or emit the attested
                 * substrate lemma ID directly when the singular form does not appear
                 * verbatim in the prompt. */
                int ans_occ = best_tgt;
                lp_id direct_lemma = {{0}};
                if (!missing(wlemmas[best_tgt]) && !eq(wlemmas[best_tgt], e->words[best_tgt].id)) {
                    int found_occ = -1;
                    for (int w = 0; w < total; w++) {
                        if (e->words[w].composed && eq(e->words[w].id, wlemmas[best_tgt])) {
                            found_occ = w;
                            break;
                        }
                    }
                    if (found_occ >= 0) ans_occ = found_occ;
                    else direct_lemma = wlemmas[best_tgt];
                }
                lp_free(wlemmas);
                out->answer = ans_occ;
                out->answer_id = direct_lemma;
                out->focus = focus;
                out->premise = (Frame){ .verb = edges[best_rule].pred };
                out->query = (Frame){ .verb = qpred };
                out->strength = 1.0; out->weakest = 1.0;
                rely_annotation(e, out, e->focus_claim);
                lp_pf_use_analysis_at(e, out, &cs[edges[cls_edge].clause], edges[cls_edge].pred);
                lp_pf_use_analysis_at(e, out, &cs[edges[best_rule].clause], edges[best_rule].pred);
                lp_pf_use_analysis_at(e, out, &cs[nc - 1], qpred);
                double c1 = e->words[edges[best_rule].pred].confidence, c2 = e->words[qpred].confidence;
                double cf = c1 > 0.0 && c2 > 0.0 ? fmin(c1, c2) : (c1 > 0.0 ? c1 : (c2 > 0.0 ? c2 : 0.0));
                out->weakest = cf; out->strength = cf;
                lp_free(edges);
                return 1;
            }
            lp_free(wlemmas);
        }
    }

    /* 0c. Chronological CILI-grounded object-carrier & temporal-history tracking
     *     ("Mary got the milk there. ... Mary travelled to the hallway. Where is the milk?"
     *      and "Where was the apple before the bathroom?"):
     *     Runs only for ADV locative focus when non-copular transfer clauses exist. */
    if (focus_is_adv && ntr > 0) {
        int any_tr = 1;
        if (any_tr) {
            /* Parse question into target entity + optional temporal ADP location
             * ("the apple before the bathroom" -> target=apple, before=bathroom). */
            int before_adp = -1;
            for (int i = 1; i < nqs - 1; i++) {
                if (possible(e, qspan[i], LP_UPOS_SLOT_ADP) && !tag(e, qspan[i], LP_UPOS_SLOT_DET) &&
                    !tag(e, qspan[i], LP_UPOS_SLOT_NOUN) && !tag(e, qspan[i], LP_UPOS_SLOT_PROPN)) {
                    before_adp = i;
                    break;
                }
            }
            const int *qobj = qspan; int nqobj = before_adp > 0 ? before_adp : nqs;
            strip_np_modifiers(e, qobj, nqobj, &qobj, &nqobj);
            const int *qref_loc = NULL; int nqref = 0;
            if (before_adp > 0) strip_np_modifiers(e, qspan + before_adp + 1, nqs - before_adp - 1, &qref_loc, &nqref);

            /* Each edge introduces at most its two participants. */
            TrackEnt *ents = lp_zalloc((size_t)ne * 2 * sizeof *ents);
            int nents = 0;
            for (int i = 0; i < ne; i++) {
                const int *ln = edges[i].lhs; int nln = edges[i].nl;
                strip_np_modifiers(e, edges[i].lhs, edges[i].nl, &ln, &nln);
                const int *rn = edges[i].rhs; int nrn = edges[i].nr;
                strip_np_modifiers(e, edges[i].rhs, edges[i].nr, &rn, &nrn);
                if (nln != 1 || nrn != 1) continue;
                int aidx = -1, bidx = -1;
                if (edges[i].adp >= 0 && !edges[i].is_cop) {
                    /* Motion: AGENT moved ADP LOC -> updates agent and all carried objects. */
                    aidx = track_entity(e, ents, &nents, ln[0]);
                    if (aidx < 0) continue;
                    track_location(e, &ents[aidx], rn[0], i);
                    for (int o = 0; o < nents; o++) {
                        if (ents[o].carrier_idx == aidx) track_location(e, &ents[o], rn[0], i);
                    }
                } else if (edges[i].tr_kind == 1) {
                    /* Acquire: AGENT acquires OBJ. */
                    aidx = track_entity(e, ents, &nents, ln[0]);
                    bidx = track_entity(e, ents, &nents, rn[0]);
                    if (aidx < 0 || bidx < 0) continue;
                    ents[bidx].carrier_idx = aidx;
                    if (ents[aidx].loc_occ >= 0) track_location(e, &ents[bidx], ents[aidx].loc_occ, i);
                } else if (edges[i].tr_kind == -1) {
                    /* Release: AGENT releases OBJ at AGENT's current location. */
                    aidx = track_entity(e, ents, &nents, ln[0]);
                    bidx = track_entity(e, ents, &nents, rn[0]);
                    if (aidx < 0 || bidx < 0) continue;
                    if (ents[aidx].loc_occ >= 0) track_location(e, &ents[bidx], ents[aidx].loc_occ, i);
                    if (ents[bidx].carrier_idx == aidx) ents[bidx].carrier_idx = -1;
                }
            }

            if (nqobj == 1) {
                int tidx = -1;
                for (int i = 0; i < nents; i++) {
                    if (frame_word_ci_eq(e, ents[i].head_occ, qobj[0])) { tidx = i; break; }
                }
                if (tidx >= 0) {
                    int ans_loc = -1, ans_edge = -1;
                    if (before_adp > 0 && nqref == 1) {
                        for (size_t h = ents[tidx].history.n; h-- > 1;) {
                            if (frame_word_ci_eq(e, ents[tidx].history.v[h].occ, qref_loc[0])) {
                                ans_loc = ents[tidx].history.v[h - 1].occ;
                                ans_edge = ents[tidx].history.v[h - 1].edge;
                                break;
                            }
                        }
                    } else if (before_adp < 0 && ents[tidx].loc_occ >= 0) {
                        ans_loc = ents[tidx].loc_occ;
                        ans_edge = ents[tidx].loc_edge;
                    }
                    if (ans_loc >= 0 && ans_loc != focus) {
                        int pverb = edges[ans_edge].pred;
                        out->answer = ans_loc;
                        out->focus = focus;
                        out->premise = (Frame){ .verb = pverb };
                        out->query = (Frame){ .verb = qpred };
                        out->strength = 1.0; out->weakest = 1.0;
                        rely_annotation(e, out, e->focus_claim);
                        for (size_t h = 0; h < ents[tidx].history.n; h++) {
                            const ChainEdge *edge = &edges[ents[tidx].history.v[h].edge];
                            lp_pf_use_analysis_at(e, out, &cs[edge->clause], edge->pred);
                        }
                        lp_pf_use_analysis_at(e, out, &cs[nc - 1], qpred);
                        double c1 = e->words[pverb].confidence, c2 = e->words[qpred].confidence;
                        double cf = c1 > 0.0 && c2 > 0.0 ? fmin(c1, c2) : (c1 > 0.0 ? c1 : (c2 > 0.0 ? c2 : 0.0));
                        out->weakest = cf; out->strength = cf;
                        free_tracks(ents, nents);
                        lp_free(edges);
                        return 1;
                    }
                }
            }
            free_tracks(ents, nents);
        }
    }

    /* 1. Direct 1-hop copular equative match (symmetric LHS <-> RHS without ADP). */
    int best_occ = -1, best_clause = -1, best_pred = -1;
    for (int i = ne - 1; i >= 0; i--) {
        if (!edges[i].is_cop || edges[i].adp >= 0) continue;
        const int *val = NULL; int nv = 0;
        if (span_matches_ci(e, edges[i].lhs, edges[i].nl, qspan, nqs)) { val = edges[i].rhs; nv = edges[i].nr; }
        else if (span_matches_ci(e, edges[i].rhs, edges[i].nr, qspan, nqs)) { val = edges[i].lhs; nv = edges[i].nl; }
        if (!val) continue;
        const int *vnorm = val; int nvn = nv;
        strip_leading_det(e, val, nv, &vnorm, &nvn);
        if (nvn != 1 || vnorm[0] == focus) continue;
        if (best_occ >= 0 && !frame_word_ci_eq(e, best_occ, vnorm[0])) {
            out->ambiguous = 1;
            lp_free(edges);
            return 0;
        }
        if (best_occ < 0) { best_occ = vnorm[0]; best_clause = edges[i].clause; best_pred = edges[i].pred; }
    }
    if (best_occ >= 0) {
        out->answer = best_occ;
        out->focus = focus;
        out->premise = (Frame){ .verb = best_pred };
        out->query = (Frame){ .verb = qpred };
        out->strength = 1.0; out->weakest = 1.0;
        rely_annotation(e, out, e->focus_claim);
        lp_pf_use_analysis_at(e, out, &cs[best_clause], best_pred);
        lp_pf_use_analysis_at(e, out, &cs[nc - 1], qpred);
        if (out->weakest == 1.0) {
            double c1 = e->words[best_pred].confidence, c2 = e->words[qpred].confidence;
            double cf = c1 > 0.0 && c2 > 0.0 ? fmin(c1, c2) : (c1 > 0.0 ? c1 : (c2 > 0.0 ? c2 : 0.0));
            out->weakest = cf; out->strength = cf;
        }
        lp_free(edges);
        return 1;
    }

    /* 2. Directed multi-hop transitive chain over ADP-linked premises:
     *    walk LHS --[adp]--> RHS until reaching a unique terminal (cycle-safe).
     *    Require consistent ADP across chained hops so opposite prepositions
     *    never chain, and require the question focus to match the chain mode
     *    (ADV locative or direct chain with no extra unmatched tokens). */
    const int *cur_span = qspan;
    int cur_n = nqs;
    int chain_adp = -1;
    int hops = 0;
    uint8_t *used = lp_zalloc((size_t)ne);
    int *used_edges = lp_alloc((size_t)ne * sizeof *used_edges);
    int last_pred = -1;
    while (hops < ne) {
        int hit = -1;
        for (int i = ne - 1; i >= 0; i--) {
            if (used[i] || edges[i].adp < 0) continue;
            if (chain_adp >= 0 && !frame_word_ci_eq(e, chain_adp, edges[i].adp)) continue;
            if (!span_matches_norm(e, edges[i].lhs, edges[i].nl, cur_span, cur_n)) continue;
            if (hit >= 0) {
                /* Prefer most recent state update when same entity moved, else flag conflict on different targets. */
                if (!span_matches_norm(e, edges[hit].rhs, edges[hit].nr, edges[i].rhs, edges[i].nr)) {
                    if (edges[hit].is_cop && edges[i].is_cop) {
                        out->ambiguous = 1;
                        lp_free(used_edges); lp_free(used); lp_free(edges);
                        return 0;
                    }
                }
                continue;
            }
            hit = i;
        }
        if (hit < 0) break;
        used[hit] = 1;
        used_edges[hops++] = hit;
        last_pred = edges[hit].pred;
        if (edges[hit].is_cop) chain_adp = edges[hit].adp;
        cur_span = edges[hit].rhs;
        cur_n = edges[hit].nr;
        /* A non-copular motion update (e.g. "John went to the kitchen") terminates
         * at the destination unless a copular containment chain continues from it. */
    }
    if (hops > 0) {
        const int *vnorm = cur_span; int nvn = cur_n;
        strip_leading_det(e, cur_span, cur_n, &vnorm, &nvn);
        if (nvn == 1 && vnorm[0] != focus) {
            out->answer = vnorm[0];
            out->focus = focus;
            out->premise = (Frame){ .verb = last_pred };
            out->query = (Frame){ .verb = qpred };
            out->strength = 1.0; out->weakest = 1.0;
            rely_annotation(e, out, e->focus_claim);
            for (int h = 0; h < hops; h++) {
                const ChainEdge *edge = &edges[used_edges[h]];
                lp_pf_use_analysis_at(e, out, &cs[edge->clause], edge->pred);
            }
            lp_pf_use_analysis_at(e, out, &cs[nc - 1], qpred);
            if (out->weakest == 1.0) {
                double c1 = e->words[last_pred].confidence, c2 = e->words[qpred].confidence;
                double cf = c1 > 0.0 && c2 > 0.0 ? fmin(c1, c2) : (c1 > 0.0 ? c1 : (c2 > 0.0 ? c2 : 0.0));
                out->weakest = cf; out->strength = cf;
            }
            lp_free(used_edges); lp_free(used); lp_free(edges);
            return 1;
        }
    }
    /* 3. Gloss-grounded 2-hop compositional relation chaining:
     *    Premises of shape "LHS cop [DET] R1 ADP Y" and "Y cop [DET] R2 ADP TARGET"
     *    (e.g. "Alice is the mother of Bob. Bob is the father of Carol.") composed
     *    against a question asking for Q_REL of TARGET ("Who is Carol's grandmother?"),
     *    verified strictly against Q_REL's attested WordNet/CILI gloss in the substrate
     *    (R1 appears as the definition head before R2 as complement). */
    if (!e->st->witness_scoped && e->st->pg && e->st->rd &&
        e->st->lexical.np && !missing(e->st->lexical.sense) && e->st->fw->ngloss_predicate > 0) {
        typedef struct { int clause, pred, rel; const int *subj; int nsubj; const int *obj; int nobj; } RelEdge;
        RelEdge redges[32];
        int nre = 0;
        for (int i = 0; i < ne && nre < 32; i++) {
            if (!edges[i].is_cop || edges[i].adp >= 0) continue;
            const int *rn = edges[i].rhs; int nrn = edges[i].nr;
            strip_leading_det(e, edges[i].rhs, edges[i].nr, &rn, &nrn);
            if (nrn >= 3 && possible(e, rn[1], LP_UPOS_SLOT_ADP) &&
                !tag(e, rn[1], LP_UPOS_SLOT_NOUN) && !tag(e, rn[1], LP_UPOS_SLOT_PROPN) && !tag(e, rn[1], LP_UPOS_SLOT_DET)) {
                redges[nre++] = (RelEdge){
                    .clause = edges[i].clause, .pred = edges[i].pred, .rel = rn[0],
                    .subj = edges[i].lhs, .nsubj = edges[i].nl,
                    .obj = rn + 2, .nobj = nrn - 2
                };
            }
        }
        if (nre >= 2) {
            /* Parse question span into (q_rel, q_target_bytes/len) supporting both
             * prepositional ("[DET] Q_REL ADP TARGET") and genitive ("TARGET's Q_REL"). */
            const int *qn = qspan; int nqn = nqs;
            strip_leading_det(e, qspan, nqs, &qn, &nqn);
            int q_rel = -1;
            const uint8_t *qt_bytes = NULL; size_t qt_len = 0;
            const int *qt_span = NULL; int nqt_span = 0;
            if (nqn >= 3 && possible(e, qn[1], LP_UPOS_SLOT_ADP) &&
                !tag(e, qn[1], LP_UPOS_SLOT_NOUN) && !tag(e, qn[1], LP_UPOS_SLOT_PROPN)) {
                q_rel = qn[0]; qt_span = qn + 2; nqt_span = nqn - 2;
            } else if (nqn == 2) {
                const uint8_t *b0 = e->words[qn[0]].bytes; size_t l0 = e->words[qn[0]].len;
                if (b0 && l0 >= 3 && b0[l0 - 2] == '\'' && (b0[l0 - 1] == 's' || b0[l0 - 1] == 'S')) {
                    qt_bytes = b0; qt_len = l0 - 2; q_rel = qn[1];
                } else if (b0 && l0 >= 5 && b0[l0 - 4] == 0xE2 && b0[l0 - 3] == 0x80 && b0[l0 - 2] == 0x99 &&
                           (b0[l0 - 1] == 's' || b0[l0 - 1] == 'S')) {
                    qt_bytes = b0; qt_len = l0 - 4; q_rel = qn[1];
                } else if (qn[1] > qn[0] + 1) {
                    /* ICU UAX #29 splits "Carol's" into ["Carol", "'", "s"], where single-byte
                     * tier-0 tokens "'" and "s" sit between qn[0] and qn[1]. */
                    int has_apos = 0;
                    for (int t = qn[0] + 1; t < qn[1] && !has_apos; t++) {
                        if (e->words[t].bytes && e->words[t].len >= 1 &&
                            (e->words[t].bytes[0] == '\'' ||
                             (e->words[t].len >= 3 && e->words[t].bytes[0] == 0xE2 && e->words[t].bytes[1] == 0x80 && e->words[t].bytes[2] == 0x99)))
                            has_apos = 1;
                    }
                    if (has_apos) { qt_span = qn; nqt_span = 1; q_rel = qn[1]; }
                }
            } else if (nqn == 3) {
                int has_apos = 0;
                for (int t = qn[0] + 1; t < qn[1] && !has_apos; t++) {
                    if (e->words[t].bytes && e->words[t].len >= 1 &&
                        (e->words[t].bytes[0] == '\'' ||
                         (e->words[t].len >= 3 && e->words[t].bytes[0] == 0xE2 && e->words[t].bytes[1] == 0x80 && e->words[t].bytes[2] == 0x99)))
                        has_apos = 1;
                }
                if (has_apos || possible(e, qn[1], LP_UPOS_SLOT_PART) || !e->words[qn[1]].composed) {
                    qt_span = qn; nqt_span = 1; q_rel = qn[2];
                }
            }

            if (q_rel >= 0 && (qt_span || (qt_bytes && qt_len > 0))) {
                /* Collect connected 2-hop candidate pairs X --[R1]--> Y --[R2]--> TARGET. */
                typedef struct { int e1, e2, ans_occ; } Hop2;
                Hop2 cands[32]; int ncands = 0;
                for (int b = 0; b < nre && ncands < 32; b++) {
                    int obj_ok = 0;
                    if (qt_span) obj_ok = span_matches_norm(e, redges[b].obj, redges[b].nobj, qt_span, nqt_span);
                    else if (redges[b].nobj == 1 && e->words[redges[b].obj[0]].len == qt_len && e->words[redges[b].obj[0]].bytes) {
                        const uint8_t *ob = e->words[redges[b].obj[0]].bytes;
                        size_t pa = 0, pb = 0; int eq_ci = 1;
                        while (pa < qt_len && pb < qt_len && eq_ci) {
                            uint32_t ca, cb;
                            if (!lp_utf8_next(qt_bytes, qt_len, &pa, &ca) || !lp_utf8_next(ob, qt_len, &pb, &cb) ||
                                u_tolower((UChar32)ca) != u_tolower((UChar32)cb)) eq_ci = 0;
                        }
                        obj_ok = eq_ci && pa == qt_len && pb == qt_len;
                    }
                    if (!obj_ok) continue;
                    for (int a = 0; a < nre && ncands < 32; a++) {
                        if (a == b) continue;
                        if (!span_matches_norm(e, redges[a].obj, redges[a].nobj, redges[b].subj, redges[b].nsubj)) continue;
                        const int *sn = redges[a].subj; int nsn = redges[a].nsubj;
                        strip_leading_det(e, redges[a].subj, redges[a].nsubj, &sn, &nsn);
                        if (nsn != 1 || sn[0] == focus) continue;
                        cands[ncands++] = (Hop2){ a, b, sn[0] };
                    }
                }

                /* Only probe the substrate when a real connected 2-hop premise chain exists. */
                if (ncands > 0 && room(e)) {
                    lp_id qforms[2] = { e->words[q_rel].id, {{0}} };
                    int nqf = 1;
                    /* Lowercase form if needed */
                    if (e->words[q_rel].bytes && e->words[q_rel].len > 0 && e->words[q_rel].len < 128) {
                        uint8_t low[256]; size_t nl = 0;
                        for (size_t p = 0; p < e->words[q_rel].len; ) {
                            uint32_t cp;
                            if (!lp_utf8_next(e->words[q_rel].bytes, e->words[q_rel].len, &p, &cp)) break;
                            nl += lp_utf8_put((uint32_t)u_tolower((UChar32)cp), low + nl);
                        }
                        if (nl > 0) {
                            lp_id lid = lp_text_decompose(e->st->c, low, nl, NULL, NULL).id;
                            if (!eq(lid, qforms[0])) qforms[nqf++] = lid;
                        }
                    }
                    int nhs = 0;
                    Hold *hs = holds_relations_scoped(e->st->pg, qforms, nqf, &e->st->lexical.sense,
                                                      e->st->witness_scope, e->st->nwitness_scope, e->st->witness_scoped, &nhs);
                    e->st->trips++; e->st->work.db_probes++; e->st->work.rows_scanned += (uint64_t)nhs;
                    lp_id cids[16]; int ncili = 0;
                    if (nhs > 0) {
                        lp_id *senses = lp_alloc((size_t)nhs * sizeof *senses);
                        int ns = 0;
                        for (int r = 0; r < nhs && ns < 16; r++) {
                            if (!hs[r].claim || !hs[r].stood || !(hs[r].r.rating > LP_GLICKO_RATING)) continue;
                            lp_path sp = lp_path_of(hs[r].path, (size_t)hs[r].path_len);
                            if (sp.n != 3 || !eq(lp_path_id(sp, 1), e->st->lexical.sense)) continue;
                            senses[ns++] = lp_path_id(sp, 2);
                        }
                        if (ns > 0) {
                            uint64_t r0 = reader_trips(e->st->rd);
                            reader_prefetch_direct(e->st->rd, senses, (size_t)ns);
                            uint64_t rt = reader_trips(e->st->rd) - r0;
                            e->st->trips += rt; e->st->work.db_probes += rt;
                            lp_id *sparts = lp_alloc((size_t)e->st->lexical.np * sizeof *sparts);
                            for (int s = 0; s < ns && ncili < 16; s++) {
                                if (reader_parts(e->st->rd, &senses[s], sparts, (size_t)e->st->lexical.np) == (size_t)e->st->lexical.np) {
                                    lp_id cid = sparts[e->st->lexical.concept];
                                    int dup = 0;
                                    for (int k = 0; k < ncili && !dup; k++) dup = eq(cids[k], cid);
                                    if (!dup) cids[ncili++] = cid;
                                }
                            }
                            lp_free(sparts);
                        }
                        lp_free(senses);
                    }
                    holds_free(hs, nhs);

                    int verified_idx = -1, ambig = 0;
                    if (ncili > 0 && room(e)) {
                        int *hub = lp_zalloc((size_t)(2 * ncili) * sizeof *hub);
                        int ng = 0;
                        Hold *gh = holds_capped_scoped(e->st->pg, cids, ncili, 256, 1, 1,
                                                       e->st->witness_scope, e->st->nwitness_scope, e->st->witness_scoped, hub, &ng);
                        e->st->trips++; e->st->work.db_probes++; e->st->work.rows_scanned += (uint64_t)ng;
                        lp_id gids[16]; int ngids = 0;
                        for (int r = 0; r < ng && ngids < 16; r++) {
                            if (!gh[r].claim || !gh[r].stood || !(gh[r].r.rating > LP_GLICKO_RATING)) continue;
                            lp_path gp = lp_path_of(gh[r].path, (size_t)gh[r].path_len);
                            lp_claim_parts parts;
                            if (!lp_claim_decode(gp, &parts) || !parts.has_relation || !is_gloss_rel(e->st, &parts.rel)) continue;
                            gids[ngids++] = parts.obj;
                        }
                        holds_free(gh, ng);
                        lp_free(hub);

                        if (ngids > 0) {
                            uint64_t r0 = reader_trips(e->st->rd);
                            reader_prefetch(e->st->rd, gids, (size_t)ngids, 256);
                            uint64_t rt = reader_trips(e->st->rd) - r0;
                            e->st->trips += rt; e->st->work.db_probes += rt;
                            for (int g = 0; g < ngids && !ambig; g++) {
                                char *gtxt = reader_text(e->st->rd, &gids[g], 256);
                                if (!gtxt || !*gtxt) { free(gtxt); continue; }
                                PromptSegments gparts = {0}; PromptParents gnodes = {0}; Ref groot = {0};
                                if (lp_program_text_parts(e->st->c, (const uint8_t *)gtxt, strlen(gtxt), 0, &groot, &gparts, &gnodes)) {
                                    lp_id gwords[64]; int ngw = 0;
                                    for (size_t p = 0; p < gparts.n && ngw < 64; p++) {
                                        if (gparts.v[p].tier > 0) gwords[ngw++] = gparts.v[p].id;
                                    }
                                    for (int c = 0; c < ncands && !ambig; c++) {
                                        lp_id r1 = e->words[redges[cands[c].e1].rel].id;
                                        lp_id r2 = e->words[redges[cands[c].e2].rel].id;
                                        int p1 = -1, p2 = -1;
                                        for (int w = 0; w < ngw && w <= 3; w++) if (eq(gwords[w], r1)) { p1 = w; break; }
                                        if (p1 >= 0) {
                                            for (int w = p1 + 2; w < ngw; w++) if (eq(gwords[w], r2)) { p2 = w; break; }
                                        }
                                        if (p1 >= 0 && p2 >= 0) {
                                            if (verified_idx >= 0 && !frame_word_ci_eq(e, cands[verified_idx].ans_occ, cands[c].ans_occ))
                                                ambig = 1;
                                            else if (verified_idx < 0) verified_idx = c;
                                        }
                                    }
                                }
                                lp_vec_free(&gnodes); lp_vec_free(&gparts); free(gtxt);
                            }
                        }
                    }

                    if (ambig) {
                        out->ambiguous = 1;
                        lp_free(used_edges); lp_free(used); lp_free(edges);
                        return 0;
                    }
                    if (verified_idx >= 0) {
                        Hop2 win = cands[verified_idx];
                        out->answer = win.ans_occ;
                        out->focus = focus;
                        out->premise = (Frame){ .verb = redges[win.e1].pred };
                        out->query = (Frame){ .verb = qpred };
                        out->strength = 1.0; out->weakest = 1.0;
                        rely_annotation(e, out, e->focus_claim);
                        lp_pf_use_analysis_at(e, out, &cs[redges[win.e1].clause], redges[win.e1].pred);
                        lp_pf_use_analysis_at(e, out, &cs[redges[win.e2].clause], redges[win.e2].pred);
                        lp_pf_use_analysis_at(e, out, &cs[nc - 1], qpred);
                        if (out->weakest == 1.0) {
                            double c1 = e->words[redges[win.e1].pred].confidence, c2 = e->words[qpred].confidence;
                            double cf = c1 > 0.0 && c2 > 0.0 ? fmin(c1, c2) : (c1 > 0.0 ? c1 : (c2 > 0.0 ? c2 : 0.0));
                            out->weakest = cf; out->strength = cf;
                        }
                        lp_free(used_edges); lp_free(used); lp_free(edges);
                        return 1;
                    }
                }
            }
        }
    }

    lp_free(used_edges); lp_free(used); lp_free(edges);
    return 0;
}

/* Check whether any allowed prior declarative clause in a multi-turn session
 * is topically linked to the current question (shares a content token or
 * compatible Person=1 pronoun, targets Ring 2, or the question contains a
 * non-interrogative anaphoric pronoun). When false on a multi-turn turn,
 * frame binding yields cleanly to the substrate forward pass so general
 * factual follow-ups are never blocked by unrelated earlier dialogue. */
static int has_relevant_prior_premise(const Evidence *e, const Clause *cs, int n,
                                      const int *offsets, int total, const uint8_t *is_boundary,
                                      int focus, int *prior_neg_out){
    int prior_neg = 0;
    if (e->ring2_target_active) {
        if (prior_neg_out) *prior_neg_out = 0;
        return 1;
    }
    int cop_q = clause_copula_pred(e, &cs[n - 1], offsets[n - 1], total, is_boundary);
    int has_prior_decl = 0;
    for (int k = 0; k < n - 1; k++) {
        if (!lp_pf_premise_word_allowed(e, offsets[k])) continue;
        int prior_is_q = 0, prior_is_asst = 1;
        for (int j = 0; j < cs[k].n; j++) {
            int oj = cs[k].word[j];
            if (e->words[oj].polarity < 0) prior_neg = 1;
            if (!e->words[oj].assistant) prior_is_asst = 0;
            if (e->words[oj].interrogative) prior_is_q = 1;
        }
        if (prior_is_q || prior_is_asst) continue;
        int cop_k = clause_copula_pred(e, &cs[k], offsets[k], offsets[k + 1], is_boundary);
        if (cs[k].predicate < 0 && cop_k < 0)
            continue;
        has_prior_decl = 1;
        for (int a = 0; a < cs[k].n; a++) {
            int oa = cs[k].word[a];
            if (oa == cop_k || tag(e, oa, LP_UPOS_SLOT_ADP) || tag(e, oa, LP_UPOS_SLOT_AUX) ||
                tag(e, oa, LP_UPOS_SLOT_PART) || tag(e, oa, LP_UPOS_SLOT_CCONJ) ||
                tag(e, oa, LP_UPOS_SLOT_PUNCT) ||
                (tag(e, oa, LP_UPOS_SLOT_DET) && !e->words[oa].person1)) continue;
            for (int b = 0; b < cs[n - 1].n; b++) {
                int ob = cs[n - 1].word[b];
                if (ob == focus || ob == cop_q || tag(e, ob, LP_UPOS_SLOT_AUX)) continue;
                if (frame_word_ci_eq(e, oa, ob)) {
                    if (prior_neg_out) *prior_neg_out = prior_neg;
                    return 1;
                }
            }
        }
    }
    if (has_prior_decl) {
        int q_content = 0;
        for (int b = 0; b < cs[n - 1].n; b++) {
            int ob = cs[n - 1].word[b];
            if (ob == focus || ob == cop_q) continue;
            if (tag(e, ob, LP_UPOS_SLOT_PRON)) {
                if (prior_neg_out) *prior_neg_out = prior_neg;
                return 1;
            }
            if (!tag(e, ob, LP_UPOS_SLOT_ADP) && !tag(e, ob, LP_UPOS_SLOT_AUX) &&
                !tag(e, ob, LP_UPOS_SLOT_PART) && !tag(e, ob, LP_UPOS_SLOT_DET) &&
                !tag(e, ob, LP_UPOS_SLOT_CCONJ) && !tag(e, ob, LP_UPOS_SLOT_PUNCT))
                q_content++;
        }
        /* An underspecified single-entity copular query (e.g. "Where is Alice?")
         * in a session with declarative premises queries the session state rather
         * than a self-contained multi-anchor substrate relation. */
        if (q_content <= 1) {
            if (prior_neg_out) *prior_neg_out = prior_neg;
            return 1;
        }
    }
    if (prior_neg_out) *prior_neg_out = prior_neg;
    return 0;
}

FrameProjection lp_program_frames(State *st, FrameInput *history, int stored, FILE *r){
    FrameProjection out={ .ordinal=-1 };
    const Firmware *fw=st->fw;
    if (!fw->nframe || !st->pg || !st->rd || st->nocc<=0) return out;
    const lp_highway *hw=lp_highway_map(NULL);
    const lp_bank *upos=hw?lp_highway_bank(hw,"upos"):NULL;
    if (!upos || (st->witness_scoped && !st->nwitness_scope)) return out;
    Evidence e={.st=st,.schema=fw->id.frame,.hw=hw,.upos=upos};
    int valid=lp_program_frame_input(&e,history);
    FrameInput input=*history;
    if (valid<=0 || e.exhausted) {
        out.active=1;
        if (valid<0 || e.exhausted) st->work.truncated=1;
        out.reason=!valid ? "abstained: stored message failed identity verification" :
                   valid<0 ? "truncated: conversation occurrence index overflow" :
                   "truncated: historical evidence budget exhausted";
        return out;
    }
    int total=(int)input.words.n, base=input.current, n=0, start=1;
    int *offsets=lp_alloc(input.words.n*sizeof *offsets);
    uint8_t *is_boundary=lp_zalloc(input.words.n);
    for (int i=0;i<total;i++) {
        if (i && (e.words[i].message!=e.words[i-1].message ||
                  e.words[i].sentence!=e.words[i-1].sentence)) start=1;
        int boundary=0;
        for (int k=0;k<fw->nscope_stop;k++) if (eq(e.words[i].id,fw->id.scope_stop[k])) boundary=1;
        if (!boundary && (tag(&e,i,LP_UPOS_SLOT_SCONJ) || tag(&e,i,LP_UPOS_SLOT_PUNCT))) {
            /* An intra-word apostrophe (e.g. "Carol's", "don't", "l'homme") is a
             * possessive/elision mark, never a clause boundary. */
            int intra_apos = e.words[i].bytes && i > 0 && i + 1 < total && e.words[i - 1].composed &&
                             e.words[i + 1].bytes && e.words[i + 1].len > 0 && e.words[i + 1].bytes[0] > ' ' &&
                             ((e.words[i].len == 1 && e.words[i].bytes[0] == '\'') ||
                              (e.words[i].len == 3 && e.words[i].bytes[0] == 0xE2 && e.words[i].bytes[1] == 0x80 && e.words[i].bytes[2] == 0x99));
            if (!intra_apos) boundary = 1;
        }
        if (boundary) { is_boundary[i]=1; start=1; continue; }
        if (!e.words[i].composed) continue;
        if (start) offsets[n++]=i;
        start=0;
    }
    if (n<2 || offsets[n-1]<base) {
        lp_free(offsets); lp_free(is_boundary);
        return out;
    }
    /* Detect whether the current Ring-1 user turn explicitly targets a Ring-2
     * observed document by its attributed label (e.g. "email", "document",
     * "tool") or content ID. Ring-2 clauses remain quarantined unless targeted. */
    {
        lp_id matched_r2 = {{0}};
        int nmatched_r2 = 0;
        for (int i = 0; i < base; i++) {
            const FrameWord *w2 = &e.words[i];
            if (lp_pf_word_ring(w2) != LP_RING_OBSERVED || missing(w2->source_id)) continue;
            if (i > 0 && e.words[i - 1].message == w2->message) continue;
            char hex[33]; lp_id_hex(&w2->source_id, hex);
            int hit = 0;
            for (int j = base; j < total && !hit; j++) {
                if (!e.words[j].composed || is_boundary[j]) continue;
                if ((w2->source_label && w2->source_label[0] && frame_word_ci_str_eq(&e.words[j], w2->source_label)) ||
                    frame_word_ci_str_eq(&e.words[j], hex))
                    hit = 1;
            }
            if (hit) {
                if (nmatched_r2 == 0) { matched_r2 = w2->source_id; nmatched_r2 = 1; }
                else if (!eq(matched_r2, w2->source_id)) nmatched_r2++;
            }
        }
        if (nmatched_r2 == 1) {
            e.ring2_target_active = 1;
            e.ring2_target_id = matched_r2;
        }
    }
    /* Interrogative evidence belongs to an occurrence. Its position in the
     * clause is not a cross-linguistic invariant. Only Ring-1 clauses can supply
     * active obligations/foci; imperatives or embedded questions in Ring-2 text
     * never promote to active obligations. */
    lp_id feature=pair_id(e.schema[FB_PRON_TYPE],e.schema[FB_INTERROGATIVE]);
    int has_p1_feat = (fw->nperspective == 4 && !missing(fw->id.perspective_speaker));
    /* One focus test per current occurrence, optional UD Person=1 test per
     * composed word (zero extra DB trips), three arc tests per word, and one
     * voice test per nonempty clause. */
    lp_id *tests=lp_alloc((2*(size_t)st->nocc+(has_p1_feat ? input.words.n : 0)+3*input.words.n+(size_t)n)*sizeof *tests);
    int *candidates=lp_alloc(2*input.words.n*sizeof *candidates), nt=0, focus=-1;
    for (int i=offsets[n-1];i<total;i++) if (e.words[i].composed && !is_boundary[i] && lp_pf_word_ring(&e.words[i]) == LP_RING_USER) {
        candidates[nt]=i;
        tests[nt++]=pair_id(e.words[i].id,feature);
        /* Also test pre-apostrophe stem of elided interrogative contractions
         * (e.g. "what's" -> "what", "who's" -> "who", "qu'est" -> "qu"). */
        const uint8_t *wb = e.words[i].bytes;
        size_t wl = e.words[i].len;
        if (wb && wl >= 4) {
            size_t ap = 0;
            for (size_t k = 2; k < wl; k++) {
                if (wb[k] == '\'' || (k + 2 < wl && wb[k] == 0xE2 && wb[k + 1] == 0x80 && wb[k + 2] == 0x99)) {
                    ap = k; break;
                }
            }
            if (ap >= 2) {
                lp_id stem = lp_text_decompose(st->c, wb, ap, NULL, NULL).id;
                if (!missing(stem) && !eq(stem, e.words[i].id)) {
                    candidates[nt] = i;
                    tests[nt++] = pair_id(stem, feature);
                }
            }
        }
    }
    int *p1_test = has_p1_feat ? lp_alloc(input.words.n * sizeof *p1_test) : NULL;
    size_t p1_base = (size_t)nt;
    if (p1_test) {
        for (int i = 0; i < total; i++) {
            if (e.words[i].composed && !is_boundary[i]) {
                p1_test[i] = (int)p1_base;
                tests[p1_base++] = pair_id(e.words[i].id, fw->id.perspective_speaker);
            } else {
                p1_test[i] = -1;
            }
        }
    }
    Clause *cs=lp_zalloc((size_t)n*sizeof *cs);
    size_t *at=lp_alloc((size_t)n*sizeof *at), count=p1_base;
    int *positions=lp_alloc(input.words.n*sizeof *positions);
    int *raw=lp_alloc(input.words.n*sizeof *raw);
    lp_id *dets=lp_alloc(input.words.n*sizeof *dets);
    for (int k=0;k<n;k++) {
        Clause *c=&cs[k];
        c->word=positions+offsets[k];
        c->det_claims=dets+offsets[k];
        c->predicate=-1;
        c->focus=-1;
        int end=k+1<n?offsets[k+1]:total;
        for (int i=offsets[k];i<end;i++) if (e.words[i].composed && !is_boundary[i]) c->word[c->n++]=i;
        memcpy(raw+offsets[k],c->word,(size_t)c->n*sizeof *raw);
        c->raw_word=raw+offsets[k];
        c->raw_count=c->n;
    }
    lp_pf_resolve_predicates(&e,cs,n);
    if (cs[n-1].predicate>=0) {
        for (int k=0;k<n-1;k++) {
            if (cs[k].predicate>=0) continue;
            int up = clause_untagged_pred(&e, &cs[k], offsets[k], offsets[k+1], is_boundary);
            if (up>=0) { cs[k].predicate=up; cs[k].predicate_id=e.words[up].id; }
        }
    }
    for (int k=0;k<n;k++) {
        at[k]=count;
        count+=lp_pf_clause_tests(&e,&cs[k],tests+count);
    }
    /* Deduplicate operands across all turns. Restore every occurrence
     * from its key after reading all transport windows. */
    lp_idmap *keys=lp_idmap_new();
    for (size_t i=0;i<count;i++) lp_idmap_put(keys,tests+i,NULL);
    size_t nk=lp_idmap_count(keys);
    uint8_t *positive=lp_alloc(nk);
    for (size_t k=0;k<nk;) {
        size_t len=nk-k;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        probe(&e,lp_idmap_keys(keys)+k,(int)len,positive+k);
        k+=len;
    }
    uint8_t *seen=lp_alloc(count);
    for (size_t i=0;i<count;i++) seen[i]=positive[lp_idmap_find(keys,tests+i)];
    lp_free(positive); lp_idmap_free(keys);
    if (p1_test) {
        for (int i = 0; i < total; i++) {
            if (p1_test[i] >= 0 && seen[p1_test[i]] &&
                (possible(&e, i, LP_UPOS_SLOT_PRON) || possible(&e, i, LP_UPOS_SLOT_DET)) &&
                !tag(&e, i, LP_UPOS_SLOT_NOUN) && !tag(&e, i, LP_UPOS_SLOT_PROPN) && !tag(&e, i, LP_UPOS_SLOT_VERB))
                e.words[i].person1 = 1;
        }
        lp_free(p1_test);
    }
    int many=0;
    for (int i=0;i<nt;i++) if (seen[i]) {
        int o=candidates[i];
        /* Prepositions whose dominant UPOS is ADP (e.g. "on"), auxiliaries and
         * the clause's own predicate verb (e.g. "was" colliding with German
         * [was, PronType=Int]), and interior determiners attested by [w, det, next]
         * are not interrogative foci even when a cross-lingual UD homograph
         * carries PronType=Int. */
        if (tag(&e,o,LP_UPOS_SLOT_ADP) || tag(&e,o,LP_UPOS_SLOT_AUX) ||
            tag(&e,o,LP_UPOS_SLOT_PART) || tag(&e,o,LP_UPOS_SLOT_VERB) ||
            tag(&e,o,LP_UPOS_SLOT_NOUN) || tag(&e,o,LP_UPOS_SLOT_PROPN) ||
            (cs[n-1].predicate>=0 && o==cs[n-1].predicate)) continue;
        int is_det_w = 0;
        if (cs[n-1].predicate>=0 && allowed(&e,e.schema[FB_DET])) {
            for (int wi = 1; wi < cs[n-1].n && !is_det_w; wi++)
                if (cs[n-1].word[wi] == o && seen[at[n-1]+3+3*(size_t)wi]) is_det_w = 1;
        }
        if (is_det_w) continue;
        if (focus>=0 && focus!=o) many=1;
        else if (focus<0) { focus=o; e.focus_claim=tests[i]; }
    }
    if (st->trace_out) fprintf(st->trace_out,
        "FRAME %zu prior messages, %d prior occurrences, %d clauses, %zu distinct claims, focus=%d, predicate=%d\n",
        input.roots.n-1,base,n,nk,focus,cs[n-1].predicate);
    int copular_followup = 0;
    if (!e.exhausted && focus >= 0 && !many && cs[n-1].predicate < 0) {
        int has_aux = 0, q_content = 0;
        for (int j = 0; j < cs[n-1].n; j++) {
            int ob = cs[n-1].word[j];
            if (tag(&e, ob, LP_UPOS_SLOT_AUX)) has_aux = 1;
            else if (ob != focus &&
                     !tag(&e, ob, LP_UPOS_SLOT_ADP) && !tag(&e, ob, LP_UPOS_SLOT_PART) &&
                     !tag(&e, ob, LP_UPOS_SLOT_DET) && !tag(&e, ob, LP_UPOS_SLOT_CCONJ) &&
                     !tag(&e, ob, LP_UPOS_SLOT_PUNCT))
                q_content++;
        }
        for (int k = 0; k < n - 1 && has_aux && !copular_followup; k++) {
            if (!lp_pf_premise_word_allowed(&e, offsets[k])) continue;
            /* Prior interrogative questions and assistant fragments are not declarative premises. */
            int prior_is_q = 0, prior_is_asst = 1;
            for (int j = 0; j < cs[k].n; j++) {
                int oj = cs[k].word[j];
                if (!e.words[oj].assistant) prior_is_asst = 0;
                if (oj < total && e.words[oj].interrogative) prior_is_q = 1;
            }
            if (prior_is_q || prior_is_asst) continue;
            if (cs[k].predicate < 0 &&
                clause_copula_pred(&e, &cs[k], offsets[k], offsets[k + 1], is_boundary) < 0 &&
                clause_untagged_pred(&e, &cs[k], offsets[k], offsets[k + 1], is_boundary) < 0) continue;
            if (base > 0 && q_content <= 1) {
                copular_followup = 1;
                break;
            }
            for (int a = 0; a < cs[k].n && !copular_followup; a++) {
                int oa = cs[k].word[a];
                if (tag(&e, oa, LP_UPOS_SLOT_ADP) || tag(&e, oa, LP_UPOS_SLOT_AUX) ||
                    tag(&e, oa, LP_UPOS_SLOT_PART) || tag(&e, oa, LP_UPOS_SLOT_DET) ||
                    tag(&e, oa, LP_UPOS_SLOT_CCONJ) || tag(&e, oa, LP_UPOS_SLOT_PUNCT)) continue;
                for (int b = 0; b < cs[n-1].n && !copular_followup; b++)
                    if (cs[n-1].word[b] != focus && eq(e.words[oa].id, e.words[cs[n-1].word[b]].id))
                        copular_followup = 1;
            }
        }
    }
    if (e.exhausted || focus<0 || (!many && cs[n-1].predicate<0 && !copular_followup)) {
        if (e.exhausted) {
            out.active=1;
            out.reason="truncated: question evidence budget exhausted";
        }
        goto cleanup;
    }
    lp_id test=e.focus_claim;
    out.active=1;
    out.reason="abstained: no attested construction binds the requested role";
    Frames patterns={0}, premises={0}, questions={0};
    Solution ans={.answer=-1};
    DiscourseAlt *disc_alts=NULL;
    int ndisc_alts=0;
    int parsed=0;
    if (many) {
        out.reason="abstained: multiple interrogative bindings remain open";
        goto done;
    }
    for (int k=0;k<n;k++) {
        Clause *c=&cs[k];
        c->focus=k==n-1 ? focus : -1;
        if (!lp_pf_analyze(&e,c,k==n-1,tests+at[k],seen+at[k])) c->predicate=-1;
    }
    lp_pf_bind_passives(&e,cs,n);
    if (cs[n-1].predicate<0) {
        if (focus >= 0) {
            try_copular_equative(&e, cs, n, offsets, total, is_boundary, focus, &ans);
            if (ans.answer >= 0 || ans.ambiguous) goto resolve_answer;
        }
        if (e.st->fw->nkinship > 0 && focus >= 0) {
            lp_id kin_word = {{0}}; double kin_conf = 0.0; int kin_ambig = 0;
            if (lp_pf_try_kinship_graph(&e, total, focus, &kin_word, &kin_conf, &kin_ambig)) {
                out.ordinal = -1;
                out.prior_stored = 1;
                out.attested_surface = 1;
                out.proposal = (Prop){ .id = kin_word, .kind = P_BOUND, .occ = -1,
                                       .shape = INFINITY, .conf = kin_conf, .force = kin_conf };
                bit_union(st->pool, &out.proposal.by[CH_STRAND], &st->open);
                out.proposal.grounds = lp_owed(st, &out.proposal.by[CH_STRAND], &st->open);
                out.reason = NULL;
                goto done;
            }
            if (kin_ambig) {
                out.reason = "abstained: conflicting participant bindings";
                goto done;
            }
        }
        if (base > 0) {
            int prior_neg = 0;
            if (!has_relevant_prior_premise(&e, cs, n, offsets, total, is_boundary, focus, &prior_neg) && !prior_neg) {
                out.active = 0;
                out.reason = NULL;
                goto cleanup_done;
            }
        }
        out.reason="abstained: clause lacks a supported predicate or polarity analysis";
        goto done;
    }
    for (int k=0;k<n;k++) {
        Clause *c=&cs[k];
        if (c->predicate<0) continue;
        if (k < n - 1 && !lp_pf_premise_word_allowed(&e, c->predicate)) continue;
        int verb=c->predicate;
        if (!missing(e.words[verb].role_claim)) {
            Strand role={.id=e.words[verb].role_claim,.confidence=e.words[verb].confidence,.policy_weight=1};
            lp_push(&e.annotations,role);
        }
        parsed++;
    }
    if (parsed<2) {
        /* Try copular equative & prepositional chains before bailing when clean
         * language-scoped UD tags copula "is" strictly as AUX (so copular
         * premise clauses have no main VERB predicate). */
        if (focus >= 0) {
            try_copular_equative(&e, cs, n, offsets, total, is_boundary, focus, &ans);
            if (ans.answer >= 0 || ans.ambiguous) goto resolve_answer;
        }
        /* Try CILI kinship graph composition before bailing when commas split a
         * multi-sentence story into verbless appositive clauses. */
        if (e.st->fw->nkinship > 0 && focus >= 0) {
            lp_id kin_word = {{0}}; double kin_conf = 0.0; int kin_ambig = 0;
            if (lp_pf_try_kinship_graph(&e, total, focus, &kin_word, &kin_conf, &kin_ambig)) {
                out.ordinal = -1;
                out.prior_stored = 1;
                out.attested_surface = 1;
                out.proposal = (Prop){ .id = kin_word, .kind = P_BOUND, .occ = -1,
                                       .shape = INFINITY, .conf = kin_conf, .force = kin_conf };
                bit_union(st->pool, &out.proposal.by[CH_STRAND], &st->open);
                out.proposal.grounds = lp_owed(st, &out.proposal.by[CH_STRAND], &st->open);
                out.reason = NULL;
                goto done;
            }
            if (kin_ambig) {
                out.reason = "abstained: conflicting participant bindings";
                goto done;
            }
        }
        /* A prompt with no relevant declarative prior premise (e.g. a vocative
         * before a comma, prior questions/assistant replies, or an unrelated
         * earlier turn in the same session sharing no content terms with the
         * current question) has no local frame event to bind; yield cleanly to
         * the normal forward pass instead of aborting factual follow-ups. */
        int prior_neg = 0;
        int rel_prior = has_relevant_prior_premise(&e, cs, n, offsets, total, is_boundary, focus, &prior_neg);
        if (((base == 0 && parsed == 1 && cs[n - 1].predicate >= 0) ||
             (base > 0 && !rel_prior)) && !prior_neg) {
            out.active = 0;
            out.reason = NULL;
            goto cleanup_done;
        }
        out.reason="abstained: clause lacks a supported predicate or polarity analysis";
        goto done;
    }
    /* Fast CILI kinship graph composition before multi-clause VerbNet/FrameNet
     * role-frame crosswalks (zero DB probes when the question does not match
     * the 2-entity relational focus shape). */
    if (e.st->fw->nkinship > 0 && focus >= 0) {
        lp_id kin_word = {{0}}; double kin_conf = 0.0; int kin_ambig = 0;
        if (lp_pf_try_kinship_graph(&e, total, focus, &kin_word, &kin_conf, &kin_ambig)) {
            out.ordinal = -1;
            out.prior_stored = 1;
            out.attested_surface = 1;
            out.proposal = (Prop){ .id = kin_word, .kind = P_BOUND, .occ = -1,
                                   .shape = INFINITY, .conf = kin_conf, .force = kin_conf };
            bit_union(st->pool, &out.proposal.by[CH_STRAND], &st->open);
            out.proposal.grounds = lp_owed(st, &out.proposal.by[CH_STRAND], &st->open);
            out.reason = NULL;
            goto done;
        }
        if (kin_ambig) {
            out.reason = "abstained: conflicting participant bindings";
            goto done;
        }
    }
    /* On a multi-turn session, skip expensive VerbNet/FrameNet example scans
     * and yield cleanly to the substrate forward pass whenever no allowed prior
     * declarative clause is topically relevant to this self-contained question. */
    if (base > 0) {
        int prior_neg = 0;
        if (!has_relevant_prior_premise(&e, cs, n, offsets, total, is_boundary, focus, &prior_neg) && !prior_neg) {
            out.active = 0;
            out.reason = NULL;
            goto cleanup_done;
        }
    }
    lp_pf_index_examples(&e,cs,n);
    if (!e.senses.n) out.reason="abstained: no permitted sense links for the identified predicates";
    else if (!e.slots.n) out.reason="abstained: no permitted role inventory for the identified senses";
    lp_pf_crosswalks(&e);
    lp_pf_templates(&e,&patterns);
    lp_pf_case_markers(&e,&patterns,cs,n);
    lp_pf_role_frames(&e,cs,n);
    for (int k=0;k<n;k++) {
        if (cs[k].predicate<0) continue;
        if (k < n - 1 && !lp_pf_premise_word_allowed(&e, cs[k].predicate)) continue;
        Frames *dest=k==n-1?&questions:&premises;
        for (size_t j=0;j<patterns.n;j++) {
            Frame f;
            if (lp_pf_bind_frame(&e,&cs[k],&patterns.v[j],&f)) lp_push(dest,f);
        }
    }
    for (size_t p=0;p<premises.n;p++)
        for (size_t q=0;q<questions.n;q++) unify(&e,&premises.v[p],&questions.v[q],focus,cs,n,&ans);
    if (ans.answer < 0 && !ans.ambiguous)
        lp_pf_try_structural_analogy(&e, cs, n, focus, &patterns, &questions, &ans);
    if (ans.answer < 0 && !ans.ambiguous)
        try_copular_equative(&e, cs, n, offsets, total, is_boundary, focus, &ans);
    if (ans.answer < 0 && !ans.ambiguous && e.st->fw->nkinship > 0) {
        lp_id kin_word = {{0}}; double kin_conf = 0.0; int kin_ambig = 0;
        if (lp_pf_try_kinship_graph(&e, total, focus, &kin_word, &kin_conf, &kin_ambig)) {
            out.ordinal = -1;
            out.prior_stored = 1;
            out.attested_surface = 1;
            out.proposal = (Prop){ .id = kin_word, .kind = P_BOUND, .occ = -1,
                                   .shape = INFINITY, .conf = kin_conf, .force = kin_conf };
            bit_union(st->pool, &out.proposal.by[CH_STRAND], &st->open);
            out.proposal.grounds = lp_owed(st, &out.proposal.by[CH_STRAND], &st->open);
            out.reason = NULL;
            goto done;
        }
        if (kin_ambig) ans.ambiguous = 1;
    }
resolve_answer:
    if (base > 0 && ans.answer < 0 && !ans.ambiguous && !e.saturated && !e.exhausted) {
        int prior_neg = 0;
        if (!has_relevant_prior_premise(&e, cs, n, offsets, total, is_boundary, focus, &prior_neg) && !prior_neg) {
            out.active = 0;
            out.reason = NULL;
            goto cleanup_done;
        }
    }
    if (ans.ambiguous) out.reason="abstained: conflicting participant bindings";
    else {
        if (ans.answer>=0 && tag(&e,ans.answer,LP_UPOS_SLOT_PRON)) {
            disc_alts=lp_alloc(input.words.n*sizeof *disc_alts);
            int resolved = resolve_pronoun_antecedent(&e, cs, n, ans.answer, ans.premise.verb, &ans, disc_alts, &ndisc_alts);
            if (resolved >= 0 && !ndisc_alts) ans.answer = resolved;
            else {
                out.reason=ndisc_alts ? "abstained: competing pronoun antecedents" : "abstained: pronoun has no verified antecedent";
                ans.answer = -1;
            }
        }
        if (ans.answer>=0 && !missing(ans.answer_id) && lp_program_is_realizable_id(st,hw,&ans.answer_id)) {
            out.ordinal = -1;
            out.prior_stored = 1;
            out.attested_surface = 1;
            out.proposal = (Prop){ .id = ans.answer_id, .kind = P_BOUND, .occ = -1,
                                   .shape = INFINITY, .conf = ans.weakest, .force = ans.strength };
            bit_union(st->pool, &out.proposal.by[CH_STRAND], &st->open);
            out.proposal.grounds = lp_owed(st, &out.proposal.by[CH_STRAND], &st->open);
            out.reason = NULL;
        } else if (ans.answer>=0 && lp_program_is_realizable_id(st,hw,&e.words[ans.answer].id)) {
            out.ordinal=ans.answer;
            out.proposal=(Prop){ .id=e.words[ans.answer].id, .kind=P_BOUND, .occ=ans.answer<base ? -1 : ans.answer-base,
                                  .shape=INFINITY, .conf=ans.weakest, .force=ans.strength };
            for (int k=0;k<n;k++) {
                int end=k+1<n?offsets[k+1]:total;
                int in_event=(cs[k].predicate==ans.premise.verb || cs[k].predicate==ans.query.verb ||
                              (ans.premise.verb>=offsets[k] && ans.premise.verb<end) ||
                              (ans.query.verb>=offsets[k] && ans.query.verb<end));
                int in_ant=(!in_event && ans.answer>=offsets[k] && ans.answer<end);
                int in_checked_premise=0;
                if (!in_event && !in_ant && k < n - 1 && cs[k].predicate>=0) {
                    in_checked_premise = 1;
                }
                if (!in_event && !in_ant && !in_checked_premise && k < n - 1 && !ans.premise.predicate)
                    in_checked_premise = 1;
                if (!in_event && !in_ant && !in_checked_premise) continue;
                for (int i=offsets[k];i<end;i++)
                    if (i>=base && e.words[i].composed && (in_event || i==ans.answer || !st->oov_occ[i-base]))
                        bit_set(st->pool, &out.proposal.by[CH_STRAND],i-base);
            }
            out.proposal.grounds=lp_owed(st,&out.proposal.by[CH_STRAND],&st->open);
            out.reason=NULL;
        }
    }
done:
    if (e.saturated) {
        st->work.truncated=1;
        out.ordinal=-1;
        out.reason="truncated: saturated frame lookup leaves competing bindings unresolved";
    }
    if (e.exhausted || envelope_hit(st)) {
        out.ordinal=-1;
        out.reason="truncated: frame evidence budget exhausted";
    }
    if (out.ordinal>=0 && out.ordinal<base && e.words[out.ordinal].message < st->stored_count) out.prior_stored=1;
    else if (out.ordinal>=0 && out.ordinal<base) {
        const FrameWord *w=e.words+out.ordinal;
        out.prior_answer=malloc(w->len+1);
        if (out.prior_answer) {
            memcpy(out.prior_answer,w->bytes,w->len);
            out.prior_answer[w->len]=0;
            out.prior_length=w->len;
        } else {
            out.ordinal=-1;
            out.reason="error: prior answer allocation failed";
        }
    }
    if (!out.reason && (e.ring2_target_active || (out.ordinal >= 0 && lp_pf_word_ring(&e.words[out.ordinal]) == LP_RING_OBSERVED))) {
        out.ring2_tainted = 1;
        out.ring2_source_id = (out.ordinal >= 0 && !missing(e.words[out.ordinal].source_id))
            ? e.words[out.ordinal].source_id : e.ring2_target_id;
    }
    if (r) {
        fprintf(r,"{\"event\":\"binding\",\"focus\":%d,\"clauses\":%d,\"parsed\":%d,"
                "\"senses\":%zu,\"slots\":%zu,\"links\":%zu,\"predicates\":%zu,"
                "\"templates\":%zu,\"premises\":%zu,\"questions\":%zu,\"saturated\":%s",
                focus,n,parsed,e.senses.n,e.slots.n,e.links.n,e.predicates.n,patterns.n,
                premises.n,questions.n,e.saturated?"true":"false");
        fprintf(r,",\"history_messages\":%zu,\"current_offset\":%d",input.roots.n-1,base);
        write_id(r,"program_id",st->program_id);
        write_id(r,"focus_claim",test);
        write_id(r,"alias_relation",e.schema[FB_ALIAS]);
        fprintf(r,",\"class_pairs\":%zu,\"mapping_edges\":%zu,\"role_paths\":%zu",e.pairs.n,e.mappings.n,e.roles.n);
        fputs(",\"analyses\":[",r);
        for (int a=0;a<n;a++) {
            Clause *c=&cs[a];
            fprintf(r,"%s{\"predicate_index\":%d,\"words\":[",a?",":"",c->predicate);
            for (int j=0;j<c->n;j++) fprintf(r,"%s%d",j?",":"",c->word[j]);
            fputc(']',r);
            fputs(",\"determiner_claims\":[",r);
            for(int i=0;i<c->ndet;i++){
                char id[33]; lp_id_hex(&c->det_claims[i],id);
                fprintf(r,"%s\"%s\"",i?",":"",id);
            }
            fputc(']',r);
            if (!missing(c->stem_claim)) write_id(r,"stem_claim",c->stem_claim);
            if (!missing(c->aux_claim)) write_id(r,"aux_claim",c->aux_claim);
            if (!missing(c->voice_claim)) write_id(r,"voice_claim",c->voice_claim);
            if (!missing(c->case_claim)) write_id(r,"case_claim",c->case_claim);
            if (!missing(c->agent_claim)) write_id(r,"agent_claim",c->agent_claim);
            fputc('}',r);
        }
        fputs("],\"alternatives\":[",r);
        size_t shown=0;
        for (size_t t=0;t<premises.n+questions.n;t++) {
            const Frame *f=t<premises.n?&premises.v[t]:&questions.v[t-premises.n];
            fprintf(r,"%s{\"verb\":%d",shown++?",":"",f->verb);
            write_id(r,"sense",f->sense);
            write_id(r,"example",f->example);
            fputs(",\"slots\":[",r);
            for (int j=0;j<f->n;j++) {
                char id[33]; lp_id_hex(&f->args[j].arg->rel,id);
                fprintf(r,"%s\"%s\"",j?",":"",id);
            }
            fputs("]}",r);
        }
        fputs("],\"aliases\":[",r);
        shown=0;
        for (size_t t=0;t<e.links.n;t++) {
            const Strand *a=&e.links.v[t];
            if (!eq(a->rel,e.schema[FB_ALIAS])) continue;
            fprintf(r,"%s{\"index\":%zu",shown++?",":"",t);
            if (!missing(a->rel)) write_id(r,"relation",a->rel);
            write_id(r,"claim",a->id); write_id(r,"slot",a->a); write_id(r,"label",a->b);
            fputc('}',r);
        }
        fputc(']',r);
        if (ndisc_alts > 0) {
            fputs(",\"discourse_alternatives\":[",r);
            for (int da = 0; da < ndisc_alts; da++) {
                fprintf(r,"%s{\"index\":%d,\"clause\":%d,\"subject\":%s", da ? "," : "",
                        disc_alts[da].occ, disc_alts[da].clause_idx, disc_alts[da].is_subject ? "true" : "false");
                write_id(r,"id",e.words[disc_alts[da].occ].id);
                fputc('}',r);
            }
            fputc(']',r);
        }
        if (out.ordinal>=0) {
            fprintf(r,",\"answer_index\":%d",out.ordinal);
            size_t message=e.words[out.ordinal].message;
            fprintf(r,",\"answer_message_index\":%zu",message);
            write_id(r,"answer_message_id",input.roots.v[message]);
            write_id(r,"answer",out.proposal.id);
            if (out.ring2_tainted) {
                fputs(",\"ring2_tainted\":true", r);
                if (!missing(out.ring2_source_id)) write_id(r, "ring2_source_id", out.ring2_source_id);
            }
            fprintf(r,",\"strength\":%.17g,\"minimum_standing\":%.17g,\"strands\":[",ans.strength,ans.weakest);
            for (size_t i=0;i<ans.evidence.n;i++) {
                const Strand *x=ans.evidence.v+i;
                fprintf(r,"%s{\"standing\":%.17g,\"policy_weight\":%.17g,\"weight\":%.17g",i?",":"",
                        x->confidence,x->policy_weight,lp_cond_series(x->confidence,x->policy_weight));
                write_id(r,"claim",x->id);
                fputc('}',r);
            }
            fputc(']',r);
            if (ans.premise.predicate && ans.premise.sense_link) write_frame(r,&e,"premise",&ans.premise);
            if (ans.query.predicate && ans.query.sense_link) write_frame(r,&e,"query",&ans.query);
            fputs(",\"mapping_claims\":[",r);
            for (int i=0;i<ans.nsupport;i++) {
                char h[33]; lp_id_hex(&ans.support[i],h);
                fprintf(r,"%s\"%s\"",i?",":"",h);
            }
            fputc(']',r);
        } else if (out.reason) { fputs(",\"reason\":",r); lp_fput_json(r,out.reason); }
        fputs("}\n",r);
    }
cleanup_done:
    lp_vec_free(&ans.evidence);
    lp_free(disc_alts);
    lp_vec_free(&e.mappings); lp_vec_free(&e.pairs); lp_vec_free(&e.roles);
    lp_vec_free(&patterns); lp_vec_free(&premises); lp_vec_free(&questions);
    lp_vec_free(&e.lemmas); lp_vec_free(&e.senses); lp_vec_free(&e.slots);
    lp_vec_free(&e.links); lp_vec_free(&e.predicates);
    lp_vec_free(&e.bridges);
    lp_vec_free(&e.word_frames);
cleanup:
    lp_free(raw); lp_free(positions); lp_free(dets); lp_free(at); lp_free(cs);
    lp_free(candidates); lp_free(seen); lp_free(tests); lp_free(offsets); lp_free(is_boundary);
    lp_vec_free(&e.annotations);
    return out;
}
