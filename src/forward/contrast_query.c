/* A read-only contrast on whole-state testimony. The choice of relation,
 * object and experimental cohort belongs to the caller, never the solver. */
#include "query.h"
#include "walk.h"
#include "contrast.h"
#include <stdlib.h>
#include <stdio.h>

typedef struct {
    const uint8_t *bytes;
    size_t len;
    lp_id id, claim;
    Ids tokens, witnesses;
    lp_vec(size_t) offsets;
} StateInput;

static void token(void *ctx, size_t offset, size_t length, const lp_ref *value){
    (void)length;
    StateInput *s=ctx;
    lp_push(&s->tokens,value->id);
    lp_push(&s->offsets,offset);
}

static void json_id(lp_buf *out, const lp_id *id){
    char hex[33];
    lp_id_hex(id,hex);
    lp_json_str(out,hex,32);
}

static void json_index(lp_buf *out, size_t i){
    if(i==SIZE_MAX) lp_buf_cstr(out,"null");
    else lp_buf_fmt(out,"%zu",i);
}

typedef struct {
    const StateInput *inputs;
    lp_buf text, ids;
} Proposal;

static void append_span(void *ctx, size_t row, size_t first, size_t end){
    Proposal *p=ctx;
    const StateInput *input=p->inputs+row;
    size_t lo=input->offsets.v[first], hi=input->offsets.v[end];
    lp_buf_put(&p->text,input->bytes+lo,hi-lo);
    lp_buf_put(&p->ids,input->tokens.v+first,(end-first)*sizeof(lp_id));
}

static void json_proposal(lp_buf *out, lp_text *tx, const LpContrast *r,
                          const LpObservation *o, const StateInput *s, size_t n){
    Proposal p={.inputs=s};
    if(!lp_contrast_propose(r,o,n,append_span,&p)){
        lp_buf_cstr(out,"null");
    }else{
        /* A splice can change Unicode token boundaries. Only return text
         * when it realizes exactly the proposed sequence of identities. */
        StateInput check={0};
        lp_ref root={0};
        if(p.text.n && p.text.n<=INT32_MAX) root=lp_text_segments(tx,p.text.b,p.text.n,token,&check);
        if(!p.text.n || check.tokens.n*sizeof(lp_id)!=p.ids.n ||
           memcmp(check.tokens.v,p.ids.b,p.ids.n)){
            lp_buf_cstr(out,"{\"status\":\"unrealizable_sequence\"}");
        }else{
            lp_buf_cstr(out,"{\"status\":\"unobserved\",\"id\":");
            json_id(out,&root.id);
            lp_buf_cstr(out,",\"text\":");
            lp_json_str(out,(const char *)p.text.b,p.text.n);
            lp_buf_byte(out,'}');
        }
        lp_vec_free(&check.tokens);
        lp_vec_free(&check.offsets);
    }
    lp_buf_free(&p.text);
    lp_buf_free(&p.ids);
}

static void report(lp_text *tx, const LpContrast *r, const LpObservation *o, const StateInput *s,
                   size_t n, const char *relation, const char *object){
    lp_buf b={0};
    const char *status=!r->observed?"no_evidence":r->conflicts?"conflict":!r->complete?"incomplete":
                       !r->wins?"no_positive":!r->n?"no_variation":"identified";
    bool resolved=r->complete && r->wins && r->n;
    lp_buf_fmt(&b,"{\"status\":\"%s\",\"scope\":\"observed_levels\",\"relation\":",status);
    lp_json_cstr(&b,relation);
    lp_buf_cstr(&b,",\"object\":"); lp_json_cstr(&b,object);
    lp_buf_fmt(&b,",\"observed\":%zu,\"positive\":%zu,\"conflicts\":%zu,\"combinations\":",
               r->observed,r->wins,r->conflicts);
    if(r->overflow) lp_buf_cstr(&b,"null");
    else lp_buf_fmt(&b,"%zu",r->combinations);
    lp_buf_fmt(&b,",\"overflow\":%s,\"reference_success\":",r->overflow?"true":"false");
    json_index(&b,resolved?r->success:SIZE_MAX);
    lp_buf_cstr(&b,",\"states\":[");
    const char *names[]={"missing","negative","positive","conflict"};
    for(size_t i=0;i<n;i++){
        if(i) lp_buf_byte(&b,',');
        lp_buf_cstr(&b,"{\"id\":"); json_id(&b,&s[i].id);
        lp_buf_cstr(&b,",\"claim\":"); json_id(&b,&s[i].claim);
        lp_buf_fmt(&b,",\"outcome\":\"%s\",\"witnesses\":[",names[o[i].evidence]);
        for(size_t k=0;k<s[i].witnesses.n;k++){
            if(k) lp_buf_byte(&b,',');
            json_id(&b,&s[i].witnesses.v[k]);
        }
        lp_buf_cstr(&b,"]}");
    }
    lp_buf_cstr(&b,"],\"factors\":[");
    for(size_t j=0;j<r->n;j++){
        const LpFactor *f=r->factors+j;
        if(j) lp_buf_byte(&b,',');
        lp_buf_fmt(&b,"{\"levels\":%zu,\"variants\":[",f->levels);
        for(size_t i=0;i<n;i++){
            LpVariant v=f->rows[i];
            size_t lo=s[i].offsets.v[v.first], hi=s[i].offsets.v[v.end];
            if(i) lp_buf_byte(&b,',');
            lp_buf_fmt(&b,"{\"level\":%zu,\"begin\":%zu,\"end\":%zu,\"text\":",v.value,lo,hi);
            lp_json_str(&b,(const char *)s[i].bytes+lo,hi-lo);
            lp_buf_byte(&b,'}');
        }
        lp_buf_cstr(&b,"],\"selected_level\":");
        json_index(&b,resolved?f->rows[r->success].value:SIZE_MAX);
        lp_buf_fmt(&b,",\"necessary\":%s,\"sufficient\":%s,\"negative_control\":",
                   !resolved?"null":f->alternative==SIZE_MAX?"true":"false",
                   !resolved?"null":f->sufficient?"true":"false");
        json_index(&b,f->control);
        lp_buf_cstr(&b,",\"counterexample\":"); json_index(&b,f->alternative);
        lp_buf_byte(&b,'}');
    }
    lp_buf_cstr(&b,"],\"necessary_count\":"); json_index(&b,resolved?r->required:SIZE_MAX);
    lp_buf_fmt(&b,",\"necessary_values_jointly_sufficient\":%s,\"next_unobserved_levels\":",
               !resolved || !r->required?"null":r->jointly_sufficient?"true":"false");
    if(r->missing){
        lp_buf_byte(&b,'[');
        for(size_t j=0;j<r->n;j++) lp_buf_fmt(&b,"%s%zu",j?",":"",r->missing[j]);
        lp_buf_byte(&b,']');
    }else lp_buf_cstr(&b,"null");
    lp_buf_cstr(&b,",\"next_candidate\":");
    json_proposal(&b,tx,r,o,s,n);
    lp_buf_cstr(&b,"}\n");
    fwrite(b.b,1,b.n,stdout);
    lp_buf_free(&b);
}

static void read_evidence(PGconn *pg, const lp_id *scope, int ns, StateInput *s,
                          LpObservation *o, size_t n){
    lp_idmap *claims=lp_idmap_sized(sizeof(size_t));
    for(size_t i=0;i<n;i++){
        bool fresh;
        size_t *idx=lp_idmap_get(claims,&s[i].claim,&fresh);
        if(fresh) *idx=i;
    }
    int count=0;
    Attested *rows=attested(pg,lp_idmap_keys(claims),(int)lp_idmap_count(claims),&count,NULL);
    for(int k=0;k<count;k++){
        const Attested *a=rows+k;
        if(!a->witness || !(a->trust>0) || !(a->games>0) ||
           !bsearch(&a->trunk,scope,(size_t)ns,sizeof *scope,lp_id_cmp)) continue;
        size_t *index=lp_idmap_lookup(claims,&a->claim);
        if(!index) continue;
        size_t i=*index;
        lp_push(&s[i].witnesses,a->trunk);
        o[i].evidence|=a->score==0?LP_NEGATIVE:a->score==a->games?LP_POSITIVE:LP_CONFLICT;
    }
    free(rows);
    for(size_t i=0;i<n;i++){
        size_t first=*(size_t *)lp_idmap_lookup(claims,&s[i].claim);
        if(first!=i){
            o[i].evidence=o[first].evidence;
            for(size_t k=0;k<s[first].witnesses.n;k++) lp_push(&s[i].witnesses,s[first].witnesses.v[k]);
        }
        if(s[i].witnesses.n>1) lp_sort(s[i].witnesses.v,s[i].witnesses.n,sizeof(lp_id),lp_id_cmp);
    }
    lp_idmap_free(claims);
}

/* Resolve the selected witnesses' state IDs before reading any state text.
 * A shared container or an inverted claim cannot establish the outcome. */
static Ids discover(PGconn *pg, const lp_id *scope, int ns, const lp_id triple[3]){
    int nh=0;
    Hold *rows=holds_both_scoped(pg,triple+2,1,triple+1,scope,ns,1,&nh);
    Ids ids={0};
    for(int i=0;i<nh;i++){
        lp_claim_parts p;
        if(rows[i].claim && lp_claim_decode(lp_path_of(rows[i].path,(size_t)rows[i].path_len),&p)
           && p.arity==3 && lp_id_eq(&p.rel,triple+1) && lp_id_eq(&p.obj,triple+2)){
            lp_id parts[]={p.subj,p.rel,p.obj}, exact;
            lp_id_compose(parts,3,&exact);
            if(lp_id_eq(&exact,&rows[i].entity)) lp_push(&ids,p.subj);
        }
    }
    holds_free(rows,nh);
    if(ids.n>1){
        lp_sort(ids.v,ids.n,sizeof(lp_id),lp_id_cmp);
        size_t keep=1;
        for(size_t i=1;i<ids.n;i++)
            if(!lp_id_eq(ids.v+i,ids.v+keep-1)) ids.v[keep++]=ids.v[i];
        ids.n=keep;
    }
    return ids;
}

int cmd_contrast(int argc, char **argv){
    const char *db=laplace_db(), *relation=NULL, *object=NULL, *selector=NULL;
    int a=opts(argc,argv,(const Opt[]){
        {"-d",'s',&db,0},{"--relation",'s',&relation,0},{"--object",'s',&object,0},
        {"--witness-ids",'s',&selector,0},{0}
    });
    if(a<argc && !strcmp(argv[a],"--")) a++;
    else if(a<argc && argv[a][0]=='-'){
        fprintf(stderr,"contrast: unknown or incomplete option %s\n",argv[a]);
        return 2;
    }
    int ns=0;
    lp_id *scope=selector?lp_parse_id_selection(selector,&ns):NULL;
    if(!scope || !relation || !*relation || !object || !*object){
        fputs("usage: laplace contrast [-d DB] --relation R --object O --witness-ids ID,... [FILE...]\n",stderr);
        free(scope);
        return 2;
    }
    size_t n=(size_t)(argc-a);
    bool from_db=!n;
    StateInput *s=NULL;
    LpObservation *o=NULL;
    PGconn *pg=NULL;
    Reader *reader=NULL;
    Ids ids={0};
    tier0_open(NULL);
    lp_text *tx=lp_text_new(T0);
    lp_id triple[3];
    int rc=2;
    if(!lp_text_id(tx,relation,strlen(relation),&triple[1]) ||
       !lp_text_id(tx,object,strlen(object),&triple[2])){
        fputs("contrast: invalid relation or object\n",stderr);
        goto done;
    }
    /* Discovery, realization and testimony must see the same substrate. */
    pg=db_read(db);
    if(from_db){
        ids=discover(pg,scope,ns,triple);
        n=ids.n;
        reader=reader_new(pg);
        if(n) reader_prefetch(reader,ids.v,n,0);
    }
    s=lp_zalloc((n?n:1)*sizeof *s);
    o=lp_zalloc((n?n:1)*sizeof *o);
    for(size_t i=0;i<n;i++){
        char hex[33];
        if(from_db) lp_id_hex(ids.v+i,hex);
        const char *path=from_db?hex:argv[(size_t)a+i];
        s[i].bytes=from_db?(const uint8_t *)reader_full_text(reader,ids.v+i,&s[i].len)
                          :lp_map_file(path,0,&s[i].len);
        if(!s[i].bytes || !lp_text_id(tx,(const char *)s[i].bytes,s[i].len,&s[i].id)){
            fprintf(stderr,"contrast: expected a nonempty readable UTF-8 state in %s\n",path);
            goto done;
        }
        lp_ref root=lp_text_segments(tx,s[i].bytes,s[i].len,token,s+i);
        if(!s[i].tokens.n || !lp_id_eq(&root.id,&s[i].id) || (from_db && !lp_id_eq(&root.id,ids.v+i))){
            fprintf(stderr,"contrast: incomplete state decomposition in %s\n",path);
            goto done;
        }
        lp_push(&s[i].offsets,s[i].len);
        triple[0]=s[i].id;
        lp_id_compose(triple,3,&s[i].claim);
        o[i]=(LpObservation){s[i].tokens.v,s[i].tokens.n,LP_ABSENT};
    }
    if(n) read_evidence(pg,scope,ns,s,o,n);
    LpContrast result=lp_contrast(o,n);
    report(tx,&result,o,s,n,relation,object);
    rc=ferror(stdout)?2:0;
    lp_contrast_free(&result);
done:
    if(reader) reader_free(reader);
    if(pg) PQfinish(pg);
    lp_vec_free(&ids);
    for(size_t i=0;s && i<n;i++){
        if(from_db) free((void *)s[i].bytes);
        else if(s[i].bytes) lp_unmap_file(s[i].bytes,s[i].len);
        lp_vec_free(&s[i].tokens);
        lp_vec_free(&s[i].offsets);
        lp_vec_free(&s[i].witnesses);
    }
    lp_text_free(tx); lp_free(o); lp_free(s); free(scope);
    return rc;
}
