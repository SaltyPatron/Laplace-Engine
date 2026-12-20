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

uint64_t lp_db_publish_pending(int use_affected, const lp_id *new_ids, size_t nnew){
    /* A full nine-field binary COPY row, including length words and field count. */
    const size_t row_bytes = sizeof(int16_t) + 9*sizeof(int32_t) + 3*sizeof(lp_id) +
                             2*sizeof(int64_t) + 3*sizeof(double) + sizeof(int32_t);
    uint64_t grain = lp_db_publish_grain() / row_bytes;
    PublishStats stats[buckets] = {0};
    int lanes = writer.ncopy < buckets ? writer.ncopy : buckets;
    int workers = 0;
    #pragma omp parallel num_threads(lanes) reduction(+:workers)
    {
        int lane = omp_get_thread_num(), used = 0;
        #pragma omp for schedule(dynamic,1)
        for (int b = 0; b < buckets; b++) {
            publish_leaf(writer.copy[lane], b, use_affected, new_ids, nnew, grain ? grain : 1, &stats[b]);
            used |= stats[b].ranges != 0;
        }
        workers += used;
    }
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
