/* Preserve message and sentence boundaries for premise binding. Word
 * occurrences stay ordered. Only the indexed evidence operands are unique. */
#include "program_evidence.h"

typedef struct {
    FrameWords *out;
    const uint8_t *base;
    size_t message;
} SegmentSink;

static void segment(void *ctx,size_t offset,size_t len,const lp_ref *value){
    SegmentSink *s=ctx;
    FrameWord word={.id=value->id,.tier=value->tier,.bytes=s->base+offset,.len=len,
                    .message=s->message,.polarity=1,.composed=lp_is_uax29_word_atom_id(&value->id)};
    lp_push(s->out,word);
}

lp_id lp_program_frame_message(lp_text *text,FrameWords *out,const uint8_t *bytes,size_t len,size_t message){
    SegmentSink sink={out,bytes,message};
    size_t first=out->n;
    lp_ref root=lp_text_segments(text,bytes,len,segment,&sink);
    size_t n=lp_text_sentence_ends(text,NULL,0), sentence=0;
    size_t *ends=n ? lp_alloc(n*sizeof *ends) : NULL;
    lp_text_sentence_ends(text,ends,n);
    for (size_t i=first;i<out->n;i++) {
        FrameWord *w=out->v+i;
        while (sentence<n && (size_t)(w->bytes-bytes)>=ends[sentence]) sentence++;
        w->sentence=sentence;
    }
    lp_free(ends);
    return root.id;
}

/* Reuse the prompt's scoped positive-role reduction. A prior question
 * cannot become a premise just because its words fit a construction. */
static void historical_roles(Evidence *e,FrameWords *words){
    State *st=e->st;
    const Firmware *fw=st->fw;
    lp_idmap *unique=lp_idmap_sized(sizeof(FrameWord));
    for (size_t i=0;i<words->n;i++) if (words->v[i].composed)
        lp_idmap_put(unique,&words->v[i].id,NULL);
    size_t width=(size_t)fw->nrole+1;
    lp_id feature=pair_id(e->schema[FB_PRON_TYPE],e->schema[FB_INTERROGATIVE]);
    size_t total=lp_idmap_count(unique)*width;
    for (size_t at=0;at<total;) {
        if (!room(e)) break;
        size_t len=total-at;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        lp_id *ids=lp_alloc(len*sizeof *ids);
        lp_rating *ratings=lp_alloc(len*sizeof *ratings);
        uint8_t *has=lp_alloc(len);
        for (size_t i=0;i<len;i++) {
            size_t k=(at+i)%width;
            ids[i]=pair_id(*lp_idmap_key(unique,(at+i)/width), k ? fw->id.role[k-1] : feature);
        }
        standings_of_ids(st->pg,ids,(int)len,st->witness_scope,st->nwitness_scope,
                         st->witness_scoped,ratings,NULL,has);
        st->trips++; st->work.db_probes++;
        for (size_t i=0;i<len;i++) if (has[i]) {
            st->work.rows_scanned++;
            if (!(ratings[i].rating>LP_GLICKO_RATING)) continue;
            size_t k=(at+i)%width;
            FrameWord *w=lp_idmap_at(unique,(at+i)/width);
            if (!k) { w->interrogative=1; continue; }
            int role=(int)k-1;
            int64_t slot=lp_highway_slot(e->hw,e->upos->list,&fw->id.role[role]);
            if (slot<0) continue;
            lp_mask_put(&w->mask,e->upos,(uint32_t)slot);
            lp_program_role_vote(fw,role,ids[i],&ratings[i],&w->role,&w->role_claim,&w->confidence,&w->lower);
        }
        lp_free(ids); lp_free(ratings); lp_free(has);
        at+=len;
    }
    for (size_t i=0;i<words->n;i++) {
        FrameWord *w=words->v+i;
        if (!w->composed) continue;
        const FrameWord *key=lp_idmap_lookup(unique,&w->id);
        w->role=key->role; w->role_claim=key->role_claim; w->confidence=key->confidence;
        w->mask=key->mask; w->interrogative=key->interrogative;
        for (int k=0;k<fw->nnegate;k++) if (eq(w->id,fw->id.negate[k])) w->polarity=-1;
    }
    lp_idmap_free(unique);
}

int lp_program_frame_input(Evidence *e,const LpForwardRequest *req,int stored,FrameInput *input){
    State *st=e->st;
    size_t messages=stored ? st->disc.n : req->nprior_messages;
    uint64_t before=reader_trips(st->rd);
    if (stored) reader_prefetch(st->rd,st->disc.v,st->disc.n,0);
    int valid=1;
    for (size_t m=0;m<messages;m++) {
        const char *s;
        size_t len;
        if (stored) {
            char *owned=reader_full_text(st->rd,&st->disc.v[m],&len);
            if (!owned) { valid=0; break; }
            lp_push(&input->owned,owned);
            s=owned;
        } else {
            s=req->prior_messages[m];
            len=strlen(s);
        }
        lp_id id=lp_program_frame_message(st->c,&input->words,(const uint8_t *)s,len,m);
        if (stored && !eq(id,st->disc.v[m])) { valid=0; break; }
        lp_push(&input->roots,id);
    }
    uint64_t trips=reader_trips(st->rd)-before;
    st->trips+=trips; st->work.db_probes+=trips;
    if (!valid) return 0;
    if (input->words.n>(size_t)INT_MAX-(size_t)st->nocc) return -1;
    input->current=(int)input->words.n;
    if (input->current) historical_roles(e,&input->words);
    for (int i=0;i<st->nocc;i++) {
        FrameWord w={.id=st->occ[i],.role=st->role_read[i],.role_claim=st->role_claim[i],
            .confidence=st->role_confidence[i],.polarity=st->polarity[i],.composed=st->composed[i],
            .tier=st->occ_tier[i],.sentence=st->sentence[i],.message=messages,.len=st->occ_len[i],
            .mask=st->has_occ_mask[i]?st->occ_mask[i]:0};
        if (st->prompt_text && st->occ_off[i]<=st->prompt_len && w.len<=st->prompt_len-st->occ_off[i])
            w.bytes=st->prompt_text+st->occ_off[i];
        lp_push(&input->words,w);
    }
    lp_push(&input->roots,st->prompt);
    e->words=input->words.v;
    return 1;
}
void lp_program_frame_input_free(FrameInput *input){
    for (size_t i=0;i<input->owned.n;i++) free(input->owned.v[i]);
    lp_vec_free(&input->owned); lp_vec_free(&input->words); lp_vec_free(&input->roots);
}
