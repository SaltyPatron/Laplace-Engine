/* A computation is a receipt under explicit authorities. It contributes no
 * testimony to the manuscript, notation or dictionary witness. */
#include "engine.h"
#include "math_cache.h"
#include "operation.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    MathOp op;
    const char *notation;
    lp_id symbol, spelling, name;
    int mapped, defined;
} Evidence;
typedef struct {
    PGconn *pg;
    Reader *reader;
    Ctx *text;
    lp_id source,dictionary,notation,formula,spells,names;
    lp_vec(Evidence) bindings;
    MathProgram program;
} MathContext;
static lp_id handle(MathContext *ctx,const char *s){
    lp_id id=lp_text_decompose(ctx->text,(const uint8_t *)s,strlen(s),NULL,NULL).id;
    const lp_tier0_record *cached=math_cache_find(&id,NULL);
    return cached?cached->id:id;
}
static lp_id triple(lp_id a,lp_id b,lp_id c){
    lp_id id,parts[]={a,b,c};lp_id_compose(parts,3,&id);return id;
}
static void quoted_id(const lp_id *id){
    char hex[33];id_text(id,hex);printf("\"%s\"",hex);
}
static int asserted(const Attested *row,const lp_id *claim,const lp_id *authority){
    return row->witness && row->games>0 && row->score==row->games &&
        lp_id_eq(&row->claim,claim) && lp_id_eq(&row->trunk,authority);
}
MathBinding math_binding(lp_text *text,const MathNode *x,lp_id spells,lp_id names){
    const char *symbol=math_symbol(x->op);
    char uri[128];
    snprintf(uri,sizeof uri,"http://www.openmath.org/cd/%s",symbol);
    const char *name=strchr(symbol,'#')+1;
    MathBinding m={0};
    lp_text_id(text,uri,strlen(uri),&m.symbol);
    lp_text_id(text,x->notation,strlen(x->notation),&m.token);
    lp_text_id(text,name,strlen(name),&m.label);
    m.spelling=triple(m.symbol,spells,m.token);
    m.name=triple(m.symbol,names,m.label);
    return m;
}

static size_t evidence(MathContext *ctx,const MathNode *x){
    for(size_t i=0;i<ctx->bindings.n;i++){
        Evidence *e=ctx->bindings.v+i;
        if(x->op==e->op && !strcmp(e->notation,x->notation))return i;
    }
    Evidence e={.op=x->op,.notation=x->notation};
    MathBinding ids=math_binding(ctx->text,x,ctx->spells,ctx->names);
    e.symbol=ids.symbol;
    e.spelling=ids.spelling;
    e.name=ids.name;
    lp_push(&ctx->bindings,e);
    return ctx->bindings.n-1;
}
/* Batch the new operator obligations. Evidence is cached only within this
 * repeatable-read snapshot, keyed by both spelling and semantic operation. */
static int authorize(MathContext *ctx){
    size_t before=ctx->bindings.n;
    MathProgram *p=&ctx->program;
    for(int i=0;i<p->count;i++)if(p->nodes[i].notation)evidence(ctx,p->nodes+i);
    if(ctx->bindings.n>before){
        Ids claims={0};
        for(size_t i=before;i<ctx->bindings.n;i++){
            lp_push(&claims,ctx->bindings.v[i].spelling);
            lp_push(&claims,ctx->bindings.v[i].name);
        }
        int count=0;Attested *rows=lp_provenance_of(ctx->pg,claims.v,claims.n,0,&count);
        for(size_t i=before;i<ctx->bindings.n;i++){
            Evidence *e=ctx->bindings.v+i;
            for(int j=0;j<count;j++){
                e->mapped|=asserted(rows+j,&e->spelling,&ctx->notation);
                e->defined|=asserted(rows+j,&e->name,&ctx->dictionary);
            }
        }
        free(rows);lp_vec_free(&claims);
    }
    for(int i=0;i<p->count;i++)if(p->nodes[i].notation){
        Evidence *e=ctx->bindings.v+evidence(ctx,p->nodes+i);
        if(!e->mapped || !e->defined){
            p->error=!e->mapped?"missing notation testimony":"missing dictionary testimony";
            return 0;
        }
    }
    return 1;
}
static void trace(MathContext *ctx){
    MathProgram *p=&ctx->program;
    fputs(",\"instructions\":[",stdout);
    for(int i=0;i<p->count;i++){
        MathNode *x=p->nodes+i;
        if(i)putchar(',');
        if(x->op==LITERAL)fputs("{\"literal\":true",stdout);
        else if(x->op==VARIABLE){
            fputs("{\"variable\":",stdout);lp_fput_json(stdout,p->names+p->name_offsets[x->a]);
        }
        else{
            Evidence *e=ctx->bindings.v+evidence(ctx,x);
            fputs("{\"op\":",stdout);lp_fput_json(stdout,math_symbol(x->op));
            fputs(",\"symbol\":",stdout);quoted_id(&e->symbol);
            fputs(",\"notation\":",stdout);lp_fput_json(stdout,e->notation);
            fputs(",\"notationClaim\":",stdout);quoted_id(&e->spelling);
            fputs(",\"dictionaryClaim\":",stdout);quoted_id(&e->name);
            printf(",\"arguments\":[%d",x->a);
            if(x->b>=0)printf(",%d",x->b);
            putchar(']');
        }
        Scalar v=x->value;
        printf(",\"numerator\":\"%lld\",\"denominator\":\"%lld\"",(long long)v.real.n,(long long)v.real.d);
        if(v.radicand)
            printf(",\"radical\":{\"numerator\":\"%lld\",\"denominator\":\"%lld\",\"radicand\":\"%lld\"}",
                   (long long)v.coefficient.n,(long long)v.coefficient.d,(long long)v.radicand);
        putchar('}');
    }
    putchar(']');
}
static int compute(MathContext *ctx,const lp_id *claim,int admitted,int argc,char **argv){
    fputs("{\"source\":",stdout);quoted_id(&ctx->source);
    fputs(",\"claim\":",stdout);quoted_id(claim);
    fputs(",\"dictionary\":",stdout);quoted_id(&ctx->dictionary);
    fputs(",\"notation\":",stdout);quoted_id(&ctx->notation);
    fputs(",\"bindings\":[",stdout);
    for(int i=0;i<argc;i++){if(i)putchar(',');lp_fput_json(stdout,argv[i]);}
    putchar(']');
    const char *error=NULL;
    lp_id parts[4];
    if(!admitted)error="claim absent from selected source or not affirmative";
    else if(reader_parts(ctx->reader,claim,parts,4)!=3 || !lp_id_eq(&parts[1],&ctx->formula))
        error="expected a witnessed formula triple";
    else{
        char *text=reader_text(ctx->reader,&parts[2],MATH_INPUT+1);
        fputs(",\"subject\":",stdout);quoted_id(&parts[0]);
        fputs(",\"expression\":",stdout);quoted_id(&parts[2]);
        fputs(",\"latex\":",stdout);lp_fput_json(stdout,text);
        MathProgram *p=&ctx->program;char result[MATH_RESULT];
        lp_id actual=handle(ctx,text);
        if(!lp_id_eq(&actual,&parts[2]))error="formula does not round-trip as complete text";
        else if(!math_compile(p,text)){
            error=p->error;printf(",\"offset\":%zu",p->offset);
        }else if(!authorize(ctx) || !math_run(p,argc,argv,result)){
            error=p->error;
            if(p->missing){
                fputs(",\"missingBindings\":[",stdout);
                int first=1;
                for(int k=0;k<p->name_count;k++)if(!p->bindings[k].d){
                    if(!first)putchar(',');
                    lp_fput_json(stdout,p->names+p->name_offsets[k]);
                    first=0;
                }
                putchar(']');
            }
        }else{
            fputs(",\"status\":\"computed\",\"result\":",stdout);lp_fput_json(stdout,result);
            trace(ctx);
        }
        free(text);
    }
    if(error){
        fputs(",\"status\":\"abstained\",\"result\":null,\"reason\":",stdout);
        lp_fput_json(stdout,error);
    }
    puts("}");return error?3:0;
}
static int process(MathContext *ctx,lp_id *claims,size_t n,int argc,char **argv){
    int count=0,status=0;
    Attested *rows=lp_provenance_of(ctx->pg,claims,n,0,&count);
    Ids admitted={0},expressions={0};
    for(size_t i=0;i<n;i++){
        for(int j=0;j<count;j++)if(asserted(rows+j,claims+i,&ctx->source)){
            lp_push(&admitted,claims[i]);break;
        }
    }
    reader_prefetch_direct(ctx->reader,admitted.v,admitted.n);
    for(size_t i=0;i<admitted.n;i++){
        lp_id parts[4];
        if(reader_parts(ctx->reader,admitted.v+i,parts,4)==3 && lp_id_eq(parts+1,&ctx->formula))
            lp_push(&expressions,parts[2]);
    }
    reader_prefetch(ctx->reader,expressions.v,expressions.n,MATH_INPUT+1);
    size_t j=0;
    for(size_t i=0;i<n;i++){
        int found=j<admitted.n && lp_id_eq(claims+i,admitted.v+j);
        if(found)j++;
        if(compute(ctx,claims+i,found,argc,argv))status=3;
    }
    lp_vec_free(&admitted);lp_vec_free(&expressions);
    free(rows);return status;
}
static int parse_id(const char *s,lp_id *id){return s && strlen(s)==32 && id_parse(s,id);}
int cmd_math(int argc,char **argv){
    const char *conn=laplace_db(),*src=NULL,*dict=NULL,*map=NULL;
    int a=opts(argc,argv,(const Opt[]){{"-d",'s',&conn,0},{"--source-id",'s',&src,0},
        {"--dictionary-id",'s',&dict,0},{"--notation-id",'s',&map,0},{0}});
    MathContext *ctx=calloc(1,sizeof *ctx);if(!ctx){perror("math");return 1;}
    lp_id ids[128];
    if(a>=argc || !parse_id(src,&ctx->source) || !parse_id(dict,&ctx->dictionary) ||
       !parse_id(map,&ctx->notation) || (strcmp(argv[a],"-") && !parse_id(argv[a],ids))){
        fputs("usage: laplace math --source-id ID --dictionary-id ID --notation-id ID CLAIM|- [q=3 ...]\n",stderr);
        free(ctx);return 2;
    }
    tier0_open(NULL);ctx->pg=db_read(conn);ctx->reader=reader_new(ctx->pg);ctx->text=lp_text_new(T0);
    ctx->formula=handle(ctx,"formula");ctx->spells=handle(ctx,"LaTeX notation");ctx->names=handle(ctx,"OpenMath name");
    int status=0;
    if(strcmp(argv[a],"-"))status=process(ctx,ids,1,argc-a-1,argv+a+1);
    else{
        char buf[80];size_t n=0,total=0;
        while(fgets(buf,sizeof buf,stdin)){
            buf[strcspn(buf,"\r\n")]=0;
            if(!parse_id(buf,ids+n)){fputs("invalid claim ID on stdin\n",stderr);status=2;break;}
            total++;
            if(++n==sizeof ids/sizeof *ids){
                if(process(ctx,ids,n,argc-a-1,argv+a+1))status=3;
                n=0;
            }
        }
        if(!total || ferror(stdin))status=2;
        if(status!=2 && n && process(ctx,ids,n,argc-a-1,argv+a+1))status=3;
    }
    lp_vec_free(&ctx->bindings);lp_text_free(ctx->text);reader_free(ctx->reader);PQfinish(ctx->pg);free(ctx);
    return status;
}
