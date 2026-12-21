/* A closed grammar for exact scalar expressions in stored LaTeX formulas.
 * Macro expansion, arbitrary control sequences and TeX execution are absent.
 * Emit operator occurrences in postorder, preserving the spelling for evidence. */
#include "rational.h"
#include <string.h>
typedef struct { MathProgram *p;const char *cursor; } Parser;
static int reject(Parser *s,const char *why){
    if(!s->p->error)s->p->error=why;
    return -1;
}
static int digit(char c){return c>='0' && c<='9';}
static int letter(char c){return (c>='a' && c<='z') || (c>='A' && c<='Z');}
static char peek(Parser *s){
    s->cursor+=strspn(s->cursor," \n\t\r");
    return *s->cursor;
}
static int take(Parser *s,const char *token){
    peek(s);
    size_t n=strlen(token);
    if(strncmp(s->cursor,token,n))return 0;
    if(token[0]=='\\' && letter(token[n-1]) && letter(s->cursor[n]))return 0;
    s->cursor+=n;return 1;
}
static int emit(Parser *s,MathOp op,const char *t,int a,int b,Rational q){
    if(s->p->count==MATH_NODES)return reject(s,"too many instructions");
    int i=s->p->count++;
    s->p->nodes[i]=(MathNode){.op=op,.notation=t,.a=a,.b=b,.value={q,{0,1},0}};
    return i;
}
static int apply(Parser *s,MathOp op,const char *t,int a,int b){
    return emit(s,op,t,a,b,(Rational){0,1});
}
static int expr(Parser *,int);
static int group(Parser *s,int depth,const char *end){
    if(depth>=MATH_DEPTH)return reject(s,"nesting limit");
    int v=expr(s,depth+1);
    if(v<0 || !take(s,end))return reject(s,"unclosed or unsupported group");
    return v;
}
static int variable(Parser *s,int indexed){
    const char *start=s->cursor++;
    /* A subscript here is a literal part of the binding name. Never evaluate
     * an index, identify x_i with x_{i}, or consume a second TeX argument. */
    if(indexed && *s->cursor=='_'){
        s->cursor++;
        int braces=*s->cursor=='{';
        if(braces)s->cursor++;
        if(letter(*s->cursor))s->cursor++;
        else if(digit(*s->cursor)){
            do{s->cursor++;}while(braces && digit(*s->cursor));
        }else return reject(s,"expected literal index");
        if(braces){
            if(*s->cursor!='}')return reject(s,"unsupported index expression");
            s->cursor++;
        }
    }
    MathProgram *p=s->p;
    size_t len=(size_t)(s->cursor-start);
    int key=0;
    for(;key<p->name_count;key++){
        const char *name=p->names+p->name_offsets[key];
        if(strlen(name)==len && !memcmp(name,start,len))break;
    }
    if(key==p->name_count){
        if(key==MATH_NODES || len+1>sizeof(p->names)-p->names_used)
            return reject(s,"too many binding names");
        p->name_offsets[p->name_count++]=p->names_used;
        memcpy(p->names+p->names_used,start,len);
        p->names_used+=(int)len+1;
    }
    return emit(s,VARIABLE,NULL,key,-1,(Rational){0,1});
}
static int argument(Parser *s,int depth){
    if(take(s,"{"))return group(s,depth,"}");
    if(digit(peek(s)))return emit(s,LITERAL,NULL,-1,-1,(Rational){*s->cursor++-'0',1});
    if(letter(peek(s)))return variable(s,0);
    return reject(s,"expected single token or braced argument");
}
static int number(Parser *s){
    int64_t n=0,d=1;int dot=0;
    while(digit(*s->cursor) || (*s->cursor=='.' && !dot)){
        if(*s->cursor=='.'){
            dot=1;s->cursor++;
            if(!digit(*s->cursor))return reject(s,"incomplete decimal");
            continue;
        }
        int c=*s->cursor++-'0';
        if(n>(INT64_MAX-c)/10 || (dot && d>INT64_MAX/10))return reject(s,"literal out of range");
        n=n*10+c;if(dot)d*=10;
    }
    for(int factor=2;factor<=5;factor+=3)while(!(n%factor) && !(d%factor)){n/=factor;d/=factor;}
    return emit(s,LITERAL,NULL,-1,-1,(Rational){n,d});
}
static int atom(Parser *s,int depth){
    if(digit(peek(s)) || peek(s)=='.')return number(s);
    if(letter(peek(s)))return variable(s,1);
    if(take(s,"("))return group(s,depth,")");
    if(take(s,"\\left")){
        if(!take(s,"("))return reject(s,"unsupported delimiter");
        int a=group(s,depth,"\\right");
        return a>=0 && take(s,")")?a:reject(s,"unpaired delimiter");
    }
    if(take(s,"\\sqrt")){
        int a=argument(s,depth);
        if(a<0)return -1;
        /* OpenMath arith1#root takes the radicand first and degree second. */
        int two=emit(s,LITERAL,NULL,-1,-1,(Rational){2,1});
        return two<0?-1:apply(s,ROOT,"\\sqrt",a,two);
    }
    static const char *const fractions[]={"\\frac","\\dfrac","\\tfrac",NULL};
    for(int i=0;fractions[i];i++)if(take(s,fractions[i])){
        int a=argument(s,depth);if(a<0)return -1;
        int b=argument(s,depth);if(b<0)return -1;
        return apply(s,DIVIDE,fractions[i],a,b);
    }
    return reject(s,"unsupported symbol or missing operand");
}
static int factor(Parser *s,int depth){
    int negative=take(s,"-");
    int a=atom(s,depth);if(a<0)return -1;
    if(take(s,"^")){
        int b=argument(s,depth);if(b<0)return -1;
        a=apply(s,POWER,"^",a,b);if(a<0)return -1;
    }
    return negative?apply(s,NEGATE,"-",a,-1):a;
}
static int product(Parser *s,int depth){
    int a=factor(s,depth),slash=0;
    while(a>=0){
        const char *t=NULL;MathOp op=TIMES;
        if(take(s,"*"))t="*";
        else if(take(s,"\\cdot"))t="\\cdot";
        else if(take(s,"\\times"))t="\\times";
        else if(take(s,"/")){op=DIVIDE;t="/";}
        else if(take(s,"\\div")){op=DIVIDE;t="\\div";}
        else if(peek(s)=='(' || letter(peek(s))){
            if(slash)return reject(s,"ambiguous juxtaposition after division");
            /* Require an explicit multiplier for xy, f(x) and similar ambiguous forms. */
            if(s->p->nodes[a].op==VARIABLE)return reject(s,"ambiguous juxtaposition");
            t="juxtaposition";
        }else break;
        int b=factor(s,depth);if(b<0)return -1;
        slash=op==DIVIDE;
        a=apply(s,op,t,a,b);
    }
    return a;
}
static int expr(Parser *s,int depth){
    int a=product(s,depth);
    while(a>=0 && (peek(s)=='+' || peek(s)=='-')){
        int add=*s->cursor++=='+';
        int b=product(s,depth);if(b<0)return -1;
        a=apply(s,add?PLUS:MINUS,add?"+":"-",a,b);
    }
    return a;
}
static int comparison(Parser *s){
    static const struct {const char *t;MathOp op;} ops[]={
        {"=",EQ},{"\\neq",NEQ},{"\\ne",NEQ},{"<",LT},{">",GT},
        {"\\leq",LEQ},{"\\le",LEQ},{"\\geq",GEQ},{"\\ge",GEQ},{NULL,EQ}};
    int a=expr(s,0);if(a<0)return -1;
    for(int i=0;ops[i].t;i++)if(take(s,ops[i].t)){
        int b=expr(s,0);if(b<0)return -1;
        return apply(s,ops[i].op,ops[i].t,a,b);
    }
    return a;
}
/* The recipe preserves the entire environment, including its label.
 * Accept just one scalar equation. Never evaluate the first row of a
 * multi-line display as if it were the whole statement. */
static int equation_label(Parser *s){
    if(!take(s,"\\label"))return 0;
    if(!take(s,"{"))return reject(s,"expected a literal equation label");
    const char *start=s->cursor;
    while(*s->cursor && *s->cursor!='}'){
        if(strchr("\\{%#$&^~\r\n",*s->cursor))return reject(s,"unsupported equation label");
        s->cursor++;
    }
    if(s->cursor==start || !*s->cursor)return reject(s,"incomplete equation label");
    s->cursor++;
    return 1;
}
static int compile_input(MathProgram *p,const char *text,int allow_bare){
    memset(p,0,sizeof *p);
    if(!text || strlen(text)>MATH_INPUT){p->error="missing or oversized input";return 0;}
    Parser s={p,text};
    const char *end=take(&s,"$$")?"$$":take(&s,"$")?"$":take(&s,"\\(")?"\\)":take(&s,"\\[")?"\\]":NULL;
    int environment=0;
    if(!end && take(&s,"\\begin")){
        static const struct {const char *open,*close;} scalar[]={
            {"{equation}","\\end{equation}"},{"{equation*}","\\end{equation*}"},
            {"{math}","\\end{math}"},{"{displaymath}","\\end{displaymath}"},
        };
        for(size_t i=0;i<sizeof scalar/sizeof scalar[0];i++)
            if(take(&s,scalar[i].open)){end=scalar[i].close;environment=1;break;}
        if(!environment)reject(&s,"unsupported math environment");
    }
    if(!end && allow_bare && !p->error) {
        p->result=comparison(&s);
        if(p->result>=0 && peek(&s))reject(&s,"unconsumed expression input");
    }
    else if(!end)reject(&s,"expected a delimited LaTeX formula");
    else{
        int label=environment?equation_label(&s):0;
        p->result=label<0?-1:comparison(&s);
        if(environment && !label && p->result>=0)equation_label(&s);
        if(p->result>=0 && (!take(&s,end) || peek(&s)))reject(&s,"unconsumed formula input");
    }
    p->offset=(size_t)(s.cursor-text);
    return !p->error;
}
int math_compile(MathProgram *p,const char *text){return compile_input(p,text,0);}
int math_compile_expression(MathProgram *p,const char *text){
    if(!compile_input(p,text,1))return 0;
    /* An observation has no external binding environment. Adjacent words
     * cannot be accepted as a product of unbound variables. */
    if(p->name_count){p->error="unbound expression input";return 0;}
    return p->result>=0 && p->result<p->count;
}
