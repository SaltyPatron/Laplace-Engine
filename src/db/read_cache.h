#ifndef LP_DB_READ_CACHE_H
#define LP_DB_READ_CACHE_H
#include "laplace/laplace.h"
#include "libpq-fe.h"

/* Owned by a handle. Lanes may only share validated results under an
 * equivalent MVCC read scope. Returned PGresults are caller-owned. */
typedef struct DbReadCache DbReadCache;
typedef struct {
    DbReadCache *cache;
    lp_id generation;
} DbReadScope;
typedef struct {
    uint64_t hits, misses, path_hits, path_misses, salience_hits, registry_hits, bytes, entries, evictions;
} DbReadMetrics;
DbReadCache *db_cache_new(uint64_t budget);
void db_cache_free(DbReadCache *);
void db_cache_inspect(DbReadCache *,DbReadMetrics *);
void db_cache_bind(PGconn *,DbReadCache *);
DbReadCache *db_cache_bound(PGconn *);
bool db_known_path(DbReadCache *,const lp_id *db_identity,int64_t epoch,const lp_id *,uint8_t tier);
void db_remember_path(DbReadCache *,const lp_id *db_identity,int64_t epoch,const lp_id *,uint8_t tier);
const DbReadScope *db_cache_active(PGconn *);
PGresult *db_cache_lookup(const DbReadScope *,int,int,const char **,const int *,const int *,lp_id *);
void db_cache_store(const DbReadScope *,const lp_id *,PGresult *);
#endif
