/* Commit disjoint sets of whole claims. The first nibble selects the
 * physical leaf. An additional prefix interval sizes work within a leaf. */
#include "db_internal.h"

uint64_t lp_db_publish_grain(void){
    uint64_t configured = os_config()->publish_grain_bytes;
    return configured ? configured : (UINT64_C(4) << 20);
}

enum { buckets = sizeof writer.pending_part / sizeof writer.pending_part[0] };

typedef struct {
    uint64_t rows, admitted, ranges, largest;
    int indexed;
} PublishStats;

static void publish_leaf(PGconn *pg, int bucket, int use_affected, const lp_id *new_ids,
                         size_t nnew, uint64_t grain_rows, PublishStats *stats){
    const char *leaf = writer.pending_part[bucket];
    uint64_t copied = writer.pending_bucket_rows[bucket];
    if (!copied && !writer.restored_pending) return;
    if (PQtransactionStatus(pg) != PQTRANS_IDLE) db_tx(pg, LP_SQL_TX_COMMIT);
    /* Only the total restored volume is known. Uniform prefix distribution
     * estimates work, never membership. NULL outer bounds cover both tails
     * and any division remainder, even for an entirely skewed input. */
    uint64_t estimated = copied + writer.restored_pending / buckets;
    uint64_t ranges = estimated ? 1 + (estimated - 1) / grain_rows : 1;
    uint64_t span = UINT64_C(1) << 60;
    uint64_t base = (uint64_t)bucket * span;
    if (ranges > span) { fputs("publication range count exceeds prefix width\n",stderr); exit(1); }
    uint64_t stride = span / ranges;
    stats->indexed = ranges > 1;
    for (uint64_t r = 0; r < ranges; r++) {
        lp_id lo = {0}, hi = {0};
        Args a = {0};
        arg_text(&a, leaf);
        if (use_affected) arg_text(&a, leaf); else arg_null(&a);
        if (nnew) arg_ids(&a, new_ids, nnew); else arg_null(&a);
        arg_i32(&a, 1 << bucket);
        if (writer.has_single_witness) arg_id(&a, &writer.single_witness); else arg_null(&a);
        if (r) { lp_put_be(lo.b, base + r * stride, 8); arg_id(&a, &lo); }
        else arg_null(&a);
        if (r + 1 < ranges) { lp_put_be(hi.b, base + (r + 1) * stride, 8); arg_id(&a, &hi); }
        else arg_null(&a);
        PGresult *q = db_call(pg, LP_SQL_STAGE_PUBLISH_ATTESTATIONS_RANGE, &a);
        args_free(&a);
        if (!q || PQntuples(q) != 1 || PQnfields(q) != 3 || PQgetlength(q,0,0) != 8 ||
            PQgetlength(q,0,1) != 8 || PQgetlength(q,0,2) != 8 || col_i64(q,0,2) < 0) {
            fprintf(stderr, "attestation publication: invalid result for %s\n", leaf);
            exit(1);
        }
        uint64_t rows = (uint64_t)col_i64(q,0,2);
        stats->admitted += (uint64_t)col_i64(q,0,0);
        stats->rows += rows;
        if (rows > stats->largest) stats->largest = rows;
        stats->ranges++;
        PQclear(q);
    }
    if (stats->rows < copied || (!writer.restored_pending && stats->rows != copied)) {
        fprintf(stderr, "attestation publication: %s read %llu staged rows for %llu copied\n",
                leaf, (unsigned long long)stats->rows, (unsigned long long)copied);
        exit(1);
    }
}

static uint64_t clean_partition(PGconn *pg, const uint32_t *partition){
    Args input={0};
    arg_oid_array(&input,partition,1);
    PGresult *q=db_call(pg,LP_SQL_CLEAN_PARTITIONS,&input);
    if(!q || PQntuples(q)!=1 || PQnfields(q)!=1 || PQgetisnull(q,0,0) ||
       PQgetlength(q,0,0)!=8 || col_i64(q,0,0)<0){
        fputs("publication: invalid GIN cleanup count\n",stderr);
        exit(1);
    }
    uint64_t pages=(uint64_t)col_i64(q,0,0);
    PQclear(q);
    args_free(&input);
    return pages;
}

uint64_t lp_db_publish_pending(int publish, LoadStats *load){
    size_t partitions=writer.window_index ? writer.touched_partitions.n : 0;
    size_t claims=publish ? buckets : 0;
    size_t jobs=claims+partitions;
    if(!jobs)return 0;
    int use_affected=writer.series_changed || writer.witness_changed;
    size_t nnew=publish ? lp_idmap_count(writer.new_witnesses) : 0;
    const lp_id *new_ids=nnew ? lp_idmap_keys(writer.new_witnesses) : NULL;
    /* A full nine-field binary COPY row, including length words and field count. */
    const size_t row_bytes = sizeof(int16_t) + 9*sizeof(int32_t) + 3*sizeof(lp_id) +
                             2*sizeof(int64_t) + 3*sizeof(double) + sizeof(int32_t);
    uint64_t grain = lp_db_publish_grain() / row_bytes;
    PublishStats stats[buckets] = {0};
    int lanes=(size_t)writer.ncopy<jobs ? writer.ncopy : (int)jobs;
    int workers=0, cleaners=0;
    uint64_t pages=0;
    double first_clean=HUGE_VAL, last_clean=0.0;
    /* Claim validation reads the committed B-tree keys. It does not depend
     * on draining the trajectory GIN lists. Each lane owns its connection.
     * Alternate work until one kind is exhausted, and join before teardown. */
    size_t paired=claims<partitions ? claims : partitions;
    #pragma omp parallel num_threads(lanes) reduction(+:workers,cleaners,pages) reduction(min:first_clean) reduction(max:last_clean)
    {
        int lane=omp_get_thread_num(), used=0, cleaned=0;
        PGconn *pg=writer.copy[lane];
        #pragma omp for schedule(dynamic,1)
        for (size_t job=0;job<jobs;job++) {
            int pair=job<2*paired;
            int maintenance=pair ? (int)(job%2) : partitions>claims;
            size_t idx=pair ? job/2 : job-paired;
            if(maintenance){
                double start=now();
                if(start<first_clean)first_clean=start;
                pages+=clean_partition(pg,writer.touched_partitions.v+idx);
                last_clean=now();
                cleaned=1;
            }else{
                publish_leaf(pg,(int)idx,use_affected,new_ids,nnew,grain ? grain : 1,&stats[idx]);
                used |= stats[idx].ranges != 0;
            }
        }
        workers+=used;
        cleaners+=cleaned;
    }
    if(partitions){
        writer.touched_partitions.n=0;
        double elapsed=last_clean-first_clean;
        if(load)load->t_index+=elapsed;
        fprintf(stderr,"GIN maintenance: %llu pending pages, %zu partitions, %d workers, %.3f s\n",
                (unsigned long long)pages,partitions,cleaners,elapsed);
    }
    if(!publish)return 0;
    uint64_t expected = writer.restored_pending;
    PublishStats total = {0};
    for (int b = 0; b < buckets; b++) {
        expected += writer.pending_bucket_rows[b];
        total.ranges += stats[b].ranges;
        total.rows += stats[b].rows;
        total.admitted += stats[b].admitted;
        total.indexed += stats[b].indexed;
        if (stats[b].largest > total.largest) total.largest = stats[b].largest;
    }
    fprintf(stderr, "attestation publication: %llu staged, %llu admitted, %llu ranges, "
            "%d range-indexed leaves, %d active writers, largest %llu\n",
            (unsigned long long)total.rows, (unsigned long long)total.admitted,
            (unsigned long long)total.ranges, total.indexed, workers, (unsigned long long)total.largest);
    if (total.rows != expected) {
        fprintf(stderr, "attestation publication: expected %llu observations including restored files\n",
                (unsigned long long)expected);
        exit(1);
    }
    return total.admitted;
}
