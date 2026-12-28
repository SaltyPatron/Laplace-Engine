/* Native feedback. Separate where a hypothesis came from, what a verifier
 * measured and what the admissible observations together establish. */
#include "ooda_experiment.h"
#include "discovery.h"
#include "db/pg_contract.h"
#include <stdlib.h>
#include <string.h>

/* A named series is local to the actor, target, language, verifier and
 * asserted outcome. Do not publish the command or credentials as text. */
static bool protocol_key(LpOodaExperiment *e, const LpOodaRequest *req, const char *lang,
                         const char *name, lp_id *record){
    const char *parts[]={req->session,req->user,req->code_path,lang,req->verify_cmd};
    const char *observation[]={req->session,req->user,lang,req->verify_cmd};
    const char *const *fields=req->code_path?parts:observation;
    size_t count=req->code_path?sizeof parts/sizeof *parts:sizeof observation/sizeof *observation;
    lp_id ids[sizeof parts/sizeof *parts+2], digest, pair[2];
    size_t n=0;
    for(size_t i=0;i<count;i++){
        if(!fields[i] || !*fields[i] || !lp_text_id(e->x.tx,fields[i],strlen(fields[i]),ids+n)) return false;
        n++;
    }
    ids[n++]=e->x.rel;
    ids[n++]=e->x.obj;
    lp_id_compose(ids,n,&digest);
    lp_id_hex(&digest,e->protocol);
    if(!lp_text_id(e->x.tx,name,strlen(name),pair) ||
       !lp_text_id(e->x.tx,e->protocol,32,pair+1)) return false;
    lp_id_compose(pair,2,record);
    return true;
}

static Ids selected_trunks(PGconn *pg, const LpOodaRequest *req, const lp_id *record){
    Ids scope={0};
    if(req->witness_scoped){
        for(int i=0;i<req->nwitness_scope;i++) lp_push(&scope,req->witness_scope[i]);
    }
    if(scope.n>1) lp_sort(scope.v,scope.n,sizeof(lp_id),lp_id_cmp);
    if(!record) return scope;
    Args args={0};
    PGresult *q=db_call(pg,LP_SQL_WITNESS_TRUST_ALL,&args);
    args_free(&args);
    Reader *rd=reader_new(pg);
    RegisteredWitness *reg=reader_witness_records(rd,q);
    Ids matched={0};
    for(int i=0;i<PQntuples(q);i++){
        if(!reg[i].has_record || !lp_id_eq(&reg[i].record,record)) continue;
        if(req->witness_scoped && (!scope.n ||
           !bsearch(&reg[i].trunk,scope.v,scope.n,sizeof(lp_id),lp_id_cmp))) continue;
        lp_push(&matched,reg[i].trunk);
    }
    lp_free(reg);
    reader_free(rd);
    PQclear(q);
    lp_vec_free(&scope);
    if(matched.n>1) lp_sort(matched.v,matched.n,sizeof(lp_id),lp_id_cmp);
    return matched;
}

bool lp_ooda_experiment_open(LpOodaExperiment *e, const LpOodaRequest *req, PGconn *pg,
                             const char *witness, const char *lang, bool explicit_scope,
                             const char *src,size_t len){
    e->origin="input";
    if(!req->fw || (!req->fw->discover && !req->fw->contrast_relation[0])) return true;
    if(!req->fw->contrast_relation[0] && (!explicit_scope || !req->read_only || !req->nwitness_scope)){
        e->error="error: discovery requires an eligible read-only witness scope or a firmware outcome";
        return false;
    }
    tier0_open(NULL);
    LpExperiment *x=&e->x;
    x->tx=lp_text_new(T0);
    x->min_trust=req->min_trust;
    x->paths=req->fw->discover_paths;
    lp_id target;
    if(x->paths){
        if(!req->read_only || req->write_file || !lp_experiment_decode(src,len,&target,NULL)){
            e->error="error: child experiments require read-only ordered child IDs";
            return false;
        }
    }else if(!lp_text_id(x->tx,src,len,&target)) return false;
    Ids selected=selected_trunks(pg,req,NULL);
    const char *reason=lp_experiment_goal(x,pg,req->fw,selected.v,(int)selected.n,&target);
    lp_vec_free(&selected);
    if(reason){e->error=reason;return false;}
    lp_id record;
    /* In an explicitly named observation series the session owns the
     * target. A transport scratch path must not partition the evidence. */
    bool target_bound=(req->code_path && *req->code_path) || (req->fw->discover && !req->code_path);
    bool named=req->fw->contrast_relation[0] && req->session && *req->session &&
               req->user && *req->user && target_bound;
    if(named && !protocol_key(e,req,lang,witness,&record)) return false;
    if(!pg || (!named && !explicit_scope)) return true;
    /* Do not promote a firmware refusal's allow-list to a task cohort. */
    Ids scope=selected_trunks(pg,req,named?&record:NULL);
    bool ok=!scope.n || lp_experiment_load(x,pg,scope.v,(int)scope.n,NULL,0,NULL);
    lp_vec_free(&scope);
    e->prior=x->states.n;
    return ok;
}

static void propose(LpOodaExperiment *e,const LpContrast *r,bool control,char **next,size_t *len){
    if(r->conflicts || r->scored) return;
    LpExperiment *x=&e->x;
    if(!control && r->success!=SIZE_MAX){
        /* A historical win is a proposal only. Run it again here. */
        const StateInput *s=x->states.v+r->success;
        *next=malloc(s->len+1);
        if(!*next){perror("proposal");exit(2);}
        memcpy(*next,s->bytes,s->len+1);
        *len=s->len;
        e->origin="recheck";
    }else if(r->missing){
        LpProposal p=lp_experiment_next(x,r);
        if(p.valid){
            *len=p.text.n;
            *next=malloc(*len+1);
            if(!*next){perror("proposal");exit(2);}
            memcpy(*next,p.text.b,*len);
            (*next)[*len]=0;
            e->origin=control?"control":"contrast";
        }
        lp_proposal_free(&p);
    }
}

bool lp_ooda_observation(LpOodaExperiment *e, const LpOodaRequest *req, const LpOodaResult *out,
                         const char *src, size_t len, unsigned outcome, const lp_id *published,
                         bool can_propose, char **next, size_t *next_len){
    LpExperiment *x=&e->x;
    const char *origin=e->origin;
    e->origin="synthesis";
    LpContrast r={0};
    LpDiscovery d={0};
    if(x->tx && outcome){
        size_t row=lp_experiment_observe(x,src,len,outcome);
        if(row==SIZE_MAX) return false;
        /* Preserve the earlier context as a donor. It cannot win this
         * trial or supply one of the new context's measured controls. */
        if(out->rounds_run==1 && e->prior && row>=e->prior){
            e->history=*x;
            e->history.rows.n--;
            e->history.states.n--;
            *x=(LpExperiment){.tx=lp_text_new(T0),.rel=e->history.rel,.obj=e->history.obj,.paths=e->history.paths};
            lp_push(&x->states,e->history.states.v[row]);
            lp_push(&x->rows,e->history.rows.v[row]);
            row=0;
        }
        if(published){
            Ids *w=&x->states.v[row].witnesses;
            size_t i=0;
            while(i<w->n && !lp_id_eq(w->v+i,published)) i++;
            if(i==w->n) lp_push(w,*published);
        }
        r=lp_contrast(x->rows.v,x->rows.n);
        bool control=out->verified || outcome==LP_POSITIVE;
        if(!control && e->history.rows.n && !r.conflicts && !r.scored){
            d=lp_discover(&e->history,x);
            if(can_propose && d.candidate.valid){
                *next_len=d.candidate.text.n;
                *next=malloc(*next_len+1);
                if(!*next){perror("transfer");exit(2);}
                memcpy(*next,d.candidate.text.b,*next_len);
                (*next)[*next_len]=0;
                e->origin=d.action;
            }
        }
        if(can_propose && !*next && (!control || req->fw->contrast_controls || req->fw->discover))
            propose(e,&r,control,next,next_len);
    }
    bool ok=true;
    if(req->receipt_out){
        char id[33],trunk[33];
        lp_id_hex(&out->patched_id,id);
        lp_buf b={0};
        lp_buf_fmt(&b,"{\"event\":\"observation\",\"round\":%d,\"origin\":\"%s\",\"id\":\"%s\","
                   "\"exit\":%d,\"outcome\":\"%s\",\"prior_states\":%zu",
                   out->rounds_run,origin,id,out->exit_code,
                   !outcome?"unobserved":outcome==LP_POSITIVE?"positive":"negative",e->prior);
        if(published){
            lp_id_hex(published,trunk);
            lp_buf_fmt(&b,",\"witness\":\"%s\"",trunk);
        }
        if(e->protocol[0]) lp_buf_fmt(&b,",\"protocol\":\"%s\"",e->protocol);
        if(x->tx && outcome){
            char rel[33],obj[33];
            lp_id_hex(&x->rel,rel);lp_id_hex(&x->obj,obj);
            lp_buf_fmt(&b,",\"relation_id\":\"%s\",\"object_id\":\"%s\"",rel,obj);
            if(d.action){
                lp_buf_cstr(&b,",\"plan\":");
                lp_discovery_json(&b,&d,x->paths);
            }
            lp_buf_cstr(&b,",\"contrast\":");
            lp_experiment_json(&b,x,&r,req->fw->contrast_relation[0]?req->fw->contrast_relation:NULL,
                                    req->fw->contrast_object[0]?req->fw->contrast_object:NULL);
        }
        lp_buf_cstr(&b,"}\n");
        ok=fwrite(b.b,1,b.n,req->receipt_out)==b.n && !fflush(req->receipt_out);
        lp_buf_free(&b);
    }
    lp_discovery_free(&d);
    lp_contrast_free(&r);
    return ok;
}
