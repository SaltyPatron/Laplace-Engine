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
    int kind; /* 0 = range publish, 1 = GIN index cleanup, 2 = GIN partition cleanup */
    int bucket;
    uint64_t r, ranges;
    uint32_t target_oid;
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

static uint64_t clean_gin_index(PGconn *pg, uint32_t index_oid){
    Args input={0};
    arg_oid(&input, index_oid);
    PGresult *q=db_call(pg,LP_SQL_CLEAN_PENDING_LIST,&input);
    if(!q || PQntuples(q)!=1 || PQnfields(q)!=1 || PQgetisnull(q,0,0) ||
       PQgetlength(q,0,0)!=8 || col_i64(q,0,0)<0){
        fputs("publication: invalid GIN index cleanup count\n",stderr);
        exit(1);
    }
    uint64_t pages=(uint64_t)col_i64(q,0,0);
    PQclear(q);
    args_free(&input);
    return pages;
}

void lp_db_drain_hot_gin(LoadStats *load){
    if (!writer.window_index || !writer.has_pending_gin_probe ||
        !writer.touched_partitions.n || !writer.gin_pending_limit_pages) return;
    uint64_t trigger = (writer.gin_pending_limit_pages * 3u) / 4u;
    if (trigger < 512u) trigger = 512u;
    uint64_t floor = writer.gin_pending_limit_pages / 2u;
    if (floor < 256u) floor = 256u;
    if (floor > trigger) floor = trigger;
    Args a = {0};
    arg_oid_array(&a, writer.touched_partitions.v, writer.touched_partitions.n);
    arg_i32(&a, (int32_t)(floor > (uint64_t)INT32_MAX ? INT32_MAX : floor));
    PGresult *q = db_call(writer.copy[0], LP_SQL_PENDING_GIN_INDEXES, &a);
    args_free(&a);
    int n = PQntuples(q);
    if (n <= 0 || PQgetisnull(q, 0, 1) || (uint64_t)col_i64(q, 0, 1) < trigger) {
        PQclear(q);
        return;
    }
    IndexPartitions hot = {0};
    for (int r = 0; r < n; r++) {
        if (!PQgetisnull(q, r, 0) && PQgetlength(q, r, 0) == 4)
            lp_push(&hot, (uint32_t)lp_be((const uint8_t *)PQgetvalue(q, r, 0), 4));
    }
    PQclear(q);
    if (!hot.n) { lp_vec_free(&hot); return; }
    int lanes = (size_t)writer.ncopy < hot.n ? writer.ncopy : (int)hot.n;
    if (lanes < 1) lanes = 1;
    int cleaners = 0;
    uint64_t pages = 0;
    double start = now();
    #pragma omp parallel num_threads(lanes) reduction(+:cleaners,pages)
    {
        int lane = omp_get_thread_num(), cleaned = 0;
        PGconn *pg = lp_db_lane(&writer,lane);
        #pragma omp for schedule(dynamic,1)
        for (size_t j = 0; j < hot.n; j++) {
            pages += clean_gin_index(pg, hot.v[j]);
            cleaned = 1;
        }
        cleaners += cleaned;
    }
    double elapsed = now() - start;
    if (load) load->t_index += elapsed;
    fprintf(stderr, "GIN window maintenance: %llu pending pages, %zu indexes, %d workers, %.3f s\n",
            (unsigned long long)pages, hot.n, cleaners, elapsed);
    fflush(stderr);
    lp_vec_free(&hot);
}

static void finish_gin_maintenance(LoadStats *load, size_t partitions, uint64_t pages,
                                   int cleaners, double elapsed){
    if(!partitions)return;
    writer.touched_partitions.n=0;
    if(load)load->t_index+=elapsed;
    fprintf(stderr,"GIN maintenance: %llu pending pages, %zu partitions, %d workers, %.3f s\n",
            (unsigned long long)pages,partitions,cleaners,elapsed);
}

uint64_t lp_db_publish_pending(int publish, LoadStats *load){
    size_t partitions=writer.window_index ? writer.touched_partitions.n : 0;
    /* Fan out GIN cleanup per individual index OID ordered by pending_pages DESC
     * (when laplace_pending_gin_indexes is available, skipping 0-pending indexes
     * so every writer lane drains real pending work immediately in parallel). */
    IndexPartitions gin_indexes = {0};
    int used_pending_probe = 0;
    if (partitions) {
        if (writer.has_pending_gin_probe) {
            Args ga = {0};
            arg_oid_array(&ga, writer.touched_partitions.v, partitions);
            arg_i32(&ga, 1);
            PGresult *gq = db_call(writer.series, LP_SQL_PENDING_GIN_INDEXES, &ga);
            args_free(&ga);
            for (int r = 0; r < PQntuples(gq); r++) {
                if (!PQgetisnull(gq, r, 0) && PQgetlength(gq, r, 0) == 4)
                    lp_push(&gin_indexes, (uint32_t)lp_be((const uint8_t *)PQgetvalue(gq, r, 0), 4));
            }
            PQclear(gq);
            used_pending_probe = 1;
        } else {
            Args ga = {0};
            arg_oid_array(&ga, writer.touched_partitions.v, partitions);
            PGresult *gq = db_call(writer.series, LP_SQL_PARTITION_GIN_INDEXES, &ga);
            args_free(&ga);
            for (int r = 0; r < PQntuples(gq); r++) {
                if (!PQgetisnull(gq, r, 0) && PQgetlength(gq, r, 0) == 4)
                    lp_push(&gin_indexes, (uint32_t)lp_be((const uint8_t *)PQgetvalue(gq, r, 0), 4));
            }
            PQclear(gq);
        }
    }
    size_t clean_jobs = used_pending_probe ? gin_indexes.n : (gin_indexes.n ? gin_indexes.n : partitions);
    int clean_kind = (used_pending_probe || gin_indexes.n) ? 1 : 2;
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
    size_t njobs = range_jobs + clean_jobs;
    if (!njobs) {
        finish_gin_maintenance(load,partitions,0,0,0.0);
        lp_vec_free(&gin_indexes);
        return 0;
    }

    PublishJob *queue = calloc(njobs, sizeof *queue);
    if (!queue) { perror("publication job queue"); exit(1); }
    /* Launch largest GIN index drains first alongside attestation range buckets
     * so long-tail GIN merges overlap completely with attestation publication. */
    size_t qi = 0, pi = 0;
    while (pi < clean_jobs && pi < (size_t)writer.ncopy) {
        uint32_t oid = clean_kind == 1 ? gin_indexes.v[pi] : writer.touched_partitions.v[pi];
        queue[qi++] = (PublishJob){ .kind = clean_kind, .target_oid = oid };
        pi++;
    }
    for (uint64_t r = 0; r < max_ranges; r++) {
        for (int b = 0; b < buckets; b++) {
            if (r < bucket_ranges[b]) {
                queue[qi++] = (PublishJob){ .kind = 0, .bucket = b, .r = r, .ranges = bucket_ranges[b] };
                if (pi < clean_jobs) {
                    uint32_t oid = clean_kind == 1 ? gin_indexes.v[pi] : writer.touched_partitions.v[pi];
                    queue[qi++] = (PublishJob){ .kind = clean_kind, .target_oid = oid };
                    pi++;
                }
            }
        }
    }
    while (pi < clean_jobs) {
        uint32_t oid = clean_kind == 1 ? gin_indexes.v[pi] : writer.touched_partitions.v[pi];
        queue[qi++] = (PublishJob){ .kind = clean_kind, .target_oid = oid };
        pi++;
    }
    lp_vec_free(&gin_indexes);

    PublishStats stats[buckets] = {0};
    for (int b = 0; b < buckets; b++) stats[b].indexed = bucket_ranges[b] > 1;
    int lanes=(size_t)writer.ncopy<njobs ? writer.ncopy : (int)njobs;
    int workers=0, cleaners=0;
    uint64_t pages=0;
    double first_clean=HUGE_VAL, last_clean=0.0;
    #pragma omp parallel num_threads(lanes) reduction(+:workers,cleaners,pages) reduction(min:first_clean) reduction(max:last_clean)
    {
        int lane=omp_get_thread_num(), used=0, cleaned=0;
        PGconn *pg=lp_db_lane(&writer,lane);
        #pragma omp for schedule(dynamic,1)
        for (size_t j = 0; j < njobs; j++) {
            if (queue[j].kind == 1 || queue[j].kind == 2) {
                double start=now();
                if(start<first_clean)first_clean=start;
                pages += queue[j].kind == 1
                    ? clean_gin_index(pg, queue[j].target_oid)
                    : clean_partition(pg, &queue[j].target_oid);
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
    finish_gin_maintenance(load,partitions,pages,cleaners,cleaners ? last_clean-first_clean : 0.0);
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
    if (use_affected && total.rows > 0) {
        if (PQtransactionStatus(writer.series) == PQTRANS_IDLE)
            db_tx(writer.series, LP_SQL_TX_BEGIN_RC);
        Args ra = {0};
        arg_text(&ra, writer.pending);
        PGresult *rq = db_call(writer.series, LP_SQL_ATTEST_RIVALRY_STAGE, &ra);
        args_free(&ra);
        if (!rq || PQntuples(rq) != 1 || PQgetisnull(rq, 0, 0)) {
            if (rq) PQclear(rq);
            fputs("attestation publication: rivalry slot reconciliation failed\n", stderr);
            exit(1);
        }
        PQclear(rq);
        db_tx(writer.series, LP_SQL_TX_COMMIT);
    }
    return total.admitted;
}
