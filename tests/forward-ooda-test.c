#include "forward/query.h"
#include "db/publication_masks.h"
#include "forward/internal_firmware.h"
#include "forward/program_evidence.h"
#include "forward/ooda.h"
#include "forward/engine_abi.h"
#include "chess/chess_rules.h"
#include "traj_field.h"
#include "math/proof_search.h"
#include "chess/chess_search.h"
#include "codecs/codecs.h"
#include "laplace_config.h"
#include "laplace/os.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *env_or(const char *name, const char *dflt){
    const char *v = getenv(name);
    return v && *v ? v : dflt;
}
const char *laplace_recipes(void){ return env_or("LAPLACE_RECIPES", LAPLACE_RECIPES_DEFAULT); }
const char *laplace_grammars(void){ return env_or("LAPLACE_GRAMMARS", LAPLACE_GRAMMARS_DEFAULT); }
const char *laplace_ucd(void){ return env_or("LAPLACE_UCD", LAPLACE_UCD_DEFAULT); }

static void test_history_segments(lp_text *text){
    const char *content[]={"<","\xe2\x88\x91","\xf0\x9f\x8c\x8d","\xc2\xa3","\xcc\x81"};
    const char *layout[]={" ","\r\n","\n",".","\xe3\x80\x82"};
    lp_id key;
    for (size_t i=0;i<sizeof content/sizeof *content;i++)
        assert(lp_text_id(text,content[i],strlen(content[i]),&key) && lp_program_content_id(&key));
    for (size_t i=0;i<sizeof layout/sizeof *layout;i++)
        assert(lp_text_id(text,layout[i],strlen(layout[i]),&key) && !lp_program_content_id(&key));
    FrameWords words={0};
    const char *first="Aster arrived. Beryl left.";
    Ids parents={0};
    lp_id id,root;
    assert(lp_program_frame_message(text,&words,&parents,(const uint8_t *)first,strlen(first),0,&root)==1);
    assert(lp_text_id(text,first,strlen(first),&id) && eq(id,root));
    assert(words.n && words.v[0].sentence==0 && words.v[words.n-1].sentence==1);
    size_t before=words.n;
    enum { repetitions=257 };
    char repeated[6*repetitions+1];
    for (size_t i=0;i<repetitions;i++) memcpy(repeated+6*i,"Aster ",6);
    repeated[sizeof repeated-1]=0;
    size_t previous_parents=parents.n;
    assert(lp_program_frame_message(text,&words,&parents,(const uint8_t *)repeated,strlen(repeated),1,&root)==1);
    assert(lp_text_id(text,repeated,strlen(repeated),&id) && eq(id,root));
    assert(words.n==before+2*(repetitions));
    State *current=calloc(1,sizeof *current);
    Ref turn;
    assert(lp_program_decompose(current,text,(const uint8_t *)repeated,strlen(repeated),&turn)==words.n-before);
    assert(!current->path_error && current->nocc == 2 * repetitions);
    assert(eq(turn.id,root));
    assert(current->parents.n && current->parents.n==parents.n-previous_parents);
    for (size_t i=0;i<current->parents.n;i++)
        assert(eq(current->parents.v[i].id,parents.v[previous_parents+i]));
    lp_vec_free(&parents);
    for (int i=0;i<current->nocc;i++){
        const FrameWord *w=&words.v[before+(size_t)i];
        assert(eq(current->occ[i],w->id) && current->occ_len[i]==w->len);
        assert((const uint8_t *)repeated+current->occ_off[i]==w->bytes);
        assert(current->sentence[i]==w->sentence);
    }
    lp_program_positions_free(current);
    free(current);
    for (size_t i=before;i<words.n;i+=2) {
        const FrameWord *w=&words.v[i];
        assert(w->message==1 && w->sentence==0 && w->len==5);
        assert(w->bytes==(const uint8_t *)repeated+3*(i-before));
        assert(eq(w->id,words.v[0].id) && w[1].len==1 && w[1].bytes[0]==' ');
    }
    lp_vec_free(&words);
    puts("[PASS] Prior message roots, sentence boundaries and repeated occurrences beyond the prompt window");
}

/* Intrinsic projection only. The public transport and actual stored
 * membership are exercised separately against the populated database. */
static void test_session_projection(lp_text *text){
    State *st=calloc(1,sizeof *st);
    const char *question="  Aster arrived. Beryl left.  \n\nAster Aster Aster Aster ";
    const char *answer="Beryl";
    struct LpHistoryIndex *cache=NULL;
    LpForwardRequest req={.history_index=&cache,.prompt_text=(const uint8_t *)question,.prompt_len=strlen(question)};
    st->c=text;
    lp_id response,control;
    assert(lp_text_id(text,question,strlen(question),&st->prompt));
    assert(lp_text_id(text,answer,strlen(answer),&response));
    assert(lp_text_id(text,"control",7,&control));
    st->handle=control;
    lp_program_history_admit(st,&req,response,answer,strlen(answer));
    lp_push(&st->disc,control);
    st->stored_start=1;
    lp_push(&st->disc,st->prompt);
    lp_push(&st->disc,response);
    lp_push(&st->disc,st->prompt);
    st->stored_count=3;
    FrameInput projected={0};
    assert(lp_program_history_project(st,&req,&projected)==1);
    assert(projected.reused==3 && !projected.rebuilt && projected.roots.n==3);
    FrameWords explicit={0};
    Ids parents={0};
    const char *messages[]={question,answer,question};
    for (size_t i=0;i<3;i++) {
        lp_id id;
        const char *s=messages[i];
        assert(lp_program_frame_message(text,&explicit,&parents,(const uint8_t *)s,strlen(s),i,&id)==1);
        assert(eq(id,projected.roots.v[i]));
    }
    assert(parents.n && parents.n==projected.parents.n);
    assert(!memcmp(parents.v,projected.parents.v,parents.n*sizeof(lp_id)));
    lp_vec_free(&parents);
    assert(projected.words.n==explicit.n);
    for (size_t i=0;i<explicit.n;i++) {
        FrameWord *a=&projected.words.v[i],*b=&explicit.v[i];
        assert(!a->bytes && eq(a->id,b->id) && a->tier==b->tier);
        assert(a->message==b->message && a->sentence==b->sentence && a->composed==b->composed);
    }
    lp_vec_free(&explicit);
    lp_program_frame_input_free(&projected);
    /* Both transports describe this exact dialogue. Compare the ordered
     * operands sent to COUPLE as well as the dialogue identity. */
    const LpPriorMessage prior[]={{question,0},{answer,1},{question,0}};
    req.discourse=&control;
    req.ndiscourse=1;
    Firmware *policy=calloc(1,sizeof *policy);
    policy->multi_tier=1;
    st->fw=policy;
    st->rd=reader_new(NULL);
    assert(lp_program_history_input(st,&req,&projected)==1);
    lp_id from_store=lp_program_dialogue_id(st,&req,&projected);
    assert(!projected.rebuilt && !st->work.db_probes);
    State *sent=calloc(1,sizeof *sent);
    sent->fw=policy;
    sent->rd=st->rd;
    sent->c=text;
    sent->handle=control;
    lp_push(&sent->disc,control);
    req.prior_messages=prior;
    req.nprior_messages=sizeof prior/sizeof *prior;
    FrameInput supplied={0};
    assert(lp_program_history_input(sent,&req,&supplied)==1);
    assert(eq(from_store,lp_program_dialogue_id(sent,&req,&supplied)));
    assert(st->disc.n==sent->disc.n);
    assert(!memcmp(st->disc.v,sent->disc.v,st->disc.n*sizeof(lp_id)));
    /* A prior occurrence has the same nested operands it had as the
     * current observation, even across paragraph breaks and runs. */
    State *current=calloc(1,sizeof *current);
    Ref root;
    lp_program_decompose(current,text,(const uint8_t *)question,strlen(question),&root);
    assert(!current->path_error && eq(root.id,st->prompt) && current->parents.n>1);
    size_t offset=req.ndiscourse+supplied.roots.n;
    assert(st->disc.n==offset+2*current->parents.n+projected.words.n);
    for (int repeat=0;repeat<2;repeat++)
        for (size_t i=0;i<current->parents.n;i++)
            assert(eq(st->disc.v[offset++],current->parents.v[i].id));
    lp_program_positions_free(current);
    free(current);
    assert(supplied.current==projected.current && supplied.roots.n==3);
    for (int i=0;i<supplied.current;i++) {
        const FrameWord *a=supplied.words.v+i,*b=projected.words.v+i;
        assert(a->assistant==b->assistant && a->message==b->message && eq(a->id,b->id));
    }
    lp_program_frame_input_free(&supplied);
    lp_program_frame_input_free(&projected);
    /* Disabling multi-tier probes must leave dialogue identity, roots
     * and ordered word operands intact. */
    policy->multi_tier=0;
    sent->disc.n=req.ndiscourse;
    assert(lp_program_history_input(sent,&req,&supplied)==1);
    assert(eq(from_store,lp_program_dialogue_id(sent,&req,&supplied)));
    size_t head=req.ndiscourse+supplied.roots.n;
    assert(sent->disc.n==head+supplied.words.n);
    assert(!memcmp(st->disc.v,sent->disc.v,head*sizeof(lp_id)));
    assert(!memcmp(st->disc.v+offset,sent->disc.v+head,supplied.words.n*sizeof(lp_id)));
    lp_program_frame_input_free(&supplied);
    lp_vec_free(&sent->disc);
    free(sent);
    st->fw=NULL;
    free(policy);
    reader_free(st->rd);
    st->rd=NULL;
    lp_program_history_free(cache);
    lp_vec_free(&st->disc);
    lp_program_positions(st,66);
    st->nocc=3;
    st->occ[0]=response; st->occ[1]=control; st->occ[2]=response;
    st->composed[0]=st->composed[1]=st->composed[2]=1;
    st->role[0]=st->role[1]=st->role[2]=1;
    st->polarity[2]=-1;
    lp_program_index_occurrences(st);
    Bits positive={0},negative={0};
    lp_id triple[]={control,response,control};
    assert(lp_match_prompt_predicate_occ(st,triple,3,&positive,&negative,NULL));
    assert(positive.w[0]==1 && negative.w[0]==4);
    /* Runs touching either end can also occupy the middle. A repeated
     * predicate contributes to the numeric fold once per logical position. */
    lp_id edge[]={response,response,response,control,control};
    uint8_t ewkb[5*32+64];
    size_t len=lp_ewkb_path(edge,5,ewkb,sizeof ewkb);
    lp_path p=lp_path_of(ewkb,len);
    assert(p.n==2);
    for (int j=0;j<3;j++) st->role[j]=0.5;
    double pull=0;
    positive=negative=(Bits){0};
    assert(lp_match_predicate_runs(st,tuple_packed(p),&positive,&negative,&pull));
    assert(positive.w[0]==3 && negative.w[0]==4 && pull==0.96875);
    /* The same packed claim arrives on both postings. Each endpoint
     * receives a single borrowed row. A saturated claim list invalidates
     * the join even when its visible rows would have sufficed. */
    lp_idmap *keys=lp_idmap_new();
    lp_idmap_put(keys,&response,NULL);
    Hold hits[2]={{.claim=1,.stood=1,.path=ewkb,.path_len=(int)len}};
    hits[1]=hits[0]; hits[1].src=1;
    int hubs[4]={0,1,0,1};
    assert(!lp_layer_predicate_ends(st,keys,hubs,hits,2));
    lp_idmap_put(keys,&control,NULL);
    hubs[2]=1;
    assert(!lp_layer_predicate_ends(st,keys,hubs,hits,2));
    hubs[2]=0;
    lp_idmap *ends=lp_layer_predicate_ends(st,keys,hubs,hits,2);
    assert(ends && lp_idmap_count(ends)==2 && st->predicate_hits.n==2);
    assert(lp_idmap_find(ends,&response)>=0 && lp_idmap_find(ends,&control)>=0);
    lp_idmap_free(ends); lp_idmap_free(keys); lp_vec_free(&st->predicate_hits);
    for (int j=0;j<3;j++) st->role[j]=1;
    lp_idmap_free(st->occurrence_keys);
    lp_idmap_free(st->witness_positions);
    st->nocc=66;
    st->occ[65]=response;
    st->composed[65]=1;
    st->role[65]=1;
    st->witness_positions=index_witness_positions(st);
    Bits covered;
    lp_id repeated[]={response,control,response,st->prompt};
    assert(tuple_support(st,&st->prompt,&response,repeated,2,&covered));
    assert(covered.w[0]==3 && covered.w[1]==0);
    assert(tuple_support(st,&st->prompt,&response,repeated,4,&covered));
    assert(covered.w[0]==3 && covered.w[1]==2);
    lp_id adjacent[]={response,response,control,st->prompt};
    uint8_t raw[4*32+64];
    size_t bytes=lp_ewkb_path(adjacent,4,raw,sizeof raw);
    lp_path packed=lp_path_of(raw,bytes);
    Bits packed_covered;
    assert(tuple_support(st,&st->prompt,&response,adjacent,4,&covered));
    assert(tuple_support_runs(st,&st->prompt,&response,tuple_packed(packed),&packed_covered));
    assert(bit_equal(&covered,&packed_covered));
    assert(packed_covered.w[0]==3 && packed_covered.w[1]==2);
    lp_idmap_free(st->witness_positions);
    /* Only the attested composition may discharge all of its positions.
     * Reordering the words or using the candidate itself does not qualify. */
    st->nocc=4;
    st->prompt_tier=2;
    st->occ[3]=response;
    st->composed[3]=1;
    st->role[3]=1;
    lp_id_compose(st->occ,4,&st->prompt);
    lp_id permuted[]={control,response,response,response}, other;
    lp_id_compose(permuted,4,&other);
    lp_id witness[]={st->prompt,other};
    st->witness_positions=index_witness_positions(st);
    assert(tuple_support(st,&other,&st->prompt,witness,2,&covered));
    assert(bit_word(&covered,0)==11); /* positions 0, 1 and 3. Position 2 is negative. */
    assert(!tuple_support(st,&st->prompt,&other,witness,2,&covered));
    assert(!bit_any(&covered));
    /* The planner has the same packed tuple contract as SCAN. Incomplete
     * claim lists cannot establish absence. Observation overflow is separate. */
    lp_idmap *probed=lp_idmap_new();
    lp_idmap_put(probed,&response,NULL);
    lp_idmap_put(probed,&control,NULL);
    int saturated[6]={0};
    size_t wn=lp_ewkb_path(witness,2,ewkb,sizeof ewkb);
    Hold row={.src=2,.claim=1,.path=ewkb,.path_len=(int)wn};
    Bits required={.w={11}};
    assert(lp_joint_claim_bound(st,probed,saturated,&row,1,required)==INT_MAX);
    assert(lp_scan_claim_coverage(st,probed,saturated,&row,1)==INT_MAX);
    lp_idmap_put(probed,&st->prompt,NULL);
    assert(lp_scan_claim_coverage(st,probed,saturated,&row,1)==3);
    saturated[5]=1;
    assert(lp_joint_claim_bound(st,probed,saturated,&row,1,required)==3);
    assert(lp_scan_claim_coverage(st,probed,saturated,&row,1)==3);
    saturated[4]=1;
    assert(lp_joint_claim_bound(st,probed,saturated,&row,1,required)==INT_MAX);
    assert(lp_scan_claim_coverage(st,probed,saturated,&row,1)==INT_MAX);
    saturated[4]=0;
    row.claim=0;
    assert(lp_joint_claim_bound(st,probed,saturated,&row,1,required)==0);
    assert(lp_scan_claim_coverage(st,probed,saturated,&row,1)==0);
    row.claim=1;
    lp_id back[]={other,control,response,response};
    row.path_len=(int)lp_ewkb_path(back,4,ewkb,sizeof ewkb);
    row.src=0;
    assert(lp_scan_claim_coverage(st,probed,saturated,&row,1)==3);
    assert(lp_joint_claim_bound(st,probed,saturated,&row,1,required)==3);
    /* A returned endpoint cannot supply its own operand. A witnessed
     * predicate can, even if the outgoing argument was not in the prompt. */
    lp_id endpoints[]={response,other,control};
    row.path_len=(int)lp_ewkb_path(endpoints,3,ewkb,sizeof ewkb);
    assert(lp_joint_claim_bound(st,probed,saturated,&row,1,required)==1);
    lp_id relation[]={response,control,other};
    row.path_len=(int)lp_ewkb_path(relation,3,ewkb,sizeof ewkb);
    assert(lp_joint_claim_bound(st,probed,saturated,&row,1,required)==2);
    lp_id repeat[]={response,response,other};
    row.path_len=(int)lp_ewkb_path(repeat,3,ewkb,sizeof ewkb);
    assert(lp_joint_claim_bound(st,probed,saturated,&row,1,required)==2);
    lp_idmap_free(probed);
    lp_idmap_free(st->witness_positions);
    lp_program_positions_free(st);
    free(st);
    puts("[PASS] Stored roots exclude framing and preserve repeated occurrences, boundaries and polarity");
}

static void test_publication_masks(void){
    const lp_highway *hw=lp_highway_map(NULL);
    assert(hw && hw->nbanks);
    const PublicationMasks p=publication_masks(hw);
    lp_mask256 zero={0};
    size_t comparisons=0;
    for(size_t i=0;i<hw->nbanks;i++){
        const lp_bank *b=hw->bank+i;
        const uint32_t w=lp_bank_word(b);
        assert(w<LP_MASK256_WORDS && b->list);
        const uint64_t field=lp_bank_word_field(b);
        assert(field && ((p.enums.w[w]&field)!=0)==!b->flags);
        const bool lexical=!strcmp(b->carrier,"entity");
        assert(((p.entity.w[w]&field)!=0)==lexical);
        assert(((p.path.w[w]&field)!=0)==(!strcmp(b->carrier,"physicality") || !strcmp(b->carrier,"occurrence")));
        for(uint32_t x=0;x<b->list->count;x++){
            lp_mask256 have={0};
            assert(lp_mask256_put(&have,b,x));
            for(uint32_t y=0;y<b->list->count;y++){
                lp_mask256 need={0};
                assert(lp_mask256_put(&need,b,y));
                if(b->flags) assert(lp_mask256_put(&have,b,y));
                const bool expected=b->flags || x==y;
                assert(publication_covers(&p,0,&have,0,&need)==expected);
                if(lexical && w==0)
                    assert(publication_covers(&p,have.w[0],&zero,need.w[0],&zero)==expected);
                assert(!publication_covers(&p,0,&zero,0,&need));
                comparisons++;
            }
        }
    }
    const lp_bank *roles=lp_highway_bank(hw,"deprel");
    assert(roles && roles->list->count>=3 && !roles->flags);
    for (unsigned reverse=0;reverse<2;reverse++){
        Ref leaves[]={atom('a'),atom('b')};
        Ref pair=compose(leaves,2,1);
        lp_mask256 other={0};
        assert(lp_mask256_put(&other,roles,reverse ? 0 : 2));
        table_mark_bank(&pair.id,roles,reverse ? 2 : 0);
        assert(table_masks_valid());
        table_mark_mask256(&pair.id,&other);
        table_mark_bank(&pair.id,roles,reverse ? 2 : 0);
        assert(!table_masks_valid());
        table_reset();
        assert(table_masks_valid());
    }
    printf("[PASS] %zu highway banks and %zu publication slot comparisons\n",hw->nbanks,comparisons);
}

static void test_occurrence_sets(void){
    /* Include multiple word boundaries and a sparse far-away occurrence.
     * Derive membership independently and verify value copies in both directions. */
    const int sizes[]={1,63,64,65,127,128,129,255,256,257,1025,65537};
    for (size_t k=0;k<sizeof sizes/sizeof sizes[0];k++) {
        int n=sizes[k], count=0;
        OccPool *pool=occ_pool_new();
        Bits a={0},b={0},reversed={0};
        for (int i=0;i<n;i++) {
            if (i%3==0) bit_set(pool,&a,i);
            if (i%5==0) bit_set(pool,&b,i);
            if (i%15==0) count++;
        }
        for (int i=n-1;i>=0;i--) if (i%3==0) bit_set(pool,&reversed,i);
        assert(bit_equal(&a,&reversed));
        assert(bit_count_and(&a,&b)==count);
        Bits both=a,either=b,only=a;
        bit_union(pool,&either,&a);
        bit_intersect(pool,&both,&b);
        bit_clear(pool,&only,&b);
        for (int i=0;i<n;i++) {
            assert(bit_test(&a,i)==(i%3==0));
            assert(bit_test(&b,i)==(i%5==0));
            assert(bit_test(&both,i)==(i%15==0));
            assert(bit_test(&either,i)==(i%3==0 || i%5==0));
            assert(bit_test(&only,i)==(i%3==0 && i%5!=0));
        }
        bit_union(pool,&only,&both);
        assert(bit_equal(&only,&a));
        bit_set(pool,&only,INT_MAX-1);
        assert(!bit_test(&a,INT_MAX-1) && bit_test(&only,INT_MAX-1));
        bit_clear(pool,&only,&a);
        assert(bit_count_and(&only,&only)==1);
        occ_pool_free(pool);
    }
}
/* Contract of the real field builder, independent of language or ranking. */
static void test_spectral_field(Firmware *fw){
    State *st=calloc(1,sizeof *st);
    assert(st);
    st->fw=fw;
    Field graph={0};
    lp_id ids[140]={0};
    for (int i=0;i<140;i++){
        ids[i].b[0]=(uint8_t)(i+1);
        Cell *x=cell(&graph,&ids[i]);
        x->force=0.5;
        if (i) x->via=ids[i-1];
        x->chain_conf=i==139 ? 1e-14 : 0.5;
    }
    lp_spectral_field_build(st,&graph);
    assert(!st->spectral_error && st->spectral.ready && st->spectral.n==140);
    for (int i=0;i<140;i++) assert(lp_idmap_find(st->spectral.idx_of,&ids[i])>=0);
    assert(lp_spectral_commute_cond(&st->spectral,&ids[0],&ids[139])>0.0);
    lp_spectral_field_free(&st->spectral);
    field_free(&graph);
    /* A small positive gap must not be mistaken for a disconnected graph. */
    for (int bridge=0;bridge<=1;bridge++){
        lp_idmap *nodes=lp_idmap_sized(sizeof(double));
        lp_strmap *pairs=lp_strmap_sized(sizeof(double));
        for (int i=0;i<6;i++){
            lp_idmap_put(nodes,&ids[i],NULL);
            lp_spectral_edge(pairs,i,(i/3)*3+(i+1)%3,0.5);
        }
        if (bridge) lp_spectral_edge(pairs,2,3,1e-8);
        lp_spectral_solve(st,nodes,pairs);
        assert(!st->spectral_error && st->spectral.ready);
        assert(lp_spectral_commute_cond(&st->spectral,&ids[0],&ids[1])>0.0);
        assert((lp_spectral_commute_cond(&st->spectral,&ids[0],&ids[5])>0.0)==bridge);
        if (bridge) assert(st->spectral.fiedler_gap>0.0 && st->spectral.fiedler_gap<1e-6);
        lp_spectral_field_free(&st->spectral);
    }
    free(st);
}
static lp_id first_live_id(const lp_highway *hw,const char *list){
    const lp_list *l=lp_highway_list(hw,list);
    assert(l);
    for (uint32_t i=0;i<l->count;i++){
        const lp_tier0_record *v=lp_highway_at(hw,l,i);
        if (v) return v->id;
    }
    assert(0 && "empty highway list");
    return (lp_id){0};
}

static void test_property_policy(const Firmware *fw,const lp_highway *hw,lp_text *text){
    lp_id ili=first_live_id(hw,"ili"), unit=first_live_id(hw,"fnlu");
    lp_id pos=first_live_id(hw,"upos");
    lp_id a=lp_text_decompose(text,(const uint8_t *)"a",1,NULL,NULL).id;
    lp_id lexical=lp_text_decompose(text,(const uint8_t *)"is lexicalized",14,NULL,NULL).id;
    lp_id parts[]={ili,a,unit,pos};
    const char *label="programming language";
    lp_id tag=lp_text_decompose(text,(const uint8_t *)label,strlen(label),NULL,NULL).id;
    lp_id assignment[]={a,tag,unit,pos};
    assert(lp_property_endpoint(fw,hw,&a,&tag,3,2,tuple_ids(assignment,3)));
    assert(!lp_property_endpoint(fw,hw,&unit,&tag,3,0,tuple_ids(assignment,3)));
    assert(!lp_property_endpoint(fw,hw,&a,&tag,4,3,tuple_ids(assignment,4)));
    assert(lp_property_edge(fw,hw,&ili,&a,3,2,tuple_ids(parts,3)));
    assert(!lp_property_edge(fw,hw,&unit,&a,3,0,tuple_ids(parts,3)));
    assert(!lp_property_edge(fw,hw,&ili,&a,4,3,tuple_ids(parts,4)));
    parts[0]=unit;
    assert(!lp_property_edge(fw,hw,&unit,&a,3,2,tuple_ids(parts,3)));
    assert(!lp_property_edge(fw,hw,&unit,&a,4,3,tuple_ids(parts,4)));
    parts[2]=pos;
    parts[3]=ili;
    assert(lp_property_edge(fw,hw,&unit,&a,4,3,tuple_ids(parts,4)));
    assert(!lp_property_edge(fw,hw,&unit,&a,3,2,tuple_ids(parts,3)));
    /* A tag alone is not a following flag. It still has its own typed
     * endpoint, and both flags in the longer record stay on that axis. */
    assert(lp_property_endpoint(fw,hw,&unit,&a,3,2,tuple_ids(parts,3)));
    assert(!lp_property_endpoint(fw,hw,&pos,&a,3,0,tuple_ids(parts,3)));
    lp_id flags[]={unit,a,pos,ili,ili};
    uint8_t packed[256];
    size_t bytes=lp_ewkb_path(flags,5,packed,sizeof packed);
    TupleRuns runs=tuple_packed(lp_path_of(packed,bytes));
    assert(runs.count==4 && tuple_repeats(runs,3)==2);
    for (int j=3;j<=4;j++){
        int slot=lp_property_edge(fw,hw,&unit,&a,5,j,runs);
        assert(slot && slot==lp_property_edge(fw,hw,&unit,&a,5,j,tuple_ids(flags,5)));
    }
    assert(!lp_property_edge(fw,hw,&unit,&a,5,1,runs));
    assert(!lp_property_edge(fw,hw,&ili,&a,5,3,runs));
    parts[0]=ili;
    parts[1]=lexical;
    assert(lp_property_edge(fw,hw,&ili,&lexical,3,2,tuple_ids(parts,3)));
    parts[0]=first_live_id(hw,"language");
    parts[1]=lp_ref_atom(T0,'L').id;
    assert(lp_property_edge(fw,hw,parts,NULL,2,1,tuple_ids(parts,2)));
    assert(!lp_property_edge(fw,hw,parts+1,NULL,2,0,tuple_ids(parts,2)));
    parts[0]=unit;
    assert(!lp_property_edge(fw,hw,parts,NULL,2,1,tuple_ids(parts,2)));
    /* Order of evidence must never decide whether a value can be a pivot. */
    Cell x={0};
    lp_note_onward(&x,0,1);
    lp_note_onward(&x,1,0);
    assert(x.onward==ROUTE_PROPERTY);
    lp_note_onward(&x,0,0);
    lp_note_onward(&x,0,1);
    assert(x.onward==ROUTE_OPEN);
}

static void test_predicate_policy(void){
    const lp_highway *hw = lp_highway_map(NULL);
    lp_text *text = lp_text_new(T0);
    State *state = calloc(1, sizeof *state);
    Firmware *fw = calloc(1, sizeof *fw);
    assert(hw && text && state && fw);
    lp_program_positions(state,5);
    Args wide={0};
    for (int i=0;i<257;i++) arg_i32(&wide,i);
    assert(wide.n==257);
    args_reset(&wide);
    arg_null(&wide);
    assert(wide.n==1 && wide.a[0].binary==SQL_NULL);
    args_free(&wide);
    test_history_segments(text);
    test_session_projection(text);
    char error[512] = "";
    assert(firmware_load_checked("program", FW_PULL, fw, error, sizeof error) == 0);
    state->fw = fw;
    test_spectral_field(fw);
    test_property_policy(fw,hw,text);
    /* Native sentence and paragraph operands, including punctuation and
     * trailing spaces, must reach the same index as the smaller spans. */
    {
        const char *input="Aster arrived. Beryl left.\n\nAster arrived. Beryl left.";
        State *s=calloc(1,sizeof *s);
        s->fw=fw;
        Ref root;
        size_t n=lp_program_decompose(s,text,(const uint8_t *)input,strlen(input),&root);
        assert(n>0 && !s->path_error && s->parents.n>2);
        s->prompt=root.id; s->prompt_tier=root.tier;
        for (int i=0;i<s->nocc;i++) {
            s->composed[i]=s->occ_len[i]>1;
            s->role[i]=s->composed[i];
        }
        lp_program_collect_spans(s);
        lp_program_index_occurrences(s);
        int nested=0, repeated=0;
        for (size_t k=0;k<s->parents.n;k++){
            const PromptParent *p=s->parents.v+k;
            assert(p->begin>=0 && p->end<=s->nocc && p->end>p->begin);
            const WitnessPositions *entry=lp_idmap_lookup(s->witness_positions,&p->id);
            assert(entry);
            for (int j=p->begin;j<p->end;j++)
                if (s->composed[j]) assert(bit_test(&entry->span,j));
            lp_id flat;
            lp_id_compose(s->occ+p->begin,(size_t)(p->end-p->begin),&flat);
            if (!eq(flat,p->id)) nested++;
            if (entry->count>1) repeated++;
        }
        assert(nested && repeated && !s->path_error);
        state_free(s);
    }
    /* The same operand must survive a change in its neighbours' mean.
     * Explicit firmware eligibility and caller work limits stay distinct. */
    double original_floor = fw->salience_floor;
    fw->salience_floor = 0.125;
    state->nocc=1; state->composed[0]=1; state->role[0]=0.25;
    assert(lp_is_anchor_occ(state,0,0.2));
    assert(lp_is_anchor_occ(state,0,0.9));
    state->role[0]=0.0625;
    assert(!lp_is_anchor_occ(state,0,0.01));
    fw->salience_floor=original_floor;
    /* A role with no tag keeps the firmware's neutral prior. Neither
     * the posting count already in salience nor mere containment is a
     * second attestation. Exercise the production weighting path. */
    {
        State *s=calloc(1,sizeof *s);
        lp_program_positions(s,2);
        s->fw=fw;
        s->composed[0]=s->composed[1]=1;
        s->nsalience=2;
        s->max_salience=s->salience[1]=0.75;
        s->salience[0]=0.25;
        s->max_info_bits=s->info_bits[1]=8.0;
        s->info_bits[0]=1.0;
        double prior=0.0;
        for (int r=0;r<fw->nrole;r++) prior+=fw->role[r];
        prior/=fw->nrole;
        lp_program_roles_fallback(s,NULL,0,NULL,NULL,0);
        double weighted=s->role[0];
        assert(fabs(weighted-prior/3.0)<1e-12);
        s->info_bits[0]=s->max_info_bits;
        lp_program_roles_fallback(s,NULL,0,NULL,NULL,0);
        assert(s->role[0]==weighted);
        Field f={0};
        Cell *segment=cell(&f,&s->occ[0]);
        segment->segment=1; segment->tier=2;
        bit_set(s->pool,&segment->support,0);
        bit_set(s->pool,&segment->support,1);
        contextual_salience_lift(s,&f);
        assert(s->role[0]==weighted);
        field_free(&f); state_free(s);
    }
    /* Substrate-intrinsic self-information floor f^(3/2): a content noun whose
     * total df includes structural tuples (e.g. df=128000 at N=100M) stays above
     * salience_floor even beside a much rarer verb (df=443), while a high-df
     * determiner (df=5M) remains far below anchor threshold. */
    {
        State *s=calloc(1,sizeof *s);
        lp_program_positions(s,3);
        s->fw=fw;
        s->df_ready=1;
        s->substrate_total=100000000;
        s->composed[0]=s->composed[1]=s->composed[2]=1;
        s->nsalience=3;
        s->max_salience=s->salience[0]=0.94; s->df[0]=s->df_exact[0]=443;
        s->salience[1]=0.05;                 s->df[1]=s->df_exact[1]=128000;
        s->salience[2]=0.01;                 s->df[2]=s->df_exact[2]=5000000;
        lp_id verb_id=lp_text_decompose(text,(const uint8_t *)"VERB",4,NULL,NULL).id;
        lp_id noun_id=lp_text_decompose(text,(const uint8_t *)"NOUN",4,NULL,NULL).id;
        lp_id det_id =lp_text_decompose(text,(const uint8_t *)"DET",3,NULL,NULL).id;
        s->role_read[0]=verb_id; s->role_read[1]=noun_id; s->role_read[2]=det_id;
        lp_program_roles_fallback(s,NULL,0,NULL,NULL,0);
        assert(lp_is_anchor_occ(s,0,0.0));
        assert(lp_is_anchor_occ(s,1,0.0));
        assert(!lp_is_anchor_occ(s,2,0.0));
        state_free(s);
    }
    /* Derive exact spans from the ordered IDs, including intervening
     * separators. A low-weight middle word neither erases its neighbours
     * nor joins words across a sentence boundary. */
    {
        State *s=calloc(1,sizeof *s);
        lp_program_positions(s,7);
        s->fw=fw;
        for (int i=0;i<s->nocc;i++) {
            s->occ[i].b[0]=(uint8_t)(i+1);
            s->composed[i]=!(i%2);
            s->sentence[i]=i>=6;
            if (i==0 || i==4) s->role[i]=s->salience[i]=1.0;
        }
        s->max_salience=1.0;
        lp_program_collect_spans(s);
        lp_program_index_occurrences(s);
        assert(s->nspans==3);
        for (int i=0;i<3;i++) {
            Cell x={0};
            lp_id_compose(s->occ+(i==1?2:0),i==2?5:3,&x.id);
            const char *why=lp_program_answer_exclusion(s,hw,&x);
            assert(why && !strcmp(why,"prompt_span"));
        }
        lp_id cross;
        lp_id_compose(s->occ+4,3,&cross);
        assert(!lp_idmap_lookup(s->witness_positions,&cross));
        Cell exact={.id=s->occ[2]};
        assert(!strcmp(lp_program_answer_exclusion(s,hw,&exact),"prompt_occurrence"));
        state_free(s);
    }
    {
        State *s=calloc(1,sizeof *s);
        lp_program_positions(s,8);
        s->fw=fw;
        for (int i=0;i<8;i++) {
            s->occ[i].b[0]=(uint8_t)(1+i);
            s->composed[i]=i==0 || i==3 || i==5 || i==7;
            s->sentence[i]=i==7;
        }
        s->occ[2]=s->occ[1];
        lp_program_collect_spans(s);
        lp_program_index_occurrences(s);
        lp_idmap *keys=lp_idmap_new();
        for (int i=0;i<s->nspans;i++) lp_idmap_put(keys,&s->spans[i].id,NULL);
        lp_id shuffled[6];
        memcpy(shuffled,s->occ,sizeof shuffled);
        shuffled[3]=s->occ[4]; shuffled[4]=s->occ[3];
        Hold rows[4]={0};
        uint8_t buf[3][320];
        for (int i=0;i<3;i++){
            lp_id *v=i==1?shuffled:s->occ;
            int len=i==2?8:6;
            rows[i].path=buf[i];
            rows[i].path_len=(int)lp_ewkb_path(v,len,buf[i],sizeof buf[i]);
            lp_id_compose(v,len,&rows[i].entity);
        }
        rows[3]=rows[0];
        int before=s->nspans;
        assert(lp_program_packed_spans(s,keys,rows,4)==1);
        assert(s->nspans==before+1 && eq(s->spans[before].id,rows[0].entity));
        assert(bit_count_and(&s->spans[before].support,&s->spans[before].support)==3);
        assert(lp_program_packed_spans(s,keys,rows,4)==0);
        lp_idmap_free(keys); state_free(s);
    }
    /* Identical spans share a posting, never a witness occurrence. The
     * second exact match crosses a bitset word beyond the inline storage. */
    {
        State *s=calloc(1,sizeof *s);
        lp_program_positions(s,520);
        s->fw=fw;
        const int offsets[]={0,128,255,384,515};
        for (int r=0;r<5;r++) for (int j=0;j<5;j++){
            int p=offsets[r]+j;
            s->occ[p].b[0]=(uint8_t)(j+1);
            s->composed[p]=!(j%2);
            s->sentence[p]=(unsigned)(2*r+(r==3 && j>=2));
            s->role[p]=s->composed[p];
            s->polarity[p]=r==4 ? -1 : 1;
        }
        s->occ[129].b[0]=99; /* different separator */
        lp_program_collect_spans(s);
        lp_program_index_occurrences(s);
        lp_idmap *keys=lp_idmap_new();
        for (int i=0;i<s->nspans;i++) lp_idmap_put(keys,&s->spans[i].id,NULL);
        lp_id target={{77}}, pair;
        lp_id_compose(s->occ,3,&pair);
        Bits covered;
        assert(tuple_support(s,&target,&pair,&pair,1,&covered));
        assert(bit_count_and(&covered,&covered)==2 && bit_test(&covered,2));
        lp_id twice[]={pair,pair};
        assert(tuple_support(s,&target,&pair,twice,2,&covered));
        assert(bit_count_and(&covered,&covered)==4 && bit_test(&covered,257));
        uint8_t buf[256];
        Hold row={.path=buf};
        lp_id_compose(s->occ,5,&row.entity);
        row.path_len=(int)lp_ewkb_path(s->occ,5,buf,sizeof buf);
        assert(lp_program_packed_spans(s,keys,&row,1)==1);
        assert(tuple_support(s,&target,&row.entity,&row.entity,1,&covered));
        assert(bit_count_and(&covered,&covered)==3 && bit_test(&covered,4));
        lp_id operands[]={row.entity,target};
        uint64_t runs[]={3,1};
        size_t len=lp_ewkb_runs(operands,runs,2,buf,sizeof buf);
        assert(tuple_support_runs(s,&target,&row.entity,tuple_packed(lp_path_of(buf,len)),&covered));
        assert(bit_count_and(&covered,&covered)==6 && bit_test(&covered,259));
        assert(!bit_test(&covered,128) && !bit_test(&covered,384) && !bit_test(&covered,515));
        const WitnessPositions *entry=lp_idmap_lookup(s->witness_positions,&row.entity);
        Bits negative={0};
        for (int j=515;j<520;j+=2) bit_set(s->pool,&negative,j);
        Cell forward={0}, reversed={0};
        lp_route_positions(s,&forward,entry->span,&negative,0,1);
        lp_route_positions(s,&reversed,entry->span,&negative,1,0);
        assert(bit_equal(&forward.support,&covered) && bit_equal(&forward.direct_support,&covered));
        assert(bit_equal(&forward.neg_support,&negative) && bit_equal(&reversed.support,&negative));
        assert(bit_equal(&reversed.neg_support,&covered) && !bit_any(&reversed.direct_support));
        assert(!bit_any(&forward.evidence_support) && !bit_any(&reversed.evidence_support));
        lp_idmap_free(keys); state_free(s);
    }
    state->nocc=0; state->composed[0]=0; state->role[0]=0;
    lp_envelope local=lp_default_turn_envelope();
    assert(!local.max_db_probes && !local.max_rows_scanned);
    assert(!local.max_wall_us && !local.max_hops && !local.max_tokens_out && !local.max_bytes_alloc);
    lp_work_counters elapsed = { .wall_us = UINT64_MAX, .hops = 5 };
    assert(lp_work_exceeded(&local, &elapsed) == LP_LIMIT_NONE);
    lp_envelope explicit_budget=lp_envelope_preset(LP_ENVELOPE_STANDARD);
    assert(explicit_budget.max_db_probes && explicit_budget.max_rows_scanned);
    assert(lp_work_exceeded(&explicit_budget, &elapsed) == LP_LIMIT_WALL_US);
    Claim last_position={.position=INT_MAX}, absent={0};
    assert(claim_by_position(&last_position,&absent)<0);
    assert(claim_by_position(&absent,&last_position)>0);
    lp_envelope one_probe={.max_db_probes=1};
    State *probe=lp_zalloc(sizeof *probe);
    probe->envelope=&one_probe;
    assert(require_probes(probe,1));
    assert(!can_spend_probes(probe,2) && !probe->work.truncated);
    probe->work.db_probes=1;
    assert(!require_probes(probe,1));
    assert(envelope_hit(probe) && probe->work.exhausted_reason==LP_LIMIT_DB_PROBES);
    probe->work=(lp_work_counters){0};
    one_probe.max_hops=2;
    assert(require_depth(probe,1) && require_depth(probe,2));
    assert(!require_depth(probe,3) && probe->work.truncated);
    assert(probe->work.exhausted_reason==LP_LIMIT_HOPS);
    lp_free(probe);
    const char *labels[] = { "nsubj", "iobj", "obj", "Agent", "Theme", "Recipient" };
    lp_id v[3] = {
        lp_text_decompose(text, (const uint8_t *)"subject", 7, NULL, NULL).id,
        {{0}},
        lp_text_decompose(text, (const uint8_t *)"target", 6, NULL, NULL).id
    };
    const int nrefuse = fw->nrefuse_predicate;
    assert(!fw->nonly_predicate && nrefuse < FW_NAMES);
    /* Contract check for source grouping, the final partial block, and
     * idempotent seeding. The fixture only exercises packed path handling. */
    {
        int saved=fw->walk_fan;
        fw->walk_fan=2;
        State *walk=calloc(1,sizeof *walk);
        walk->fw=fw; walk->c=text;
        lp_id input[]={v[0],v[2]};
        uint8_t path[7][128];
        Hold h[7]={0};
        int hub[4]={0};
        for (int i=0;i<7;i++){
            lp_id marker;
            char name[]="role-A"; name[5]+=(char)i;
            assert(lp_text_id(text,name,strlen(name),&marker));
            lp_id triple[]={v[0],marker,v[2]};
            h[i]=(Hold){.src=i%2,.claim=1,.stood=1,.path=path[i],.r=lp_rating_stock(),
                .path_len=(int)lp_ewkb_path(triple,3,path[i],sizeof path[i])};
            assert(h[i].path_len>0);
            lp_id_compose(triple,3,&h[i].entity);
        }
        walk_seed_holds(walk,input,2,h,7,hub);
        assert(walk->walk_nadj==2 && walk->walk_adj[0].n==4 && walk->walk_adj[1].n==3);
        double mass=walk->walk_adj[0].h[3].cumulative;
        assert(mass>0.0 && eq(walk->walk_adj[0].h[3].to,v[2]) && eq(walk->walk_adj[1].h[2].to,v[0]));
        fw->walk_fan=saved;
        walk_seed_holds(walk,input,2,h,7,hub);
        assert(walk->walk_read==2 && walk->walk_adj[0].n==4 && walk->walk_adj[0].h[3].cumulative==mass);
        /* Disjoint origins, including a repeated ID beyond the old array.
         * Each packed edge has exactly one reachable destination. */
        lp_program_positions(walk,514);
        int previous_steps=fw->steps;
        double previous_restart=fw->restart;
        fw->steps=1;
        fw->restart=0;
        const int sources[]={0,256,513};
        for (int j=0;j<3;j++) {
            int i=sources[j];
            walk->occ[i]=input[j%2];
            walk->role[i]=1;
            walk->composed[i]=1;
        }
        lp_program_walk(walk,0,walk->nocc);
        assert(walk->walk_steps==3u*fw->walks && !walk->walk_homes);
        for (int j=0;j<3;j++) {
            int i=sources[j];
            assert(visits(walk,&input[1-j%2],i)==fw->walks);
            assert(!visits(walk,&input[j%2],i));
            assert(lp_idmap_count(walk->walk_visits[i])==1);
        }
        assert(!walk->walk_visits[255] && !visits(walk,&input[1],255));
        fw->steps=previous_steps;
        fw->restart=previous_restart;
        state_free(walk);
    }
    for (size_t k = 0; k < sizeof labels / sizeof labels[0]; k++) {
        v[1] = lp_text_decompose(text, (const uint8_t *)labels[k], strlen(labels[k]), NULL, NULL).id;
        assert(lp_highway_bank_of(hw, &v[1], NULL));
        assert(head_read(fw, v, 3));
        assert(!lp_program_is_realizable_id(state, hw, &v[1]));
        uint8_t ewkb[128];
        Hold claim = { .claim=1, .stood=1, .path=ewkb,
                       .path_len=(int)lp_ewkb_path(v, 3, ewkb, sizeof ewkb) };
        assert(claim.path_len > 0);
        lp_id repeated_head[]={v[1],v[1],v[2]};
        uint8_t compact[128];
        Hold compressed={.claim=1,.stood=1,.path=compact,
            .path_len=(int)lp_ewkb_path(repeated_head,3,compact,sizeof compact)};
        lp_index_internal_heads(state,&compressed,1);
        assert(internal_head(state,&v[1]));
        lp_index_internal_heads(state, &claim, 1);
        assert(internal_head(state, &v[1]));
        Cell endpoint = { .id=v[2], .has_r=1, .rel=v[1] };
        lp_id structural;
        lp_id_compose(v, 3, &structural);
        note_evidence(state, &endpoint, structural, v[0], v[1], 0, 1, 1.0);
        assert(lp_id_eq(&endpoint.evidence, &(lp_id){{0}}));
        assert(!lp_program_is_realizable_answer_cell(state, hw, &endpoint));
        lp_id independent = lp_text_decompose(text, (const uint8_t *)"property", 8, NULL, NULL).id;
        lp_id other[3] = { v[0], independent, v[2] }, other_claim;
        lp_id_compose(other, 3, &other_claim);
        note_evidence(state, &endpoint, other_claim, v[0], independent, 0, 1, 0.5);
        endpoint.claim_id = structural;
        assert(lp_id_eq(&endpoint.evidence, &other_claim));
        lp_id attribution = lp_answer_attribution(&endpoint, (lp_id){{0}});
        assert(lp_id_eq(&attribution, &other_claim));
        Cell navigation = { .claim_id = structural };
        lp_id none = lp_answer_attribution(&navigation, (lp_id){{0}});
        assert(lp_id_eq(&none, &(lp_id){{0}}));
        lp_id explicit_claim = lp_answer_attribution(&navigation, other_claim);
        assert(lp_id_eq(&explicit_claim, &other_claim));
        assert(lp_program_is_realizable_answer_cell(state, hw, &endpoint));
        fw->nonly_predicate = 1;
        fw->id.only[0] = v[2];
        assert(!head_read(fw, v, 3));
        fw->id.only[0] = v[1];
        assert(head_read(fw, v, 3));
        fw->id.refuse[fw->nrefuse_predicate++] = v[1];
        assert(!head_read(fw, v, 3));
        fw->nonly_predicate = 0;
        assert(!head_read(fw, v, 3));
        fw->nrefuse_predicate = nrefuse;
        lp_id subtype[2] = { v[1], v[2] };
        lp_id_compose(subtype, 2, &v[1]);
        assert(head_read(fw, v, 3));
        fw->id.refuse[fw->nrefuse_predicate++] = v[1];
        assert(!head_read(fw, v, 3));
        fw->nrefuse_predicate = nrefuse;
    }
    /* Separators and repeated token offsets do not create independent
     * requests. A resolved conjunction is local to its sentence. */
    state->ntraj = state->nocc = 5;
    state->prompt_text = (const uint8_t *)"A. B?";
    state->prompt_len = 5;
    state->occ_off[1] = state->occ_len[1] = 1;
    state->sentence[3] = 1;
    assert(!lp_program_prompt_anchors_coordinated(state, hw, 0, 3));
    state->composed[1] = 1;
    state->role_read[1] = lp_text_decompose(text, (const uint8_t *)"CCONJ", 5, NULL, NULL).id;
    state->role_claim[1] = v[0];
    assert(!lp_program_prompt_anchors_coordinated(state, hw, 0, 3));
    state->sentence[3] = 0;
    assert(lp_program_prompt_anchors_coordinated(state, hw, 0, 3));
    state->sentence[4] = 1;
    state->composed[4] = 1;
    bit_set(state->pool, &state->open, 4);
    assert(!lp_program_prompt_anchors_coordinated(state, hw, 0, 3));
    state->open = (Bits){0};
    assert(lp_program_prompt_anchors_coordinated(state, hw, 0, 3));
    state->role_claim[1] = (lp_id){{0}};
    assert(!lp_program_prompt_anchors_coordinated(state, hw, 0, 3));
    state->prompt_text = NULL;
    state->prompt_len = 0;
    state->composed[1] = 0;

    Field field = {0};
    Cell *candidate = cell(&field, &v[2]);
    Bits anchors = {0};
    bit_set(state->pool, &anchors, 0);
    bit_set(state->pool, &anchors, 3);
    state->open = anchors;
    state->occ[0] = v[0];
    state->occ[3] = lp_text_decompose(text, (const uint8_t *)"property", 8, NULL, NULL).id;
    state->role[0] = state->role[3] = 1;
    state->composed[0] = state->composed[3] = 1;
    state->witness_positions=index_witness_positions(state);
    candidate->direct_support = anchors;
    Prop proposal = { .kind=P_CHAIN, .id=v[2], .occ=-1, .grounds=1 };
    lp_id rel = lp_text_decompose(text, (const uint8_t *)"another", 7, NULL, NULL).id;
    Bits single = {0};
    bit_set(state->pool, &single,0);
    candidate->claim_id = rel;
    assert(!lp_program_joint_proposals(state, &field, &proposal, 1, single));
    proposal.chain_claim = rel;
    assert(lp_program_joint_proposals(state, &field, &proposal, 1, single));
    proposal.chain_claim = (lp_id){{0}};
    candidate->claim_id = (lp_id){{0}};
    lp_id strands[3][3] = {{v[0], rel, v[2]}, {state->occ[3], rel, v[2]}, {v[0], state->occ[3], v[2]}};
    lp_id claim;
    for (int i=0; i<3; i++) {
        lp_id_compose(strands[i], 3, &claim);
        note_tuple_evidence(state, candidate, claim, strands[i][0], strands[i][1], 0, i==2,
                            i==2 ? 0.4 : 0.9, strands[i], 3);
        assert(lp_program_joint_proposals(state, &field, &proposal, 1, anchors) == (i==2));
    }
    assert(lp_id_eq(&candidate->evidence, &claim) && proposal.conf == 0.4);
    /* A failed leader must neither complete the answer nor suppress a
     * later candidate with real evidence for the outstanding position. */
    Prop ranked[] = {
        {.id=rel, .kind=P_CHAIN, .grounds=2},
        {.id=v[2], .kind=P_SHAPE, .grounds=1, .conf=0.8},
        proposal
    };
    assert(lp_program_continue_proposals(state,&field,ranked,3,single,0)==1);
    assert(ranked[0].kind==P_CHAIN && lp_id_eq(&ranked[0].id,&v[2]));
    /* Once ordered continuation (P_FOLLOW) has started, an unrelated P_CHAIN must not splice onto it. */
    assert(!lp_program_continue_proposals(state,&field,ranked,1,single,1));
    /* Three-tier lexical preference: named lexicalization (2) > lexical gloss /
     * matched prompt predicate (1) > unasked incidental relation (0). */
    {
        lp_id gloss_id = lp_text_decompose(text, (const uint8_t *)"gloss", 5, NULL, NULL).id;
        lp_id named_id = lp_text_decompose(text, (const uint8_t *)"named", 5, NULL, NULL).id;
        lp_id inc_id = lp_text_decompose(text, (const uint8_t *)"incid", 5, NULL, NULL).id;
        Cell *cg = cell(&field, &gloss_id);
        cg->has_r = 1; cg->evidence = claim; cg->evidence_conf = 0.2;
        cg->evidence_support = single; cg->direct_support = single; cg->support = single;
        cg->lexical_source = claim;
        Cell *cn = cell(&field, &named_id);
        cn->has_r = 1; cn->evidence = claim; cn->evidence_conf = 0.1;
        cn->evidence_support = single; cn->direct_support = single; cn->support = single;
        cn->lexical_source = claim; cn->lexical_to = v[0];
        Cell *ci = cell(&field, &inc_id);
        ci->has_r = 1; ci->evidence = claim; ci->evidence_conf = 0.9;
        ci->evidence_support = single; ci->direct_support = single; ci->support = single;
        Prop tprops[3] = {
            {.kind=P_CHAIN, .id=inc_id, .occ=-1, .grounds=1},
            {.kind=P_CHAIN, .id=gloss_id, .occ=-1, .grounds=1},
            {.kind=P_CHAIN, .id=named_id, .occ=-1, .grounds=1}
        };
        assert(lp_program_joint_proposals(state, &field, tprops, 3, single) == 3);
        assert(tprops[0].lexical == 0 && tprops[1].lexical == 1 && tprops[2].lexical == 2);
        /* Multi-clause continuation steps must preserve the exact same 3-tier lexical ranking. */
        tprops[0].lexical = tprops[1].lexical = tprops[2].lexical = 0;
        assert(lp_program_continue_proposals(state, &field, tprops, 3, single, 0) == 3);
        assert(tprops[0].lexical == 0 && tprops[1].lexical == 1 && tprops[2].lexical == 2);
        /* ISO-639-3 homograph word ("hot") is realizable on a content/lexical edge
         * and excluded only when reached as a language property tag. */
        lp_id hot_id = lp_text_decompose(text, (const uint8_t *)"hot", 3, NULL, NULL).id;
        assert(lp_program_is_realizable_id(state, hw, &hot_id));
        Cell hot_word = { .id = hot_id, .has_r = 1, .onward = ROUTE_OPEN, .rel = rel, .lexical_to = claim };
        assert(lp_program_is_realizable_answer_cell(state, hw, &hot_word));
        Cell hot_tag = { .id = hot_id, .has_r = 1, .onward = ROUTE_PROPERTY, .rel = fw->id.language[0] };
        assert(!lp_program_is_realizable_answer_cell(state, hw, &hot_tag));
        /* Unasked schema-level properties (e.g. FrameNet LU boolean flags) are
         * excluded unless the prompt itself matched their predicate. */
        Cell schema_prop = { .id = v[2], .has_r = 1, .onward = ROUTE_PROPERTY, .rel = rel, .evidence_predicate = 0 };
        assert(!lp_program_is_realizable_answer_cell(state, hw, &schema_prop));
        schema_prop.evidence_predicate = 1;
        assert(lp_program_is_realizable_answer_cell(state, hw, &schema_prop));
        /* Firmware-declared attribute_predicate separates intrinsic attribution
         * (HasProperty / MadeUpOf) from spatial/event relations (AtLocation). */
        {
            lp_id has_prop = lp_text_decompose(text, (const uint8_t *)"HasProperty", 11, NULL, NULL).id;
            lp_id at_loc = lp_text_decompose(text, (const uint8_t *)"AtLocation", 10, NULL, NULL).id;
            assert(fw->nattribute_predicate > 0);
            assert(is_attribute_predicate_rel(state, &has_prop));
            assert(!is_attribute_predicate_rel(state, &at_loc));
        }
        /* Empty-field projection receipt (APPLY/BIND) must never dereference
         * fd->c or ctx_hub even if bind[].choice was zero-initialized. */
        {
            Field empty_fd = {0};
            Bind b_arr[5];
            memset(b_arr, 0, sizeof b_arr);
            FILE *tf = tmpfile();
            if (tf) {
                lp_program_receipt_frontier(tf, state, &empty_fd, hw, b_arr);
                fclose(tf);
            }
            /* Multi-hop evidence_layers (rounds > 1) must not trigger a 1-hop
             * impossibility short-circuit when at least one anchor has claims. */
            int prev_ev = fw->evidence_layers, prev_rd = fw->rounds;
            int prev_ntraj = state->ntraj;
            state->ntraj = state->nocc;
            fw->evidence_layers = 1; fw->rounds = 3;
            JointPlan jp = { .anchors = anchors, .required = 2, .bound = 1, .first = -1 };
            lp_joint_finish(state, &empty_fd, &jp, 1);
            assert(jp.impossible == 0);
            free(jp.next);
            fw->rounds = 1;
            jp = (JointPlan){ .anchors = anchors, .required = 2, .bound = 1, .first = -1 };
            lp_joint_finish(state, &empty_fd, &jp, 1);
            assert(jp.impossible == 1);
            free(jp.next);
            fw->evidence_layers = prev_ev; fw->rounds = prev_rd;
            state->ntraj = prev_ntraj;
        }
        candidate = cell_find(&field, &v[2]);
    }
    candidate->direct_support=(Bits){0};
    assert(!lp_program_continue_proposals(state,&field,ranked,1,single,0));
    candidate->direct_support=anchors;
    lp_idmap_free(state->witness_positions);
    state->witness_positions=NULL;
    assert(lp_program_joint_proposals(state, &field, &proposal, 1, single));
    state->polarity[3]=-1;
    assert(!lp_program_joint_proposals(state,&field,&proposal,1,single));
    bit_set(state->pool, &candidate->support,3);
    assert(lp_program_joint_proposals(state,&field,&proposal,1,single));
    bit_set(state->pool, &candidate->neg_support,3);
    assert(!lp_program_joint_proposals(state,&field,&proposal,1,single));
    candidate->support=candidate->neg_support=(Bits){0};
    state->polarity[3]=1;
    /* A lower-salience question still needs evidence at its own
     * occurrence. Neither a repeated handle nor pooled support suffices. */
    state->occ[4] = state->occ[0];
    bit_set(state->pool, &state->open, 4);
    assert(!lp_program_joint_proposals(state, &field, &proposal, 1, anchors));
    bit_set(state->pool, &candidate->direct_support, 4);
    assert(!lp_program_joint_proposals(state, &field, &proposal, 1, anchors));
    bit_set(state->pool, &candidate->evidence_support, 4);
    assert(lp_program_joint_proposals(state, &field, &proposal, 1, anchors));
    state->open = anchors;
    state->composed[4] = 0;
    state->sentence[4] = 0;
    candidate->evidence_conf = 0;
    assert(!lp_program_continue_proposals(state,&field,&proposal,1,single,0));
    candidate->traj_votes = 2;
    bit_set(state->pool, &candidate->trajectory_support, 0);
    assert(!lp_program_joint_proposals(state, &field, &proposal, 1, anchors));
    bit_set(state->pool, &candidate->trajectory_support, 3);
    /* Two shared containers still do not establish a relation. */
    assert(!lp_program_joint_proposals(state, &field, &proposal, 1, anchors));
    proposal = (Prop){ .kind=P_FOLLOW, .id=v[0], .occ=-1, .grounds=1, .cont=4 };
    assert(!lp_program_joint_proposals(state, &field, &proposal, 1, anchors));
    assert(!lp_program_joint_proposals(state, &field, &proposal, 1, single));
    proposal.cont++;
    assert(lp_program_joint_proposals(state, &field, &proposal, 1, anchors));
    assert(lp_program_joint_proposals(state, &field, &proposal, 1, single));
    assert(lp_program_continue_proposals(state,&field,&proposal,1,anchors,1));
    /* Repeated heads beyond the old inline prefix must be visible exactly
     * once, even if the field moved while other candidates were admitted. */
    Field relations={0};
    lp_id owner={{0}};
    for (unsigned i=1;i<=37;i++) {
        lp_id predicate={{(uint8_t)i}};
        cell_note_head(cell(&relations,&owner),&predicate);
        cell(&relations,&predicate);
    }
    Cell *entry=cell_find(&relations,&owner);
    for (unsigned i=37;i>0;i--) {
        lp_id predicate={{(uint8_t)i}};
        cell_note_head(entry,&predicate);
        assert(lp_id_eq(cell_head(entry,i-1),&predicate));
    }
    assert(entry->nheads==37);
    field_free(&relations);
    field_free(&field);
    /* No corpus name, spelling rule or conventional label is required.
     * Substitute a different predicate and unrelated Unicode handles. */
    lp_id saved_form = fw->id.sense_rel[2];
    assert(fw->nsense_predicate > 2);
    fw->id.sense_rel[2] = rel;
    lp_program_index_occurrences(state);
    assert(lp_program_joint_first(state,anchors,NULL,NULL,NULL)==0);
    assert(lp_program_joint_first(state,single,NULL,NULL,NULL)==-1);
    assert(lp_program_suffix_first(state,single)==0);
    assert(lp_program_suffix_first(state,anchors)==0);
    {
        Bits part=lp_follow_positions(state,state->ntraj,4);
        assert(!bit_test(&part,0) && bit_test(&part,3));
        assert(bit_equal(&state->open,&anchors));
        Next next={.id=v[2],.len=4,.times=1,.path=rel};
        JointPlan plan={.first=0,.count=1,.next=&next};
        Bits unknown=anchors;
        lp_joint_unknown_suffix(state,&plan,&unknown);
        assert(bit_equal(&unknown,&anchors));
        next.len=5;
        lp_joint_unknown_suffix(state,&plan,&unknown);
        assert(!bit_any(&unknown) && bit_equal(&state->open,&anchors));
    }
    {
        lp_id ids[]={v[0],v[1],v[2]};
        uint8_t tiers[]={0,0,0};
        lp_id children[]={v[0],v[1],v[2],rel,v[1],v[2],rel,v[0],v[1],v[2],rel};
        uint8_t data[512];
        size_t bytes=lp_ewkb_path(children,11,data,sizeof data);
        lp_idmap *counts=lp_idmap_sized(sizeof(Next));
        Ids scratch={0};
        lp_id source;
        lp_id_compose(children,11,&source);
        assert(lp_program_suffix_counts(counts,lp_path_of(data,bytes),source,1,ids,tiers,3,1,&scratch)==2);
        const Next *hit=lp_idmap_lookup(counts,&rel);
        assert(hit && hit->times==2 && hit->len==3 && lp_id_eq(&hit->path,&source));
        lp_vec_free(&scratch); lp_idmap_free(counts);
        lp_id late[514];
        for (int t=0;t<513;t++) late[t]=v[t%2];
        late[513]=rel;
        uint8_t *path=lp_alloc(514*32+64);
        Hold h={.path=path,.path_len=(int)lp_ewkb_path(late,514,path,514*32+64)};
        assert(lp_program_record_place(&h,&v[0],&rel)==514);
        assert(!lp_program_record_place(&h,&v[2],&rel));
        lp_free(path);
    }
    lp_id link[] = {state->occ[0], rel, v[2]};
    Hold att = { .claim=1, .stood=1, .matches=1, .r=lp_rating_stock() };
    lp_program_note_form(state,&att,link,3);
    assert(!lp_program_form_match(state,0,&link[2]));
    att.r.rating += 100;
    fw->id.refuse[fw->nrefuse_predicate++] = rel;
    lp_program_note_form(state,&att,link,3);
    assert(!lp_program_form_match(state,0,&link[2]));
    fw->nrefuse_predicate--;
    lp_id reverse[] = {v[2],rel,state->occ[0]};
    lp_program_note_form(state,&att,reverse,3);
    assert(!lp_program_form_match(state,0,&link[2]));
    lp_program_note_form(state,&att,link,3);
    assert(lp_program_form_match(state,0,&link[2]));
    assert(!lp_program_form_match(state,3,&link[2]));
    lp_id alt = lp_text_decompose(text,(const uint8_t *)"\xe7\x8c\xab",3,NULL,NULL).id;
    link[2] = alt;
    lp_program_note_form(state,&att,link,3);
    assert(lp_program_form_match(state,0,&alt) && lp_program_form_match(state,0,&v[2]));
    fw->id.sense_rel[2] = saved_form;
    /* The less frequent tag has stronger standing. Reverse input order,
     * then make the evidence tie. No frequency or position tie-break. */
    lp_id word = lp_text_decompose(text, (const uint8_t *)"book", 4, NULL, NULL).id;
    lp_id noun = lp_text_decompose(text, (const uint8_t *)"NOUN", 4, NULL, NULL).id;
    lp_id verb = lp_text_decompose(text, (const uint8_t *)"VERB", 4, NULL, NULL).id;
    uint8_t paths[2][128];
    Hold tags[2] = {0};
    for (int i = 0; i < 2; i++) {
        lp_id pair[2] = { word, i ? verb : noun };
        tags[i] = (Hold){ .claim=1, .stood=1, .r=lp_rating_stock(), .matches=i ? 1 : 1000000,
                          .path=paths[i], .path_len=(int)lp_ewkb_path(pair, 2, paths[i], sizeof paths[i]) };
        lp_id_compose(pair, 2, &tags[i].entity);
    }
    tags[1].r.rating += 100;
    state->nocc = 1;
    state->occ[0] = word;
    state->composed[0] = 1;
    int first = 0;
    for (int k = 0; k < 3; k++) {
        state->role_confidence[0] = 0;
        if (k == 2) tags[0].r = tags[1].r;
        lp_program_roles_fallback(state, tags, 2, &word, &first, 1);
        assert(lp_id_eq(&state->role_read[0], k == 2 ? &(lp_id){{0}} : &verb));
        Hold swap = tags[0]; tags[0] = tags[1]; tags[1] = swap;
    }
    {
        State *repeated=calloc(1,sizeof *repeated);
        lp_program_positions(repeated,514);
        repeated->fw=fw;
        repeated->df_ready=1;
        const int at[]={0,256,513};
        for (int i=0;i<3;i++){
            repeated->occ[at[i]]=word;
            repeated->composed[at[i]]=1;
            repeated->df[at[i]]=1;
        }
        repeated->composed[257]=1;
        repeated->occ[257]=rel;
        repeated->df[257]=1;
        repeated->polarity[256]=-1;
        repeated->has_occ_lower[257]=1;
        repeated->occ_lower[257]=word;
        repeated->role[257]=1;
        lp_program_index_occurrences(repeated);
        const WitnessPositions *post=lp_idmap_lookup(repeated->witness_positions,&word);
        assert(lp_prompt_first(repeated,&word)==0 && lp_prompt_first(repeated,&rel)==257);
        assert(post && bit_count_and(&post->exact_positions,&post->exact_positions)==3);
        for (int i=0;i<3;i++) assert(bit_test(&post->exact_positions,at[i]));
        assert(!bit_test(&post->exact_positions,257) && bit_test(&post->positions,257));
        lp_program_roles_fallback(repeated,tags,1,&word,&first,1);
        for (int i=0;i<3;i++){
            assert(eq(repeated->role_claim[at[i]],tags[0].entity));
            assert(!repeated->oov_occ[at[i]]);
        }
        assert(repeated->polarity[256]==-1 && !repeated->oov_occ[257]);
        /* No document frequency by itself proves nothing about a local
         * participant, scoped input, variant, span or negative evidence. */
        Field field={0};
        repeated->oov_occ[513]=1;
        bit_set(repeated->pool,&repeated->open,513);
        Bits blocked=lp_unreachable_by_joint(repeated,&field);
        assert(!bit_any(&blocked));
        repeated->df[513]=0;
        repeated->has_occ_lower[513]=1;
        blocked=lp_unreachable_by_joint(repeated,&field);
        assert(!bit_any(&blocked));
        repeated->has_occ_lower[513]=0;
        repeated->witness_scoped=1;
        blocked=lp_unreachable_by_joint(repeated,&field);
        assert(!bit_any(&blocked));
        repeated->witness_scoped=0;
        blocked=lp_unreachable_by_joint(repeated,&field);
        assert(bit_test(&blocked,513));
        Cell supplied={0};
        field.c=&supplied;
        field.n=1;
        supplied.support=blocked;
        blocked=lp_unreachable_by_joint(repeated,&field);
        assert(!bit_any(&blocked));
        supplied.neg_support=supplied.support;
        supplied.support=(Bits){0};
        blocked=lp_unreachable_by_joint(repeated,&field);
        assert(!bit_any(&blocked));
        repeated->forms=lp_idmap_sized(sizeof(Bits));
        *(Bits *)lp_idmap_get(repeated->forms,&rel,NULL)=supplied.neg_support;
        field.n=0;
        blocked=lp_unreachable_by_joint(repeated,&field);
        assert(!bit_any(&blocked));
        state_free(repeated);
    }
    state_free(state);
    free(fw);
    lp_text_free(text);
    puts("[PASS] Predicate traversal, explicit firmware restrictions and bank label realization");
}

static void test_firmware_suite(void){
    InternalFirmware image;
    char error[192];
    assert(!lp_internal_load(CTX[0],&image,error,sizeof error));
    assert(image.count==LP_INTERNAL_COUNT && image.split>0 && image.expand_end>=image.split);
    assert(image.code[0].op==LP_OP_RESOLVE && image.code[1].op==LP_OP_APPLY);
    assert(image.code[image.count-1].op==LP_OP_WITNESS);
    assert(image.notation[0]==0 && image.definition[0]==0);
    const char *cases[]={
        "internal 1\nCOUPLE always\nBIND always\nCOVER always\nATTEND always\nCONTEXT unresolved\nWALK unresolved\n",
        "internal 1\nATTEND always\n",
        "internal 1\nCOUPLE always\nCOUPLE always\n",
        "internal 1\nCOUPLE maybe\n",
        "internal 1\nCOUPLE always extra\n",
        "internal 1\nCOUPLE always\nBIND always\nCOVER always\nATTEND always\nJOIN unresolved\n",
        "internal 2\nCOUPLE always\n",
        "internal 1\nUNKNOWN always\n",
        "internal 1\nCOUPLE always\nBIND always\nCOVER always\n",
        "internal 1\nCOUPLE always\nRESOLVE always\nBIND always\nCOVER always\nATTEND always\n",
        "for pull\ntake segment\n"
    };
    for (size_t i=0;i<sizeof cases/sizeof *cases;i++) {
        int rc=lp_internal_decode((const uint8_t *)cases[i],strlen(cases[i]),&image,error,sizeof error);
        if (!i) assert(!rc && image.code[4].op==LP_OP_CONTEXT && image.code[5].op==LP_OP_WALK);
        else assert(rc && error[0] && !image.count);
    }

    const char *root = laplace_recipes();
    char fdir[4200];
    snprintf(fdir, sizeof fdir, "%s/../firmware", root);

    static const struct { const char *name; int min_ooda, tie, shape; } CASES[] = {
        { "program.firmware",      1, FW_TIE_FIRST, FW_FRECHET },
        { "coding.firmware",       3, FW_TIE_FIRST, FW_FRECHET },
        { "deductive.firmware",    2, FW_TIE_ASK,   FW_FRECHET },
        { "inductive.firmware",    1, FW_TIE_FIRST, FW_DTW },
        { "abductive.firmware",    2, FW_TIE_ASK,   FW_OUTLIERS },
        { "constructive.firmware", 1, FW_TIE_DRAW,  FW_FRECHET },
        { "critical.firmware",     2, FW_TIE_ASK,   FW_FRECHET },
        { "executive.firmware",    2, FW_TIE_FIRST, FW_FRECHET },
        { "adversarial.firmware",  2, FW_TIE_ASK,   FW_FRECHET },
        { "proof.firmware",        2, FW_TIE_ASK,   FW_FRECHET },
    };

    for (size_t i = 0; i < sizeof CASES / sizeof CASES[0]; i++) {
        char path[4300], err[512] = "";
        snprintf(path, sizeof path, "%s/%s", fdir, CASES[i].name);
        Firmware fw = { 0 };
        int rc = firmware_load_checked(path, FW_PULL, &fw, err, sizeof err);
        assert(rc == 0 && err[0] == 0);
        assert(fw.id.ready == 1);
        assert(fw.ooda_rounds == CASES[i].min_ooda);
        assert(fw.tie == CASES[i].tie);
        assert(fw.shape == CASES[i].shape);
        assert(fw.nearest<0 && fw.walk_fan==0);
        assert(fw.multi_tier == 1);
        assert(fw.combine_clauses == 1);
        assert(fw.nrole_frame >= 5 && ((fw.nrole_frame - 3) % 2) == 0);
        for (int rf = 0; rf < fw.nrole_frame; rf++)
            assert(!lp_id_eq(&fw.role_frame_ids[rf], &(lp_id){{0}}));
        assert(firmware_load_checked(path,FW_SEARCH,&fw,err,sizeof err)==0);
        assert(fw.fan==0);
    }

    {
        Firmware short_fw = { 0 };
        char short_err[512] = "";
        assert(firmware_load_checked("deductive", FW_PULL, &short_fw, short_err, sizeof short_err) == 0 && short_err[0] == 0);
        assert(short_fw.id.ready == 1);
    }

    char chess_fw[4300];
    snprintf(chess_fw, sizeof chess_fw, "%s/chess.firmware", fdir);
    assert(lp_chess_laws_load(chess_fw) >= 2);
    LpChessSearchPolicy pol = lp_chess_search_policy();
    assert(pol.max_depth > 0 && pol.max_nodes > 0 && pol.max_wall_us > 0);
    assert(pol.eval_scale == 0.0 && pol.knn_k == 12 && pol.frechet_weight == 100);
    printf("[PASS] Shipped 10-firmware suite & chess search policy validated offline (eval_scale=%.1f, knn_k=%d, frechet=%d)\n",
           pol.eval_scale, pol.knn_k, pol.frechet_weight);
}

typedef struct { lp_id id; double pt[4]; } StarNode;
static int star_graph_search(const StarNode *nodes, const int (*edges)[4], const int *deg, int n_nodes,
                             int start_idx, int goal_idx, double lam, int use_h,
                             double *cost_out, lp_id *order_out, int *n_exp_out){
    lp_frontier *fr = lp_frontier_new();
    double h0 = use_h ? lam * (lp_angle4(nodes[start_idx].pt, nodes[goal_idx].pt) / 3.14159265358979323846) : 0.0;
    lp_frontier_reach(fr, &nodes[start_idx].id, NULL, NULL, 0.0, h0, 0);
    int nexp = 0; double gcost = -1.0;
    const lp_reached *cur;
    while ((cur = lp_frontier_next(fr)) != NULL) {
        order_out[nexp++] = cur->id;
        int u = -1;
        for (int i = 0; i < n_nodes; i++) if (lp_id_eq(&nodes[i].id, &cur->id)) { u = i; break; }
        if (u == goal_idx) { gcost = cur->cost; break; }
        for (int ei = 0; u >= 0 && ei < deg[u]; ei++) {
            int v = edges[u][ei];
            double ang = use_h ? lp_angle4(nodes[v].pt, nodes[goal_idx].pt) : 0.0;
            if (ang > 3.14159265358979323846) ang = 3.14159265358979323846;
            double hv = use_h ? lam * (ang / 3.14159265358979323846) : 0.0;
            lp_frontier_reach(fr, &nodes[v].id, &nodes[u].id, &nodes[u].id, cur->cost + lam, hv, cur->hops + 1);
        }
    }
    lp_frontier_free(fr);
    *cost_out = gcost; *n_exp_out = nexp;
    return gcost >= 0.0;
}

static void test_astar_heuristic(void){
    double ga[4] = { 1.0, 0.0, 0.0, 0.0 };
    double gb[4] = { 0.0, 1.0, 0.0, 0.0 };
    double ang_same = lp_angle4(ga, ga);
    double ang_orth = lp_angle4(ga, gb);
    double lam = 0.05;
    double h_same = lam * (ang_same / 3.14159265358979323846);
    double h_orth = lam * (ang_orth / 3.14159265358979323846);
    assert(h_same >= 0.0 && h_same < 1e-9);
    assert(h_orth > 0.0 && h_orth <= lam);

    lp_id a, b, g;
    lp_id_codepoint('a', &a);
    lp_id_codepoint('b', &b);
    lp_id_codepoint('g', &g);
    lp_frontier *fr = lp_frontier_new();
    assert(lp_frontier_reach(fr, &b, &a, &a, 0.05, h_orth, 1));
    assert(lp_frontier_reach(fr, &g, &a, &a, 0.05, h_same, 1));
    const lp_reached *first = lp_frontier_next(fr);
    assert(first && lp_id_eq(&first->id, &g));
    lp_frontier_free(fr);

    /* Multi-hop S^3 graph: start(0)->1->2->goal(3) vs 18 off-axis decoy branches at equal edge cost */
    StarNode nodes[22]; int edges[22][4]; int deg[22];
    memset(edges, 0, sizeof edges); memset(deg, 0, sizeof deg);
    static const double goal_pts[4][4] = {
        { 1.0, 0.0, 0.0, 0.0 },
        { 0.8660254037844386, 0.5, 0.0, 0.0 },
        { 0.5, 0.8660254037844386, 0.0, 0.0 },
        { 0.0, 1.0, 0.0, 0.0 }
    };
    for (int i = 0; i < 4; i++) {
        lp_id_codepoint((uint32_t)(0x40 + i), &nodes[i].id);
        memcpy(nodes[i].pt, goal_pts[i], sizeof goal_pts[i]);
    }
    /* Add off-axis decoy branches BEFORE the goal branch so deterministic
     * insertion-index tie-breaking cannot let uniform-cost search hit the goal
     * before depth-3 decoys by edge-order coincidence. */
    for (int d = 0; d < 18; d++) {
        int idx = 4 + d;
        lp_id_codepoint((uint32_t)(0x50 + d), &nodes[idx].id);
        double theta = 0.4 + 0.1 * d;
        nodes[idx].pt[0] = cos(theta); nodes[idx].pt[1] = 0.0;
        nodes[idx].pt[2] = sin(theta); nodes[idx].pt[3] = 0.0;
        if (d < 3) edges[0][deg[0]++] = idx;
        else { int p = 4 + (d - 3) % 12; if (deg[p] < 4) edges[p][deg[p]++] = idx; }
    }
    edges[0][deg[0]++] = 1; edges[1][deg[1]++] = 2; edges[2][deg[2]++] = 3;
    double cost_u = 0.0, cost_a1 = 0.0, cost_a2 = 0.0;
    lp_id ord_u[22], ord_a1[22], ord_a2[22];
    int n_u = 0, n_a1 = 0, n_a2 = 0;
    assert(star_graph_search(nodes, edges, deg, 22, 0, 3, lam, 0, &cost_u, ord_u, &n_u));
    assert(star_graph_search(nodes, edges, deg, 22, 0, 3, lam, 1, &cost_a1, ord_a1, &n_a1));
    assert(star_graph_search(nodes, edges, deg, 22, 0, 3, lam, 1, &cost_a2, ord_a2, &n_a2));
    assert(fabs(cost_a1 - cost_u) < 1e-9);
    assert(n_a1 < n_u && n_a1 == n_a2);
    for (int i = 0; i < n_a1; i++) assert(lp_id_eq(&ord_a1[i], &ord_a2[i]));
    printf("[PASS] 4D angle4 A* admissibility, deterministic tie-breaking, & node-visit reduction (%d -> %d) verified\n", n_u, n_a1);
}

static void test_witness_attribution(void){
    lp_id c1, w1, w2, w3;
    lp_id_codepoint('c', &c1);
    lp_id_codepoint('x', &w1);
    lp_id_codepoint('y', &w2);
    lp_id_codepoint('z', &w3);

    Attested att[4] = {
        { .claim = c1, .trunk = w1, .games = 10.0, .tokens = 10.0, .score = 9.0, .position = 1, .trust = 0.80, .witness = 1 },
        { .claim = c1, .trunk = w1, .games = 10.0, .tokens = 10.0, .score = 9.0, .position = 2, .trust = 0.80, .witness = 1 },
        { .claim = c1, .trunk = w2, .games = 8.0,  .tokens = 8.0,  .score = 7.0, .position = 1, .trust = 0.50, .witness = 1 },
        { .claim = c1, .trunk = w3, .games = 6.0,  .tokens = 6.0,  .score = 6.0, .position = 1, .trust = 0.90, .witness = 1 }
    };
    LpWitnessShare shares[8];
    int zero = witness_attribution_bp(att, 4, NULL, 0, 1, shares, 8);
    assert(zero == 0); /* Fail closed on empty allowlist */

    lp_id allow[2] = { w1, w2 };
    int n = witness_attribution_bp(att, 4, allow, 2, 1, shares, 8);
    assert(n == 2);
    int32_t sum_bp = 0;
    for (int i = 0; i < n; i++) {
        assert(lp_id_eq(&shares[i].witness, &w1) || lp_id_eq(&shares[i].witness, &w2));
        sum_bp += shares[i].share_bp;
    }
    assert(sum_bp == 10000);
    printf("[PASS] Fisher witness attribution (lineage dedup, fail-closed scope, sum_bp == 10000)\n");
}

static void test_chess_search_offline(void){
    LpChessSearchPolicy pol = {
        .max_depth = 3, .quiesce_depth = 2, .max_nodes = 50000,
        .max_wall_us = 200000, .syzygy_pieces = 0, .book_weight = 0, .eval_scale = 1.0
    };
    LpChessSearchResult res = { 0 };
    assert(lp_chess_search(NULL, "6k1/5ppp/8/8/8/8/5PPP/4R1K1 w - - 0 1", "Standard", NULL, 0, 0, &pol, &res) == 0);
    assert(strcmp(res.best_uci, "e1e8") == 0);

    memset(&res, 0, sizeof res);
    assert(lp_chess_search(NULL, "8/8/8/8/8/3K4/8/7k w - - 0 1", "King of the Hill", NULL, 0, 0, &pol, &res) == 0);
    assert(strstr("d4 d5 e4 e5", res.best_uci + 2) != NULL || res.score_cp >= 20000);

    memset(&res, 0, sizeof res);
    assert(lp_chess_search(NULL, "4k3/8/8/8/8/8/8/3QK3 w - - 0 1 +2+0", "Three-check", NULL, 0, 0, &pol, &res) == 0);
    assert(strchr(res.best_san, '+') != NULL || strchr(res.best_san, '#') != NULL);

    memset(&res, 0, sizeof res);
    assert(lp_chess_search(NULL, "4k3/8/8/8/8/8/8/4K3[Q] w - - 0 1", "Crazyhouse", NULL, 0, 0, &pol, &res) == 0);
    assert(res.best_uci[0] != 0);

    LpChessSearchPolicy tiny = pol;
    tiny.max_depth = 6; tiny.max_nodes = 32;
    memset(&res, 0, sizeof res);
    assert(lp_chess_search(NULL, "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", "Standard", NULL, 0, 0, &tiny, &res) == 0);
    assert(res.best_uci[0] != 0 && res.nodes_searched <= 128);
    printf("[PASS] Coarse C chess search offline (Standard mate-in-1, KotH, Three-check, Crazyhouse, budget cap)\n");
}

static void test_ooda_ast_offline(void){
    const char *src0 = "int f(void) { return 41; }\n";
    Ref root0 = { 0 }; Ref *nodes = NULL; uint32_t *sb = NULL, *eb = NULL; size_t nn = 0;
    assert(lp_ooda_decompose_ast(src0, strlen(src0), "c", &root0, &nodes, &sb, &eb, &nn) == 0);
    assert(nn > 0);
    const char *pos41 = strstr(src0, "41");
    assert(pos41 != NULL);
    uint32_t s41 = (uint32_t)(pos41 - src0);
    char *patched = NULL; size_t plen = 0;
    assert(lp_ooda_splice(src0, strlen(src0), s41, s41 + 2u, "42", 2u, &patched, &plen) == 0);
    assert(strcmp(patched, "int f(void) { return 42; }\n") == 0);
    free(patched); free(nodes); free(sb); free(eb);

    /* Exercise the parser at the end of a real translation unit, after
     * enough declarations and nesting to force the storage to grow. */
    lp_buf unit = {0};
    for (int i = 0; i < 180; i++) lp_buf_fmt(&unit, "int variable_%d;\n", i);
    const char *symbol = "last_declaration_with_a_long_source_spelling_beyond_the_old_local_symbol_buffer";
    lp_buf_fmt(&unit, "int %s;\nint lookup(void) { return ", symbol);
    for (int i = 0; i < 24; i++) lp_buf_byte(&unit, '(');
    size_t at = unit.n;
    lp_buf_cstr(&unit, symbol);
    for (int i = 0; i < 24; i++) lp_buf_byte(&unit, ')');
    lp_buf_cstr(&unit, "; }\n");
    size_t unit_len = unit.n;
    char *complete = lp_buf_take(&unit);
    Ref whole = {0};
    assert(lp_ooda_decompose_ast(complete, unit_len, "c", &whole, &nodes, &sb, &eb, &nn) == 0);
    int reached = 0;
    for (size_t k = 0; k < nn; k++)
        if (sb[k] == at && eb[k] == at + strlen(symbol)) reached++;
    assert(reached == 1);
    free(nodes); free(sb); free(eb);

    /* Opt into a real compiler when running the toolchain checks. Both
     * the final argument and the failing identifier must reach it intact. */
    const char *cc = getenv("LAPLACE_OODA_TEST_CC");
    if (cc && *cc) {
        lp_buf command = {0};
        lp_buf_fmt(&command, "\"%s\" -fsyntax-only", cc);
        for (int i = 0; i < 112; i++)
            lp_buf_fmt(&command, " -DVERIFY_ARGUMENT_POSITION_%d=1", i);
        lp_buf_cstr(&command, " {file}");
        char *verify = lp_buf_take(&command);
        char *broken = strdup(complete);
        broken[at + strlen(symbol) - 1] = 'x';
        LpOodaRequest repair = { .code_text = broken, .code_len = unit_len, .lang = "c",
            .verify_cmd = verify, .max_rounds = 2, .read_only = 1, .verify_timeout_s = 30 };
        LpOodaResult checked = {0};
        int result = lp_ooda_run(&repair, &checked);
        if (result || !checked.verified) fprintf(stderr, "Verifier: %s\n%s\n",
            checked.disposition, checked.verifier_log ? checked.verifier_log : "");
        assert(result == 0 && checked.verified && checked.rounds_run == 2);
        assert(checked.patched_len == unit_len && !memcmp(checked.patched_code, complete, unit_len));
        assert(lp_id_eq(&checked.patched_id, &whole.id));
        lp_ooda_result_free(&checked);
        lp_free(verify);
        free(broken);
        puts("Verified late declaration and complete argument list with compiler");
    }
    lp_free(complete);

    LpOodaRequest req = {
        .code_text = src0, .code_len = strlen(src0), .lang = "c",
        .verify_cmd = NULL, .read_only = 1
    };
    LpOodaResult res = { 0 };
    assert(lp_ooda_run(&req, &res) == 0);
    assert(res.unverified_by_toolchain == 1 && res.verified == 0);
    lp_ooda_result_free(&res);

    /* Fail loud when write_file or active repair rounds are requested without verify_cmd */
    LpOodaRequest bad_req = {
        .code_text = src0, .code_len = strlen(src0), .lang = "c",
        .verify_cmd = NULL, .write_file = 1, .max_rounds = 2, .read_only = 0
    };
    LpOodaResult bad_res = { 0 };
    assert(lp_ooda_run(&bad_req, &bad_res) != 0);
    assert(bad_res.verified == 0 && bad_res.exit_code != 0);
    lp_ooda_result_free(&bad_res);

    /* Generalized multi-language AST decomposition (Python) + QR/Gram-Schmidt residual novelty */
    const char *py_src = "def calc_total(items):\n    return sum(items)\n";
    Ref py_root = { 0 }; Ref *py_nodes = NULL; uint32_t *py_sb = NULL, *py_eb = NULL; size_t py_nn = 0;
    assert(lp_ooda_decompose_ast(py_src, strlen(py_src), "python", &py_root, &py_nodes, &py_sb, &py_eb, &py_nn) == 0);
    assert(py_nn > 0);
    free(py_nodes); free(py_sb); free(py_eb);

    double basis[LP_OODA_VEC_DIM] = { 0 };
    double cands[2 * LP_OODA_VEC_DIM] = { 0 };
    double qres[2] = { 0 };
    basis[0] = 3.0; basis[1] = 4.0;
    cands[0] = 6.0; cands[1] = 8.0;                 /* collinear with basis -> residual 0 */
    cands[LP_OODA_VEC_DIM + 2] = 5.0;               /* orthogonal to basis -> residual 1 */
    assert(lp_ooda_qr_residuals(basis, 1u, cands, 2u, LP_OODA_VEC_DIM, qres) == 0);
    assert(qres[0] < 1e-9 && fabs(qres[1] - 1.0) < 1e-9);

    printf("[PASS] OODA AST multi-lang decompose/splice, QR residuals, & fail-loud verify_cmd contract offline\n");
}

typedef LpEngineHandle *(*FnInit)(const char *, char *, size_t);
typedef int32_t (*FnTurn)(LpEngineHandle *, const LpEngineTurnRequest *, LpEngineTurnResponse *);
typedef void (*FnTurnFree)(LpEngineTurnResponse *);
typedef int32_t (*FnChess)(LpEngineHandle *, const LpEngineChessRequest *, LpEngineChessResponse *);
typedef int32_t (*FnMold)(LpEngineHandle *, const LpEngineMoldRequest *, LpEngineMoldResponse *);
typedef void (*FnFree)(LpEngineHandle *);

typedef struct {
    void *lib;
    FnInit init;
    FnTurn turn;
    FnTurnFree turn_free;
    FnChess chess_play;
    FnMold mold_checkpoint;
    FnFree free_fn;
} AbiVtable;

static AbiVtable load_abi_dll(const char *path){
    AbiVtable v = { 0 };
    v.lib = os_dl_open(path);
    assert(v.lib != NULL);
    v.init = (FnInit)os_dl_sym(v.lib, "lp_engine_init");
    v.turn = (FnTurn)os_dl_sym(v.lib, "lp_engine_turn");
    v.turn_free = (FnTurnFree)os_dl_sym(v.lib, "lp_engine_turn_response_free");
    v.chess_play = (FnChess)os_dl_sym(v.lib, "lp_engine_chess_play");
    v.mold_checkpoint = (FnMold)os_dl_sym(v.lib, "lp_engine_mold_checkpoint");
    v.free_fn = (FnFree)os_dl_sym(v.lib, "lp_engine_free");
    assert(v.init && v.turn && v.turn_free && v.chess_play && v.mold_checkpoint && v.free_fn);
    return v;
}

/* Read-only comparison against a selected installed or candidate DLL.
 * Never pass a database credential in argv or return private text. */
static int abi_read(const char *library, const char *session, const char *prompt, int32_t preset,
                    const lp_id *witness, int nwitnesses, const char *history,
                    const LpEngineChatMessage *dialogue, uint32_t count){
    LpEngineAuthorityScope scope = { .witnesses=witness, .nwitnesses=nwitnesses, .scoped=1,
        .capabilities=LP_CAP_READ, .disposition=LP_DISPOSE_ALLOW };
    AbiVtable abi = load_abi_dll(library);
    const char *conn = getenv("LAPLACE_CONNINFO");
    if (!conn || !*conn) return 2;
    char err[512] = "", hex[33];
    LpEngineHandle *h = abi.init(conn, err, sizeof err);
    if (!h) { fputs("Failed to open the selected Engine database\n", stderr); return 1; }
    lp_envelope env = lp_envelope_preset(preset);
    if (!witness && preset == LP_ENVELOPE_STANDARD) env.max_wall_us = 10000000;
    LpEngineTurnRequest req = { .user="transfer-check", .session=session, .prompt=prompt, .authority=witness ? &scope : NULL,
        .firmware_path=firmware_path(), .read_only=1, .seed=1, .temperature=-1, .envelope=&env };
    LpEngineChatMessage messages[] = {
        { .role="user", .content=history }, { .role="user", .content=prompt }
    };
    if (dialogue) {
        req.messages = dialogue;
        req.nmessages = count;
    } else if (history) {
        req.messages = messages;
        req.nmessages = 2;
        if (preset!=LP_ENVELOPE_UNLIMITED) req.envelope = NULL;
    }
    LpEngineTurnResponse out = {0};
    int rc = 0;
    for (int i = 0; i < (witness && !dialogue ? 2 : 1); i++) {
        if (i) { abi.turn_free(&out); memset(&out, 0, sizeof out); }
        rc = abi.turn(h, &req, &out);
        if (rc) { fprintf(stderr,"ABI failed: %s\n",out.error); break; }
        if (witness && !i) fprintf(stderr, "first scoped call wall_us=%llu truncated=%u\n",
            (unsigned long long)out.work.wall_us, (unsigned)out.work.truncated);
    }
    if (witness) fprintf(stderr, "scoped rc=%d wall_us=%llu disposition=%s\n", rc,
                         (unsigned long long)out.work.wall_us, out.disposition);
    if (!rc) {
        printf("ABI_RESULT {\"prompt\":\"%s\",", (lp_id_hex(&out.prompt_id, hex), hex));
        lp_id_hex(&out.response_id, hex);
        printf("\"response\":\"%s\",\"ordinal\":%d,\"turns_before\":%d,", hex, out.ordinal, out.turns_before);
        lp_id_hex(&out.decision_id, hex);
        printf("\"decision\":\"%s\",", hex);
        printf("\"exhausted_reason\":%d,\"wall_us\":%llu,", (int)out.work.exhausted_reason,
               (unsigned long long)out.work.wall_us);
        printf("\"probes\":%llu,\"rows\":%llu,\"truncated\":%s,",
               (unsigned long long)out.work.db_probes, (unsigned long long)out.work.rows_scanned,
               out.work.truncated ? "true" : "false");
        lp_id_hex(&out.program_id, hex);
        printf("\"program\":\"%s\",\"steps\":[", hex);
        for (uint32_t i = 0; i < out.nsteps; i++) {
            lp_id_hex(&out.steps[i].entity_id, hex);
            printf("%s\"%s\"", i ? "," : "", hex);
        }
        printf("],\"shares\":{");
        for (uint32_t i = 0; i < out.nshares; i++) {
            lp_id_hex(&out.shares[i].witness, hex);
            printf("%s\"%s\":%d", i ? "," : "", hex, out.shares[i].share_bp);
        }
        puts("}}");
    }
    abi.turn_free(&out);
    abi.free_fn(h);
    return rc;
}

static void test_abi_authority(const AbiVtable *abi, LpEngineHandle *h){
    assert(h != NULL);
    LpEngineAuthorityScope no_cap = { .capabilities = LP_CAP_NONE, .disposition = LP_DISPOSE_ALLOW };
    LpEngineTurnRequest treq = { .prompt = "hello", .read_only = 1, .authority = &no_cap };
    LpEngineTurnResponse tres = { 0 };
    assert(abi->turn(h, &treq, &tres) == 2 && tres.status_code == 2);
    abi->turn_free(&tres);

    LpEngineAuthorityScope refused = { .capabilities = LP_CAP_ALL, .disposition = LP_DISPOSE_REFUSE };
    treq.authority = &refused;
    assert(abi->turn(h, &treq, &tres) == 2 && tres.status_code == 2);
    abi->turn_free(&tres);

    LpEngineAuthorityScope empty_scope = { .capabilities = LP_CAP_ALL, .disposition = LP_DISPOSE_ALLOW, .scoped = 1, .nwitnesses = 0 };
    treq.authority = &empty_scope;
    assert(abi->turn(h, &treq, &tres) == 2 && tres.status_code == 2);
    abi->turn_free(&tres);

    LpEngineMoldRequest denied = { .out_path = "laplace_abi_denied.gguf", .authority = &empty_scope };
    LpEngineMoldResponse result = { 0 };
    assert(abi->mold_checkpoint(h, &denied, &result) == 2);
    assert(result.status_code == 2 && strstr(result.error, "empty witness allowlist"));
    printf("[PASS] Connected ABI rejects missing capability, refused execution and empty witness scope\n");
}

/* An initialized connection with an explicit nonempty scope and no admitted
 * source must not fall back to the global vocabulary or manufacture edges. */
static int test_abi_export_scope(const AbiVtable *abi){
    const char *conninfo = laplace_db();
    PGconn *pg = db_try(conninfo);
    if (!pg) { puts("[SKIP] PostgreSQL not reachable"); return 77; }
    printf("[INFO] Export scope: %s on %s\n", PQdb(pg), PQhost(pg));
    PQfinish(pg);
    char err[256] = "";
    LpEngineHandle *h = abi->init(conninfo, err, sizeof err);
    assert(h != NULL);
    test_abi_authority(abi, h);
    /* Exercise the step-zero deadline even on a warmed, populated backend. */
    lp_envelope short_env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
    short_env.max_wall_us = 1;
    LpEngineTurnRequest brief = { .model_name="program", .prompt="How does lightning work?",
        .read_only=1, .envelope=&short_env };
    LpEngineTurnResponse response = { 0 };
    assert(abi->turn(h, &brief, &response) == 0);
    assert(response.work.truncated && response.work.exhausted_reason == LP_LIMIT_WALL_US);
    assert(response.text_len == 0 && response.nsteps == 0 && response.nshares == 0);
    assert(strncmp(response.disposition, "truncated:", 10) == 0);
    abi->turn_free(&response);
    puts("[PASS] Deadline before first emission returns no text, steps or shares");
    short_env = (lp_envelope){ .preset = LP_ENVELOPE_STANDARD, .max_db_probes = 1 };
    response = (LpEngineTurnResponse){0};
    assert(abi->turn(h, &brief, &response) == 0);
    assert(response.work.truncated && response.work.exhausted_reason == LP_LIMIT_DB_PROBES);
    assert(!response.text_len && !response.nsteps && !response.nshares);
    assert(strncmp(response.disposition, "truncated:", 10) == 0);
    abi->turn_free(&response);
    const char *label = "test-unadmitted-export-scope";
    lp_id missing = text_ref(CTX[0], (const uint8_t *)label, strlen(label)).id;
    LpEngineAuthorityScope scope = { .witnesses=&missing, .nwitnesses=1, .scoped=1,
        .capabilities=LP_CAP_READ | LP_CAP_EXPORT, .disposition=LP_DISPOSE_ALLOW };
    LpEngineMoldRequest req = { .out_path="laplace_unadmitted_export.gguf", .model_name="unadmitted",
        .authority=&scope, .max_vocab=16, .hidden_dim=32, .n_layers=1, .n_heads=1,
        .recipe_json="{\"name\":\"unadmitted\",\"hidden_size\":32,\"num_layers\":1,"
                     "\"vocab\":{\"size\":16,\"hops\":1,\"fanout\":4,\"seeds\":[\"lightning\"]},"
                     "\"layers\":[{\"heads\":[{\"op\":\"relation\",\"type\":\"*\"}],"
                     "\"ffn\":{\"op\":\"unary\"}}],\"lm_head\":{\"op\":\"trajectory\"}}" };
    assert(!os_exists(req.out_path));
    LpEngineMoldResponse out = { 0 };
    int rc = abi->mold_checkpoint(h, &req, &out);
    fprintf(stderr, "[DIAG] unadmitted scope rc=%d status=%d edges=%u %s\n", rc, out.status_code, out.n_edges, out.error);
    assert(rc == 1 && out.status_code == 1 && out.n_edges == 0 && !os_exists(req.out_path));
    assert(strstr(out.error, "zero substrate edges") || strstr(out.error, "zero vocabulary entities"));
    abi->free_fn(h);
    puts("[PASS] Scoped export with no evidence creates no checkpoint");
    return 0;
}

static void test_abi_dll_offline(const AbiVtable *abi){
    /* init(NULL) selects the configured database. Exercise the disconnected
     * ABI directly and reserve initialized handles for the live tests. */
    LpEngineChessRequest creq = { .fen = "6k1/5ppp/8/8/8/8/5PPP/4R1K1 w - - 0 1", .variant = "Standard", .max_depth = 2 };
    LpEngineChessResponse cres = { 0 };
    assert(abi->chess_play(NULL, &creq, &cres) == 0 && strcmp(cres.best_uci, "e1e8") == 0);

    LpEngineMoldRequest mreq = { .out_path = "laplace_abi_disconnected.gguf", .model_name = "abi-test",
        .hidden_dim = 32, .n_layers = 2, .n_heads = 4 };
    LpEngineMoldResponse mres = { 0 };
    assert(abi->mold_checkpoint(NULL, &mreq, &mres) == 1);
    assert(mres.status_code == 1 && strstr(mres.error, "initialized engine handle"));
    printf("[PASS] Disconnected ABI chess and missing-handle export rejection\n");
}

static void build_test_witness_file(File *f, const char *witness_name, const Ref (*triples)[4], const int *np, int nclaims,
                                    const char (*obs_texts)[128], int nobs){
    memset(f, 0, sizeof *f);
    Ref wref = text_ref(CTX[0], (const uint8_t *)witness_name, strlen(witness_name));
    f->path = witness_name;
    f->witness = wref;
    f->lineage = wref;
    f->has_lineage = 1;
    f->trust = 0.85;

    lp_vec(Ref) parts = { 0 };
    for (int i = 0; i < nclaims; i++) {
        Ref p[4];
        for (int k = 0; k < np[i]; k++) { p[k] = triples[i][k]; p[k].said = p[k].outcome = p[k].position = p[k].spare = 0; }
        Ref cl = said_claim(compose(p, (uint32_t)np[i], ref_above(p, (size_t)np[i])));
        cl.outcome = (uint8_t)lp_outcome_of(1.0, &cl.spare);
        cl.position = (uint32_t)(i + 1);
        Event ev = { .claim = cl.id, .witnessed = cl.id, .score = 1.0f, .enter_rating = 1500.0f,
                     .position = cl.position, .kind = EV_CLAIM, .run = 1 };
        ev_push(&f->ev, &ev);
        lp_push(&parts, cl);
    }
    for (int i = 0; i < nobs; i++) {
        Ref ob = text_ref(CTX[0], (const uint8_t *)obs_texts[i], strlen(obs_texts[i]));
        lp_push(&parts, ob);
    }
    Ref body = parts.n == 1 ? parts.v[0] : compose(parts.v, (uint32_t)parts.n, ref_above(parts.v, parts.n));
    lp_vec_free(&parts);
    Ref tr[2] = { said_metadata(wref), body };
    f->trunk = compose(tr, 2, ref_above(tr, 2));
    f->file = f->trunk;
    f->has_file = 1;
}

static void cleanup_test_witnesses(PGconn *pg, const char *const *names, size_t nnames){
    lp_id *ids = malloc(sizeof(lp_id) * nnames);
    lp_id *records = malloc(sizeof(lp_id) * nnames);
    memset(ids, 0, sizeof(lp_id) * nnames);
    for (size_t i = 0; i < nnames; i++) {
        records[i] = text_ref(CTX[0], (const uint8_t *)names[i], strlen(names[i])).id;
    }
    if (db_ddl_begin_maintenance(pg) == 0) {
        Args fa = { 0 };
        arg_ids(&fa, ids, nnames);
        arg_ids(&fa, records, nnames);
        arg_bool(&fa, false);
        arg_null(&fa);
        PGresult *q = db_call(pg, LP_SQL_FORGET_WITNESSES, &fa);
        args_free(&fa); PQclear(q);
        db_tx(pg, LP_SQL_TX_COMMIT);
        db_ddl_end_maintenance(pg);
    }
    free(ids); free(records);
}

static int test_resolve_exe(const char *exe, char *out, size_t cap){
    const char *path_env = getenv("PATH");
    if (!path_env || !*path_env) return 0;
    char sep = strchr(path_env, ';') ? ';' : ':';
    const char *p = path_env;
    while (*p) {
        const char *q = strchr(p, sep);
        size_t dlen = q ? (size_t)(q - p) : strlen(p);
        if (dlen > 0 && dlen + strlen(exe) + 6 < cap) {
            memcpy(out, p, dlen);
            if (out[dlen - 1] != '/' && out[dlen - 1] != '\\') out[dlen++] = '/';
            snprintf(out + dlen, cap - dlen, "%s", exe);
            os_slashes(out);
            if (os_exists(out) && !os_is_dir(out)) return 1;
        }
        p = q ? q + 1 : p + dlen;
    }
    return 0;
}

static void test_live_chess_block(PGconn *pg, const char *conninfo){
    /* Seed one Wave 2B game-altitude chess trajectory [P0..P4] via real cmd_witness so this test is 100% self-contained even on an empty DB. */
    extern int cmd_witness(int argc, char **argv);
    char pgn_path[512];
    const char *tmp = getenv("TEMP"); if (!tmp || !*tmp) tmp = getenv("TMPDIR"); if (!tmp || !*tmp) tmp = "/tmp";
    snprintf(pgn_path, sizeof pgn_path, "%s/laplace_test_2c_chess.pgn", tmp);
    FILE *pf = fopen(pgn_path, "wb");
    assert(pf != NULL);
    fputs("[Event \"Test2C\"]\n[Site \"Local\"]\n[Date \"2026.11.27\"]\n[Round \"1\"]\n[White \"A\"]\n[Black \"B\"]\n[Result \"1-0\"]\n\n1. e4 e5 2. Nf3 Nc6 1-0\n", pf);
    fclose(pf);
    char *wav[10] = { "witness", "-d", (char *)conninfo, "--as", "test-2c-chess", "--class", "StructuredCorpus", pgn_path, NULL };
    assert(cmd_witness(8, wav) == 0);
    remove(pgn_path);

    const char *start_fen = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1";
    /* Verify bit-exact 4D coord & tier parity between lp_chess_coord_position() in C and PostgreSQL entity.coord */
    {
        Bd sb;
        assert(lp_chess_board_law_fen(&sb, start_fen, strlen(start_fen), lp_chess_law_named("Standard", 8)));
        lp_id spid; lp_chess_id_position(&sb, &spid);
        lp_coord c_local = { { 0, 0, 0, 0 } };
        int16_t t_local = 0;
        assert(lp_chess_coord_position(&sb, &c_local, &t_local) == 1 && t_local == 3);
        double xyzm_local[4], xyzm_db[4] = { 0 };
        uint8_t has_db = 0;
        lp_coord_xyzm(&c_local, xyzm_local);
        coords_of(pg, &spid, 1, xyzm_db, &has_db);
        assert(has_db == 1);
        for (int d = 0; d < 4; d++) assert(fabs(xyzm_local[d] - xyzm_db[d]) < 1e-15);
        printf("[PASS] Chess 4D position coordinate bit-exact parity with PostgreSQL entity.coord (tier=%d)\n", (int)t_local);
    }

    LpChessSearchPolicy spol = {
        .max_depth = 3, .quiesce_depth = 2, .max_nodes = 20000,
        .max_wall_us = 250000, .syzygy_pieces = 0, .book_weight = 100, .eval_scale = 1.0,
        .knn_k = 12, .frechet_weight = 100
    };
    LpChessSearchResult sres = { 0 };
    assert(lp_chess_search(pg, start_fen, "Standard", NULL, 0, 0, &spol, &sres) == 0);
    assert(sres.best_uci[0] != 0 && sres.db_probes >= 2 && sres.traj_curves > 0);
    printf("[PASS] Live substrate chess search (probes=%llu, best=%s, src=%s, curves=%d, nodes=%llu)\n",
           (unsigned long long)sres.db_probes, sres.best_uci, sres.source, sres.traj_curves, (unsigned long long)sres.nodes_searched);

    LpChessSearchPolicy spol_pure = spol;
    spol_pure.eval_scale = 0.0;
    LpChessSearchResult sres_pure = { 0 };
    assert(lp_chess_search(pg, start_fen, "Standard", NULL, 0, 0, &spol_pure, &sres_pure) == 0);
    assert(sres_pure.best_uci[0] != 0 && sres_pure.db_probes >= 2 && sres_pure.from_book == 1 && sres_pure.score_cp != 0 && sres_pure.traj_curves > 0);
    printf("[PASS] Live PURE substrate chess search (eval_scale=0.0, zero MAT[7]: probes=%llu, best=%s, cp=%d, curves=%d, src=%s)\n",
           (unsigned long long)sres_pure.db_probes, sres_pure.best_uci, sres_pure.score_cp, sres_pure.traj_curves, sres_pure.source);

    /* Out-of-book novel position (1. a4 e5 2. h4 d6 3. c3 Nc6 4. Rh3 — never in book): verify 4D GiST KNN4D + Fréchet trajectory field drives pure substrate search */
    const char *novel_fen = "r1bqkbnr/ppp2ppp/2np4/4p3/P6P/2P4R/1P1PPPP1/RNBQKBN1 b Qkq - 1 4";
    LpChessSearchResult sres_oob = { 0 };
    assert(lp_chess_search(pg, novel_fen, "Standard", NULL, 0, 0, &spol_pure, &sres_oob) == 0);
    assert(sres_oob.best_uci[0] != 0 && sres_oob.from_book == 0 && sres_oob.knn_hits > 0 && sres_oob.traj_curves > 0);
    assert(strcmp(sres_oob.source, "knn4d+frechet") == 0);
    printf("[PASS] Live OUT-OF-BOOK pure substrate search (4D GiST KNN4D + Fréchet, zero MAT[7]: knn=%d, curves=%d, best=%s, cp=%d, src=%s)\n",
           sres_oob.knn_hits, sres_oob.traj_curves, sres_oob.best_uci, sres_oob.score_cp, sres_oob.source);

    LpChessSearchResult scoped_empty = { 0 };
    assert(lp_chess_search(pg, start_fen, "Standard", NULL, 0, 1, &spol, &scoped_empty) == 0);
    assert(scoped_empty.best_uci[0] != 0 && scoped_empty.db_probes == 0);
    printf("[PASS] Live substrate chess search fail-closed on empty scope (db_probes=0)\n");
}

static int test_live_db(const AbiVtable *abi){
    const char *conninfo = laplace_db();
    PGconn *pg = db_try(conninfo);
    if (!pg) {
        puts("[SKIP] Live DB tests skipped (PostgreSQL not reachable)");
        return 77;
    }
    printf("[INFO] Connected to database %s on %s\n", PQdb(pg), PQhost(pg));

    static const char *CLEAN_NAMES[5] = { "test-2c-red", "test-2c-blue", "test-2c-icx", "ooda-monologue", "test-2c-chess" };
    cleanup_test_witnesses(pg, CLEAN_NAMES, 5);

    Ref r_light = text_ref(CTX[0], (const uint8_t *)"lightning", 9);
    Ref r_is    = text_ref(CTX[0], (const uint8_t *)"is", 2);
    Ref r_def   = text_ref(CTX[0], (const uint8_t *)"rapid atmospheric electrical discharge", 38);
    Ref r_trans = text_ref(CTX[0], (const uint8_t *)"transfers", 9);
    Ref r_chg   = text_ref(CTX[0], (const uint8_t *)"charge", 6);
    Ref r_atm   = text_ref(CTX[0], (const uint8_t *)"atmosphere", 10);
    Ref r_topic = text_ref(CTX[0], (const uint8_t *)"probe_topic", 11);
    Ref r_rel   = text_ref(CTX[0], (const uint8_t *)"rel", 3);
    Ref r_redv  = text_ref(CTX[0], (const uint8_t *)"red_secret", 10);
    Ref r_bluv  = text_ref(CTX[0], (const uint8_t *)"blue_secret", 11);

    Ref red_t[3][4] = {
        { r_light, r_is, r_def, { 0 } },
        { r_light, r_trans, r_chg, r_atm },
        { r_topic, r_rel, r_redv, { 0 } }
    };
    int red_np[3] = { 3, 4, 3 };
    static const char glue_obs[4][128] = {
        "How does this happen today",
        "How does it run there",
        "How does that move here",
        "How does one check now"
    };
    Ref blue_t[1][4] = { { r_topic, r_rel, r_bluv, { 0 } } };
    int blue_np[1] = { 3 };

    File f[2];
    build_test_witness_file(&f[0], "test-2c-red", red_t, red_np, 3, glue_obs, 4);
    build_test_witness_file(&f[1], "test-2c-blue", blue_t, blue_np, 1, NULL, 0);

    LoadWitness lw[2] = {
        { .id = f[0].trunk.id, .lineage = f[0].witness.id, .trust = f[0].trust, .has_lineage = 1 },
        { .id = f[1].trunk.id, .lineage = f[1].witness.id, .trust = f[1].trust, .has_lineage = 1 }
    };
    Fold *fold = fold_new(); fold_events(fold, f, 2);
    LoadStats ls = { 0 };
    assert(load(conninfo, 1, f, 2, &ls) == 0);
    fold_free(fold);
    assert(load_register(conninfo, 1, lw, 2, f, 2) == 0);
    assert(merge(conninfo, 1, &ls) == 0);
    free(f[0].ev.e); free(f[1].ev.e);

    /* 1. Verify salience_of ranks "lightning" higher than glue "How"/"does" */
    {
        const char *q = "How does lightning work?";
        lp_id occ[64]; size_t nocc = 0;
        text_occurrences(CTX[0], (const uint8_t *)q, strlen(q), occ, 64, &nocc);
        int nsal = 0;
        LpSalienceRow *sal = salience_of(pg, occ, (int)nocc, NULL, 0, &nsal);
        assert(sal && nsal > 0);
        lp_id w_how = text_ref(CTX[0], (const uint8_t *)"How", 3).id;
        lp_id w_does = text_ref(CTX[0], (const uint8_t *)"does", 4).id;
        double s_how = -1.0, s_does = -1.0, s_light = -1.0;
        for (int r = 0; r < nsal; r++) {
            if (lp_id_eq(&sal[r].id, &w_how)) s_how = sal[r].salience;
            if (lp_id_eq(&sal[r].id, &w_does)) s_does = sal[r].salience;
            if (lp_id_eq(&sal[r].id, &r_light.id)) s_light = sal[r].salience;
        }
        assert(s_light > s_how && s_light > s_does);
        free(sal);
        printf("[PASS] Live laplace_salience: lightning (%.3f) > How (%.3f), does (%.3f)\n", s_light, s_how, s_does);
    }

    /* 2. Cold and warm in-process DLL turn latency, probe accounting, attribution and scope isolation. */
    char err[256] = "";
    LpEngineHandle *h = abi->init(conninfo, err, sizeof err);
    assert(h != NULL);

    test_abi_authority(abi, h);

    /* Measure all three calls on one handle. A cold failure cannot earn a
     * pass from a warm retry, or hide a separate FAST failure. */
    lp_envelope fast_env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
    lp_envelope tiny_env = lp_envelope_preset(LP_ENVELOPE_FAST);
    int envelope_failed = 0;
    for (int run = 0; run < 3; run++) {
        const char *label = run == 0 ? "cold STANDARD" : run == 1 ? "warm STANDARD" : "warm FAST";
        const lp_envelope *limits = run == 2 ? &tiny_env : &fast_env;
        LpEngineAuthorityScope red_scope = {
            .witnesses = &f[0].trunk.id, .nwitnesses = 1, .scoped = 1,
            .capabilities = LP_CAP_READ, .disposition = LP_DISPOSE_ALLOW
        };
        LpEngineTurnRequest tr = {
            .model_name = "program", .prompt = "How does lightning work?", .read_only = 1,
            .authority = &red_scope, .envelope = limits
        };
        LpEngineTurnResponse resp = { 0 };
        int trc = abi->turn(h, &tr, &resp);
        int32_t sbp = 0;
        int outside_scope = 0;
        for (uint32_t i = 0; i < resp.nshares; i++) {
            sbp += resp.shares[i].share_bp;
            if (!lp_id_eq(&resp.shares[i].witness, &f[0].trunk.id)) outside_scope = 1;
        }
        int passed = trc == 0 && !resp.work.truncated && resp.text && resp.text_len &&
            strstr(resp.text, "rapid atmospheric electrical discharge") &&
            resp.work.wall_us <= limits->max_wall_us && resp.work.db_probes > 0 &&
            resp.work.db_probes <= (run == 2 ? 8 : 24) && !outside_scope && sbp == 10000;
        fprintf(stderr, "[%s] %s rc=%d wall_us=%llu probes=%llu rows=%llu share_bp=%d outside=%d disposition=%s\n",
                passed ? "PASS" : "FAIL", label, trc, (unsigned long long)resp.work.wall_us,
                (unsigned long long)resp.work.db_probes, (unsigned long long)resp.work.rows_scanned,
                sbp, outside_scope, resp.disposition);
        envelope_failed |= !passed;
        abi->turn_free(&resp);
    }
    if (envelope_failed) {
        abi->free_fn(h);
        cleanup_test_witnesses(pg, CLEAN_NAMES, 5);
        PQfinish(pg);
        return 1;
    }

    /* Witness isolation: Red vs Blue */
    {
        LpEngineAuthorityScope red_scope = {
            .witnesses = &f[0].trunk.id, .nwitnesses = 1, .scoped = 1,
            .capabilities = LP_CAP_READ, .disposition = LP_DISPOSE_ALLOW
        };
        LpEngineTurnRequest tr = { .prompt = "probe_topic", .read_only = 1, .authority = &red_scope };
        LpEngineTurnResponse resp = { 0 };
        assert(abi->turn(h, &tr, &resp) == 0);
        if (!resp.text || strstr(resp.text, "red_secret") == NULL || strstr(resp.text, "blue_secret") != NULL) {
            fprintf(stderr, "[DIAG] red isolation disp=\"%s\" err=\"%s\" text=\"%s\"\n",
                    resp.disposition, resp.error, resp.text ? resp.text : "");
        }
        assert(resp.text && strstr(resp.text, "red_secret") != NULL && strstr(resp.text, "blue_secret") == NULL);
        abi->turn_free(&resp);

        LpEngineAuthorityScope blue_scope = {
            .witnesses = &f[1].trunk.id, .nwitnesses = 1, .scoped = 1,
            .capabilities = LP_CAP_READ, .disposition = LP_DISPOSE_ALLOW
        };
        tr.authority = &blue_scope;
        assert(abi->turn(h, &tr, &resp) == 0);
        assert(resp.text && strstr(resp.text, "blue_secret") != NULL && strstr(resp.text, "red_secret") == NULL);
        abi->turn_free(&resp);
        printf("[PASS] Live witness isolation (#1708): Red vs Blue tenants strictly isolated\n");
    }

    /* Non-muted polysemy check across deductive & program firmwares */
    {
        LpEngineTurnRequest tr = { .model_name = "deductive", .prompt = "probe_topic", .read_only = 1 };
        LpEngineTurnResponse resp = { 0 };
        assert(abi->turn(h, &tr, &resp) == 0);
        assert(resp.text && resp.text_len > 0);
        abi->turn_free(&resp);
        printf("[PASS] Non-muted polysemous turn produced non-empty response under deductive firmware\n");
    }

    /* Refused metadata labels (Synset/vaframe) and ungrounded winners must not win under deductive firmware on real query */
    {
        LpEngineTurnRequest tr = { .model_name = "deductive", .prompt = "How does lightning work?", .read_only = 1, .envelope = &fast_env };
        LpEngineTurnResponse resp = { 0 };
        assert(abi->turn(h, &tr, &resp) == 0);
        assert(resp.text && resp.text_len > 0);
        assert(strstr(resp.text, "Synset") == NULL && strstr(resp.text, "vaframe") == NULL);
        assert(strstr(resp.text, "Honi") == NULL);
        assert(strstr(resp.text, "discharge") != NULL || strstr(resp.text, "light") != NULL);
        printf("[PASS] Live deductive turn grounded & filtered metadata labels (probes=%llu, wall=%.2f ms, text=\"%s\")\n",
               (unsigned long long)resp.work.db_probes, (double)resp.work.wall_us / 1000.0, resp.text);
        abi->turn_free(&resp);
    }

    /* Closed-loop OODA icx self-repair against live DB */
    {
        const char *tmp_c = "laplace_ooda_repair_tmp.c";
        FILE *cf = fopen(tmp_c, "wb");
        assert(cf != NULL);
        const char *broken = "int broken_fn(void) { int x = 7 return x; }\n";
        fwrite(broken, 1, strlen(broken), cf);
        fclose(cf);

        char icx_exe[1024] = "", icx_check_cmd[1152];
        int has_icx = test_resolve_exe("icx.exe", icx_exe, sizeof icx_exe) || test_resolve_exe("icx", icx_exe, sizeof icx_exe);
        snprintf(icx_check_cmd, sizeof icx_check_cmd, "\"%s\" -fsyntax-only %s", has_icx ? icx_exe : "icx", tmp_c);
        char *probe_argv[] = { has_icx ? icx_exe : "icx", "--version", NULL };
        char *pout = NULL; int pcode = 127;
        if (has_icx && os_run_captured(probe_argv, 10, 4096, &pout, &pcode) && pcode == 0) {
            char errf[256] = "";
            Firmware cfw = { 0 };
            char cfwp[4300];
            snprintf(cfwp, sizeof cfwp, "%s/../firmware/coding.firmware", laplace_recipes());
            assert(firmware_load_checked(cfwp, FW_PULL, &cfw, errf, sizeof errf) == 0);

            LpOodaRequest oreq = {
                .conninfo = conninfo, .pg = pg, .fw = &cfw,
                .code_path = tmp_c, .lang = "c",
                .verify_cmd = icx_check_cmd,
                .witness_name = "test-2c-icx",
                .max_rounds = 3, .write_file = 1, .read_only = 0
            };
            LpOodaResult ores = { 0 };
            int orc = lp_ooda_run(&oreq, &ores);
            assert(orc == 0 && ores.verified == 1 && ores.rounds_run >= 2);
            assert(!lp_id_eq(&ores.source_id, &ores.patched_id));
            assert(ores.patched_code && strstr(ores.patched_code, "7;") != NULL);
            lp_ooda_result_free(&ores);
            printf("[PASS] Closed-loop OODA icx compile-fail -> self-repair + WIN witness verified\n");

            /* AST scope symbol-table typo repair (zero log-scraping) */
            const char *typo_c = "laplace_ooda_scope_tmp.c";
            FILE *sf = fopen(typo_c, "wb");
            assert(sf != NULL);
            const char *broken_scope = "int sum_fn(int count) { return cont + 1; }\n";
            fwrite(broken_scope, 1, strlen(broken_scope), sf);
            fclose(sf);

            char icx_scope_cmd[1152];
            snprintf(icx_scope_cmd, sizeof icx_scope_cmd, "\"%s\" -fsyntax-only %s", has_icx ? icx_exe : "icx", typo_c);
            LpOodaRequest sreq = {
                .conninfo = conninfo, .pg = pg, .fw = &cfw,
                .code_path = typo_c, .lang = "c",
                .verify_cmd = icx_scope_cmd,
                .witness_name = "test-2c-icx",
                .max_rounds = 3, .write_file = 1, .read_only = 0
            };
            LpOodaResult sres = { 0 };
            int src_rc = lp_ooda_run(&sreq, &sres);
            assert(src_rc == 0 && sres.verified == 1 && sres.rounds_run >= 2);
            assert(sres.patched_code && strstr(sres.patched_code, "return count + 1") != NULL);
            lp_ooda_result_free(&sres);
            remove(typo_c);
            printf("[PASS] Closed-loop OODA AST scope symbol-table repair verified\n");

            /* Explicit WHY_NOT residual on unrepairable error */
            const char *bad_c = "laplace_ooda_whynot_tmp.c";
            FILE *bf = fopen(bad_c, "wb");
            assert(bf != NULL);
            const char *unfixable = "int bad_fn(void) { unknown_symbol_xyz(1, 2, 3); }\n";
            fwrite(unfixable, 1, strlen(unfixable), bf);
            fclose(bf);

            char icx_bad_cmd[1152];
            snprintf(icx_bad_cmd, sizeof icx_bad_cmd, "\"%s\" -fsyntax-only %s", has_icx ? icx_exe : "icx", bad_c);
            LpOodaRequest breq = {
                .conninfo = conninfo, .pg = pg, .fw = &cfw,
                .code_path = bad_c, .lang = "c",
                .verify_cmd = icx_bad_cmd,
                .witness_name = "test-2c-icx",
                .max_rounds = 2, .write_file = 1, .read_only = 0
            };
            LpOodaResult bres = { 0 };
            int brc = lp_ooda_run(&breq, &bres);
            assert(brc != 0 && bres.verified == 0 && strstr(bres.disposition, "WHY_NOT:") != NULL);
            lp_ooda_result_free(&bres);
            remove(bad_c);
            printf("[PASS] Closed-loop OODA explicit WHY_NOT residual verified\n");

            /* Live substrate AST workspace-code header discovery (#include "engine_abi.h") */
            {
                const char *sub_c = "laplace_ooda_sub_ast_tmp.c";
                FILE *asf = fopen(sub_c, "wb");
                assert(asf != NULL);
                const char *need_hdr = "void *probe_fn(void) { LpEngineHandle *h = lp_engine_init(0, 0, 0); return h; }\n";
                fwrite(need_hdr, 1, strlen(need_hdr), asf);
                fclose(asf);

                char inc_fwd[4300], inc_nat[4300], icx_sub_cmd[8800];
                snprintf(inc_fwd, sizeof inc_fwd, "%s/../src/forward", laplace_recipes());
                snprintf(inc_nat, sizeof inc_nat, "%s/../../Laplace-Native/include", laplace_recipes());
                os_slashes(inc_fwd); os_slashes(inc_nat);
                snprintf(icx_sub_cmd, sizeof icx_sub_cmd, "\"%s\" -fsyntax-only \"-I%s\" \"-I%s\" %s",
                         has_icx ? icx_exe : "icx", inc_fwd, inc_nat, sub_c);

                LpOodaRequest areq = {
                    .conninfo = conninfo, .pg = pg, .fw = &cfw,
                    .code_path = sub_c, .lang = "c",
                    .verify_cmd = icx_sub_cmd,
                    .witness_name = "test-2c-icx",
                    .max_rounds = 3, .write_file = 0, .read_only = 1
                };
                LpOodaResult ares = { 0 };
                int arc = lp_ooda_run(&areq, &ares);
                if (arc == 0 && ares.verified == 1 && ares.patched_code && strstr(ares.patched_code, "engine_abi.h") != NULL) {
                    printf("[PASS] Closed-loop OODA live workspace-code AST header discovery (#include \"engine_abi.h\") verified\n");
                } else {
                    /* Fail loud if workspace-code was ingested (LpEngineHandle exists in substrate) */
                    lp_id sym = text_ref(CTX[0], (const uint8_t *)"LpEngineHandle", 14).id;
                    int nh = 0;
                    Hold *hh = holds_capped_scoped(pg, &sym, 1, 8, 1, 3, NULL, 0, 0, NULL, &nh);
                    holds_free(hh, nh);
                    if (nh > 0) {
                        fprintf(stderr, "[FAIL] workspace-code present (nh=%d) but OODA AST header repair failed: arc=%d verified=%d disp=%s\n",
                                nh, arc, ares.verified, ares.disposition);
                        assert(arc == 0 && ares.verified == 1);
                    } else {
                        printf("[SKIP] OODA workspace-code AST header discovery skipped (workspace-code not ingested)\n");
                    }
                }
                lp_ooda_result_free(&ares);
                remove(sub_c);
            }
        }
        free(pout);
        remove(tmp_c);
    }

    /* Live substrate chess trajectory + game-altitude standings COUPLE probe, pure substrate mode (eval_scale=0), out-of-book KNN4D+Fréchet, & fail-closed empty scope check */
    test_live_chess_block(pg, conninfo);

    /* Live np >= 4 N-ary interior/endpoint traversal under red_scope ([lightning, transfers, charge, atmosphere]) */
    {
        lp_envelope std_env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
        LpEngineAuthorityScope red_scope = {
            .witnesses = &f[0].trunk.id, .nwitnesses = 1, .scoped = 1,
            .capabilities = LP_CAP_READ, .disposition = LP_DISPOSE_ALLOW
        };
        LpEngineTurnRequest ntr = {
            .model_name = "program",
            .prompt = "atmosphere",
            .read_only = 1,
            .authority = &red_scope,
            .envelope = &std_env
        };
        LpEngineTurnResponse nresp = { 0 };
        assert(abi->turn(h, &ntr, &nresp) == 0);
        if (!nresp.text || (strstr(nresp.text, "lightning") == NULL && strstr(nresp.text, "charge") == NULL)) {
            fprintf(stderr, "[DIAG] nary np>=4 disp=\"%s\" text=\"%s\"\n",
                    nresp.disposition, nresp.text ? nresp.text : "");
        }
        assert(nresp.text && (strstr(nresp.text, "lightning") != NULL || strstr(nresp.text, "charge") != NULL));
        printf("[PASS] Live np >= 4 N-ary peer traversal verified (text=\"%s\")\n", nresp.text);
        abi->turn_free(&nresp);
    }

    cleanup_test_witnesses(pg, CLEAN_NAMES, 5);

    /* Regression: OpenAI messages[] STANDARD budget + direct_support gloss ranking (#31 / converse parity) */
    {
        lp_id w_hound = text_ref(CTX[0], (const uint8_t *)"hound", 5).id;
        int nhound = 0;
        Hold *hhound = holds_capped_scoped(pg, &w_hound, 1, 256, 1, 1, NULL, 0, 0, NULL, &nhound);
        holds_free(hhound, nhound);
        if (nhound == 0) {
            printf("[SKIP] Populated-corpus hound/wolf/mold regressions skipped (lexical corpus not yet seeded)\n");
        } else {
        lp_envelope std_env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
        const LpEngineChatMessage hound_msgs[1] = { { .role = "user", .content = "what is a hound" } };
        LpEngineTurnRequest htr = {
            .model_name = "program",
            .messages = hound_msgs,
            .nmessages = 1,
            .read_only = 1,
            .envelope = &std_env
        };
        LpEngineTurnResponse hresp = { 0 };
        int hrc = abi->turn(h, &htr, &hresp);
        int hound_ok = (hrc == 0 && hresp.work.truncated == 0 && hresp.text && hresp.text_len > 0 &&
                        (strstr(hresp.text, "dog") != NULL || strstr(hresp.text, "hunting") != NULL));
        if (!hound_ok) {
            fprintf(stderr, "[DIAG] hound STANDARD hrc=%d trunc=%u wall_us=%llu probes=%llu disp=\"%s\" text=\"%s\"\n",
                    hrc, (unsigned)hresp.work.truncated, (unsigned long long)hresp.work.wall_us,
                    (unsigned long long)hresp.work.db_probes, hresp.disposition, hresp.text ? hresp.text : "");
            fflush(stderr);
        }
        assert(hound_ok);
        printf("[PASS] Regression hound STANDARD non-truncated (wall=%.2f ms, text=\"%s\")\n",
               (double)hresp.work.wall_us / 1000.0, hresp.text);
        abi->turn_free(&hresp);

        {
            const LpEngineChatMessage dog_msgs[1] = { { .role = "user", .content = "What is a dog?" } };
            LpEngineTurnRequest dtr = { .model_name = "program", .messages = dog_msgs, .nmessages = 1, .read_only = 1, .envelope = &std_env };
            LpEngineTurnResponse dresp = { 0 };
            int drc = abi->turn(h, &dtr, &dresp);
            int dog_ok = (drc == 0 && dresp.work.truncated == 0 && dresp.text &&
                          (strstr(dresp.text, "Canis") != NULL || strstr(dresp.text, "domesticated") != NULL));
            if (!dog_ok) fprintf(stderr, "[DIAG] dog STANDARD drc=%d text=\"%s\"\n", drc, dresp.text ? dresp.text : "");
            assert(dog_ok);
            printf("[PASS] Regression dog STANDARD (wall=%.2f ms, text=\"%s\")\n", (double)dresp.work.wall_us / 1000.0, dresp.text);
            abi->turn_free(&dresp);

            const LpEngineChatMessage fr_msgs[1] = { { .role = "user", .content = "What is the capital of France?" } };
            LpEngineTurnRequest ftr = { .model_name = "program", .messages = fr_msgs, .nmessages = 1, .read_only = 1, .envelope = &std_env };
            LpEngineTurnResponse fresp = { 0 };
            int frc = abi->turn(h, &ftr, &fresp);
            int fr_ok = (frc == 0 && fresp.work.truncated == 0 && fresp.text && strcmp(fresp.text, "Paris") == 0);
            if (!fr_ok) fprintf(stderr, "[DIAG] france STANDARD frc=%d text=\"%s\"\n", frc, fresp.text ? fresp.text : "");
            assert(fr_ok);
            printf("[PASS] Regression capital of France == Paris (wall=%.2f ms)\n", (double)fresp.work.wall_us / 1000.0);
            abi->turn_free(&fresp);
        }

        static const int32_t ENVS[3] = { LP_ENVELOPE_STANDARD, LP_ENVELOPE_DEEP, LP_ENVELOPE_UNLIMITED };
        const LpEngineChatMessage light_msgs[1] = { { .role = "user", .content = "How does lightning work?" } };
        for (size_t ei = 0; ei < 3; ei++) {
            lp_envelope lenv = lp_envelope_preset(ENVS[ei]);
            LpEngineTurnRequest ltr = {
                .model_name = "program",
                .messages = light_msgs,
                .nmessages = 1,
                .read_only = 1,
                .envelope = &lenv
            };
            LpEngineTurnResponse lresp = { 0 };
            int lrc = abi->turn(h, &ltr, &lresp);
            int light_ok = (lrc == 0 && lresp.work.truncated == 0 && lresp.text && lresp.text_len > 0 &&
                            (strstr(lresp.text, "electric discharge") != NULL || strstr(lresp.text, "discharge") != NULL || strstr(lresp.text, "light") != NULL) &&
                            strstr(lresp.text, "(physics) a manifestation of energy") == NULL);
            if (!light_ok) {
                fprintf(stderr, "[DIAG] lightning env=%d lrc=%d trunc=%u wall_us=%llu disp=\"%s\" text=\"%s\"\n",
                        (int)ENVS[ei], lrc, (unsigned)lresp.work.truncated,
                        (unsigned long long)lresp.work.wall_us, lresp.disposition,
                        lresp.text ? lresp.text : "");
                fflush(stderr);
            }
            assert(light_ok);
            printf("[PASS] Regression lightning env=%d (wall=%.2f ms, text=\"%s\")\n",
                   (int)ENVS[ei], (double)lresp.work.wall_us / 1000.0, lresp.text);
            abi->turn_free(&lresp);
        }

        /* Multi-clause compositional synthesis across 2 anchors with stateful RECOUPLE */
        {
            const LpEngineChatMessage cmp_msgs[1] = { { .role = "user", .content = "Compare a hound and a wolf" } };
            LpEngineTurnRequest ctr = {
                .model_name = "program",
                .messages = cmp_msgs,
                .nmessages = 1,
                .read_only = 1,
                .envelope = &std_env
            };
            LpEngineTurnResponse cresp = { 0 };
            int crc = abi->turn(h, &ctr, &cresp);
            int has_wolf = cresp.text && (strstr(cresp.text, "wolf") != NULL || strstr(cresp.text, "canine") != NULL || strstr(cresp.text, "packs") != NULL);
            int has_hound = cresp.text && (strstr(cresp.text, "hound") != NULL || strstr(cresp.text, "dog") != NULL || strstr(cresp.text, "hunting") != NULL);
            if (crc != 0 || cresp.work.truncated != 0 || !has_wolf || !has_hound) {
                fprintf(stderr, "[DIAG] compare hound/wolf crc=%d trunc=%u wall_us=%llu disp=\"%s\" text=\"%s\"\n",
                        crc, (unsigned)cresp.work.truncated, (unsigned long long)cresp.work.wall_us,
                        cresp.disposition, cresp.text ? cresp.text : "");
            }
            assert(crc == 0 && cresp.work.truncated == 0 && has_wolf && has_hound);
            printf("[PASS] Live multi-clause compositional synthesis (hound+wolf, wall=%.2f ms, text=\"%s\")\n",
                   (double)cresp.work.wall_us / 1000.0, cresp.text);
            abi->turn_free(&cresp);
        }

        /* Honest epistemic abstention: zero softmax hallucination on unknown obligations or ungrounded relations */
        {
            static const char *const ABSTAIN_PROMPTS[5] = {
                "What is the capital of Zorgblax?",
                "What is Zorgblax?",
                "What is the capital of Mars?",
                "What is the capital of banana?",
                "Did Napoleon invent TCP/IP?"
            };
            for (size_t ai = 0; ai < 5; ai++) {
                const LpEngineChatMessage amsgs[1] = { { .role = "user", .content = ABSTAIN_PROMPTS[ai] } };
                LpEngineTurnRequest atr = {
                    .model_name = "program",
                    .messages = amsgs,
                    .nmessages = 1,
                    .read_only = 1,
                    .envelope = &std_env
                };
                LpEngineTurnResponse aresp = { 0 };
                int arc = abi->turn(h, &atr, &aresp);
                int abstained_ok = (arc == 0 && aresp.work.truncated == 0 &&
                                    aresp.text_len == 0 && (!aresp.text || aresp.text[0] == '\0') &&
                                    strstr(aresp.disposition, "abstained:") != NULL);
                if (!abstained_ok) {
                    fprintf(stderr, "[DIAG] abstain[%zu] \"%s\" arc=%d trunc=%u len=%zu disp=\"%s\" text=\"%s\"\n",
                            ai, ABSTAIN_PROMPTS[ai], arc, (unsigned)aresp.work.truncated,
                            aresp.text_len, aresp.disposition, aresp.text ? aresp.text : "");
                    fflush(stderr);
                }
                assert(abstained_ok);
                printf("[PASS] Honest epistemic abstention[%zu] \"%s\" -> disp=\"%s\" (probes=%llu, wall=%.2f ms)\n",
                       ai, ABSTAIN_PROMPTS[ai], aresp.disposition,
                       (unsigned long long)aresp.work.db_probes, (double)aresp.work.wall_us / 1000.0);
                abi->turn_free(&aresp);
            }
        }

        /* Live Mold-a-Model GGUF + SafeTensors synthesis against populated PostgreSQL 18 */
        {
            const char *keep_gguf = getenv("LAPLACE_KEEP_MOLD_GGUF");
            const char *keep_st = getenv("LAPLACE_KEEP_MOLD_SAFETENSORS");
            const char *gguf_out = (keep_gguf && *keep_gguf) ? keep_gguf : "laplace_live_mold_tmp.gguf";
            const char *st_out = (keep_st && *keep_st) ? keep_st : "laplace_live_mold_tmp.safetensors";
            const char *recipe_json =
                "{\"name\":\"laplace-live-mold\","
                "\"hidden_size\":64,\"num_layers\":2,\"intermediate_size\":128,\"tie_embeddings\":false,"
                "\"vocab\":{\"size\":384,\"hops\":2,\"fanout\":32,\"seeds\":[\"lightning\",\"hound\",\"wolf\"]},"
                "\"layers\":["
                "  {\"heads\":[{\"op\":\"trajectory\"},{\"op\":\"relation\",\"type\":\"hypernym\"},{\"op\":\"metric\",\"metric\":\"angular\"},{\"op\":\"unary\"}],\"ffn\":{\"op\":\"unary\"}},"
                "  {\"heads\":[{\"op\":\"trajectory\"},{\"op\":\"relation\",\"type\":\"*\"},{\"op\":\"metric\",\"metric\":\"frechet\"},{\"op\":\"unary\"}],\"ffn\":{\"op\":\"trajectory\"}}"
                "],"
                "\"lm_head\":{\"op\":\"trajectory\",\"scoring\":\"weighted\"}}";

            LpEngineMoldRequest g_req = {
                .out_path = gguf_out, .model_name = "laplace-live-mold",
                .max_vocab = 384, .hidden_dim = 64, .n_layers = 2, .n_heads = 4, .n_kv_heads = 4, .ffn_dim = 128,
                .f16_weights = 0, .format = 0, .tied_embeddings = 0, .recipe_json = recipe_json
            };
            LpEngineMoldResponse g_res = { 0 };
            int grc = abi->mold_checkpoint(h, &g_req, &g_res);
            if (grc != 0) fprintf(stderr, "[DIAG] live GGUF mold failed: rc=%d status=%d err=%s\n", grc, g_res.status_code, g_res.error);
            assert(grc == 0 && g_res.status_code == 0 && g_res.raw_weight_bytes_retained == 0 && g_res.n_vocab > 8 && g_res.n_edges > 0);
            assert(os_exists(gguf_out));
            printf("[PASS] Live Mold-a-Model GGUF verified (vocab=%u, edges=%u, dim=%u, raw_retained=%llu, out=%s)\n",
                   g_res.n_vocab, g_res.n_edges, g_res.hidden_dim, (unsigned long long)g_res.raw_weight_bytes_retained, gguf_out);

            LpEngineMoldRequest s_req = g_req;
            s_req.out_path = st_out;
            s_req.format = 1;
            LpEngineMoldResponse s_res = { 0 };
            int src = abi->mold_checkpoint(h, &s_req, &s_res);
            if (src != 0) fprintf(stderr, "[DIAG] live SafeTensors mold failed: rc=%d status=%d err=%s\n", src, s_res.status_code, s_res.error);
            assert(src == 0 && s_res.status_code == 0 && s_res.raw_weight_bytes_retained == 0 && s_res.n_vocab > 8 && s_res.n_edges > 0);
            assert(os_exists(st_out));
            printf("[PASS] Live Mold-a-Model SafeTensors verified (vocab=%u, edges=%u, dim=%u, raw_retained=%llu, out=%s)\n",
                   s_res.n_vocab, s_res.n_edges, s_res.hidden_dim, (unsigned long long)s_res.raw_weight_bytes_retained, st_out);

            if (!keep_gguf || !*keep_gguf) remove(gguf_out);
            if (!keep_st || !*keep_st) remove(st_out);
        }
        }
    }

    abi->free_fn(h);
    cleanup_test_witnesses(pg, CLEAN_NAMES, 5);
    PQfinish(pg);
    return 0;
}

static void test_forward_unicode_and_multiclause(void){
    /* 1. Language-agnostic clause joining: CJK/Japanese must never get bogus Latin spaces or ASCII dots */
    char *out = calloc(1, 1); size_t outn = 0;
    lp_program_append_out(&out, &outn, "\xE6\x9D\xB1\xE4\xBA\xAC", 0, 1); /* 東京 */
    lp_program_append_out(&out, &outn, "\xE4\xBA\xBA\xE5\x8F\xA3", 0, 1); /* 人口 */
    assert(strcmp(out, "\xE6\x9D\xB1\xE4\xBA\xAC\xE4\xBA\xBA\xE5\x8F\xA3") == 0);
    free(out);

    /* 2. Unicode terminal punctuation (。) and non-ASCII uppercase (Ü, Р) */
    out = calloc(1, 1); outn = 0;
    lp_program_append_out(&out, &outn, "\xE6\x9D\xB1\xE4\xBA\xAC\xE3\x80\x82", 0, 1); /* 東京。 */
    lp_program_append_out(&out, &outn, "\xE6\x97\xA5\xE6\x9C\xAC", 0, 1);             /* 日本 */
    assert(strcmp(out, "\xE6\x9D\xB1\xE4\xBA\xAC\xE3\x80\x82\xE6\x97\xA5\xE6\x9C\xAC") == 0);
    free(out);

    out = calloc(1, 1); outn = 0;
    lp_program_append_out(&out, &outn, "Paris", 0, 1);
    lp_program_append_out(&out, &outn, "\xC3\x9C""ber", 0, 1); /* Über */
    assert(strcmp(out, "Paris. \xC3\x9C""ber") == 0);
    free(out);

    out = calloc(1, 1); outn = 0;
    lp_program_append_out(&out, &outn, "\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0", 0, 1); /* Москва */
    lp_program_append_out(&out, &outn, "\xD0\xA0\xD0\xBE\xD1\x81\xD1\x81\xD0\xB8\xD1\x8F", 0, 1); /* Россия */
    assert(strcmp(out, "\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0. \xD0\xA0\xD0\xBE\xD1\x81\xD1\x81\xD0\xB8\xD1\x8F") == 0);
    free(out);

    /* 3. Full Unicode case-folded & punctuation-trimmed echo detection (accented Latin, Cyrillic, CJK) */
    const char *p_de = "\xC3\x9C""ber?"; /* Über? */
    assert(lp_program_is_prompt_echo((const uint8_t *)p_de, strlen(p_de), "\xC3\xBC""ber", 5, 0) == 1);
    const char *p_ru = "\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0!"; /* Москва! */
    const char *t_ru = "\xD0\xBC\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0";  /* москва */
    assert(lp_program_is_prompt_echo((const uint8_t *)p_ru, strlen(p_ru), t_ru, strlen(t_ru), 0) == 1);
    const char *p_ja = "\xE6\x9D\xB1\xE4\xBA\xAC\xEF\xBC\x9F"; /* 東京？ */
    const char *t_ja = "\xE6\x9D\xB1\xE4\xBA\xAC";             /* 東京 */
    assert(lp_program_is_prompt_echo((const uint8_t *)p_ja, strlen(p_ja), t_ja, strlen(t_ja), 0) == 1);
    assert(lp_program_is_prompt_echo((const uint8_t *)"scatter", 7, "cat", 3, 0) == 0);

    /* 4. Multi-anchor combine_clauses must NOT prematurely stop at enough=0.5 while a salient anchor remains open */
    assert(lp_program_should_stop_enough(0, 1, 1000, 2000, 0.5, 1) == 0);
    assert(lp_program_should_stop_enough(0, 1, 1000, 2000, 0.5, 0) == 1);
    assert(lp_program_should_stop_enough(0, 0, 1000, 2000, 0.5, 1) == 1);
    assert(lp_program_should_stop_enough(1, 1, 0, 2000, 0.5, 0) == 0);
    assert(!lp_program_should_stop_enough(0, 1, 53, 105, 0.5, 0));
    assert(!lp_program_should_stop_enough(0, 1, 0.0001, 1, 0.0, 0));
    assert(lp_program_should_stop_enough(0, 1, 0.25, 1, 0.25, 0));
    assert(lp_program_should_stop_enough(0, 1, 0, 0, 0, 0));

    /* 5. Multi-clause structured claim realization preserves [via, rel, target] without wrapping full sentences */
    char lengthy[1501], altered[1501], joined[sizeof lengthy+sizeof altered+32];
    memset(lengthy,'a',1500); lengthy[1500]=0;
    memcpy(altered,lengthy,sizeof lengthy); altered[1450]='b';
    assert(lp_program_is_prompt_echo((const uint8_t *)lengthy,1500,lengthy,1500,0));
    assert(!lp_program_is_prompt_echo((const uint8_t *)lengthy,1500,altered,1500,0));
    assert(lp_program_format_claim_clause(lengthy,"rel",altered,joined,sizeof joined));
    assert(strlen(joined)==3000+strlen(" (rel): "));
    char cbuf[256] = "";
    assert(lp_program_format_claim_clause("France", "capital", "Paris", cbuf, sizeof cbuf) == 1);
    assert(strcmp(cbuf, "France (capital): Paris") == 0);
    assert(lp_program_format_claim_clause("France", "definition", "A country in Europe.", cbuf, sizeof cbuf) == 0);
    assert(lp_program_format_claim_clause("France", "capital", "Paris is in France", cbuf, sizeof cbuf) == 0);

    /* 6. Firmware lateral directive parsed from program.firmware (no C hardcoding override) */
    {
        Firmware pfw = { 0 }; char perr[512] = "";
        assert(firmware_load_checked("program", FW_PULL, &pfw, perr, sizeof perr) == 0 && perr[0] == 0);
        assert(pfw.nlateral_relation >= 10);
    }
    printf("[PASS] Unicode realization and echo, clause formatting, stopping rule and lateral firmware parsing\n");
}

static void test_standardization_offline(void){
    /* 1. Generic LpTrajField state table + unified Fréchet/DTW curve scoring */
    LpTrajField *tf = lp_traj_field_new();
    assert(tf != NULL);
    lp_vertex vx[3];
    memset(vx, 0, sizeof vx);
    lp_id_codepoint('a', &vx[0].id);
    lp_id_codepoint('b', &vx[1].id);
    lp_id_codepoint('c', &vx[2].id);
    lp_traj_field_add_curve(tf, vx, 3, 0, 120.0, 2.0, 5, 0.0, 0);
    assert(tf->ncurves == 1);
    double sv = 0.0, sw = 0.0;
    assert(lp_traj_field_lookup_state(tf, &vx[1].id, &sv, &sw) == 1);
    assert(fabs(sv - 120.0) < 1e-9 && sw > 1.0);
    /* Populate real tier0 coordinates on the curve and score identical prefix */
    for (int i = 0; i < 3; i++) {
        lp_ref ar = lp_ref_atom(T0, (uint32_t)('a' + i));
        lp_coord_xyzm(&ar.c, tf->curves[0].pts + (size_t)i * 4u);
    }
    tf->curves[0].plen = 3;
    double qval = 0.0, qw = 0.0;
    assert(lp_traj_field_score_curve(tf, tf->curves[0].pts, 2, 1, &qval, &qw) == 1);
    assert(fabs(qval - 120.0) < 1e-6 && qw > 0.0);
    lp_traj_field_free(tf);

    /* 2. Causal lineage collapsing in witness_attribution_bp */
    lp_id claim = { { 1 } }, w1 = { { 2 } }, w2 = { { 3 } }, shared_lin = { { 9 } };
    Attested att[2] = {
        { .claim = claim, .trunk = w1, .lineage = shared_lin, .games = 4.0, .tokens = 4.0, .score = 4.0, .trust = 0.9, .witness = 1, .has_lineage = 1 },
        { .claim = claim, .trunk = w2, .lineage = shared_lin, .games = 4.0, .tokens = 4.0, .score = 4.0, .trust = 0.8, .witness = 1, .has_lineage = 1 }
    };
    LpWitnessShare shares[8];
    int nw = witness_attribution_bp(att, 2, NULL, 0, 0, shares, 8);
    assert(nw == 1 && lp_id_eq(&shares[0].witness, &shared_lin) && shares[0].share_bp == 10000);
    double folded_info = shares[0].fisher_info;
    nw = witness_attribution_bp(att, 2, &w2, 1, 1, shares, 8);
    assert(nw == 1 && lp_id_eq(&shares[0].witness, &w2) && shares[0].share_bp == 10000);
    assert(shares[0].trust == att[1].trust && shares[0].games == 4);
    lp_id both[] = {w2,w1};
    nw = witness_attribution_bp(att, 2, both, 2, 1, shares, 8);
    assert(nw == 2 && shares[0].share_bp == 5000 && shares[1].share_bp == 5000);
    assert(shares[0].fisher_info + shares[1].fisher_info == folded_info);

    /* 3. Firmware include directive + cycle rejection */
    const char *base_f = "lp_test_inc_base.firmware";
    const char *child_f = "lp_test_inc_child.firmware";
    const char *cyc_f = "lp_test_inc_cycle.firmware";
    FILE *f = fopen(base_f, "wb"); assert(f);
    fputs("k 2.5\nfor pull\nrounds 4\n", f);
    fclose(f);
    f = fopen(child_f, "wb"); assert(f);
    fputs("include lp_test_inc_base.firmware\nfor pull\nbreadth 32\n", f);
    fclose(f);
    f = fopen(cyc_f, "wb"); assert(f);
    fputs("include lp_test_inc_cycle.firmware\n", f);
    fclose(f);

    Firmware fw = { 0 };
    char ferr[256] = "";
    assert(firmware_load_checked(child_f, FW_PULL, &fw, ferr, sizeof ferr) == 0);
    assert(fabs(fw.k - 2.5) < 1e-9 && fw.rounds == 4 && fw.breadth == 32);
    assert(firmware_load_checked(cyc_f, FW_PULL, &fw, ferr, sizeof ferr) != 0);
    /* Include scope is stack-local. A long comment remains one record,
     * even when a valid directive starts at the old buffer boundary. */
    char name[64];
    for (int i=0;i<=12;i++) {
        snprintf(name,sizeof name,"lp_test_nested_%d.firmware",i);
        f=fopen(name,"wb"); assert(f);
        if (i<12) fprintf(f,"include lp_test_nested_%d.firmware\n",i+1);
        else {
            fputs("hops 27\n#",f);
            for (int j=1;j<1023;j++) fputc(' ',f);
            fputs("hops 1\nfor search\n",f);
        }
        fclose(f);
    }
    f=fopen(child_f,"wb"); assert(f);
    fputs("for pull\ninclude lp_test_nested_0.firmware\ninclude lp_test_nested_0.firmware\nbreadth 41\n",f);
    fclose(f);
    assert(firmware_load_checked(child_f,FW_PULL,&fw,ferr,sizeof ferr)==0);
    assert(fw.hops==27 && fw.breadth==41);
    for (int i=0;i<=12;i++) {
        snprintf(name,sizeof name,"lp_test_nested_%d.firmware",i);
        remove(name);
    }
    const char *invalid[]={"breadth 1.5","nearest 1e100","rounds 1.01","steps -0.1",
        "walks 4.2","walkfan 2147483648","hops 1e-9999","take chain 1 x |",
        "take chain 1 x | | y","property ili","property ili value:",
        "property ili axis:1:upos","property missing_list x","property ili \"unterminated",
        "lexicalization a b c d e","role nan a",
        "role_frame a b c d e",
        "frames p l s a al pt iv ax ap dt vc ps oa cs ag tr po sf\nrole_frame a b c d",
        "frames p l s a al pt iv ax ap dt vc ps oa cs ag tr po sf\nrole_frame a b c d e f"};
    for (size_t i=0;i<sizeof invalid/sizeof *invalid;i++) {
        f=fopen(child_f,"wb"); assert(f);
        fprintf(f,"for pull\n%s\n",invalid[i]);
        fclose(f);
        assert(firmware_load_checked(child_f,FW_PULL,&fw,ferr,sizeof ferr)!=0);
    }
    f=fopen(child_f,"wb"); assert(f);
    fputs("for pull\ntake chain 1",f);
    for (int i=0;i<=FW_CHAIN;i++) fputs(" x",f);
    fclose(f);
    assert(firmware_load_checked(child_f,FW_PULL,&fw,ferr,sizeof ferr)!=0);
    f=fopen(child_f,"wb"); assert(f);
    fputs("for pull\nrole by ",f);
    for (size_t i=0;i<sizeof fw.role_by;i++) fputc('z',f);
    fclose(f);
    assert(firmware_load_checked(child_f,FW_PULL,&fw,ferr,sizeof ferr)!=0);
    remove(base_f); remove(child_f); remove(cyc_f);

    /* 4. Formal proof-state search fail-closed contract & JSON serialization offline */
    LpProofResult pr = { 0 };
    assert(lp_proof_search(NULL, "", NULL, 0, 0, 4, &pr) == 2 && pr.abstained == 1);
    assert(lp_proof_search((PGconn *)1, "riemannZeta", NULL, 0, 1, 4, &pr) == 0 &&
           pr.abstained == 1 && pr.db_probes == 0 && strcmp(pr.source, "abstained") == 0);
    lp_buf pj = { 0 };
    lp_proof_result_json(&pr, &pj);
    lp_buf_byte(&pj, 0);
    assert(strstr((const char *)pj.b, "\"abstained\":true") != NULL);
    assert(strstr((const char *)pj.b, "\"source\":\"abstained\"") != NULL);
    lp_buf_free(&pj);
    puts("[PASS] Standardization offline suite (LpTrajField, proof_search fail-closed, lineage attribution, firmware include/cycle)");
}

/* Caller supplies a multilingual word, two independently verified
 * languages and one absent language. One ranked sense cannot establish
 * both memberships. An empty authorization scope must establish neither. */
/* Compare the packed last-meeting filter with the election's original
 * logical-position rule on the actual postings, including repeated keys. */
static int live_curves(const char *db,char **words){
    State *st=calloc(1,sizeof *st);
    Firmware *fw=calloc(1,sizeof *fw);
    char err[512]={0};
    assert(st && fw && firmware_load_checked("program",FW_PULL,fw,err,sizeof err)==0);
    st->pg=db_read(db);
    st->rd=reader_new(st->pg);
    st->c=lp_text_new(T0);
    st->fw=fw;
    lp_id keys[3];
    for (int i=0;i<2;i++) assert(lp_text_id(st->c,words[i],strlen(words[i]),keys+i));
    keys[2]=keys[0];
    int nh=0;
    Hold *all=holds_capped_scoped(st->pg,keys,2,-1,0,2,NULL,0,0,NULL,&nh);
    lp_idmap *wanted=lp_idmap_new();
    for (int i=0;i<nh;i++){
        Hold *h=all+i;
        if (lp_is_internal_metadata_path(st->c,h->path,(size_t)h->path_len)) continue;
        size_t n=lp_path_ids(h->path,(size_t)h->path_len,NULL,0);
        lp_id *ids=lp_alloc(n*sizeof *ids);
        lp_path_ids(h->path,(size_t)h->path_len,ids,n);
        size_t after=0;
        for (size_t j=0;j<n;j++)
            if (lp_id_eq(ids+j,keys) || lp_id_eq(ids+j,keys+1)) after=j+1;
        for (size_t j=after;after && j<n;j++) if (lp_tier0_codepoint(T0,ids+j)<0){
            lp_idmap_put(wanted,&h->entity,NULL);
            break;
        }
        lp_free(ids);
    }
    holds_free(all,nh);
    Curve *curves=NULL;
    int count=shape_near(st,keys,3,NULL,NULL,0,&curves);
    assert(!st->path_error && !st->work.truncated);
    printf("per-key postings=%d eligible=%zu measured=%d\n",nh,lp_idmap_count(wanted),count);
    assert(count>0 && (size_t)count==lp_idmap_count(wanted));
    lp_idmap *seen=lp_idmap_new();
    for (int i=0;i<count;i++){
        bool fresh;
        lp_idmap_put(seen,&curves[i].id,&fresh);
        assert(fresh && lp_idmap_find(wanted,&curves[i].id)>=0 && isfinite(curves[i].d));
        free(curves[i].v);
    }
    free(curves);
    st->witness_scoped=1;
    assert(shape_near(st,keys,3,NULL,NULL,0,&curves)==0 && !curves);
    lp_idmap_free(seen); lp_idmap_free(wanted);
    reader_free(st->rd); PQfinish(st->pg); lp_text_free(st->c);
    free(st); free(fw);
    return 0;
}

static int live_languages(const char *db,const char *word,char **langs){
    State *st=calloc(1,sizeof *st);
    Firmware *fw=calloc(1,sizeof *fw);
    char err[512]={0};
    assert(st && fw && firmware_load_checked("program",FW_PULL,fw,err,sizeof err)==0);
    st->pg=db_read(db);
    st->rd=reader_new(st->pg);
    st->c=lp_text_new(T0);
    st->fw=fw;
    lp_id id,lang;
    assert(lp_text_id(st->c,word,strlen(word),&id));
    st->lang=&lang;
    st->nlang=1;
    int widths[]={1,fw->fan};
    for (int i=0;i<2;i++){
        fw->fan=widths[i];
        for (int j=0;j<3;j++){
            assert(lp_text_id(st->c,langs[j],strlen(langs[j]),&lang));
            WordLanguage result[2]={0};
            lp_id keys[]={id,id};
            word_languages(st,keys,2,result);
            assert(!st->path_error && !st->work.truncated);
            for (int k=0;k<2;k++) assert(result[k].known && result[k].matches==(j<2));
            printf("%s %s fan=%d known=%d matches=%d\n",word,langs[j],fw->fan,result[0].known,result[0].matches);
        }
    }
    WordLanguage denied={0};
    st->witness_scoped=1;
    word_languages(st,&id,1,&denied);
    assert(!denied.known && !denied.matches);
    reader_free(st->rd); PQfinish(st->pg); lp_text_free(st->c); free(st); free(fw);
    return 0;
}

int main(int argc, char **argv){
    int curves=argc==5 && !strcmp(argv[1],"--read-curves");
    int languages=argc==7 && !strcmp(argv[1],"--read-languages");
    int export_scope = argc == 2 && !strcmp(argv[1], "--export-scope");
    int offline = argc == 2 && !strcmp(argv[1], "--offline");
    int chess_only = argc == 2 && !strcmp(argv[1], "--chess-only");
    int policy_only = argc == 2 && !strcmp(argv[1], "--predicate-policy");
    int read_standard = (argc == 5 || argc == 6) && !strcmp(argv[1], "--abi-read");
    int read_unlimited = (argc == 5 || argc == 6) && !strcmp(argv[1], "--abi-read-unlimited");
    int long_history = argc == 6 && !strcmp(argv[1], "--abi-read-history-unlimited");
    int read_history = long_history || (argc == 6 && !strcmp(argv[1], "--abi-read-history"));
    int dialogue = argc >= 6 && !strcmp(argv[1], "--abi-dialogue");
    /* A malformed read command must never fall through into fixture writes. */
    if (argc > 1 && !curves && !languages && !export_scope && !offline && !chess_only && !policy_only && !read_standard && !read_unlimited && !read_history && !dialogue) {
        fputs("Expected --read-curves db first second, --read-languages db word present present absent, --offline, --export-scope, --predicate-policy, --chess-only, --abi-read[-unlimited] library session prompt [witness] or --abi-read-history[-unlimited] library session prompt history\n", stderr);
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    db_conninfo_default(LAPLACE_CONNINFO_DEFAULT);
    tier0_open(NULL);
    table_init();
    ctx_open(1);

    if (curves) return live_curves(argv[2],argv+3);
    if (languages) return live_languages(argv[2],argv[3],argv+4);
    if (dialogue) {
        /* --abi-dialogue LIBRARY WITNESS... -- ROLE CONTENT ... */
        lp_id *scope=lp_alloc((size_t)argc*sizeof *scope);
        LpEngineChatMessage *items=lp_alloc((size_t)argc*sizeof *items);
        int i=3,n=0,nw=0,rc=2;
        for (;i<argc && strcmp(argv[i],"--");i++) {
            if (strlen(argv[i])!=32 || !lp_id_unhex(argv[i],&scope[nw++])) goto done;
        }
        if (++i>=argc || (argc-i)%2) goto done;
        for (;i<argc;i+=2) items[n++]=(LpEngineChatMessage){argv[i],argv[i+1]};
        if (strcmp(items[n-1].role,"user")) goto done;
        rc=abi_read(argv[2],"stateless",NULL,LP_ENVELOPE_UNLIMITED,nw?scope:NULL,nw,NULL,items,(uint32_t)n);
done:
        lp_free(items); lp_free(scope);
        return rc;
    }
    if (read_standard || read_unlimited || read_history) {
        lp_id id;
        int scoped=!read_history && argc==6;
        if (scoped && (strlen(argv[5])!=32 || !lp_id_unhex(argv[5],&id))) return 2;
        return abi_read(argv[2], argv[3], argv[4], (read_unlimited || long_history) ? LP_ENVELOPE_UNLIMITED : LP_ENVELOPE_STANDARD,
                        scoped ? &id : NULL, scoped, read_history ? argv[5] : NULL, NULL, 0);
    }
    if (export_scope) {
        AbiVtable abi = load_abi_dll(LAPLACE_ENGINE_ABI_DLL);
        return test_abi_export_scope(&abi);
    }
    if (policy_only) {
        test_occurrence_sets();
        test_predicate_policy();
        test_publication_masks();
        return 0;
    }
    test_firmware_suite();
    test_forward_unicode_and_multiclause();
    test_astar_heuristic();
    test_witness_attribution();
    test_chess_search_offline();
    test_ooda_ast_offline();
    test_standardization_offline();

    AbiVtable abi = load_abi_dll(LAPLACE_ENGINE_ABI_DLL);
    test_abi_dll_offline(&abi);
    if (offline) return 0;
    if (chess_only) {
        const char *conninfo = laplace_db();
        PGconn *pg = db_try(conninfo);
        assert(pg != NULL);
        static const char *const CLEAN_NAMES[5] = { "test-2c-red", "test-2c-blue", "test-2c-ooda", "test-2c-chess", "operator-test" };
        cleanup_test_witnesses(pg, CLEAN_NAMES, 5);
        test_live_chess_block(pg, conninfo);
        cleanup_test_witnesses(pg, CLEAN_NAMES, 5);
        PQfinish(pg);
        return 0;
    }
    return test_live_db(&abi);
}
