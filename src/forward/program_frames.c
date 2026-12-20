/* Frame projection over scoped standings. Never bind a participant from
 * the sentence of a corpus example. It supplies an ordered construction
 * and sense-specific slots. Only conversation occurrences fill those slots. */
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
    int *word, n, focus, passive, predicate, auxiliary;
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
static void resolve_predicates(Evidence *e, Clause *cs, int nc){
    const lp_tier0_record *verb=lp_highway_at(e->hw,e->upos->list,LP_UPOS_SLOT_VERB);
    lp_idmap *tests=lp_idmap_new();
    lp_vec(Stem) stems={0};
    Ids cps={0};
    for (int k=0;k<nc;k++) {
        Clause *c=&cs[k];
        int pos=-1, negative=0;
        for (int j=0;j<c->n;j++) {
            int o=c->word[j];
            negative |= e->words[o].polarity<0 || e->words[o].interrogative;
            if (tag(e,o,LP_UPOS_SLOT_VERB)) pos=j;
        }
        if (negative) continue;
        if (pos>=0) {
            c->predicate=c->word[pos];
            c->predicate_id=e->words[c->predicate].id;
            if (!(pos && c->word[pos-1]+1==c->predicate) &&
                !(pos+1<c->n && c->word[pos+1]==c->predicate+1)) continue;
        }
        if (!verb) continue;
        for (int start=0;start+1<c->n;start++) {
            if (c->word[start]+1!=c->word[start+1]) continue;
            cps.n=0;
            for (int j=start;j<c->n;j++) {
                int o=c->word[j];
                if ((j>start && o!=c->word[j-1]+1) || o==c->focus ||
                    tag(e,o,LP_UPOS_SLOT_ADP) || tag(e,o,LP_UPOS_SLOT_PUNCT)) break;
                const FrameWord *part=e->words+o;
                if (j>start && part[-1].message!=part->message) break;
                if (!part->scalars && (!part->bytes || !part->len)) break;
                size_t at=0;
                while (at<(part->scalars ? part->nscalars : part->len)) {
                    lp_id scalar;
                    if (part->scalars) scalar=part->scalars[at++];
                    else {
                        uint32_t cp;
                        if (!lp_utf8_next(part->bytes,part->len,&at,&cp)) break;
                        lp_id_codepoint(cp,&scalar);
                    }
                    lp_push(&cps,scalar);
                    if (j==start) continue;
                    Stem s={.clause=k,.start=start,.end=j};
                    lp_id_compose(cps.v,cps.n,&s.stem);
                    lp_id claim=pair_id(s.stem,verb->id);
                    s.test=lp_idmap_put(tests,&claim,NULL);
                    lp_push(&stems,s);
                }
            }
        }
    }
    lp_vec_free(&cps);
    size_t count=lp_idmap_count(tests);
    if (count) {
        const lp_id *keys=lp_idmap_keys(tests);
        uint8_t *ok=lp_alloc(count);
        for (size_t at=0;at<count;) {
            size_t len=count-at;
            if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
            probe(e,keys+at,(int)len,ok+at);
            at+=len;
        }
        /* Preserve leftmost, then longest, only after all tests. */
        size_t *best=lp_zalloc((size_t)nc*sizeof *best);
        for (size_t i=0;i<stems.n;i++) {
            Stem *s=stems.v+i;
            size_t *b=best+s->clause;
            if (ok[s->test] && (!*b || stems.v[*b-1].start==s->start)) *b=i+1;
        }
        for (int k=0;k<nc;k++) if (best[k]) {
            Stem *s=stems.v+best[k]-1;
            Clause *c=cs+k;
            c->predicate=c->word[s->start];
            c->predicate_id=s->stem;
            c->stem_claim=keys[s->test];
            memmove(c->word+s->start+1,c->word+s->end+1,(size_t)(c->n-s->end-1)*sizeof(int));
            c->n-=s->end-s->start;
        }
        lp_free(best);
        lp_free(ok);
    }
    lp_idmap_free(tests);
    lp_vec_free(&stems);
}

/* Join source lexicalizations to peer lexicalizations by the configured
 * concept slot. A path containing a concept nominates a tuple. Both typed
 * sense links still need positive scoped testimony. */
typedef lp_vec(size_t) Indices;
static void free_indices(lp_idmap *m){
    for (size_t i=0;i<lp_idmap_count(m);i++) {
        Indices *v=lp_idmap_at(m,i);
        lp_vec_free(v);
    }
    lp_idmap_free(m);
}
static void index_peer_senses(Evidence *e, const lp_list *pb, lp_idmap *words, lp_idmap *senses){
    State *st=e->st;
    const Lexicalization *lx=&st->lexical;
    if (!pb || missing(lx->sense) || lx->np!=3 || lx->concept<1 || lx->concept>2 ||
        lx->lang<1 || lx->lang>2 || lx->concept==lx->lang) return;
    lp_idmap *direct=lp_idmap_new(), *unmapped=lp_idmap_new();
    for (size_t i=0;i<e->senses.n;i++) {
        const Strand *s=e->senses.v+i;
        if (lp_idmap_find(senses,&s->b)>=0) lp_idmap_put(direct,&s->a,NULL);
    }
    for (size_t i=0;i<lp_idmap_count(words);i++) {
        const lp_id *w=lp_idmap_key(words,i);
        if (lp_idmap_find(direct,w)<0) lp_idmap_put(unmapped,w,NULL);
    }
    lp_idmap_free(direct);
    Strands src={0}, peers={0}, roles={0};
    collect(e,unmapped,&lx->sense,&src);
    lp_idmap *tuples=lp_idmap_new();
    for (size_t i=0;i<src.n;i++)
        if (lp_idmap_find(unmapped,&src.v[i].a)>=0) lp_idmap_put(tuples,&src.v[i].b,NULL);
    lp_idmap *by_concept=lp_idmap_sized(sizeof(Indices));
    if (lp_idmap_count(tuples) && room(e)) {
        uint64_t prev=reader_trips(st->rd);
        reader_prefetch_direct(st->rd,lp_idmap_keys(tuples),lp_idmap_count(tuples));
        for (size_t i=0;i<src.n;i++) {
            const Strand *s=src.v+i;
            lp_id parts[3];
            if (lp_idmap_find(unmapped,&s->a)<0 || reader_parts(st->rd,&s->b,NULL,0)!=3 ||
                reader_parts(st->rd,&s->b,parts,3)!=3 || !eq(parts[0],s->a)) continue;
            Indices *indices=lp_idmap_get(by_concept,&parts[lx->concept],NULL);
            lp_push(indices,i);
        }
        uint64_t trips=reader_trips(st->rd)-prev;
        st->trips+=trips; st->work.db_probes+=trips;
    }
    lp_idmap_free(unmapped); lp_idmap_free(tuples);
    typedef struct { lp_id word, concept; } Lexeme;
    lp_idmap *peer_tuples=lp_idmap_sized(sizeof(Lexeme));
    if (lp_idmap_count(by_concept) && room(e)) {
        int nh=0;
        Hold *h=holds_capped_scoped(st->pg,lp_idmap_keys(by_concept),(int)lp_idmap_count(by_concept),
            -1,0,3,st->witness_scope,st->nwitness_scope,st->witness_scoped,NULL,&nh);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)nh;
        for (int i=0;i<nh;i++) {
            lp_path p=lp_path_of(h[i].path,(size_t)h[i].path_len);
            if (p.n!=3) continue;
            lp_id concept=lp_path_id(p,lx->concept);
            if (lp_idmap_find(by_concept,&concept)<0) continue;
            Lexeme *v=lp_idmap_get(peer_tuples,&h[i].entity,NULL);
            *v=(Lexeme){lp_path_id(p,0),concept};
        }
        holds_free(h,nh);
    }
    collect(e,peer_tuples,&lx->sense,&peers);
    lp_idmap *by_peer=lp_idmap_sized(sizeof(Indices));
    for (size_t i=0;i<peers.n;i++) {
        const Strand *peer=peers.v+i;
        Lexeme *v=lp_idmap_lookup(peer_tuples,&peer->b);
        if (!v || !eq(peer->a,v->word)) continue;
        Indices *indices=lp_idmap_get(by_peer,&peer->a,NULL);
        lp_push(indices,i);
    }
    collect(e,by_peer,&e->schema[FB_SENSE],&roles);
    for (size_t i=0;i<roles.n;i++) {
        Strand role=roles.v[i];
        Indices *p=lp_idmap_lookup(by_peer,&role.a);
        if (!p || lp_highway_slot(e->hw,pb,&role.b)<0) continue;
        for (size_t j=0;j<p->n;j++) {
            const Strand *peer=peers.v+p->v[j];
            Lexeme *v=lp_idmap_lookup(peer_tuples,&peer->b);
            Indices *sources=lp_idmap_lookup(by_concept,&v->concept);
            for (size_t k=0;k<sources->n;k++) {
                const Strand *source=src.v+sources->v[k];
                if (eq(source->a,peer->a)) continue;
                lp_push(&e->bridges,((LexicalBridge){*source,*peer}));
                role.bridge=e->bridges.n;
                lp_push(&e->senses,role);
                lp_idmap_put(senses,&role.b,NULL);
            }
        }
    }
    free_indices(by_peer); free_indices(by_concept); lp_idmap_free(peer_tuples);
    lp_vec_free(&roles); lp_vec_free(&peers); lp_vec_free(&src);
}

static void index_examples(Evidence *e, Clause *clauses, int nc){
    lp_idmap *words = lp_idmap_new(), *senses = lp_idmap_new(), *slots = lp_idmap_new(), *examples = lp_idmap_new();
    const lp_list *pb = lp_highway_list(e->hw, "pbroleset");
    for (int c = 0; c < nc; c++) {
        if (clauses[c].predicate >= 0) {
            lp_id pid = clause_pred_id(e, &clauses[c]);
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
    index_peer_senses(e,pb,words,senses);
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
static int same_number(Evidence *e,lp_id sense,lp_id slot,lp_id argument,Ids *scratch){
    Reader *rd=e->st->rd;
    lp_id parts[2], prefix, suffix;
    if (reader_parts(rd,&slot,NULL,0)!=2 || reader_parts(rd,&slot,parts,2)!=2 ||
        !eq(parts[0],sense)) return 0;
    size_t n=reader_parts(rd,&argument,NULL,0);
    if (n<2) return 0;
    lp_vec_reserve(scratch,n);
    lp_id *name=scratch->v;
    if (reader_parts(rd,&argument,name,n)!=n) return 0;
    for (size_t k=1;k<n;k++) {
        lp_id_compose(name,k,&prefix);
        if (!eq(prefix,e->schema[FB_ARG_PREFIX])) continue;
        lp_id_compose(name+k,n-k,&suffix);
        if (eq(suffix,parts[1])) return 1;
    }
    return 0;
}
static void index_roles(Evidence *e,Ids *scratch){
    for (size_t i=0;i<e->slots.n;i++) {
        const Strand *s=&e->slots.v[i];
        for (size_t j=0;j<e->links.n;j++) {
            const Strand *cl=&e->links.v[j];
            if (!eq(cl->a,s->b) || !missing(cl->rel)) continue;
            lp_id mapping=pair_id(s->a,cl->b);
            for (size_t k=0;k<e->mappings.n;k++) {
                const Strand *m=&e->mappings.v[k];
                if (!eq(m->a,mapping) || !same_number(e,s->a,s->b,m->rel,scratch)) continue;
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
        lp_id id=triple_id(e->words[cs[i].word[j-1]].id,e->schema[FB_CASE],e->words[cs[i].word[j]].id);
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
                    if (!eq(a->first,e->words[cs[ci].word[w-1]].id)) continue;
                    lp_id dep=triple_id(a->first,e->schema[FB_CASE],e->words[cs[ci].word[w]].id);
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
static int locate(Reader *rd, const lp_id *example, size_t count, lp_id phrase, Ids *scratch){
    int match = -1;
    for (size_t i = 0; i < count; i++) if (eq(example[i], phrase)) {
        if (match >= 0) return -1;
        match = (int)i;
    }
    if (match >= 0) return match;
    size_t n = reader_parts(rd, &phrase, NULL, 0);
    if (!n || n > count) return -1;
    lp_vec_reserve(scratch,n);
    lp_id *parts=scratch->v;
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
    Ids scratch={0}, example={0};
    index_roles(e,&scratch);
    for (size_t j = 0; j < e->predicates.n; j++) {
        const Strand *p = &e->predicates.v[j];
        size_t nw = reader_parts(rd,&p->a,NULL,0);
        if (!nw) continue;
        if (nw>INT_MAX) { e->saturated=1; break; }
        lp_vec_reserve(&example,nw);
        lp_id *words=example.v;
        if (reader_parts(rd,&p->a,words,nw) != nw) continue;
        int vi = locate(rd, words, nw, p->b,&scratch);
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
                int pos = locate(rd, words, nw, x->b,&scratch);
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
    lp_vec_free(&scratch); lp_vec_free(&example);
    st->trips += reader_trips(rd)-prev;
    st->work.db_probes += reader_trips(rd)-prev;
}
/* UD feature pairs and dependency arcs are evidence about a construction,
 * not a record of a particular participant in the new event. */
static size_t clause_tests(Evidence *e, Clause *c, lp_id *ids){
    const lp_id *v=e->schema;
    if (c->predicate<0) return 0;
    lp_id pid = clause_pred_id(e, c);
    ids[0]=pair_id(pid,pair_id(v[FB_VOICE],v[FB_PASSIVE]));
    for (int i=0;i<c->n;i++) {
        lp_id word=e->words[c->word[i]].id;
        ids[1+3*(size_t)i]=triple_id(word,v[FB_AUX],pid);
        ids[2+3*(size_t)i]=triple_id(word,v[FB_PASSIVE_AUX],pid);
        ids[3+3*(size_t)i]=triple_id(word,v[FB_DET],e->words[c->word[i+1<c->n ? i+1 : i]].id);
    }
    return 3*(size_t)c->n+1;
}

static int analyze(Evidence *e, Clause *c, int question, const lp_id *ids, const uint8_t *ok){
    if (c->predicate<0) return 0;
    const lp_id *v=e->schema;
    int pred=c->predicate;
    int keep=0;
    c->auxiliary=-1;
    for (int i=0;i<c->n;i++) {
        int o=c->word[i];
        if (o!=pred && o!=c->focus) {
            if (o<pred && ok[0] && ok[2+3*(size_t)i] && allowed(e,v[FB_PASSIVE_AUX])) {
                c->passive=1; c->auxiliary=o; c->aux_claim=ids[2+3*(size_t)i]; c->voice_claim=ids[0];
                continue;
            }
            if (o<pred && ok[1+3*(size_t)i] && allowed(e,v[FB_AUX])) {
                c->auxiliary=o; c->aux_claim=ids[1+3*(size_t)i];
                continue;
            }
            if (ok[3+3*(size_t)i] && allowed(e,v[FB_DET])) {
                c->det_claims[c->ndet++]=ids[3+3*(size_t)i];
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
    return !c->passive || (c->n >= 4 && c->word[1] == pred);
}

/* Restrict to the set of passive predicates first. Join the returned
 * agents to the matching clauses, then check all case claims together. */
static void bind_passives(Evidence *e, Clause *cs, int nc){
    const lp_id *v = e->schema;
    lp_idmap *predicates = lp_idmap_new();
    for (int i=0; i<nc; i++)
        if (cs[i].predicate >= 0 && cs[i].passive)
            lp_idmap_put(predicates, &e->words[cs[i].predicate].id, NULL);
    Strands agents = {0};
    if (lp_idmap_count(predicates) && allowed(e,v[FB_CASE]))
        collect(e, predicates, &v[FB_AGENT], &agents);
    lp_idmap_free(predicates);
    typedef struct { int clause; size_t agent; } CaseLink;
    lp_vec(CaseLink) links = {0};
    Ids cases = {0};
    for (int i=0; i<nc; i++) {
        Clause *c = cs+i;
        if (c->predicate<0 || !c->passive) continue;
        lp_id prep = e->words[c->word[c->n-2]].id;
        for (size_t k=0;k<agents.n;k++) {
            if (!eq(agents.v[k].b,e->words[c->predicate].id)) continue;
            lp_push(&links, ((CaseLink){i,k}));
            lp_push(&cases, triple_id(prep,v[FB_CASE],agents.v[k].a));
        }
    }
    if (cases.n) {
        uint8_t *seen = lp_alloc(cases.n);
        for (size_t start=0; start<cases.n; ) {
            size_t len = cases.n-start;
            if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
            probe(e, cases.v+start, (int)len, seen+start);
            start+=len;
        }
        for (size_t i=0; i<cases.n; i++) {
            Clause *c = cs + links.v[i].clause;
            if (!seen[i] || !missing(c->agent_claim)) continue;
            const Strand *agent = agents.v + links.v[i].agent;
            c->case_claim=cases.v[i]; c->agent_claim=agent->id;
            lp_push(&e->annotations,*agent);
        }
        lp_free(seen);
    }
    lp_vec_free(&cases); lp_vec_free(&links); lp_vec_free(&agents);
    for (int i=0; i<nc; i++) {
        Clause *c=cs+i;
        if (c->predicate<0 || !c->passive) continue;
        if (missing(c->agent_claim)) { c->predicate=-1; continue; }
        int promoted=c->word[0];
        c->word[0]=c->word[c->n-1];
        memmove(c->word+3,c->word+2,(size_t)(c->n-4)*sizeof(int));
        c->word[2]=promoted;
        c->n--;
    }
}

static int bind_frame(Evidence *e, const Clause *c, const Frame *pattern, Frame *bound){
    Frame f=*pattern;
    f.verb=c->predicate; f.passive=c->passive;
    lp_id pred_id = clause_pred_id(e, c);
    lp_id form=f.sense_link->bridge ? e->bridges.v[f.sense_link->bridge-1].source.a : f.sense_link->a;
    if (!eq(pred_id,form)) {
        f.lemma=edge(&e->lemmas,pred_id,e->schema[FB_LEMMA],form);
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
        int nom[FW_CHAIN], nnom = 0, adp_seen = 0;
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
            if (nnom>=f.n) return 0;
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
            if (j<=vi || j+1>=c->n || !eq(a->first,e->words[o].id)) return 0;
            a->marker_occ=o;
            o=c->word[++j];
        } else if (j>vi && o!=c->focus && possible(e,o,LP_UPOS_SLOT_ADP) &&
                   !missing(a->first) && eq(a->first,e->words[o].id)) return 0;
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
    Strands evidence;
    lp_id support[FW_CHAIN*8];
    int nsupport;
    double strength, weakest;
} Solution;
static void rely(Solution *m,const Strand *x){
    if (!x) return;
    for (size_t i=0;i<m->evidence.n;i++) if(eq(m->evidence.v[i].id,x->id)) return;
    lp_push(&m->evidence,*x);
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
    if (f->sense_link->bridge) {
        const LexicalBridge *b=e->bridges.v+f->sense_link->bridge-1;
        rely(m,&b->source); rely(m,&b->peer);
    }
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
    rely_annotation(e,m,missing(c->stem_claim) ? e->words[c->predicate].role_claim : c->stem_claim);
    for (int i=0;i<c->ndet;i++) rely_annotation(e,m,c->det_claims[i]);
}
static void unify(Evidence *e, const Frame *p, const Frame *q, int focus, const Clause *cs,int nc,Solution *out){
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
            if (!hole && !eq(e->words[want->occ].id,e->words[have->occ].id)) continue;
            lp_id a=have->arg->rel,b=want->arg->rel;
            const RolePath *l=NULL,*r=NULL;
            if (cross) {
                if (!bridge(e,a,b,&l,&r)) continue;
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
    if (match.answer<0 || q->n<2 || (cross && !linked)) goto discard;
    rely_annotation(e,&match,e->focus_claim);
    for (int k=0;k<nc;k++) if (cs[k].predicate==p->verb || cs[k].predicate==q->verb)
        use_analysis(e,&match,&cs[k]);
    use_frame(e,&match,p);
    use_frame(e,&match,q);
    if (out->answer>=0 && (!eq(e->words[out->answer].id,e->words[match.answer].id) || !eq(out->premise.sense,p->sense))) {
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

static void write_id(FILE *r,const char *k,lp_id id){
    char h[33]; lp_id_hex(&id,h);
    fprintf(r,",\"%s\":\"%s\"",k,h);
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

    /* Compare sets of positive, scoped values for each firmware attribute.
     * A missing observation cannot rule out a competitor. A unique survivor
     * still needs at least one shared feature to establish agreement. */
    size_t count=(1+(size_t)ncand)*width;
    lp_id *tests=lp_alloc(count*sizeof *tests);
    uint8_t *ok=lp_zalloc(count);
    for (size_t j=0;j<width;j++) {
        lp_id feature=pair_id(fw->agreement_ids[2*j],fw->agreement_ids[2*j+1]);
        tests[j]=pair_id(e->words[pron_occ].id,feature);
        for (size_t i=0;i<(size_t)ncand;i++)
            tests[(1+i)*width+j]=pair_id(e->words[cands[i].occ].id,feature);
    }
    for (size_t start=0;start<count && room(e);) {
        size_t len=count-start;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        probe(e,tests+start,(int)len,ok+start);
        start+=len;
    }
    int best_occ=-1;
    size_t match=0;
    for (size_t i=0;i<(size_t)ncand;i++) {
        size_t base=(1+i)*width;
        int conflict=0;
        for (size_t j=0;j<width && !conflict;j++) if (ok[j]) {
            int known=0, overlap=0;
            for (size_t k=0;k<width;k++) if (ok[base+k] && eq(fw->agreement_ids[2*j],fw->agreement_ids[2*k])) {
                known=1;
                overlap|=ok[k];
            }
            conflict=known && !overlap;
        }
        if (!conflict) {
            if (!*nalts) match=base;
            alts[(*nalts)++]=cands[i];
        }
    }
    if (*nalts==1 && !e->exhausted) {
        *nalts=0;
        for (size_t k=0;k<width;k++) if (ok[k] && ok[match+k]) {
            rely_annotation(e,answer,tests[k]);
            rely_annotation(e,answer,tests[match+k]);
            best_occ=alts[0].occ;
        }
    }
    lp_free(tests); lp_free(ok);
    return best_occ;
}

FrameProjection lp_program_frames(State *st, const LpForwardRequest *req, int stored, FILE *r){
    FrameProjection out={ .ordinal=-1 };
    const Firmware *fw=st->fw;
    if (!fw->nframe || !st->pg || !st->rd || st->nocc<=0) return out;
    const lp_highway *hw=lp_highway_map(NULL);
    const lp_bank *upos=hw?lp_highway_bank(hw,"upos"):NULL;
    if (!upos || (st->witness_scoped && !st->nwitness_scope)) return out;
    Evidence e={.st=st,.schema=fw->id.frame,.hw=hw,.upos=upos};
    FrameInput input={0};
    int valid=lp_program_frame_input(&e,req,stored,&input);
    if (valid<=0 || e.exhausted) {
        out.active=1;
        if (valid<0 || e.exhausted) st->work.truncated=1;
        out.reason=!valid ? "abstained: stored message failed identity verification" :
                   valid<0 ? "truncated: conversation occurrence index overflow" :
                   "truncated: historical evidence budget exhausted";
        lp_program_frame_input_free(&input);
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
        if (!boundary && (tag(&e,i,LP_UPOS_SLOT_SCONJ) || tag(&e,i,LP_UPOS_SLOT_PUNCT))) boundary=1;
        if (boundary) { is_boundary[i]=1; start=1; continue; }
        if (!e.words[i].composed) continue;
        if (start) offsets[n++]=i;
        start=0;
    }
    if (n<2 || offsets[n-1]<base) {
        lp_free(offsets); lp_free(is_boundary);
        lp_program_frame_input_free(&input);
        return out;
    }
    /* Interrogative evidence belongs to an occurrence. Its position in the
     * clause is not a cross-linguistic invariant. */
    lp_id feature=pair_id(e.schema[FB_PRON_TYPE],e.schema[FB_INTERROGATIVE]);
    /* One focus test per current occurrence, three arc tests per word
     * and one voice test per nonempty clause. */
    lp_id *tests=lp_alloc(((size_t)st->nocc+3*input.words.n+(size_t)n)*sizeof *tests);
    int *candidates=lp_alloc(input.words.n*sizeof *candidates), nt=0, focus=-1;
    for (int i=offsets[n-1];i<total;i++) if (e.words[i].composed && !is_boundary[i]) {
        candidates[nt]=i;
        tests[nt++]=pair_id(e.words[i].id,feature);
    }
    Clause *cs=lp_zalloc((size_t)n*sizeof *cs);
    size_t *at=lp_alloc((size_t)n*sizeof *at), count=(size_t)nt;
    int *positions=lp_alloc(input.words.n*sizeof *positions);
    lp_id *dets=lp_alloc(input.words.n*sizeof *dets);
    for (int k=0;k<n;k++) {
        Clause *c=&cs[k];
        c->word=positions+offsets[k];
        c->det_claims=dets+offsets[k];
        c->predicate=-1;
        c->focus=-1;
        int end=k+1<n?offsets[k+1]:total;
        for (int i=offsets[k];i<end;i++) if (e.words[i].composed && !is_boundary[i]) c->word[c->n++]=i;
    }
    resolve_predicates(&e,cs,n);
    for (int k=0;k<n;k++) {
        at[k]=count;
        count+=clause_tests(&e,&cs[k],tests+count);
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
    int many=0;
    for (int i=0;i<nt;i++) if (seen[i]) {
        if (focus>=0) many=1;
        else { focus=candidates[i]; e.focus_claim=tests[i]; }
    }
    if (st->trace_out) fprintf(st->trace_out,
        "FRAME %zu prior messages, %d prior occurrences, %d clauses, %zu distinct claims, focus=%d, predicate=%d\n",
        input.roots.n-1,base,n,nk,focus,cs[n-1].predicate);
    if (e.exhausted || focus<0 || (!many && cs[n-1].predicate<0)) {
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
        if (!analyze(&e,c,k==n-1,tests+at[k],seen+at[k])) c->predicate=-1;
    }
    bind_passives(&e,cs,n);
    if (cs[n-1].predicate<0) {
        out.reason="abstained: clause lacks a supported predicate or polarity analysis";
        goto done;
    }
    for (int k=0;k<n;k++) {
        Clause *c=&cs[k];
        if (c->predicate<0) continue;
        int verb=c->predicate;
        if (!missing(e.words[verb].role_claim)) {
            Strand role={.id=e.words[verb].role_claim,.confidence=e.words[verb].confidence,.policy_weight=1};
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
            disc_alts=lp_alloc(input.words.n*sizeof *disc_alts);
            int resolved = resolve_pronoun_antecedent(&e, cs, n, ans.answer, ans.premise.verb, &ans, disc_alts, &ndisc_alts);
            if (resolved >= 0 && !ndisc_alts) ans.answer = resolved;
            else {
                out.reason=ndisc_alts ? "abstained: competing pronoun antecedents" : "abstained: pronoun has no verified antecedent";
                ans.answer = -1;
            }
        }
        if (ans.answer>=0 && lp_program_is_realizable_id(st,hw,&e.words[ans.answer].id)) {
            out.ordinal=ans.answer;
            out.proposal=(Prop){ .id=e.words[ans.answer].id, .kind=P_BOUND, .occ=ans.answer<base ? -1 : ans.answer-base,
                                  .shape=INFINITY, .conf=ans.weakest, .force=ans.strength, .tier=e.words[ans.answer].tier };
            for (int k=0;k<n;k++) {
                if (cs[k].predicate!=ans.premise.verb && cs[k].predicate!=ans.query.verb) continue;
                int end=k+1<n?offsets[k+1]:total;
                for (int i=offsets[k];i<end;i++) if (i>=base && e.words[i].composed) bit_set(st->pool, &out.proposal.by[CH_STRAND],i-base);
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
    if (out.ordinal>=0 && out.ordinal<base && stored) out.prior_stored=1;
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
            fprintf(r,",\"strength\":%.17g,\"minimum_standing\":%.17g,\"strands\":[",ans.strength,ans.weakest);
            for (size_t i=0;i<ans.evidence.n;i++) {
                const Strand *x=ans.evidence.v+i;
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
    lp_vec_free(&ans.evidence);
    lp_free(disc_alts);
    lp_vec_free(&e.mappings); lp_vec_free(&e.pairs); lp_vec_free(&e.roles);
    lp_vec_free(&patterns); lp_vec_free(&premises); lp_vec_free(&questions);
    lp_vec_free(&e.lemmas); lp_vec_free(&e.senses); lp_vec_free(&e.slots);
    lp_vec_free(&e.links); lp_vec_free(&e.predicates);
    lp_vec_free(&e.bridges);
cleanup:
    lp_free(positions); lp_free(dets); lp_free(at); lp_free(cs);
    lp_free(candidates); lp_free(seen); lp_free(tests); lp_free(offsets); lp_free(is_boundary);
    lp_vec_free(&e.annotations);
    lp_program_frame_input_free(&input);
    return out;
}
