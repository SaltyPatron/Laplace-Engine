/* Preserve message and sentence boundaries for premise binding. Word
 * occurrences stay ordered. Only the indexed evidence operands are unique. */
#include "program_evidence.h"

int lp_program_frame_message(lp_text *text,FrameWords *out,Ids *parents,
                             const uint8_t *bytes,size_t len,size_t message,lp_id *id){
    PromptSegments parts={0};
    PromptParents nodes={0};
    Ref root;
    int valid=lp_program_text_parts(text,bytes,len,0,&root,&parts,&nodes);
    if (parts.n>(size_t)INT_MAX-out->n) valid=-1;
    if (valid>0) {
        *id=root.id;
        for (size_t i=0;i<nodes.n;i++) lp_push(parents,nodes.v[i].id);
        lp_vec_reserve(out,out->n+parts.n);
        for (size_t i=0;i<parts.n;i++) {
            const PromptSegment *p=parts.v+i;
            out->v[out->n++]=(FrameWord){.id=p->id,.tier=p->tier,.bytes=bytes+p->offset,.len=p->length,
                .message=message,.sentence=p->sentence,.polarity=1,.composed=lp_program_content_id(&p->id)};
        }
    }
    lp_vec_free(&nodes);
    lp_vec_free(&parts);
    return valid;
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
            lp_program_role_vote(fw,role,ids[i],&ratings[i],&w->role,&w->role_claim,&w->confidence,&w->lower,NULL,NULL);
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
        if (w->interrogative) {
            int64_t rslot = lp_highway_slot(e->hw, e->upos->list, &w->role);
            if (rslot == LP_UPOS_SLOT_ADP || rslot == LP_UPOS_SLOT_AUX ||
                rslot == LP_UPOS_SLOT_PART || rslot == LP_UPOS_SLOT_VERB ||
                rslot == LP_UPOS_SLOT_NOUN || rslot == LP_UPOS_SLOT_PROPN ||
                (rslot == LP_UPOS_SLOT_DET && !lp_mask_has(w->mask, e->upos, LP_UPOS_SLOT_PRON)))
                w->interrogative = 0;
        }
        for (int k=0;k<fw->nnegate;k++) if (eq(w->id,fw->id.negate[k])) w->polarity=-1;
    }
    lp_idmap_free(unique);
}

/* The index stores only intrinsic data for the active session. The database
 * supplies membership and order on every turn. No role, authorization,
 * speaker, testimony or conclusion is cached. */
typedef struct {
    lp_id id;
    size_t sentence, first, count;
    int tier;
} Segment;
typedef struct { lp_vec(Segment) parts; Ids scalars,parents; } Segments;
typedef struct LpHistoryIndex {
    lp_id session;
    lp_idmap *by_root;
} HistoryIndex;

void lp_program_history_free(HistoryIndex *index){
    if (!index) return;
    for (size_t i=0;i<lp_idmap_count(index->by_root);i++) {
        Segments *s=lp_idmap_at(index->by_root,i);
        lp_vec_free(&s->parts);
        lp_vec_free(&s->parents);
        lp_vec_free(&s->scalars);
    }
    lp_idmap_free(index->by_root);
    lp_free(index);
}

static HistoryIndex *index_for(HistoryIndex **slot,lp_id session){
    if (*slot && !eq((*slot)->session,session)) {
        lp_program_history_free(*slot);
        *slot=NULL;
    }
    if (!*slot) {
        *slot=lp_zalloc(sizeof **slot);
        (*slot)->session=session;
        (*slot)->by_root=lp_idmap_sized(sizeof(Segments));
    }
    return *slot;
}

/* Verify once before publishing a projection. A singleton, a repeated
 * block and an ICU word can have the same tier, so tier is never used
 * as a substitute for a word or sentence boundary. */
static int index_message(HistoryIndex *index,lp_text *text,lp_id root,const uint8_t *bytes,size_t length){
    if (lp_idmap_find(index->by_root,&root)>=0) return 1;
    FrameWords words={0};
    Segments value={0};
    lp_id id;
    if (lp_program_frame_message(text,&words,&value.parents,bytes,length,0,&id)<=0 || !eq(id,root)) {
        lp_vec_free(&words); lp_vec_free(&value.parents); return 0;
    }
    lp_vec_reserve(&value.parts,words.n);
    for (size_t i=0;i<words.n;i++) {
        const FrameWord *w=words.v+i;
        Segment part={.id=w->id,.tier=w->tier,.sentence=w->sentence,.first=value.scalars.n};
        /* Retain Tier-0 codepoint handles for every composed word atom (never raw
         * text pointers) so cross-turn case/Unicode comparisons work identically to
         * live prompt tokens without caching raw bytes in HistoryIndex. */
        if (w->composed) {
            size_t at=0;
            uint32_t cp;
            while (at<w->len && lp_utf8_next(w->bytes,w->len,&at,&cp)) {
                lp_id scalar;
                lp_id_codepoint(cp,&scalar);
                lp_push(&value.scalars,scalar);
            }
            part.count=value.scalars.n-part.first;
        }
        lp_push(&value.parts,part);
    }
    lp_vec_free(&words);
    *(Segments *)lp_idmap_get(index->by_root,&root,NULL)=value;
    return 1;
}

void lp_program_history_admit(State *st,const LpForwardRequest *req,lp_id response,const char *output,size_t length){
    if (!req->history_index) return;
    HistoryIndex *index=index_for(req->history_index,st->handle);
    if (!index_message(index,st->c,st->prompt,req->prompt_text,req->prompt_len) ||
        (output && length > 0 && !index_message(index,st->c,response,(const uint8_t *)output,length)))
        fputs("turn: admitted message failed history index identity verification\n",stderr);
}

int lp_program_history_project(State *st,const LpForwardRequest *req,FrameInput *input){
    HistoryIndex *index=index_for(req->history_index ? req->history_index : &input->local_index,st->handle);
    const lp_id *roots=st->disc.v+st->stored_start;
    lp_idmap *needed=lp_idmap_new();
    for (size_t i=0;i<st->stored_count;i++)
        if (lp_idmap_find(index->by_root,roots+i)<0) lp_idmap_put(needed,roots+i,NULL);

    /* Cold recovery for a restart or a turn admitted by another process.
     * Fetch all missing subtrees in waves, never one request per message.
     * Older storage does not mark ICU boundaries on singleton compositions. */
    size_t n=lp_idmap_count(needed);
    if (n) reader_prefetch_closure(st->rd,lp_idmap_keys(needed),n,INT_MAX,LP_SAID_SKIP_DEFAULT);
    for (size_t i=0;i<n;i++) {
        lp_id root=*lp_idmap_key(needed,i);
        size_t len=0;
        char *bytes=reader_full_text(st->rd,&root,&len);
        int ok=bytes && index_message(index,st->c,root,(const uint8_t *)bytes,len);
        free(bytes);
        if (!ok) { lp_idmap_free(needed); return 0; }
        input->rebuilt++;
    }
    lp_idmap_free(needed);
    for (size_t m=0;m<st->stored_count;m++) {
        const Segments *s=lp_idmap_lookup(index->by_root,roots+m);
        if (!s) return 0;
        if (s->parts.n>(size_t)INT_MAX-input->words.n) return -1;
        lp_push(&input->roots,roots[m]);
        for (size_t i=0;i<s->parents.n;i++) lp_push(&input->parents,s->parents.v[i]);
        lp_vec_reserve(&input->words,input->words.n+s->parts.n);
        for (size_t i=0;i<s->parts.n;i++) {
            const Segment *p=s->parts.v+i;
            FrameWord word={.id=p->id,.tier=p->tier,.sentence=p->sentence,.message=m,
                .polarity=1,.composed=lp_program_content_id(&p->id),
                .scalars=p->count?s->scalars.v+p->first:NULL,.nscalars=p->count};
            lp_push(&input->words,word);
        }
    }
    input->reused=st->stored_count-input->rebuilt;
    return 1;
}

/* The same role and content order identifies the same dialogue whether
 * supplied as messages or recovered from admitted turn pairs. */
lp_id lp_program_dialogue_id(State *st,const LpForwardRequest *req,const FrameInput *history){
    lp_id result=st->handle;
    if (req->ndiscourse) {
        lp_id framing;
        lp_id_compose(req->discourse,req->ndiscourse,&framing);
        result=pair_id(result,framing);
    }
    if (history->roots.n) {
        lp_id roles[3];
        lp_text_id(st->c,"user",4,&roles[0]);
        lp_text_id(st->c,"assistant",9,&roles[1]);
        lp_text_id(st->c,"observed",8,&roles[2]);
        Ids utterances={0};
        size_t pm_idx = 0;
        for (size_t m=0;m<history->roots.n;m++) {
            int ridx = 0;
            if (m < st->stored_count) {
                ridx = st->stored_assistant ? (int)st->stored_assistant[m] : (int)(m%2);
            } else {
                while (pm_idx < req->nprior_messages && st->stored_count > 0 &&
                       (req->prior_messages[pm_idx].ring == 0 || req->prior_messages[pm_idx].ring == LP_RING_USER))
                    pm_idx++;
                if (pm_idx < req->nprior_messages) {
                    uint8_t r = req->prior_messages[pm_idx].ring ? req->prior_messages[pm_idx].ring : LP_RING_USER;
                    ridx = (r == LP_RING_OBSERVED) ? 2 : (req->prior_messages[pm_idx].assistant ? 1 : 0);
                    pm_idx++;
                }
            }
            lp_push(&utterances,pair_id(roles[ridx],history->roots.v[m]));
        }
        lp_id sequence;
        lp_id_compose(utterances.v,utterances.n,&sequence);
        result=pair_id(result,sequence);
        lp_vec_free(&utterances);
    }
    return result;
}

int lp_program_history_input(State *st,const LpForwardRequest *req,FrameInput *input){
    int stored=st->stored_count!=0;
    uint64_t before=reader_trips(st->rd);
    int valid=stored ? lp_program_history_project(st,req,input) : 1;
    if (valid<=0) return valid;
    size_t stored_words = input->words.n;
    for (size_t i=0;i<stored_words;i++) {
        FrameWord *w=input->words.v+i;
        w->ring=LP_RING_USER;
        w->assistant=(st->stored_assistant && w->message < st->stored_count)
                     ? (int)st->stored_assistant[w->message] : (int)(w->message%2);
    }
    for (size_t m=0;m<req->nprior_messages;m++) {
        const LpPriorMessage *pm = &req->prior_messages[m];
        uint8_t mr = pm->ring ? pm->ring : LP_RING_USER;
        if (stored && mr != LP_RING_OBSERVED) continue;
        if (!pm->text || !*pm->text) continue;
        size_t msg_idx = input->roots.n;
        size_t words_before = input->words.n;
        Ids dummy_parents = {0};
        lp_id id;
        valid=lp_program_frame_message(st->c,&input->words,
            mr == LP_RING_OBSERVED ? &dummy_parents : &input->parents,
            (const uint8_t *)pm->text,strlen(pm->text),msg_idx,&id);
        lp_vec_free(&dummy_parents);
        if (valid<=0) return valid;
        lp_push(&input->roots,id);
        lp_id sid = !missing(pm->source_id) ? pm->source_id : id;
        if (mr != LP_RING_OBSERVED) lp_push(&st->disc,id);
        for (size_t i=words_before;i<input->words.n;i++) {
            FrameWord *w=input->words.v+i;
            w->ring=mr;
            w->assistant=(mr==LP_RING_OBSERVED) ? 0 : pm->assistant;
            w->source_id=sid;
            w->source_label=pm->label;
        }
    }
    uint64_t trips=reader_trips(st->rd)-before;
    st->trips+=trips; st->work.db_probes+=trips;
    if (stored && req->receipt_out)
        fprintf(req->receipt_out,"{\"event\":\"history\",\"messages\":%zu,\"reused\":%zu,\"rebuilt\":%zu,\"path_probes\":%llu}\n",
            st->stored_count,input->reused,input->rebuilt,(unsigned long long)trips);
    if (input->words.n>(size_t)INT_MAX-(size_t)st->nocc) return -1;
    input->current=(int)input->words.n;
    if (st->fw->multi_tier)
        for (size_t i=0;i<input->parents.n;i++) lp_push(&st->disc,input->parents.v[i]);
    for (size_t i=0;i<input->words.n;i++) {
        if (lp_pf_word_ring(&input->words.v[i]) != LP_RING_OBSERVED)
            lp_push(&st->disc,input->words.v[i].id);
    }
    return 1;
}

int lp_program_frame_input(Evidence *e,FrameInput *input){
    State *st=e->st;
    size_t messages=input->roots.n;
    if (input->current) historical_roles(e,&input->words);
    for (int i=0;i<st->nocc;i++) {
        FrameWord w={.id=st->occ[i],.role=st->role_read[i],.role_claim=st->role_claim[i],
            .confidence=st->role_confidence[i],.polarity=st->polarity[i],.composed=st->composed[i],
            .tier=st->occ_tier[i],.sentence=st->sentence[i],.message=messages,.len=st->occ_len[i],
            .mask=st->has_occ_mask[i]?st->occ_mask[i]:0,.ring=LP_RING_USER};
        if (st->prompt_text && st->occ_off[i]<=st->prompt_len && w.len<=st->prompt_len-st->occ_off[i])
            w.bytes=st->prompt_text+st->occ_off[i];
        lp_push(&input->words,w);
    }
    lp_push(&input->roots,st->prompt);
    e->words=input->words.v;
    return 1;
}
void lp_program_frame_input_free(FrameInput *input){
    lp_program_history_free(input->local_index);
    lp_vec_free(&input->words); lp_vec_free(&input->roots); lp_vec_free(&input->parents);
}
