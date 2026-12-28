#include "discovery.h"
#include <stdio.h>

static void json_id(lp_buf *out, const lp_id *id){
    char hex[33];
    lp_id_hex(id,hex);
    lp_json_str(out,hex,32);
}

static void json_index(lp_buf *out, size_t i){
    if(i==SIZE_MAX) lp_buf_cstr(out,"null");
    else lp_buf_fmt(out,"%zu",i);
}


void lp_json_path(lp_buf *out, const lp_id *ids, size_t n){
    lp_buf_byte(out,'[');
    for(size_t i=0;i<n;i++){
        if(i) lp_buf_byte(out,',');
        json_id(out,ids+i);
    }
    lp_buf_byte(out,']');
}

void lp_json_proposal(lp_buf *out,const LpProposal *p,bool paths,bool measured){
    if(!p->valid){lp_buf_cstr(out,"{\"status\":\"unrealizable_sequence\"}");return;}
    lp_buf_fmt(out,"{\"status\":\"%s\",\"id\":",measured?"measured":"unobserved");
    json_id(out,&p->id);
    if(paths){
        lp_buf_cstr(out,",\"children\":");
        lp_json_path(out,(const lp_id *)p->ids.b,p->ids.n/sizeof(lp_id));
    }else{
        lp_buf_cstr(out,",\"text\":");
        lp_json_str(out,(const char *)p->text.b,p->text.n);
    }
    lp_buf_byte(out,'}');
}

static void json_proposal(lp_buf *out, const LpExperiment *x, const LpContrast *r){
    if(!r->missing || !r->observed){lp_buf_cstr(out,"null");return;}
    LpProposal p=lp_experiment_next(x,r);
    lp_json_proposal(out,&p,x->paths,false);
    lp_proposal_free(&p);
}

static void json_reasons(lp_buf *out,const LpExperiment *x,const LpContrast *r){
    if(!r->complete || !r->n){lp_buf_cstr(out,"null");return;}
    size_t *controls=lp_alloc(r->n*sizeof *controls);
    lp_buf_byte(out,'[');
    for(size_t i=0;i<x->rows.n;i++){
        if(i) lp_buf_byte(out,',');
        if(!lp_contrast_reason(r,x->rows.v,x->rows.n,i,controls)){lp_buf_cstr(out,"null");continue;}
        lp_buf_byte(out,'[');
        bool any=false;
        for(size_t j=0;j<r->n;j++){
            if(controls[j]==SIZE_MAX) continue;
            lp_buf_fmt(out,"%s{\"factor\":%zu,\"level\":%zu,\"control\":%zu}",any?",":"",
                       j,r->factors[j].rows[i].value,controls[j]);
            any=true;
        }
        lp_buf_byte(out,']');
    }
    lp_buf_byte(out,']');
    lp_free(controls);
}

void lp_experiment_json(lp_buf *out, const LpExperiment *x, const LpContrast *r,
                        const char *relation, const char *object){
    const StateInput *s=x->states.v;
    const LpObservation *o=x->rows.v;
    size_t n=x->rows.n;
    lp_buf b={0};
    const char *status=!r->observed?"no_evidence":r->conflicts?"conflict":r->scored?"non_binary":!r->complete?"incomplete":
                       !r->wins?"no_positive":!r->n?"no_variation":"identified";
    bool resolved=r->complete && r->wins && r->n;
    lp_buf_fmt(&b,"{\"status\":\"%s\",\"scope\":\"observed_levels\",\"relation\":",status);
    if(relation) lp_json_cstr(&b,relation); else lp_buf_cstr(&b,"null");
    lp_buf_cstr(&b,",\"object\":"); if(object) lp_json_cstr(&b,object); else lp_buf_cstr(&b,"null");
    lp_buf_fmt(&b,",\"projection\":\"%s\"",x->paths?"children":"text");
    lp_buf_fmt(&b,",\"observed\":%zu,\"positive\":%zu,\"conflicts\":%zu,\"combinations\":",
               r->observed,r->wins,r->conflicts);
    if(r->overflow) lp_buf_cstr(&b,"null");
    else lp_buf_fmt(&b,"%zu",r->combinations);
    lp_buf_fmt(&b,",\"scored\":%zu",r->scored);
    lp_buf_fmt(&b,",\"overflow\":%s,\"reference_success\":",r->overflow?"true":"false");
    json_index(&b,resolved?r->success:SIZE_MAX);
    lp_buf_cstr(&b,",\"states\":[");
    const char *names[]={"missing","negative","positive","conflict","scored","scored","scored","conflict"};
    for(size_t i=0;i<n;i++){
        if(i) lp_buf_byte(&b,',');
        lp_buf_cstr(&b,"{\"id\":"); json_id(&b,&s[i].id);
        lp_buf_cstr(&b,",\"claim\":"); json_id(&b,&s[i].claim);
        if(x->paths && o[i].evidence){
            lp_buf_cstr(&b,",\"children\":");
            lp_json_path(&b,s[i].tokens.v,s[i].tokens.n);
        }
        lp_buf_fmt(&b,",\"outcome\":\"%s\",\"witnesses\":[",names[o[i].evidence]);
        for(size_t k=0;k<s[i].witnesses.n;k++){
            if(k) lp_buf_byte(&b,',');
            json_id(&b,&s[i].witnesses.v[k]);
        }
        lp_buf_cstr(&b,"]}");
    }
    lp_buf_cstr(&b,"],\"factors\":[");
    for(size_t j=0;j<r->n;j++){
        const LpFactor *f=r->factors+j;
        if(j) lp_buf_byte(&b,',');
        lp_buf_fmt(&b,"{\"levels\":%zu,\"variants\":[",f->levels);
        for(size_t i=0;i<n;i++){
            LpVariant v=f->rows[i];
            if(i) lp_buf_byte(&b,',');
            if(x->paths){
                lp_buf_fmt(&b,"{\"level\":%zu,\"begin\":%zu,\"end\":%zu,\"children\":",v.value,v.first,v.end);
                lp_json_path(&b,s[i].tokens.v+v.first,v.end-v.first);
                lp_buf_byte(&b,'}');
                continue;
            }
            size_t lo=s[i].offsets.v[v.first], hi=s[i].offsets.v[v.end];
            lp_buf_fmt(&b,"{\"level\":%zu,\"begin\":%zu,\"end\":%zu,\"text\":",v.value,lo,hi);
            lp_json_str(&b,(const char *)s[i].bytes+lo,hi-lo);
            lp_buf_byte(&b,'}');
        }
        lp_buf_cstr(&b,"],\"support_by_level\":[");
        for(size_t k=0;k<f->levels;k++){
            const LpLevelSupport *v=f->support+k;
            lp_buf_fmt(&b,"%s{\"positive\":%zu,\"negative\":%zu,\"conflict\":%zu,\"scored\":%zu}",
                       k?",":"",v->positive,v->negative,v->conflict,v->scored);
        }
        lp_buf_cstr(&b,"],\"selected_level\":");
        json_index(&b,resolved?f->rows[r->success].value:SIZE_MAX);
        lp_buf_fmt(&b,",\"necessary\":%s,\"sufficient\":%s,\"negative_control\":",
                   !resolved?"null":f->alternative==SIZE_MAX?"true":"false",
                   !resolved?"null":f->sufficient?"true":"false");
        json_index(&b,f->control);
        lp_buf_cstr(&b,",\"counterexample\":"); json_index(&b,f->alternative);
        lp_buf_byte(&b,'}');
    }
    lp_buf_cstr(&b,"],\"necessary_count\":"); json_index(&b,resolved?r->required:SIZE_MAX);
    lp_buf_fmt(&b,",\"necessary_values_jointly_sufficient\":%s,\"next_unobserved_levels\":",
               !resolved || !r->required?"null":r->jointly_sufficient?"true":"false");
    if(r->missing){
        lp_buf_byte(&b,'[');
        for(size_t j=0;j<r->n;j++) lp_buf_fmt(&b,"%s%zu",j?",":"",r->missing[j]);
        lp_buf_byte(&b,']');
    }else lp_buf_cstr(&b,"null");
    lp_buf_cstr(&b,",\"next_candidate\":");
    json_proposal(&b,x,r);
    lp_buf_cstr(&b,",\"minimal_conditions_by_state\":");
    json_reasons(&b,x,r);
    lp_buf_byte(&b,'}');
    lp_buf_put(out,b.b,b.n);
    lp_buf_free(&b);
}
