/* Forward ordered suffix continuations (follows) and structural context windows. */
#include "program_internal.h"
#include <unicode/uchar.h>

static int next_order(const void *left,const void *right){
    const Next *a=left,*b=right;
    if (a->len!=b->len) return a->len>b->len ? -1 : 1;
    if (a->times!=b->times) return a->times>b->times ? -1 : 1;
    return memcmp(a->id.b,b->id.b,sizeof a->id.b);
}

/* The intersection is a necessary condition only. Read observations in
 * one scope, then verify ordered, overlapping runs on their packed paths.
 * For each successor only the longest matching suffix votes. */
int lp_program_suffix_counts(lp_idmap *counts,lp_path path,lp_id source,int tier,
                             const lp_id *ids,const uint8_t *tiers,int n,int first,Ids *scratch){
    int hits=0;
    for (int i=first;i>=0;i--) {
        if (tier<=tiers[i]) break;
        int len=n-i;
        size_t found=lp_path_follows(path,ids+i,(size_t)len,scratch->v,scratch->cap);
        if (!found) break;
        if (found>scratch->cap) {
            lp_vec_reserve(scratch,found);
            lp_path_follows(path,ids+i,(size_t)len,scratch->v,scratch->cap);
        }
        for (size_t j=0;j<found;j++) {
            bool fresh;
            Next *x=lp_idmap_get(counts,scratch->v+j,&fresh);
            if (fresh || x->len<len) *x=(Next){.id=scratch->v[j],.path=source,.len=len};
            if (x->len==len) {
                x->times++;
                if (memcmp(source.b,x->path.b,sizeof source.b)<0) x->path=source;
            }
        }
        hits++;
    }
    return hits;
}

static int joint_follows(State *st,Next **result,int first,const lp_id *scope,int ns,int scoped){
    int n=st->ntraj;
    const lp_id *ids=st->traj.v;
    /* If initial forward_holders or RESOLVE already proved any required position
     * has zero substrate occurrences or zero non-metadata observations (without
     * hitting fan), the set intersection is provably empty at zero DB cost. */
    int pivot = first;
    int64_t best_df = INT64_MAX;
    for (int k=first; k<n && k<st->nocc; k++) {
        if (st->df_ready && st->composed[k] && st->df_exact[k] == 0) {
            *result=NULL;
            return 0;
        }
        if (st->ctx[k] && !st->ctx_hub[k] && st->ctx_n[k]==0) {
            *result=NULL;
            return 0;
        }
        if (st->df_ready && st->composed[k] && st->df_exact[k] > 0 && st->df_exact[k] < best_df) {
            best_df = st->df_exact[k];
            pivot = k;
        }
    }
    /* Set intersection in laplace_holders is commutative: drive the GIN scan
     * from the lowest-df suffix token so PostgreSQL opens the smallest posting
     * list first rather than scanning a high-df leading word. */
    int nrest = n - first - 1;
    lp_id *rest = lp_alloc((size_t)(nrest > 0 ? nrest : 1) * sizeof *rest);
    int rpos = 0;
    for (int k = first; k < n; k++) {
        if (k != pivot) rest[rpos++] = ids[k];
    }
    Args a={0};
    arg_ids(&a,ids+pivot,1);
    arg_ids(&a,rest,(size_t)rpos);
    lp_free(rest);
    if (scoped) arg_ids(&a,scope,(size_t)ns);
    PGresult *q=call_st(st,scoped ? LP_SQL_SUFFIX_PATHS_SCOPED : LP_SQL_SUFFIX_PATHS,&a);
    lp_idmap *counts=lp_idmap_sized(sizeof(Next));
    Ids scratch={0};
    int floor=-1;
    for (int i=first;i<st->nocc;i++) if (st->occ_tier[i]>floor) floor=st->occ_tier[i];
    for (int r=0;r<PQntuples(q);r++) {
        int tier=col_i16(q,r,1);
        if (tier<=floor) continue;
        const uint8_t *raw=(const uint8_t *)PQgetvalue(q,r,0);
        size_t bytes=(size_t)PQgetlength(q,r,0);
        if (lp_is_internal_metadata_path(st->c,raw,bytes)) continue;
        lp_path p = lp_path_of(raw,bytes);
        /* Before any content has been emitted, trim trailing pure-punctuation/
         * whitespace vertices so a dead-end closing quote (e.g. "... a cat?\"")
         * cannot hijack an open question ahead of grounded testimony while
         * multi-token continuations ("plankton; mainly unicellular" -> " algae")
         * retain their full content tail. */
        if (st->emitted.n == 0) {
            size_t tail = p.n;
            while (tail > 0) {
                lp_id vid = lp_path_id(p, tail - 1);
                if (lp_program_content_id(&vid)) break;
                tail--;
            }
            p.n = tail;
            if (!p.n) continue;
        }
        lp_program_suffix_counts(counts,p,*col_id(q,r,2),tier,ids,st->occ_tier,n,first,&scratch);
    }
    size_t m=lp_idmap_count(counts);
    Next *out=m ? lp_alloc(sizeof *out*m) : NULL;
    size_t nout=0;
    for (size_t i=0;i<m;i++) {
        Next cand=*(Next *)lp_idmap_at(counts,i);
        if (st->emitted.n == 0) {
            int cp = lp_tier0_codepoint(T0, &cand.id);
            if (cp >= 0 && u_ispunct((UChar32)cp)) continue;
        }
        out[nout++]=cand;
    }
    m=nout;
    if (m>1) lp_sort(out,m,sizeof *out,next_order);
    if (st->trace_out)
        fprintf(st->trace_out,"FOLLOWS    %d required positions, %d intersecting paths, %zu successors\n",
                n-first,PQntuples(q),m);
    lp_vec_free(&scratch); lp_idmap_free(counts); PQclear(q); args_free(&a);
    *result=out;
    return (int)m;
}

int follows(State *st, Next **result, int first){
    *result = NULL;
    if (!st->pg || !st->traj.v) return 0;
    if (st->witness_scoped && st->nwitness_scope <= 0) return 0;
    int n = st->ntraj;
    if (n <= 0 || !require_probes(st,1)) return 0;
    const lp_id *scope=NULL;
    int ns=0,scoped=0;
    if (!lp_program_testimony_scope(st,&scope,&ns,&scoped) || !require_probes(st,1)) return 0;
    if (first>=0 && first<n-1 && first<st->nocc) return joint_follows(st,result,first,scope,ns,scoped);
    Args a = { 0 };
    arg_ids(&a, st->traj.v, (size_t)n);
    arg_i64(&a, (int64_t)st->fw->fan);
    if (scoped) arg_ids(&a, scope, (size_t)ns);
    PGresult *q = call_st(st, scoped ? LP_SQL_FORWARD_SUFFIX_SOURCES_SCOPED : LP_SQL_FORWARD_SUFFIX_SOURCES, &a);
    /* Ordered longest suffix first. Keep the most specific count for
     * each distinct successor without double counting shorter suffixes. */
    Next *out = PQntuples(q) ? lp_alloc(sizeof *out * (size_t)PQntuples(q)) : NULL;
    *result = out;
    int m = 0; lp_idmap *seen = lp_idmap_new();
    for (int r = 0; r < PQntuples(q); r++) {
        /* Continue from the proven ordered suffix on the next step.
         * A successor count alone is insufficient to identify that path. */
        int start=col_i32(q,r,0), end=col_i32(q,r,1);
        if (start<1 || start>end || end!=n || col_i64(q,r,3)<=0 ||
            PQgetlength(q,r,2)!=sizeof(lp_id) || PQgetlength(q,r,4)!=sizeof(lp_id) ||
            lp_id_eq(col_id(q,r,4),&(lp_id){{0}})) {
            st->path_error=1;
            m=0;
            break;
        }
        bool fresh; lp_idmap_put(seen, col_id(q, r, 2), &fresh); if (!fresh) continue;
        out[m++]=(Next){.id=*col_id(q,r,2),.path=*col_id(q,r,4),.times=col_i64(q,r,3),.len=end-start+1};
    }
    lp_idmap_free(seen); PQclear(q); args_free(&a);
    return m;
}


void context(State *st, int from, int to){
    if (to<=from) return;
    int *at=lp_alloc((size_t)(to-from)*sizeof *at);
    lp_idmap *ready=lp_idmap_sized(sizeof(int)), *pending=lp_idmap_new();
    for (int i=0;i<to;i++) if (st->ctx[i] || st->ctx_hub[i]) {
        bool fresh;
        int *source=lp_idmap_get(ready,&st->occ[i],&fresh);
        if (fresh) *source=i;
    }
    for (int i=from;i<to;i++) {
        at[i-from]=-1;
        if (st->ctx[i] || st->ctx_hub[i] || !st->composed[i] || st->role[i]<=0.0) continue;
        const int *source=lp_idmap_lookup(ready,&st->occ[i]);
        if (source) {
            st->ctx[i]=st->ctx[*source]; st->ctx_n[i]=st->ctx_n[*source]; st->ctx_hub[i]=st->ctx_hub[*source];
        } else at[i-from]=(int)lp_idmap_put(pending,&st->occ[i],NULL);
    }
    lp_idmap_free(ready);
    int nk=(int)lp_idmap_count(pending);
    if (nk && require_probes(st,1)) {
        const lp_id *keys=lp_idmap_keys(pending);
        int *hub=lp_alloc(2*(size_t)nk*sizeof *hub), nh=0;
        Hold *h=holds_capped_scoped(st->pg,keys,nk,st->fw->fan,0,2,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,hub,&nh);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)nh;
        lp_program_context_fill(st,from,to,at,nk,h,nh,hub,keys);
        holds_free(h,nh); lp_free(hub);
    }
    lp_idmap_free(pending); lp_free(at);
}

int beside_grounds(const State *st, int i, const lp_id *id){
    int c = beside(st, i, id); if (c < 2 || !st->ctx_n[i] || !st->ctx_total) return 0;
    int64_t k = lp_idmap_find(st->ctx_all, id);
    double base = k < 0 ? 0.0 : (double)*lp_idmap_value(st->ctx_all, (size_t)k) / st->ctx_total;
    return base > 0.0 && ((double)c / st->ctx_n[i]) >= st->fw->lift * base;
}
