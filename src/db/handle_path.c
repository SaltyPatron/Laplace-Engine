/* Read the visible occurrences of an already prefetched path as handles. */
#include "handle_path.h"
#include <unicode/uchar.h>
#include <unicode/ubrk.h>
#include <unicode/utext.h>

int lp_handle_digit(const lp_id *id){
    int32_t cp=lp_tier0_codepoint(T0,id);
    return cp<0 ? -1 : u_charDigitValue((UChar32)cp);
}

bool lp_handle_alpha(const lp_id *id){
    int32_t cp=lp_tier0_codepoint(T0,id);
    if(cp<0)return false;
    const lp_layout *flags=lp_flags_map(NULL);
    const lp_field *alpha=flags ? lp_flags_field(flags,"Alphabetic") : NULL;
    return alpha && lp_flags_get(flags,(uint32_t)cp,alpha);
}

typedef struct { lp_id id; size_t start,end; } Span;
typedef lp_vec(Span) Spans;

static bool project(Reader *rd,const lp_id *root,size_t capacity,Ids *out,Spans *spans){
    out->n=0;
    lp_vec(lp_realize_child) stack={0};
    lp_push(&stack,((lp_realize_child){*root,1,0}));
    lp_idmap *active=lp_idmap_sized(sizeof(size_t));
    size_t hidden=0;
    bool complete=false;
    while(stack.n){
        lp_realize_child node=stack.v[--stack.n];
        if(!node.run){
            size_t *ancestor=lp_idmap_lookup(active,&node.id);
            if(spans){
                Span *span=&spans->v[*ancestor-1];
                /* Metadata may be skipped, but a parent containing that
                 * metadata cannot stand for its visible children. */
                span->end=span->end==hidden ? out->n : span->start;
            }
            *ancestor=0;
            continue;
        }
        if(lp_tier0_codepoint(T0,&node.id)>=0){
            if(node.run>capacity-out->n || node.run>SIZE_MAX/sizeof(lp_id)-out->n)goto done;
            for(uint32_t i=0;i<node.run;i++)lp_push(out,node.id);
            continue;
        }
        const lp_realize_child *child;
        size_t n;
        if(!reader_cached_children(rd,&node.id,&child,&n) || !n)goto done;
        bool fresh;
        size_t *ancestor=lp_idmap_get(active,&node.id,&fresh);
        if(!fresh && *ancestor)goto done;
        if(spans)lp_push(spans,((Span){node.id,out->n,hidden}));
        *ancestor=spans ? spans->n : 1;
        /* A run repeats the entire subtree. Close before reentering. */
        if(node.run>1){node.run--;lp_push(&stack,node);}
        lp_push(&stack,((lp_realize_child){node.id,0,0}));
        for(size_t j=n;j-->0;){
            if(!reader_part_visible(child+j)){hidden++;continue;}
            if(!child[j].run)goto done;
            lp_push(&stack,child[j]);
        }
    }
    complete=out->n!=0;
done:
    if(!complete)out->n=0;
    lp_idmap_free(active);
    lp_vec_free(&stack);
    return complete;
}

bool lp_handle_scalars(Reader *rd,const lp_id *root,size_t capacity,Ids *out){
    return project(rd,root,capacity,out,NULL);
}

/* ICU needs a scalar stream to tell adjacent singleton words from the
 * children of a word. Give it a read-only view of the cached handles.
 * Native indexes are scalar ordinals. Each cursor owns just one scalar,
 * including both code units together for supplementary characters. */
static int64_t U_CALLCONV handle_length(UText *t){
    return (int64_t)((const Ids *)t->context)->n;
}

static int64_t U_CALLCONV handle_offset(const UText *t){
    return t->chunkOffset==t->chunkLength ? t->chunkNativeLimit : t->chunkNativeStart;
}

static int32_t U_CALLCONV handle_index(const UText *t,int64_t at){
    return at==t->chunkNativeLimit ? t->chunkLength : 0;
}

static UBool U_CALLCONV handle_access(UText *t,int64_t at,UBool forward){
    const Ids *path=t->context;
    int64_t n=(int64_t)path->n;
    t->chunkContents=t->pExtra;
    t->chunkLength=t->chunkOffset=t->nativeIndexingLimit=0;
    if(at<0 || at>n || (forward ? at==n : !at)){
        t->chunkNativeStart=t->chunkNativeLimit=at<=0 ? 0 : n;
        return false;
    }
    if(!forward)at--;
    t->chunkNativeStart=at;
    t->chunkNativeLimit=at+1;
    UChar32 cp=lp_tier0_codepoint(T0,&path->v[at]);
    U16_APPEND_UNSAFE((UChar *)t->pExtra,t->chunkLength,cp);
    t->chunkOffset=forward ? 0 : t->chunkLength;
    t->nativeIndexingLimit=t->chunkLength==1;
    return true;
}

static UText *U_CALLCONV handle_clone(UText *dest,const UText *src,UBool deep,UErrorCode *err){
    if(deep){*err=U_UNSUPPORTED_ERROR;return NULL;}
    dest=utext_setup(dest,2*sizeof(UChar),err);
    if(U_FAILURE(*err))return NULL;
    dest->context=src->context;
    dest->pFuncs=src->pFuncs;
    handle_access(dest,handle_offset(src),true);
    return dest;
}

/* The break iterator can request a range while applying dictionary rules.
 * ICU owns the buffer. Offsets returned by the iterator remain ordinals. */
static int32_t U_CALLCONV handle_extract(UText *t,int64_t first,int64_t last,UChar *dst,
                                       int32_t cap,UErrorCode *err){
    if(U_FAILURE(*err))return 0;
    if(cap<0 || (cap && !dst) || first<0 || last<first || last>handle_length(t)){
        *err=U_ILLEGAL_ARGUMENT_ERROR;
        return 0;
    }
    int32_t n=0;
    for(int64_t i=first;i<last;i++){
        handle_access(t,i,true);
        if(n>INT32_MAX-t->chunkLength){*err=U_INDEX_OUTOFBOUNDS_ERROR;return 0;}
        for(int j=0;j<t->chunkLength;j++,n++)if(n<cap)dst[n]=t->chunkContents[j];
    }
    handle_access(t,last,true);
    if(n<cap)dst[n]=0;
    else *err=n>cap ? U_BUFFER_OVERFLOW_ERROR : U_STRING_NOT_TERMINATED_WARNING;
    return n;
}

static const UTextFuncs handles={
    .tableSize=sizeof(UTextFuncs),.clone=handle_clone,.nativeLength=handle_length,
    .access=handle_access,.extract=handle_extract,.mapOffsetToNative=handle_offset,
    .mapNativeIndexToUTF16=handle_index
};

bool lp_handle_segments(Reader *rd,const lp_id *root,Ids *out){
    Ids path={0};
    Spans spans={0};
    UText text=UTEXT_INITIALIZER;
    UBreakIterator *words=NULL;
    UErrorCode err=U_ZERO_ERROR;
    bool complete=false;
    out->n=0;
    if(!project(rd,root,INT32_MAX,&path,&spans))goto done;
    utext_setup(&text,2*sizeof(UChar),&err);
    if(U_FAILURE(err))goto done;
    text.context=&path;
    text.pFuncs=&handles;
    handle_access(&text,0,true);
    words=ubrk_open(UBRK_WORD,"",NULL,0,&err);
    if(U_FAILURE(err))goto done;
    ubrk_setUText(words,&text,&err);
    if(U_FAILURE(err))goto done;
    /* Choose only stored identities, outermost first within each UAX
     * boundary. Native stores joiners separately even when default word
     * breaking includes punctuation in the surrounding word. */
    size_t at=0,next=0;
    const lp_layout *flags=lp_flags_map(NULL);
    ubrk_first(words);
    for(int32_t b=ubrk_next(words);b!=UBRK_DONE;b=ubrk_next(words)){
        size_t end=(size_t)b;
        if(end<=at || end>path.n)goto done;
        size_t stop=at;
        bool word=ubrk_getRuleStatus(words)!=UBRK_WORD_NONE;
        while(at<end){
            if(!word)stop=end;
            else if(stop<=at){
                for(stop=at;stop<end;stop++){
                    int32_t cp=lp_tier0_codepoint(T0,&path.v[stop]);
                    if(!lp_is_separator_cp(flags,(uint32_t)cp))continue;
                    /* Formatting controls inside a grapheme are retained.
                     * In particular ZWJ and ZWNJ do not delimit a word. */
                    int wb=u_getIntPropertyValue(cp,UCHAR_WORD_BREAK);
                    if(wb!=U_WB_EXTEND && wb!=U_WB_FORMAT && wb!=U_WB_ZWJ)break;
                }
            }
            while(next<spans.n && spans.v[next].start<at)next++;
            const Span *chosen=NULL;
            while(next<spans.n && spans.v[next].start==at){
                const Span *s=&spans.v[next++];
                if(s->end>at && s->end<=stop){chosen=s;break;}
            }
            if(chosen){lp_push(out,chosen->id);at=chosen->end;}
            else {lp_push(out,path.v[at]);at++;}
        }
    }
    complete=at==path.n;
done:
    if(!complete)out->n=0;
    if(words)ubrk_close(words);
    utext_close(&text);
    lp_vec_free(&spans);
    lp_vec_free(&path);
    return complete;
}
