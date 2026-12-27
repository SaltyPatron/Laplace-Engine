/* Exercise the production selected-ID reader against real stored Native DAGs.
 *
 * With a database (reader_depth CONNINFO TIER0 [--cycle]) the DAGs are written by this program inside one transaction
 * that is never committed: every ID, coordinate and path is composed here by Native, the rows go into
 * public.entity/physicality, the production reader reads them back through the same connection, and the transaction
 * is rolled back (or, after --cycle has the reader exit, aborted when the connection closes). The deployed database
 * keeps nothing of it, and a corrupt row is never visible to any other session. A fixture ID the database already
 * holds (plain content such as "AB") is read as stored, since the same ID is the same content; the nodes whose rows
 * this program must own (the deep end of the chain and the annotated node) are required not to be stored before. */
#include "../src/db/read_text.c"
#include "laplace/tier0.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const lp_tier0_record *T0;

/* One fixture node: its ID, tier, coordinate and path as raw EWKB. */
typedef struct {lp_id id;lp_coord c;uint8_t tier;uint8_t *ewkb;size_t ewkb_len;} Fixed;
typedef struct {Fixed *v;size_t n,cap;} Fixeds;
static lp_coord cp_coord(uint32_t cp){const lp_tier0_record *r=lp_tier0_at(T0,cp);assert(r);lp_coord c;memcpy(c.m,r->m,sizeof c.m);return c;}
/* A node of nv vertices (ids[i] repeated runs[i] times, said said[i]) whose children have coordinates cs and tiers. */
static Fixed *node_add(Fixeds *all,const lp_id *ids,const uint32_t *runs,const uint32_t *said,size_t nv,
                      const lp_coord *cs,const uint8_t *tiers){
    size_t expanded=0;for(size_t i=0;i<nv;i++)expanded+=runs[i];
    lp_id *children=malloc(expanded*sizeof *children);lp_coord_sum sum={0};uint8_t top=0;assert(children);
    for(size_t i=0,k=0;i<nv;i++){
        for(uint32_t j=0;j<runs[i];j++){children[k++]=ids[i];lp_coord_add(&sum,cs[i].m);}
        if(tiers[i]>top)top=tiers[i];
    }
    uint64_t *m=malloc(nv*sizeof *m);assert(m);for(size_t i=0;i<nv;i++)m[i]=lp_m_full(runs[i],said[i],0,0);
    size_t bytes=lp_ewkb_runs(ids,m,nv,NULL,0);uint8_t *ewkb=malloc(bytes);assert(ewkb && lp_ewkb_runs(ids,m,nv,ewkb,bytes)==bytes);
    lp_reserve((void **)&all->v,&all->cap,all->n+1,sizeof *all->v);Fixed *x=all->v+all->n++;
    lp_id_compose(children,expanded,&x->id);lp_coord_mean(&sum,&x->c);x->tier=(uint8_t)(top+1);
    x->ewkb=ewkb;x->ewkb_len=bytes;
    free(children);free(m);return x;
}
static Fixed pair_node(Fixeds *all,const Fixed *left,uint32_t right){
    lp_id ids[2]={left->id};lp_id_codepoint(right,ids+1);uint32_t runs[2]={1,1},said[2]={0,0};
    lp_coord cs[2]={left->c,cp_coord(right)};uint8_t tiers[2]={left->tier,0};
    return *node_add(all,ids,runs,said,2,cs,tiers);
}
/* Every node in one statement: the entity rows not stored yet, and the physicality of each one this statement
 * added. Returns the IDs it added, which the caller checks against the nodes it must own. */
static PGresult *store(PGconn *pg,const Fixeds *all){
    size_t n=all->n;
    lp_id *ids=malloc(n*sizeof *ids);
    int16_t *tiers=malloc(n*sizeof *tiers);
    double *xs=malloc(n*sizeof *xs),*ys=malloc(n*sizeof *ys),*zs=malloc(n*sizeof *zs),*ms=malloc(n*sizeof *ms);
    int64_t *hilberts=malloc(n*sizeof *hilberts);
    const uint8_t **ewkbs=malloc(n*sizeof *ewkbs);
    size_t *ewkb_lens=malloc(n*sizeof *ewkb_lens);
    assert(ids && tiers && xs && ys && zs && ms && hilberts && ewkbs && ewkb_lens);
    for(size_t i=0;i<n;i++){
        const Fixed *node=all->v+i;ids[i]=node->id;tiers[i]=(int16_t)node->tier;
        double xyzm[4];lp_coord_xyzm(&node->c,xyzm);
        xs[i]=xyzm[0];ys[i]=xyzm[1];zs[i]=xyzm[2];ms[i]=xyzm[3];
        hilberts[i]=(int64_t)lp_hilbert_key(lp_hilbert4(&node->c));
        ewkbs[i]=node->ewkb;ewkb_lens[i]=node->ewkb_len;
    }
    Args args={0};
    arg_ids(&args,ids,n);arg_i16_array(&args,tiers,n);
    arg_f64_array(&args,xs,n);arg_f64_array(&args,ys,n);arg_f64_array(&args,zs,n);arg_f64_array(&args,ms,n);
    arg_i64_array(&args,hilberts,n);arg_bytea_array(&args,ewkbs,ewkb_lens,n);
    PGresult *added=db_call(pg,LP_SQL_TEST_INSERT_READER_NODES,&args);
    args_free(&args);
    free(ids);free(tiers);free(xs);free(ys);free(zs);free(ms);free(hilberts);free(ewkbs);free(ewkb_lens);
    return added;
}
static bool added_has(PGresult *added,const lp_id *id){
    for(int i=0;i<PQntuples(added);i++)if(lp_id_eq(col_id(added,i,0),id))return true;
    return false;
}

int main(int argc,char **argv){
    if(argc==3 && !strcmp(argv[1],"--cache-only")){
        T0=lp_tier0_map(argv[2]);assert(T0);
        const lp_highway *highway=lp_highway_map(NULL);assert(highway);
        Reader *reader=reader_new(NULL); /* Any database call fails this test. */
        lp_text *text=lp_text_new(T0);assert(text);lp_id noun;
        assert(lp_text_id(text,"NOUN",4,&noun));assert(lp_highway_find(highway,&noun));
        char *rendered=reader_text(reader,&noun,0);assert(!strcmp(rendered,"NOUN"));free(rendered);
        lp_id children[4];assert(reader_parts(reader,&noun,children,4)==4);
        for(size_t i=0;i<4;i++)assert(lp_tier0_codepoint(T0,children+i)=="NOUN"[i]);
        const lp_list *list=lp_highway_list(highway,"fnlu");assert(list);bool tuple=false;
        for(uint32_t slot=0;slot<list->count && !tuple;slot++){
            const lp_tier0_record *record=lp_highway_at(highway,list,slot);if(!record)continue;
            const char *const *parts;size_t count=lp_highway_identifier_parts_for_id(highway,&record->id,&parts);
            if(count!=2)continue;
            lp_id actual[2],expected[2];assert(reader_parts(reader,&record->id,actual,2)==2);
            for(size_t i=0;i<2;i++)assert(lp_text_id(text,parts[i],strlen(parts[i]),expected+i) && lp_id_eq(actual+i,expected+i));
            rendered=reader_text(reader,&record->id,0);assert(strlen(rendered)==strlen(parts[0])+strlen(parts[1]));
            assert(!memcmp(rendered,parts[0],strlen(parts[0])) && !strcmp(rendered+strlen(parts[0]),parts[1]));free(rendered);tuple=true;
        }
        assert(tuple && reader_trips(reader)==0);
        lp_id ids[3]={noun,noun};lp_id_codepoint('N',ids+2);double coords[12];uint8_t has[3];
        uint64_t returned=0;
        assert(coords_bounded(NULL,ids,3,coords,has,0,&returned)==0 && !returned);
        assert(has[0] && has[1] && has[2]);
        lp_id misses[2]={ids[0],{{0}}};
        assert(coords_bounded(NULL,misses,2,coords,has,0,&returned)==-1);
        assert(!has[0] && !has[1] && !returned);
        coords_of(NULL,ids,3,coords,has);assert(has[0] && has[1] && has[2]);
        assert(!memcmp(coords,coords+4,4*sizeof(double)));
        reader_free(reader);lp_text_free(text);
        puts("reader cache: Tier-0, Highway text, tuple constituents and duplicate coordinates resolved with no database connection");return 0;
    }
    if(argc==2 && !strcmp(argv[1],"--id-stdin")){
        uint8_t bytes[128];size_t count=fread(bytes,1,sizeof bytes,stdin);lp_id id;char hex[33];
        assert(!ferror(stdin) && count && lp_id_codepoints_utf8((const char *)bytes,count,&id));lp_id_hex(&id,hex);puts(hex);return 0;
    }
    if(argc==2){
        T0=lp_tier0_map(argv[1]);assert(T0);lp_id a,b,c,root_id,missing;
        lp_id_codepoint(65,&a);lp_id_codepoint(66,&b);lp_id_codepoint(67,&c);
        lp_id pair[2]={a,b};lp_id_compose(pair,2,&root_id);pair[1]=c;lp_id_compose(pair,2,&missing);
        Reader *r=reader_new(NULL);Ent *root=ent(r,&root_id,1);root->state=1;root->nv=2;
        lp_push(&r->children,((lp_realize_child){missing,1,0}));lp_push(&r->children,((lp_realize_child){b,1,0}));
        Out out={.limit=100};expand(r,&root_id,&out);
        assert(out.wants==1 && out.n==1 && out.b[0]=='B' && r->n==2);
        out.n=out.wants=0;expand(r,&root_id,&out); /* the same DAG walked again: no active path left behind */
        assert(out.wants==1 && out.n==1);lp_free(out.b);reader_free(r);puts("reader lazy frontier stack passed");return 0;
    }
    if(!(argc==3 || (argc==4 && !strcmp(argv[3],"--cycle")))){
        fputs("usage: reader_depth TIER0 | --cache-only TIER0 | --id-stdin | CONNINFO TIER0 [--cycle]\n",stderr);return 2;
    }
    T0=lp_tier0_map(argv[2]);assert(T0);
    PGconn *pg=db_try(argv[1]);assert(pg);
    char err[256];
    const DbBinding *binding=db_contract_binding(pg,err,sizeof err);
    assert(binding && binding->id_type);
    bool cycle=argc==4;
    /* A 4,096-deep chain [[[A,B],B],...,B]; a run of 100,000 A's; A beside two private-use vertices said to be a
     * claim and its voice (no part of text); 32 branches [U+0400+i,A] each under [branch,B]. */
    Fixeds all={0};Fixed deep;
    {
        lp_id a;lp_id_codepoint(65,&a);Fixed start={.id=a,.c=cp_coord(65),.tier=0};deep=start;
        for(int depth=1;depth<=4096;depth++)deep=pair_node(&all,&deep,66);
    }
    Fixed run,annotated;
    {
        lp_id a;lp_id_codepoint(65,&a);uint32_t runs[1]={100000},said[1]={0};lp_coord cs[1]={cp_coord(65)};uint8_t tiers[1]={0};
        run=*node_add(&all,&a,runs,said,1,cs,tiers);
        lp_id ids[3];lp_id_codepoint(65,ids);lp_id_codepoint(0xE000,ids+1);lp_id_codepoint(0xE001,ids+2);
        uint32_t ones[3]={1,1,1},roles[3]={0,LP_SAID_CLAIM,LP_SAID_VOICE};
        lp_coord cs3[3]={cp_coord(65),cp_coord(0xE000),cp_coord(0xE001)};uint8_t tiers3[3]={0,0,0};
        annotated=*node_add(&all,ids,ones,roles,3,cs3,tiers3);
    }
    lp_id selected[35];
    for(int i=0;i<32;i++){
        lp_id cp;lp_id_codepoint((uint32_t)(1024+i),&cp);Fixed leaf={.id=cp,.c=cp_coord((uint32_t)(1024+i)),.tier=0};
        Fixed branch=pair_node(&all,&leaf,65);selected[i]=pair_node(&all,&branch,66).id;
    }
    /* Never committed: rolled back below, or aborted with the connection when the reader exits on the cycle. */
    db_tx(pg,LP_SQL_TX_BEGIN);
    PGresult *added=store(pg,&all);
    if(!added_has(added,&deep.id) || !added_has(added,&annotated.id)){
        fputs("reader: a fixture node this check must own is already stored\n",stderr);return 1;
    }
    PQclear(added);
    if(cycle){
        /* The deep end made its own first child: a cycle the reader must reject, not follow. */
        lp_id ids[2]={deep.id};lp_id_codepoint(66,ids+1);uint64_t m[2]={lp_m_full(1,0,0,0),lp_m_full(1,0,0,0)};
        size_t bytes=lp_ewkb_runs(ids,m,2,NULL,0);uint8_t *ewkb=malloc(bytes);assert(ewkb && lp_ewkb_runs(ids,m,2,ewkb,bytes)==bytes);
        Args args={0};arg_id(&args,&deep.id);arg_raw(&args,ewkb,bytes);
        db_exec_contract(pg,LP_SQL_TEST_UPDATE_PATH_EWKB,&args);
        args_free(&args);free(ewkb);
        Reader *reader=reader_new(pg);reader_want(reader,&deep.id);
        char *text=reader_text(reader,&deep.id,0);free(text);
        fputs("reader: a corrupt cycle was followed to an end\n",stderr);return 1;   /* lp_realize must have exited */
    }
    selected[32]=selected[0];lp_id_codepoint(128512,selected+33);memset(selected+34,0,sizeof(lp_id));
    /* Partially warm roots must not hide the next set of descendants.
     * Inspect all paths through the no-I/O view, including one miss. */
    Reader *sets=reader_new(pg);
    const lp_realize_child *span; size_t len;
    assert(!reader_cached_children(sets,selected,&span,&len) && reader_trips(sets)==0);
    reader_prefetch_direct(sets,selected,35);
    assert(reader_trips(sets)==1);
    reader_prefetch_closure(sets,selected,35,1,LP_SAID_SKIP_DEFAULT);
    assert(reader_trips(sets)==1);
    reader_prefetch_closure(sets,selected,35,2,LP_SAID_SKIP_DEFAULT);
    assert(reader_trips(sets)==2);
    for(int i=0;i<32;i++){
        assert(reader_cached_children(sets,selected+i,&span,&len) && len==2);
        lp_id child=span[0].id, expected;
        lp_id_codepoint((uint32_t)(1024+i),&expected);
        assert(reader_cached_children(sets,&child,&span,&len) && len==2);
        assert(lp_id_eq(&span[0].id,&expected));
    }
    assert(reader_cached_children(sets,selected+34,&span,&len) && !span && !len);
    reader_prefetch_closure(sets,selected,35,2,LP_SAID_SKIP_DEFAULT);
    assert(reader_trips(sets)==2);
    reader_free(sets);
    puts("reader: cached parents, deduplicated children, and zero SQL during path reduction passed");
    Reader *batched=reader_new(pg);reader_prefetch(batched,selected,35,3);
    assert(reader_trips(batched)==2 && batched->n==65);
    for(int i=0;i<32;i++){
        char expected[16];size_t length=lp_utf8_put((uint32_t)(1024+i),(uint8_t *)expected);
        expected[length++]='A';memcpy(expected+length,"\xE2\x80\xA6",4);
        char *actual=reader_text(batched,selected+i,3);assert(!strcmp(expected,actual));free(actual);
    }
    char *duplicate=reader_text(batched,selected+32,3),*original=reader_text(batched,selected,3);
    assert(!strcmp(duplicate,original));free(duplicate);free(original);
    char *virtual=reader_text(batched,selected+33,0);assert(!strcmp(virtual,"\xF0\x9F\x98\x80"));free(virtual);
    char *missing=reader_text(batched,selected+34,0);assert(!strcmp(missing,"{00000000000000000000000000000000}"));free(missing);
    reader_prefetch(batched,NULL,0,3);assert(reader_trips(batched)==2);reader_free(batched);
    puts("reader: 32 independent display prefixes, duplicates, missing IDs and virtual scalars in two exact frontiers passed");
    Reader *reader=reader_new(pg);reader_want(reader,&deep.id);reader_want(reader,&run.id);reader_want(reader,&annotated.id);
    fputs("reader acceptance: deep\n",stderr);char *text=reader_text(reader,&deep.id,0);
    assert(strlen(text)==4097 && text[0]=='A');for(size_t i=1;i<4097;i++)assert(text[i]=='B');free(text);
    uint64_t trips=reader_trips(reader);assert(trips>64);
    fputs("reader acceptance: replay\n",stderr);text=reader_text(reader,&deep.id,0);assert(strlen(text)==4097 && reader_trips(reader)==trips);free(text);
    lp_id parts[2],a;lp_id_codepoint(65,&a);
    assert(reader_parts(reader,&run.id,parts,2)==2 && lp_id_eq(parts,&a) && lp_id_eq(parts+1,&a));
    fputs("reader acceptance: runs\n",stderr);text=reader_text(reader,&run.id,7);assert(!strcmp(text,"AAAAAAA\xE2\x80\xA6"));free(text);
    text=reader_text(reader,&run.id,3);assert(!strcmp(text,"AAA\xE2\x80\xA6"));free(text);
    fputs("reader acceptance: roles\n",stderr);text=reader_text(reader,&annotated.id,0);assert(!strcmp(text,"A"));free(text);
    lp_id emoji;lp_id_codepoint(128512,&emoji);text=reader_text(reader,&emoji,0);assert(!strcmp(text,"\xF0\x9F\x98\x80"));free(text);
    lp_id absent;assert(lp_id_unhex("00000000000000000000000000000000",&absent));
    text=reader_text(reader,&absent,0);assert(!strcmp(text,"{00000000000000000000000000000000}"));free(text);
    reader_free(reader);db_tx(pg,LP_SQL_TX_ROLLBACK);PQfinish(pg);
    for(size_t i=0;i<all.n;i++)free(all.v[i].ewkb);free(all.v);
    puts("reader: 4096 tiers, shared frontiers, bounded run projection, display limits and annotation roles passed");
    return 0;
}
