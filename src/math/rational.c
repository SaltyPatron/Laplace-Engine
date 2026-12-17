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
static int square_root(int64_t x,int64_t *out){
    int64_t lo=0,hi=INT64_C(1)<<32;
    while(lo<hi){
        int64_t m=(lo+hi)/2;Wide sq=(Wide)m*m;
        if(sq==x){*out=m;return 1;}
        if(sq<x)lo=m+1;else hi=m;
    }
    return 0;
}
static const Rational zero={0,1},one={1,1};
static Scalar scalar(Rational a){return (Scalar){a,zero,0};}
static Rational neg(Rational a){return (Rational){-a.n,a.d};}
static int add(MathProgram *p,Rational a,Rational b,Rational *v){
    return reduce(p,(Wide)a.n*b.d+(Wide)b.n*a.d,(Wide)a.d*b.d,v);
}
static int divide(MathProgram *p,Rational a,Rational b,Rational *v){
    return reduce(p,(Wide)a.n*b.d,(Wide)b.n*a.d,v);
}
/* Split x = outside^2 * inside. Perfect squares use binary search over
 * the full literal range. Bound trial division on non-square inputs. */
static int split_root(MathProgram *p,int64_t x,int64_t *outside,int64_t *inside){
    if(square_root(x,outside)){*inside=1;return 1;}
    if(x>UINT32_MAX)return fail(p,"non-square root component exceeds 32 bits");
    *outside=1;
    for(int64_t i=2;i*i<=x;i+=i==2?1:2){
        while(x%(i*i)==0){x/=i*i;*outside*=i;}
    }
    *inside=x;return 1;
}
static int root(MathProgram *p,Scalar a,Scalar degree,Scalar *out){
    if(degree.radicand || degree.real.n!=2 || degree.real.d!=1)return fail(p,"unsupported root degree");
    if(a.radicand)return fail(p,"nested irrational root");
    if(a.real.n<0)return fail(p,"negative real radicand");
    int64_t m,n,u,v;
    if(!split_root(p,a.real.n,&m,&u) || !split_root(p,a.real.d,&n,&v))return 0;
    if(u==1 && v==1){*out=scalar((Rational){m,n});return 1;}
    /* The reduced numerator and denominator are coprime, so u*v is
     * square-free. sqrt(u/v) = sqrt(u*v)/v. */
    if((Wide)u*v>INT64_MAX)return fail(p,"radicand out of range");
    *out=(Scalar){zero,zero,u*v};
    return reduce(p,m,(Wide)n*v,&out->coefficient);
}
static int field(MathProgram *p,Scalar a,Scalar b,int64_t *d){
    if(a.radicand && b.radicand && a.radicand!=b.radicand)
        return fail(p,"incompatible quadratic fields");
    *d=a.radicand?a.radicand:b.radicand;return 1;
}
static int sum(MathProgram *p,Scalar a,Scalar b,Scalar *out){
    int64_t d;
    if(!field(p,a,b,&d) || !add(p,a.real,b.real,&out->real) ||
       !add(p,a.coefficient,b.coefficient,&out->coefficient))return 0;
    out->radicand=out->coefficient.n?d:0;
    return 1;
}
static int product(MathProgram *p,Scalar a,Scalar b,Scalar *out){
    if(!a.radicand && !b.radicand){
        *out=scalar(zero);return multiply(p,a.real,b.real,&out->real);
    }
    int64_t d;
    Rational ac,bd,ad,bc;
    if(!field(p,a,b,&d) ||
       !multiply(p,a.real,b.real,&ac) ||
       !multiply(p,a.coefficient,b.coefficient,&bd) ||
       !multiply(p,bd,(Rational){d,1},&bd) ||
       !add(p,ac,bd,&out->real) ||
       !multiply(p,a.real,b.coefficient,&ad) ||
       !multiply(p,a.coefficient,b.real,&bc) ||
       !add(p,ad,bc,&out->coefficient))return 0;
    out->radicand=out->coefficient.n?d:0;
    return 1;
}
/* Norm and conjugation stay exact, including in comparisons near zero. */
static int norm(MathProgram *p,Scalar a,Rational *out){
    Rational x,y;
    return multiply(p,a.real,a.real,&x) &&
           multiply(p,a.coefficient,a.coefficient,&y) &&
           multiply(p,y,(Rational){a.radicand,1},&y) &&
           add(p,x,neg(y),out);
}
static int quotient(MathProgram *p,Scalar a,Scalar b,Scalar *out){
    Rational divisor=b.real;
    if(b.radicand){
        if(!norm(p,b,&divisor))return 0;
        b.coefficient=neg(b.coefficient);
        if(!product(p,a,b,&a))return 0;
    }
    out->radicand=a.radicand;
    return divide(p,a.real,divisor,&out->real) &&
           divide(p,a.coefficient,divisor,&out->coefficient);
}
static int power(MathProgram *p,Scalar a,Scalar b,Scalar *out){
    if(b.radicand || b.real.d!=1)return fail(p,"nonintegral exponent");
    int64_t n=b.real.n;
    if(!a.real.n && !a.radicand && !n)return fail(p,"undefined zero to zero power");
    if(n<0){if(!quotient(p,scalar(one),a,&a))return 0;n=-n;}
    *out=scalar(one);
    for(;n;n>>=1){
        if((n&1) && !product(p,*out,a,out))return 0;
        if(n>1 && !product(p,a,a,&a))return 0;
    }
    return 1;
}
static Scalar negative(Scalar a){
    return (Scalar){neg(a.real),neg(a.coefficient),a.radicand};
}
static int compare(MathProgram *p,Scalar a,Scalar b,int *order){
    if(!a.radicand && !b.radicand){
        Wide l=(Wide)a.real.n*b.real.d,r=(Wide)b.real.n*a.real.d;
        *order=(l>r)-(l<r);return 1;
    }
    Scalar diff;
    if(!sum(p,a,negative(b),&diff))return 0;
    int64_t x=diff.real.n,y=diff.coefficient.n;
    if(!y)*order=(x>0)-(x<0);
    else if(!x || (x<0)==(y<0))*order=y<0?-1:1;
    else{
        Rational magnitude;
        if(!norm(p,diff,&magnitude))return 0;
        *order=(magnitude.n>0?1:-1)*(x>0?1:-1);
    }
    return 1;
}
static void fraction(char buf[48],Rational a){
    if(a.d==1)snprintf(buf,48,"%" PRId64,a.n);
    else snprintf(buf,48,"%" PRId64 "/%" PRId64,a.n,a.d);
}
static void render(Scalar a,char result[MATH_RESULT]){
    if(!a.radicand){fraction(result,a.real);return;}
    char x[48]="",y[48]="";
    Rational c=a.coefficient;
    if(a.real.n)fraction(x,a.real);
    if(c.n<0)c=neg(c);
    if(c.n!=1 || c.d!=1)fraction(y,c);
    snprintf(result,MATH_RESULT,"%s%s%s%ssqrt(%" PRId64 ")",x,
             a.coefficient.n<0?"-":a.real.n?"+":"",y,*y?"*":"",a.radicand);
}
static int decimal_digits(const char **s,int64_t *n){
    const char *start=*s;*n=0;
    for(;**s>='0' && **s<='9';++*s){
        int d=**s-'0';if(*n>(INT64_MAX-d)/10)return 0;
        *n=*n*10+d;
    }
    return *s!=start;
}
static int bind_inputs(MathProgram *p,int argc,char **bindings){
    for(int i=0;i<argc;i++){
        const char *s=bindings[i],*eq=strchr(s,'=');
        if(!eq || eq==s)return fail(p,"binding must be name=integer or name=numerator/denominator");
        int k=0;
        for(;k<p->name_count;k++){
            const char *name=p->names+p->name_offsets[k];
            if(strlen(name)==(size_t)(eq-s) && !memcmp(name,s,(size_t)(eq-s)))break;
        }
        if(k==p->name_count)return fail(p,"unused binding");
        if(p->bindings[k].d)return fail(p,"duplicate binding");
        s=eq+1;
        int negated=*s=='-';if(negated)s++;
        int64_t n,d=1;
        if(!decimal_digits(&s,&n))return fail(p,"invalid binding");
        if(*s=='/'){s++;if(!decimal_digits(&s,&d))return fail(p,"invalid denominator");}
        if(*s)return fail(p,"unexpected binding suffix");
        if(!reduce(p,negated?-n:n,d,&p->bindings[k]))return 0;
    }
    for(int k=0;k<p->name_count;k++)if(!p->bindings[k].d)p->missing++;
    return p->missing?fail(p,"unbound variable"):1;
}
int math_run(MathProgram *p,int argc,char **bindings,char result[MATH_RESULT]){
    result[0]=0;
    if(p->error || !p->count)return 0;
    memset(p->bindings,0,sizeof(Rational)*(size_t)p->name_count);
    p->missing=0;
    if(!bind_inputs(p,argc,bindings))return 0;
    for(int i=0;i<p->count;i++){
        MathNode *x=p->nodes+i;
        if(x->op==LITERAL)continue;
        if(x->op==VARIABLE){x->value=scalar(p->bindings[x->a]);continue;}
        Scalar a=p->nodes[x->a].value,b=x->b<0?scalar(zero):p->nodes[x->b].value;
        Scalar *v=&x->value;
        switch(x->op){
        case NEGATE:*v=negative(a);break;
        case PLUS:case MINUS:if(!sum(p,a,x->op==PLUS?b:negative(b),v))return 0;break;
        case TIMES:if(!product(p,a,b,v))return 0;break;
        case DIVIDE:if(!quotient(p,a,b,v))return 0;break;
        case POWER:if(!power(p,a,b,v))return 0;break;
        case ROOT:if(!root(p,a,b,v))return 0;break;
        case EQ:case NEQ:case GT:case LT:case GEQ:case LEQ:{
            int c;
            if(!compare(p,a,b,&c))return 0;
            int yes=x->op==EQ?c==0:x->op==NEQ?c!=0:x->op==GT?c>0:x->op==LT?c<0:x->op==GEQ?c>=0:c<=0;
            *v=scalar((Rational){yes,1});break;}
        default:return fail(p,"unknown operation");
        }
    }
    MathNode *last=&p->nodes[p->result];
    if(last->op>=EQ)strcpy(result,last->value.real.n?"true":"false");
    else render(last->value,result);
    return 1;
}
