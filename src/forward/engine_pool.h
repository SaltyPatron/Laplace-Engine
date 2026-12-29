#ifndef LAPLACE_ENGINE_POOL_H
#define LAPLACE_ENGINE_POOL_H
#include "engine_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LpLanePool LpLanePool;
typedef enum { LP_INTERACTIVE, LP_TURN, LP_BACKGROUND, LP_CHESS, LP_LANE_CLASSES } LpLaneClass;

LpLanePool *lp_pool_create(unsigned capacity);
int lp_pool_take(LpLanePool *,LpLaneClass,LpEngineCancelled,void *);
void lp_pool_return(LpLanePool *,int);
void lp_pool_inspect(LpLanePool *,LpEnginePoolStatus *);
void lp_pool_close(LpLanePool *);

#ifdef __cplusplus
}
#endif
#endif
