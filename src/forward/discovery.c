/* Discover factors in the measured states first. Only then project
 * their occurrence spans into an unseen observation. */
#include "discovery.h"
#include <string.h>

static bool known(const LpExperiment *x,const lp_id *id){
    for(size_t i=0;i<x->states.n;i++)
        if(x->rows.v[i].evidence && lp_id_eq(id,&x->states.v[i].id)) return true;
    return false;
}

/* Map one losing interval, preserving independent insertions on either
 * side. An empty interval needs both flanks (or a real path boundary).
 * In particular, never insert into an already occupied gap. */
static bool project(const LpObservation *loss,const LpVariant *v,const size_t *map,LpVariant *target){
    size_t lo=v->first,hi=v->end;
    if(lo==hi){
        if((lo && map[lo-1]==SIZE_MAX) || map[lo]==SIZE_MAX ||
           (lo?map[lo-1]+1:0)!=map[lo] || !loss->n) return false;
    }else{
        if(map[lo]==SIZE_MAX) return false;
        for(size_t j=lo+1;j<hi;j++) if(map[j]!=map[lo]+j-lo) return false;
    }
    *target=(LpVariant){map[lo],map[lo]+hi-lo,v->value};
    return true;
}

/* A successful replacement can be a reference to another occurrence.
 * Its literal identity and its role make different predictions when the
 * corresponding span changes. Preserve both as falsifiable hypotheses. */
static bool bind_occurrence(const LpObservation *loss,const LpObservation *win,
                            const LpObservation *target,const size_t *map,
                            const LpVariant *v,size_t l,size_t w,LpVariant *bound){
    size_t length=v[w].end-v[w].first;
    if(!length || length>loss->n) return false;
    bool found=false;
    for(size_t i=0;i<=loss->n-length;i++){
        size_t end=i+length;
        if(i<v[l].end && end>v[l].first) continue;
        if(memcmp(loss->path+i,win->path+v[w].first,length*sizeof(lp_id))) continue;
        if((i && map[i-1]==SIZE_MAX) || map[end]==SIZE_MAX) continue;
        size_t a=i?map[i-1]+1:0, b=map[end];
        if(b<=a) continue;
        /* A surviving copy anchors the literal. No part of the
         * replacement should be synthesized by dropping matched tokens. */
        for(size_t j=i;j<end;j++) if(map[j]!=SIZE_MAX) return false;
        if(found && (b-a!=bound->end-bound->first ||
            memcmp(target->path+a,target->path+bound->first,(b-a)*sizeof(lp_id)))) return false;
        *bound=(LpVariant){a,b,0};
        found=true;
    }
    return found;
}

static void consider(LpDiscovery *d,const LpExperiment *all,const LpExperiment *local,
                     const LpContrast *r,size_t base,size_t win,const size_t *controls,
                     const size_t *donors,size_t changed,size_t matched,lp_idmap *seen){
    bool bound=false;
    size_t end=0;
    for(size_t j=0;j<r->n;j++) if(donors[j]!=base){
        if(donors[j]>base) bound=true;
        const LpVariant *span=&r->factors[j].rows[base];
        if(span->first<end){d->rejected++;return;}
        end=span->end;
    }
    LpProposal p=lp_experiment_transfer(all,r,base,donors);
    if(!p.valid || lp_id_eq(&p.id,&all->states.v[base].id) || known(local,&p.id)){
        d->rejected++;
        lp_proposal_free(&p);
        return;
    }
    /* A measured failure is a veto, including a contradictory observation. */
    for(size_t i=0;i<base;i++){
        if(all->rows.v[i].evidence!=LP_POSITIVE && all->rows.v[i].evidence &&
           lp_id_eq(&p.id,&all->states.v[i].id)){
            d->rejected++;
            lp_proposal_free(&p);
            return;
        }
    }
    bool fresh;
    lp_idmap_put(seen,&p.id,&fresh);
    if(fresh){
        lp_push(&d->hypotheses,p.id);
        d->alternatives++;
    }
    /* Prefer the most independently challenged edits. On equal support,
     * prefer the smaller intervention. Identity breaks remaining ties. */
    if(!d->candidate.valid || matched>d->matched || (matched==d->matched && changed<d->changed))
        d->tied=false;
    else if(matched==d->matched && changed==d->changed && !lp_id_eq(&p.id,&d->candidate.id))
        d->tied=true;
    bool better=!d->candidate.valid || matched>d->matched ||
        (matched==d->matched && (changed<d->changed ||
         (changed==d->changed && (bound!=d->bound ? !bound : lp_id_cmp(&p.id,&d->candidate.id)<0))));
    if(!better){lp_proposal_free(&p);return;}
    lp_proposal_free(&d->candidate);
    d->candidate=p;
    d->matched=matched;
    d->changed=changed;
    d->donor=all->states.v[win].id;
    d->controls.n=0;
    for(size_t j=0;j<r->n;j++) if(donors[j]!=base)
        lp_push(&d->controls,all->states.v[controls[j]].id);
    d->previously_measured=known(all,&p.id);
    d->bound=bound;
    d->action=d->previously_measured?"recheck":bound?"bind_occurrence":"transfer";
    d->gap="unverified_intervention";
}

LpDiscovery lp_discover(const LpExperiment *history,const LpExperiment *local){
    LpDiscovery d={.gap="no_measured_contrast",.action="observe"};
    if(!history->rows.n || !local->rows.n || history->paths!=local->paths) return d;
    LpExperiment all={.tx=history->tx,.paths=history->paths};
    size_t base=history->rows.n;
    for(size_t i=0;i<base;i++){
        unsigned evidence=history->rows.v[i].evidence;
        if(evidence && evidence!=LP_NEGATIVE && evidence!=LP_POSITIVE){
            d.gap="incompatible_observations";
            d.action="reconcile";
            return d;
        }
    }
    for(size_t i=0;i<base;i++){
        lp_push(&all.rows,history->rows.v[i]);
        lp_push(&all.states,history->states.v[i]);
    }
    lp_push(&all.rows,local->rows.v[0]);
    all.rows.v[base].evidence=LP_ABSENT;
    lp_push(&all.states,local->states.v[0]);
    /* A second span view of the same target provides role-bound values.
     * Neither view contributes observations to the measured grid. */
    lp_push(&all.states,local->states.v[0]);
    lp_push(&all.rows,((LpObservation){local->rows.v[0].path,local->rows.v[0].n,LP_ABSENT}));
    LpContrast r=lp_contrast(history->rows.v,base);
    for(size_t j=0;j<r.n;j++){
        LpFactor *f=r.factors+j;
        f->rows=lp_realloc(f->rows,(base+2)*sizeof *f->rows);
    }
    size_t **maps=lp_zalloc(base*sizeof *maps);
    lp_idmap *seen=lp_idmap_new();
    size_t *donors=lp_alloc((r.n+1)*sizeof *donors);
    size_t *controls=lp_alloc((r.n+1)*sizeof *controls);
    for(size_t w=0;w<base && !r.conflicts && !r.scored;w++){
        if(all.rows.v[w].evidence!=LP_POSITIVE) continue;
        size_t changed=0;
        for(size_t j=0;j<r.n;j++){
            donors[j]=base;
            controls[j]=SIZE_MAX;
        }
        /* A measured intervention holds all other factors fixed. Only
         * replay it when this target still has the losing level. */
        for(size_t l=0;l<base;l++){
            if(all.rows.v[l].evidence!=LP_NEGATIVE) continue;
            size_t diff=0, which=0;
            for(size_t j=0;j<r.n && diff<=1;j++){
                const LpVariant *v=r.factors[j].rows;
                if(v[w].value!=v[l].value){which=j;diff++;}
            }
            if(diff!=1) continue;
            LpVariant *v=r.factors[which].rows;
            if(donors[which]!=base) continue;
            if(!maps[l]) maps[l]=lp_contrast_align(all.rows.v+l,all.rows.v+base);
            if(!project(all.rows.v+l,v+l,maps[l],v+base)) continue;
            donors[which]=w;
            controls[which]=l;
            changed++;
        }
        if(!changed) continue;
        consider(&d,&all,local,&r,base,w,controls,donors,changed,changed,seen);
        bool rebound=false;
        for(size_t j=0;j<r.n;j++) if(controls[j]!=SIZE_MAX){
            size_t l=controls[j];
            LpVariant *v=r.factors[j].rows;
            if(bind_occurrence(all.rows.v+l,all.rows.v+w,all.rows.v+base,maps[l],v,l,w,v+base+1)){
                donors[j]=base+1;
                rebound=true;
            }
        }
        if(rebound) consider(&d,&all,local,&r,base,w,controls,donors,changed,changed,seen);
        /* If a joint transfer fails, isolate contributions in this new
         * context. Every attempt consumes a real verifier observation. */
        if(changed>1){
            for(size_t j=0;j<r.n;j++) donors[j]=base;
            for(size_t j=0;j<r.n;j++) if(controls[j]!=SIZE_MAX){
                donors[j]=w;
                consider(&d,&all,local,&r,base,w,controls,donors,1,1,seen);
                donors[j]=base;
            }
        }
    }
    if(!d.candidate.valid && r.wins){
        d.gap=d.rejected?"no_untried_transfer":"no_matching_control";
        d.action="measure_control";
    }
    for(size_t l=0;l<base;l++) lp_free(maps[l]);
    lp_free(maps);
    lp_free(controls);
    lp_free(donors);
    lp_idmap_free(seen);
    lp_contrast_free(&r);
    lp_vec_free(&all.states);
    lp_vec_free(&all.rows);
    return d;
}

void lp_discovery_free(LpDiscovery *d){
    lp_vec_free(&d->hypotheses);
    lp_vec_free(&d->controls);
    lp_proposal_free(&d->candidate);
    *d=(LpDiscovery){0};
}

void lp_discovery_json(lp_buf *b,const LpDiscovery *d,bool paths){
    lp_buf_fmt(b,"{\"gap\":\"%s\",\"action\":\"%s\",\"alternatives\":%zu,\"rejected\":%zu,"
                 "\"changed\":%zu,\"matched_controls\":%zu",d->gap,d->action,d->alternatives,d->rejected,
                 d->changed,d->matched);
    if(d->matched){
        char win[33];
        lp_id_hex(&d->donor,win);
        lp_buf_fmt(b,",\"reference\":\"%s\",\"controls\":",win);
        lp_json_path(b,d->controls.v,d->controls.n);
        lp_buf_cstr(b,",\"hypotheses\":");
        lp_json_path(b,d->hypotheses.v,d->hypotheses.n);
    }
    lp_buf_fmt(b,",\"tied\":%s,\"candidate\":",d->tied?"true":"false");
    if(d->candidate.valid) lp_json_proposal(b,&d->candidate,paths,d->previously_measured);
    else lp_buf_cstr(b,"null");
    lp_buf_byte(b,'}');
}
