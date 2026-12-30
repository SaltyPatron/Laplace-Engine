/* Firmware-directed lexical neighborhoods for ordered trajectory evidence. */
#include "program_endpoints.h"
#include <limits.h>
#include <math.h>

typedef struct {
    int occ;
    int64_t role,upos;
    size_t projected;
    lp_idmap *senses,*out;
} Anchor;

typedef struct {
    State *st;
    const lp_highway *hw;
    Anchor *anchors;
    int n;
    double keep;
    const lp_idmap *observed,*visible;
} Neighborhood;

static void nbr_put_max(lp_idmap *m,const lp_id *id,double w){
    if (!(w>0.0)) return;
    double *slot=lp_idmap_get(m,id,NULL);
    if (w>*slot) *slot=w;
}

static int key_count(State *st,const lp_idmap *m){
    size_t n=lp_idmap_count(m);
    if (n>INT_MAX) { st->path_error=1; return 0; }
    return (int)n;
}

static void origin(State *st,lp_idmap *map,const lp_id *key,int a){
    bit_set(st->pool,lp_idmap_get(map,key,NULL),a);
}

/* Keep occurrences distinct through both joins, including repeated spellings
 * and shared tuples. A key occurs once on the wire per wave. */
static void resolve_missing(Neighborhood *g){
    State *st=g->st;
    if (lp_id_eq(&st->lexical.sense,&(lp_id){{0}})) return;
    lp_idmap *keys=lp_idmap_sized(sizeof(Bits));
    for (int a=0;a<g->n;a++) {
        Anchor *x=g->anchors+a;
        if (lp_idmap_count(x->senses)) continue;
        origin(st,keys,st->occ+x->occ,a);
        if (st->has_occ_lower[x->occ]) origin(st,keys,st->occ_lower+x->occ,a);
    }
    int nk=key_count(st,keys);
    if (!nk) { lp_idmap_free(keys); return; }
    EndpointRows rows=read_filtered_endpoints(st,lp_idmap_keys(keys),nk,&st->lexical.sense,1);
    lp_idmap *tuples=lp_idmap_sized(sizeof(Bits));
    for (int r=0;r<rows.n;r++) {
        const Hold *h=rows.rows+r;
        if (!h->stood || !(h->r.rating>LP_GLICKO_RATING) || !h->claim || !h->path || h->path_len<=0) continue;
        lp_path p=lp_path_of(h->path,(size_t)h->path_len);
        if (p.n!=3) continue;
        lp_id id=lp_path_id(p,2);
        bit_union(st->pool,lp_idmap_get(tuples,&id,NULL),lp_idmap_at(keys,h->src));
    }
    release_endpoint_rows(&rows);
    lp_idmap_free(keys);
    size_t nt=lp_idmap_count(tuples);
    if (nt && !envelope_hit(st)) {
        uint64_t start=reader_trips(st->rd);
        reader_prefetch_direct(st->rd,lp_idmap_keys(tuples),nt);
        uint64_t trips=reader_trips(st->rd)-start;
        st->trips+=trips; st->work.db_probes+=trips;
        lp_id *parts=lp_alloc((size_t)st->lexical.np*sizeof *parts);
        for (size_t i=0;i<nt;i++) {
            if (reader_parts(st->rd,lp_idmap_key(tuples,i),parts,st->lexical.np)!=(size_t)st->lexical.np) continue;
            int y=0;
            while (y<st->nlang && !lp_id_eq(parts+st->lexical.lang,st->lang+y)) y++;
            const lp_id *cid=parts+st->lexical.concept;
            if (y==st->nlang || !lp_highway_contains(g->hw,cid)) continue;
            const Bits *sources=lp_idmap_at(tuples,i);
            for (int a=0;a<g->n;a++) if (bit_test(sources,a))
                nbr_put_max(g->anchors[a].senses,cid,g->keep);
        }
        lp_free(parts);
    }
    lp_idmap_free(tuples);
}

static lp_idmap *base_wave(Neighborhood *g,const Field *fd){
    State *st=g->st;
    Bits mask={0};
    for (int a=0;a<g->n;a++) bit_set(st->pool,&mask,g->anchors[a].occ);
    for (int z=0;z<fd->n;z++) {
        const Cell *x=fd->c+z;
        if (!(x->lexical_conf>0.0) || !bit_count_and(&x->lexical_support,&mask)) continue;
        const lp_id *id=lp_id_eq(&x->lexical_concept,&(lp_id){{0}}) ? &x->id : &x->lexical_concept;
        if (!lp_highway_contains(g->hw,id)) continue;
        for (int a=0;a<g->n;a++) if (bit_test(&x->lexical_support,g->anchors[a].occ))
            nbr_put_max(g->anchors[a].senses,id,g->keep);
    }
    resolve_missing(g);
    lp_idmap *keys=lp_idmap_sized(sizeof(Bits)),*wave=lp_idmap_sized(sizeof(Bits));
    for (int a=0;a<g->n;a++) {
        lp_idmap *m=g->anchors[a].senses;
        for (size_t i=0;i<lp_idmap_count(m);i++) origin(st,keys,lp_idmap_key(m,i),a);
    }
    size_t n=lp_idmap_count(keys);
    if (n && !envelope_hit(st)) {
        lp_mask *masks=lp_zalloc(n*sizeof *masks);
        LpPostingStats *stats=lp_zalloc(n*sizeof *stats);
        lp_program_posting_stats(st,lp_idmap_keys(keys),n,masks,NULL,stats);
        const lp_bank *bank=lp_highway_bank(g->hw,"upos");
        lp_mask field=bank ? lp_mask_field(bank) : 0;
        for (size_t i=0;i<n;i++) if (stats[i].df>0) {
            const lp_id *id=lp_idmap_key(keys,i);
            const Bits *sources=lp_idmap_at(keys,i);
            for (int a=0;a<g->n;a++) if (bit_test(sources,a)) {
                Anchor *x=g->anchors+a;
                if (x->upos>=0 && (masks[i]&field) && !lp_mask_has(masks[i],bank,(uint32_t)x->upos))
                    *(double *)lp_idmap_lookup(x->senses,id)=0.0;
                else origin(st,wave,id,a);
            }
        }
        lp_free(stats); lp_free(masks);
    }
    lp_idmap_free(keys);
    return wave;
}

typedef struct { Bits sources,allowed; double info; } Form;

/* A word's competing readings are independent of which anchors nominated it.
 * Elect once in firmware order, then intersect with each originating role. */
static void qualify_forms(Neighborhood *g,lp_idmap *words){
    State *st=g->st;
    const Firmware *fw=st->fw;
    const lp_bank *bank=lp_role_bank(g->hw,fw);
    size_t n=lp_idmap_count(words);
    if (!n) return;
    lp_mask *masks=lp_zalloc(n*sizeof *masks);
    lp_program_posting_stats(st,lp_idmap_keys(words),n,masks,NULL,NULL);
    int nr=bank ? fw->nrole : 0;
    int64_t *slots=nr ? lp_alloc((size_t)nr*sizeof *slots) : NULL;
    for (int r=0;r<nr;r++) slots[r]=lp_highway_slot(g->hw,bank->list,fw->id.role+r);
    Ids claims={0};
    lp_vec(int) roles={0};
    size_t *ends=lp_zalloc((n+1)*sizeof *ends);
    for (size_t i=0;i<n;i++) {
        Form *f=lp_idmap_at(words,i);
        ends[i+1]=claims.n;
        int64_t first=-1;
        bool multiple=false,elect=false;
        for (int r=0;r<nr;r++) if (slots[r]>=0 && lp_mask_has(masks[i],bank,(uint32_t)slots[r])) {
            if (first<0) first=slots[r];
            else if (first!=slots[r]) multiple=true;
        }
        for (int a=0;a<g->n;a++) if (bit_test(&f->sources,a)) {
            int64_t tag=g->anchors[a].role;
            if (tag<0 || first<0 || (!multiple && first==tag))
                bit_set(st->pool,&f->allowed,a);
            else if (lp_mask_has(masks[i],bank,(uint32_t)tag)) elect=true;
        }
        if (!elect) continue;
        for (int r=0;r<nr;r++) {
            if (slots[r]<0 || !lp_mask_has(masks[i],bank,(uint32_t)slots[r])) continue;
            lp_id pair[]={*lp_idmap_key(words,i),fw->id.role[r]},claim;
            lp_id_compose(pair,2,&claim);
            lp_push(&claims,claim); lp_push(&roles,r);
        }
        ends[i+1]=claims.n;
    }
    if (claims.n>INT_MAX) st->path_error=1;
    else if (claims.n && require_probes(st,1+(claims.n-1)/DB_ID_WINDOW)) {
        lp_rating *ratings=lp_alloc(claims.n*sizeof *ratings);
        uint8_t *has=lp_alloc(claims.n);
        standings_ids_of(st->pg,claims.v,(int)claims.n,ratings,NULL,has);
        size_t trips=1+(claims.n-1)/DB_ID_WINDOW;
        st->trips+=trips; st->work.db_probes+=trips;
        for (size_t i=0;i<n;i++) if (ends[i+1]>ends[i]) {
            lp_id winner={{0}},proof={{0}};
            double best=0.0,lower=0.0;
            for (size_t j=ends[i];j<ends[i+1];j++) if (has[j]) {
                st->work.rows_scanned++;
                lp_program_role_vote(fw,roles.v[j],claims.v[j],ratings+j,
                                     &winner,&proof,&best,&lower,NULL,NULL);
            }
            Form *f=lp_idmap_at(words,i);
            for (int a=0;a<g->n;a++) if (bit_test(&f->sources,a) &&
                lp_id_eq(&winner,st->role_read+g->anchors[a].occ)) bit_set(st->pool,&f->allowed,a);
        }
        lp_free(has); lp_free(ratings);
    }
    lp_free(ends); lp_vec_free(&roles); lp_vec_free(&claims); lp_free(slots);
    lp_free(masks);
    Ids accepted={0};
    for (size_t i=0;i<n;i++) {
        Form *f=lp_idmap_at(words,i);
        if (bit_any(&f->allowed)) lp_push(&accepted,*lp_idmap_key(words,i));
    }
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] dag_forms visible=%zu counts=%zu\n",n,accepted.n);
    if (accepted.n) {
        LpPostingStats *stats=lp_zalloc(accepted.n*sizeof *stats);
        lp_program_posting_stats(st,accepted.v,accepted.n,NULL,NULL,stats);
        for (size_t i=0;i<accepted.n;i++) {
            Form *f=lp_idmap_lookup(words,accepted.v+i);
            if (stats[i].df<=0 || stats[i].total<=0) f->allowed=(Bits){0};
            else f->info=lp_clamp01(stats[i].info_bits/log2((double)stats[i].total+1.0));
        }
        lp_free(stats);
    }
    lp_vec_free(&accepted);
}

/* Project only new senses, joining against the complete set of paths to be
 * scored. Only pivot observations can authorize another downward hop. */
static void project_forms(Neighborhood *g,lp_idmap *next,const Bits *continuing){
    State *st=g->st;
    if (envelope_hit(st)) return;
    lp_idmap *keys=lp_idmap_sized(sizeof(Bits));
    for (int a=0;a<g->n;a++) {
        Anchor *x=g->anchors+a;
        size_t end=lp_idmap_count(x->senses);
        for (;x->projected<end;x->projected++) if (*(double *)lp_idmap_at(x->senses,x->projected)>0.0)
            origin(st,keys,lp_idmap_key(x->senses,x->projected),a);
    }
    int nk=key_count(st,keys);
    if (!nk) { lp_idmap_free(keys); return; }
    LexicalRows rows=read_lexical_rows_langs(st,lp_idmap_keys(keys),nk,st->lang,st->nlang);
    lp_idmap *words=lp_idmap_sized(sizeof(Form));
    for (int i=0;i<rows.n;i++) {
        const LexicalRow *r=rows.rows+i;
        if ((lp_idmap_find(g->visible,&r->word)<0 && lp_idmap_find(g->observed,&r->word)<0) ||
            !lp_is_uax29_word_atom_id(&r->word)) continue;
        Form *f=lp_idmap_get(words,&r->word,NULL);
        bit_union(st->pool,&f->sources,lp_idmap_at(keys,r->src));
    }
    qualify_forms(g,words);
    for (int i=0;i<rows.n;i++) {
        const LexicalRow *r=rows.rows+i;
        const Form *f=lp_idmap_lookup(words,&r->word);
        if (!f || !bit_any(&f->allowed)) continue;
        const lp_id *id=lp_idmap_key(keys,r->src);
        Bits sources=*(Bits *)lp_idmap_at(keys,r->src);
        bit_intersect(st->pool,&sources,&f->allowed);
        for (int a=0;a<g->n;a++) if (bit_test(&sources,a)) {
            Anchor *x=g->anchors+a;
            const double *w=lp_idmap_lookup(x->senses,id);
            nbr_put_max(x->out,&r->word,*w*f->info);
        }
        if (next && lp_idmap_find(g->observed,&r->word)>=0) {
            bit_intersect(st->pool,&sources,continuing);
            if (bit_any(&sources)) bit_union(st->pool,lp_idmap_get(next,id,NULL),&sources);
        }
    }
    lp_idmap_free(words); lp_free(rows.rows); lp_idmap_free(keys);
}

static void expand(Neighborhood *g,const Field *fd){
    State *st=g->st;
    const Firmware *fw=st->fw;
    enum { GENERALIZE=1, SPECIALIZE=2 };
    lp_idmap *rels=lp_idmap_sized(sizeof(unsigned));
    for (int i=0;i<fw->ngeneralize_relation;i++)
        *(unsigned *)lp_idmap_get(rels,fw->id.generalize+i,NULL)|=GENERALIZE;
    for (int i=0;i<fw->nspecialize_relation;i++)
        *(unsigned *)lp_idmap_get(rels,fw->id.specialize+i,NULL)|=SPECIALIZE;
    int nr=key_count(st,rels);
    lp_idmap *wave=base_wave(g,fd);
    int depth=fw->rounds<fw->hops ? fw->rounds : fw->hops;
    for (int hop=1;hop<=depth && nr && lp_idmap_count(wave) && !envelope_hit(st);hop++) {
        const lp_id *ids=lp_idmap_keys(wave);
        EndpointRows edges=read_filtered_endpoints(st,ids,key_count(st,wave),lp_idmap_keys(rels),nr);
        lp_idmap *next=lp_idmap_sized(sizeof(Bits));
        Bits continuing={0};
        for (size_t i=0;i<lp_idmap_count(wave);i++) bit_union(st->pool,&continuing,lp_idmap_at(wave,i));
        for (int i=0;i<edges.n;i++) {
            const Hold *h=edges.rows+i;
            if (!h->stood || !(h->r.rating>LP_GLICKO_RATING)) continue;
            lp_path path=lp_path_of(h->path,(size_t)h->path_len);
            if (path.n!=3 || lp_path_len(path)!=3) continue;
            lp_id src=ids[h->src],left=lp_path_id(path,0),rel=lp_path_id(path,1),right=lp_path_id(path,2);
            const unsigned *dir=lp_idmap_lookup(rels,&rel);
            bool forward=lp_id_eq(&src,&left);
            if (!dir || (!forward && !lp_id_eq(&src,&right))) continue;
            lp_id other=forward ? right : left;
            bool up=hop==1 && (*dir&(forward ? GENERALIZE : SPECIALIZE));
            bool down=(*dir&(forward ? SPECIALIZE : GENERALIZE))!=0;
            if ((!down && !up) || !lp_highway_contains(g->hw,&other)) continue;
            const Bits *sources=lp_idmap_at(wave,h->src);
            for (int a=0;a<g->n;a++) if (bit_test(sources,a)) {
                lp_idmap *m=g->anchors[a].senses;
                const double *w=lp_idmap_lookup(m,&src);
                if (!w || !(*w>0.0)) continue;
                if (up) origin(st,next,&other,a);
                nbr_put_max(m,&other,*w*g->keep);
            }
        }
        release_endpoint_rows(&edges);
        lp_idmap_free(wave);
        wave=next;
        if (hop>1) project_forms(g,hop<depth ? wave : NULL,&continuing);
    }
    project_forms(g,NULL,NULL);
    lp_idmap_free(wave); lp_idmap_free(rels);
}

int lp_program_relation_words(State *st,const Field *fd,const lp_highway *hw,
                              const int *ancs,const uint8_t *named,int count,int begin,int end,
                              const lp_idmap *observed,const lp_idmap *visible,lp_idmap **out){
    Neighborhood g={.st=st,.hw=hw,.observed=observed,.visible=visible,.keep=lp_clamp01(1.0-st->fw->lambda)};
    g.anchors=lp_zalloc((size_t)count*sizeof *g.anchors);
    const lp_bank *role=hw ? lp_role_bank(hw,st->fw) : NULL;
    const lp_bank *upos=hw ? lp_highway_bank(hw,"upos") : NULL;
    int n=0;
    for (int k=0;k<count;k++) {
        int occ=ancs[k];
        if (occ>=begin && occ<end) continue;
        lp_idmap *m=out[n++]=lp_idmap_sized(sizeof(double));
        nbr_put_max(m,st->occ+occ,1.0);
        if (st->has_occ_lower[occ]) nbr_put_max(m,st->occ_lower+occ,0.98);
        if (named[k] || !hw || !st->nlang || !st->lexical.np) continue;
        const lp_id *tag=st->role_read+occ;
        bool tagged=!lp_id_eq(tag,&(lp_id){{0}});
        g.anchors[g.n++]=(Anchor){.occ=occ,.out=m,.senses=lp_idmap_sized(sizeof(double)),
            .role=tagged && role ? lp_highway_slot(hw,role->list,tag) : -1,
            .upos=tagged && upos ? lp_highway_slot(hw,upos->list,tag) : -1};
    }
    if (g.n && !envelope_hit(st)) expand(&g,fd);
    for (int a=0;a<g.n;a++) lp_idmap_free(g.anchors[a].senses);
    lp_free(g.anchors);
    return n;
}
