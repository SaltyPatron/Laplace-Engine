/* Compose an indexed surface sequence, including range tokens. Decimal-indexed
 * rows are syntactic positions and do not add surface bytes. Selector operands,
 * separator and adjacency policy are compiled from the recipe. */
#include "record_surface.h"
#include "record_values.h"
#include "record_output.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SURFACE_WORD=1, SURFACE_RANGE, SURFACE_EMPTY };
typedef struct {
    int32_t scope; uint32_t first, last; uint8_t kind, adjoining;
    const SemanticValue *form;
} SurfaceRow;
typedef struct { SurfaceRow *rows; uint32_t count; } SurfaceRows;

static void invalid_surface(const RecordWorker *worker, const char *reason){
    /* This path terminates the process; retain the thread's source context
     * before clearing it so a bad sentence identifies its file and offset. */
    const File *file=table_reading_file(NULL);
    fprintf(stderr,"%s: %s at byte %llu: invalid indexed surface: %s\n",
        worker->r->name,file ? file->path : "(unknown input)",
        (unsigned long long)worker->kr.at,reason); exit(2);
}
static const SemanticValue *scalar(const SemanticRecord *record, int32_t at){
    if (at<0) return NULL;
    const SemanticValue *value=&record->n[at];
    while (value->kind==S_GROUP) {
        int32_t child=record_field_first(value);
        if (child<0 || record_field_next(&record->n[child])>=0) return NULL;
        value=&record->n[child];
    }
    return value;
}
static int number(const uint8_t *bytes, uint32_t length, uint32_t *at, uint32_t *out){
    uint32_t begin=*at, n=0;
    while (*at<length && bytes[*at]>='0' && bytes[*at]<='9') {
        unsigned digit=bytes[(*at)++]-'0';
        if (n>(UINT32_MAX-digit)/10) return 0;
        n=n*10+digit;
    }
    *out=n; return *at>begin;
}
/* A publisher's delimited field axis is independent of the UAX #29 path
 * used to identify the original surface. Compare nonempty fields byte for
 * byte without rewriting either value or searching for a matching word. */
typedef struct { const uint8_t *p; uint32_t remaining; } FieldCursor;
static int field_next(FieldCursor *cursor,const FieldAlignment *v,FieldCursor *field){
    const uint8_t *sep=(const uint8_t *)v->separator;
    while (cursor->remaining>=v->length && !memcmp(cursor->p,sep,v->length)) {
        cursor->p+=v->length; cursor->remaining-=v->length;
    }
    if (!cursor->remaining) return 0;
    field->p=cursor->p;
    while (cursor->remaining && (cursor->remaining<v->length || memcmp(cursor->p,sep,v->length))) {
        cursor->p++; cursor->remaining--;
    }
    field->remaining=(uint32_t)(cursor->p-field->p);
    return 1;
}
static int field_ordinal(const SemanticValue *value,uint32_t *ordinal){
    uint32_t at=0;
    return value && number(value->val,value->vlen,&at,ordinal) && at==value->vlen;
}
typedef struct FieldAxis {
    const FieldAlignment *format;
    FieldCursor *fields;
    size_t count;
    struct FieldAxis *next;
} FieldAxis;
static FieldAxis *find_axis(FieldAxis *axis,const FieldAlignment *v){
    for (;axis;axis=axis->next)
        if (v->length==axis->format->length && !memcmp(v->separator,axis->format->separator,v->length)) return axis;
    return NULL;
}
/* Allocate in the record frame before individual compositions can restore
 * their scratch marks. All annotations on one source share its field index. */
void record_prepare_field_axes(RecordWorker *k,const SemanticRecord *t){
    size_t bytes=t->count*sizeof *k->field_axes;
    k->field_axes=scratch_alloc(bytes);
    memset(k->field_axes,0,bytes);
    for (int i=0;i<k->s->nthing;i++) {
        const Thing *th=&k->s->thing[i];
        const FieldAlignment *v=&th->alignment;
        if (!v->length) continue;
        for (uint32_t g=0;g<t->count;g++) {
            if (t->n[g].kind!=S_GROUP || !record_field_matches(&t->n[g],th->tier)) continue;
            const SemanticValue *source=scalar(t,record_select_first(t,(int32_t)g,v->source));
            if (!source) continue;
            FieldAxis **head=&k->field_axes[source-t->n];
            if (find_axis(*head,v)) continue;
            FieldAxis *axis=scratch_alloc(sizeof *axis);
            *axis=(FieldAxis){.format=v,.next=*head};
            *head=axis;
            FieldCursor input={source->val,source->vlen},field;
            size_t capacity=0;
            while (field_next(&input,v,&field)) {
                if (axis->count==capacity) {
                    capacity=capacity ? capacity*2 : 8;
                    FieldCursor *grown=scratch_alloc(capacity*sizeof *grown);
                    if (axis->count) memcpy(grown,axis->fields,axis->count*sizeof *grown);
                    axis->fields=grown;
                }
                axis->fields[axis->count++]=field;
            }
        }
    }
}
int record_fields_aligned(const RecordWorker *k,const SemanticRecord *t,int32_t scope,const FieldAlignment *v){
    const SemanticValue *source=scalar(t,record_select_first(t,scope,v->source));
    const SemanticValue *form=scalar(t,record_select_first(t,scope,v->surface));
    int32_t at=record_select_first(t,scope,v->first);
    if (!source || !form || at<0) return 0;
    const FieldAxis *axis=find_axis(k->field_axes[source-t->n],v);
    if (!axis) return 0;
    FieldCursor expected={form->val,form->vlen}, b;
    int list=!v->last[0] && t->n[at].kind==S_GROUP;
    if (list) at=record_field_first(&t->n[at]);
    do {
        uint32_t first,last;
        if (!field_ordinal(scalar(t,at),&first)) return 0;
        last=first;
        if (v->last[0] && (!field_ordinal(scalar(t,record_select_first(t,scope,v->last)),&last) || last<first)) return 0;
        if (last>=axis->count) return 0;
        for (size_t next=first;next<=last;next++) {
            FieldCursor a=axis->fields[next];
            if (!field_next(&expected,v,&b) || a.remaining!=b.remaining || memcmp(a.p,b.p,a.remaining)) return 0;
        }
        at=list ? record_field_next(&t->n[at]) : -1;
    } while (at>=0);
    return !field_next(&expected,v,&b);
}
static int index_row(const SemanticValue *value, SurfaceRow *row){
    if (!value) return 0;
    uint32_t at=0;
    if (!number(value->val,value->vlen,&at,&row->first)) return 0;
    row->last=row->first; row->kind=SURFACE_WORD;
    if (at==value->vlen) return row->first!=0;
    uint8_t separator=value->val[at++];
    if ((separator!='-' && separator!='.') || !number(value->val,value->vlen,&at,&row->last) || at!=value->vlen) return 0;
    row->kind=separator=='-' ? SURFACE_RANGE : SURFACE_EMPTY;
    return row->kind==SURFACE_RANGE ? row->first && row->last>row->first : row->last!=0;
}
static SurfaceRows rows_of(RecordWorker *worker, const SemanticRecord *record, int32_t root){
    const SurfaceProgram *program=&worker->s->surface;
    size_t capacity=record->n[root].arity;
    SurfaceRows out={.rows=scratch_alloc((capacity?capacity:1)*sizeof(SurfaceRow))};
    uint32_t previous=0, covered=0;
    for (int32_t child=record_field_first(&record->n[root]); child>=0; child=record_field_next(&record->n[child])) {
        if (!record_field_matches(&record->n[child],program->row)) continue;
        SurfaceRow row={.scope=child};
        if (program->linear) {
            row.first=row.last=++previous; row.kind=SURFACE_WORD;
        } else if (!index_row(scalar(record,record_select_first(record,child,program->key)),&row)) invalid_surface(worker,"invalid index notation");
        row.form=scalar(record,record_select_first(record,child,program->form));
        if (row.kind!=SURFACE_EMPTY && (!row.form || !row.form->vlen)) invalid_surface(worker,"surface row has no form");
        if (!program->linear && row.kind==SURFACE_WORD) {
            if (row.first!=previous+1) invalid_surface(worker,"word indices are not consecutive");
            previous=row.first;
        } else if (row.kind==SURFACE_RANGE) {
            if (row.first!=previous+1 || row.first<=covered) invalid_surface(worker,"overlapping or misplaced range");
            covered=row.last;
        } else if (row.first!=previous) invalid_surface(worker,"empty position is not after its anchor");
        const SemanticValue *adjacency=program->linear ? NULL : scalar(record,record_select_first(record,child,program->adjoining));
        row.adjoining=(uint8_t)(adjacency && adjacency->vlen==program->adjoining_length &&
                               !memcmp(adjacency->val,program->adjoining_value,adjacency->vlen));
        if (out.count>=capacity) invalid_surface(worker,"row count exceeds its prepared scope");
        out.rows[out.count++]=row;
    }
    if (!previous || covered>previous) invalid_surface(worker,"incomplete surface sequence");
    return out;
}
/* A sentence witnesses its ordered analyses. The values of either axis
 * can be shared across sentences with entirely different vocabulary.
 * No recursive head expansion, source keys or duplicate lexical votes. */
static void emit_axis(RecordWorker *worker, Ref sentence, const char *name, Ref *values, uint32_t n){
    Ref layer=n==1 ? values[0] : compose(values,n,ref_above(values,n));
    Ref claim[]={sentence,record_text((const uint8_t *)name,strlen(name)),layer};
    record_emit_claim_once(worker,claim,3);
}

/* Only the basic axis is a tree. Enhanced dependencies can have multiple
 * parents and cycles. Check the known portion even when an axis is partial. */
static void check_parents(RecordWorker *worker, const uint32_t *parent, uint32_t n){
    uint8_t *state=scratch_alloc((size_t)n+1);
    memset(state,0,(size_t)n+1);
    uint32_t roots=0,missing=0;
    for (uint32_t i=1;i<=n;i++){
        if (parent[i]==UINT32_MAX) missing++;
        if (!parent[i] && ++roots>1) invalid_surface(worker,"multiple basic roots");
        uint32_t j=i;
        while (j && j!=UINT32_MAX && !state[j]) { state[j]=1; j=parent[j]; }
        if (j && j!=UINT32_MAX && state[j]==1) invalid_surface(worker,"cycle in basic heads");
        j=i;
        while (j && j!=UINT32_MAX && state[j]==1) { state[j]=2; j=parent[j]; }
    }
    if (!roots && !missing) invalid_surface(worker,"no basic root");
}

static Ref position_ref(uint32_t number){
    char digits[16];
    int n=snprintf(digits,sizeof digits,"%u",number);
    Ref ref=record_text((const uint8_t *)digits,(size_t)n);
    ref.said=0;
    return ref;
}

static uint64_t node_key(const SurfaceRow *row){
    return ((uint64_t)row->first<<32) | (row->kind==SURFACE_EMPTY ? row->last : 0);
}

static uint32_t endpoint(RecordWorker *worker,const SurfaceRow **nodes,uint32_t count,
                         const SemanticValue *head){
    if (head && head->vlen==1 && head->val[0]=='0') return 0;
    SurfaceRow target={0};
    if (!index_row(head,&target) || target.kind==SURFACE_RANGE)
        invalid_surface(worker,"invalid enhanced endpoint");
    uint64_t key=node_key(&target);
    uint32_t lo=0,hi=count;
    while (lo<hi) {
        uint32_t mid=lo+(hi-lo)/2;
        if (node_key(nodes[mid])<key) lo=mid+1; else hi=mid;
    }
    if (lo==count || node_key(nodes[lo])!=key) invalid_surface(worker,"missing enhanced endpoint");
    return lo+1;
}

/* Read the parsed edge fields, never re-split the publisher's text. Number
 * syntactic nodes in reading order. Decimal source keys remain local to this
 * record. A sparse ordered edge list preserves gaps and extra heads. */
static void enhanced_axis(RecordWorker *worker,const SemanticRecord *record,Ref sentence,
                          SurfaceRows rows,const lp_bank *bank){
    const SurfaceProgram *p=&worker->s->surface;
    const SurfaceRow **nodes=scratch_alloc(rows.count*sizeof *nodes);
    uint32_t count=0,capacity=0,empty_count=0;
    for (uint32_t i=0;i<rows.count;i++){
        const SurfaceRow *row=&rows.rows[i];
        if (row->kind==SURFACE_RANGE) continue;
        if (count && node_key(nodes[count-1])>=node_key(row))
            invalid_surface(worker,"duplicate or unordered syntactic position");
        nodes[count++]=row;
        if (row->kind==SURFACE_EMPTY) empty_count++;
        int32_t group=record_select_first(record,row->scope,p->edges);
        if (group>=0) capacity+=record->n[group].arity;
    }
    if (!capacity && !empty_count) return;
    Ref *edges=capacity ? scratch_alloc(capacity*sizeof *edges) : NULL;
    Ref *empty=empty_count ? scratch_alloc(empty_count*sizeof *empty) : NULL;
    uint32_t used=0,ne=0;
    for (uint32_t i=0;i<count;i++){
        const SurfaceRow *row=nodes[i];
        if (row->kind==SURFACE_EMPTY) {
            Ref item[]={position_ref(i+1),{0}};
            if (row->form && row->form->vlen) {
                item[1]=record_text(row->form->val,row->form->vlen);
                item[1].said=0;
                empty[ne]=compose(item,2,ref_above(item,2));
            } else empty[ne]=item[0];
            empty[ne++].said=0;
        }
        int32_t group=record_select_first(record,row->scope,p->edges);
        if (group<0) continue;
        for (int32_t edge=record_field_first(&record->n[group]);edge>=0;edge=record_field_next(&record->n[edge])){
            if (!record_field_matches(&record->n[edge],p->edge)) continue;
            int32_t key=record_select_first(record,edge,p->edge_head);
            int32_t relation=record_select_first(record,edge,p->edge_relation);
            uint32_t target=endpoint(worker,nodes,count,scalar(record,key));
            Ref label;
            if (used>=capacity || relation<0 || !record_value(worker,record,relation,&label,0))
                invalid_surface(worker,"invalid enhanced relation");
            label.said=0;
            Ref parts[]={position_ref(i+1),label,position_ref(target)};
            Ref arc=compose(parts,3,ref_above(parts,3));
            arc.said=0;
            if (bank){
                int64_t slot=lp_highway_slot(HW,bank->list,&label.id);
                if (slot>=0) table_mark_bank(&arc.id,bank,(uint32_t)slot);
            }
            edges[used++]=arc;
        }
    }
    if (ne) emit_axis(worker,sentence,p->empty_axis,empty,ne);
    if (used) emit_axis(worker,sentence,p->edge_axis,edges,used);
}

void record_surface_annotations(RecordWorker *worker,const SemanticRecord *record,int32_t root){
    const SurfaceProgram *p=&worker->s->surface;
    Ref sentence;
    if (!record_thing(worker,record,root,&sentence,0))
        invalid_surface(worker,"annotations require a sentence");
    size_t mark=scratch_mark();
    SurfaceRows rows=rows_of(worker,record,root);
    uint32_t n=0;
    for (uint32_t i=0;i<rows.count;i++) if (rows.rows[i].kind==SURFACE_WORD) n++;
    Ref *tags=scratch_alloc(n*sizeof(Ref)), *arcs=scratch_alloc(n*sizeof(Ref));
    const lp_bank *bank=HW ? lp_highway_bank(HW,p->relation_bank) : NULL;
    const lp_bank *tag_bank=HW ? lp_highway_bank(HW,p->tag_bank) : NULL;
    if (HW && (!bank || strcmp(bank->carrier,"occurrence") || !tag_bank || strcmp(tag_bank->carrier,"entity")))
        invalid_surface(worker,"unknown annotation bank or incompatible carrier");
    uint32_t *parent=scratch_alloc(((size_t)n+1)*sizeof *parent);
    memset(parent,0xff,((size_t)n+1)*sizeof *parent);
    uint32_t nt=0,na=0;
    for (uint32_t i=0;i<rows.count;i++){
        const SurfaceRow *row=&rows.rows[i];
        /* Multiword forms and enhanced empty nodes are not basic word
         * positions. rows_of has checked the consecutive word ordinals. */
        if (row->kind!=SURFACE_WORD) continue;
        int32_t tag=record_select_first(record,row->scope,p->tag);
        if (tag>=0 && record_value(worker,record,tag,&tags[nt],0)){
            tags[nt].said=0;
            nt++;
        }
        const SemanticValue *head=scalar(record,record_select_first(record,row->scope,p->head));
        uint32_t target=0,at=0;
        int32_t relation=record_select_first(record,row->scope,p->relation);
        Ref label;
        if (!head || !head->vlen || record_value_empty(worker->s,head)) continue;
        if (!number(head->val,head->vlen,&at,&target) || at!=head->vlen)
            invalid_surface(worker,"invalid basic head");
        /* Leave dangling keys to the recipe's refer diagnostic. No aligned
         * claims can be made for this record until the target resolves. */
        if (target>n) { scratch_restore(mark); return; }
        parent[row->first]=target;
        if (relation<0 || !record_value(worker,record,relation,&label,0)) continue;
        if (target==row->first) invalid_surface(worker,"self-referential basic head");
        int64_t delta=target ? (int64_t)target-row->first : 0;
        char offset[24];
        int len=snprintf(offset,sizeof offset,"%lld",(long long)delta);
        Ref pair[]={label,record_text((const uint8_t *)offset,(size_t)len)};
        pair[0].said=pair[1].said=0;
        Ref arc=compose(pair,2,ref_above(pair,2));
        arc.said=0;
        if (bank){
            int64_t slot=lp_highway_slot(HW,bank->list,&label.id);
            if (slot>=0) table_mark_bank(&arc.id,bank,(uint32_t)slot);
        }
        arcs[na++]=arc;
    }
    /* A partial layer would shift later occurrences. Token testimony is
     * independent, including for sources that supply only one axis. */
    check_parents(worker,parent,n);
    if (p->edges[0]) enhanced_axis(worker,record,sentence,rows,bank);
    if (nt==n && n) emit_axis(worker,sentence,p->tag_bank,tags,n);
    if (na==n && n) emit_axis(worker,sentence,p->relation_bank,arcs,n);
    scratch_restore(mark);
}
static int surface_row(const SurfaceRow *row, uint32_t *covered){
    if (row->kind==SURFACE_EMPTY) return 0;
    if (row->kind==SURFACE_RANGE) { *covered=row->last; return 1; }
    return row->first>*covered;
}
static size_t skip_spacing(const SurfaceProgram *program, const SemanticValue *text, size_t at){
    while (at<text->vlen) {
        size_t next=at; uint32_t cp;
        if (!lp_utf8_next(text->val,text->vlen,&next,&cp) || !lp_flags_get(program->flags,cp,program->white_space)) break;
        at=next;
    }
    return at;
}
static int same_tokens(const SurfaceProgram *program, const SemanticValue *text, const SurfaceRows *rows){
    size_t at=0; uint32_t covered=0;
    for (uint32_t i=0; i<rows->count; i++) if (surface_row(&rows->rows[i],&covered)) {
        const SemanticValue *form=rows->rows[i].form;
        at=skip_spacing(program,text,at);
        if (form->vlen>text->vlen-at || memcmp(form->val,text->val+at,form->vlen)) return 0;
        at+=form->vlen;
    }
    return skip_spacing(program,text,at)==text->vlen;
}
int record_surface_text(RecordWorker *worker, const SemanticRecord *record, int32_t root, Ref *out){
    const SurfaceProgram *program=&worker->s->surface;
    if (!program->thing || !record_field_matches(&record->n[root],program->tier)) return 0;
    size_t mark=scratch_mark(), length=0; SurfaceRows rows=rows_of(worker,record,root);
    uint32_t covered=0, characters=0; const SurfaceRow *previous=NULL;
    for (uint32_t i=0; i<rows.count; i++) if (surface_row(&rows.rows[i],&covered)) {
        size_t separator=previous && !previous->adjoining ? program->separator_length : 0;
        if (separator>SIZE_MAX-length || rows.rows[i].form->vlen>SIZE_MAX-length-separator) invalid_surface(worker,"surface exceeds address space");
        length+=separator+rows.rows[i].form->vlen; previous=&rows.rows[i];
        if (program->linear) {
            const SemanticValue *form=rows.rows[i].form; uint32_t count=0;
            for (uint32_t byte=0; byte<form->vlen; byte++) count+=(form->val[byte]&0xc0)!=0x80;
            if (count>UINT32_MAX-characters) invalid_surface(worker,"surface character position overflow");
            SurfacePosition position={characters,characters+count};
            worker->surface_positions[rows.rows[i].scope]=position;
            worker->surface_positions[form-record->n]=position;
            characters+=count;
        }
    }
    if (program->linear) worker->surface_positions[root]=(SurfacePosition){0,characters};
    uint8_t *bytes=scratch_alloc(length); size_t used=0; covered=0; previous=NULL;
    for (uint32_t i=0; i<rows.count; i++) if (surface_row(&rows.rows[i],&covered)) {
        if (previous && !previous->adjoining) { memcpy(bytes+used,program->separator,program->separator_length); used+=program->separator_length; }
        memcpy(bytes+used,rows.rows[i].form->val,rows.rows[i].form->vlen); used+=rows.rows[i].form->vlen; previous=&rows.rows[i];
    }
    const SemanticValue *declared=program->linear ? NULL : scalar(record,record_select_first(record,root,program->verify));
    if (declared && (declared->vlen!=length || memcmp(declared->val,bytes,length)) &&
        (!program->preserve_spacing || !same_tokens(program,declared,&rows)))
        invalid_surface(worker,"declared text differs from the composed tokens");
    /* The declared sentence is authoritative about its original whitespace.
     * Preserve those bytes while independently retaining all token layers. */
    *out=declared ? record_text(declared->val,declared->vlen) : record_text(bytes,length);
    out->said=0; scratch_restore(mark); return 1;
}
int record_surface_position(RecordWorker *worker, const SemanticRecord *record, int32_t scope,
    int last, Ref *out, int depth){
    const SurfaceProgram *program=&worker->s->surface;
    if (!program->linear || !worker->surface_positions || scope<0 || (uint32_t)scope>=record->count) return 0;
    if (worker->surface_positions[scope].first==UINT32_MAX) {
        int32_t root=scope;
        while (root>=0 && !record_field_matches(&record->n[root],program->tier)) root=record->n[root].parent;
        Ref surface;
        if (root<0 || !record_thing(worker,record,root,&surface,depth+1)) return 0;
    }
    SurfacePosition position=worker->surface_positions[scope];
    if (position.first==UINT32_MAX || position.end<=position.first) return 0;
    uint32_t value=last ? position.end-1 : position.first;
    uint8_t digits[10]; size_t count=0;
    do { digits[count++]=(uint8_t)('0'+value%10); value/=10; } while (value);
    for (size_t a=0,b=count-1; a<b; a++,b--) {
        uint8_t byte=digits[a]; digits[a]=digits[b]; digits[b]=byte;
    }
    *out=record_text(digits,count); out->said=0; return 1;
}
uint32_t record_surface_parts(RecordWorker *worker, const SemanticRecord *record, int32_t root, Ref *parts, uint32_t capacity){
    const SurfaceProgram *program=&worker->s->surface;
    if (!program->thing || program->linear || !record_field_matches(&record->n[root],program->tier)) return 0;
    size_t mark=scratch_mark(); SurfaceRows rows=rows_of(worker,record,root);
    Ref *tokens=scratch_alloc((size_t)rows.count*sizeof(Ref)), *bindings=scratch_alloc((size_t)rows.count*sizeof(Ref));
    Ref *components=scratch_alloc((size_t)rows.count*sizeof(Ref));
    uint32_t nt=0, nb=0, covered=0;
    for (uint32_t i=0; i<rows.count; i++) {
        SurfaceRow *row=&rows.rows[i];
        if (surface_row(row,&covered)) tokens[nt++]=record_text(row->form->val,row->form->vlen);
        if (row->kind!=SURFACE_RANGE) continue;
        uint32_t count=0;
        for (uint32_t j=i+1; j<rows.count && rows.rows[j].first<=row->last; j++) {
            SurfaceRow *component=&rows.rows[j]; if (component->kind!=SURFACE_WORD) continue;
            components[count++]=record_text(component->form->val,component->form->vlen);
        }
        if (count!=row->last-row->first+1) invalid_surface(worker,"range components are incomplete");
        Ref component_path=compose(components,count,ref_above(components,count));
        Ref pair[2]={record_text(row->form->val,row->form->vlen),component_path};
        bindings[nb++]=compose(pair,2,ref_above(pair,2));
    }
    uint32_t n=0;
    if (nt && n<capacity) parts[n++]=nt==1 ? tokens[0] : compose(tokens,nt,ref_above(tokens,nt));
    if (nb && n<capacity) parts[n++]=nb==1 ? bindings[0] : compose(bindings,nb,ref_above(bindings,nb));
    if ((nt!=0)+(nb!=0)>capacity) invalid_surface(worker,"record has no capacity for surface structure");
    scratch_restore(mark); return n;
}
