/* Qualifiers are claims on a particular statement. Positions and signed
 * year bounds stay attached to that statement through catalog joins. */
#include "program_endpoints.h"
#include <unicode/uchar.h>

static void prompt_years(State *st){
    if (!st->prompt_text) return;
    for (int i=0;i<st->nocc;i++) {
        if (!st->composed[i]) continue;
        size_t at=st->occ_off[i],len=st->occ_len[i];
        if (at>st->prompt_len || len>st->prompt_len-at) { st->path_error=1; return; }
        size_t end=at+len;
        int year=0, digits=0;
        while (at<end) {
            uint32_t cp;
            if (!lp_utf8_next(st->prompt_text,end,&at,&cp)) { st->path_error=1; return; }
            int digit=u_charDigitValue((UChar32)cp);
            if (digit<0 || ++digits>4) { digits=0; break; }
            year=10*year+digit;
        }
        if (digits==4) lp_push(&st->years,((YearPosition){i,year}));
    }
}

/* A signed ISO year is the first numeric child of a decomposed date.
 * Unpack only that child. Neither labels nor dates are rendered. */
static int year_child(Reader *rd,const lp_id *value,lp_id *key,int *sign){
    lp_id prefix[3];
    size_t n=reader_parts(rd,value,prefix,3);
    *sign=1;
    if (!n) return 0;
    int64_t first=lp_tier0_codepoint(T0,prefix);
    int after=first=='+' || first=='-';
    if (first=='-') *sign=-1;
    if (n<=(size_t)after+1 || lp_tier0_codepoint(T0,prefix+after+1)!='-') return 0;
    *key=prefix[after];
    return 1;
}

static bool decode_year(Reader *rd,const lp_id *key,int sign,int *out){
    lp_id digits[sizeof(int)*CHAR_BIT];
    size_t n=reader_parts(rd,key,NULL,0);
    if (n<4 || n>sizeof digits/sizeof *digits || reader_parts(rd,key,digits,n)!=n) return false;
    int y=0;
    for (size_t j=0;j<n;j++) {
        int64_t cp=lp_tier0_codepoint(T0,digits+j);
        if (cp<0) return false;
        int d=u_charDigitValue((UChar32)cp);
        if (d<0 || y>(INT_MAX-d)/10) return false;
        y=y*10+d;
    }
    *out=y*sign;
    return true;
}

void catalog_qualifiers(State *st,const EndpointRows *rows){
    const Firmware *fw=st->fw;
    if (!rows->n || (!fw->ncatalog_end && !fw->ncatalog_start)) return;
    if (!st->catalog_dates) {
        st->catalog_dates=lp_idmap_sized(sizeof(size_t));
        prompt_years(st);
    }
    lp_idmap *claims=lp_idmap_new();
    for (int i=0;i<rows->n;i++) {
        lp_claim_parts p;
        const Hold *h=rows->rows+i;
        if (lp_idmap_find(st->catalog_dates,&h->entity)<0 && catalog_statement(h,&p))
            lp_idmap_put(claims,&h->entity,NULL);
    }
    size_t count=lp_idmap_count(claims);
    if (!count) { lp_idmap_free(claims); return; }
    lp_id rels[FW_CHAIN*2];
    memcpy(rels,fw->catalog_end_id,(size_t)fw->ncatalog_end*sizeof *rels);
    memcpy(rels+fw->ncatalog_end,fw->catalog_start_id,(size_t)fw->ncatalog_start*sizeof *rels);
    EndpointRows q=read_subject_predicates(st,lp_idmap_keys(claims),(int)count,rels,
                                            fw->ncatalog_end+fw->ncatalog_start);
    if (envelope_hit(st)) { release_endpoint_rows(&q); lp_idmap_free(claims); return; }
    for (size_t i=0;i<count;i++)
        *(size_t *)lp_idmap_get(st->catalog_dates,lp_idmap_key(claims,i),NULL)=0;
    typedef struct { size_t slot; lp_id value, year; int sign; } Pending;
    lp_vec(Pending) pending={0};
    Ids values={0},years={0};
    for (int i=0;i<q.n;i++) {
        lp_claim_parts p;
        if (!catalog_statement(q.rows+i,&p) || lp_idmap_find(claims,&p.subj)<0) continue;
        int j=0;
        while (j<fw->ncatalog_end+fw->ncatalog_start && !lp_id_eq(&p.rel,rels+j)) j++;
        if (j==fw->ncatalog_end+fw->ncatalog_start) continue;
        size_t *head=lp_idmap_lookup(st->catalog_dates,&p.subj);
        lp_push(&st->boundaries,((CatalogDate){.previous=*head,.claim=q.rows[i].entity,.end=j<fw->ncatalog_end}));
        *head=st->boundaries.n;
        if (st->years.n) {
            lp_push(&values,p.obj);
            lp_push(&pending,((Pending){.slot=*head-1,.value=p.obj}));
        }
    }
    release_endpoint_rows(&q);
    lp_idmap_free(claims);
    if (pending.n) {
        uint64_t before=reader_trips(st->rd);
        reader_prefetch_direct(st->rd,values.v,values.n);
        for (size_t j=0;j<pending.n;j++) {
            Pending *p=pending.v+j;
            if (year_child(st->rd,&p->value,&p->year,&p->sign)) lp_push(&years,p->year);
            else p->sign=0;
        }
        reader_prefetch_direct(st->rd,years.v,years.n);
        for (size_t j=0;j<pending.n;j++) {
            Pending *p=pending.v+j;
            CatalogDate *d=st->boundaries.v+p->slot;
            d->known=p->sign && decode_year(st->rd,&p->year,p->sign,&d->year);
        }
        uint64_t trips=reader_trips(st->rd)-before;
        st->trips+=trips; st->work.db_probes+=trips;
    }
    lp_vec_free(&values); lp_vec_free(&years); lp_vec_free(&pending);
}

static size_t date_head(const State *st,const lp_id *claim){
    const size_t *head=st->catalog_dates ? lp_idmap_lookup(st->catalog_dates,claim) : NULL;
    return head ? *head : 0;
}

/* The year intersects an interval if a start has occurred and there is
 * no intervening end. Same-year ends still overlap that year's query.
 * Do not span an unrecorded gap between distinct tenures. */
static int overlaps_year(const State *st,size_t head,int year){
    bool start=false,end=false,future_start=false;
    int latest_start=INT_MIN,latest_end=INT_MIN;
    for (size_t k=head;k;k=st->boundaries.v[k-1].previous) {
        const CatalogDate *d=st->boundaries.v+k-1;
        if (!d->known) return 0;
        if (d->end) {
            end=true;
            if (d->year<year && d->year>latest_end) latest_end=d->year;
        } else {
            start=true;
            if (d->year>year) future_start=true;
            else if (d->year>latest_start) latest_start=d->year;
        }
    }
    if (!start) return latest_end==INT_MIN;
    if (!end && future_start && latest_start!=year) return 0;
    return latest_start>latest_end;
}

int catalog_time(const State *st,const lp_id *claim,const Bits *basis,Bits *support){
    size_t head=date_head(st,claim);
    if (!head) return 1;
    Bits matches={0};
    for (size_t j=0;basis && j<st->years.n;j++) {
        YearPosition p=st->years.v[j];
        int i=0;
        for (;i<st->nocc;i++)
            if (st->sentence[i]==st->sentence[p.occurrence] && bit_test(basis,i)) break;
        if (i==st->nocc) continue;
        if (!overlaps_year(st,head,p.year)) return 0;
        bit_set(st->pool,&matches,p.occurrence);
    }
    if (bit_any(&matches)) {
        if (support) bit_union(st->pool,support,&matches);
        return 1;
    }
    for (size_t k=head;k;k=st->boundaries.v[k-1].previous)
        if (st->boundaries.v[k-1].end) return 0;
    return 1;
}

size_t catalog_dates_proof(State *st,size_t proof,const lp_id *claim){
    for (size_t k=date_head(st,claim);k;k=st->boundaries.v[k-1].previous)
        proof=catalog_append(st,proof,st->boundaries.v[k-1].claim);
    return proof;
}
