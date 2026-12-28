#include "experiment.h"
#include <stdlib.h>
#include <stdio.h>

static void token(void *ctx, size_t offset, size_t length, const lp_ref *value){
    (void)length;
    StateInput *s=ctx;
    lp_push(&s->tokens,value->id);
    lp_push(&s->offsets,offset);
}


static void read_evidence(PGconn *pg, const lp_id *scope, int ns, StateInput *s,
                          LpObservation *o, size_t n, double min_trust){
    lp_idmap *claims=lp_idmap_sized(sizeof(size_t));
    for(size_t i=0;i<n;i++){
        bool fresh;
        size_t *idx=lp_idmap_get(claims,&s[i].claim,&fresh);
        if(fresh) *idx=i;
    }
    int count=0;
    Attested *rows=attested(pg,lp_idmap_keys(claims),(int)lp_idmap_count(claims),&count,NULL);
    for(int k=0;k<count;k++){
        const Attested *a=rows+k;
        if(!a->witness || !(a->trust>0) || !(a->trust>=min_trust) || !(a->games>0) ||
           !bsearch(&a->trunk,scope,(size_t)ns,sizeof *scope,lp_id_cmp)) continue;
        size_t *index=lp_idmap_lookup(claims,&a->claim);
        if(!index) continue;
        size_t i=*index;
        lp_push(&s[i].witnesses,a->trunk);
        o[i].evidence|=a->score==0?LP_NEGATIVE:a->score==a->games?LP_POSITIVE:LP_SCORED;
    }
    free(rows);
    for(size_t i=0;i<n;i++){
        size_t first=*(size_t *)lp_idmap_lookup(claims,&s[i].claim);
        if(first!=i){
            o[i].evidence=o[first].evidence;
            for(size_t k=0;k<s[first].witnesses.n;k++) lp_push(&s[i].witnesses,s[first].witnesses.v[k]);
        }
        if(s[i].witnesses.n>1) lp_sort(s[i].witnesses.v,s[i].witnesses.n,sizeof(lp_id),lp_id_cmp);
    }
    lp_idmap_free(claims);
}

/* Resolve the selected witnesses' state IDs before reading any state text.
 * A shared container or an inverted claim cannot establish the outcome. */
static Ids discover(PGconn *pg, const lp_id *scope, int ns, const lp_id triple[3]){
    int nh=0;
    Hold *rows=holds_both_scoped(pg,triple+2,1,triple+1,scope,ns,1,&nh);
    Ids ids={0};
    for(int i=0;i<nh;i++){
        lp_claim_parts p;
        if(rows[i].claim && lp_claim_decode(lp_path_of(rows[i].path,(size_t)rows[i].path_len),&p)
           && p.arity==3 && lp_id_eq(&p.rel,triple+1) && lp_id_eq(&p.obj,triple+2)){
            lp_id parts[]={p.subj,p.rel,p.obj}, exact;
            lp_id_compose(parts,3,&exact);
            if(lp_id_eq(&exact,&rows[i].entity)) lp_push(&ids,p.subj);
        }
    }
    holds_free(rows,nh);
    if(ids.n>1){
        lp_sort(ids.v,ids.n,sizeof(lp_id),lp_id_cmp);
        size_t keep=1;
        for(size_t i=1;i<ids.n;i++)
            if(!lp_id_eq(ids.v+i,ids.v+keep-1)) ids.v[keep++]=ids.v[i];
        ids.n=keep;
    }
    return ids;
}


static void clear_state(StateInput *s){
    free(s->bytes);
    lp_vec_free(&s->tokens);
    lp_vec_free(&s->offsets);
    lp_vec_free(&s->witnesses);
}

static void add_state(LpExperiment *x, StateInput s, unsigned outcome){
    lp_id claim[]={s.id,x->rel,x->obj};
    if(x->direct) s.claim=s.id;
    else lp_id_compose(claim,3,&s.claim);
    lp_push(&x->states,s);
    lp_push(&x->rows,((LpObservation){s.tokens.v,s.tokens.n,outcome}));
}

size_t lp_experiment_observe(LpExperiment *x, const char *src, size_t n, unsigned outcome){
    StateInput s={.len=n};
    if(!lp_text_id(x->tx,src,n,&s.id)) return SIZE_MAX;
    /* Re-observation updates a cell. Contradictory results are preserved. */
    if(outcome) for(size_t i=0;i<x->states.n;i++){
        if(!lp_id_eq(&x->states.v[i].id,&s.id)) continue;
        x->rows.v[i].evidence|=outcome;
        return i;
    }
    s.bytes=malloc(n+1);
    if(!s.bytes) return SIZE_MAX;
    memcpy(s.bytes,src,n);
    s.bytes[n]=0;
    lp_ref root=lp_text_segments(x->tx,s.bytes,n,token,&s);
    if(!s.tokens.n || !lp_id_eq(&root.id,&s.id)){clear_state(&s);return SIZE_MAX;}
    lp_push(&s.offsets,n);
    add_state(x,s,outcome);
    return x->states.n-1;
}

static bool read_path(LpExperiment *x, Reader *rd, const lp_id *id){
    StateInput s={.id=*id};
    const lp_realize_child *children=NULL;
    size_t n=0;
    if(!reader_cached_children(rd,id,&children,&n) || !n) return false;
    for(size_t j=0;j<n;j++)
        for(uint32_t k=0;k<children[j].run;k++) lp_push(&s.tokens,children[j].id);
    lp_id check;
    if(!s.tokens.n){clear_state(&s);return false;}
    lp_id_compose(s.tokens.v,s.tokens.n,&check);
    if(!lp_id_eq(&check,id)){clear_state(&s);return false;}
    add_state(x,s,LP_ABSENT);
    return true;
}

bool lp_experiment_load(LpExperiment *x, PGconn *pg, const lp_id *scope, int ns,
                        const lp_id *subjects, size_t count, char **files){
    if(ns<=0 || !scope || !pg || x->states.n) return false;
    Ids ids={0};
    if(!subjects && !files){
        if(x->direct) return false;
        lp_id triple[3]={{0},x->rel,x->obj};
        ids=discover(pg,scope,ns,triple);
        subjects=ids.v;
        count=ids.n;
    }
    Reader *rd=reader_new(pg);
    if(!files && count){
        if(x->paths) reader_prefetch_direct(rd,subjects,count);
        else reader_prefetch(rd,subjects,count,0);
    }
    bool ok=true;
    for(size_t i=0;i<count && ok;i++){
        if(x->paths){
            ok=!files && read_path(x,rd,subjects+i);
        }else{
            size_t len=0;
            const char *buf=files?(const char *)lp_map_file(files[i],0,&len):reader_full_text(rd,subjects+i,&len);
            size_t row=buf?lp_experiment_observe(x,buf,len,LP_ABSENT):SIZE_MAX;
            if(files && buf) lp_unmap_file(buf,len);
            else if(!files) free((void *)buf);
            ok=row!=SIZE_MAX && (files || lp_id_eq(&x->states.v[row].id,subjects+i));
        }
    }
    if(ok && count) read_evidence(pg,scope,ns,x->states.v,x->rows.v,count,x->min_trust);
    reader_free(rd);
    lp_vec_free(&ids);
    return ok;
}

typedef struct { const LpExperiment *x; LpProposal *p; } Splice;

static void append_span(void *ctx, size_t row, size_t first, size_t end){
    Splice *splice=ctx;
    const StateInput *s=splice->x->states.v+row;
    if(!splice->x->paths){
        size_t lo=s->offsets.v[first], hi=s->offsets.v[end];
        lp_buf_put(&splice->p->text,s->bytes+lo,hi-lo);
    }
    lp_buf_put(&splice->p->ids,s->tokens.v+first,(end-first)*sizeof(lp_id));
}

LpProposal lp_experiment_next(const LpExperiment *x, const LpContrast *r){
    LpProposal p={0};
    Splice splice={x,&p};
    if(!lp_contrast_propose(r,x->rows.v,x->rows.n,append_span,&splice) || !p.ids.n) return p;
    if(x->paths){
        lp_id_compose((const lp_id *)p.ids.b,p.ids.n/sizeof(lp_id),&p.id);
        p.valid=true;
    }else if(p.text.n && p.text.n<=INT32_MAX){
        /* Splicing can change token boundaries. Verify the entire path. */
        StateInput check={0};
        p.id=lp_text_segments(x->tx,p.text.b,p.text.n,token,&check).id;
        p.valid=check.tokens.n*sizeof(lp_id)==p.ids.n && !memcmp(check.tokens.v,p.ids.b,p.ids.n);
        clear_state(&check);
    }
    return p;
}

void lp_proposal_free(LpProposal *p){
    lp_buf_free(&p->text); lp_buf_free(&p->ids);
    *p=(LpProposal){0};
}

void lp_experiment_free(LpExperiment *x){
    for(size_t i=0;i<x->states.n;i++) clear_state(x->states.v+i);
    lp_vec_free(&x->states); lp_vec_free(&x->rows);
    lp_text_free(x->tx);
    *x=(LpExperiment){0};
}
