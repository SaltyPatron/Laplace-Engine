#include "program_joint.h"

/* A SCAN edge can supply new evidence only through tuple_support_runs.
 * That call requires its source to be an indexed witness position, and
 * takes coverage from one claim, never a union across hops. The complete
 * initial holder posting for such a source contains every incident claim.
 * Count both directions before firmware refusals, polarity, confidence or
 * realizability can reduce coverage. A missing or saturated claim posting
 * gives no bound. Observation saturation is unrelated to this proof. */
int lp_scan_claim_coverage(const State *st, const lp_idmap *keys, const int *hub,
                           const Hold *rows, int nrows){
    if (!st->witness_positions || !keys || !hub) return INT_MAX;
    for (size_t k=0;k<lp_idmap_count(st->witness_positions);k++){
        const WitnessPositions *w=lp_idmap_at(st->witness_positions,k);
        if (!bit_any(&w->positions) && !bit_any(&w->span)) continue;
        int64_t i=lp_idmap_find(keys,lp_idmap_key(st->witness_positions,k));
        if (i<0 || hub[2*i]) return INT_MAX;
    }
    int best=0;
    for (int i=0;i<nrows;i++){
        if (!rows[i].claim) continue;
        if (rows[i].src<0 || (size_t)rows[i].src>=lp_idmap_count(keys)) return INT_MAX;
        lp_path path=lp_path_of(rows[i].path,(size_t)rows[i].path_len);
        if (!path.n) return INT_MAX;
        const lp_id *via=lp_idmap_key(keys,(size_t)rows[i].src);
        lp_id a=lp_path_id(path,0), b=lp_path_id(path,path.n-1);
        int left=lp_id_eq(via,&a), right=lp_id_eq(via,&b);
        if (left==right) continue; /* same endpoint test as project_endpoints */
        Bits covered;
        if (tuple_support_runs(st,left?&b:&a,via,tuple_packed(path),&covered)){
            int count=bit_count_and(&covered,&covered);
            if (count>best) best=count;
        }
    }
    return best;
}

static int rank_order(const void *a, const void *b){
    int i=*(const int *)a, j=*(const int *)b;
    return (i>j)-(i<j);
}
static int slice_order(const void *a, const void *b){
    const JointSlice *x=a,*y=b;
    if (x->pivot!=y->pivot) return x->pivot<y->pivot ? -1 : 1;
    return memcmp(x->path->entity.b,y->path->entity.b,sizeof(lp_id));
}

static void index_paths(JointPaths *out, lp_idmap *anchors, lp_idmap *seen,
                        const Hold *rows, int nrows){
    for (int i=0;i<nrows;i++){
        const Hold *row=rows+i;
        bool fresh;
        lp_idmap_put(seen,&row->entity,&fresh);
        if (!fresh) continue;
        size_t begin=out->ranks.n;
        lp_path path=lp_path_of(row->path,(size_t)row->path_len);
        for (size_t v=0;v<path.n;v++){
            lp_id child=lp_path_id(path,v);
            int64_t rank=lp_idmap_find(anchors,&child);
            if (rank<0) continue;
            /* One slice per anchor on this path. Runs and nonadjacent
             * repetitions stay in the original trajectory for scoring. */
            const Hold **last=lp_idmap_at(anchors,(size_t)rank);
            if (*last==row) continue;
            *last=row;
            lp_push(&out->ranks,(int)rank);
        }
        size_t n=out->ranks.n-begin;
        if (n<2){out->ranks.n=begin;continue;}
        lp_sort(out->ranks.v+begin,n,sizeof(int),rank_order);
        for (size_t j=begin;j+1<out->ranks.n;j++)
            lp_push(&out->slices,((JointSlice){row,out->ranks.v[j],j+1,out->ranks.n}));
    }
}

void lp_joint_paths(State *st, JointPaths *out, lp_idmap *anchors, lp_idmap *probed,
                    const int *hub, const Hold *rows, int nrows){
    lp_idmap *seen=lp_idmap_new();
    index_paths(out,anchors,seen,rows,nrows);
    /* Any complete posting list already contains every path joining that
     * anchor to any other. Only two incomplete lists of the SAME kind
     * can hide a joint path. Claim and observation saturation differ. */
    size_t na=lp_idmap_count(anchors);
    lp_id *missing=lp_alloc(na*sizeof *missing);
    for (int kind=0;kind<2;kind++){
        int n=0;
        for (size_t j=0;j<na;j++){
            const lp_id *key=lp_idmap_key(anchors,j);
            int64_t k=lp_idmap_find(probed,key);
            if (k<0 || hub[2*k+kind]) missing[n++]=*key;
        }
        if (n<2 || (st->witness_scoped && !st->nwitness_scope)) continue;
        if (!require_probes(st,1)) break;
        double started=now();
        out->extra[kind]=joint_holders(st->pg,missing,n,1<<kind,st->witness_scope,
                                       st->nwitness_scope,st->witness_scoped,out->counts+kind,out->owner+kind);
        if (lp_program_cli_times && st->trace_out)
            fprintf(st->trace_out,"[TIME] joint holders=%0.1fms kind=%d keys=%d rows=%d\n",
                    (now()-started)*1000.0,kind,n,out->counts[kind]);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)out->counts[kind];
        lp_index_internal_heads(st,out->extra[kind],out->counts[kind]);
        index_paths(out,anchors,seen,out->extra[kind],out->counts[kind]);
    }
    lp_free(missing);
    lp_idmap_free(seen);
    /* Preserve the original fold order by pivot, entity ID, then partner. */
    if (out->slices.n>1) lp_sort(out->slices.v,out->slices.n,sizeof(JointSlice),slice_order);
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] joint anchors=%zu initial=%d additional=%d/%d slices=%zu\n",
                na,nrows,out->counts[0],out->counts[1],out->slices.n);
}
void lp_joint_free(JointPaths *out){
    for (int kind=0;kind<2;kind++){
        lp_free(out->extra[kind]);
        PQclear(out->owner[kind]);
    }
    lp_vec_free(&out->ranks);
    lp_vec_free(&out->slices);
}
