/* Frame projection over scoped standings. Never bind a participant from
 * the sentence of a corpus example. It supplies an ordered construction
 * and sense-specific slots. Only prompt occurrences fill those slots. */
#include "program_evidence.h"

typedef struct {
    int pos, occ;
    const Strand *arg;
    lp_id first, last, marker_claim, marker_tag, marker_source;
    double marker_weight;
    int marker_occ;
} Argument;
typedef struct {
    lp_id sense, example;
    const Strand *predicate, *sense_link, *lemma;
    int verb, n, before, passive;
    Argument args[FW_CHAIN];
} Frame;
typedef lp_vec(Frame) Frames;
typedef struct {
    int word[MAXOCC], n, focus, passive, predicate, auxiliary;
    lp_id predicate_id;
    lp_id aux_claim, voice_claim, agent_claim, case_claim;
    lp_id det_claims[MAXOCC];
    int ndet;
} Clause;

typedef struct {
    int occ;
    int clause_idx;
    int is_subject;
} DiscourseAlt;

static inline lp_id clause_pred_id(const State *st, const Clause *c){
    return !missing(c->predicate_id) ? c->predicate_id : (c->predicate >= 0 ? st->occ[c->predicate] : (lp_id){{0}});
}

/* When UAX #29 splits an agglutinative verb+auxiliary on a script transition
 * (e.g. Han+Hiragana "渡"+"した" where UD attests [渡し, VERB], or "受け"+"取"+"っ"+"たか"
 * where UD attests [受け取っ, VERB]), probe attested Tier-0 codepoint prefix compositions
 * ONLY across strictly contiguous prompt segments (zero whitespace separator between them). */
static int resolve_agglutinative_predicate(Evidence *e, Clause *c){
    State *st = e->st;
    Reader *rd = st->rd;
    const lp_tier0_record *verb_rec = lp_highway_at(e->hw, e->upos->list, LP_UPOS_SLOT_VERB);
    if (!verb_rec || !rd || c->n < 2) return 0;
    for (int start = 0; start <= c->n - 2; start++) {
        int max_span = c->n - start;
        if (max_span > 6) max_span = 6;
        for (int span = max_span; span >= 2; span--) {
            /* Only merge segments with no separator vertex between them in st->occ. */
            int contiguous = 1;
            for (int k = 1; k < span; k++) {
                if (c->word[start + k] != c->word[start + k - 1] + 1) { contiguous = 0; break; }
            }
            if (!contiguous) continue;
            /* Never swallow an ADP postposition or focus interrogative into a verb stem. */
            int has_nonverb_part = 0;
            for (int k = 0; k < span; k++) {
                int o = c->word[start + k];
                if (o == c->focus || tag(e, o, LP_UPOS_SLOT_ADP) || tag(e, o, LP_UPOS_SLOT_PUNCT)) {
                    has_nonverb_part = 1;
                    break;
                }
            }
            if (has_nonverb_part) continue;
            lp_id cps[64];
            size_t ncp = 0;
            int valid = 1;
            for (int k = 0; k < span && valid; k++) {
                lp_id tid = st->occ[c->word[start + k]];
                int64_t cp = lp_tier0_codepoint(lp_tier0_map(NULL), &tid);
                if (cp >= 0) {
                    if (ncp >= 64) { valid = 0; break; }
                    cps[ncp++] = tid;
                } else {
                    lp_id sub[32];
                    size_t ns = reader_parts(rd, &tid, sub, 32);
                    if (!ns || ns > 32 || ncp + ns > 64) { valid = 0; break; }
                    for (size_t s = 0; s < ns; s++) cps[ncp++] = sub[s];
                }
            }
            if (!valid || ncp < 2) continue;
            lp_id tests[64];
            lp_id stems[64];
            int nt = 0;
            for (size_t k = ncp; k >= 2 && nt < 64; k--) {
                if (ncp - k > 4) break;
                lp_id stem;
                lp_id_compose(cps, k, &stem);
                stems[nt] = stem;
                tests[nt++] = pair_id(stem, verb_rec->id);
            }
            if (!nt) continue;
            uint8_t ok[64];
            probe(e, tests, nt, ok);
            for (int t = 0; t < nt; t++) {
                if (!ok[t]) continue;
                /* Collapse the contiguous verb+inflection span into a single predicate slot at `start`. */
                c->predicate = c->word[start];
                c->predicate_id = stems[t];
                int tail = start + span;
                int keep = start + 1;
                for (int r = tail; r < c->n; r++) c->word[keep++] = c->word[r];
                c->n = keep;
                return 1;
            }
        }
    }
    return 0;
}

static void index_examples(Evidence *e, Clause *clauses, int nc){
    State *st = e->st;
    lp_idmap *words = lp_idmap_new(), *senses = lp_idmap_new(), *slots = lp_idmap_new(), *examples = lp_idmap_new();
    const lp_list *pb = lp_highway_list(e->hw, "pbroleset");
    for (int c = 0; c < nc; c++) {
        if (clauses[c].predicate >= 0) {
            lp_id pid = clause_pred_id(st, &clauses[c]);
            lp_idmap_put(words, &pid, NULL);
        }
    }
    collect(e, words, &e->schema[FB_LEMMA], &e->lemmas);
    size_t nwords=lp_idmap_count(words);
    for (size_t i = 0; i < e->lemmas.n; i++) {
        Strand *l = &e->lemmas.v[i];
        if ((size_t)lp_idmap_find(words,&l->a) < nwords) lp_idmap_put(words,&l->b,NULL);
    }
    collect(e, words, &e->schema[FB_SENSE], &e->senses);
    for (size_t i = 0; i < e->senses.n; i++) {
        Strand *x = &e->senses.v[i];
        if (pb && lp_highway_slot(e->hw,pb,&x->b) >= 0) lp_idmap_put(senses,&x->b,NULL);
    }
    /* Cross-language ILI crosswalk via firmware lexicalization (e.g. [渡す, lexical sense, [渡す, jpn, i32898]]
     * -> [give, eng, i32898] -> [give, sense, give.01]) when a predicate has no direct pbroleset link. */
    if (!missing(st->lexical.sense) && st->lexical.np >= 3 && st->lexical.concept >= 0 && st->lexical.concept < 3) {
        lp_idmap *unmapped = lp_idmap_new();
        for (size_t i = 0; i < lp_idmap_count(words); i++) {
            const lp_id *wid = lp_idmap_key(words, i);
            int has_pb = 0;
            for (size_t j = 0; j < e->senses.n && !has_pb; j++) {
                if (eq(e->senses.v[j].a, *wid) && pb && lp_highway_slot(e->hw, pb, &e->senses.v[j].b) >= 0)
                    has_pb = 1;
            }
            if (!has_pb) lp_idmap_put(unmapped, wid, NULL);
        }
        if (lp_idmap_count(unmapped) > 0 && room(e)) {
            Strands lex_src = { 0 };
            collect(e, unmapped, &st->lexical.sense, &lex_src);
            lp_idmap *lex_tuples = lp_idmap_new();
            for (size_t i = 0; i < lex_src.n; i++) {
                lp_id tid = lp_idmap_find(unmapped, &lex_src.v[i].a) >= 0 ? lex_src.v[i].b : lex_src.v[i].a;
                lp_idmap_put(lex_tuples, &tid, NULL);
            }
            if (lp_idmap_count(lex_tuples) > 0 && room(e)) {
                reader_prefetch_direct(st->rd, lp_idmap_keys(lex_tuples), lp_idmap_count(lex_tuples));
                lp_idmap *ilis = lp_idmap_new();
                lp_id ili_src_word[128];
                lp_id ili_id_arr[128];
                int n_ili_map = 0;
                for (size_t i = 0; i < lex_src.n; i++) {
                    lp_id word_id, tuple_id;
                    if (lp_idmap_find(unmapped, &lex_src.v[i].a) >= 0) {
                        word_id = lex_src.v[i].a; tuple_id = lex_src.v[i].b;
                    } else if (lp_idmap_find(unmapped, &lex_src.v[i].b) >= 0) {
                        word_id = lex_src.v[i].b; tuple_id = lex_src.v[i].a;
                    } else continue;
                    lp_id parts[4];
                    if (reader_parts(st->rd, &tuple_id, parts, 4) == (size_t)st->lexical.np) {
                        lp_id ili = parts[st->lexical.concept];
                        lp_idmap_put(ilis, &ili, NULL);
                        if (n_ili_map < 128) {
                            ili_src_word[n_ili_map] = word_id;
                            ili_id_arr[n_ili_map] = ili;
                            n_ili_map++;
                        }
                    }
                }
                if (lp_idmap_count(ilis) > 0 && room(e)) {
                    Strands peers = { 0 };
                    collect(e, ilis, NULL, &peers);
                    lp_idmap *peer_words = lp_idmap_new();
                    lp_id peer_to_src_w[256], peer_to_peer_w[256];
                    int n_pw = 0;
                    for (size_t i = 0; i < peers.n; i++) {
                        if (eq(peers.v[i].b, (lp_id){{0}})) continue;
                        for (int m = 0; m < n_ili_map; m++) {
                            if (!eq(peers.v[i].b, ili_id_arr[m])) continue;
                            if (eq(peers.v[i].a, ili_src_word[m])) continue;
                            lp_idmap_put(peer_words, &peers.v[i].a, NULL);
                            if (n_pw < 256) {
                                peer_to_peer_w[n_pw] = peers.v[i].a;
                                peer_to_src_w[n_pw] = ili_src_word[m];
                                n_pw++;
                            }
                        }
                    }
                    if (lp_idmap_count(peer_words) > 0 && room(e)) {
                        Strands bridged = { 0 };
                        collect(e, peer_words, &e->schema[FB_SENSE], &bridged);
                        for (size_t i = 0; i < bridged.n; i++) {
                            Strand b = bridged.v[i];
                            if (!pb || lp_highway_slot(e->hw, pb, &b.b) < 0) continue;
                            for (int m = 0; m < n_pw; m++) {
                                if (!eq(peer_to_peer_w[m], b.a)) continue;
                                Strand mapped = b;
                                mapped.a = peer_to_src_w[m];
                                lp_push(&e->senses, mapped);
                                lp_idmap_put(senses, &mapped.b, NULL);
                            }
                        }
                        lp_vec_free(&bridged);
                    }
                    lp_idmap_free(peer_words);
                    lp_vec_free(&peers);
                }
                lp_idmap_free(ilis);
            }
            lp_idmap_free(lex_tuples);
            lp_vec_free(&lex_src);
        }
        lp_idmap_free(unmapped);
    }
    collect(e, senses, &e->schema[FB_SLOT], &e->slots);
    for (size_t i = 0; i < e->slots.n; i++) {
        Strand *x = &e->slots.v[i];
        if (lp_idmap_find(senses, &x->a) >= 0) lp_idmap_put(slots,&x->b,NULL);
    }
    collect(e, slots, NULL, &e->links);
    for (size_t i = 0; i < e->links.n; i++) {
        Strand *x = &e->links.v[i];
        if (lp_idmap_find(slots,&x->rel) >= 0) lp_idmap_put(examples,&x->a,NULL);
    }
    collect(e, examples, &e->schema[FB_PREDICATE], &e->predicates);
    lp_idmap_free(words); lp_idmap_free(senses); lp_idmap_free(slots); lp_idmap_free(examples);
}

static const Strand *edge(const Strands *set, lp_id a, lp_id r, lp_id b){
    for (size_t i = 0; i < set->n; i++) {
        const Strand *x = &set->v[i];
        if (eq(x->a,a) && eq(x->rel,r) && eq(x->b,b)) return x;
    }
    return NULL;
}
static const Strand *slot_of(const Evidence *e, lp_id sense, lp_id slot){
    return edge(&e->slots, sense, e->schema[FB_SLOT], slot);
}

/* SemLink attests a mapping [roleset, class] and, separately, each
 * [mapping, ARGn, thematic role]. Verify both before using a shared role.
 * A slot's other annotations (UPOS, class, frame, etc.) aren't roles. */
static void crosswalks(Evidence *e){
    const lp_list *classes=lp_highway_list(e->hw,"vnclass");
    if (!classes || !e->slots.n) return;
    lp_idmap *pairs=lp_idmap_new(), *wanted=lp_idmap_new();
    for (size_t i=0;i<e->slots.n;i++) {
        const Strand *slot=&e->slots.v[i];
        for (size_t j=0;j<e->links.n;j++) {
            const Strand *link=&e->links.v[j];
            if (!missing(link->rel) || !eq(link->a,slot->b) ||
                lp_highway_slot(e->hw,classes,&link->b)<0) continue;
            lp_id id=pair_id(slot->a,link->b);
            lp_idmap_put(pairs,&id,NULL);
        }
    }
    size_t n=lp_idmap_count(pairs);
    if (n && room(e)) {
        uint8_t *seen=malloc(n);
        const lp_id *ids=lp_idmap_keys(pairs);
        State *st=e->st;
        lp_rating *ratings=malloc(n*sizeof *ratings);
        standings_of_ids(st->pg,ids,(int)n,st->witness_scope,st->nwitness_scope,st->witness_scoped,ratings,NULL,seen);
        st->trips++; st->work.db_probes++;
        for (size_t j=0;j<n;j++) if (seen[j]) {
            st->work.rows_scanned++;
            if (!(ratings[j].rating>LP_GLICKO_RATING)) continue;
            lp_idmap_put(wanted,&ids[j],NULL);
            Strand s={.id=ids[j],.confidence=lp_confidence(&ratings[j],st->fw->k),.policy_weight=1};
            lp_push(&e->pairs,s);
        }
        free(ratings);
        free(seen);
        collect(e,wanted,NULL,&e->mappings);
    }
    lp_idmap_free(pairs); lp_idmap_free(wanted);
}

/* Compare a typed slot [sense, n] with the numbered SemLink argument. The
 * schema prefix comes from the active firmware; no decimal ordinals are
 * interpreted as universal participant identities. */
static int same_number(Evidence *e,lp_id sense,lp_id slot,lp_id argument){
    Reader *rd=e->st->rd;
    lp_id parts[2], name[MAXOCC], prefix, suffix;
    if (reader_parts(rd,&slot,NULL,0)!=2 || reader_parts(rd,&slot,parts,2)!=2 ||
        !eq(parts[0],sense)) return 0;
    size_t n=reader_parts(rd,&argument,NULL,0);
    if (n<2 || n>MAXOCC || reader_parts(rd,&argument,name,n)!=n) return 0;
    for (size_t k=1;k<n;k++) {
        lp_id_compose(name,k,&prefix);
        if (!eq(prefix,e->schema[FB_ARG_PREFIX])) continue;
        lp_id_compose(name+k,n-k,&suffix);
        if (eq(suffix,parts[1])) return 1;
    }
    return 0;
}
static void index_roles(Evidence *e){
    for (size_t i=0;i<e->slots.n;i++) {
        const Strand *s=&e->slots.v[i];
        for (size_t j=0;j<e->links.n;j++) {
            const Strand *cl=&e->links.v[j];
            if (!eq(cl->a,s->b) || !missing(cl->rel)) continue;
            lp_id mapping=pair_id(s->a,cl->b);
            for (size_t k=0;k<e->mappings.n;k++) {
                const Strand *m=&e->mappings.v[k];
                if (!eq(m->a,mapping) || !same_number(e,s->a,s->b,m->rel)) continue;
                const Strand *label=edge(&e->links,s->b,(lp_id){{0}},m->b);
                if (!label) continue;
                for (size_t z=0;z<e->pairs.n;z++) if (eq(e->pairs.v[z].id,mapping)) {
                    RolePath path={label,m,cl,&e->pairs.v[z],0};
                    lp_push(&e->roles,path);
                }
            }
        }
    }
    for (size_t j=0;j<e->links.n;j++) {
        const Strand *alias=&e->links.v[j];
        if (!eq(alias->rel,e->schema[FB_ALIAS])) continue;
        RolePath path={.label=alias,.alias=1};
        lp_push(&e->roles,path);
    }
}

/* Match a case marker to an attested dependency in an example of this
 * slot. A global [token, ADP] reading alone cannot distinguish e.g. an
 * article in one language from a case marker in another. */
static void case_markers(Evidence *e,Frames *patterns,const Clause *cs,int nc){
    const lp_tier0_record *adp=lp_highway_at(e->hw,e->upos->list,LP_UPOS_SLOT_ADP);
    State *st=e->st;
    if (!adp || !patterns->n || !allowed(e,e->schema[FB_CASE]) || !room(e)) return;
    lp_idmap *keys=lp_idmap_new();
    for (size_t i=0;i<patterns->n;i++) {
        Frame *f=&patterns->v[i];
        for (int j=f->before;j<f->n;j++) {
            Argument *a=&f->args[j];
            if (missing(a->first)) continue;
            lp_id dep=triple_id(a->first,e->schema[FB_CASE],a->last);
            lp_id tag_id=pair_id(a->first,adp->id);
            lp_idmap_put(keys,&dep,NULL);
            lp_idmap_put(keys,&tag_id,NULL);
        }
    }
    for(int i=0;i<nc;i++) for(int j=1;j<cs[i].n;j++){
        lp_id id=triple_id(st->occ[cs[i].word[j-1]],e->schema[FB_CASE],st->occ[cs[i].word[j]]);
        lp_idmap_put(keys,&id,NULL);
    }
    int n=(int)lp_idmap_count(keys);
    if (n) {
        const lp_id *ids=lp_idmap_keys(keys);
        lp_rating *rs=malloc((size_t)n*sizeof *rs);
        uint8_t *ok=malloc((size_t)n);
        standings_of_ids(st->pg,ids,n,st->witness_scope,st->nwitness_scope,st->witness_scoped,rs,NULL,ok);
        st->trips++; st->work.db_probes++;
        for (int i=0;i<n;i++) if (ok[i]) {
            st->work.rows_scanned++;
            if (rs[i].rating>LP_GLICKO_RATING) remember_annotation(e,ids[i],&rs[i]);
        }
        for (size_t i=0;i<patterns->n;i++) {
            Frame *f=&patterns->v[i];
            for (int j=f->before;j<f->n;j++) {
                Argument *a=&f->args[j];
                if (missing(a->first)) continue;
                lp_id tag_id=pair_id(a->first,adp->id);
                int t=lp_idmap_find(keys,&tag_id);
                if (t<0 || !ok[t] || !(rs[t].rating>LP_GLICKO_RATING)) continue;
                for(int ci=0;ci<nc;ci++) for(int w=1;w<cs[ci].n;w++) {
                    if (!eq(a->first,st->occ[cs[ci].word[w-1]])) continue;
                    lp_id dep=triple_id(a->first,e->schema[FB_CASE],st->occ[cs[ci].word[w]]);
                    int d=lp_idmap_find(keys,&dep);
                    if (d<0 || !ok[d] || !(rs[d].rating>LP_GLICKO_RATING)) continue;
                    double weight=lp_cond_series(lp_confidence(&rs[t],st->fw->k),lp_confidence(&rs[d],st->fw->k));
                    if (weight>a->marker_weight) {
                        a->marker_claim=dep; a->marker_tag=tag_id;
                        a->marker_source=a->arg->id; a->marker_weight=weight;
                    }
                }
                for (size_t k=0;k<patterns->n;k++) {
                    const Frame *g=&patterns->v[k];
                    if (!eq(g->sense,f->sense)) continue;
                    for(int l=g->before;l<g->n;l++) {
                        const Argument *b=&g->args[l];
                        if (!eq(a->first,b->first) || !eq(a->arg->rel,b->arg->rel)) continue;
                        lp_id dep=triple_id(b->first,e->schema[FB_CASE],b->last);
                        int d=lp_idmap_find(keys,&dep);
                        if (d<0 || !ok[d] || !(rs[d].rating>LP_GLICKO_RATING)) continue;
                        double w=lp_cond_series(lp_confidence(&rs[t],st->fw->k),lp_confidence(&rs[d],st->fw->k));
                        if (w>a->marker_weight) {
                            a->marker_claim=dep; a->marker_tag=tag_id;
                            a->marker_source=b->arg->id; a->marker_weight=w;
                        }
                    }
                }
            }
        }
        free(rs); free(ok);
    }
    lp_idmap_free(keys);
}

/* Source annotations are ordered by the realized UAX segments of the example,
 * not their row order, hash order, or numeric argument indices. Reject
 * ambiguous alignments in the absence of a source occurrence ordinal. */
static int locate(Reader *rd, const lp_id *example, size_t count, lp_id phrase){
    lp_id parts[MAXOCC];
    int match = -1;
    for (size_t i = 0; i < count; i++) if (eq(example[i], phrase)) {
        if (match >= 0) return -1;
        match = (int)i;
    }
    if (match >= 0) return match;
    size_t n = reader_parts(rd, &phrase, NULL, 0);
    if (!n || n > count) return -1;
    if (reader_parts(rd, &phrase, parts, n) != n) return -1;
    for (size_t i = 0; i + n <= count; i++) if (!memcmp(example+i, parts, n*sizeof *parts)) {
        if (match >= 0) return -1;
        match = (int)i;
    }
    return match;
}
static int argument_order(const void *a, const void *b){
    return ((const Argument *)a)->pos - ((const Argument *)b)->pos;
}
static void templates(Evidence *e, Frames *out){
    State *st = e->st;
    Reader *rd = st->rd;
    lp_idmap *ids = lp_idmap_new();
    for (size_t j = 0; j < e->predicates.n; j++) {
        lp_idmap_put(ids,&e->predicates.v[j].a,NULL);
        lp_idmap_put(ids,&e->predicates.v[j].b,NULL);
    }
    for (size_t j = 0; j < e->links.n; j++) {
        const Strand *a = &e->links.v[j];
        if (lp_idmap_find(ids,&a->a) >= 0) lp_idmap_put(ids,&a->b,NULL);
    }
    for (size_t j = 0; j < e->slots.n; j++) lp_idmap_put(ids,&e->slots.v[j].b,NULL);
    for (size_t j = 0; j < e->mappings.n; j++) lp_idmap_put(ids,&e->mappings.v[j].rel,NULL);
    if (!room(e)) { lp_idmap_free(ids); return; }
    uint64_t prev = reader_trips(rd);
    reader_prefetch_direct(rd,lp_idmap_keys(ids),lp_idmap_count(ids));
    lp_idmap_free(ids);
    index_roles(e);
    for (size_t j = 0; j < e->predicates.n; j++) {
        const Strand *p = &e->predicates.v[j];
        lp_id words[MAXOCC];
        size_t nw = reader_parts(rd,&p->a,NULL,0);
        if (!nw || nw > MAXOCC || reader_parts(rd,&p->a,words,nw) != nw) continue;
        int vi = locate(rd, words, nw, p->b);
        if (vi < 0) continue;
        for (size_t k = 0; k < e->senses.n; k++) {
            const Strand *s = &e->senses.v[k];
            Frame f = { .sense = s->b, .example=p->a, .predicate=p, .sense_link=s };
            int invalid = 0;
            for (size_t a = 0; a < e->links.n; a++) {
                const Strand *x = &e->links.v[a];
                if (!eq(x->a,p->a) || !slot_of(e,s->b,x->rel)) continue;
                /* An explicitly null source argument (unlocated trace)
                 * cannot serve as an overt participant in a new construction. */
                if (eq(x->b,e->schema[FB_NULL_ARGUMENT])) { invalid=1; break; }
                int pos = locate(rd, words, nw, x->b);
                if (pos < 0 || f.n >= FW_CHAIN || pos == vi) { invalid=1; break; }
                if (pos < vi) f.before++;
                Argument a0={.pos=pos,.occ=-1,.arg=x,.marker_occ=-1};
                if (!eq(words[pos],x->b)) {
                    size_t width=reader_parts(rd,&x->b,NULL,0);
                    if (!width || width>nw-(size_t)pos) { invalid=1; break; }
                    a0.first=words[pos]; a0.last=words[pos+width-1];
                }
                f.args[f.n++]=a0;
            }
            if (invalid || !f.before || f.before >= f.n) continue;
            lp_sort(f.args,(size_t)f.n,sizeof *f.args,argument_order);
            for (int i = 1; i < f.n; i++) if (f.args[i].pos == f.args[i-1].pos) invalid=1;
            if (!invalid) lp_push(out,f);
        }
    }
    st->trips += reader_trips(rd)-prev;
    st->work.db_probes += reader_trips(rd)-prev;
}
/* UD feature pairs and dependency arcs are evidence about a construction,
 * not a record of a particular participant in the new event. */
static int clause_tests(Evidence *e, Clause *c, lp_id *ids){
    State *st=e->st;
    const lp_id *v=e->schema;
    int pred = -1, pred_pos = -1;
    for (int i=0; i<c->n; i++) {
        int o=c->word[i];
        if (st->polarity[o] < 0) return 0;
        if (tag(e,o,LP_UPOS_SLOT_VERB)) { pred=o; pred_pos=i; }
    }
    int adj_contiguous = (pred >= 0 &&
        ((pred_pos + 1 < c->n && c->word[pred_pos + 1] == c->word[pred_pos] + 1) ||
         (pred_pos > 0 && c->word[pred_pos - 1] == c->word[pred_pos] - 1)));
    if (pred < 0 || adj_contiguous) {
        if (resolve_agglutinative_predicate(e, c)) {
            pred = c->predicate;
        } else if (pred < 0) {
            return 0;
        } else {
            c->predicate = pred;
            c->predicate_id = st->occ[pred];
        }
    } else {
        c->predicate = pred;
        c->predicate_id = st->occ[pred];
    }
    lp_id pid = clause_pred_id(st, c);
    ids[0]=pair_id(pid,pair_id(v[FB_VOICE],v[FB_PASSIVE]));
    for (int i=0;i<c->n;i++) {
        lp_id word=st->occ[c->word[i]];
        ids[1+3*i]=triple_id(word,v[FB_AUX],pid);
        ids[2+3*i]=triple_id(word,v[FB_PASSIVE_AUX],pid);
        ids[3+3*i]=triple_id(word,v[FB_DET],st->occ[c->word[i+1<c->n ? i+1 : i]]);
    }
    return 3*c->n+1;
}

static int analyze(Evidence *e, Clause *c, int question, const lp_id *ids, const uint8_t *ok){
    if (c->predicate<0) return 0;
    State *st=e->st;
    const lp_id *v=e->schema;
    int pred=c->predicate;
    int keep=0;
    c->auxiliary=-1;
    for (int i=0;i<c->n;i++) {
        int o=c->word[i];
        if (o!=pred && o!=c->focus) {
            if (o<pred && ok[0] && ok[2+3*i] && allowed(e,v[FB_PASSIVE_AUX])) {
                c->passive=1; c->auxiliary=o; c->aux_claim=ids[2+3*i]; c->voice_claim=ids[0];
                continue;
            }
            if (o<pred && ok[1+3*i] && allowed(e,v[FB_AUX])) {
                c->auxiliary=o; c->aux_claim=ids[1+3*i];
                continue;
            }
            if (ok[3+3*i] && allowed(e,v[FB_DET])) {
                c->det_claims[c->ndet++]=ids[3+3*i];
                continue;
            }
        }
        c->word[keep++]=o;
    }
    c->n=keep;
    if (question && c->auxiliary>=0 && !c->passive && c->word[0]==c->focus) {
        /* A fronted question with an auxiliary keeps its overt subject.
         * Its missing constituent is matched against the other frame slots. */
        memmove(c->word,c->word+1,(size_t)(c->n-1)*sizeof(int));
        c->word[c->n-1]=c->focus;
    }
    if (c->passive) {
        if (c->n<4 || c->word[1]!=pred) return 0;
        lp_id prep=st->occ[c->word[c->n-2]];
        lp_idmap *keys=lp_idmap_new();
        lp_idmap_put(keys,&st->occ[pred],NULL);
        Strands agents={0};
        collect(e,keys,&v[FB_AGENT],&agents);
        lp_idmap_free(keys);
        if (agents.n && allowed(e,v[FB_CASE])) {
            lp_id *cases=malloc(agents.n*sizeof *cases);
            uint8_t *seen=malloc(agents.n);
            for (size_t k=0;k<agents.n;k++) cases[k]=triple_id(prep,v[FB_CASE],agents.v[k].a);
            probe(e,cases,(int)agents.n,seen);
            for (size_t k=0;k<agents.n;k++) if (seen[k] && eq(agents.v[k].b,st->occ[pred])) {
                c->case_claim=cases[k]; c->agent_claim=agents.v[k].id;
                lp_push(&e->annotations,agents.v[k]);
                break;
            }
            free(cases); free(seen);
        }
        lp_vec_free(&agents);
        if (missing(c->agent_claim)) return 0;
        /* Normalize a witnessed passive alternation without changing
         * occurrence identity. The promoted participant stays in the event. */
        int promoted=c->word[0];
        c->word[0]=c->word[c->n-1];
        memmove(c->word+3,c->word+2,(size_t)(c->n-4)*sizeof(int));
        c->word[2]=promoted;
        c->n--;
    }
    return 1;
}

static int bind_frame(Evidence *e, const Clause *c, const Frame *pattern, Frame *bound){
    Frame f=*pattern;
    State *st=e->st;
    f.verb=c->predicate; f.passive=c->passive;
    lp_id pred_id = clause_pred_id(st, c);
    if (!eq(pred_id,f.sense_link->a)) {
        f.lemma=edge(&e->lemmas,pred_id,e->schema[FB_LEMMA],f.sense_link->a);
        if (!f.lemma) return 0;
    }
    /* A directly annotated inflection anchors a sense. Keep alternations
     * of that same sense, excluding templates for unrelated homographs. */
    int attested_form=0, attested_sense=0;
    for (size_t i=0;i<e->predicates.n;i++) {
        const Strand *p=&e->predicates.v[i];
        if (!eq(p->b,pred_id)) continue;
        for (size_t j=0;j<e->links.n;j++) {
            const Strand *x=&e->links.v[j];
            if (!eq(x->a,p->a)) continue;
            if (slot_of(e,f.sense,x->rel)) attested_sense=1;
            for (size_t k=0;k<e->slots.n;k++) if (eq(e->slots.v[k].b,x->rel)) attested_form=1;
        }
    }
    if (attested_form && !attested_sense) return 0;
    int vi=0;
    while (vi<c->n && c->word[vi]!=f.verb) vi++;
    /* Verb-final (SOV) postpositional binding when all overt arguments precede the predicate
     * and carry attested ADP postpositions (e.g. [arg0, ADP, arg1, ADP, arg2, ADP, verb]). */
    if (vi == c->n - 1 && vi != f.before && vi >= 2) {
        int nom[MAXOCC], nnom = 0, adp_seen = 0;
        for (int k = 0; k < vi; k++) {
            int o = c->word[k];
            if (o != c->focus && (tag(e, o, LP_UPOS_SLOT_ADP) ||
                (possible(e, o, LP_UPOS_SLOT_ADP) && !tag(e, o, LP_UPOS_SLOT_NOUN) &&
                 !tag(e, o, LP_UPOS_SLOT_PROPN) && !tag(e, o, LP_UPOS_SLOT_PRON)))) {
                adp_seen++;
                continue;
            }
            if (o != c->focus && (tag(e, o, LP_UPOS_SLOT_CCONJ) || tag(e, o, LP_UPOS_SLOT_PUNCT) || tag(e, o, LP_UPOS_SLOT_VERB)))
                return 0;
            nom[nnom++] = o;
        }
        if (adp_seen > 0 && nnom >= 2 && nnom <= f.n) {
            /* Exclude SVO prepositional-dative templates (which reorder ARG1 before marked ARG2);
             * bare core-slot order [ARG0, ARG2, ARG1] / [ARG0, ARG1] aligns with SOV case order.
             * Uses annotations already collected by case_markers() with zero extra DB probes. */
            for (int i = 0; i < nnom; i++) {
                if (!missing(f.args[i].marker_claim)) return 0;
            }
            for (int i = 0; i < nnom; i++) f.args[i].occ = nom[i];
            f.n = nnom;
            *bound = f;
            return 1;
        }
        return 0;
    }
    if (vi!=f.before || vi==c->n) return 0;
    int j=0;
    for (int i=0;i<f.n;i++) {
        if (j==vi) j++;
        if (j>=c->n) {
            /* An omitted trailing, case-marked complement does not change the
             * identity of the preceding argument. Do not truncate a bare slot. */
            if (missing(f.args[i].marker_claim)) {
                /* An adjunct is optional only if another example attests the
                 * same preceding core without this slot. */
                int omitted=0;
                for (size_t a=0;a<e->predicates.n && !omitted;a++) {
                    lp_id example=e->predicates.v[a].a;
                    int nslot=0, shared=0;
                    for (size_t b=0;b<e->links.n;b++) {
                        const Strand *x=&e->links.v[b];
                        if (!eq(x->a,example) || !slot_of(e,f.sense,x->rel)) continue;
                        nslot++;
                        for (int l=0;l<i;l++) if (eq(x->rel,f.args[l].arg->rel)) shared++;
                    }
                    if (nslot==i && shared==i) omitted=1;
                }
                if (!omitted) return 0;
            }
            f.n=i;
            break;
        }
        /* A case marker must occur in the annotated argument itself.
         * Never infer the attachment by the proximity of an ADP alone. */
        int o=c->word[j];
        Argument *a=&f.args[i];
        if (!missing(a->marker_claim)) {
            if (j<=vi || j+1>=c->n || !eq(a->first,st->occ[o])) return 0;
            a->marker_occ=o;
            o=c->word[++j];
        } else if (j>vi && o!=c->focus && possible(e,o,LP_UPOS_SLOT_ADP) &&
                   !missing(a->first) && eq(a->first,st->occ[o])) return 0;
        if (o!=c->focus && (tag(e,o,LP_UPOS_SLOT_ADP) || tag(e,o,LP_UPOS_SLOT_CCONJ) ||
            tag(e,o,LP_UPOS_SLOT_PUNCT) || tag(e,o,LP_UPOS_SLOT_VERB))) return 0;
        f.args[i].occ=o;
        j++;
    }
    if (j!=c->n || f.n<=f.before) return 0;
    *bound=f;
    return 1;
}

/* Keep mandatory claims in series, once per distinct ID. Re-entering a
 * mapping through another example is not independent corroboration. */
typedef struct {
    int answer, focus, ambiguous;
    Frame premise, query;
    const Strand *evidence[MAXOCC+FW_CHAIN*18+24];
    int nevidence;
    lp_id support[FW_CHAIN*8];
    int nsupport;
    double strength, weakest;
} Solution;
static void rely(Solution *m,const Strand *x){
    if (!x) return;
    for (int i=0;i<m->nevidence;i++) if(eq(m->evidence[i]->id,x->id)) return;
    m->evidence[m->nevidence++]=x;
    m->weakest=fmin(m->weakest,x->confidence);
    m->strength=lp_cond_series(m->strength,lp_cond_series(x->confidence,x->policy_weight));
}
static void rely_annotation(const Evidence *e,Solution *m,lp_id id){
    if (missing(id)) return;
    for(size_t i=0;i<e->annotations.n;i++) if(eq(e->annotations.v[i].id,id)){
        rely(m,&e->annotations.v[i]);
        return;
    }
}
static void use_frame(Evidence *e,Solution *m,const Frame *f){
    rely(m,f->predicate); rely(m,f->lemma); rely(m,f->sense_link);
    for (int i=0;i<f->n;i++) {
        const Argument *a=&f->args[i];
        rely(m,slot_of(e,f->sense,a->arg->rel));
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
static void use_analysis(const Evidence *e,Solution *m,const Clause *c){
    rely_annotation(e,m,c->aux_claim);
    rely_annotation(e,m,c->voice_claim);
    rely_annotation(e,m,c->agent_claim);
    rely_annotation(e,m,c->case_claim);
    rely_annotation(e,m,e->st->role_claim[c->predicate]);
    for (int i=0;i<c->ndet;i++) rely_annotation(e,m,c->det_claims[i]);
}
static void unify(Evidence *e, const Frame *p, const Frame *q, int focus, const Clause *cs,int nc,Solution *out){
    State *st=e->st;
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
            if (!hole && !eq(st->occ[want->occ],st->occ[have->occ])) continue;
            lp_id a=have->arg->rel,b=want->arg->rel;
            const RolePath *l=NULL,*r=NULL;
            if (cross) {
                if (!bridge(e,a,b,&l,&r)) continue;
            } else if (!eq(a,b)) continue;
            if (at>=0) return;
            at=i; via=l; label=r;
        }
        if (at<0) return;
        used|=1u<<at;
        if (hole) match.answer=p->args[at].occ;
        if (via && label) {
            linked |= via->alias || label->alias;
            use_role(&match,via); use_role(&match,label);
        }
    }
    if (match.answer<0 || q->n<2 || (cross && !linked)) return;
    rely_annotation(e,&match,e->focus_claim);
    for (int k=0;k<nc;k++) if (cs[k].predicate==p->verb || cs[k].predicate==q->verb)
        use_analysis(e,&match,&cs[k]);
    use_frame(e,&match,p);
    use_frame(e,&match,q);
    if (out->answer>=0 && (out->answer!=match.answer || !eq(out->premise.sense,p->sense))) {
        out->ambiguous=1;
        return;
    }
    if (!out->ambiguous && (out->answer<0 || match.strength>out->strength)) *out=match;
}

static void write_id(FILE *r,const char *k,lp_id id){
    char h[33]; lp_id_hex(&id,h);
    fprintf(r,",\"%s\":\"%s\"",k,h);
}
static void write_frame(FILE *r,const Evidence *e,const char *name,const Frame *f){
    fprintf(r,",\"%s\":{\"predicate_index\":%d",name,f->verb);
    write_id(r,"sense",f->sense);
    write_id(r,"sense_claim",f->sense_link->id);
    if (f->lemma) write_id(r,"lemma_claim",f->lemma->id);
    write_id(r,"example",f->example);
    write_id(r,"predicate_claim",f->predicate->id);
    fputs(",\"arguments\":[",r);
    for (int i=0;i<f->n;i++) {
        const Argument *a=&f->args[i];
        fprintf(r,"%s{\"index\":%d,\"example_offset\":%d",i?",":"",a->occ,a->pos);
        write_id(r,"id",e->st->occ[a->occ]);
        write_id(r,"slot",a->arg->rel);
        write_id(r,"slot_claim",slot_of(e,f->sense,a->arg->rel)->id);
        write_id(r,"argument_claim",a->arg->id);
        if (!missing(a->marker_claim)) {
            write_id(r,"marker_claim",a->marker_claim);
            write_id(r,"marker_tag_claim",a->marker_tag);
            write_id(r,"marker_source_claim",a->marker_source);
            fprintf(r,",\"marker_index\":%d,\"marker_weight\":%.17g",a->marker_occ,a->marker_weight);
        }
        fputc('}',r);
    }
    fputs("]}",r);
}

/* Resolve a bound PRON occurrence to a compatible nominal/proper-name antecedent
 * in prior clauses using attested UD Gender/Number compatibility and grammatical
 * subject continuity (subject of immediately preceding clause > non-subject > older).
 * Records all plausible competing antecedents in `alts` for trace/receipt reporting. */
static int resolve_pronoun_antecedent(Evidence *e, const Clause *cs, int nc,
                                      int pron_occ, int pred_occ,
                                      DiscourseAlt *alts, int *nalts, int max_alts){
    State *st = e->st;
    *nalts = 0;
    int src_clause = -1;
    for (int k = 0; k < nc; k++) {
        if (cs[k].predicate == pred_occ) { src_clause = k; break; }
    }
    if (src_clause <= 0) return -1;

    /* Collect candidate nominal / proper-name participants from prior clauses (most recent first). */
    DiscourseAlt cands[MAXOCC];
    int ncand = 0;
    for (int k = src_clause - 1; k >= 0; k--) {
        const Clause *c = &cs[k];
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
            int dup = 0;
            for (int d = 0; d < ncand; d++) if (eq(st->occ[cands[d].occ], st->occ[o])) { dup = 1; break; }
            if (dup) { first_nom = 0; continue; }
            if (ncand < MAXOCC) {
                cands[ncand++] = (DiscourseAlt){ .occ = o, .clause_idx = k, .is_subject = (w == 0 && first_nom) ? 1 : 0 };
            }
            first_nom = 0;
        }
    }
    if (!ncand) return -1;

    /* Probe attested UD Gender (Masc/Fem) and Number (Sing/Plur) features for pronoun + candidates. */
    lp_id id_gen, id_masc, id_fem, id_num, id_sing, id_plur;
    lp_text_id(st->c, "Gender", 6, &id_gen);
    lp_text_id(st->c, "Masc", 4, &id_masc);
    lp_text_id(st->c, "Fem", 3, &id_fem);
    lp_text_id(st->c, "Number", 6, &id_num);
    lp_text_id(st->c, "Sing", 4, &id_sing);
    lp_text_id(st->c, "Plur", 4, &id_plur);
    lp_id f_masc = pair_id(id_gen, id_masc);
    lp_id f_fem  = pair_id(id_gen, id_fem);
    lp_id f_sing = pair_id(id_num, id_sing);
    lp_id f_plur = pair_id(id_num, id_plur);

    int total_items = 1 + ncand;
    if (total_items > 64) total_items = 64;
    lp_id tests[64 * 4];
    lp_rating rs[64 * 4];
    uint8_t ok[64 * 4];
    tests[0] = pair_id(st->occ[pron_occ], f_masc);
    tests[1] = pair_id(st->occ[pron_occ], f_fem);
    tests[2] = pair_id(st->occ[pron_occ], f_sing);
    tests[3] = pair_id(st->occ[pron_occ], f_plur);
    for (int i = 0; i < total_items - 1; i++) {
        lp_id cid = st->occ[cands[i].occ];
        tests[(1 + i) * 4 + 0] = pair_id(cid, f_masc);
        tests[(1 + i) * 4 + 1] = pair_id(cid, f_fem);
        tests[(1 + i) * 4 + 2] = pair_id(cid, f_sing);
        tests[(1 + i) * 4 + 3] = pair_id(cid, f_plur);
    }
    if (!room(e)) return -1;
    standings_of_ids(st->pg, tests, total_items * 4, st->witness_scope, st->nwitness_scope, st->witness_scoped, rs, NULL, ok);
    st->work.db_probes++; st->trips++;
    for (int t = 0; t < total_items * 4; t++) {
        if (ok[t]) st->work.rows_scanned++;
        if (!ok[t] || !(rs[t].rating > LP_GLICKO_RATING)) ok[t] = 0;
        else remember_annotation(e, tests[t], &rs[t]);
    }
    int p_gender = (ok[0] && (!ok[1] || rs[0].rating > rs[1].rating + 25.0)) ? 1
                 : (ok[1] && (!ok[0] || rs[1].rating > rs[0].rating + 25.0)) ? -1 : 0;
    int p_num    = (ok[2] && (!ok[3] || rs[2].rating > rs[3].rating + 25.0)) ? 1
                 : (ok[3] && (!ok[2] || rs[3].rating > rs[2].rating + 25.0)) ? -1 : 0;

    int best_occ = -1;
    for (int i = 0; i < total_items - 1; i++) {
        int base = (1 + i) * 4;
        int c_gender = (ok[base + 0] && (!ok[base + 1] || rs[base + 0].rating > rs[base + 1].rating + 25.0)) ? 1
                     : (ok[base + 1] && (!ok[base + 0] || rs[base + 1].rating > rs[base + 0].rating + 25.0)) ? -1 : 0;
        int c_num    = (ok[base + 2] && (!ok[base + 3] || rs[base + 2].rating > rs[base + 3].rating + 25.0)) ? 1
                     : (ok[base + 3] && (!ok[base + 2] || rs[base + 3].rating > rs[base + 2].rating + 25.0)) ? -1 : 0;
        if (p_gender != 0 && c_gender != 0 && p_gender != c_gender) continue;
        if (p_num != 0 && c_num != 0 && p_num != c_num) continue;
        if (best_occ < 0) {
            best_occ = cands[i].occ;
        } else if (*nalts < max_alts) {
            alts[(*nalts)++] = cands[i];
        }
    }
    return best_occ;
}

FrameProjection lp_program_frames(State *st, FILE *r){
    FrameProjection out={ .ordinal=-1 };
    const Firmware *fw=st->fw;
    if (!fw->nframe || !st->pg || !st->rd || st->nocc<=0) return out;
    const lp_highway *hw=lp_highway_map(NULL);
    const lp_bank *upos=hw?lp_highway_bank(hw,"upos"):NULL;
    if (!upos || (st->witness_scoped && !st->nwitness_scope)) return out;
    Evidence e={.st=st,.schema=fw->id.frame,.hw=hw,.upos=upos};
    int n=0, start=1;
    int offsets[MAXOCC];
    uint8_t is_boundary[MAXOCC]={0};
    for (int i=0;i<st->nocc;i++) {
        if (i && st->sentence[i]!=st->sentence[i-1]) start=1;
        int boundary=0;
        for (int k=0;k<fw->nscope_stop;k++) if (eq(st->occ[i],fw->id.scope_stop[k])) boundary=1;
        if (!boundary && (tag(&e,i,LP_UPOS_SLOT_SCONJ) || tag(&e,i,LP_UPOS_SLOT_PUNCT))) boundary=1;
        if (boundary) { is_boundary[i]=1; start=1; continue; }
        if (!st->composed[i]) continue;
        if (start) offsets[n++]=i;
        start=0;
    }
    if (n<2) return out;
    /* Interrogative evidence belongs to an occurrence. Its position in the
     * clause is not a cross-linguistic invariant. */
    lp_id feature=pair_id(e.schema[FB_PRON_TYPE],e.schema[FB_INTERROGATIVE]);
    /* Every occurrence belongs to one clause. Batch focus tests and clause
     * local-arc/voice tests into a single standings_of_ids probe. */
    lp_id tests[5*MAXOCC];
    lp_rating test_rs[5*MAXOCC];
    uint8_t seen[5*MAXOCC];
    int candidates[MAXOCC], nt=0, focus=-1;
    for (int i=offsets[n-1];i<st->nocc;i++) if (st->composed[i] && !is_boundary[i]) {
        if (tag(&e, i, LP_UPOS_SLOT_NOUN) || tag(&e, i, LP_UPOS_SLOT_AUX) ||
            tag(&e, i, LP_UPOS_SLOT_VERB) || tag(&e, i, LP_UPOS_SLOT_PUNCT)) continue;
        candidates[nt]=i;
        tests[nt++]=pair_id(st->occ[i],feature);
    }
    Clause *cs=calloc((size_t)n,sizeof *cs);
    int at[MAXOCC], count=nt;
    for (int k=0;k<n;k++) {
        Clause *c=&cs[k];
        c->predicate=-1;
        c->focus=-1;
        int end=k+1<n?offsets[k+1]:st->nocc;
        for (int i=offsets[k];i<end;i++) if (st->composed[i] && !is_boundary[i]) c->word[c->n++]=i;
        at[k]=count;
        count+=clause_tests(&e,c,tests+count);
    }
    if (count > 0 && room(&e)) {
        standings_of_ids(st->pg, tests, count, st->witness_scope, st->nwitness_scope, st->witness_scoped, test_rs, NULL, seen);
        st->work.db_probes++; st->trips++;
        for (int i = 0; i < count; i++) {
            if (seen[i]) st->work.rows_scanned++;
            if (!seen[i] || !(test_rs[i].rating > LP_GLICKO_RATING)) seen[i] = 0;
            else remember_annotation(&e, tests[i], &test_rs[i]);
        }
    } else {
        memset(seen, 0, sizeof seen);
    }
    double top_focus_r = 0.0;
    int best_fi = -1;
    for (int i = 0; i < nt; i++) {
        if (seen[i] && test_rs[i].rating > top_focus_r) {
            top_focus_r = test_rs[i].rating;
            best_fi = i;
        }
    }
    int many = 0;
    if (best_fi >= 0) {
        focus = candidates[best_fi];
        e.focus_claim = tests[best_fi];
        for (int i = 0; i < nt; i++) {
            if (i != best_fi && seen[i] && test_rs[i].rating >= top_focus_r - 50.0) many = 1;
        }
    }
    if (focus<0 || (!many && cs[n-1].predicate < 0)) {
        free(cs);
        lp_vec_free(&e.annotations);
        if (focus < 0 && e.exhausted) {
            out.active=1;
            out.reason="truncated: question evidence budget exhausted";
        }
        return out;
    }
    lp_id test=e.focus_claim;
    out.active=1;
    out.reason="abstained: no attested construction binds the requested role";
    Frames patterns={0}, premises={0}, questions={0};
    Solution ans={.answer=-1};
    DiscourseAlt disc_alts[16];
    int ndisc_alts=0;
    int parsed=0;
    if (many) {
        out.reason="abstained: multiple interrogative bindings remain open";
        goto done;
    }
    for (int k=0;k<n;k++) {
        Clause *c=&cs[k];
        c->focus=k==n-1 ? focus : -1;
        if (!analyze(&e,c,k==n-1,tests+at[k],seen+at[k])) {
            if (k==n-1) {
                out.reason="abstained: clause lacks a supported predicate or polarity analysis";
                goto done;
            }
            c->predicate=-1;
            continue;
        }
        int verb=c->predicate;
        if (!missing(st->role_claim[verb])) {
            Strand role={.id=st->role_claim[verb],.confidence=st->role_confidence[verb],.policy_weight=1};
            lp_push(&e.annotations,role);
        }
        parsed++;
    }
    if (parsed<2) {
        out.reason="abstained: clause lacks a supported predicate or polarity analysis";
        goto done;
    }
    index_examples(&e,cs,n);
    if (!e.senses.n) out.reason="abstained: no permitted sense links for the identified predicates";
    else if (!e.slots.n) out.reason="abstained: no permitted role inventory for the identified senses";
    crosswalks(&e);
    templates(&e,&patterns);
    case_markers(&e,&patterns,cs,n);
    for (int k=0;k<n;k++) {
        if (cs[k].predicate<0) continue;
        Frames *dest=k==n-1?&questions:&premises;
        for (size_t j=0;j<patterns.n;j++) {
            Frame f;
            if (bind_frame(&e,&cs[k],&patterns.v[j],&f)) lp_push(dest,f);
        }
    }
    for (size_t p=0;p<premises.n;p++)
        for (size_t q=0;q<questions.n;q++) unify(&e,&premises.v[p],&questions.v[q],focus,cs,n,&ans);
    if (ans.ambiguous) out.reason="abstained: conflicting participant bindings";
    else {
        if (ans.answer>=0 && tag(&e,ans.answer,LP_UPOS_SLOT_PRON)) {
            int resolved = resolve_pronoun_antecedent(&e, cs, n, ans.answer, ans.premise.verb, disc_alts, &ndisc_alts, 16);
            if (resolved >= 0) ans.answer = resolved;
            else {
                out.reason="abstained: pronoun has no verified antecedent";
                ans.answer = -1;
            }
        }
        if (ans.answer>=0 && lp_program_is_realizable_id(st,hw,&st->occ[ans.answer])) {
            out.ordinal=ans.answer;
            out.proposal=(Prop){ .id=st->occ[ans.answer], .kind=P_BOUND, .occ=ans.answer,
                                  .shape=INFINITY, .conf=ans.weakest, .force=ans.strength, .tier=st->occ_tier[ans.answer] };
            for (int k=0;k<n;k++) {
                if (cs[k].predicate!=ans.premise.verb && cs[k].predicate!=ans.query.verb) continue;
                int end=k+1<n?offsets[k+1]:st->nocc;
                for (int i=offsets[k];i<end;i++) if (st->composed[i]) bit_set(&out.proposal.by[CH_STRAND],i);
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
    if (r) {
        fprintf(r,"{\"event\":\"binding\",\"focus\":%d,\"clauses\":%d,\"parsed\":%d,"
                "\"senses\":%zu,\"slots\":%zu,\"links\":%zu,\"predicates\":%zu,"
                "\"templates\":%zu,\"premises\":%zu,\"questions\":%zu,\"saturated\":%s",
                focus,n,parsed,e.senses.n,e.slots.n,e.links.n,e.predicates.n,patterns.n,
                premises.n,questions.n,e.saturated?"true":"false");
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
            if (!missing(c->aux_claim)) write_id(r,"aux_claim",c->aux_claim);
            if (!missing(c->voice_claim)) write_id(r,"voice_claim",c->voice_claim);
            if (!missing(c->case_claim)) write_id(r,"case_claim",c->case_claim);
            if (!missing(c->agent_claim)) write_id(r,"agent_claim",c->agent_claim);
            fputc('}',r);
        }
        fputs("],\"alternatives\":[",r);
        size_t shown=0;
        for (size_t t=0;t<premises.n+questions.n && shown<MAXOCC;t++) {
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
        for (size_t t=0;t<e.links.n && shown<MAXOCC;t++) {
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
                write_id(r,"id",st->occ[disc_alts[da].occ]);
                fputc('}',r);
            }
            fputc(']',r);
        }
        if (out.ordinal>=0) {
            fprintf(r,",\"answer_index\":%d",out.ordinal);
            write_id(r,"answer",out.proposal.id);
            fprintf(r,",\"strength\":%.17g,\"minimum_standing\":%.17g,\"strands\":[",ans.strength,ans.weakest);
            for (int i=0;i<ans.nevidence;i++) {
                const Strand *x=ans.evidence[i];
                fprintf(r,"%s{\"standing\":%.17g,\"policy_weight\":%.17g,\"weight\":%.17g",i?",":"",
                        x->confidence,x->policy_weight,lp_cond_series(x->confidence,x->policy_weight));
                write_id(r,"claim",x->id);
                fputc('}',r);
            }
            fputc(']',r);
            write_frame(r,&e,"premise",&ans.premise);
            write_frame(r,&e,"query",&ans.query);
            fputs(",\"mapping_claims\":[",r);
            for (int i=0;i<ans.nsupport;i++) {
                char h[33]; lp_id_hex(&ans.support[i],h);
                fprintf(r,"%s\"%s\"",i?",":"",h);
            }
            fputc(']',r);
        } else if (out.reason) { fputs(",\"reason\":",r); lp_fput_json(r,out.reason); }
        fputs("}\n",r);
    }
    free(cs);
    lp_vec_free(&e.annotations);
    lp_vec_free(&e.mappings); lp_vec_free(&e.pairs); lp_vec_free(&e.roles);
    lp_vec_free(&patterns); lp_vec_free(&premises); lp_vec_free(&questions);
    lp_vec_free(&e.lemmas); lp_vec_free(&e.senses); lp_vec_free(&e.slots);
    lp_vec_free(&e.links); lp_vec_free(&e.predicates);
    return out;
}
