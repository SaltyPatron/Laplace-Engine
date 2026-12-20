/* Immutable packed-path projection shared by LAYER, WALK and SCAN. */
#include "program_endpoints.h"
#include <omp.h>

/* Let the GIN operator intersect the claim bit and requested end(s),
 * check packed roles, arity and tiers, then join the scoped standings.
 * SQL NULL fan requests the complete qualified set. An empty authorized
 * scope has no solutions. */
EndpointRows read_endpoints(State *st, const lp_id *keys, int nk){
    EndpointRows result={0};
    if (!nk || (st->witness_scoped && !st->nwitness_scope)) return result;
    const Firmware *fw=st->fw;
    int16_t claim=LP_KIND_CLAIM;
    Args args={0};
    arg_ids(&args,keys,(size_t)nk);
    arg_null(&args);
    arg_i16_array(&args,&claim,1);
    arg_ids(&args,fw->id.refuse,(size_t)fw->nrefuse_predicate);
    arg_i16(&args,3); /* first or last */
    if (fw->nonly_predicate) arg_ids(&args,fw->id.only,(size_t)fw->nonly_predicate);
    else arg_null(&args);
    arg_i64(&args,0);
    arg_null(&args); /* unrestricted opposite endpoint */
    if (st->witness_scoped) arg_ids(&args,st->witness_scope,(size_t)st->nwitness_scope);
    else arg_null(&args);
    PGresult *q=db_call(st->pg,LP_SQL_CLAIMS_EACH_SCOPED,&args);
    args_free(&args);
    result.owner=q;
    result.n=PQntuples(q);
    st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)result.n;
    if (!result.n) return result;
    result.rows=lp_alloc((size_t)result.n*sizeof *result.rows);
    int invalid=0;
    #pragma omp parallel for schedule(static) reduction(|:invalid)
    for (int r=0;r<result.n;r++){
        int64_t ordinal=col_i64(q,r,0);
        if (ordinal<1 || ordinal>nk || PQgetisnull(q,r,2) || PQgetisnull(q,r,3)){
            invalid=1; continue;
        }
        result.rows[r]=(Hold){.src=(int)ordinal-1,.entity=*col_id(q,r,1),.tier=-1,.claim=1,.stood=1,
            .path=(uint8_t *)PQgetvalue(q,r,2),.path_len=PQgetlength(q,r,2),
            .r=col_rating(q,r,3),.matches=col_i64(q,r,6)};
    }
    if (invalid){
        st->path_error=1;
        release_endpoint_rows(&result);
        return result;
    }
    if (result.n>1) lp_sort(result.rows,(size_t)result.n,sizeof(Hold),hold_order);
    return result;
}

void release_endpoint_rows(EndpointRows *rows){
    if (rows->owner) PQclear(rows->owner);
    lp_free(rows->rows);
    *rows=(EndpointRows){0};
}

EndpointBatch project_endpoints(State *st, const lp_id *keys, int nk, const Hold *h,
                                int nh, const int *hub, int grain, const char *stage){
    EndpointBatch batch={0};
    if (nh <= 0) return batch;
    double start=now();
    const lp_id tag=lp_metadata_tag(st->c);
    const Firmware *fw=st->fw;
    int lanes=omp_get_max_threads();
    if (lanes>nh) lanes=nh;
    /* A width controls scheduling only. Cover the entire result even when
     * the last block has one member, or one operand exceeds a whole block. */
    int block=1+(nh-1)/lanes;
    if (grain>0 && grain<block) block=grain;
    batch.lanes=lanes;
    batch.arenas=lp_zalloc((size_t)lanes*sizeof *batch.arenas);
    batch.rows=lp_zalloc((size_t)nh*sizeof *batch.rows);
    int refused=0, accepted=0, workers=0;
    #pragma omp parallel num_threads(lanes) reduction(+:refused,accepted,workers)
    {
        int lane=omp_get_thread_num(), active=0;
        Ids *arena=&batch.arenas[lane];
        #pragma omp for schedule(static,block)
        for (int r=0;r<nh;r++){
            int s=h[r].src;
            if (s<0 || s>=nk || (hub && hub[2*s]) || !h[r].claim || !h[r].stood) continue;
            active=1;
            if (lp_is_metadata_path(&tag,h[r].path,(size_t)h[r].path_len)) continue;
            lp_path path=lp_path_of(h[r].path,(size_t)h[r].path_len);
            size_t n=lp_path_len(path);
            if (n<2) continue;
            lp_vec_reserve(arena,arena->n+n);
            lp_id *parts=arena->v+arena->n;
            n=lp_path_expand(path,parts,n);
            if (!head_read(fw,parts,n)){ refused++; continue; }
            int other=lp_tuple_other(parts,n,keys+s);
            if (other<0) continue;
            batch.rows[r]=(Endpoint){.offset=arena->n,.n=n,.lane=lane,.other=other,
                .confidence=lp_confidence(&h[r].r,fw->k),
                .weight=strand_weight(fw,fw->id.weigh,parts,(int)n)};
            arena->n+=n;
            accepted++;
        }
        workers+=active;
    }
    batch.refused=refused;
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] %s projection=%.1fms keys=%d rows=%d endpoints=%d workers=%d\n",
                stage,(now()-start)*1000.0,nk,nh,accepted,workers);
    return batch;
}

void release_endpoints(EndpointBatch *batch){
    for (int i=0;i<batch->lanes;i++) lp_vec_free(batch->arenas+i);
    lp_free(batch->arenas);
    lp_free(batch->rows);
    *batch=(EndpointBatch){0};
}
