/* Exact rationals with symmetric signed 63-bit magnitudes. Products of two
 * reduced components and their sum fit signed 128 bits. Reduce BEFORE narrowing. */
#include "rational.h"
#include <stdio.h>
#include <string.h>
#include <inttypes.h>

const char *math_symbol(MathOp op){
    static const char *const names[]={NULL,NULL,"arith1#unary_minus","arith1#plus",
        "arith1#minus","arith1#times","arith1#divide","arith1#power","arith1#root",
        "relation1#eq","relation1#neq","relation1#gt","relation1#lt","relation1#geq","relation1#leq"};
    return names[op];
}
typedef __int128 Wide;
static int fail(MathProgram *p,const char *s){p->error=s;return 0;}
static int reduce(MathProgram *p, Wide n, Wide d, Rational *out){
    if(!d)return fail(p,"division by zero");
    if(d<0){n=-n;d=-d;}
    if(!n){*out=(Rational){0,1};return 1;}
    /* Binary GCD also avoids a compiler-runtime dependency on 128-bit remainder. */
    Wide a=n<0?-n:n, b=d;
    unsigned common=0;
    while(!((a|b)&1)){a>>=1;b>>=1;common++;}
    while(!(a&1))a>>=1;
    do{
        while(!(b&1))b>>=1;
        if(a>b){Wide t=a;a=b;b=t;}
        b-=a;
    }while(b);
    a<<=common;
    n/=a;d/=a;
    if(n < -INT64_MAX || n > INT64_MAX || d > INT64_MAX)return fail(p,"rational out of range");
    *out=(Rational){(int64_t)n,(int64_t)d};return 1;
}
static int multiply(MathProgram *p,Rational a,Rational b,Rational *out){
    return reduce(p,(Wide)a.n*b.n,(Wide)a.d*b.d,out);
}
static int power(MathProgram *p,Rational a,Rational b,Rational *out){
    if(b.d!=1)return fail(p,"nonintegral exponent");
    if(!a.n && !b.n)return fail(p,"undefined zero to zero power");
    int64_t n=b.n;
    if(n<0){if(!reduce(p,a.d,a.n,&a))return 0;n=-n;}
    *out=(Rational){1,1};
    for(;n;n>>=1){
        if((n&1) && !multiply(p,*out,a,out))return 0;
        if(n>1 && !multiply(p,a,a,&a))return 0;
    }
    return 1;
}
static int square_root(int64_t x,int64_t *out){
    int64_t lo=0,hi=INT64_C(1)<<32;
    while(lo<hi){
        int64_t m=(lo+hi)/2;Wide sq=(Wide)m*m;
        if(sq==x){*out=m;return 1;}
        if(sq<x)lo=m+1;else hi=m;
    }
    return 0;
}
static int decimal_digits(const char **s,int64_t *n){
    const char *start=*s;*n=0;
    for(;**s>='0' && **s<='9';++*s){
        int d=**s-'0';if(*n>(INT64_MAX-d)/10)return 0;
        *n=*n*10+d;
    }
    return *s!=start;
}
static int ascii_variable(char c){return (c>='a' && c<='z') || (c>='A' && c<='Z');}
int math_run(MathProgram *p,int argc,char **bindings,char result[64]){
    result[0]=0;
    if(p->error || !p->count)return 0;
    Rational vars[128]={{0}};unsigned char used[128]={0};
    for(int i=0;i<argc;i++){
        const char *s=bindings[i];
        if(!ascii_variable(*s) || s[1]!='=')return fail(p,"binding must be letter=integer or letter=numerator/denominator");
        int k=(unsigned char)*s;s+=2;
        if(vars[k].d)return fail(p,"duplicate binding");
        int neg=*s=='-';if(neg)s++;
        int64_t n,d=1;
        if(!decimal_digits(&s,&n))return fail(p,"invalid binding");
        if(*s=='/'){s++;if(!decimal_digits(&s,&d))return fail(p,"invalid denominator");}
        if(*s)return fail(p,"unexpected binding suffix");
        if(!reduce(p,neg?-n:n,d,&vars[k]))return 0;
    }
    for(int i=0;i<p->count;i++){
        MathNode *x=p->nodes+i;
        if(x->op==LITERAL)continue;
        if(x->op==VARIABLE){
            if(!vars[x->a].d)return fail(p,"unbound variable");
            used[x->a]=1;x->value=vars[x->a];continue;
        }
        Rational a=p->nodes[x->a].value,b=x->b<0?(Rational){0,1}:p->nodes[x->b].value;
        Rational *v=&x->value;
        Wide l=(Wide)a.n*b.d,r=(Wide)b.n*a.d,d=(Wide)a.d*b.d;
        switch(x->op){
        case NEGATE:*v=(Rational){-a.n,a.d};break;
        case PLUS:case MINUS:if(!reduce(p,x->op==PLUS?l+r:l-r,d,v))return 0;break;
        case TIMES:if(!multiply(p,a,b,v))return 0;break;
        case DIVIDE:if(!reduce(p,l,r,v))return 0;break;
        case POWER:if(!power(p,a,b,v))return 0;break;
        case ROOT:
            if(a.n<0 || !square_root(a.n,&v->n) || !square_root(a.d,&v->d))
                return fail(p,"no exact rational square root");
            break;
        case EQ:case NEQ:case GT:case LT:case GEQ:case LEQ:{
            int yes=x->op==EQ?l==r:x->op==NEQ?l!=r:x->op==GT?l>r:x->op==LT?l<r:x->op==GEQ?l>=r:l<=r;
            *v=(Rational){yes,1};break;}
        default:return fail(p,"unknown operation");
        }
    }
    for(int i=0;i<128;i++)if(vars[i].d && !used[i])return fail(p,"unused binding");
    MathNode *last=&p->nodes[p->result];
    if(last->op>=EQ)strcpy(result,last->value.n?"true":"false");
    else if(last->value.d==1)snprintf(result,64,"%" PRId64,last->value.n);
    else snprintf(result,64,"%" PRId64 "/%" PRId64,last->value.n,last->value.d);
    return 1;
}
