#ifndef LAPLACE_RATIONAL_H
#define LAPLACE_RATIONAL_H
#include <stdint.h>
#include <stddef.h>

/* Compile before execution. A caller can check the operator bindings against
 * the selected witnesses without ever interpreting the text as TeX commands. */
enum { MATH_NODES=4096, MATH_DEPTH=96, MATH_INPUT=65536 };
typedef enum { LITERAL, VARIABLE, NEGATE, PLUS, MINUS, TIMES, DIVIDE, POWER,
               ROOT, EQ, NEQ, GT, LT, GEQ, LEQ } MathOp;
typedef struct { int64_t n,d; } Rational;
typedef struct {
    MathOp op;
    const char *notation;
    int a,b;
    Rational value;
} MathNode;
typedef struct {
    MathNode nodes[MATH_NODES];
    int count, result;
    const char *error;
    size_t offset;
} MathProgram;
const char *math_symbol(MathOp op);
int math_compile(MathProgram *, const char *text);
int math_run(MathProgram *, int argc, char **bindings, char result[64]);
#endif
