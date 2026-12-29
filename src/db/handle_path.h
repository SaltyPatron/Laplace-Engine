#ifndef LAPLACE_HANDLE_PATH_H
#define LAPLACE_HANDLE_PATH_H

#include "engine.h"
#include <limits.h>

/* Fetch once for the full operand set. Neither projection below performs I/O.
 * Missing, cyclic and over-capacity operands have no usable prefix. */
static inline void lp_handle_prefetch(Reader *rd,const lp_id *ids,size_t n){
    reader_prefetch_closure(rd,ids,n,INT_MAX,LP_SAID_SKIP_DEFAULT);
}
bool lp_handle_scalars(Reader *,const lp_id *,size_t capacity,Ids *);
bool lp_handle_segments(Reader *,const lp_id *,Ids *);
int lp_handle_digit(const lp_id *);
bool lp_handle_alpha(const lp_id *);

#endif
