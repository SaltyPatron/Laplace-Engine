#include "program_frames_internal.h"
#include <limits.h>

static size_t utf8_append_cp(uint8_t *dst, size_t cap, size_t len, uint32_t cp){
    if (cp <= 0x7Fu) { if (len + 1 > cap) return 0; dst[len++] = (uint8_t)cp; return len; }
    if (cp <= 0x7FFu) {
        if (len + 2 > cap) return 0;
        dst[len++] = (uint8_t)(0xC0u | (cp >> 6));
        dst[len++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return len;
    }
    if (cp <= 0xFFFFu) {
        if (len + 3 > cap) return 0;
        dst[len++] = (uint8_t)(0xE0u | (cp >> 12));
        dst[len++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[len++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return len;
    }
    if (cp <= 0x10FFFFu) {
        if (len + 4 > cap) return 0;
        dst[len++] = (uint8_t)(0xF0u | (cp >> 18));
        dst[len++] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        dst[len++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[len++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return len;
    }
    return 0;
}

void lp_pf_resolve_predicates(Evidence *e, Clause *cs, int nc){
    const lp_tier0_record *verb=lp_highway_at(e->hw,e->upos->list,LP_UPOS_SLOT_VERB);
    lp_idmap *tests=lp_idmap_new();
    lp_vec(Stem) stems={0};
    for (int k=0;k<nc;k++) {
        Clause *c=&cs[k];
        int pos=-1, negative=0;
        for (int j=0;j<c->n;j++) {
            int o=c->word[j];
            negative |= e->words[o].polarity<0;
            if (tag(e,o,LP_UPOS_SLOT_VERB)) pos=j;
        }
        if (negative) continue;
        if (pos>=0) {
            c->predicate=c->word[pos];
            c->predicate_id=e->words[c->predicate].id;
            if (!(pos && c->word[pos-1]+1==c->predicate) &&
                !(pos+1<c->n && c->word[pos+1]==c->predicate+1)) continue;
        }
        if (!verb || !e->st->c) continue;
        for (int start=0;start+1<c->n;start++) {
            if (c->word[start]+1!=c->word[start+1]) continue;
            uint8_t utf[256];
            size_t ulen=0;
            for (int j=start;j<c->n && j-start<6;j++) {
                int o=c->word[j];
                if ((j>start && o!=c->word[j-1]+1) || o==c->focus ||
                    tag(e,o,LP_UPOS_SLOT_PUNCT)) break;
                const FrameWord *part=e->words+o;
                if (j>start && part[-1].message!=part->message) break;
                if (!part->scalars && (!part->bytes || !part->len)) break;
                size_t at=0;
                while (at<(part->scalars ? part->nscalars : part->len)) {
                    uint32_t cp=0;
                    if (part->scalars) {
                        int64_t v=T0 ? lp_tier0_codepoint(T0, &part->scalars[at++]) : -1;
                        if (v<0) { ulen=0; break; }
                        cp=(uint32_t)v;
                        ulen=utf8_append_cp(utf,sizeof utf,ulen,cp);
                        if (!ulen) break;
                    } else {
                        size_t prev=at;
                        if (!lp_utf8_next(part->bytes,part->len,&at,&cp)) { ulen=0; break; }
                        if (ulen+(at-prev)>sizeof utf) { ulen=0; break; }
                        memcpy(utf+ulen,part->bytes+prev,at-prev);
                        ulen+=at-prev;
                    }
                    if (j==start) continue;
                    Stem s={.clause=k,.start=start,.end=j};
                    s.stem=lp_text_decompose(e->st->c,utf,ulen,NULL,NULL).id;
                    lp_id claim=pair_id(s.stem,verb->id);
                    s.test=lp_idmap_put(tests,&claim,NULL);
                    lp_push(&stems,s);
                }
                if (!ulen) break;
            }
        }
    }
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
static void index_peer_senses(Evidence *e, const lp_list *pb, lp_idmap *unmapped, lp_idmap *senses){
    State *st=e->st;
    const Lexicalization *lx=&st->lexical;
    if (!pb || !lp_idmap_count(unmapped) || missing(lx->sense) || lx->np!=3 || lx->concept<1 || lx->concept>2 ||
        lx->lang<1 || lx->lang>2 || lx->concept==lx->lang) return;
    Strands src={0}, peers={0}, roles={0};
    collect(e,unmapped,&lx->sense,&src);
    lp_idmap *tuples=lp_idmap_new();
    for (size_t i=0;i<src.n;i++)
        if (lp_idmap_find(unmapped,&src.v[i].a)>=0) lp_idmap_put(tuples,&src.v[i].b,NULL);
    lp_idmap *by_concept=lp_idmap_sized(sizeof(Indices));
    if (lp_idmap_count(tuples) && room(e)) {
        uint64_t prev=reader_trips(st->rd);
        reader_prefetch_direct(st->rd,lp_idmap_keys(tuples),lp_idmap_count(tuples));
        int has_prompt_lang=0;
        if (st->nlang>0) {
            for (size_t i=0;i<src.n && !has_prompt_lang;i++) {
                const Strand *s=src.v+i;
                lp_id parts[3];
                if (lp_idmap_find(unmapped,&s->a)<0 || reader_parts(st->rd,&s->b,NULL,0)!=3 ||
                    reader_parts(st->rd,&s->b,parts,3)!=3 || !eq(parts[0],s->a)) continue;
                for (int y=0;y<st->nlang && !has_prompt_lang;y++)
                    has_prompt_lang=eq(parts[lx->lang],st->lang[y]);
            }
        }
        for (size_t i=0;i<src.n;i++) {
            const Strand *s=src.v+i;
            lp_id parts[3];
            if (lp_idmap_find(unmapped,&s->a)<0 || reader_parts(st->rd,&s->b,NULL,0)!=3 ||
                reader_parts(st->rd,&s->b,parts,3)!=3 || !eq(parts[0],s->a)) continue;
            if (has_prompt_lang) {
                int in_lang=0;
                for (int y=0;y<st->nlang && !in_lang;y++) in_lang=eq(parts[lx->lang],st->lang[y]);
                if (!in_lang) continue;
            }
            Indices *indices=lp_idmap_get(by_concept,&parts[lx->concept],NULL);
            lp_push(indices,i);
        }
        uint64_t trips=reader_trips(st->rd)-prev;
        st->trips+=trips; st->work.db_probes+=trips;
    }
    lp_idmap_free(tuples);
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

void lp_pf_index_examples(Evidence *e, Clause *clauses, int nc){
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
    lp_idmap *direct = lp_idmap_new();
    for (size_t i = 0; i < e->senses.n; i++) {
        Strand *x = &e->senses.v[i];
        if (pb && lp_highway_slot(e->hw,pb,&x->b) >= 0) {
            lp_idmap_put(senses,&x->b,NULL);
            lp_idmap_put(direct,&x->a,NULL);
        }
    }
    /* Only bridge through CILI for clauses whose predicate and attested lemmas
     * have no direct roleset. Expanding inflected forms or unrelated cross-lingual
     * lemmas of an already-mapped predicate explodes into hundreds of irrelevant
     * senses and scans hundreds of thousands of rows. */
    lp_idmap *unmapped = lp_idmap_new();
    for (int c = 0; c < nc; c++) {
        if (clauses[c].predicate < 0) continue;
        lp_id pid = clause_pred_id(e, &clauses[c]);
        int has_direct = lp_idmap_find(direct, &pid) >= 0;
        for (size_t i = 0; !has_direct && i < e->lemmas.n; i++) {
            const Strand *l = &e->lemmas.v[i];
            if (eq(l->a, pid) && lp_idmap_find(direct, &l->b) >= 0) has_direct = 1;
        }
        if (has_direct) continue;
        lp_idmap_put(unmapped, &pid, NULL);
        for (size_t i = 0; i < e->lemmas.n; i++) {
            const Strand *l = &e->lemmas.v[i];
            if (eq(l->a, pid)) lp_idmap_put(unmapped, &l->b, NULL);
        }
    }
    if (lp_idmap_count(unmapped) > 0) index_peer_senses(e, pb, unmapped, senses);
    lp_idmap_free(direct);
    lp_idmap_free(unmapped);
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

const Strand *lp_pf_slot_of(const Evidence *e, lp_id sense, lp_id slot){
    return edge(&e->slots, sense, e->schema[FB_SLOT], slot);
}

/* SemLink attests a mapping [roleset, class] and, separately, each
 * [mapping, ARGn, thematic role]. Verify both before using a shared role.
 * A slot's other annotations (UPOS, class, frame, etc.) aren't roles. */
void lp_pf_crosswalks(Evidence *e){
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
void lp_pf_index_roles(Evidence *e,Ids *scratch){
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
void lp_pf_case_markers(Evidence *e,Frames *patterns,const Clause *cs,int nc){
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
        lp_id w=e->words[cs[i].word[j-1]].id;
        lp_id id=triple_id(w,e->schema[FB_CASE],e->words[cs[i].word[j]].id);
        lp_idmap_put(keys,&id,NULL);
        if (tag(e,cs[i].word[j-1],LP_UPOS_SLOT_ADP)) {
            lp_id tag_id=pair_id(w,adp->id);
            lp_idmap_put(keys,&tag_id,NULL);
            for (size_t pi=0;pi<patterns->n;pi++) {
                const Frame *f=&patterns->v[pi];
                for (int aj=f->before;aj<f->n;aj++) {
                    if (missing(f->args[aj].last)) continue;
                    lp_id dep_ex=triple_id(w,e->schema[FB_CASE],f->args[aj].last);
                    lp_idmap_put(keys,&dep_ex,NULL);
                }
            }
        }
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

static int has_annotation(const Evidence *e, lp_id id){
    if (missing(id)) return 0;
    for (size_t i=0;i<e->annotations.n;i++) if (eq(e->annotations.v[i].id,id)) return 1;
    return 0;
}

/* Resolve firmware-declared role_frame memberships for prompt post-verbal ADPs
 * and interrogative ADV foci in one batched lookup, joining attested lexical
 * units ([F · lu], lu_member, word) and 0/1-hop frame inheritance ([F, inh, S])
 * against the firmware's role -> super-frame map. */
void lp_pf_role_frames(Evidence *e, const Clause *cs, int nc){
    State *st=e->st;
    const Firmware *fw=st->fw;
    if (fw->nrole_frame<5 || !st->rd || !room(e)) return;
    lp_id lu_rel=fw->role_frame_ids[0], inh_rel=fw->role_frame_ids[1];
    if (!allowed(e,lu_rel) || !allowed(e,inh_rel)) return;
    lp_idmap *focus_words=lp_idmap_new(), *query_words=lp_idmap_new();
    for (int k=0;k<nc;k++) {
        const Clause *c=&cs[k];
        if (c->predicate<0) continue;
        int vi=0;
        while (vi<c->n && c->word[vi]!=c->predicate) vi++;
        for (int j=0;j<c->n;j++) {
            int o=c->word[j];
            if (o==c->focus && tag(e,o,LP_UPOS_SLOT_ADV)) {
                lp_idmap_put(focus_words,&e->words[o].id,NULL);
                lp_idmap_put(query_words,&e->words[o].id,NULL);
            } else if (j>vi && j+1<c->n && tag(e,o,LP_UPOS_SLOT_ADP)) {
                lp_idmap_put(query_words,&e->words[o].id,NULL);
            }
        }
    }
    if (!lp_idmap_count(query_words)) {
        lp_idmap_free(focus_words); lp_idmap_free(query_words);
        return;
    }
    Strands focus_lemmas={0};
    if (lp_idmap_count(focus_words)) {
        collect(e,focus_words,&e->schema[FB_LEMMA],&focus_lemmas);
        for (size_t i=0;i<focus_lemmas.n;i++)
            if (lp_idmap_find(focus_words,&focus_lemmas.v[i].a)>=0)
                lp_idmap_put(query_words,&focus_lemmas.v[i].b,NULL);
    }
    Strands lu_links={0};
    collect(e,query_words,&lu_rel,&lu_links);
    lp_idmap *lus=lp_idmap_new();
    for (size_t i=0;i<lu_links.n;i++)
        if (lp_idmap_find(query_words,&lu_links.v[i].b)>=0) lp_idmap_put(lus,&lu_links.v[i].a,NULL);
    if (lp_idmap_count(lus) && room(e)) {
        uint64_t prev=reader_trips(st->rd);
        reader_prefetch_direct(st->rd,lp_idmap_keys(lus),lp_idmap_count(lus));
        uint64_t trips=reader_trips(st->rd)-prev;
        st->trips+=trips; st->work.db_probes+=trips;
        /* Collect unique super-frames declared in firmware role_frame pairs. */
        lp_idmap *targets=lp_idmap_new();
        for (int p=3;p+1<fw->nrole_frame;p+=2) lp_idmap_put(targets,&fw->role_frame_ids[p+1],NULL);
        /* Keep only single-word FrameNet LUs or direct frame matches by extracting
         * F = parts(lu)[0] for every attested [lu, consist of, word]. */
        typedef struct { lp_id word, frame, lu_claim; } RawWF;
        lp_vec(RawWF) raws={0};
        lp_idmap *frames=lp_idmap_new();
        for (size_t i=0;i<lu_links.n;i++) {
            const Strand *s=&lu_links.v[i];
            if (lp_idmap_find(query_words,&s->b)<0) continue;
            lp_id parts[2];
            if (reader_parts(st->rd,&s->a,NULL,0)!=2 || reader_parts(st->rd,&s->a,parts,2)!=2) continue;
            /* Ignore multi-word idiom LUs (whose LU name contains a space). */
            size_t np_lu=reader_parts(st->rd,&parts[1],NULL,0);
            if (np_lu>4) continue;
            lp_id f=parts[0];
            lp_idmap_put(frames,&f,NULL);
            lp_push(&raws,((RawWF){ s->b, f, s->id }));
        }
        /* Batch-probe [F, Inheritance, target_frame] for all candidate frames F. */
        size_t nf=lp_idmap_count(frames), nt=lp_idmap_count(targets);
        lp_idmap *inh_tests=lp_idmap_new();
        for (size_t fi=0;fi<nf;fi++) {
            lp_id f=*lp_idmap_key(frames,fi);
            if (lp_idmap_find(targets,&f)>=0) continue;
            for (size_t ti=0;ti<nt;ti++) {
                lp_id t=*lp_idmap_key(targets,ti);
                lp_id cl=triple_id(f,inh_rel,t);
                lp_idmap_put(inh_tests,&cl,NULL);
            }
        }
        size_t n_inh=lp_idmap_count(inh_tests);
        uint8_t *inh_ok=n_inh ? lp_zalloc(n_inh) : NULL;
        for (size_t at=0;at<n_inh && room(e);) {
            size_t len=n_inh-at;
            if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
            probe(e,lp_idmap_keys(inh_tests)+at,(int)len,inh_ok+at);
            at+=len;
        }
        for (size_t i=0;i<raws.n;i++) {
            lp_id w=raws.v[i].word, f=raws.v[i].frame, lu_cl=raws.v[i].lu_claim;
            for (size_t ti=0;ti<nt;ti++) {
                lp_id t=*lp_idmap_key(targets,ti);
                lp_id inh_cl={{0}};
                int ok=0;
                if (eq(f,t)) ok=1;
                else if (n_inh) {
                    lp_id cl=triple_id(f,inh_rel,t);
                    int idx=lp_idmap_find(inh_tests,&cl);
                    if (idx>=0 && inh_ok[idx]) { ok=1; inh_cl=cl; }
                }
                if (!ok) continue;
                lp_push(&e->word_frames,((WordFrame){ w, t, lu_cl, inh_cl }));
                for (size_t li=0;li<focus_lemmas.n;li++) {
                    if (eq(focus_lemmas.v[li].b,w) && lp_idmap_find(focus_words,&focus_lemmas.v[li].a)>=0)
                        lp_push(&e->word_frames,((WordFrame){ focus_lemmas.v[li].a, t, lu_cl, inh_cl }));
                }
            }
        }
        lp_free(inh_ok); lp_idmap_free(inh_tests);
        lp_vec_free(&raws); lp_idmap_free(frames); lp_idmap_free(targets);
    }
    lp_idmap_free(lus); lp_vec_free(&lu_links); lp_vec_free(&focus_lemmas);
    lp_idmap_free(focus_words); lp_idmap_free(query_words);
}

static int slot_accepts_word(const Evidence *e, lp_id slot, lp_id word_id){
    const Firmware *fw=e->st->fw;
    if (fw->nrole_frame<5 || !e->word_frames.n) return 0;
    lp_id role_rel=fw->role_frame_ids[2];
    for (size_t i=0;i<e->links.n;i++) {
        const Strand *x=&e->links.v[i];
        if (!eq(x->a,slot) || !eq(x->rel,role_rel)) continue;
        for (int p=3;p+1<fw->nrole_frame;p+=2) {
            if (!eq(x->b,fw->role_frame_ids[p])) continue;
            lp_id req_frame=fw->role_frame_ids[p+1];
            for (size_t wf=0;wf<e->word_frames.n;wf++)
                if (eq(e->word_frames.v[wf].word,word_id) && eq(e->word_frames.v[wf].frame,req_frame))
                    return 1;
        }
    }
    return 0;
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
void lp_pf_templates(Evidence *e, Frames *out){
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
    lp_pf_index_roles(e,&scratch);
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
                if (!eq(x->a,p->a) || !lp_pf_slot_of(e,s->b,x->rel)) continue;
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
size_t lp_pf_clause_tests(Evidence *e, Clause *c, lp_id *ids){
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

int lp_pf_analyze(Evidence *e, Clause *c, int question, const lp_id *ids, const uint8_t *ok){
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
            if (ok[1+3*(size_t)i] && allowed(e,v[FB_AUX])) {
                c->auxiliary=o; c->aux_claim=ids[1+3*(size_t)i];
                continue;
            }
            if (ok[3+3*(size_t)i] && allowed(e,v[FB_DET])) {
                c->det_claims[c->ndet++]=ids[3+3*(size_t)i];
                continue;
            }
            /* Reject prior interrogative clauses once determiners and
             * auxiliaries are stripped so a prior question cannot pose as a
             * premise, while multilingual article/preposition homographs
             * (e.g. "a" with [a, det, book] or ADP "on") stay declarative. */
            if (!question && e->words[o].interrogative && !tag(e,o,LP_UPOS_SLOT_ADP))
                return 0;
        }
        c->word[keep++]=o;
    }
    c->n=keep;
    if (question && c->auxiliary>=0 && c->auxiliary<pred && !c->passive && c->word[0]==c->focus) {
        /* A fronted question with a pre-verbal auxiliary keeps its overt subject.
         * Its missing constituent is matched against the other frame slots. */
        memmove(c->word,c->word+1,(size_t)(c->n-1)*sizeof(int));
        c->word[c->n-1]=c->focus;
    }
    return !c->passive || (c->n >= 2 && c->word[1] == pred);
}

/* Restrict to the set of passive predicates first. Join the returned
 * agents to the matching clauses, then check all case claims together. */
void lp_pf_bind_passives(Evidence *e, Clause *cs, int nc){
    const lp_id *v = e->schema;
    lp_idmap *predicates = lp_idmap_new();
    for (int i=0; i<nc; i++)
        if (cs[i].predicate >= 0 && cs[i].passive && cs[i].n >= 4)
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
        if (c->predicate<0 || !c->passive || c->n < 4) continue;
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
        /* Agentless passives (e.g. "Who was given the book?", "What was bought?")
         * retain c->passive == 1 with missing(c->agent_claim) and bind their
         * promoted subject directly to an unmarked internal frame slot in lp_pf_bind_frame. */
        if (missing(c->agent_claim)) continue;
        int promoted=c->word[0];
        c->word[0]=c->word[c->n-1];
        memmove(c->word+3,c->word+2,(size_t)(c->n-4)*sizeof(int));
        c->word[2]=promoted;
        c->n--;
    }
}

int lp_pf_bind_frame(Evidence *e, const Clause *c, const Frame *pattern, Frame *bound){
    Frame f=*pattern;
    f.verb=c->predicate; f.passive=c->passive;
    lp_id pred_id = clause_pred_id(e, c);
    lp_id form=f.sense_link->bridge ? e->bridges.v[f.sense_link->bridge-1].source.a : f.sense_link->a;
    if (!eq(pred_id,form)) {
        f.lemma=edge(&e->lemmas,pred_id,e->schema[FB_LEMMA],form);
        if (!f.lemma) return 0;
    }
    /* A directly annotated inflection anchors a sense. Keep alternations
     * of that same sense, excluding templates for unrelated homographs.
     * Never reject a base lemma directly attested for f.sense merely because
     * that sense's PropBank examples happened to use inflected forms (e.g.
     * sit.01 examples using "sat"/"sitting" while sit.07 uses "sit"). */
    if (!eq(pred_id, form)) {
        int attested_form=0, attested_sense=0;
        for (size_t i=0;i<e->predicates.n;i++) {
            const Strand *p=&e->predicates.v[i];
            if (!eq(p->b,pred_id)) continue;
            for (size_t j=0;j<e->links.n;j++) {
                const Strand *x=&e->links.v[j];
                if (!eq(x->a,p->a)) continue;
                if (lp_pf_slot_of(e,f.sense,x->rel)) attested_sense=1;
                for (size_t k=0;k<e->slots.n;k++) if (eq(e->slots.v[k].b,x->rel)) attested_form=1;
            }
        }
        if (attested_form && !attested_sense) return 0;
    }
    int vi=0;
    while (vi<c->n && c->word[vi]!=f.verb) vi++;
    /* Agentless passive voice (e.g. "Who was given the book?", "What was given to Mary?",
     * "What was bought?"): the external active subject f.args[0] (f.before == 1) is
     * suppressed, an unmarked post-verbal internal argument promotes to c->word[0]
     * (before f.verb at vi == 1), and remaining internal slots bind c->word[2..c->n-1]. */
    if (c->passive && missing(c->agent_claim)) {
        if (vi != 1 || f.before != 1 || f.n < 2) return 0;
        int sub_o = c->word[0];
        if (sub_o != c->focus && (tag(e,sub_o,LP_UPOS_SLOT_ADP) || tag(e,sub_o,LP_UPOS_SLOT_CCONJ) ||
            tag(e,sub_o,LP_UPOS_SLOT_PUNCT) || tag(e,sub_o,LP_UPOS_SLOT_VERB))) return 0;
        for (int prom = 1; prom < f.n; prom++) {
            Frame pf = f;
            if (!missing(pf.args[prom].marker_claim)) continue;
            Argument out_args[FW_CHAIN];
            int nout = 0;
            out_args[nout] = pf.args[prom];
            out_args[nout++].occ = sub_o;
            int j = 2, ok_p = 1;
            for (int i = 1; i < pf.n && ok_p; i++) {
                if (i == prom) continue;
                Argument a = pf.args[i];
                if (j >= c->n) {
                    if (missing(a.marker_claim)) {
                        int omitted = 0;
                        for (size_t ex = 0; ex < e->predicates.n && !omitted; ex++) {
                            lp_id example = e->predicates.v[ex].a;
                            int nslot = 0, shared = 0;
                            for (size_t b = 0; b < e->links.n; b++) {
                                const Strand *x = &e->links.v[b];
                                if (!eq(x->a, example) || !lp_pf_slot_of(e, pf.sense, x->rel)) continue;
                                nslot++;
                                for (int l = 0; l < i; l++) if (eq(x->rel, pf.args[l].arg->rel)) shared++;
                            }
                            if (nslot == i && shared == i) omitted = 1;
                        }
                        if (!omitted) ok_p = 0;
                    }
                    break;
                }
                int o = c->word[j];
                if (!missing(a.marker_claim)) {
                    if (j + 1 < c->n && eq(a.first, e->words[o].id)) {
                        a.marker_occ = o;
                        o = c->word[++j];
                    } else if (j + 1 < c->n && tag(e, o, LP_UPOS_SLOT_ADP) &&
                               slot_accepts_word(e, a.arg->rel, e->words[o].id)) {
                        const lp_tier0_record *adp = lp_highway_at(e->hw, e->upos->list, LP_UPOS_SLOT_ADP);
                        lp_id adp_tag = adp ? pair_id(e->words[o].id, adp->id) : (lp_id){{0}};
                        lp_id dep = triple_id(e->words[o].id, e->schema[FB_CASE], e->words[c->word[j + 1]].id);
                        if (!has_annotation(e, dep) && !missing(a.last))
                            dep = triple_id(e->words[o].id, e->schema[FB_CASE], a.last);
                        if (!has_annotation(e, adp_tag) || !has_annotation(e, dep)) { ok_p = 0; break; }
                        a.marker_claim = dep;
                        a.marker_tag = adp_tag;
                        a.marker_occ = o;
                        o = c->word[++j];
                    } else if (o == c->focus && tag(e, o, LP_UPOS_SLOT_ADV) &&
                               slot_accepts_word(e, a.arg->rel, e->words[o].id)) {
                        a.marker_claim = (lp_id){{0}};
                        a.marker_tag = (lp_id){{0}};
                        a.marker_source = (lp_id){{0}};
                        a.marker_occ = -1;
                    } else { ok_p = 0; break; }
                } else if (o != c->focus && possible(e, o, LP_UPOS_SLOT_ADP) &&
                           !missing(a.first) && eq(a.first, e->words[o].id)) {
                    ok_p = 0; break;
                }
                if (o != c->focus && (tag(e, o, LP_UPOS_SLOT_ADP) || tag(e, o, LP_UPOS_SLOT_CCONJ) ||
                    tag(e, o, LP_UPOS_SLOT_PUNCT) || tag(e, o, LP_UPOS_SLOT_VERB))) {
                    ok_p = 0; break;
                }
                a.occ = o;
                out_args[nout++] = a;
                j++;
            }
            if (ok_p && j == c->n && nout >= 1) {
                memcpy(pf.args, out_args, (size_t)nout * sizeof *out_args);
                pf.n = nout;
                pf.before = 1;
                *bound = pf;
                return 1;
            }
        }
        return 0;
    }
    /* Verb-final (SOV) postpositional binding when all overt arguments precede the predicate
     * and carry attested ADP postpositions (e.g. [arg0, ADP, arg1, ADP, arg2, ADP, verb]),
     * or a post-verbal SOV subject cleft ([arg1, ADP, ..., verb, particles*, FOCUS, particles*]). */
    int sov_cleft = 0;
    if (vi < c->n - 1 && c->focus >= 0 && vi >= 2) {
        int focus_after = 0, valid_tail = 1;
        for (int k = vi + 1; k < c->n; k++) {
            int o = c->word[k];
            if (o == c->focus) { focus_after++; continue; }
            if (tag(e, o, LP_UPOS_SLOT_ADP) || tag(e, o, LP_UPOS_SLOT_AUX) ||
                tag(e, o, LP_UPOS_SLOT_PART) || tag(e, o, LP_UPOS_SLOT_SCONJ) ||
                (possible(e, o, LP_UPOS_SLOT_ADP) && !tag(e, o, LP_UPOS_SLOT_NOUN) &&
                 !tag(e, o, LP_UPOS_SLOT_PROPN) && !tag(e, o, LP_UPOS_SLOT_PRON) &&
                 !tag(e, o, LP_UPOS_SLOT_VERB))) continue;
            valid_tail = 0;
            break;
        }
        if (valid_tail && focus_after == 1) sov_cleft = 1;
    }
    if ((vi == c->n - 1 || sov_cleft) && (sov_cleft || vi != f.before) && vi >= 2) {
        int nom[FW_CHAIN], nnom = 0, adp_seen = 0;
        lp_id pm[FW_CHAIN];
        memset(pm, 0, sizeof pm);
        if (sov_cleft) {
            if (nnom >= f.n) return 0;
            nom[nnom++] = c->focus;
        }
        for (int k = 0; k < vi; k++) {
            int o = c->word[k];
            if (o != c->focus && (tag(e, o, LP_UPOS_SLOT_ADP) ||
                (possible(e, o, LP_UPOS_SLOT_ADP) && !tag(e, o, LP_UPOS_SLOT_NOUN) &&
                 !tag(e, o, LP_UPOS_SLOT_PROPN) && !tag(e, o, LP_UPOS_SLOT_PRON)))) {
                adp_seen++;
                if (nnom > (sov_cleft ? 1 : 0) && missing(pm[nnom - 1])) pm[nnom - 1] = e->words[o].id;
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
            for (int i = 0; i < nnom; i++) {
                f.args[i].occ = nom[i];
                f.args[i].post_marker = pm[i];
            }
            f.n = nnom;
            f.sov = 1;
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
                        if (!eq(x->a,example) || !lp_pf_slot_of(e,f.sense,x->rel)) continue;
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
        /* A case marker must occur in the annotated argument itself, or share
         * an attested firmware role_frame with the slot's thematic role (for
         * alternate prepositions like "on" vs "by" on Location, or an interrogative
         * pro-adverbial focus like "Where" absorbing the spatial marker). */
        int o=c->word[j];
        Argument *a=&f.args[i];
        if (!missing(a->marker_claim)) {
            if (j>vi && j+1<c->n && eq(a->first,e->words[o].id)) {
                a->marker_occ=o;
                o=c->word[++j];
            } else if (j>vi && j+1<c->n && tag(e,o,LP_UPOS_SLOT_ADP) &&
                       slot_accepts_word(e,a->arg->rel,e->words[o].id)) {
                const lp_tier0_record *adp=lp_highway_at(e->hw,e->upos->list,LP_UPOS_SLOT_ADP);
                lp_id adp_tag=adp ? pair_id(e->words[o].id,adp->id) : (lp_id){{0}};
                lp_id dep=triple_id(e->words[o].id,e->schema[FB_CASE],e->words[c->word[j+1]].id);
                if (!has_annotation(e,dep) && !missing(a->last))
                    dep=triple_id(e->words[o].id,e->schema[FB_CASE],a->last);
                if (!has_annotation(e,adp_tag) || !has_annotation(e,dep)) return 0;
                a->marker_claim=dep;
                a->marker_tag=adp_tag;
                a->marker_occ=o;
                o=c->word[++j];
            } else if (o==c->focus && tag(e,o,LP_UPOS_SLOT_ADV) &&
                       slot_accepts_word(e,a->arg->rel,e->words[o].id)) {
                a->marker_claim=(lp_id){{0}};
                a->marker_tag=(lp_id){{0}};
                a->marker_source=(lp_id){{0}};
                a->marker_occ=-1;
            } else return 0;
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

