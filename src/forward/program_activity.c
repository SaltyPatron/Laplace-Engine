/* A definition can nominate a concept. Test its class and the relation
 * requested of that class independently before projecting a surface.
 * The result is a defeasible inference, never new corpus testimony. */
#include "program_evidence.h"

enum { FORM, SUPER, MEMBER, ACTION };
typedef struct { const Strand *entry, *form; lp_id concept, language; } Sense;
typedef lp_vec(Sense) Senses;
typedef struct {
    const Strand *edge, *form;
    lp_id verb, object, predicate_form, example_form, membership, example_membership;
    double alignment;
} Activity;
typedef lp_vec(Activity) Activities;
typedef struct { const Sense *object; const Strand *parent; lp_id sense, entry, word; double confidence; } Category;
typedef lp_vec(Category) Categories;

static double strength(const Strand *s){
    return s ? lp_cond_series(s->confidence,s->policy_weight) : 1.0;
}
static int permitted_action(const Firmware *fw, lp_id rel){
    for (int i=ACTION; i<fw->nactivity; i++) if (eq(fw->id.activity[i],rel)) return 1;
    return 0;
}
static int negative(const State *st, lp_id word){
    for (int i=0; i<st->fw->nnegate; i++) if (eq(st->fw->id.negate[i],word)) return 1;
    return 0;
}
/* A nominal projection constrains the answer's subtype edge independently
 * of the arguments of the verb. Planning checks structural possibility.
 * Admission additionally requires the occurrence's lexical witness. */
static int operands(const Evidence *e, Bits anchors, ActivityProof *p){
    State *st=e->st;
    p->subject=p->predicate=p->object=-1;
    p->classifier=p->marker=-1;
    for (int i=0; i<st->nocc; i++){
        if (!st->composed[i]) continue;
        if (st->polarity[i]<0 || negative(st,st->occ[i]) || st->sentence[i]!=st->sentence[0]) return 0;
        if (tag(e,i,LP_UPOS_SLOT_VERB)) {
            if (p->predicate>=0 || missing(st->role_claim[i])) return 0;
            p->predicate=i;
        } else if (bit_test(&anchors, i)) {
            if (p->predicate<0) {
                if (p->classifier>=0) return 0;
                p->classifier=p->subject;
                p->subject=i;
            } else {
                if (p->object>=0) return 0;
                p->object=i;
            }
        }
    }
    if (p->subject<0 || p->predicate<=p->subject || p->object<=p->predicate) return 0;
    for (int i=p->subject+1;i<p->object;i++)
        if (st->composed[i] && i!=p->predicate) return 0;
    if (p->classifier>=0) {
        if (!st->fw->nsubclass_reading) return 0;
        for (int i=p->classifier+1;i<p->subject;i++) {
            if (!st->composed[i]) continue;
            if (p->marker>=0 || missing(st->role_claim[i]) || !tag(e,i,LP_UPOS_SLOT_ADP)) return 0;
            for (int j=0;j<st->fw->nsubclass_link;j++)
                if (eq(st->occ[i],st->fw->subclass_link_id[j])) p->marker=i;
            if (p->marker<0) return 0;
            p->marker_role=st->role_claim[i];
        }
        if (p->marker<0) return 0;
    }
    return 1;
}
/* Require exactly the lexical edge in the subject's language. A lateral
 * reach into the same concept cannot cover another word in the prompt. */
static double bind_classifier(const State *st,const Field *fd,ActivityProof *p,lp_id language){
    if (p->classifier<0) return 1.0;
    const int i=p->classifier;
    double confidence=0;
    for (int j=0;j<st->fw->nsubclass_reading;j++){
        lp_id concept=st->fw->subclass_reading_id[j];
        const Cell *op=cell_find(fd,&concept);
        if (!op || !op->inlang || op->activity_origin || !(op->lexical_conf>confidence) ||
            !bit_test(&op->lexical_support,i)) continue;
        lp_id parts[3]={st->occ[i]};
        parts[st->lexical.lang]=language;
        parts[st->lexical.concept]=concept;
        lp_id sense; lp_id_compose(parts,3,&sense);
        if (!eq(sense,op->origin_sense) ||
            !eq(op->origin_claim,triple_id(st->occ[i],st->lexical.sense,sense))) continue;
        p->classifier_entry=op->origin_claim;
        p->classifier_sense=sense;
        p->classifier_concept=concept;
        confidence=op->lexical_conf;
    }
    return confidence>0 ? lp_cond_series(confidence,st->role_confidence[p->marker]) : 0;
}
/* Salience orders work. An attested predicate between operands in the
 * same sentence remains owed even if its posting frequency is high.
 * No mask union or unconfirmed role is sufficient to require a verb. */
void lp_program_predicate_obligations(State *st,const lp_highway *hw){
    st->predicate_obligations=(Bits){0};
    if (!st->fw->nactivity || !hw) return;
    Evidence e={.st=st,.hw=hw,.upos=lp_highway_bank(hw,"upos")};
    if (!e.upos || !e.upos->list) return;
    int left=-1;
    Bits between={0};
    for (int i=0;i<st->nocc;i++) {
        if (!st->composed[i] || !bit_test(&st->open,i)) continue;
        if (left>=0 && st->sentence[left]!=st->sentence[i]) {
            left=-1;
            between=(Bits){0};
        }
        if (!missing(st->role_claim[i]) && tag(&e,i,LP_UPOS_SLOT_VERB)) {
            if (left>=0) bit_set(st->pool,&between,i);
        } else if (lp_is_anchor_occ(st,i,0.0)) {
            bit_union(st->pool,&st->predicate_obligations,&between);
            between=(Bits){0};
            left=i;
        }
    }
}

int lp_program_activity_possible(State *st,const lp_highway *hw,Bits anchors){
    if (!st->fw->nactivity || !hw) return 0;
    Evidence e={.st=st,.hw=hw,.upos=lp_highway_bank(hw,"upos")};
    ActivityProof proof={0};
    return e.upos && e.upos->list && operands(&e,anchors,&proof);
}
static int describes(const State *st, const lp_idmap *parts, lp_id id, lp_id subject, lp_id object){
    const Run *r=lp_idmap_lookup((lp_idmap *)parts,&id);
    if (!r) return 0;
    int a=0,b=0;
    for (int i=0;i<r->n;i++){
        if (negative(st,r->id[i])) return 0;
        a |= eq(r->id[i],subject);
        b |= eq(r->id[i],object);
    }
    return a && b;
}
static void unpack(Evidence *e, lp_idmap *parts){
    State *st=e->st;
    int n=(int)lp_idmap_count(parts), nh=0;
    if (!n || !room(e)) return;
    Hold *h=paths_of(st->pg,lp_idmap_keys(parts),n,&nh);
    st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)nh;
    for (int i=0;i<nh;i++){
        Run *r=lp_idmap_lookup(parts,&h[i].entity);
        if (!r || r->id) continue;
        Run v=run_of(h[i].path,(size_t)h[i].path_len);
        lp_id id;
        if (v.n>1) lp_id_compose(v.id,(size_t)v.n,&id);
        if (v.n>1 && eq(id,h[i].entity)) *r=v;
        else free(v.id);
    }
    holds_free(h,nh);
}
static void add_part(lp_idmap *parts,lp_id id){
    bool fresh;
    size_t k=lp_idmap_put(parts,&id,&fresh);
    if (fresh) *(Run *)lp_idmap_at(parts,k)=(Run){0};
}
/* Only inspect paths reached through authorized edges. A tuple that
 * merely contains the same word does not attest a lexical sense. */
static void readings(Evidence *e, const ActivityProof *p, lp_idmap *parts,
                     Senses *subjects, Senses *objects, Activities *events){
    State *st=e->st;
    const Firmware *fw=st->fw;
    const lp_id form=fw->id.activity[FORM];
    for (size_t k=0;k<e->links.n;k++){
        const Strand *s=&e->links.v[k];
        int sub=lp_program_form_match(st,p->subject,&s->a);
        int obj=lp_program_form_match(st,p->object,&s->a);
        if (!sub && !obj) continue;
        const Run *r=lp_idmap_lookup(parts,&s->b);
        if (!r || !r->id) continue;
        if (eq(s->rel,st->lexical.sense) && r->n==st->lexical.np && eq(r->id[0],s->a)){
            lp_id lang=r->id[st->lexical.lang];
            int inlang=0;
            for (int l=0;l<st->nlang;l++) inlang |= eq(lang,st->lang[l]);
            if (!inlang) continue;
            for (int i=0;i<2;i++){
                if (!(i?obj:sub)) continue;
                lp_id word=st->occ[i?p->object:p->subject];
                const Strand *f=eq(word,s->a)?NULL:edge(&e->links,word,form,s->a);
                if (!f && !eq(word,s->a)) continue;
                Sense sense={s,f,r->id[st->lexical.concept],lang};
                lp_push(i?objects:subjects,sense);
            }
        } else if (sub && permitted_action(fw,s->rel)){
            lp_id verb={{0}},object={{0}};
            int n=0;
            for (int i=0;i<r->n;i++){
                if (negative(st,r->id[i])) { n=-1; break; }
                if (!lp_is_uax29_word_atom_id(&r->id[i])) continue;
                if (n++==0) verb=r->id[i]; else object=r->id[i];
            }
            if (n!=2) continue;
            Activity act={.edge=s,.verb=verb,.object=object};
            lp_push(events,act);
        }
    }
}
/* Compare the two predicates via a directed, witnessed membership
 * intersection. Retain the two form edges separately from membership. */
static double align(const Evidence *e, const Activity *a, ActivityProof *proof){
    const lp_id pred=e->st->occ[proof->predicate], form=e->st->fw->id.activity[FORM];
    double best=0;
    for (size_t i=0;i<e->mappings.n;i++){
        const Strand *q=&e->mappings.v[i];
        const Strand *qf=eq(q->b,pred)?NULL:edge(&e->lemmas,pred,form,q->b);
        if (!qf && !eq(q->b,pred)) continue;
        for (size_t j=0;j<e->mappings.n;j++){
            const Strand *v=&e->mappings.v[j];
            if (!eq(q->a,v->a)) continue;
            const Strand *vf=eq(v->b,a->verb)?NULL:edge(&e->lemmas,a->verb,form,v->b);
            if (!vf && !eq(v->b,a->verb)) continue;
            double c=strength(q)*strength(qf)*strength(vf);
            if (!eq(q->id,v->id)) c*=strength(v);
            if (c<best || (c==best && memcmp(q->id.b,proof->membership.b,16)>=0)) continue;
            best=c;
            proof->predicate_form=qf?qf->id:(lp_id){{0}};
            proof->example_form=vf?vf->id:(lp_id){{0}};
            proof->membership=q->id;
            proof->example_membership=v->id;
        }
    }
    return best;
}

static void categories(Evidence *e, const Activities *events, const Senses *objects, Categories *out){
    State *st=e->st;
    lp_idmap *keys=lp_idmap_new();
    for (size_t i=0;i<objects->n;i++) lp_idmap_put(keys,&objects->v[i].concept,NULL);
    collect(e,keys,&st->fw->id.activity[SUPER],&e->pairs);
    lp_idmap_free(keys);
    /* Only a witnessed lexicalization can complete a category proof.
     * Ask for those strands once per distinct event object, then intersect
     * the exact sense identity with each authorized class and language.
     * No speculative Cartesian product is sent to the standings reader. */
    lp_idmap *words=lp_idmap_new();
    for (size_t k=0;k<events->n;k++) lp_idmap_put(words,&events->v[k].object,NULL);
    Strands labels={0};
    collect(e,words,&st->lexical.sense,&labels);
    lp_idmap *by_claim=lp_idmap_sized(sizeof(double));
    for (size_t k=0;k<labels.n;k++) {
        const Strand *label=labels.v+k;
        if (lp_idmap_find(words,&label->a)<0) continue;
        *(double *)lp_idmap_get(by_claim,&label->id,NULL)=label->confidence;
    }
    for (size_t i=0;i<objects->n && labels.n;i++){
        const Sense *s=&objects->v[i];
        for (size_t j=0;j<e->pairs.n;j++){
            const Strand *t=&e->pairs.v[j];
            if (!eq(t->a,s->concept)) continue;
            for (size_t k=0;k<lp_idmap_count(words);k++){
                lp_id word=*lp_idmap_key(words,k), v[3]={word};
                v[st->lexical.lang]=s->language;
                v[st->lexical.concept]=t->b;
                lp_id sense; lp_id_compose(v,3,&sense);
                lp_id id=triple_id(word,st->lexical.sense,sense);
                const double *confidence=lp_idmap_lookup(by_claim,&id);
                if (!confidence) continue;
                Category c={s,t,sense,id,word,*confidence};
                lp_push(out,c);
            }
        }
    }
    lp_idmap_free(by_claim); lp_idmap_free(words); lp_vec_free(&labels);
}
/* A depth contract concerns a serial chain, not the number of parallel
 * joins. Count optional form edges only when a proof actually used them.
 * Subject and object arms each have two class/sense edges plus the
 * terminal lexicalization. Identical membership edges are crossed once. */
static uint32_t proof_depth(const ActivityProof *path){
    uint32_t subject=3u+!missing(path->subject_form);
    uint32_t object=3u+!missing(path->object_form);
    uint32_t predicate=1u+!eq(path->membership,path->example_membership)
                         +!missing(path->predicate_form)+!missing(path->example_form);
    uint32_t nouns=subject>object?subject:object;
    return nouns>predicate?nouns:predicate;
}
static void offer(State *st, Cell *x, const Description *d, const ActivityProof *path, double c, Bits anchors){
    c=lp_cond_series(c,d->confidence);
    if (!(c>0) || x->lexical_conf>c || (x->lexical_conf==c &&
        memcmp(x->origin_claim.b,d->definition.b,sizeof(lp_id))<=0)) return;
    uint32_t depth=proof_depth(path);
    if (!require_depth(st,depth)) return;
    if (depth>st->work.hops) st->work.hops=depth;
    ActivityProof *saved=malloc(sizeof *saved);
    *saved=*path;
    saved->definition=d->definition;
    saved->description=d->description;
    lp_push(&st->activities,saved);
    x->activity_origin=saved;
    x->taxon_origin=0;
    x->origin_claim=d->definition;
    x->origin_sense=d->description;
    x->lexical_conf=c;
    x->lexical_support=anchors;
    bit_set(st->pool, &x->lexical_support,path->predicate);
}
void lp_program_activities(State *st, Field *fd, const lp_highway *hw, Bits anchors,
                           const Description *desc, size_t ndesc){
    const Firmware *fw=st->fw;
    const lp_id *schema=fw->id.activity;
    const lp_bank *upos=hw?lp_highway_bank(hw,"upos"):NULL;
    Evidence e={.st=st,.hw=hw,.upos=upos};
    ActivityProof p={0};
    /* These are fixed joins of attested operands, not a request for
     * recursive navigation. Charge the actual indexed reads in room(). */
    if (!upos || !upos->list || !st->nlang || st->lexical.np!=3 ||
        st->lexical.lang<1 || st->lexical.lang>2 || st->lexical.concept<1 || st->lexical.concept>2 ||
        !operands(&e,anchors,&p) || !allowed(&e,st->lexical.sense)) return;
    for (int i=0;i<ACTION;i++) if (!allowed(&e,schema[i])) return;
    lp_idmap *keys=lp_idmap_new(), *parts=lp_idmap_sized(sizeof(Run));
    lp_idmap *verbs=lp_idmap_new();
    Senses subjects={0}, objects={0};
    Activities events={0};
    Categories cats={0};
    lp_idmap_put(keys,&st->occ[p.subject],NULL);
    lp_idmap_put(keys,&st->occ[p.object],NULL);
    if (st->forms) for (size_t i=0;i<lp_idmap_count(st->forms);i++){
        const lp_id *id=lp_idmap_key(st->forms,i);
        if (lp_program_form_match(st,p.subject,id) || lp_program_form_match(st,p.object,id))
            lp_idmap_put(keys,id,NULL);
    }
    for (size_t i=0;i<ndesc;i++){
        lp_idmap_put(keys,&desc[i].concept,NULL);
        add_part(parts,desc[i].description);
    }
    collect(&e,keys,NULL,&e.links);
    if (e.saturated || e.exhausted) goto done;
    for (size_t k=0;k<e.links.n;k++){
        const Strand *s=&e.links.v[k];
        if ((eq(s->rel,st->lexical.sense) || permitted_action(fw,s->rel)) &&
            lp_idmap_find(keys,&s->a)>=0) add_part(parts,s->b);
    }
    unpack(&e,parts);
    readings(&e,&p,parts,&subjects,&objects,&events);
    if (!subjects.n || !objects.n || !events.n) goto done;
    lp_idmap_put(verbs,&st->occ[p.predicate],NULL);
    for (size_t i=0;i<events.n;i++) lp_idmap_put(verbs,&events.v[i].verb,NULL);
    collect(&e,verbs,&schema[FORM],&e.lemmas);
    size_t nf=lp_idmap_count(verbs);
    for (size_t i=0;i<e.lemmas.n;i++) if ((size_t)lp_idmap_find(verbs,&e.lemmas.v[i].a)<nf)
        lp_idmap_put(verbs,&e.lemmas.v[i].b,NULL);
    collect(&e,verbs,&schema[MEMBER],&e.mappings);
    if (e.saturated || e.exhausted || !e.mappings.n) goto done;
    size_t used=0;
    for (size_t i=0;i<events.n;i++) {
        Activity *a=&events.v[i];
        a->alignment=align(&e,a,&p);
        if (!(a->alignment>0)) continue;
        a->predicate_form=p.predicate_form; a->example_form=p.example_form;
        a->membership=p.membership; a->example_membership=p.example_membership;
        events.v[used++]=*a;
    }
    events.n=used;
    if (!used) goto done;
    categories(&e,&events,&objects,&cats);
    if (e.saturated || e.exhausted) goto done;
    for (size_t i=0;i<events.n;i++){
        const Activity *a=&events.v[i];
        p.predicate_form=a->predicate_form; p.example_form=a->example_form;
        p.membership=a->membership; p.example_membership=a->example_membership;
        double vc=a->alignment*strength(a->edge)*st->role_confidence[p.predicate];
        p.activity=a->edge->id; p.phrase=a->edge->b;
        for (size_t k=0;k<cats.n;k++){
            const Category *c=&cats.v[k];
            if (!eq(c->word,a->object)) continue;
            const Sense *o=c->object;
            p.object_entry=o->entry->id; p.object_sense=o->entry->b;
            p.object_form=o->form?o->form->id:(lp_id){{0}};
            p.generalization=c->parent->id; p.category_entry=c->entry; p.category_sense=c->sense;
            double oc=vc*strength(o->form)*strength(o->entry)*strength(c->parent)*c->confidence;
            for (size_t j=0;j<subjects.n;j++){
                const Sense *s=&subjects.v[j];
                if (!eq(s->entry->a,a->edge->a) || !eq(s->language,o->language)) continue;
                double classifier=bind_classifier(st,fd,&p,s->language);
                if (!(classifier>0)) continue;
                p.subject_entry=s->entry->id; p.subject_sense=s->entry->b;
                p.subject_form=s->form?s->form->id:(lp_id){{0}};
                for (size_t z=0;z<ndesc;z++){
                    const Description *d=&desc[z];
                    const Strand *sub=edge(&e.links,d->concept,schema[SUPER],s->concept);
                    if (!sub || !describes(st,parts,d->description,s->entry->a,st->occ[p.object])) continue;
                    p.subtype=sub->id;
                    Cell *x=cell_find(fd,&d->concept);
                    if (x) offer(st,x,d,&p,oc*strength(s->form)*strength(s->entry)*strength(sub)*classifier,anchors);
                }
            }
        }
    }
done:
    if (st->trace_out)
        fprintf(st->trace_out,"ACTIVITY   %zu descriptions %zu/%zu senses %zu actions %zu categories %zu proofs saturated=%d\n",
            ndesc,subjects.n,objects.n,events.n,cats.n,st->activities.n,e.saturated);
    for (size_t i=0;i<lp_idmap_count(parts);i++) free(((Run *)lp_idmap_at(parts,i))->id);
    lp_idmap_free(parts); lp_idmap_free(keys); lp_idmap_free(verbs);
    lp_vec_free(&subjects); lp_vec_free(&objects); lp_vec_free(&events); lp_vec_free(&cats);
    lp_vec_free(&e.links); lp_vec_free(&e.lemmas); lp_vec_free(&e.mappings);
    lp_vec_free(&e.pairs); lp_vec_free(&e.annotations);
}
