/* Infer the requested measurement from a selected cohort. Only claim
 * occurrences nominate predicates. Confirm actual testimony separately. */
#include "program_internal.h"
#include "discovery.h"

typedef struct { lp_id fields[3]; unsigned outcomes; } Triple;
typedef struct { lp_id rel,obj; bool exact,disputed; unsigned outcomes; } Goal;

static bool collect(Reader *rd,const lp_id *scope,int ns,lp_idmap *claims){
    lp_idmap *seen=lp_idmap_new();
    Ids wave={0};
    for(int i=0;i<ns;i++) lp_push(&wave,scope[i]);
    bool ok=true;
    while(wave.n && ok){
        reader_prefetch_direct(rd,wave.v,wave.n);
        Ids next={0};
        for(size_t i=0;i<wave.n;i++){
            const lp_realize_child *v=NULL;
            size_t n=0;
            if(!reader_cached_children(rd,wave.v+i,&v,&n)){ok=false;break;}
            for(size_t j=0;j<n;j++){
                if(v[j].said==LP_SAID_CLAIM){
                    lp_idmap_put(claims,&v[j].id,NULL);
                    continue;
                }
                if(v[j].said && v[j].said!=LP_SAID_RECORD && v[j].said!=LP_SAID_HOLDS) continue;
                bool fresh;
                lp_idmap_put(seen,&v[j].id,&fresh);
                if(fresh) lp_push(&next,v[j].id);
            }
        }
        lp_vec_free(&wave);
        wave=next;
    }
    lp_vec_free(&wave);
    lp_idmap_free(seen);
    return ok;
}

const char *lp_experiment_goal(LpExperiment *x,PGconn *pg,const Firmware *fw,
                               const lp_id *scope,int ns,const lp_id *target){
    if(fw->contrast_relation[0]){
        const char *rel=fw->contrast_relation,*obj=fw->contrast_object;
        if(!lp_text_id(x->tx,rel,strlen(rel),&x->rel) || !lp_text_id(x->tx,obj,strlen(obj),&x->obj))
            return "abstained: outcome identity unresolved";
        lp_id parts[]={*target,x->rel,x->obj};
        return head_read(fw,parts,3)?NULL:"refused: outcome blocked by firmware";
    }
    if(!pg || !scope || ns<=0) return "abstained: experiment scope missing";
    Reader *rd=reader_new(pg);
    if(x->allow_probe) reader_probe_guard(rd,x->allow_probe,x->context);
    lp_idmap *claims=lp_idmap_sized(sizeof(Triple)), *goals=lp_idmap_sized(sizeof(Goal));
    const char *reason="abstained: incomplete measurement scope";
    if(!collect(rd,scope,ns,claims)) goto done;
    size_t n=lp_idmap_count(claims);
    if(n>INT_MAX) goto done;
    reader_prefetch_direct(rd,lp_idmap_keys(claims),n);
    for(size_t i=0;i<n;i++){
        Triple *t=lp_idmap_at(claims,i);
        *t=(Triple){0};
        const lp_realize_child *v=NULL;
        size_t nv=0,k=0;
        if(!reader_cached_children(rd,lp_idmap_key(claims,i),&v,&nv)) goto done;
        for(size_t j=0;j<nv && k<=3;j++){
            if(v[j].run>3-k){k=4;break;}
            for(uint32_t b=0;b<v[j].run;b++) t->fields[k++]=v[j].id;
        }
        if(k!=3) *t=(Triple){0};
    }
    int nr=0;
    if(x->allow_probe && !x->allow_probe(x->context)) goto done;
    Attested *rows=attested(pg,lp_idmap_keys(claims),(int)n,&nr,NULL);
    bool exact=false;
    for(int i=0;i<nr;i++){
        Attested *a=rows+i;
        unsigned outcome=lp_experiment_outcome(a,scope,ns,x->min_trust);
        if(!outcome) continue;
        Triple *t=lp_idmap_lookup(claims,&a->claim);
        if(!t || !head_read(fw,t->fields,3)) continue;
        lp_id check,key;
        lp_id_compose(t->fields,3,&check);
        if(!lp_id_eq(&check,&a->claim)) continue;
        lp_id_compose(t->fields+1,2,&key);
        bool fresh;
        Goal *g=lp_idmap_get(goals,&key,&fresh);
        if(fresh) *g=(Goal){.rel=t->fields[1],.obj=t->fields[2]};
        t->outcomes|=outcome;
        g->outcomes|=t->outcomes;
        if(t->outcomes!=LP_NEGATIVE && t->outcomes!=LP_POSITIVE) g->disputed=true;
        if(lp_id_eq(target,t->fields)) g->exact=exact=true;
    }
    free(rows);
    /* An exact subject anchors its own question, even if disputed. For
     * transfer require a consistent outcome with actual variation across
     * states. A part shared by wins and losses is no such discriminator. */
    reason="abstained: no eligible measured outcome";
    for(size_t i=0;i<lp_idmap_count(goals);i++){
        Goal *g=lp_idmap_at(goals,i);
        if(exact && !g->exact) continue;
        if(!exact && lp_idmap_count(goals)>1 && (g->disputed ||
           g->outcomes!=(LP_NEGATIVE|LP_POSITIVE))) continue;
        if(!reason){reason="abstained: multiple eligible outcomes require a measurement goal";break;}
        x->rel=g->rel;x->obj=g->obj;
        reason=NULL;
    }
done:
    reader_free(rd);
    lp_idmap_free(claims);lp_idmap_free(goals);
    return reason;
}
