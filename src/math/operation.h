#ifndef LAPLACE_OPERATION_H
#define LAPLACE_OPERATION_H
#include "laplace/laplace.h"
#include "rational.h"
typedef struct { lp_id symbol,token,label,spelling,name; } MathBinding;
MathBinding math_binding(lp_text *,const MathNode *,lp_id,lp_id);
#endif
