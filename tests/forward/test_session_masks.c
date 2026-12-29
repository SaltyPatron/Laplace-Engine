#include "test_common.h"

void test_history_segments(lp_text *text){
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
void test_session_projection(lp_text *text){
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
    const LpPriorMessage prior[]={{.text=question,.assistant=0},{.text=answer,.assistant=1},{.text=question,.assistant=0}};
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
    assert(!lp_layer_predicate_ends(st,keys,hubs,hits,2,NULL));
    lp_idmap_put(keys,&control,NULL);
    hubs[2]=1;
    assert(!lp_layer_predicate_ends(st,keys,hubs,hits,2,NULL));
    for (int type=1;type<=2;type++) {
        hubs[2]=type;
        Ids pending={0};
        lp_idmap *positive_index=lp_layer_predicate_ends(st,keys,hubs,hits,2,&pending);
        assert(positive_index && lp_idmap_count(positive_index)==2 && st->predicate_hits.n==2);
        assert(pending.n==1 && lp_id_eq(&pending.v[0],&control));
        lp_idmap_free(positive_index); lp_vec_free(&pending); lp_vec_free(&st->predicate_hits);
    }
    hubs[2]=0;
    lp_idmap *ends=lp_layer_predicate_ends(st,keys,hubs,hits,2,NULL);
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

void test_publication_masks(void){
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

void test_occurrence_sets(void){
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
void test_spectral_field(Firmware *fw){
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

void test_property_policy(const Firmware *fw,const lp_highway *hw,lp_text *text){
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

