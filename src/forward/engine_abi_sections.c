/* Only these fixed, prepared binary reads can run on an entity snapshot.
 * The result owns the variable-length fields until the consumer releases it. */
#include "engine_abi_reads.h"
#include "core/engine.h"
#include "db/reader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const int sections[]={
    LP_SQL_INVALID,
    [LP_PAGE_ENTITY_FACETS_DETAIL]=LP_SQL_PAGE_ENTITY_FACETS_DETAIL,
    [LP_PAGE_EVIDENCE_COUNT]=LP_SQL_PAGE_EVIDENCE_COUNT,
    [LP_PAGE_ENTITY_PHYSICALITIES]=LP_SQL_PAGE_ENTITY_PHYSICALITIES,
    [LP_PAGE_CONSENSUS_OUT_LABELED]=LP_SQL_PAGE_CONSENSUS_OUT_LABELED,
    [LP_PAGE_CONSENSUS_IN_LABELED]=LP_SQL_PAGE_CONSENSUS_IN_LABELED,
    [LP_PAGE_TRAJECTORY]=LP_SQL_PAGE_TRAJECTORY,
    [LP_PAGE_EVIDENCE_SERIES_RECEIPT]=LP_SQL_PAGE_EVIDENCE_SERIES_RECEIPT,
    [LP_PAGE_CLAIM_SPIDERS_BY_CLAIMS]=LP_SQL_PAGE_CLAIM_SPIDERS_BY_CLAIMS,
    [LP_PAGE_SALIENT_FACTS]=LP_SQL_PAGE_SALIENT_FACTS,
    [LP_PAGE_LEXICON_RELATIONS]=LP_SQL_PAGE_LEXICON_RELATIONS,
    [LP_PAGE_LEXICON_READINGS]=LP_SQL_PAGE_LEXICON_READINGS,
    [LP_PAGE_LEXICON_DESCRIPTIONS]=LP_SQL_PAGE_LEXICON_DESCRIPTIONS,
    [LP_PAGE_MESH_POSITION]=LP_SQL_PAGE_MESH_POSITION,
    [LP_PAGE_ENTITY_RECORD]=LP_SQL_PAGE_ENTITY_RECORD,
    [LP_PAGE_CONTRAST]=LP_SQL_PAGE_CONTRAST,
    [LP_PAGE_GRAPH_WALK]=LP_SQL_PAGE_GRAPH_WALK,
    [LP_PAGE_GRAPH_WALK_FILTERED]=LP_SQL_PAGE_GRAPH_WALK_FILTERED,
    [LP_PAGE_GRAPH_POINTS]=LP_SQL_PAGE_GRAPH_POINTS,
    [LP_PAGE_PREVIEW_LABELS]=LP_SQL_PAGE_PREVIEW_LABELS,
    [LP_PAGE_RESOLVE_REFS]=LP_SQL_PAGE_RESOLVE_REFS,
    [LP_PAGE_DISPLAY_LABELS]=LP_SQL_PAGE_DISPLAY_LABELS,
    [LP_PAGE_WITNESS_INVENTORY]=LP_SQL_MCP_WITNESS_INVENTORY,
    [LP_PAGE_LEADERBOARD]=LP_SQL_BAND_LEADERS,
    [LP_PAGE_WALK_BRANCHES]=LP_SQL_PAGE_WALK_BRANCHES,
};

typedef struct {
    const LpEngineSectionQuery *query;
    LpEngineSectionRow *rows;
    int n;
} Section;

static int bind_keys(Args *a,const LpEngineSectionQuery *q){
    size_t n=(size_t)q->nids;
    const uint8_t **keys=malloc(sizeof *keys*n);
    size_t *sizes=malloc(sizeof *sizes*n);
    if(!keys || !sizes){free(keys);free(sizes);return 0;}
    for(size_t i=0;i<n;i++){keys[i]=q->ids[i].b;sizes[i]=sizeof(lp_id);}
    arg_bytea_array(a,keys,sizes,n);
    free(keys);free(sizes);
    return 1;
}

static int bind_section(Args *a,const LpEngineSectionQuery *q){
    switch(q->section){
    case LP_PAGE_WITNESS_INVENTORY:
        arg_null(a);break;
    case LP_PAGE_LEADERBOARD:
        if(q->limit<1 || q->fanout<0 || (q->nodes!=0 && q->nodes!=1) ||
           (q->minimum!=INT32_MIN && (q->minimum<0 || q->minimum>INT16_MAX)))return 0;
        arg_null(a);arg_i32(a,q->limit);
        if(q->language)arg_text(a,q->language);else arg_null(a);
        arg_i32(a,q->fanout);
        if(q->minimum==INT32_MIN)arg_null(a);else arg_i16(a,(int16_t)q->minimum);
        arg_bool(a,q->nodes!=0);break;
    case LP_PAGE_WALK_BRANCHES:
        if(q->nterms!=3 || (!q->terms[0] && !q->terms[1]) ||
           q->nodes<1 || q->fanout<1 || q->limit<1)return 0;
        for(int i=0;i<q->nterms;i++){
            if(q->terms[i])arg_text(a,q->terms[i]);else arg_null(a);
        }
        arg_i32(a,q->nodes);arg_i32(a,q->fanout);arg_i32(a,q->limit);break;
    case LP_PAGE_CONTRAST:
        if(q->nids!=2)return 0;
        arg_id(a,q->ids);arg_id(a,q->ids+1);arg_i32(a,q->limit);break;
    case LP_PAGE_LEXICON_RELATIONS:
    case LP_PAGE_LEXICON_READINGS:
    case LP_PAGE_LEXICON_DESCRIPTIONS:
    case LP_PAGE_RESOLVE_REFS:
        if(!q->nterms || (q->section==LP_PAGE_RESOLVE_REFS && q->nterms!=q->nids))return 0;
        if(!bind_keys(a,q))return 0;
        arg_text_array(a,q->terms,(size_t)q->nterms);
        if(q->section==LP_PAGE_LEXICON_READINGS){
            if(q->limit<0)arg_null(a);else arg_i32(a,q->limit);
            if(q->language)arg_text_bin(a,q->language,strlen(q->language));else arg_null(a);
        }
        if(q->section==LP_PAGE_LEXICON_DESCRIPTIONS)arg_i32(a,q->limit);
        break;
    case LP_PAGE_CLAIM_SPIDERS_BY_CLAIMS:
    case LP_PAGE_PREVIEW_LABELS:
    case LP_PAGE_GRAPH_POINTS:
    case LP_PAGE_DISPLAY_LABELS:
        if(!bind_keys(a,q))return 0;
        if(q->section==LP_PAGE_CLAIM_SPIDERS_BY_CLAIMS || q->section==LP_PAGE_PREVIEW_LABELS)
            arg_i32(a,q->limit);
        break;
    default:
        if(q->nids!=1)return 0;
        arg_id(a,q->ids);
        switch(q->section){
        case LP_PAGE_CONSENSUS_OUT_LABELED:
        case LP_PAGE_CONSENSUS_IN_LABELED:arg_i32(a,q->limit);break;
        case LP_PAGE_EVIDENCE_SERIES_RECEIPT:arg_i32(a,q->limit);arg_i16(a,(int16_t)q->fanout);break;
        case LP_PAGE_SALIENT_FACTS:arg_i32(a,q->limit);arg_bool(a,q->fanout!=0);break;
        case LP_PAGE_MESH_POSITION:arg_i32(a,q->limit);arg_i32(a,q->fanout);break;
        case LP_PAGE_GRAPH_WALK:
        case LP_PAGE_GRAPH_WALK_FILTERED:
            arg_i32(a,q->limit);arg_i32(a,q->fanout);arg_i32(a,q->nodes);
            if(q->section==LP_PAGE_GRAPH_WALK_FILTERED){
                if(q->nterms)arg_text_array(a,q->terms,(size_t)q->nterms);else arg_null(a);
                if(q->minimum==INT32_MIN)arg_null(a);else arg_i16(a,(int16_t)q->minimum);
                if(q->maximum==INT32_MIN)arg_null(a);else arg_i16(a,(int16_t)q->maximum);
                arg_i64(a,q->witnesses);
            }
        }
    }
    return 1;
}

void lp_engine_section_free(LpEngineSectionRow *rows,int32_t count){
    (void)count;
    if(!rows)return;
    PQclear(rows->owner);
    free(rows->values);free(rows->lengths);free(rows);
}

static int read_section(PGconn *pg,void *context,char *error,size_t cap){
    Section *s=context;
    const LpEngineSectionQuery *q=s->query;
    Args args={0};
    if(!bind_section(&args,q)){
        args_free(&args);snprintf(error,cap,"Cannot bind entity section %d",q->section);return -1;
    }
    PGresult *r=db_call_try(pg,sections[q->section],&args,error,cap);
    args_free(&args);
    if(!r)return -1;
    s->n=PQntuples(r);
    if(!s->n){PQclear(r);return 0;}
    int cols=PQnfields(r);
    size_t cells=(size_t)s->n*cols;
    LpEngineSectionRow *rows=s->rows=calloc((size_t)s->n,sizeof *rows);
    if(rows){
        rows->owner=r;
        rows->values=calloc(cells,sizeof *rows->values);
        rows->lengths=calloc(cells,sizeof *rows->lengths);
    }
    if(!rows || !rows->values || !rows->lengths){
        if(!rows)PQclear(r);
        snprintf(error,cap,"Cannot allocate entity section");return -1;
    }
    for(int i=0;i<s->n;i++){
        rows[i].values=rows->values+(size_t)i*cols;
        rows[i].lengths=rows->lengths+(size_t)i*cols;
        rows[i].columns=cols;
        for(int j=0;j<cols;j++){
            rows[i].lengths[j]=PQgetisnull(r,i,j)?-1:PQgetlength(r,i,j);
            rows[i].values[j]=PQgetvalue(r,i,j);
        }
    }
    return s->n;
}

int32_t lp_engine_entity_section(LpEngineHandle *h,const LpEngineSectionQuery *q,const char *snapshot,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancel,void *context,
    LpEngineSectionRow **out,int32_t *count,char *error,size_t cap){
    if(!out || !count || !error || cap<2)return 2;
    *out=NULL;*count=0;*error=0;
    if(!q || q->section<=0 || (size_t)q->section>=sizeof sections/sizeof *sections ||
       ((q->section==LP_PAGE_WITNESS_INVENTORY || q->section==LP_PAGE_LEADERBOARD ||
         q->section==LP_PAGE_WALK_BRANCHES) ? q->nids!=0 : !q->ids || q->nids<1) ||
       q->nterms<0 || (q->nterms && !q->terms)){
        snprintf(error,cap,"Invalid entity section");return 2;
    }
    Section s={.query=q};
    int rc=lp_engine_read_page(h,authority,snapshot,cancel,context,read_section,&s,error,cap);
    if(rc)lp_engine_section_free(s.rows,s.n);
    else{*out=s.rows;*count=s.n;}
    return rc;
}
