#include "engine_abi_reads.h"
#include "core/engine.h"
#include "db/reader.h"
#include <stdio.h>
#include <stdlib.h>

/* Materialize labels for the elected page in a single Reader batch.
 * Copy by byte count so a T0 NUL is distinct from a missing path. */
typedef struct {
    lp_id id;
    char **text;
    size_t *length;
} Label;

static void render(PGconn *pg,Label *labels,int n,char *error,size_t capacity){
    lp_id *ids=calloc((size_t)n,sizeof *ids);
    if(!ids){snprintf(error,capacity,"Cannot allocate page keys");return;}
    tier0_open(NULL);
    Reader *reader=reader_new(pg);
    reader_error_buffer(reader,error,capacity);
    for(int i=0;i<n;i++)ids[i]=labels[i].id;
    reader_prefetch(reader,ids,(size_t)n,0);
    for(int i=0;i<n && !*error;i++){
        *labels[i].text=reader_full_text(reader,ids+i,labels[i].length);
        if(!*labels[i].text && !*error)snprintf(error,capacity,"Missing selected entity path");
    }
    reader_free(reader);
    free(ids);
}

typedef struct {
    const lp_id *members,*relations,*excluded;
    int32_t n,nr,nx,limit,offset;
    LpEngineSubject *page;
    int rows;
} SubjectPage;

static int read_subjects(PGconn *pg,void *data,char *error,size_t capacity){
    SubjectPage *p=data;
    if(!p->n || !p->nr || !p->limit)return 0;
    LpSubjectProof *proof=calloc((size_t)p->limit,sizeof *proof);
    if(!proof){snprintf(error,capacity,"Cannot allocate subject page");return -1;}
    int n=lp_read_claim_subjects(pg,p->members,p->n,p->relations,p->nr,p->excluded,p->nx,
        p->limit,p->offset,proof,error,capacity);
    if(n>0){
        Label *labels=calloc((size_t)n,sizeof *labels);
        p->page=calloc((size_t)n,sizeof *p->page);
        p->rows=n;
        if(!labels || !p->page)snprintf(error,capacity,"Cannot allocate subject results");
        else{
            for(int i=0;i<n;i++){
                const LpSubjectProof *r=proof+i;
                LpEngineSubject *out=p->page+i;
                *out=(LpEngineSubject){.subject=r->subject,.claim=r->claim,.relation=r->relation,
                    .object=r->object,.confidence=r->confidence,.matches=r->matches,.tier=r->tier};
                labels[i]=(Label){out->subject,&out->text,&out->length};
            }
            render(pg,labels,n,error,capacity);
        }
        free(labels);
    }
    free(proof);
    return n;
}

void lp_engine_claim_subjects_free(LpEngineSubject *page,int32_t count){
    if(page)for(int32_t i=0;i<count;i++)free(page[i].text);
    free(page);
}

int32_t lp_engine_claim_subjects(LpEngineHandle *h,
    const lp_id *members,int32_t n,const lp_id *relations,int32_t nr,
    const lp_id *excluded,int32_t nx,int32_t limit,int32_t offset,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancelled,void *context,
    LpEngineSubject **page,int32_t *count,char *error,size_t capacity){
    if(!page || !count || !error || capacity<2)return 2;
    *page=NULL; *count=0; *error=0;
    if(n<0 || nr<0 || nx<0 || limit<0 || offset<0 ||
       (n && !members) || (nr && !relations) || (nx && !excluded)){
        snprintf(error,capacity,"Invalid subject query");
        return 2;
    }
    SubjectPage request={members,relations,excluded,n,nr,nx,limit,offset,NULL,0};
    int32_t rc=lp_engine_read_page(h,authority,NULL,cancelled,context,read_subjects,&request,error,capacity);
    if(rc)lp_engine_claim_subjects_free(request.page,request.rows);
    else{*page=request.page; *count=request.rows;}
    return rc;
}

typedef struct {
    LpNameQuery query;
    LpEngineName *page;
    int64_t total;
    int rows;
} NamePage;

static int read_names(PGconn *pg,void *data,char *error,size_t capacity){
    NamePage *p=data;
    const LpNameFilters *f=&p->query.filters;
    int max=f->cap ? f->cap-f->offset : f->limit;
    if(max>f->limit)max=f->limit;
    LpNameRow *names=max>0 ? calloc((size_t)max,sizeof *names) : NULL;
    if(max>0 && !names){snprintf(error,capacity,"Cannot allocate name page");return -1;}
    int n=lp_read_names(pg,&p->query,names,&p->total,error,capacity);
    if(n>0){
        Label *labels=calloc((size_t)n,sizeof *labels);
        p->page=calloc((size_t)n,sizeof *p->page);
        p->rows=n;
        if(!labels || !p->page)snprintf(error,capacity,"Cannot allocate name results");
        else{
            for(int i=0;i<n;i++){
                const LpNameRow *r=names+i;
                LpEngineName *out=p->page+i;
                *out=(LpEngineName){.id=r->id,.matched=r->matched,.entity_mask=r->entity_mask,
                    .path_mask=r->path_mask,.rating=r->rating,.confidence=r->confidence,
                    .matches=r->matches,.total=r->total,.tier=r->tier,.kind=r->kind,
                    .has_entity_mask=r->has_entity_mask,.has_path=r->has_path,
                    .has_standing=r->has_standing,.truncated=r->truncated};
                labels[i]=(Label){out->id,&out->text,&out->length};
            }
            render(pg,labels,n,error,capacity);
        }
        free(labels);
    }
    free(names);
    return n;
}

void lp_engine_names_free(LpEngineName *page,int32_t count){
    if(page)for(int32_t i=0;i<count;i++)free(page[i].text);
    free(page);
}

int32_t lp_engine_names(LpEngineHandle *h,const LpEngineNameQuery *q,
    const LpEngineAuthorityScope *authority,LpEngineCancelled cancelled,void *context,
    LpEngineName **page,int32_t *count,int64_t *total,char *error,size_t capacity){
    if(!page || !count || !total || !error || capacity<2)return 2;
    *page=NULL; *count=0; *total=0; *error=0;
    if(!q || q->nvariants<0 || q->nmembers<0 || q->ntiers<0 || q->nbits<0 ||
       (q->nvariants && !q->variants) || (q->nmembers && !q->members) ||
       (q->ntiers && !q->tiers) || (q->nbits && !q->entity_bits) ||
       (q->hilbert && q->hilbert[0]>q->hilbert[1]) || (!q->root && !q->hilbert && !q->nvariants && !q->nmembers) ||
       (q->discover!=0 && q->discover!=1) || q->limit<0 || q->offset<0 ||
       q->capacity<0 || (!q->discover && !q->capacity)){
        snprintf(error,capacity,"Invalid name query");
        return 2;
    }
    NamePage request={.query={.filters={.tiers=q->tiers,.ntiers=(size_t)q->ntiers,
        .entity_bits=q->entity_bits,.nbits=(size_t)q->nbits,.required=q->required,
        .hilbert=q->hilbert,.limit=q->limit,.offset=q->offset,.cap=q->capacity},
        .root=q->root,.variants=q->variants,.members=q->members,
        .nvariants=(size_t)q->nvariants,.nmembers=(size_t)q->nmembers,.discover=q->discover!=0}};
    int32_t rc=lp_engine_read_page(h,authority,NULL,cancelled,context,read_names,&request,error,capacity);
    if(rc)lp_engine_names_free(request.page,request.rows);
    else{*page=request.page; *count=request.rows; *total=request.total;}
    return rc;
}
