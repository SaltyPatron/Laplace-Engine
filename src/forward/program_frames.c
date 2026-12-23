#include "program_frames_internal.h"

/* Keep mandatory claims in series, once per distinct ID. Re-entering a
 * mapping through another example is not independent corroboration. */
typedef struct {
    int answer, focus, ambiguous;
    Frame premise, query;
    Strands evidence;
    lp_id support[FW_CHAIN*8];
    int nsupport;
    double strength, weakest;
} Solution;
static void rely(Solution *m,const Strand *x){
    if (!x) return;
    for (size_t i=0;i<m->evidence.n;i++) if(eq(m->evidence.v[i].id,x->id)) return;
    lp_push(&m->evidence,*x);
    m->weakest=fmin(m->weakest,x->confidence);
    m->strength=lp_cond_series(m->strength,lp_cond_series(x->confidence,x->policy_weight));
}
static void rely_annotation(const Evidence *e,Solution *m,lp_id id){
    if (missing(id)) return;
    for(size_t i=0;i<e->annotations.n;i++) if(eq(e->annotations.v[i].id,id)){
        rely(m,&e->annotations.v[i]);
        return;
    }
}
static void use_frame(Evidence *e,Solution *m,const Frame *f){
    rely(m,f->predicate); rely(m,f->lemma); rely(m,f->sense_link);
    if (f->sense_link->bridge) {
        const LexicalBridge *b=e->bridges.v+f->sense_link->bridge-1;
        rely(m,&b->source); rely(m,&b->peer);
    }
    for (int i=0;i<f->n;i++) {
        const Argument *a=&f->args[i];
        rely(m,lp_pf_slot_of(e,f->sense,a->arg->rel));
        rely(m,a->arg);
        if (!missing(a->marker_claim)) {
            rely_annotation(e,m,a->marker_claim);
            rely_annotation(e,m,a->marker_tag);
            for (size_t j=0;j<e->links.n;j++)
                if (eq(e->links.v[j].id,a->marker_source)) rely(m,&e->links.v[j]);
        }
    }
}
static void use_role(Solution *m,const RolePath *p){
    rely(m,p->label);
    m->support[m->nsupport++]=p->label->id;
    if (p->role) {
        rely(m,p->role); rely(m,p->class_link); rely(m,p->mapping);
        m->support[m->nsupport++]=p->class_link->id;
        m->support[m->nsupport++]=p->mapping->id;
        m->support[m->nsupport++]=p->role->id;
    }
}
static int has_alias(const Evidence *e,lp_id slot){
    for (size_t k=0;k<e->roles.n;k++)
        if (e->roles.v[k].alias && eq(e->roles.v[k].label->a,slot)) return 1;
    return 0;
}
static int bridge(const Evidence *e,lp_id a,lp_id b,const RolePath **left,const RolePath **right){
    int aa=has_alias(e,a), ab=has_alias(e,b);
    for (size_t i=0;i<e->roles.n;i++) {
        const RolePath *x=&e->roles.v[i];
        if (x->alias!=aa || !eq(x->label->a,a)) continue;
        for (size_t j=0;j<e->roles.n;j++) {
            const RolePath *y=&e->roles.v[j];
            if (y->alias!=ab || !eq(y->label->a,b) || !eq(x->label->b,y->label->b)) continue;
            if (x->alias && y->alias) continue;
            if (*left && !eq((*left)->label->b,x->label->b)) return 0;
            if (!*left || lp_cond_series(x->label->confidence,y->label->confidence)>
                          lp_cond_series((*left)->label->confidence,(*right)->label->confidence)) {
                *left=x; *right=y;
            }
        }
    }
    return *left!=NULL;
}
static void use_analysis(const Evidence *e,Solution *m,const Clause *c){
    rely_annotation(e,m,c->aux_claim);
    rely_annotation(e,m,c->voice_claim);
    rely_annotation(e,m,c->agent_claim);
    rely_annotation(e,m,c->case_claim);
    rely_annotation(e,m,missing(c->stem_claim) ? e->words[c->predicate].role_claim : c->stem_claim);
    for (int i=0;i<c->ndet;i++) rely_annotation(e,m,c->det_claims[i]);
}
static void unify(Evidence *e, const Frame *p, const Frame *q, int focus, const Clause *cs,int nc,Solution *out){
    int cross=!eq(p->sense,q->sense), linked=0;
    Solution match={.answer=-1,.focus=focus,.premise=*p,.query=*q,.strength=1,.weakest=1};
    unsigned used=0;
    for (int j=0;j<q->n;j++) {
        const Argument *want=&q->args[j];
        int hole=want->occ==focus, at=-1;
        const RolePath *via=NULL,*label=NULL;
        for (int i=0;i<p->n;i++) {
            if ((used>>i)&1) continue;
            const Argument *have=&p->args[i];
            if (!hole && !eq(e->words[want->occ].id,e->words[have->occ].id)) continue;
            lp_id a=have->arg->rel,b=want->arg->rel;
            const RolePath *l=NULL,*r=NULL;
            if (cross) {
                if (!bridge(e,a,b,&l,&r)) continue;
            } else if (!eq(a,b)) continue;
            if (at>=0) goto discard;
            at=i; via=l; label=r;
        }
        if (at<0) goto discard;
        used|=1u<<at;
        if (hole) match.answer=p->args[at].occ;
        if (via && label) {
            linked |= via->alias || label->alias;
            use_role(&match,via); use_role(&match,label);
        }
    }
    if (match.answer<0 || q->n<2 || (cross && !linked)) goto discard;
    rely_annotation(e,&match,e->focus_claim);
    for (int k=0;k<nc;k++) if (cs[k].predicate==p->verb || cs[k].predicate==q->verb)
        use_analysis(e,&match,&cs[k]);
    use_frame(e,&match,p);
    use_frame(e,&match,q);
    if (out->answer>=0 && (!eq(e->words[out->answer].id,e->words[match.answer].id) || !eq(out->premise.sense,p->sense))) {
        out->ambiguous=1;
        goto discard;
    }
    if (!out->ambiguous && (out->answer<0 || match.strength>out->strength)) {
        lp_vec_free(&out->evidence);
        *out=match;
        return;
    }
discard:
    lp_vec_free(&match.evidence);
}

static void write_frame(FILE *r,const Evidence *e,const char *name,const Frame *f){
    fprintf(r,",\"%s\":{\"predicate_index\":%d",name,f->verb);
    write_id(r,"sense",f->sense);
    write_id(r,"sense_claim",f->sense_link->id);
    if (f->sense_link->bridge) {
        const LexicalBridge *b=e->bridges.v+f->sense_link->bridge-1;
        write_id(r,"source_lexical_claim",b->source.id);
        write_id(r,"peer_lexical_claim",b->peer.id);
    }
    if (f->lemma) write_id(r,"lemma_claim",f->lemma->id);
    write_id(r,"example",f->example);
    write_id(r,"predicate_claim",f->predicate->id);
    fputs(",\"arguments\":[",r);
    for (int i=0;i<f->n;i++) {
        const Argument *a=&f->args[i];
        fprintf(r,"%s{\"index\":%d,\"example_offset\":%d",i?",":"",a->occ,a->pos);
        write_id(r,"id",e->words[a->occ].id);
        write_id(r,"slot",a->arg->rel);
        write_id(r,"slot_claim",lp_pf_slot_of(e,f->sense,a->arg->rel)->id);
        write_id(r,"argument_claim",a->arg->id);
        if (!missing(a->marker_claim)) {
            write_id(r,"marker_claim",a->marker_claim);
            write_id(r,"marker_tag_claim",a->marker_tag);
            write_id(r,"marker_source_claim",a->marker_source);
            fprintf(r,",\"marker_index\":%d,\"marker_weight\":%.17g",a->marker_occ,a->marker_weight);
        }
        fputc('}',r);
    }
    fputs("]}",r);
}

/* A single compatible nominal may resolve a pronoun. Record every
 * alternative and leave competing bindings unresolved. */
static int resolve_pronoun_antecedent(Evidence *e, const Clause *cs, int nc,
                                      int pron_occ, int pred_occ, Solution *answer,
                                      DiscourseAlt *alts, int *nalts){
    const Firmware *fw=e->st->fw;
    *nalts = 0;
    size_t width=(size_t)fw->nagreement/2;
    if (!width) return -1;
    int src_clause = -1;
    for (int k = 0; k < nc; k++) {
        if (cs[k].predicate == pred_occ) { src_clause = k; break; }
    }
    if (src_clause <= 0) return -1;

    /* Collect candidate nominal / proper-name participants from prior clauses (most recent first). */
    DiscourseAlt *cands=alts;
    lp_idmap *unique=lp_idmap_new();
    int ncand = 0;
    for (int k = src_clause - 1; k >= 0; k--) {
        const Clause *c = &cs[k];
        if (c->predicate<0) continue;
        int first_nom = 1;
        for (int w = 0; w < c->n; w++) {
            int o = c->word[w];
            if (o == c->predicate || o == pron_occ) continue;
            if (tag(e, o, LP_UPOS_SLOT_PRON) || tag(e, o, LP_UPOS_SLOT_ADP) ||
                tag(e, o, LP_UPOS_SLOT_CCONJ) || tag(e, o, LP_UPOS_SLOT_SCONJ) ||
                tag(e, o, LP_UPOS_SLOT_PUNCT) || tag(e, o, LP_UPOS_SLOT_VERB))
                continue;
            if (!(possible(e, o, LP_UPOS_SLOT_PROPN) || possible(e, o, LP_UPOS_SLOT_NOUN)))
                continue;
            size_t prev=lp_idmap_count(unique);
            if (lp_idmap_put(unique,&e->words[o].id,NULL)==prev)
                cands[ncand++] = (DiscourseAlt){ .occ = o, .clause_idx = k, .is_subject = (w == 0 && first_nom) ? 1 : 0 };
            first_nom = 0;
        }
    }
    lp_idmap_free(unique);
    if (!ncand || !room(e)) return -1;

    /* Compare sets of positive, scoped values for each firmware attribute.
     * A missing observation cannot rule out a competitor. A unique survivor
     * still needs at least one shared feature to establish agreement. */
    size_t count=(1+(size_t)ncand)*width;
    lp_id *tests=lp_alloc(count*sizeof *tests);
    uint8_t *ok=lp_zalloc(count);
    for (size_t j=0;j<width;j++) {
        lp_id feature=pair_id(fw->agreement_ids[2*j],fw->agreement_ids[2*j+1]);
        tests[j]=pair_id(e->words[pron_occ].id,feature);
        for (size_t i=0;i<(size_t)ncand;i++)
            tests[(1+i)*width+j]=pair_id(e->words[cands[i].occ].id,feature);
    }
    for (size_t start=0;start<count && room(e);) {
        size_t len=count-start;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        probe(e,tests+start,(int)len,ok+start);
        start+=len;
    }
    int best_occ=-1;
    size_t match=0;
    for (size_t i=0;i<(size_t)ncand;i++) {
        size_t base=(1+i)*width;
        int conflict=0;
        for (size_t j=0;j<width && !conflict;j++) if (ok[j]) {
            int known=0, overlap=0;
            for (size_t k=0;k<width;k++) if (ok[base+k] && eq(fw->agreement_ids[2*j],fw->agreement_ids[2*k])) {
                known=1;
                overlap|=ok[k];
            }
            conflict=known && !overlap;
        }
        if (!conflict) {
            if (!*nalts) match=base;
            alts[(*nalts)++]=cands[i];
        }
    }
    if (*nalts==1 && !e->exhausted) {
        *nalts=0;
        for (size_t k=0;k<width;k++) if (ok[k] && ok[match+k]) {
            rely_annotation(e,answer,tests[k]);
            rely_annotation(e,answer,tests[match+k]);
            best_occ=alts[0].occ;
        }
    }
    lp_free(tests); lp_free(ok);
    return best_occ;
}

FrameProjection lp_program_frames(State *st, FrameInput *history, int stored, FILE *r){
    FrameProjection out={ .ordinal=-1 };
    const Firmware *fw=st->fw;
    if (!fw->nframe || !st->pg || !st->rd || st->nocc<=0) return out;
    const lp_highway *hw=lp_highway_map(NULL);
    const lp_bank *upos=hw?lp_highway_bank(hw,"upos"):NULL;
    if (!upos || (st->witness_scoped && !st->nwitness_scope)) return out;
    Evidence e={.st=st,.schema=fw->id.frame,.hw=hw,.upos=upos};
    int valid=lp_program_frame_input(&e,history);
    FrameInput input=*history;
    if (valid<=0 || e.exhausted) {
        out.active=1;
        if (valid<0 || e.exhausted) st->work.truncated=1;
        out.reason=!valid ? "abstained: stored message failed identity verification" :
                   valid<0 ? "truncated: conversation occurrence index overflow" :
                   "truncated: historical evidence budget exhausted";
        return out;
    }
    int total=(int)input.words.n, base=input.current, n=0, start=1;
    int *offsets=lp_alloc(input.words.n*sizeof *offsets);
    uint8_t *is_boundary=lp_zalloc(input.words.n);
    for (int i=0;i<total;i++) {
        if (i && (e.words[i].message!=e.words[i-1].message ||
                  e.words[i].sentence!=e.words[i-1].sentence)) start=1;
        int boundary=0;
        for (int k=0;k<fw->nscope_stop;k++) if (eq(e.words[i].id,fw->id.scope_stop[k])) boundary=1;
        if (!boundary && (tag(&e,i,LP_UPOS_SLOT_SCONJ) || tag(&e,i,LP_UPOS_SLOT_PUNCT))) boundary=1;
        if (boundary) { is_boundary[i]=1; start=1; continue; }
        if (!e.words[i].composed) continue;
        if (start) offsets[n++]=i;
        start=0;
    }
    if (n<2 || offsets[n-1]<base) {
        lp_free(offsets); lp_free(is_boundary);
        return out;
    }
    /* Interrogative evidence belongs to an occurrence. Its position in the
     * clause is not a cross-linguistic invariant. */
    lp_id feature=pair_id(e.schema[FB_PRON_TYPE],e.schema[FB_INTERROGATIVE]);
    /* One focus test per current occurrence, three arc tests per word
     * and one voice test per nonempty clause. */
    lp_id *tests=lp_alloc(((size_t)st->nocc+3*input.words.n+(size_t)n)*sizeof *tests);
    int *candidates=lp_alloc(input.words.n*sizeof *candidates), nt=0, focus=-1;
    for (int i=offsets[n-1];i<total;i++) if (e.words[i].composed && !is_boundary[i]) {
        candidates[nt]=i;
        tests[nt++]=pair_id(e.words[i].id,feature);
    }
    Clause *cs=lp_zalloc((size_t)n*sizeof *cs);
    size_t *at=lp_alloc((size_t)n*sizeof *at), count=(size_t)nt;
    int *positions=lp_alloc(input.words.n*sizeof *positions);
    lp_id *dets=lp_alloc(input.words.n*sizeof *dets);
    for (int k=0;k<n;k++) {
        Clause *c=&cs[k];
        c->word=positions+offsets[k];
        c->det_claims=dets+offsets[k];
        c->predicate=-1;
        c->focus=-1;
        int end=k+1<n?offsets[k+1]:total;
        for (int i=offsets[k];i<end;i++) if (e.words[i].composed && !is_boundary[i]) c->word[c->n++]=i;
    }
    lp_pf_resolve_predicates(&e,cs,n);
    for (int k=0;k<n;k++) {
        at[k]=count;
        count+=lp_pf_clause_tests(&e,&cs[k],tests+count);
    }
    /* Deduplicate operands across all turns. Restore every occurrence
     * from its key after reading all transport windows. */
    lp_idmap *keys=lp_idmap_new();
    for (size_t i=0;i<count;i++) lp_idmap_put(keys,tests+i,NULL);
    size_t nk=lp_idmap_count(keys);
    uint8_t *positive=lp_alloc(nk);
    for (size_t k=0;k<nk;) {
        size_t len=nk-k;
        if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        probe(&e,lp_idmap_keys(keys)+k,(int)len,positive+k);
        k+=len;
    }
    uint8_t *seen=lp_alloc(count);
    for (size_t i=0;i<count;i++) seen[i]=positive[lp_idmap_find(keys,tests+i)];
    lp_free(positive); lp_idmap_free(keys);
    int many=0;
    for (int i=0;i<nt;i++) if (seen[i]) {
        if (focus>=0) many=1;
        else { focus=candidates[i]; e.focus_claim=tests[i]; }
    }
    if (st->trace_out) fprintf(st->trace_out,
        "FRAME %zu prior messages, %d prior occurrences, %d clauses, %zu distinct claims, focus=%d, predicate=%d\n",
        input.roots.n-1,base,n,nk,focus,cs[n-1].predicate);
    if (e.exhausted || focus<0 || (!many && cs[n-1].predicate<0)) {
        if (e.exhausted) {
            out.active=1;
            out.reason="truncated: question evidence budget exhausted";
        }
        goto cleanup;
    }
    lp_id test=e.focus_claim;
    out.active=1;
    out.reason="abstained: no attested construction binds the requested role";
    Frames patterns={0}, premises={0}, questions={0};
    Solution ans={.answer=-1};
    DiscourseAlt *disc_alts=NULL;
    int ndisc_alts=0;
    int parsed=0;
    if (many) {
        out.reason="abstained: multiple interrogative bindings remain open";
        goto done;
    }
    for (int k=0;k<n;k++) {
        Clause *c=&cs[k];
        c->focus=k==n-1 ? focus : -1;
        if (!lp_pf_analyze(&e,c,k==n-1,tests+at[k],seen+at[k])) c->predicate=-1;
    }
    lp_pf_bind_passives(&e,cs,n);
    if (cs[n-1].predicate<0) {
        out.reason="abstained: clause lacks a supported predicate or polarity analysis";
        goto done;
    }
    for (int k=0;k<n;k++) {
        Clause *c=&cs[k];
        if (c->predicate<0) continue;
        int verb=c->predicate;
        if (!missing(e.words[verb].role_claim)) {
            Strand role={.id=e.words[verb].role_claim,.confidence=e.words[verb].confidence,.policy_weight=1};
            lp_push(&e.annotations,role);
        }
        parsed++;
    }
    if (parsed<2) {
        out.reason="abstained: clause lacks a supported predicate or polarity analysis";
        goto done;
    }
    lp_pf_index_examples(&e,cs,n);
    if (!e.senses.n) out.reason="abstained: no permitted sense links for the identified predicates";
    else if (!e.slots.n) out.reason="abstained: no permitted role inventory for the identified senses";
    lp_pf_crosswalks(&e);
    lp_pf_templates(&e,&patterns);
    lp_pf_case_markers(&e,&patterns,cs,n);
    for (int k=0;k<n;k++) {
        if (cs[k].predicate<0) continue;
        Frames *dest=k==n-1?&questions:&premises;
        for (size_t j=0;j<patterns.n;j++) {
            Frame f;
            if (lp_pf_bind_frame(&e,&cs[k],&patterns.v[j],&f)) lp_push(dest,f);
        }
    }
    for (size_t p=0;p<premises.n;p++)
        for (size_t q=0;q<questions.n;q++) unify(&e,&premises.v[p],&questions.v[q],focus,cs,n,&ans);
    if (ans.ambiguous) out.reason="abstained: conflicting participant bindings";
    else {
        if (ans.answer>=0 && tag(&e,ans.answer,LP_UPOS_SLOT_PRON)) {
            disc_alts=lp_alloc(input.words.n*sizeof *disc_alts);
            int resolved = resolve_pronoun_antecedent(&e, cs, n, ans.answer, ans.premise.verb, &ans, disc_alts, &ndisc_alts);
            if (resolved >= 0 && !ndisc_alts) ans.answer = resolved;
            else {
                out.reason=ndisc_alts ? "abstained: competing pronoun antecedents" : "abstained: pronoun has no verified antecedent";
                ans.answer = -1;
            }
        }
        if (ans.answer>=0 && lp_program_is_realizable_id(st,hw,&e.words[ans.answer].id)) {
            out.ordinal=ans.answer;
            out.proposal=(Prop){ .id=e.words[ans.answer].id, .kind=P_BOUND, .occ=ans.answer<base ? -1 : ans.answer-base,
                                  .shape=INFINITY, .conf=ans.weakest, .force=ans.strength };
            for (int k=0;k<n;k++) {
                if (cs[k].predicate!=ans.premise.verb && cs[k].predicate!=ans.query.verb) continue;
                int end=k+1<n?offsets[k+1]:total;
                for (int i=offsets[k];i<end;i++) if (i>=base && e.words[i].composed) bit_set(st->pool, &out.proposal.by[CH_STRAND],i-base);
            }
            out.proposal.grounds=lp_owed(st,&out.proposal.by[CH_STRAND],&st->open);
            out.reason=NULL;
        }
    }
done:
    if (e.saturated) {
        st->work.truncated=1;
        out.ordinal=-1;
        out.reason="truncated: saturated frame lookup leaves competing bindings unresolved";
    }
    if (e.exhausted || envelope_hit(st)) {
        out.ordinal=-1;
        out.reason="truncated: frame evidence budget exhausted";
    }
    if (out.ordinal>=0 && out.ordinal<base && stored) out.prior_stored=1;
    else if (out.ordinal>=0 && out.ordinal<base) {
        const FrameWord *w=e.words+out.ordinal;
        out.prior_answer=malloc(w->len+1);
        if (out.prior_answer) {
            memcpy(out.prior_answer,w->bytes,w->len);
            out.prior_answer[w->len]=0;
            out.prior_length=w->len;
        } else {
            out.ordinal=-1;
            out.reason="error: prior answer allocation failed";
        }
    }
    if (r) {
        fprintf(r,"{\"event\":\"binding\",\"focus\":%d,\"clauses\":%d,\"parsed\":%d,"
                "\"senses\":%zu,\"slots\":%zu,\"links\":%zu,\"predicates\":%zu,"
                "\"templates\":%zu,\"premises\":%zu,\"questions\":%zu,\"saturated\":%s",
                focus,n,parsed,e.senses.n,e.slots.n,e.links.n,e.predicates.n,patterns.n,
                premises.n,questions.n,e.saturated?"true":"false");
        fprintf(r,",\"history_messages\":%zu,\"current_offset\":%d",input.roots.n-1,base);
        write_id(r,"program_id",st->program_id);
        write_id(r,"focus_claim",test);
        write_id(r,"alias_relation",e.schema[FB_ALIAS]);
        fprintf(r,",\"class_pairs\":%zu,\"mapping_edges\":%zu,\"role_paths\":%zu",e.pairs.n,e.mappings.n,e.roles.n);
        fputs(",\"analyses\":[",r);
        for (int a=0;a<n;a++) {
            Clause *c=&cs[a];
            fprintf(r,"%s{\"predicate_index\":%d,\"words\":[",a?",":"",c->predicate);
            for (int j=0;j<c->n;j++) fprintf(r,"%s%d",j?",":"",c->word[j]);
            fputc(']',r);
            fputs(",\"determiner_claims\":[",r);
            for(int i=0;i<c->ndet;i++){
                char id[33]; lp_id_hex(&c->det_claims[i],id);
                fprintf(r,"%s\"%s\"",i?",":"",id);
            }
            fputc(']',r);
            if (!missing(c->aux_claim)) write_id(r,"aux_claim",c->aux_claim);
            if (!missing(c->voice_claim)) write_id(r,"voice_claim",c->voice_claim);
            if (!missing(c->case_claim)) write_id(r,"case_claim",c->case_claim);
            if (!missing(c->agent_claim)) write_id(r,"agent_claim",c->agent_claim);
            fputc('}',r);
        }
        fputs("],\"alternatives\":[",r);
        size_t shown=0;
        for (size_t t=0;t<premises.n+questions.n;t++) {
            const Frame *f=t<premises.n?&premises.v[t]:&questions.v[t-premises.n];
            fprintf(r,"%s{\"verb\":%d",shown++?",":"",f->verb);
            write_id(r,"sense",f->sense);
            write_id(r,"example",f->example);
            fputs(",\"slots\":[",r);
            for (int j=0;j<f->n;j++) {
                char id[33]; lp_id_hex(&f->args[j].arg->rel,id);
                fprintf(r,"%s\"%s\"",j?",":"",id);
            }
            fputs("]}",r);
        }
        fputs("],\"aliases\":[",r);
        shown=0;
        for (size_t t=0;t<e.links.n;t++) {
            const Strand *a=&e.links.v[t];
            if (!eq(a->rel,e.schema[FB_ALIAS])) continue;
            fprintf(r,"%s{\"index\":%zu",shown++?",":"",t);
            if (!missing(a->rel)) write_id(r,"relation",a->rel);
            write_id(r,"claim",a->id); write_id(r,"slot",a->a); write_id(r,"label",a->b);
            fputc('}',r);
        }
        fputc(']',r);
        if (ndisc_alts > 0) {
            fputs(",\"discourse_alternatives\":[",r);
            for (int da = 0; da < ndisc_alts; da++) {
                fprintf(r,"%s{\"index\":%d,\"clause\":%d,\"subject\":%s", da ? "," : "",
                        disc_alts[da].occ, disc_alts[da].clause_idx, disc_alts[da].is_subject ? "true" : "false");
                write_id(r,"id",e.words[disc_alts[da].occ].id);
                fputc('}',r);
            }
            fputc(']',r);
        }
        if (out.ordinal>=0) {
            fprintf(r,",\"answer_index\":%d",out.ordinal);
            size_t message=e.words[out.ordinal].message;
            fprintf(r,",\"answer_message_index\":%zu",message);
            write_id(r,"answer_message_id",input.roots.v[message]);
            write_id(r,"answer",out.proposal.id);
            fprintf(r,",\"strength\":%.17g,\"minimum_standing\":%.17g,\"strands\":[",ans.strength,ans.weakest);
            for (size_t i=0;i<ans.evidence.n;i++) {
                const Strand *x=ans.evidence.v+i;
                fprintf(r,"%s{\"standing\":%.17g,\"policy_weight\":%.17g,\"weight\":%.17g",i?",":"",
                        x->confidence,x->policy_weight,lp_cond_series(x->confidence,x->policy_weight));
                write_id(r,"claim",x->id);
                fputc('}',r);
            }
            fputc(']',r);
            write_frame(r,&e,"premise",&ans.premise);
            write_frame(r,&e,"query",&ans.query);
            fputs(",\"mapping_claims\":[",r);
            for (int i=0;i<ans.nsupport;i++) {
                char h[33]; lp_id_hex(&ans.support[i],h);
                fprintf(r,"%s\"%s\"",i?",":"",h);
            }
            fputc(']',r);
        } else if (out.reason) { fputs(",\"reason\":",r); lp_fput_json(r,out.reason); }
        fputs("}\n",r);
    }
    lp_vec_free(&ans.evidence);
    lp_free(disc_alts);
    lp_vec_free(&e.mappings); lp_vec_free(&e.pairs); lp_vec_free(&e.roles);
    lp_vec_free(&patterns); lp_vec_free(&premises); lp_vec_free(&questions);
    lp_vec_free(&e.lemmas); lp_vec_free(&e.senses); lp_vec_free(&e.slots);
    lp_vec_free(&e.links); lp_vec_free(&e.predicates);
    lp_vec_free(&e.bridges);
cleanup:
    lp_free(positions); lp_free(dets); lp_free(at); lp_free(cs);
    lp_free(candidates); lp_free(seen); lp_free(tests); lp_free(offsets); lp_free(is_boundary);
    lp_vec_free(&e.annotations);
    return out;
}
