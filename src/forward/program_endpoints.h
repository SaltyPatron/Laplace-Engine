#pragma once
#include "program_internal.h"

/* Hold paths borrow the binary result until the entire wave is reduced. */
typedef struct { PGresult *owner; Hold *rows; int n; } EndpointRows;
EndpointRows read_endpoints(State *, const lp_id *, int);
void release_endpoint_rows(EndpointRows *);

/* Entries use the ordinal of the sorted holder result. Worker arenas may
 * grow during projection, so publish slices by offset until the barrier. */
typedef struct {
    size_t offset, n;
    int lane, other;
    double confidence, weight;
} Endpoint;
typedef struct {
    Endpoint *rows;
    Ids *arenas;
    int lanes, refused;
} EndpointBatch;
static inline Ids endpoint_tuple(const EndpointBatch *batch, int r){
    const Endpoint *row = &batch->rows[r];
    return (Ids){.v=batch->arenas[row->lane].v+row->offset, .n=row->n};
}
EndpointBatch project_endpoints(State *, const lp_id *, int, const Hold *, int, const int *, int, const char *);
void release_endpoints(EndpointBatch *);
void walk_seed_batch(State *, const lp_id *, int, const Hold *, int, const int *, const EndpointBatch *);
