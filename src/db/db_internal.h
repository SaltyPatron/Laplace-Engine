#ifndef LAPLACE_DB_INTERNAL_H
#define LAPLACE_DB_INTERNAL_H

#include "engine.h"
#include "read_cache.h"
#include "laplace/tier0.h"
#include "laplace/highway.h"
#include "laplace/geometry.h"
#include <omp.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

typedef struct { lp_id claim, witness, lineage; lp_tally t; double trust; uint8_t has_lineage, dirty, claim_tier; } Series;
struct Fold { lp_strmap *series; lp_vec(size_t) dirty; };
typedef struct { lp_mask lexical; lp_mask256 pmask; uint64_t ann_lo, ann_hi; uint8_t tier,kind,metadata,ann_valid; } Published;
typedef lp_vec(uint32_t) IndexPartitions;
typedef struct {
    PGconn **copy, *series; int ncopy, from_ingest, witness_changed, series_changed, window_index, direct_pending, has_single_witness, has_pending_gin_probe;
    lp_id single_witness;
    uint64_t gin_pending_limit_pages;
    uint64_t pending_bucket_rows[16], restored_pending;
    char (*entity)[96], (*path)[96];
    char delta[96], pending[96], pending_part[16][96], witnesses[96], affected[96];
    lp_idmap *known;
    DbReadCache *presence;
    lp_id db_identity;
    int64_t epoch;
    uint64_t known_budget;
    lp_idmap *registered, *new_witnesses;
    IndexPartitions touched_partitions;
    int counts_unknown;
    FileLoaders *team;
    const char *conninfo;
} Loader;
PGconn *lp_db_lane(Loader *pool,int lane);
void lp_db_collect_indexes(IndexPartitions *parts);

typedef enum {
    FILE_WAIT, FILE_DEDUP, FILE_PREPARE, FILE_OBSERVE, FILE_PERSIST,
    FILE_TRANSFER, FILE_MERGE, FILE_PHASE_COUNT
} FilePhase;
void file_phase(FileLoaders *team, FilePhase phase, int entering);
int db_write_file(Loader *pool, Fold *fold, File *file, LoadStats *delta);

static inline bool binding_point(void *context, const lp_ewkb_span *span){
    double point[4]; if (span->count != 1 || !lp_ewkb_vertex(span, 0, point)) return false;
    lp_coord *coord = context;
    for (unsigned d = 0; d < 4; d++) {
        if (!isfinite(point[d]) || fabs(point[d]) > 1.0) return false;
        coord->m[d] = (int64_t)llrint(point[d] * (double)LP_FIXED_ONE);
    }
    return true;
}

#define active_fold lp_db_active_fold
#define writer lp_db_writer
#define start_loader lp_db_start_loader
#define recorded lp_db_recorded_ids
#define recorded_tier lp_db_recorded_ids_tier
#define flush_series lp_db_flush_series

extern Fold *active_fold;
extern Loader writer;
extern int load_whole;

void start_loader(const char *conninfo, int requested);
uint8_t *recorded(PGconn **pg, int npg, const lp_id *ids, uint64_t n);
uint8_t *recorded_tier(Loader *pool, const lp_id *ids, uint64_t n, int16_t tier);
uint8_t *recorded_files(Loader *pool, const lp_id *ids, size_t count);
void encode_series_rows(lp_copy *copy,const Fold *f,const size_t *indices,size_t n,int commit);
void flush_series(Loader *pool,Fold *f);
uint64_t lp_db_publish_pending(int publish, LoadStats *load);
void lp_db_drain_wave(LoadStats *load);
void series_delta_apply(void);                 /* fold writer.delta into writer.pending (laplace_accumulate_series) */

#endif
