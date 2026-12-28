/* Experimental inference operates on the current observation as a whole.
 * A hypothesis may request a measurement. Only an actually admitted result
 * can pass selection, realization and witnessing as a supported answer. */
#include "program_internal.h"
#include "discovery.h"

static int allow(void *context){return require_probes(context,1);}

static void admit(State *st,LpExperiment *x,size_t row,FrameProjection *out){
    StateInput *s=x->states.v+row;
    lp_rating rating={0};
    uint8_t has=0;
    if(!require_probes(st,1)) return;
    standings_of_ids(st->pg,&s->claim,1,st->witness_scope,st->nwitness_scope,1,&rating,NULL,&has);
    if(!has || !(rating.rating>LP_GLICKO_RATING)){
        out->reason="abstained: affirmative standing missing in scope";
        return;
    }
    double confidence=lp_confidence(&rating,st->fw->k);
    if(!(confidence>0) || confidence<st->fw->confidence_floor){
        out->reason="abstained: insufficient standing for the proposed outcome";
        return;
    }
    if(!s->len || memchr(s->bytes,0,s->len)){
        out->reason="abstained: outcome requires a non-text renderer";
        return;
    }
    out->prior_answer=strdup((const char *)s->bytes);
    if(!out->prior_answer){st->path_error=1;return;}
    out->prior_length=s->len;
    out->proposal=(Prop){.kind=P_COMPUTED,.occ=-1,.agree=1,.conf=confidence,.id=s->id};
    if(x->paths && !lp_text_id(st->c,out->prior_answer,out->prior_length,&out->proposal.id)){
        st->path_error=1;return;
    }
    bit_union(st->pool,&out->proposal.by[CH_STRAND],&st->open);
    lp_push(&out->operation_claims,s->claim);
}

/* Ordinary requests retain their existing semantics unless the entire
 * prompt is an observed failed state under one unambiguous predicate.
 * The exact lookup uses the scoped endpoint index, never a corpus scan. */
static bool directed_goal(State *st,LpExperiment *x,const lp_id *scope,int ns,const lp_id *input){
    if(!require_probes(st,1)) return false;
    int n=0,hub[2]={0};
    Hold *h=holds_ends_scoped(st->pg,input,1,st->fw->fan,scope,ns,1,hub,&n);
    bool found=false;
    for(int i=0;i<n && !hub[0] && !hub[1];i++){
        lp_claim_parts p;
        if(!h[i].claim || !lp_claim_decode(lp_path_of(h[i].path,(size_t)h[i].path_len),&p) ||
           p.arity!=3 || !lp_id_eq(input,&p.subj)) continue;
        lp_id parts[]={p.subj,p.rel,p.obj},check;
        lp_id_compose(parts,3,&check);
        if(!lp_id_eq(&check,&h[i].entity) || !head_read(st->fw,parts,3)) continue;
        if(found && (!lp_id_eq(&x->rel,&p.rel) || !lp_id_eq(&x->obj,&p.obj))){found=false;break;}
        x->rel=p.rel;x->obj=p.obj;found=true;
    }
    holds_free(h,n);
    if(!found || !require_probes(st,1)) return false;
    lp_id parts[]={*input,x->rel,x->obj},claim;
    lp_id_compose(parts,3,&claim);
    int count=0;
    Attested *rows=attested(st->pg,&claim,1,&count,NULL);
    unsigned outcome=0;
    for(int i=0;i<count;i++) outcome|=lp_experiment_outcome(rows+i,scope,ns,x->min_trust);
    free(rows);
    return outcome==LP_NEGATIVE;
}

FrameProjection lp_program_discover(State *st,const LpForwardRequest *req){
    bool conditional=!st->fw->discover;
    FrameProjection out={.active=!conditional};
    LpExperiment x={.tx=lp_text_new(T0),.allow_probe=allow,.context=st};
    LpExperiment local={.tx=lp_text_new(T0)};
    x.paths=local.paths=st->fw->discover_paths;
    x.min_trust=req->min_trust;
    LpDiscovery d={.gap="missing_scope",.action="select_witnesses"};
    LpContrast r={0};
    int ns=st->nwitness_scope;
    lp_id *scope=NULL;
    size_t exact=SIZE_MAX,answer=SIZE_MAX;
    bool loaded=false;
    if(!req->witness_scoped || ns<=0){
        out.reason="abstained: discovery requires an eligible experiment scope";
        goto done;
    }
    scope=lp_alloc((size_t)ns*sizeof *scope);
    memcpy(scope,st->witness_scope,(size_t)ns*sizeof *scope);
    lp_sort(scope,(size_t)ns,sizeof *scope,lp_id_cmp);
    if(lp_experiment_observe(&local,(const char *)req->prompt_text,req->prompt_len,LP_ABSENT)==SIZE_MAX){
        out.reason="abstained: unsupported observation projection";
        d.gap="unresolved_projection"; d.action="resolve";
        goto done;
    }
    const lp_id *input=&local.states.v[0].id;
    if(conditional){
        if(!directed_goal(st,&x,scope,ns,input)) goto done;
    }else out.reason=lp_experiment_goal(&x,st->pg,st->fw,scope,ns,input);
    if(out.reason){
        d.gap="unresolved_goal"; d.action="identify_outcome";
        goto done;
    }
    if(!lp_experiment_load(&x,st->pg,scope,ns,NULL,0,NULL) || envelope_hit(st)){
        out.reason="abstained: incomplete evidence projection";
        d.gap="incomplete_read"; d.action="resolve";
        goto done;
    }
    loaded=true;
    for(size_t i=0;i<x.states.n;i++)
        if(x.rows.v[i].evidence && lp_id_eq(input,&x.states.v[i].id)) exact=i;
    if(conditional){
        if(exact==SIZE_MAX || x.rows.v[exact].evidence!=LP_NEGATIVE) goto done;
        out.active=1;
    }
    r=lp_contrast(x.rows.v,x.rows.n);
    if(r.conflicts || r.scored){
        d.gap=r.conflicts?"conflicting_outcomes":"non_binary_outcomes"; d.action="reconcile";
        out.reason="abstained: selected evidence does not establish a consistent binary outcome";
    }else if(exact!=SIZE_MAX && x.rows.v[exact].evidence==LP_POSITIVE){
        d.gap="none"; d.action="retain"; answer=exact;
    }else{
        d=lp_discover(&x,&local);
        if(d.candidate.valid){
            for(size_t i=0;i<x.states.n;i++)
                if(x.rows.v[i].evidence==LP_POSITIVE && lp_id_eq(&x.states.v[i].id,&d.candidate.id)){
                    answer=i;
                    d.action="select_verified"; d.gap="none"; break;
                }
        }else if(exact!=SIZE_MAX && r.missing){
            d.candidate=lp_experiment_next(&x,&r);
            d.gap=r.wins?"missing_control":"missing_combination";
            d.action="measure";
            d.alternatives=d.candidate.valid;
        }
        if(answer==SIZE_MAX) out.reason=d.candidate.valid?
            "abstained: proposed experiment requires a measurement":
            "abstained: no supported intervention for this observation";
    }
    if(d.tied && (conditional || st->fw->tie==FW_TIE_ASK)){
        answer=SIZE_MAX; d.action="discriminate"; d.gap="ambiguous_intervention";
        out.reason="abstained: equally supported alternatives require a distinguishing constraint";
    }
    if(answer!=SIZE_MAX){
        admit(st,&x,answer,&out);
        if(out.reason){d.gap="insufficient_support";d.action="seek_evidence";}
    }
done:
    if(out.active && req->receipt_out && !envelope_hit(st)){
        lp_buf b={0};
        lp_buf_cstr(&b,"{\"event\":\"discovery\",\"plan\":");
        lp_discovery_json(&b,&d,x.paths);
        if(loaded){
            char rel[33],obj[33];
            lp_id_hex(&x.rel,rel);lp_id_hex(&x.obj,obj);
            lp_buf_fmt(&b,",\"relation_id\":\"%s\",\"object_id\":\"%s\",\"observed_input\":%s,\"contrast\":",
                       rel,obj,exact==SIZE_MAX?"false":"true");
            lp_experiment_json(&b,&x,&r,NULL,NULL);
        }
        lp_buf_cstr(&b,"}\n");
        if(fwrite(b.b,1,b.n,req->receipt_out)!=b.n) st->path_error=1;
        lp_buf_free(&b);
    }
    lp_free(scope);
    lp_contrast_free(&r);
    lp_discovery_free(&d);
    lp_experiment_free(&local);
    lp_experiment_free(&x);
    return out;
}
