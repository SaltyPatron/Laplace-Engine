/* Immutable packed-path projection shared by LAYER, WALK and SCAN. */
#include "program_endpoints.h"
#include <omp.h>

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
            if (s<0 || s>=nk || hub[2*s] || !h[r].claim || !h[r].stood) continue;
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
