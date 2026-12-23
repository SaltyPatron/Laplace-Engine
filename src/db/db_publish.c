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

typedef struct {
    int kind; /* 0 = range publish, 1 = GIN partition cleanup */
    int bucket;
    uint64_t r, ranges;
    uint32_t partition;
    uint64_t rows, admitted;
} PublishJob;

static void publish_range_job(PGconn *pg, PublishJob *job, int use_affected, const lp_id *new_ids, size_t nnew){
    const char *leaf = writer.pending_part[job->bucket];
    if (PQtransactionStatus(pg) != PQTRANS_IDLE) db_tx(pg, LP_SQL_TX_COMMIT);
    uint64_t span = UINT64_C(1) << 60;
    uint64_t base = (uint64_t)job->bucket * span;
    uint64_t stride = span / job->ranges;
    lp_id lo = {0}, hi = {0};
    Args a = {0};
    arg_text(&a, leaf);
    if (use_affected) arg_text(&a, leaf); else arg_null(&a);
    if (nnew) arg_ids(&a, new_ids, nnew); else arg_null(&a);
    arg_i32(&a, 1 << job->bucket);
    if (writer.has_single_witness) arg_id(&a, &writer.single_witness); else arg_null(&a);
    if (job->r) { lp_put_be(lo.b, base + job->r * stride, 8); arg_id(&a, &lo); }
    else arg_null(&a);
    if (job->r + 1 < job->ranges) { lp_put_be(hi.b, base + (job->r + 1) * stride, 8); arg_id(&a, &hi); }
    else arg_null(&a);
    PGresult *q = db_call(pg, LP_SQL_STAGE_PUBLISH_ATTESTATIONS_RANGE, &a);
    args_free(&a);
    if (!q || PQntuples(q) != 1 || PQnfields(q) != 3 || PQgetlength(q,0,0) != 8 ||
        PQgetlength(q,0,1) != 8 || PQgetlength(q,0,2) != 8 || col_i64(q,0,2) < 0) {
        fprintf(stderr, "attestation publication: invalid result for %s\n", leaf);
        exit(1);
    }
    job->admitted = (uint64_t)col_i64(q,0,0);
    job->rows = (uint64_t)col_i64(q,0,2);
    PQclear(q);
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
    int use_affected=writer.series_changed || writer.witness_changed;
    size_t nnew=publish ? lp_idmap_count(writer.new_witnesses) : 0;
    const lp_id *new_ids=nnew ? lp_idmap_keys(writer.new_witnesses) : NULL;
    /* A full nine-field binary COPY row, including length words and field count. */
    const size_t row_bytes = sizeof(int16_t) + 9*sizeof(int32_t) + 3*sizeof(lp_id) +
                             2*sizeof(int64_t) + 3*sizeof(double) + sizeof(int32_t);
    uint64_t grain = lp_db_publish_grain() / row_bytes;
    if (!grain) grain = 1;

    uint64_t bucket_ranges[buckets] = {0};
    uint64_t max_ranges = 0;
    size_t range_jobs = 0;
    if (publish) {
        uint64_t span = UINT64_C(1) << 60;
        for (int b = 0; b < buckets; b++) {
            uint64_t copied = writer.pending_bucket_rows[b];
            if (!copied && !writer.restored_pending) continue;
            uint64_t estimated = copied + writer.restored_pending / buckets;
            uint64_t ranges = estimated ? 1 + (estimated - 1) / grain : 1;
            if (ranges > span) { fputs("publication range count exceeds prefix width\n",stderr); exit(1); }
            bucket_ranges[b] = ranges;
            if (ranges > max_ranges) max_ranges = ranges;
            range_jobs += (size_t)ranges;
        }
    }
    size_t njobs = range_jobs + partitions;
    if (!njobs) return 0;

    PublishJob *queue = calloc(njobs, sizeof *queue);
    if (!queue) { perror("publication job queue"); exit(1); }
    /* Interleave GIN partition cleanups and round-robin across buckets so
     * concurrent lanes target disjoint first-byte lock buckets (0..255). */
    size_t qi = 0, pi = 0;
    for (uint64_t r = 0; r < max_ranges; r++) {
        for (int b = 0; b < buckets; b++) {
            if (r < bucket_ranges[b]) {
                queue[qi++] = (PublishJob){ .kind = 0, .bucket = b, .r = r, .ranges = bucket_ranges[b] };
                if (pi < partitions)
                    queue[qi++] = (PublishJob){ .kind = 1, .partition = writer.touched_partitions.v[pi++] };
            }
        }
    }
    while (pi < partitions)
        queue[qi++] = (PublishJob){ .kind = 1, .partition = writer.touched_partitions.v[pi++] };

    PublishStats stats[buckets] = {0};
    for (int b = 0; b < buckets; b++) stats[b].indexed = bucket_ranges[b] > 1;
    int lanes=(size_t)writer.ncopy<njobs ? writer.ncopy : (int)njobs;
    int workers=0, cleaners=0;
    uint64_t pages=0;
    double first_clean=HUGE_VAL, last_clean=0.0;
    #pragma omp parallel num_threads(lanes) reduction(+:workers,cleaners,pages) reduction(min:first_clean) reduction(max:last_clean)
    {
        int lane=omp_get_thread_num(), used=0, cleaned=0;
        PGconn *pg=writer.copy[lane];
        #pragma omp for schedule(dynamic,1)
        for (size_t j = 0; j < njobs; j++) {
            if (queue[j].kind == 1) {
                double start=now();
                if(start<first_clean)first_clean=start;
                pages+=clean_partition(pg,&queue[j].partition);
                last_clean=now();
                cleaned=1;
            } else {
                publish_range_job(pg,&queue[j],use_affected,new_ids,nnew);
                used=1;
            }
        }
        workers+=used;
        cleaners+=cleaned;
    }
    for (size_t j = 0; j < njobs; j++) {
        if (queue[j].kind != 0) continue;
        PublishStats *s = &stats[queue[j].bucket];
        s->admitted += queue[j].admitted;
        s->rows += queue[j].rows;
        if (queue[j].rows > s->largest) s->largest = queue[j].rows;
        s->ranges++;
    }
    free(queue);
    if (publish) {
        for (int b = 0; b < buckets; b++) {
            uint64_t copied = writer.pending_bucket_rows[b];
            if (!copied && !writer.restored_pending) continue;
            if (stats[b].rows < copied || (!writer.restored_pending && stats[b].rows != copied)) {
                fprintf(stderr, "attestation publication: %s read %llu staged rows for %llu copied\n",
                        writer.pending_part[b], (unsigned long long)stats[b].rows, (unsigned long long)copied);
                exit(1);
            }
        }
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
