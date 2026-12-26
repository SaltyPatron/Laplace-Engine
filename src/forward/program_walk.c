/* One weighted adjacency per distinct source in the current turn. */
#include "program_endpoints.h"
#include <omp.h>

static int hop_cmp(const void *a, const void *b){
    const Hop_ *x = a, *y = b; int c = memcmp(&x->to, &y->to, 16);
    if (c) return c;
    if (x->w!=y->w) return x->w<y->w ? -1 : 1;
    c=memcmp(&x->entity,&y->entity,sizeof(lp_id));
    if (c) return c;
    return x->position<y->position ? -1 : x->position>y->position;
}

void lp_program_walk_index(Adj *x){
    if (x->n>1) lp_sort(x->h,(size_t)x->n,sizeof(Hop_),hop_cmp);
    double sum=0;
    for (int j=0;j<x->n;j++) x->h[j].cumulative=(sum+=x->h[j].w);
}

/* A partial or over-budget holder result never marks a source complete.
 * Keep lexical links established during RESOLVE. Reusing a completed
 * neighborhood must not add a second vote for the same stored path. */
void walk_seed_batch(State *st, const lp_id *keys, int nk, const Hold *h, int nh,
                     const int *hub, const EndpointBatch *batch){
    const Firmware *fw=st->fw;
    if (!fw->walks || !fw->steps || nk<=0) return;
    if (!st->walk_am) st->walk_am=lp_idmap_new();
    int *slot=lp_alloc((size_t)nk*sizeof *slot);
    int added=0;
    for (int e=0;e<nk;e++){
        slot[e]=-1;
        bool fresh;
        size_t k=lp_idmap_put(st->walk_am,keys+e,&fresh);
        if (fresh){
            lp_reserve((void **)&st->walk_adj,&st->walk_acap,k+1,sizeof(Adj));
            st->walk_adj[k]=(Adj){0};
            st->walk_nadj++;
        }
        if (st->walk_adj[k].complete) continue;
        st->walk_adj[k].complete=1;
        if (hub && hub[2*e]) continue;
        slot[e]=(int)k;
        added++;
    }
    /* Group accepted ordinals by source without sorting or re-reading paths.
     * Each group owns its entire adjacency, including its ordering and CDF. */
    size_t *start=lp_zalloc(((size_t)nk+1)*sizeof *start);
    for (int r=0;r<nh;r++) if (batch->rows[r].n && slot[h[r].src]>=0) start[h[r].src+1]++;
    for (int e=0;e<nk;e++) start[e+1]+=start[e];
    size_t total=start[nk];
    int *ord=lp_alloc((total+1)*sizeof *ord);
    for (int r=nh-1;r>=0;r--) if (batch->rows[r].n && slot[h[r].src]>=0)
        ord[--start[h[r].src+1]]=r;
    int lanes=omp_get_max_threads();
    if (lanes>added) lanes=added ? added : 1;
    const lp_highway *hw=lp_highway_map(NULL);
    const lp_list *languages=hw ? lp_highway_list(hw,"language") : NULL;
    const double mean_r=lp_mean_composed_role(st);
    #pragma omp parallel for num_threads(lanes) schedule(dynamic,1)
    for (int e=0;e<nk;e++){
        if (slot[e]<0) continue;
        Adj *x=&st->walk_adj[slot[e]];
        size_t lo=start[e+1],hi=e+1<nk ? start[e+2] : total;
        lp_reserve((void **)&x->h,&x->cap,(size_t)x->n+(hi-lo),sizeof(Hop_));
        for (size_t j=lo;j<hi;j++){
            int r=ord[j];
            const Endpoint *row=batch->rows+r;
            double w=lp_cond_series(row->confidence,row->weight);
            if (row->n>=3 && is_lateral_hop_rel(st,&row->relation)) w=lp_cond_series(w,fw->lambda);
            if (!(w>0.0)) continue;
            const lp_id *to=&row->to;
            /* Membership alone cannot turn a subject or a literal into a
             * property. Require the value position of a typed strand. */
            int value=row->other==(int)row->n-1;
            int tag=value && hw && (row->n==2 || (row->n==3 && fw->role_by[0] &&
                lp_id_eq(&row->relation,&fw->id.role_by))) && lp_highway_bank_of(hw,to,NULL);
            /* A directed membership can name a composite value with the
             * packed TUPLE role instead of a scalar bank slot. Invert its
             * scoped incidence just like a scalar tag. A prompt naming the
             * tuple or a predicate-bearing arrival still reads its own edges. */
            if (row->property) tag=1;
            if (value && !tag && languages && row->n==3 && fw->language[0][0] &&
                lp_id_eq(&row->relation,&fw->id.language[0]) && lp_highway_slot(hw,languages,to)>=0) tag=1;
            /* An internal role relates occurrences in this observation.
             * Keep its weighted hop in both directions, but continue from
             * the active incidences of that slot. Only an explicit prompt
             * content anchor (never a sub-anchor function word like "of" or
             * "What") or named relation licenses an unrestricted neighborhood. */
            if (!tag && row->n>=3 && internal_head(st,&row->relation) &&
                lp_prompt_first(st,&row->relation)<0) {
                int po=lp_prompt_first(st,to);
                if (po<0 || !lp_is_anchor_occ(st,po,mean_r)) tag=1;
            }
            x->h[x->n++]=(Hop_){.to=*to,.entity=h[r].entity,.w=w,.tag=tag,.property=(uint32_t)row->property,
                .relation=row->relation,
                .arity=(uint32_t)row->n,.position=(uint32_t)row->other};
        }
        lp_program_walk_index(x);
    }
    st->walk_read+=added;
    lp_free(slot); lp_free(start); lp_free(ord);
}

void walk_seed_holds(State *st, const lp_id *keys, int nk, const Hold *h, int nh, const int *hub){
    if (st->fw->walks<=0 || st->fw->steps<=0 || nk<=0) return;
    EndpointBatch batch=project_endpoints(st,keys,nk,h,nh,hub,st->fw->walk_fan,"walk");
    walk_seed_batch(st,keys,nk,h,nh,hub,&batch);
    release_endpoints(&batch);
}

/* Property and internal-role arrivals relate the active carriers of
 * that slot. Invert the scoped incidence already projected this turn.
 * Keep the whole slot key: same tag in a different argument position,
 * direction, predicate or arity does not license the reverse transfer.
 * Explicit prompt origins keep their own unrestricted adjacency. */
typedef struct { lp_id tag, relation; uint32_t arity,position,rule; } SlotKey;
typedef struct {
    lp_strmap *by_slot;
    lp_vec(Adj) rows;
} SlotIndex;

static void index_slots(const State *st, SlotIndex *slots){
    for (int i=0;i<st->walk_nadj;i++){
        Adj *source=st->walk_adj+i;
        if (!source->complete || source->indexed) continue;
        for (int j=0;j<source->n;j++){
            Hop_ *edge=source->h+j;
            if (!edge->tag) continue;
            SlotKey key={edge->to,edge->relation,edge->arity,edge->position,edge->property};
            bool fresh;
            size_t *slot=lp_strmap_get(slots->by_slot,(const uint8_t *)&key,sizeof key,&fresh);
            if (fresh){
                *slot=slots->rows.n;
                lp_push(&slots->rows,((Adj){0}));
            }
            edge->tag=(int)*slot+1;
            Adj *reverse=slots->rows.v+*slot;
            lp_reserve((void **)&reverse->h,&reverse->cap,(size_t)reverse->n+1,sizeof(Hop_));
            Hop_ back=*edge;
            back.to=*lp_idmap_key(st->walk_am,(size_t)i);
            back.position=edge->position ? 0 : edge->arity-1;
            back.tag=0;
            reverse->h[reverse->n++]=back;
            reverse->complete=0;
        }
        source->indexed=1;
    }
    for (size_t i=0;i<slots->rows.n;i++){
        Adj *x=slots->rows.v+i;
        if (!x->complete){ lp_program_walk_index(x); x->complete=1; }
    }
}

void lp_program_walk(State *st, int from, int to){
    const Firmware *fw = st->fw; if (fw->walks <= 0 || fw->steps <= 0) return;
    if (to<=from) return;
    int *org = lp_alloc((size_t)(to-from)*sizeof *org), no = 0;
    /* walk_seed_batch consumes witnessed claims. A missing structural
     * context map does not invalidate those independently read edges. */
    double mean_r = lp_mean_composed_role(st);
    for (int i = from; i < to; i++) {
        if (!st->oov_occ[i] && lp_is_anchor_occ(st, i, mean_r))
            org[no++] = i;
    }
    if (!no) for (int i = from; i < to; i++) if (st->composed[i] && !st->oov_occ[i] && st->role[i] > 0.0) org[no++] = i;
    if (!no) { lp_free(org); return; }
    int W=fw->walks;
    if (W>INT_MAX/no) { lp_free(org); st->path_error=1; return; }
    int nw=no*W;
    lp_id *pos=lp_alloc(sizeof *pos*(size_t)nw);
    lp_id *arrival=lp_program_cli_times && st->trace_out ? lp_zalloc(sizeof *arrival*(size_t)nw) : NULL;
    uint8_t *moved=lp_alloc((size_t)nw);
    for (int i=0;i<nw;i++) pos[i]=st->occ[org[i/W]];
    if (!st->walk_am) st->walk_am=lp_idmap_new();
    if (!st->walk_visits) st->walk_visits=lp_zalloc((size_t)st->nocc*sizeof *st->walk_visits);
    int lanes=omp_get_max_threads();
    if (lanes>nw) lanes=nw;
    int *tags=lp_zalloc((size_t)nw*sizeof *tags);
    SlotIndex slots={.by_slot=lp_strmap_sized(sizeof(size_t))};
    for (int i=0;i<st->walk_nadj;i++) st->walk_adj[i].indexed=0;
    for (int s=0;s<fw->steps;s++){
        /* Decide independent restarts and scoped slot joins before SQL. */
        int structural=0, restarts=0;
        #pragma omp parallel for num_threads(lanes) schedule(static) reduction(+:structural,restarts)
        for (int i=0;i<nw;i++){
            int o=org[i/W];
            moved[i]=0;
            if (draw(st,(uint32_t)o,(uint32_t)(i%W),2u*(uint32_t)s)<fw->restart){
                restarts++; continue;
            }
            if (tags[i] && lp_id_eq(&pos[i],&st->occ[o])) tags[i]=0;
            if (tags[i]) structural++;
            moved[i]=1;
        }
        lp_idmap *missing=lp_idmap_new();
        for (int i=0;i<nw;i++){
            if (!moved[i] || tags[i]) continue;
            int64_t k=lp_idmap_find(st->walk_am,pos+i);
            if (k<0 || !st->walk_adj[k].complete) {
                bool fresh;
                lp_idmap_put(missing,pos+i,&fresh);
                if (arrival && fresh) {
                    char id[33],claim[33];
                    id_text(pos+i,id); id_text(arrival+i,claim);
                    fprintf(st->trace_out,"[TIME] walk[%d] incoming=%s claim=%s\n",s,id,claim);
                }
            }
        }
        int nn=(int)lp_idmap_count(missing);
        if (lp_program_cli_times && st->trace_out)
            fprintf(st->trace_out,"[TIME] walk[%d] positions=%d restart=%d structural=%d missing=%d\n",
                    s,nw,restarts,structural,nn);
        if (nn && !require_probes(st,1)){ lp_idmap_free(missing); break; }
        if (nn){
            const lp_id *need=lp_idmap_keys(missing);
            lp_id *fetch=NULL;
            int nfetch=0;
            if (fw->fan > 0 && st->pg && !st->witness_scoped) {
                uint8_t *nhas=lp_zalloc((size_t)nn);
                LpPostingStats *nstats=lp_zalloc((size_t)nn*sizeof *nstats);
                posting_stats_of(st->pg,need,nn,NULL,nhas,nstats);
                st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)nn;
                fetch=lp_alloc((size_t)nn*sizeof *fetch);
                for (int j=0;j<nn;j++){
                    if (!nhas[j] || nstats[j].df > fw->fan) {
                        bool fresh;
                        size_t k=lp_idmap_put(st->walk_am,need+j,&fresh);
                        if (fresh){
                            lp_reserve((void **)&st->walk_adj,&st->walk_acap,k+1,sizeof(Adj));
                            st->walk_adj[k]=(Adj){0};
                            st->walk_nadj++;
                        }
                        st->walk_adj[k].complete=1;
                    } else {
                        fetch[nfetch++]=need[j];
                    }
                }
                lp_free(nstats); lp_free(nhas);
            } else {
                fetch=lp_alloc((size_t)nn*sizeof *fetch);
                memcpy(fetch,need,(size_t)nn*sizeof *fetch);
                nfetch=nn;
            }
            if (nfetch > 0) {
                if (!require_probes(st,1)) { lp_free(fetch); lp_idmap_free(missing); break; }
                EndpointRows rows=read_endpoints(st,fetch,nfetch,false);
                if (st->path_error){lp_free(fetch);lp_idmap_free(missing);break;}
                int nh=rows.n;
                Hold *hh=rows.rows;
                if (lp_program_cli_times && st->trace_out){
                    int *counts=lp_zalloc((size_t)nfetch*sizeof *counts);
                    for (int r=0;r<nh;r++) if (hh[r].src>=0 && hh[r].src<nfetch) counts[hh[r].src]++;
                    for (int j=0;j<nfetch;j++){
                        char id[33]; id_text(fetch+j,id);
                        fprintf(st->trace_out,"[TIME] walk[%d] id=%s rows=%d\n",s,id,counts[j]);
                    }
                    lp_free(counts);
                }
                /* COUPLE and LAYER index their own predicate sets. Do the
                 * same for new paths fetched by later WALK steps, including
                 * compound roles resolved from their ordered children. */
                lp_index_internal_heads(st,hh,nh);
                walk_seed_holds(st,fetch,nfetch,hh,nh,NULL);
                release_endpoint_rows(&rows);
            }
            lp_free(fetch);
        }
        lp_idmap_free(missing);
        index_slots(st,&slots);
        /* Draws are addressed by occurrence, walker and step. The completion
         * order of lanes never decides an observation's position. */
        #pragma omp parallel for num_threads(lanes) schedule(static)
        for (int i=0;i<nw;i++){
            int o=org[i/W],w=i%W;
            int slot=tags[i]; tags[i]=0;
            if (arrival) arrival[i]=(lp_id){0};
            if (!moved[i]) { pos[i]=st->occ[o]; continue; }
            const Adj *x=slot ? slots.rows.v+slot-1 :
                st->walk_adj+lp_idmap_find(st->walk_am,pos+i);
            moved[i]=0;
            if (!x->n){
                pos[i]=st->occ[o]; continue;
            }
            double u=draw(st,(uint32_t)o,(uint32_t)w,2u*(uint32_t)s+1)*x->h[x->n-1].cumulative;
            int lo=0,hi=x->n-1;
            while (lo<hi){
                int mid=lo+(hi-lo)/2;
                if (u>=x->h[mid].cumulative) lo=mid+1;
                else hi=mid;
            }
            pos[i]=x->h[lo].to;
            if (arrival) arrival[i]=x->h[lo].entity;
            tags[i]=x->h[lo].tag;
            moved[i]=1;
        }
        /* One owner per occurrence. Only destinations actually reached use
         * storage, including distinct origins with the same starting ID. */
        uint64_t hits=0;
        int owners=lanes<no ? lanes : no;
        #pragma omp parallel for num_threads(owners) schedule(static) reduction(+:hits)
        for (int j=0;j<no;j++){
            lp_idmap **counts=st->walk_visits+org[j];
            for (int i=j*W;i<(j+1)*W;i++){
                if (!moved[i]) continue;
                if (!*counts) *counts=lp_idmap_new();
                size_t at=lp_idmap_put(*counts,pos+i,NULL);
                (*lp_idmap_value(*counts,at))++;
                hits++;
            }
        }
        st->walk_steps+=hits;
        st->walk_homes+=(uint64_t)nw-hits;
    }
    for (size_t i=0;i<slots.rows.n;i++) lp_free(slots.rows.v[i].h);
    lp_vec_free(&slots.rows);
    lp_strmap_free(slots.by_slot);
    lp_free(org); lp_free(tags); lp_free(moved); lp_free(pos); lp_free(arrival);
}
