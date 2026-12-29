#ifndef LAPLACE_ENGINE_ABI_READS_H
#define LAPLACE_ENGINE_ABI_READS_H

#include "engine_abi.h"
#include "engine_pool.h"
#include <libpq-fe.h>
#include <stdio.h>

bool lp_engine_read_channel(FILE *,char **,size_t *);
/* Copy both selectors from the same checked transitive firmware image. */
int lp_engine_read_selectors(LpEngineHandle *,const char *,lp_id *,const char *,lp_idmap *,char *,size_t);

/* Hold one snapshot through selection, prefetch and final rendering. */
typedef int (*LpPageRead)(PGconn *,void *,char *,size_t);
int32_t lp_engine_write_page(LpEngineHandle *,LpEngineCancelled,void *,LpPageRead,void *,bool,char *,size_t);
int32_t lp_engine_local_page(LpEngineHandle *,LpEngineCancelled,void *,LpPageRead,void *,char *,size_t);
int32_t lp_engine_lane_page(LpLaneClass,LpEngineHandle *,const LpEngineAuthorityScope *,
    const char *,LpEngineCancelled,void *,LpPageRead,void *,char *,size_t);
int32_t lp_engine_evidence_page(LpLaneClass,LpEngineHandle *,const LpEngineAuthorityScope *,
    const char *,LpEngineCancelled,void *,LpPageRead,void *,bool,char *,size_t);
int32_t lp_engine_read_page(LpEngineHandle *,const LpEngineAuthorityScope *,
    const char *,LpEngineCancelled,void *,LpPageRead,void *,char *,size_t);

int lp_engine_players_snapshot(PGconn *,const LpEngineRosterQuery *,LpEnginePlayer **,int32_t *,char *,size_t);
int lp_engine_web_snapshot(PGconn *,const LpEngineWebQuery *,LpEngineEdge **,int32_t *,char *,size_t);
#endif
