#ifndef LAPLACE_ENGINE_ABI_READS_H
#define LAPLACE_ENGINE_ABI_READS_H

#include "engine_abi.h"
#include <libpq-fe.h>

/* Hold one snapshot through selection, prefetch and final rendering. */
typedef int (*LpPageRead)(PGconn *,void *,char *,size_t);
int32_t lp_engine_read_page(LpEngineHandle *,const LpEngineAuthorityScope *,
    const char *,LpEngineCancelled,void *,LpPageRead,void *,char *,size_t);

#endif
