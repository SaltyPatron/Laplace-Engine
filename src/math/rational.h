#ifndef LAPLACE_RATIONAL_H
#define LAPLACE_RATIONAL_H
#include <stdint.h>
#include <stddef.h>

/* Compile before execution. A caller can check the operator bindings against
 * the selected witnesses without ever interpreting the text as TeX commands. */
enum { MATH_NODES=4096, MATH_DEPTH=96, MATH_INPUT=65536, MATH_RESULT=128 };
typedef enum { LITERAL, VARIABLE, NEGATE, PLUS, MINUS, TIMES, DIVIDE, POWER,
               ROOT, EQ, NEQ, GT, LT, GEQ, LEQ } MathOp;
typedef struct { int64_t n,d; } Rational;
/* real + coefficient * sqrt(radicand), with one square-free radicand. */
typedef struct { Rational real, coefficient; int64_t radicand; } Scalar;
typedef struct {
    MathOp op;
    const char *notation;
    int a,b;
    Scalar value;
} MathNode;
typedef struct {
    MathNode nodes[MATH_NODES];
    int count, result;
    /* Exact source spellings, interned by first occurrence within this formula. */
    char names[MATH_INPUT+1];
    int name_offsets[MATH_NODES], name_count, names_used;
    Rational bindings[MATH_NODES];
    int missing;
    const char *error;
    size_t offset;
} MathProgram;
const char *math_symbol(MathOp op);
int math_compile(MathProgram *, const char *text);
int math_compile_expression(MathProgram *, const char *text);
int math_run(MathProgram *, int argc, char **bindings, char result[MATH_RESULT]);
#endif
