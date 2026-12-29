/* Ordered nominations over the original occurrence trajectory. */
#include "program_internal.h"
#include <limits.h>
#include <omp.h>

static void nominate_windows(State *st){
    if (!st->fw || !st->fw->multi_tier || st->fw->window<2 || st->nocc<2) return;
    int *word=lp_alloc((size_t)st->nocc*sizeof *word);
    lp_id *variant=lp_alloc((size_t)st->nocc*sizeof *variant);
    for (int i=0;i<st->nocc;) {
        unsigned sentence=st->sentence[i];
        int count=0;
        while (i<st->nocc && st->sentence[i]==sentence) {
            if (st->composed[i]) word[count++]=i;
            i++;
        }
        /* Width is in composed words. Identity includes all intervening
         * UAX segments, including whitespace and punctuation. */
        for (size_t width=2;width<=(size_t)count && width<=(size_t)st->fw->window;width++) {
            for (size_t a=0;a+width<=(size_t)count;a++) {
                int begin=word[a], end=word[a+width-1]+1;
                size_t n=(size_t)(end-begin);
                PromptWindow w={.begin=begin,.end=end,.source=LP_SPAN_WINDOW};
                lp_id_compose(st->occ+begin,n,&w.id);
                if (!lp_id_eq(&w.id,&st->prompt)) lp_push(&st->windows,w);
                if (!st->has_occ_lower[begin]) continue;
                memcpy(variant,st->occ+begin,n*sizeof *variant);
                variant[0]=st->occ_lower[begin];
                lp_id_compose(variant,n,&w.id);
                w.source=LP_SPAN_ALTERNATIVE;
                if (!lp_id_eq(&w.id,&st->prompt)) lp_push(&st->windows,w);
            }
        }
    }
    lp_free(variant); lp_free(word);
}

/* Resolve present window identities with the ordinary mask batch. In a
 * restricted view, the scoped holder operator alone may admit evidence.
 * Never read the global lexical union to decide scoped visibility. */
void lp_program_window_masks(State *st,const lp_id *keys,size_t count,lp_mask *masks,uint8_t *has){
    lp_idmap_free(st->span_present);
    st->span_present=NULL;
    st->windows.n=0;
    nominate_windows(st);
    if (st->witness_scoped) return;
    if (!st->windows.n) {
        lp_program_entity_masks(st,keys,count,masks,has);
        return;
    }
    lp_idmap *ids=lp_idmap_new();
    for (size_t i=0;i<st->windows.n;i++) lp_idmap_put(ids,&st->windows.v[i].id,NULL);
    size_t windows=lp_idmap_count(ids);
    if (count>SIZE_MAX/sizeof(lp_id) || windows>SIZE_MAX/sizeof(lp_id)-count) {
        lp_idmap_free(ids);
        st->path_error=1;
        return;
    }
    size_t total=count+windows;
    lp_id *all=lp_alloc(total*sizeof *all);
    memcpy(all,keys,count*sizeof *all);
    memcpy(all+count,lp_idmap_keys(ids),windows*sizeof *all);
    lp_mask *values=lp_alloc(total*sizeof *values);
    uint8_t *present=lp_alloc(total);
    lp_program_entity_masks(st,all,total,values,present);
    memcpy(masks,values,count*sizeof *masks);
    memcpy(has,present,count);
    st->span_present=lp_idmap_new();
    for (size_t i=count;i<total;i++) if (present[i]) lp_idmap_put(st->span_present,all+i,NULL);
    lp_idmap_free(ids); lp_free(all); lp_free(values); lp_free(present);
}

static void add_span(State *st,lp_id id,int start,int end){
    int k=st->nspans;
    lp_reserve((void **)&st->spans,&st->span_cap,(size_t)k+1,sizeof *st->spans);
    st->spans[st->nspans++]=(PromptOperand){.id=id,.start=start,.length=end-start+1,
        .flat=1,.source=LP_SPAN_PACKED};
}

/* Deduplicate database keys only. Each start, including repeated
 * alternatives of the same spelling, remains a separate reading. */
static void admit_span(State *st,lp_idmap *seen,PromptWindow w){
    if (w.source!=LP_SPAN_PARENT && (lp_id_eq(&w.id,&st->prompt) ||
        (st->span_present && lp_idmap_find(st->span_present,&w.id)<0))) return;
    bool fresh;
    size_t slot=lp_idmap_put(seen,&w.id,&fresh);
    if (fresh) {
        if (st->nspans>=INT_MAX-3-st->nocc) { st->path_error=1; return; }
        add_span(st,w.id,w.begin,w.end-1);
        st->spans[slot].flat=0;
        st->spans[slot].source=w.source;
    }
    if (slot>=(size_t)st->nspans) { st->path_error=1; return; }
    PromptOperand *op=st->spans+slot;
    if (op->length!=w.end-w.begin) { st->path_error=1; return; }
    if (w.source==LP_SPAN_PARENT) bit_set(st->pool,&op->native_starts,w.begin);
    else if (w.source==LP_SPAN_ALTERNATIVE) bit_set(st->pool,&op->alternative_starts,w.begin);
    else if (w.source==LP_SPAN_WINDOW) bit_set(st->pool,&op->window_starts,w.begin);
    else {
        if (!op->flat) op->start=w.begin;
        op->flat=1;
    }
}

static void collect_anchor_spans(State *st,Bits anchors,lp_idmap *seen){
    int previous=-1;
    for (int i=0;i<st->nocc;i++) if (bit_test(&anchors,i)) {
        if (previous>=0 && st->sentence[previous]==st->sentence[i]) {
            PromptWindow w={.begin=previous,.end=i+1,.source=LP_SPAN_ANCHOR};
            lp_id_compose(st->occ+previous,(size_t)(i-previous+1),&w.id);
            admit_span(st,seen,w);
        }
        previous=i;
    }
}

void lp_program_collect_spans(State *st){
    st->nspans=0;
    st->span_addresses.n=0;
    if (!st->fw->multi_tier) return;
    lp_idmap *seen=lp_idmap_new();
    Bits salient={0},roles={0},words={0};
    const double floor=st->fw->salience_floor*st->max_salience;
    for (int i=0;i<st->nocc;i++) if (st->composed[i]) {
        bit_set(st->pool,&words,i);
        if (st->salience[i]>0.0 && st->salience[i]>=floor) bit_set(st->pool,&salient,i);
        if (lp_is_anchor_occ(st,i,0.0)) bit_set(st->pool,&roles,i);
    }
    collect_anchor_spans(st,salient,seen);
    collect_anchor_spans(st,roles,seen);
    collect_anchor_spans(st,words,seen);
    for (size_t i=0;i<st->windows.n;i++) admit_span(st,seen,st->windows.v[i]);
    lp_vec_free(&st->windows);
    for (size_t j=0;j<st->parents.n;j++) {
        const PromptParent *p=st->parents.v+j;
        admit_span(st,seen,(PromptWindow){p->id,p->begin,p->end,LP_SPAN_PARENT});
    }
    lp_idmap_free(seen);
}

void lp_index_span_readings(State *st,lp_idmap *map,int slot){
    PromptOperand *op=st->spans+slot;
    const lp_id *pattern=st->occ+op->start;
    const Bits *starts=op->flat ? lp_idmap_lookup(st->occurrence_keys,pattern) : NULL;
    WitnessPositions *entry=position_entry(map,&op->id);
    entry->first=st->span_readings.n;
    for (int w=0;w<position_words(st);w++) {
        uint64_t candidates=bit_word(&op->native_starts,w)|bit_word(&op->window_starts,w)|
            bit_word(&op->alternative_starts,w)|(starts?bit_word(starts,w):0);
        for (uint64_t live=candidates;live;live&=live-1) {
            int a=64*w+__builtin_ctzll(live);
            if (a>st->nocc-op->length) break;
            int end=a+op->length;
            SpanSource source=op->source;
            if (bit_test(&op->window_starts,a)) source=LP_SPAN_WINDOW;
            else if (bit_test(&op->alternative_starts,a)) source=LP_SPAN_ALTERNATIVE;
            else if (bit_test(&op->native_starts,a)) source=LP_SPAN_PARENT;
            else if (!st->composed[end-1] || st->sentence[a]!=st->sentence[end-1] ||
                (a!=op->start && memcmp(pattern,st->occ+a,(size_t)op->length*sizeof *pattern))) continue;
            lp_push(&st->span_addresses,((SpanAddress){slot,a,end,source}));
            Bits reading={0};
            for (int i=a;i<end;i++) if (st->composed[i]) {
                bit_set(st->pool,&entry->span,i);
                if (st->polarity[i]>=0) bit_set(st->pool,&reading,i);
            }
            if (bit_any(&reading)) lp_push(&st->span_readings,reading);
        }
    }
    entry->count=st->span_readings.n-entry->first;
    op->support=entry->span;
}

/* Match a complete returned composition to contiguous prompt IDs, never
 * to a bag of its words. Check ordered identity including runs and gaps. */
int lp_program_packed_spans(State *st,lp_idmap *keys,const Hold *h,int n){
    if (!st->fw->multi_tier || !n || st->nocc<2) return 0;
    typedef struct { int begin,end; } SpanMatch;
    SpanMatch *matches=lp_zalloc((size_t)n*sizeof *matches);
    #pragma omp parallel for schedule(static)
    for (int r=0;r<n;r++){
        if (!h[r].path || h[r].path_len<=0) continue;
        lp_path path=lp_path_of(h[r].path,(size_t)h[r].path_len);
        if (!path.n || path.n>(size_t)st->nocc) continue;
        lp_id first=lp_path_id(path,0);
        const Bits *starts=lp_idmap_lookup(st->occurrence_keys,&first);
        if (!starts || !bit_any(starts)) continue;
        lp_id last=lp_path_id(path,path.n-1);
        if (lp_idmap_find(st->occurrence_keys,&last)<0) continue;
        size_t len=lp_path_len(path);
        if (len<2 || len>(size_t)st->nocc) continue;
        for (int w=0;w<position_words(st) && !matches[r].end;w++){
            for (uint64_t live=bit_word(starts,w);live;live&=live-1){
                int a=64*w+__builtin_ctzll(live);
                if (a>st->nocc-(int)len) break;
                int b=a+((int)len-1);
                if (!st->composed[b] || st->sentence[a]!=st->sentence[b] ||
                    !lp_id_eq(&first,&st->occ[a]) || !lp_id_eq(&last,&st->occ[b])) continue;
                lp_id id;
                lp_id_compose(st->occ+a,len,&id);
                if (lp_id_eq(&id,&h[r].entity)) {
                    matches[r]=(SpanMatch){a,b};
                    break;
                }
            }
        }
    }
    /* One posting lookup per new identity in the next batch. */
    int start=st->nspans;
    for (int r=0;r<n;r++) if (matches[r].end){
        if (st->nspans==start) {
            if (lp_idmap_find(keys,&h[r].entity)>=0) continue;
            if (!require_probes(st,1)) break;
        }
        bool fresh;
        lp_idmap_put(keys,&h[r].entity,&fresh);
        if (!fresh) continue;
        if (lp_idmap_count(keys)>INT_MAX/2 || st->nspans>=INT_MAX-3-st->nocc) {
            lp_free(matches); return -1;
        }
        add_span(st,h[r].entity,matches[r].begin,matches[r].end);
        lp_index_span_readings(st,st->witness_positions,st->nspans-1);
    }
    lp_free(matches);
    return st->nspans-start;
}
