#include "test_common.h"
#include "program_evidence.h"
#include "program_endpoints.h"

/* These are structural contract checks. No holder result or role vote is
 * inferred from a plain occurrence or from a simulated database. */
static void test_ordered_windows(Firmware *fw){
    State *s=calloc(1,sizeof *s);
    int old_window=fw->window;
    fw->window=9;
    s->fw=fw;
    lp_program_positions(s,160);
    s->nocc=160;
    s->df_ready=1; s->witness_scoped=1;
    /* Two sentences, 70 and 10 words. Repeated initial spelling, two
     * alternative readings and an exact reading of the same key. */
    for (int j=0;j<160;j++) {
        s->sentence[j]=j>=140;
        s->occ[j]=(lp_id){{(uint8_t)(j%2 ? 250 : j+1)}};
        if (j%2) continue;
        s->composed[j]=1;
        s->polarity[j]=1;
        s->role[j]=0.25;
        bit_set(s->pool,&s->open,j);
    }
    s->occ[140]=s->occ[0];
    s->occ[142]=s->occ[122]=s->occ[2];
    s->occ_lower[0]=s->occ_lower[140]=s->occ[120];
    s->has_occ_lower[0]=s->has_occ_lower[140]=1;
    lp_id_compose(s->occ,160,&s->prompt); s->prompt_tier=3;
    lp_program_window_masks(s,NULL,0,NULL,NULL);
    assert(!s->span_present && !s->entity_masks && !s->work.db_probes);
    lp_program_collect_spans(s);
    lp_program_index_occurrences(s);
    int nwindow=0,nalt=0,late=0,wide=0;
    lp_id target;
    lp_id_compose(s->occ+120,3,&target);
    for (size_t j=0;j<s->span_addresses.n;j++){
        const SpanAddress *a=s->span_addresses.v+j;
        assert(a->begin>=0 && a->begin<a->end && a->end<=s->nocc);
        assert(s->sentence[a->begin]==s->sentence[a->end-1]);
        if (a->source==LP_SPAN_ALTERNATIVE) { nalt++; continue; }
        assert(a->source==LP_SPAN_WINDOW);
        nwindow++;
        lp_id exact;
        lp_id_compose(s->occ+a->begin,(size_t)(a->end-a->begin),&exact);
        assert(eq(exact,s->spans[a->slot].id));
        if (a->begin==128 && a->end==139) late++;
        if (a->begin==122 && a->end==139) wide++;
    }
    int expected=0;
    for (int width=2;width<=9;width++) expected+=70-width+1+10-width+1;
    assert(nwindow==expected && nalt==16 && late==1 && wide==1);
    const WitnessPositions *entry=lp_idmap_lookup(s->witness_positions,&target);
    assert(entry && entry->count==3);
    assert(bit_test(&entry->span,0) && bit_test(&entry->span,120) && bit_test(&entry->span,140));
    assert(!bit_test(&entry->span,1));
    /* Last word is the sole active anchor. Its window includes the
     * preceding word and the exact intervening separator. */
    Bits last={0};
    int first=-1,old_policy=fw->standalone_readings;
    fw->standalone_readings=1;
    int original_length=s->ntraj;
    s->ntraj=s->nocc=159;
    bit_set(s->pool,&last,158);
    s->open=last;
    assert(lp_program_suffix_plan(s,last,&first) && first==156);
    s->sentence[158]++;
    assert(lp_program_suffix_plan(s,last,&first) && first==158);
    s->nocc=160;
    s->ntraj=original_length;
    fw->standalone_readings=old_policy;
    assert(!s->path_error && !s->work.db_probes);
    state_free(s);
    fw->window=old_window;
}

static void test_contextual_windows(Firmware *fw){
    State *s=calloc(1,sizeof *s);
    lp_program_positions(s,7);
    s->nocc=7; s->fw=fw; s->df_ready=1;
    for (int j=0;j<7;j++) {
        s->occ[j]=(lp_id){{(uint8_t)(j+1)}};
        s->sentence[j]=j>=6;
        if (j%2) continue;
        s->composed[j]=1; s->polarity[j]=1;
        s->role[j]=0.0625; s->role_confidence[j]=1;
        s->role_tied[j]=0.0625;
        bit_set(s->pool,&s->open,j);
    }
    s->oov_occ[4]=1; s->role[4]=1.0;
    lp_id_compose(s->occ,7,&s->prompt); s->prompt_tier=3;
    lp_program_collect_spans(s);
    lp_program_index_occurrences(s);
    lp_id keys[5]={s->occ[0],s->occ[4],s->occ[6]};
    lp_id_compose(s->occ,3,keys+3);
    lp_id_compose(s->occ+2,3,keys+4);
    WitnessPositions *entry=lp_idmap_lookup(s->witness_positions,keys+3);
    assert(entry);
    bit_set(s->pool,&entry->span,1);
    int flags[10];
    lp_program_prepare_sources(s,keys,5,flags,LP_SOURCE_PROMPT);
    assert(flags[0]==LP_INPUT_CONTEXT && flags[1]==LP_INPUT_CONTEXT);
    assert(!flags[2] && !flags[4] && flags[6]==LP_INPUT_CONTEXT && !flags[8]);
    s->polarity[2]=-1;
    lp_program_prepare_sources(s,keys,5,flags,LP_SOURCE_PROMPT);
    assert(!flags[6] && !flags[7]);
    s->polarity[2]=1;
    lp_push(&s->disc,keys[3]);
    lp_program_prepare_sources(s,keys,5,flags,LP_SOURCE_PROMPT);
    assert(!flags[6] && !flags[7]);
    state_free(s);
}

/* Returned paths may cover more words than the initial window. Classify
 * every matched occurrence before deciding if a second transfer is due. */
static void test_packed_context(Firmware *fw){
    State *s=calloc(1,sizeof *s);
    int old_window=fw->window;
    fw->window=2;
    lp_program_positions(s,13);
    const lp_id witness={{71}};
    s->fw=fw; s->df_ready=1; s->roles_resolved=1;
    s->witness_scoped=1; s->witness_scope=&witness; s->nwitness_scope=1;
    for (int j=0;j<13;j++) {
        s->occ[j]=(lp_id){{(uint8_t)(j%2 ? 250 : 1+j%6)}};
        if (j%2) continue;
        s->composed[j]=1; s->polarity[j]=1;
        s->role[j]=0.0625;
        bit_set(s->pool,&s->open,j);
    }
    s->occ[12]=(lp_id){{42}};
    s->oov_occ[12]=1; s->role[12]=1.0;
    lp_id_compose(s->occ,13,&s->prompt);
    lp_program_window_masks(s,NULL,0,NULL,NULL);
    lp_program_collect_spans(s);
    lp_program_index_occurrences(s);
    lp_idmap *keys=lp_idmap_new();
    for (int i=0;i<s->nspans;i++) lp_idmap_put(keys,&s->spans[i].id,NULL);
    lp_idmap_put(keys,&s->prompt,NULL);
    Hold rows[2]={0};
    uint8_t buf[2][320];
    lp_id ids[2];
    for (int r=0;r<2;r++) {
        const lp_id *v=s->occ+8*r;
        rows[r].path=buf[r];
        rows[r].path_len=(int)lp_ewkb_path(v,5,buf[r],sizeof buf[r]);
        lp_id_compose(v,5,ids+r);
        rows[r].entity=ids[r];
    }
    lp_envelope envelope={.max_db_probes=1};
    s->envelope=&envelope; s->work.db_probes=1;
    size_t before=s->span_addresses.n;
    assert(lp_program_packed_spans(s,keys,rows,2)==2);
    assert(s->span_addresses.n==before+3 && !s->work.truncated);
    const SpanAddress *a=s->span_addresses.v+before;
    assert(a[0].begin==0 && a[0].end==5 && a[1].begin==6 && a[1].end==11);
    assert(a[0].slot==a[1].slot && a[2].begin==8 && a[2].end==13);
    for (int i=0;i<3;i++) assert(a[i].source==LP_SPAN_PACKED);
    int flags[4];
    ForwardHolders h=lp_program_inputs(s,ids,1,flags,3,LP_SOURCE_PROMPT);
    assert(!h.n && !h.owner && !s->work.truncated && !s->trips);
    assert(flags[0]==LP_INPUT_CONTEXT && flags[1]==LP_INPUT_CONTEXT);
    lp_program_prepare_sources(s,ids,2,flags,LP_SOURCE_SHAPE);
    assert(!flags[0] && !flags[1] && !flags[2] && !flags[3]);
    s->polarity[10]=-1;
    lp_program_prepare_sources(s,ids,2,flags,LP_SOURCE_PROMPT);
    assert(!flags[0] && !flags[1]);
    s->polarity[10]=1;
    lp_push(&s->disc,ids[0]);
    lp_program_prepare_sources(s,ids,2,flags,LP_SOURCE_PROMPT);
    assert(!flags[0] && !flags[1]);
    s->disc.n=0;
    h=lp_program_inputs(s,ids,2,flags,3,LP_SOURCE_PROMPT);
    assert(!h.n && !h.owner && s->work.truncated && !s->trips && s->work.db_probes==1);
    assert(s->work.exhausted_reason==LP_LIMIT_DB_PROBES);
    assert(flags[0]==LP_INPUT_CONTEXT && flags[1]==LP_INPUT_CONTEXT);
    assert(flags[2]==LP_INPUT_UNPROBED && flags[3]==LP_INPUT_UNPROBED);
    assert(!lp_input_probed(flags[0]) && !lp_input_probed(flags[2]));
    lp_idmap_free(keys); state_free(s);
    fw->window=old_window;
}

void test_predicate_policy(void){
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
    /* Re-reading the same claim by a different operator supplies no new
     * evidence. Distinct sources of that claim and distinct claims survive. */
    {
        const lp_id a = {{1}}, b = {{2}};
        lp_id ab, ba;
        lp_id_compose((lp_id[]){a,b}, 2, &ab);
        lp_id_compose((lp_id[]){b,a}, 2, &ba);
        lp_strmap *credited = lp_strmap_sized(sizeof(uint8_t));
        assert(lp_first_claim_credit(credited, &a, &ab));
        assert(lp_first_claim_credit(credited, &b, &ab));
        assert(lp_first_claim_credit(credited, &a, &ba));
        assert(!lp_first_claim_credit(credited, &a, &ab));
        assert(!lp_first_claim_credit(credited, &b, &ab));
        lp_strmap_free(credited);
    }
    test_history_segments(text);
    test_session_projection(text);
    char error[512] = "";
    assert(firmware_load_checked("program", FW_PULL, fw, error, sizeof error) == 0);
    state->fw = fw;
    {
        State *s=calloc(1,sizeof *s);
        lp_program_positions(s,5);
        s->fw=fw;
        lp_id claim={{1}},other={{2}};
        Bits source={0},support={0};
        bit_set(s->pool,&source,1);
        s->catalog_dates=lp_idmap_sized(sizeof(size_t));
        size_t *head=lp_idmap_get(s->catalog_dates,&claim,NULL);
        lp_push(&s->boundaries,((CatalogDate){.year=1940,.known=true}));
        lp_push(&s->boundaries,((CatalogDate){.year=1942,.known=true,.end=true,.previous=1}));
        *head=2;
        assert(!catalog_time(s,&claim,&source,NULL) && catalog_time(s,&other,&source,NULL));
        assert(!lp_terminal_admitted(s,NULL,claim));
        lp_push(&s->years,((YearPosition){3,1941}));
        s->sentence[3]=1;
        assert(!catalog_time(s,&claim,&source,&support) && !bit_any(&support));
        s->sentence[3]=s->sentence[1];
        for (int y=1939;y<=1943;y++) {
            s->years.v[0].year=y;
            support=(Bits){0};
            int ok=(y>=1940 && y<=1942);
            assert(catalog_time(s,&claim,&source,&support)==ok);
            assert(!!bit_test(&support,3)==ok);
        }
        lp_push(&s->boundaries,((CatalogDate){.year=1945,.known=true,.previous=2}));
        *head=3;
        assert(!catalog_time(s,&claim,&source,NULL));
        s->years.v[0].year=1946;
        assert(catalog_time(s,&claim,&source,NULL));
        s->boundaries.v[2].known=false;
        assert(!catalog_time(s,&claim,&source,NULL));
        assert(fw->nobservation_witness>0);
        lp_id record=fw->observation_witness_id[0];
        lp_id trunk;
        lp_id_compose((lp_id[]){record,claim},2,&trunk);
        lp_id sources[]={trunk,other};
        s->registered_sources=lp_idmap_sized(sizeof(RegisteredWitness));
        RegisteredWitness *registered=lp_idmap_get(s->registered_sources,&trunk,NULL);
        *registered=(RegisteredWitness){.trunk=trunk,.record=record,.has_record=1};
        assert(lp_observation_source(s,&trunk));
        lp_id revised;
        lp_id_compose((lp_id[]){record,other},2,&revised);
        registered=lp_idmap_get(s->registered_sources,&revised,NULL);
        *registered=(RegisteredWitness){.trunk=revised,.record=record,.has_record=1};
        assert(lp_observation_source(s,&revised) && !lp_observation_source(s,&other));
        s->witness_scoped=1;
        s->witness_scope=sources;
        s->nwitness_scope=2;
        const lp_id *allowed=NULL;
        int count=0,scoped=0;
        assert(lp_program_testimony_scope(s,&allowed,&count,&scoped));
        assert(scoped && count==1 && eq(allowed[0],other));
        assert(s->nwitness_scope==2 && s->witness_scope==sources);
        lp_idmap_free(s->testimony_scope);
        s->testimony_scope=NULL;
        s->nwitness_scope=1;
        assert(!lp_program_testimony_scope(s,&allowed,&count,&scoped) && scoped && !count);
        state_free(s);
    }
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
    test_ordered_windows(fw);
    test_contextual_windows(fw);
    test_packed_context(fw);
    {
        State *s=calloc(1,sizeof *s);
        lp_program_positions(s,3);
        s->nocc=3; s->fw=fw; s->df_ready=1;
        const lp_id keys[2]={{{1}},{{2}}};
        for (int j=0;j<3;j++) {
            s->occ[j]=keys[j==1];
            s->composed[j]=1; s->role[j]=j==1 ? 0.25 : 0.0625;
            s->role_confidence[j]=1.0; s->role_claim[j]=(lp_id){{3}};
            bit_set(s->pool,&s->open,j);
        }
        lp_program_index_occurrences(s);
        int flags[]={2,2,2,2};
        lp_program_prepare_sources(s,keys,2,flags,LP_SOURCE_SHAPE);
        assert(!flags[0] && !flags[1] && !flags[2] && !flags[3]);
        lp_program_prepare_sources(s,keys,2,flags,LP_SOURCE_PROMPT);
        assert(flags[0]==LP_INPUT_CONTEXT && flags[1]==LP_INPUT_CONTEXT && !flags[2]);
        s->polarity[2]=-1;
        lp_program_prepare_sources(s,keys,2,flags,LP_SOURCE_PROMPT);
        assert(!flags[0] && !flags[1]);
        s->polarity[2]=1;
        lp_push(&s->disc,keys[0]);
        lp_program_prepare_sources(s,keys,2,flags,LP_SOURCE_PROMPT);
        assert(!flags[0] && !flags[1] && s->disc.n==1);
        state_free(s);
    }
    state->nocc=1; state->composed[0]=1; state->role[0]=0.25;
    assert(lp_is_anchor_occ(state,0,0.2));
    assert(lp_is_anchor_occ(state,0,0.9));
    state->role[0]=0.0625;
    assert(!lp_is_anchor_occ(state,0,0.01));
    {
        State *s=calloc(1,sizeof *s);
        lp_program_positions(s,3);
        s->fw=fw;
        s->nocc=3;
        const lp_bank *b=lp_highway_bank(hw,"upos");
        s->role_read[1]=lp_highway_at(hw,b->list,LP_UPOS_SLOT_VERB)->id;
        for (int i=0;i<3;i++){
            s->composed[i]=1;
            s->role[i]=i==1 ? 0.0625 : 0.25;
            bit_set(s->pool,&s->open,i);
        }
        lp_program_predicate_obligations(s,hw);
        assert(!lp_is_anchor_occ(s,1,0.0));
        lp_id pair[2]={s->occ[1],s->role_read[1]};
        lp_id_compose(pair,2,&s->role_claim[1]);
        lp_program_predicate_obligations(s,hw);
        assert(lp_is_anchor_occ(s,1,0.0) && s->role[1]==0.0625);
        s->sentence[2]=1;
        lp_program_predicate_obligations(s,hw);
        assert(!lp_is_anchor_occ(s,1,0.0));
        state_free(s);
    }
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
    assert(!explicit_budget.max_wall_us);
    elapsed.hops=0;
    assert(lp_work_exceeded(&explicit_budget, &elapsed) == LP_LIMIT_NONE);
    explicit_budget.max_wall_us=elapsed.wall_us-1;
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

        /* Two votes from one path are not corroboration. Two distinct
         * ordered paths still do not constitute an attested claim. */
        Cell sequence = { .evidence = structural, .traj_votes = 2,
                          .trajectory = { structural, structural } };
        assert(!lp_ordered_evidence(&sequence, structural));
        sequence.trajectory[1] = independent;
        assert(lp_ordered_evidence(&sequence, structural));
        assert(!lp_ordered_evidence(&sequence, other_claim));

        /* Path cost is not a standing. A scoped terminal rating applies to
         * exactly its own proof, except for corroborated ordered paths. */
        state->terminal_confidence = lp_idmap_sized(sizeof(double));
        *(double *)lp_idmap_get(state->terminal_confidence, &other_claim, NULL) = 0.375;
        endpoint.evidence_conf = 0.125;
        assert(lp_terminal_trust(state, &endpoint, other_claim) == 0.375);
        endpoint.evidence_conf = 0.75;
        assert(lp_terminal_trust(state, &endpoint, other_claim) == 0.375);
        assert(lp_terminal_trust(state, &endpoint, (lp_id){{0}}) == 0.0);
        sequence.evidence_conf = 0.25;
        assert(lp_terminal_trust(state, &sequence, structural) == 0.25);
        assert(lp_terminal_trust(state, &sequence, other_claim) == 0.375);
        lp_idmap_free(state->terminal_confidence);
        state->terminal_confidence = NULL;
        assert(lp_terminal_trust(state, &endpoint, other_claim) == 0.0);
        lp_id path_only = lp_answer_attribution(&sequence, (lp_id){{0}});
        assert(lp_id_eq(&path_only, &(lp_id){{0}}));
        explicit_claim = lp_answer_attribution(&sequence, other_claim);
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
    int suffix_start;
    assert(!lp_program_suffix_plan(state,single,&suffix_start) && suffix_start==0);
    assert(!lp_program_suffix_plan(state,(Bits){0},&suffix_start) && suffix_start==-1);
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
    assert(lp_program_suffix_plan(state,single,&suffix_start) && suffix_start==0);
    assert(lp_program_suffix_plan(state,anchors,&suffix_start) && suffix_start==0);
    {
        int length=state->ntraj,policy=fw->standalone_readings;
        fw->standalone_readings=1;
        state->ntraj=1;
        Prop unary={.kind=P_FOLLOW,.cont=1,.grounds=1};
        assert(!lp_program_suffix_plan(state,single,&suffix_start));
        assert(!lp_program_joint_proposals(state,&field,&unary,1,single));
        fw->standalone_readings=0;
        assert(lp_program_suffix_plan(state,single,&suffix_start));
        fw->standalone_readings=1;
        state->ntraj=length;
        assert(lp_program_suffix_plan(state,anchors,&suffix_start));
        fw->standalone_readings=policy;
    }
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

