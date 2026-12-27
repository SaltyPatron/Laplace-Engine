/* Forward multi-round LAYER propagation, CHAIN forks, and Laplacian Eigenmaps SPECTRAL field. */
#include "program_endpoints.h"
#include "laplace/geometry.h"
#include <unicode/uchar.h>

static int sentence_of_bits(const State *st, const Bits *b){
    int sent = -1;
    for (int i = 0; i < st->nocc; i++) {
        if (!bit_test(b, i)) continue;
        if (st->polarity[i] < 0) return -1;
        if (sent < 0) sent = (int)st->sentence[i];
        else if ((int)st->sentence[i] != sent) return -1;
    }
    return sent;
}

static Bits restrict_to_sentence(const State *st, const Bits *b, int sent){
    Bits out = {0};
    if (sent < 0) return out;
    for (int i = 0; i < st->nocc; i++) {
        if (bit_test(b, i) && st->polarity[i] >= 0 && (int)st->sentence[i] == sent)
            bit_set(st->pool, &out, i);
    }
    return out;
}

/* A firmware operator may itself be expressed by an attested sense.
 * Bind one independent reading in the subject's sentence. Navigation
 * support, the candidate's text and other senses of that word do not vote.
 * Repeated or competing operator occurrences in the same sentence cannot
 * be discharged by one vertex and refuse the gloss projection. */
static const Cell *gloss_operator(const State *st, const Field *fd, const Cell *origin, int *conflict){
    if (conflict) *conflict = 0;
    if (!fd || !st->fw->ngloss_reading || origin->activity_origin) return NULL;
    int sent = sentence_of_bits(st, &origin->lexical_support);
    if (sent < 0) return NULL;
    const Cell *best = NULL;
    Bits op_occs = {0};
    for (int j = 0; j < st->fw->ngloss_reading; j++) {
        const Cell *op = cell_find(fd, &st->fw->gloss_reading_id[j]);
        if (!op || op == origin || !op->inlang || op->activity_origin || !(op->lexical_conf > 0.0) ||
            lp_id_eq(&op->origin_claim, &(lp_id){{0}}) || lp_id_eq(&op->origin_sense, &(lp_id){{0}})) continue;
        Bits op_s = restrict_to_sentence(st, &op->lexical_support, sent);
        if (!bit_count_and(&op_s, &st->open) ||
            bit_count_and(&op_s, &origin->lexical_support)) continue;
        Bits all_s = restrict_to_sentence(st, &op->lexical_occs, sent);
        bit_intersect(st->pool, &all_s, &st->open);
        bit_clear(st->pool, &all_s, &origin->lexical_support);
        bit_union(st->pool, &op_occs, &all_s);
        if (!best || op->lexical_conf > best->lexical_conf ||
            (op->lexical_conf == best->lexical_conf &&
             memcmp(op->origin_claim.b, best->origin_claim.b, sizeof(lp_id)) < 0)) best = op;
    }
    if (best) {
        Bits bound = restrict_to_sentence(st, &best->lexical_support, sent);
        bit_clear(st->pool, &op_occs, &bound);
        if (bit_any(&op_occs)) {
            if (conflict) *conflict = 1;
            return NULL;
        }
    }
    return best;
}

/* A firmware translation operator binds an attested source concept, an
 * independent translate_reading concept, an optional explicit source language,
 * and an attested ISO 639 target language in the same sentence, then projects
 * across shared CILI highways. */
static int translate_source_valid(const State *st, const Cell *origin){
    if (!st || st->ntarget_lang <= 0 || !origin || origin->activity_origin ||
        !(origin->lexical_conf > 0.0) || !bit_count_and(&st->target_lang_support, &st->open))
        return 0;
    int tsent = sentence_of_bits(st, &st->target_lang_support);
    if (tsent < 0) return 0;
    Bits orig_s = restrict_to_sentence(st, &origin->lexical_support, tsent);
    if (!bit_count_and(&orig_s, &st->open) ||
        bit_count_and(&orig_s, &st->target_lang_support)) return 0;
    if (st->nsource_lang > 0) {
        if (bit_count_and(&orig_s, &st->source_lang_support)) return 0;
        if (st->rd && st->lexical.np >= 3 && st->lexical.lang >= 0 && st->lexical.lang < st->lexical.np &&
            !lp_id_eq(&origin->origin_sense, &(lp_id){{0}})) {
            lp_id olang = {{0}};
            int in_src = 0;
            if (reader_field(st->rd, &origin->origin_sense, (size_t)st->lexical.np, (size_t)st->lexical.lang, &olang)) {
                for (int y = 0; y < st->nsource_lang && !in_src; y++)
                    in_src = lp_id_eq(&olang, &st->source_lang[y]);
            }
            if (!in_src) return 0;
        }
    }
    return 1;
}

static const Cell *translate_operator(const State *st, const Field *fd, const Cell *origin){
    if (!fd || !translate_source_valid(st, origin)) return NULL;
    int tsent = sentence_of_bits(st, &st->target_lang_support);
    Bits orig_s = restrict_to_sentence(st, &origin->lexical_support, tsent);
    const Cell *best = NULL;
    for (int j = 0; j < st->fw->ntranslate_reading; j++) {
        const Cell *op = cell_find(fd, &st->fw->translate_reading_id[j]);
        if (!op || op == origin || !op->inlang || op->activity_origin || !(op->lexical_conf > 0.0) ||
            lp_id_eq(&op->origin_claim, &(lp_id){{0}}) || lp_id_eq(&op->origin_sense, &(lp_id){{0}})) continue;
        Bits op_s = restrict_to_sentence(st, &op->lexical_support, tsent);
        if (!bit_count_and(&op_s, &st->open) ||
            bit_count_and(&op_s, &orig_s) ||
            bit_count_and(&op_s, &st->target_lang_support) ||
            (st->nsource_lang > 0 && bit_count_and(&op_s, &st->source_lang_support))) continue;
        if (!best || op->lexical_conf > best->lexical_conf ||
            (op->lexical_conf == best->lexical_conf &&
             memcmp(op->origin_claim.b, best->origin_claim.b, sizeof(lp_id)) < 0)) best = op;
    }
    return best;
}

/* Only a firmware operator can add a second reading. During navigation
 * a language match can change, so count even currently inactive readings.
 * Activity origins are accounted for separately. */
int lp_program_lexical_coverage(const State *st,const Field *fd,Bits anchors){
    int best=0,extra=0,tr_best=0;
    Bits spec_union={0};
    int allow_spec=(st->fw->nspecialize_relation || st->fw->ngeneralize_relation);
    for (int i=0;i<fd->n;i++){
        const Cell *origin=fd->c+i;
        if (allow_spec && (origin->spec_conf>0.0 || origin->gen_conf>0.0)) {
            if (origin->spec_conf>0.0) bit_union(st->pool,&spec_union,&origin->spec_support);
            if (origin->gen_conf>0.0) bit_union(st->pool,&spec_union,&origin->gen_support);
        }
        if (!(origin->lexical_conf>0.0)) continue;
        int n=bit_count_and(&origin->lexical_support,&anchors);
        if (n>best) best=n;
        if (translate_source_valid(st, origin)) {
            const Cell *trop=translate_operator(st,fd,origin);
            int tsent = sentence_of_bits(st, &st->target_lang_support);
            Bits tsup = restrict_to_sentence(st, &origin->lexical_support, tsent);
            if (trop) {
                Bits op_s = restrict_to_sentence(st, &trop->lexical_support, tsent);
                bit_union(st->pool, &tsup, &op_s);
            }
            bit_union(st->pool, &tsup, &st->target_lang_support);
            if (st->nsource_lang > 0) bit_union(st->pool, &tsup, &st->source_lang_support);
            int tn = bit_count_and(&tsup, &anchors);
            if (tn > tr_best) tr_best = tn;
        }
    }
    for (int i=0;i<st->fw->ngloss_reading;i++){
        const Cell *op=cell_find(fd,&st->fw->gloss_reading_id[i]);
        if (!op || !(op->lexical_conf>0.0)) continue;
        int n=bit_count_and(&op->lexical_support,&anchors);
        if (n>extra) extra=n;
    }
    int direct=best>INT_MAX-extra ? INT_MAX : best+extra;
    int spec_n=allow_spec ? bit_count_and(&spec_union,&anchors) : 0;
    int res=spec_n>direct ? spec_n : direct;
    return tr_best>res ? tr_best : res;
}

/* Join the prompt's witnessed sense to an independently attested
 * definition or lexicalization. Keep the actual terminal and the
 * incoming sense edge even if navigation later prefers another path. */
static void project_evidence(const State *st, const Field *fd, Cell *value, const Cell *origin, lp_id claim,
                             lp_id target_sense, double standing){
    if (!origin || origin == value || !(origin->lexical_conf > 0.0)) return;
    double conf = lp_cond_series(origin->lexical_conf, standing);
    Bits support=origin->lexical_support;
    if (!bit_count_and(&support,&st->open)) return;
    int op_conflict = 0;
    const Cell *op = gloss_operator(st, fd, origin, &op_conflict);
    if (op_conflict) return;
    if (op) {
        bit_union(st->pool, &support, &op->lexical_support);
        conf = lp_cond_series(conf, op->lexical_conf);
    }
    int covered = bit_count_and(&support, &st->open);
    int prior = bit_count_and(&value->evidence_support, &st->open);
    if (!covered || !(conf > 0.0) || covered < prior) return;
    if (covered == prior && (value->evidence_predicate || conf < value->evidence_conf ||
        (conf == value->evidence_conf && memcmp(claim.b, value->evidence.b, sizeof(lp_id)) >= 0))) return;
    /* An activity identifies a class. Its description isn't an answer
     * to the question, only a witnessed name can be projected. */
    if (origin->activity_origin && lp_id_eq(&target_sense, &(lp_id){{0}})) return;
    value->activity_evidence = origin->activity_origin;
    value->binding_claim = (lp_id){{0}};
    value->lexical_source = origin->origin_claim;
    value->lexical_from = origin->origin_sense;
    value->lexical_to = target_sense;
    value->lexical_concept = origin->id;
    value->reading_claim=op ? op->origin_claim : (lp_id){{0}};
    value->reading_concept=op ? op->id : (lp_id){{0}};
    value->evidence = claim;
    value->evidence_support = support;
    value->evidence_conf = conf;
    value->evidence_predicate = 0;
    value->lateral_hop = 0;
    value->onward=ROUTE_OPEN;
    if (origin->inlang) value->inlang = 1;
    bit_union(st->pool, &value->direct_support, &support);
    bit_union(st->pool, &value->support, &support);
}

static void project_translate_evidence(const State *st, Cell *value, const Cell *origin, const Cell *op,
                                       lp_id claim, lp_id target_sense, double standing){
    if (!origin || origin == value || !(origin->lexical_conf > 0.0) || !(st->target_lang_conf > 0.0)) return;
    int tsent = sentence_of_bits(st, &st->target_lang_support);
    if (tsent < 0) return;
    double op_conf = op ? op->lexical_conf : 1.0;
    double conf = cbrt(lp_clamp01(origin->lexical_conf) * lp_clamp01(st->target_lang_conf) * lp_clamp01(standing));
    if (op) conf = lp_cond_series(conf, sqrt(lp_clamp01(op_conf)));
    Bits support = restrict_to_sentence(st, &origin->lexical_support, tsent);
    if (op) {
        Bits op_s = restrict_to_sentence(st, &op->lexical_support, tsent);
        bit_union(st->pool, &support, &op_s);
    }
    bit_union(st->pool, &support, &st->target_lang_support);
    if (st->nsource_lang > 0 && st->source_lang_conf > 0.0) {
        bit_union(st->pool, &support, &st->source_lang_support);
        conf = lp_cond_series(conf, sqrt(lp_clamp01(st->source_lang_conf)));
    }
    int covered = bit_count_and(&support, &st->open);
    int prior = bit_count_and(&value->evidence_support, &st->open);
    if (!covered || !(conf > 0.0) || covered < prior) return;
    if (covered == prior && (value->evidence_predicate || conf < value->evidence_conf ||
        (conf == value->evidence_conf && memcmp(claim.b, value->evidence.b, sizeof(lp_id)) >= 0))) return;
    value->activity_evidence = NULL;
    value->binding_claim = (lp_id){{0}};
    value->lexical_source = origin->origin_claim;
    value->lexical_from = origin->origin_sense;
    value->lexical_to = target_sense;
    value->lexical_concept = origin->id;
    value->reading_claim = op ? op->origin_claim : st->target_lang_claim;
    value->reading_concept = op ? op->id : (lp_id){{0}};
    value->evidence = claim;
    value->evidence_support = support;
    value->evidence_conf = conf;
    value->evidence_predicate = 0;
    value->lateral_hop = 0;
    value->onward = ROUTE_OPEN;
    value->inlang = 1;
    bit_union(st->pool, &value->direct_support, &support);
    bit_union(st->pool, &value->support, &support);
}

static _Thread_local Bits LAYER_ANCHORS;
static _Thread_local const State *LAYER_ST;

static double anchor_weight(const Bits *b){
    if (!LAYER_ST) return 0.0;
    double w = 0.0;
    for (int i = 0; i < LAYER_ST->nocc; i++) {
        if (((bit_word(b, i >> 6) & bit_word(&LAYER_ANCHORS, i >> 6)) >> (i & 63)) & 1) {
            double sn = (LAYER_ST->max_salience > 0.0) ? lp_clamp01(LAYER_ST->salience[i] / LAYER_ST->max_salience) : 1.0;
            double ir = (LAYER_ST->max_info_bits > 0.0 && LAYER_ST->info_bits[i] > 0.0)
                ? lp_clamp01(LAYER_ST->info_bits[i] / LAYER_ST->max_info_bits) : sn;
            w = lp_cond_parallel(w, lp_cond_series(LAYER_ST->role[i], lp_cond_parallel(sn, ir)));
        }
    }
    return w;
}

static int is_highway_concept_id(const lp_highway *hw, const State *st, const lp_id *id){
    if (!hw || !id) return 0;
    for (int y = 0; st && y < st->nlang; y++) if (lp_id_eq(id, &st->lang[y])) return 0;
    int32_t s = lp_highway_id_stratum(hw, id);
    if (s == LP_STRATUM_FRAME || s == LP_STRATUM_SYNSET) return 1;
    if (s == LP_STRATUM_INTERLINGUAL) {
        const lp_list *lang_list = lp_highway_list(hw, "language");
        if (lang_list && lp_highway_slot(hw, lang_list, id) >= 0) return 0;
        return 1;
    }
    return 0;
}

static int by_force_layer(const void *a, const void *b){
    const Cell *x = *(const Cell *const *)a, *y = *(const Cell *const *)b;
    int dax = x->lateral_hop ? 0 : bit_count_and(&x->direct_support, &LAYER_ANCHORS);
    int day = y->lateral_hop ? 0 : bit_count_and(&y->direct_support, &LAYER_ANCHORS);
    if (dax != day) return dax > day ? -1 : 1;
    int ax = bit_count_and(&x->support, &LAYER_ANCHORS) + bit_count_and(&x->neg_support, &LAYER_ANCHORS);
    int ay = bit_count_and(&y->support, &LAYER_ANCHORS) + bit_count_and(&y->neg_support, &LAYER_ANCHORS);
    if (ax != ay) return ax > ay ? -1 : 1;
    if (x->lateral_hop != y->lateral_hop) return x->lateral_hop < y->lateral_hop ? -1 : 1;
    int attx = (x->has_r || x->routes[R_CLAIM] > 0) ? 1 : 0;
    int atty = (y->has_r || y->routes[R_CLAIM] > 0) ? 1 : 0;
    if (attx != atty) return attx > atty ? -1 : 1;
    double wx = anchor_weight(&x->support) + anchor_weight(&x->neg_support);
    double wy = anchor_weight(&y->support) + anchor_weight(&y->neg_support);
    if (wx != wy) return wx > wy ? -1 : 1;
    if (x->force != y->force) return x->force > y->force ? -1 : 1;
    return memcmp(&x->id, &y->id, 16);
}

void lp_layer_sort_cells(const State *st, const Field *fd, const Cell **sorted){
    memset(&LAYER_ANCHORS, 0, sizeof LAYER_ANCHORS);
    double mean_r = lp_mean_composed_role(st);
    for (int i = 0; i < st->nocc; i++) {
        if (!st->composed[i] || !bit_test(&st->open, i)) continue;
        if (lp_is_anchor_occ(st, i, mean_r)) bit_set(st->pool, &LAYER_ANCHORS, i);
    }
    if (!bit_count_and(&LAYER_ANCHORS, &LAYER_ANCHORS)) {
        for (int i = 0; i < st->nocc; i++) {
            if (st->composed[i] && bit_test(&st->open, i))
                bit_set(st->pool, &LAYER_ANCHORS, i);
        }
    }
    LAYER_ST = st;
    for (int i = 0; i < fd->n; i++) sorted[i] = &fd->c[i];
    lp_sort(sorted, (size_t)fd->n, sizeof(const Cell *), by_force_layer);
}

typedef struct {
    const lp_id *subject, *claim;
    uint64_t offset, place;
    int contains_subject;
} RecordPlace;
static bool record_span(void *ctx,const lp_ewkb_span *span){
    RecordPlace *r=ctx;
    for (size_t i=0;i<span->count;i++) {
        double v[4]; lp_id id;
        lp_ewkb_vertex(span,i,v);
        lp_xyz_to_id(v,&id);
        r->contains_subject|=lp_id_eq(&id,r->subject);
        if (!r->place && lp_id_eq(&id,r->claim)) r->place=r->offset+1;
        r->offset+=lp_m_run(v[3]);
    }
    return true;
}
uint64_t lp_program_record_place(const Hold *h,const lp_id *subject,const lp_id *claim){
    RecordPlace r={.subject=subject,.claim=claim};
    return lp_ewkb_visit(h->path,(size_t)h->path_len,record_span,&r,NULL) && r.contains_subject ? r.place : 0;
}

/* A non-prompt source can supply tuple evidence only through an interior
 * prompt occurrence (note_run_evidence). Index both ends while the initial
 * claim postings are still alive. Claim saturation invalidates the index,
 * observation saturation does not. Never use a prefix as a negative. */
lp_idmap *lp_layer_predicate_ends(State *st,const lp_idmap *keys,const int *hub,
                                  const Hold *rows,int n){
    if (!st->occurrence_keys || !st->witness_positions || !keys || !hub) return NULL;
    for (size_t i=0;i<lp_idmap_count(st->occurrence_keys);i++){
        const Bits *positions=lp_idmap_at(st->occurrence_keys,i);
        int active=0;
        for (int w=0;w<position_words(st) && !active;w++)
            for (uint64_t live=bit_word(positions,w);live;live&=live-1)
                if (st->role[w*64+__builtin_ctzll(live)]>0.0) { active=1; break; }
        if (!active) continue;
        int64_t k=lp_idmap_find(keys,lp_idmap_key(st->occurrence_keys,i));
        if (k<0 || hub[2*k]==1) return NULL;
    }
    lp_idmap *ends=lp_idmap_sized(sizeof(size_t)),*seen=lp_idmap_new();
    for (int i=0;i<n;i++){
        if (!rows[i].claim || !rows[i].stood) continue;
        lp_path path=endpoint_path(rows+i);
        if (!path.n || !lp_match_predicate_runs(st,tuple_packed(path),NULL,NULL,NULL)) continue;
        bool fresh;
        lp_idmap_put(seen,&rows[i].entity,&fresh);
        if (!fresh) continue;
        lp_id pair[]={lp_path_id(path,0),lp_path_id(path,path.n-1)};
        if (lp_id_eq(pair,pair+1)) continue;
        for (int side=0;side<2;side++) {
            size_t *head=lp_idmap_get(ends,pair+side,&fresh);
            lp_push(&st->predicate_hits,((PredicateHit){rows+i,fresh?0:*head}));
            *head=st->predicate_hits.n;
        }
    }
    lp_idmap_free(seen);
    return ends;
}

/* EXPAND builds testimony. WALK and SCAN still navigate the full indexed
 * graph, including unexpanded sources. Do not mark their adjacency read.
 * A projected definition, a class activity, a typed lexicalization, a selective
 * highway/taxonomic concept, and a labeled catalog origin each have an
 * independent route to evidence without a pre-indexed predicate hit. */
enum { ALL_ENDPOINTS, PREDICATE_ENDPOINTS, DESCRIPTION_ENDPOINTS, GEN_ENDPOINTS, CONDITIONED_ENDPOINTS, GLOSS_ENDPOINTS };
static int operand_read(const State *st, const lp_highway *hw, const Cell *x, int round){
    if (x->lateral_hop &&
        (st->fw->nspecialize_relation || st->fw->ngeneralize_relation) &&
        bit_count_and(&LAYER_ANCHORS,&LAYER_ANCHORS)>=2) {
        if (x->spec_conf > 0.0 && hw && is_highway_concept_id(hw, st, &x->id) &&
            (st->lexical.has_gloss || st->fw->ngloss_predicate > 0))
            return GLOSS_ENDPOINTS;
        if (x->gen_conf > 0.0) return GEN_ENDPOINTS;
    }
    if (x->label_origin > 0) return CONDITIONED_ENDPOINTS;
    if (x->lexical_conf>0 || x->activity_origin ||
        (x->bridge && (bit_count_and(&x->neg_support,&LAYER_ANCHORS)>0 ||
                       (x->evidence_conf>0.0 && bit_count_and(&x->evidence_support,&LAYER_ANCHORS)>0))) ||
        lp_idmap_find(st->witness_positions,&x->id)>=0) return ALL_ENDPOINTS;
    if (x->has_r && !x->lateral_hop && !x->segment &&
        bit_count_and(&x->evidence_support, &LAYER_ANCHORS) >= 2)
        return ALL_ENDPOINTS;
    if ((st->fw->nspecialize_relation || st->fw->ngeneralize_relation) &&
        x->gen_conf>0.0 && bit_count_and(&LAYER_ANCHORS,&LAYER_ANCHORS)>=2)
        return GEN_ENDPOINTS;
    if (!st->predicate_ends && round == 1 && !x->segment && !x->lateral_hop)
        return ALL_ENDPOINTS;
    /* Shared support on a non-claim text segment nominates a possible description
     * (object of [concept, definition, description]). Single-word claim neighbours
     * (segment == 0) cannot be gloss descriptions and would otherwise drag tier-1
     * hubs into the endpoint scan. */
    return (st->fw->nactivity || st->fw->nresponse_predicate) && x->segment && bit_count_and(&x->direct_support,&LAYER_ANCHORS)>=2
        ? DESCRIPTION_ENDPOINTS : PREDICATE_ENDPOINTS;
}

static void wave_attach_owner(EndpointRows *dst, PGresult **src_owner){
    if (!src_owner || !*src_owner) return;
    if (!dst->owner)       { dst->owner  = *src_owner; *src_owner = NULL; }
    else if (!dst->owner2) { dst->owner2 = *src_owner; *src_owner = NULL; }
    else if (!dst->owner3) { dst->owner3 = *src_owner; *src_owner = NULL; }
    else if (!dst->owner4) { dst->owner4 = *src_owner; *src_owner = NULL; }
    else if (!dst->owner5) { dst->owner5 = *src_owner; *src_owner = NULL; }
}

static int is_label_pred_rel(const State *st, const lp_id *rel){
    if (!st || !st->fw || !rel) return 0;
    for (int i = 0; i < st->fw->nlabel_predicate; i++)
        if (lp_id_eq(rel, &st->fw->id.label_rel[i])) return 1;
    return 0;
}

/* 0-ms in-RAM tier0.highway crosswalk propagation inside LAYER:
 * Traverses all 400,492 precomputed bidirectional crosswalk edges across
 * ili <-> Synset <-> fnframe <-> fnlu <-> fnfe <-> pbroleset <-> vnclass <-> vaframe
 * at zero DB cost, propagating anchor support, specialization chains, and
 * immediately surfacing in-RAM multi-anchor convergences. */
static int layer_highway_crosswalk(State *st, Field *fd, const lp_highway *hw, int round, int can_spec){
    if (!hw || !fd || fd->n <= 0) return 0;
    const Firmware *fw = st->fw;
    double hop_keep = lp_clamp01(1.0 - fw->lambda);
    int n0 = fd->n;
    int added = 0;
    for (int z = 0; z < n0; z++) {
        const Cell *x = &fd->c[z];
        int is_spec_op = (can_spec && x->gen_conf > 0.0 && bit_count_and(&x->gen_support, &LAYER_ANCHORS) > 0);
        if (x->layer != round - 1 || x->hub || x->onward == ROUTE_PROPERTY ||
            (x->lateral_hop && !is_spec_op) || !(x->force > 0.0)) continue;
        int list = -1; uint32_t slot = 0;
        if (!lp_reading_of(hw, &x->id, &list, &slot)) continue;
        if (!strcmp(hw->list[list].name, "language")) continue;

        /* Snapshot source fields before cell() can reallocate fd->c. */
        lp_id src_id = x->id, src_cid = x->claim_id, src_oc = x->origin_claim, src_os = x->origin_sense;
        lp_id src_sc = x->spec_claim, src_gc = x->gen_claim;
        double src_fo = x->force, src_cc = x->chain_conf, src_lc = x->lexical_conf;
        double src_spc = x->spec_conf, src_gnc = x->gen_conf;
        Bits src_sup = x->support, src_dsup = x->direct_support, src_nsup = x->neg_support;
        Bits src_lsup = x->lexical_support, src_ssup = x->spec_support, src_gsup = x->gen_support;
        int src_lat = x->lateral_hop, src_has_r = x->has_r, src_inlang = x->inlang;
        lp_rating src_r = x->r;
        int src_is_ili = !strcmp(hw->list[list].name, "ili");
        int src_is_syn = !strcmp(hw->list[list].name, "Synset");

        if (!src_is_ili && !src_is_syn) continue;
        for (size_t b = 0; b < hw->nlists; b++) {
            if ((int)b == list || !strcmp(hw->list[b].name, "language")) continue;
            int equiv_syn = (src_is_ili && !strcmp(hw->list[b].name, "Synset")) ||
                            (src_is_syn && !strcmp(hw->list[b].name, "ili"));
            /* Only 1-to-1 concept identity (ili <-> Synset) propagates directly in
             * LAYER. Coarse many-to-many semantic classes (vnclass, fnframe, vaframe,
             * pbroleset) are ontology hubs, never factual relations between anchors;
             * verbal frame-element role crosswalks run in COUPLE (lp_program_couple_labels). */
            if (!equiv_syn) continue;
            const lp_edge *edges = NULL;
            size_t ne = lp_highway_edges(hw, hw->list[list].name, slot, hw->list[b].name, &edges);
            if (!ne) continue;
            for (size_t k = 0; k < ne; k++) {
                const lp_tier0_record *rec = lp_highway_at(hw, &hw->list[b], edges[k].to);
                if (!rec || lp_id_eq(&rec->id, &src_id)) continue;
                int before = fd->n;
                Cell *cx = cell(fd, &rec->id);
                int is_new = (fd->n > before);
                int prev_da = is_new ? 0 : bit_count_and(&cx->direct_support, &LAYER_ANCHORS);
                int merges_disjoint = (!is_new && !src_lat && prev_da > 0 &&
                                       bit_count_and(&src_dsup, &LAYER_ANCHORS) > 0 &&
                                       bit_count_and(&cx->direct_support, &src_dsup) == 0);
                double step_fo = lp_cond_series(src_fo, hop_keep);
                double step_cc = lp_cond_series(src_cc, hop_keep);
                cx->force = lp_cond_parallel(cx->force, step_fo);
                cx->routes[R_LAYER]++;
                if (src_inlang && equiv_syn) cx->inlang = 1;
                bit_union(st->pool, &cx->support, &src_sup);
                bit_union(st->pool, &cx->neg_support, &src_nsup);
                if (!src_lat) bit_union(st->pool, &cx->direct_support, &src_dsup);
                /* Only 1-to-1 concept identity (ili <-> Synset) inherits lexical_conf
                 * and non-lateral status automatically. Many-to-many semantic classes
                 * (vnclass, fnframe, pbroleset, vaframe, fnlu, fnfe) act as zero-cost
                 * in-RAM convergence landmarks: they stay lateral_hop = 1 until two
                 * disjoint prompt anchors actually meet on the same class/frame, so
                 * a single anchor never sprays unrelated class members into DB reads. */
                if (equiv_syn && src_lc > 0.0) {
                    double dec_lc = lp_cond_series(src_lc, hop_keep);
                    if (bit_count_and(&src_lsup, &LAYER_ANCHORS) > bit_count_and(&cx->lexical_support, &LAYER_ANCHORS) ||
                        (bit_count_and(&src_lsup, &LAYER_ANCHORS) == bit_count_and(&cx->lexical_support, &LAYER_ANCHORS) &&
                         dec_lc > cx->lexical_conf)) {
                        cx->lexical_support = src_lsup;
                        cx->lexical_conf = dec_lc;
                        cx->origin_claim = src_oc;
                        cx->origin_sense = src_os;
                    }
                }
                if (equiv_syn && src_spc > 0.0 && bit_count_and(&src_ssup, &LAYER_ANCHORS) > 0) {
                    bit_union(st->pool, &cx->spec_support, &src_ssup);
                    cx->spec_conf = lp_cond_parallel(cx->spec_conf, lp_cond_series(src_spc, hop_keep));
                    if (lp_id_eq(&cx->spec_claim, &(lp_id){{0}})) cx->spec_claim = src_sc;
                }
                if (equiv_syn && src_gnc > 0.0 && bit_count_and(&src_gsup, &LAYER_ANCHORS) > 0) {
                    bit_union(st->pool, &cx->gen_support, &src_gsup);
                    cx->gen_conf = lp_cond_parallel(cx->gen_conf, lp_cond_series(src_gnc, hop_keep));
                    if (lp_id_eq(&cx->gen_claim, &(lp_id){{0}})) cx->gen_claim = src_gc;
                }
                if (src_has_r && (!cx->has_r || step_cc > cx->chain_conf)) {
                    cx->r = src_r; cx->has_r = 1; cx->via = src_id; cx->rel = src_id; cx->claim_id = src_cid;
                }
                if (step_cc > cx->chain_conf) cx->chain_conf = step_cc;
                if (merges_disjoint) {
                    cx->layer = round - 1;
                    cx->lateral_hop = 0;
                    cx->onward = ROUTE_OPEN;
                    added++;
                } else if (is_new) {
                    cx->layer = round;
                    cx->lateral_hop = equiv_syn ? src_lat : 1;
                    cx->onward = ROUTE_OPEN;
                    added++;
                }
            }
        }
    }
    return added;
}

typedef struct { int idx; int n_anc; double conf; } InterRank;
static int cmp_inter_rank(const void *a, const void *b){
    const InterRank *x = a, *y = b;
    if (x->n_anc != y->n_anc) return x->n_anc > y->n_anc ? -1 : 1;
    if (x->conf != y->conf) return x->conf > y->conf ? -1 : 1;
    return (x->idx > y->idx) - (x->idx < y->idx);
}

/* Scatter fresh reads back to their original force order. A predicate
 * posting may be owned by multiple occurrences, but each endpoint gets
 * the claim once. Recheck the same path filters in project_endpoints. */
static int segment_matches_prompt_half(const State *st, const lp_id *id){
    if (!st || !st->rd || !id) return 0;
    size_t np_u = reader_parts(st->rd, id, NULL, 0);
    if (np_u == 0 || np_u > 256u) return 0;
    lp_id *uparts = lp_alloc(np_u * sizeof *uparts);
    size_t got_u = reader_parts(st->rd, id, uparts, np_u);
    int total_w = 0, matched_w = 0;
    for (size_t k = 0; k < got_u; k++) {
        if (!lp_is_uax29_word_atom_id(&uparts[k])) continue;
        total_w++;
        if (lp_idmap_find(st->occurrence_keys, &uparts[k]) >= 0) matched_w++;
    }
    lp_free(uparts);
    double min_cov = st->fw ? lp_clamp01(1.0 - st->fw->enough) : 1.0;
    return total_w > 0 && ((double)matched_w / (double)total_w) >= min_cov;
}

static EndpointRows layer_rows(State *st, Field *fd, int round, const lp_id *keys, int n, const int *partial, int matches){
    lp_id *fetch=lp_alloc((size_t)n*sizeof *fetch);
    int *slot=lp_alloc((size_t)n*sizeof *slot),nf=0,nd=0;
    lp_id *gfetch=lp_alloc((size_t)n*sizeof *gfetch);
    int *gslot=lp_alloc((size_t)n*sizeof *gslot),ng=0;
    lp_id *glfetch=lp_alloc((size_t)(n ? n : 1)*sizeof *glfetch);
    int *glslot=lp_alloc((size_t)(n ? n : 1)*sizeof *glslot),ngl=0;
    lp_id *l1_keys = lp_alloc((size_t)(n ? n : 1) * sizeof *l1_keys);
    int *l1_slot = lp_alloc((size_t)(n ? n : 1) * sizeof *l1_slot), nl1 = 0;
    InterRank *l2_ranks = lp_alloc((size_t)(n ? n : 1) * sizeof *l2_ranks);
    int nl2 = 0;
    size_t reuse=0;
    int desc_cap = (st->fw && st->fw->breadth > 0) ? st->fw->breadth : 64;
    for (int i=0;i<n;i++) {
        const Cell *cx = cell_find(fd, &keys[i]);
        if (cx && cx->label_origin == 1) { l1_slot[nl1] = i; l1_keys[nl1++] = keys[i]; }
        else if (cx && cx->label_origin == 2 && cx->evidence_conf > 0.0 && round >= 2) {
            l2_ranks[nl2++] = (InterRank){ i, bit_count_and(&cx->evidence_support, &LAYER_ANCHORS), cx->evidence_conf };
        }
        if (partial[2*i] == ALL_ENDPOINTS) { slot[nf]=i; fetch[nf++]=keys[i]; continue; }
        if (partial[2*i] == CONDITIONED_ENDPOINTS) continue;
        if (partial[2*i] == GLOSS_ENDPOINTS) {
            if (ngl < desc_cap) { glslot[ngl] = i; glfetch[ngl++] = keys[i]; }
            continue;
        }
        if (partial[2*i] == GEN_ENDPOINTS) { gslot[ng]=i; gfetch[ng++]=keys[i]; continue; }
        if (partial[2*i] == DESCRIPTION_ENDPOINTS && nd < desc_cap) {
            ++nd;
            slot[n-nd]=i;
            fetch[n-nd]=keys[i];
        }
        const size_t *head=lp_idmap_lookup(st->predicate_ends,keys+i);
        for (size_t k=head?*head:0;k;k=st->predicate_hits.v[k-1].next) reuse++;
    }
    EndpointRows wave=read_layer_endpoints(st,fetch,nf,fetch+(n-nd),nd,matches);
    lp_free(fetch);
    int kept=0,described=0;
    for (int r=0;r<wave.n;r++){
        Hold hit=wave.rows[r];
        if (hit.src>=nf) {
            described++;
            /* The complete predicate posting below already owns this binding. */
            if (lp_match_predicate_runs(st,tuple_packed(endpoint_path(&hit)),NULL,NULL,NULL)) continue;
            hit.src+=n-nd-nf;
        }
        hit.src=slot[hit.src];
        wave.rows[kept++]=hit;
    }
    wave.n = kept;
    EndpointRows gen_out={0};
    if (ng>0) gen_out=read_generalize_out(st,gfetch,ng);
    lp_free(gfetch);

    /* Targeted gloss probe for downward taxonomic specialization concepts
     * (e.g. canine -> hyponym -> i46360 -> definition "...domesticated..."). */
    EndpointRows gloss_out = {0};
    if (ngl > 0 && !envelope_hit(st)) {
        lp_idmap *grels = lp_idmap_new();
        if (st->lexical.has_gloss) lp_idmap_put(grels, &st->lexical.gloss, NULL);
        for (int gi = 0; gi < st->fw->ngloss_predicate; gi++)
            lp_idmap_put(grels, st->fw->id.gloss_rel + gi, NULL);
        if (lp_idmap_count(grels) > 0)
            gloss_out = read_filtered_endpoints(st, glfetch, ngl, lp_idmap_keys(grels), (int)lp_idmap_count(grels));
        lp_idmap_free(grels);
    }
    lp_free(glfetch);

    /* Unified conditioned catalog/entity intersections:
     *   Round 1: intersect all active label_origin entities against each other as
     *            [S, P, O] in 1 batched GIN probe (O(log N + K), never scans mega-hubs!).
     *   Round >= 2: on top-8 converged intermediate entities (e.g. Q142 France from
     *            "capital is Paris"), first verify conjunctive type/class constraints
     *            against disjoint anchor entities (e.g. Q6256 country vs Q634 planet)
     *            via 1 read_opposite_endpoints probe, then hop uncovered predicates
     *            (e.g. P37 official language) via 1 read_filtered_endpoints probe. */
    EndpointRows cond_out = {0};
    int *cond_slot = NULL;
    int cond_lim = 0;
    if (round == 1 && nl1 >= 2 && !envelope_hit(st)) {
        cond_out = read_filtered_endpoints(st, l1_keys, nl1, l1_keys, nl1);
        cond_slot = l1_slot;
        cond_lim = nl1;
    } else if (round >= 2 && nl2 > 0 && !envelope_hit(st)) {
        if (nl2 > 1) lp_sort(l2_ranks, (size_t)nl2, sizeof *l2_ranks, cmp_inter_rank);
        int ninter = nl2 < 8 ? nl2 : 8;
        lp_id ikeys[8];
        int islot[8];
        Bits isup[8];
        for (int i = 0; i < ninter; i++) {
            islot[i] = l2_ranks[i].idx;
            ikeys[i] = keys[islot[i]];
            const Cell *ic = cell_find(fd, &ikeys[i]);
            isup[i] = ic ? ic->evidence_support : (Bits){0};
        }
        /* Collect goals disjoint from at least one intermediate entity for conjunctive
         * verification, then compute uncovered predicates STRICTLY AFTER goal upgrades
         * (using the highest-coverage intermediate tier so already-satisfied class
         * predicates like P17 "country" never flood the fan cap on Q142!). */
        int goal_cells[12];
        lp_id goal_ids[12];
        int ngoal = 0;
        for (int z = 0; z < fd->n && ngoal < 12; z++) {
            const Cell *lc = &fd->c[z];
            if (lc->label_origin != 1 || lc->label_indirect || !(lc->label_conf > 0.0)) continue;
            int disjoint_any = 0;
            for (int i = 0; i < ninter && !disjoint_any; i++)
                if (bit_count_and(&isup[i], &lc->label_support) == 0) disjoint_any = 1;
            if (!disjoint_any) continue;
            int same_sup = 0;
            for (int g = 0; g < ngoal; g++)
                if (bit_equal(&fd->c[goal_cells[g]].label_support, &lc->label_support)) same_sup++;
            if (same_sup < 2) {
                goal_cells[ngoal] = z;
                goal_ids[ngoal] = lc->id;
                ngoal++;
            }
        }
        /* Conjunctive goal-constraint verification on intermediate entities in 1 probe. */
        if (ngoal > 0 && !envelope_hit(st) && require_probes(st, 1)) {
            EndpointRows grows = read_opposite_endpoints(st, ikeys, ninter, goal_ids, ngoal);
            Ids gpts = {0};
            uint8_t *matched = lp_zalloc((size_t)(ninter * ngoal));
            double *best_gc = lp_zalloc((size_t)(ninter * ngoal) * sizeof *best_gc);
            for (int r = 0; r < grows.n; r++) {
                int s = grows.rows[r].src;
                if (s < 0 || s >= ninter || !grows.rows[r].claim || !grows.rows[r].stood) continue;
                path_into(&gpts, endpoint_path(&grows.rows[r]));
                if (gpts.n != 3 || !lp_id_eq(&gpts.v[0], &ikeys[s]) || !head_read(st->fw, gpts.v, 3)) continue;
                double c = lp_confidence(&grows.rows[r].r, st->fw->k);
                if (!(c > 0.0)) continue;
                for (int g = 0; g < ngoal; g++) {
                    if (!lp_id_eq(&gpts.v[2], &goal_ids[g])) continue;
                    const Cell *gc = &fd->c[goal_cells[g]];
                    if (bit_count_and(&isup[s], &gc->label_support) > 0) continue;
                    int ci = s * ngoal + g;
                    if (!matched[ci] || c > best_gc[ci]) { matched[ci] = 1; best_gc[ci] = c; }
                }
            }
            for (int s = 0; s < ninter; s++) {
                Cell *ic = cell_find(fd, &ikeys[s]);
                if (!ic) continue;
                for (int g = 0; g < ngoal; g++) {
                    int ci = s * ngoal + g;
                    if (!matched[ci]) continue;
                    const Cell *gc = &fd->c[goal_cells[g]];
                    if (bit_count_and(&ic->evidence_support, &gc->label_support) > 0) continue;
                    bit_union(st->pool, &ic->evidence_support, &gc->label_support);
                    bit_union(st->pool, &ic->direct_support, &gc->label_support);
                    bit_union(st->pool, &ic->support, &gc->label_support);
                    ic->evidence_conf = lp_cond_series(ic->evidence_conf, lp_cond_series(gc->label_conf, best_gc[ci]));
                    isup[s] = ic->evidence_support;
                }
            }
            lp_free(matched); lp_free(best_gc); lp_vec_free(&gpts);
            release_endpoint_rows(&grows);
        }
        /* Re-filter intermediate entities to the highest post-goal coverage tier and
         * collect ONLY predicates whose label_support is still uncovered by them.
         * Require best_icov >= 2 so an unprompted 1-anchor lateral hop (e.g. a
         * single-anchor qualifier node) never projects unrelated predicates. */
        int best_icov = 0;
        for (int s = 0; s < ninter; s++) {
            int cv = bit_count_and(&isup[s], &LAYER_ANCHORS);
            if (cv > best_icov) best_icov = cv;
        }
        lp_id fkeys[8];
        int fslot[8];
        Bits fsup[8];
        int nfinter = 0;
        for (int s = 0; best_icov >= 2 && s < ninter; s++) {
            if (bit_count_and(&isup[s], &LAYER_ANCHORS) == best_icov) {
                fkeys[nfinter] = ikeys[s];
                fslot[nfinter] = islot[s];
                fsup[nfinter] = isup[s];
                nfinter++;
            }
        }
        lp_idmap *upred_map = lp_idmap_new();
        for (int z = 0; z < fd->n; z++) {
            const Cell *lc = &fd->c[z];
            if (lc->label_origin != 1 || !(lc->label_conf > 0.0)) continue;
            int disjoint_any = 0;
            for (int i = 0; i < nfinter && !disjoint_any; i++)
                if (bit_count_and(&fsup[i], &lc->label_support) == 0) disjoint_any = 1;
            if (disjoint_any) lp_idmap_put(upred_map, &lc->id, NULL);
        }
        int nupreds = (int)lp_idmap_count(upred_map);
        if (nfinter > 0 && nupreds > 0 && !envelope_hit(st)) {
            cond_out = read_filtered_endpoints(st, fkeys, nfinter, lp_idmap_keys(upred_map), nupreds);
            cond_slot = lp_alloc((size_t)nfinter * sizeof *cond_slot);
            memcpy(cond_slot, fslot, (size_t)nfinter * sizeof *cond_slot);
            cond_lim = nfinter;
        }
        lp_idmap_free(upred_map);
    }

    EndpointRows resp_out={0};
    int resp_lim = 0;
    int *rslot = NULL;
    if (nd>0 && st->fw->nresponse_predicate>0 && !envelope_hit(st)) {
        /* Only probe response_predicate on text segments covering all open LAYER_ANCHORS
         * AND exhibiting reciprocal token overlap (>= 50% of the recorded utterance's
         * UAX #29 words appear in the prompt), preventing 2-word incidental matches
         * inside long unrelated dialogue turns from hijacking factual questions. */
        int need_all = bit_count_and(&LAYER_ANCHORS, &LAYER_ANCHORS);
        lp_id *cand_keys = lp_alloc((size_t)(nd < 16 ? nd : 16) * sizeof *cand_keys);
        int *cand_slot = lp_alloc((size_t)(nd < 16 ? nd : 16) * sizeof *cand_slot);
        int ncand_r = 0;
        for (int i = 0; i < nd && ncand_r < 16; i++) {
            int pos = n - nd + i;
            int si = slot[pos];
            const Cell *cx = cell_find(fd, &keys[si]);
            if (cx && bit_count_and(&cx->direct_support, &LAYER_ANCHORS) >= need_all) {
                cand_keys[ncand_r] = keys[si];
                cand_slot[ncand_r] = si;
                ncand_r++;
            }
        }
        lp_id *rkeys = lp_alloc((size_t)(ncand_r ? ncand_r : 1) * sizeof *rkeys);
        rslot = lp_alloc((size_t)(ncand_r ? ncand_r : 1) * sizeof *rslot);
        if (ncand_r > 0 && st->rd) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, cand_keys, (size_t)ncand_r);
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
            for (int i = 0; i < ncand_r; i++) {
                if (segment_matches_prompt_half(st, &cand_keys[i])) {
                    rkeys[resp_lim] = cand_keys[i];
                    rslot[resp_lim] = cand_slot[i];
                    resp_lim++;
                }
            }
        }
        lp_free(cand_slot);
        lp_free(cand_keys);
        if (resp_lim > 0)
            resp_out = read_filtered_endpoints(st, rkeys, resp_lim, st->fw->id.response_rel, st->fw->nresponse_predicate);
        lp_free(rkeys);
    }
    lp_free(slot);
    size_t extra=reuse + (size_t)gen_out.n + (size_t)gloss_out.n + (size_t)resp_out.n + (size_t)cond_out.n;
    if (!extra && !described) {
        if (cond_slot && cond_slot != l1_slot) lp_free(cond_slot);
        lp_free(l1_keys); lp_free(l1_slot); lp_free(l2_ranks);
        lp_free(gslot); lp_free(glslot); lp_free(rslot);
        return wave;
    }
    if (extra>(size_t)(INT_MAX-wave.n)) {
        if (cond_slot && cond_slot != l1_slot) lp_free(cond_slot);
        lp_free(l1_keys); lp_free(l1_slot); lp_free(l2_ranks);
        lp_free(gslot); lp_free(glslot); lp_free(rslot);
        release_endpoint_rows(&gen_out);
        release_endpoint_rows(&gloss_out);
        release_endpoint_rows(&resp_out);
        release_endpoint_rows(&cond_out);
        st->path_error=1;
        return wave;
    }
    if (extra) wave.rows=lp_realloc(wave.rows,(wave.n+extra)*sizeof *wave.rows);
    for (int r=0;r<gen_out.n;r++) {
        Hold hit=gen_out.rows[r];
        hit.src=gslot[hit.src];
        wave.rows[wave.n++]=hit;
    }
    for (int r=0;r<gloss_out.n;r++) {
        Hold hit=gloss_out.rows[r];
        if (hit.src >= 0 && hit.src < ngl) {
            hit.src = glslot[hit.src];
            wave.rows[wave.n++] = hit;
        }
    }
    for (int r=0;r<resp_out.n;r++) {
        Hold hit=resp_out.rows[r];
        if (hit.src >= 0 && hit.src < resp_lim) {
            hit.src = rslot[hit.src];
            wave.rows[wave.n++] = hit;
        }
    }
    for (int r=0;r<cond_out.n;r++) {
        Hold hit=cond_out.rows[r];
        if (hit.src >= 0 && hit.src < cond_lim) {
            hit.src = cond_slot[hit.src];
            wave.rows[wave.n++] = hit;
        }
    }
    wave_attach_owner(&wave, &gen_out.owner);
    wave_attach_owner(&wave, &gloss_out.owner);
    wave_attach_owner(&wave, &resp_out.owner);
    wave_attach_owner(&wave, &cond_out.owner);
    release_endpoint_rows(&gen_out);
    release_endpoint_rows(&gloss_out);
    release_endpoint_rows(&resp_out);
    release_endpoint_rows(&cond_out);
    if (cond_slot && cond_slot != l1_slot) lp_free(cond_slot);
    lp_free(l1_keys); lp_free(l1_slot); lp_free(l2_ranks);
    lp_free(gslot); lp_free(glslot); lp_free(rslot);
    for (int i=0;i<n;i++) if (partial[2*i] && partial[2*i]!=GEN_ENDPOINTS && partial[2*i]!=CONDITIONED_ENDPOINTS && partial[2*i]!=GLOSS_ENDPOINTS) {
        const size_t *head=lp_idmap_lookup(st->predicate_ends,keys+i);
        for (size_t k=head?*head:0;k;k=st->predicate_hits.v[k-1].next) {
            wave.rows[wave.n]=*st->predicate_hits.v[k-1].row;
            wave.rows[wave.n++].src=i;
        }
    }
    if (wave.n>1) lp_sort(wave.rows,(size_t)wave.n,sizeof(Hold),hold_order);
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] layer indexed=%d gen=%d cond_l1=%d cond_l2=%d predicate_only=%d descriptions=%d description_rows=%d reused_rows=%zu\n",
            nf,ng,nl1,nl2,n-nf-nd-ng-nl1-nl2,nd,described,reuse);
    return wave;
}

static int is_gloss_reading_cell_id(const State *st, const lp_id *id){
    for (int j = 0; j < st->fw->ngloss_reading; j++) {
        if (lp_id_eq(id, &st->fw->gloss_reading_id[j])) return 1;
    }
    return 0;
}

static int is_translate_reading_cell_id(const State *st, const lp_id *id){
    for (int j = 0; j < st->fw->ntranslate_reading; j++) {
        if (lp_id_eq(id, &st->fw->translate_reading_id[j])) return 1;
    }
    return 0;
}

int lp_program_layer_round_sliced(State *st, Field *fd, int round, lp_idmap *heads_out, const Bits *target_occ){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
    memset(&LAYER_ANCHORS, 0, sizeof LAYER_ANCHORS);
    int use_slice = 0;
    if (target_occ && bit_any(target_occ)) {
        LAYER_ANCHORS = *target_occ;
        bit_intersect(st->pool, &LAYER_ANCHORS, &st->open);
        use_slice = bit_any(&LAYER_ANCHORS);
    }
    if (!use_slice) {
        double mean_r = lp_mean_composed_role(st);
        for (int i = 0; i < st->nocc; i++) {
            if (!st->composed[i] || !bit_test(&st->open, i)) continue;
            if (lp_is_anchor_occ(st, i, mean_r))
                bit_set(st->pool, &LAYER_ANCHORS, i);
        }
        if (!bit_count_and(&LAYER_ANCHORS, &LAYER_ANCHORS)) {
            for (int i = 0; i < st->nocc; i++) {
                if (st->composed[i] && bit_test(&st->open, i))
                    bit_set(st->pool, &LAYER_ANCHORS, i);
            }
        }
    }
    int multi_anchor = bit_count_and(&LAYER_ANCHORS, &LAYER_ANCHORS) >= 2;
    int can_spec = multi_anchor && st->ntarget_lang <= 0 &&
                   !lp_program_anchors_coordinated(st, hw) &&
                   (fw->nspecialize_relation || fw->ngeneralize_relation);
    int hw_added = layer_highway_crosswalk(st, fd, hw, round, can_spec);
    if (lp_program_cli_times && st->trace_out && hw_added > 0)
        fprintf(st->trace_out, "[TIME] layer[%d] highway_crosswalk_added=%d (0 DB trips)\n", round, hw_added);
    Cell **c = malloc(sizeof(Cell *) * (size_t)(fd->n ? fd->n : 1));
    int m = 0, navigation_only = 0, sliced_out = 0;
    for (int pass = 0; pass < 2; pass++) {
        int enforce_slice = (pass == 0 && use_slice);
        m = 0; navigation_only = 0; sliced_out = 0;
        for (int z = 0; z < fd->n; z++) {
            Cell *x = &fd->c[z];
            int is_spec_operand = (can_spec && round <= fw->rounds &&
                                   ((x->gen_conf > 0.0 && bit_count_and(&x->gen_support, &LAYER_ANCHORS) > 0) ||
                                    (x->spec_conf > 0.0 && bit_count_and(&x->spec_support, &LAYER_ANCHORS) > 0)) &&
                                   is_highway_concept_id(hw, st, &x->id));
            if (x->layer != round - 1 || x->onward==ROUTE_PROPERTY || x->hub ||
                (x->lateral_hop && !is_spec_operand) || !(x->force > 0) ||
                (!x->segment && x->traj_votes > 0 && !x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER]) ||
                (x->segment && !x->bridge && !x->routes[R_CLAIM] && !x->routes[R_LAYER] &&
                 (bit_count_and(&x->support, &LAYER_ANCHORS) + bit_count_and(&x->neg_support, &LAYER_ANCHORS)) < 2)) continue;
            if (lp_prompt_first(st,&x->id)>=0 || !lp_is_uax29_word_atom_id(&x->id) || (hw && lp_highway_bank_of(hw, &x->id, NULL)) ||
                (lang_list && lp_highway_slot(hw, lang_list, &x->id) >= 0 && x->has_r && is_language_rel(st, &x->rel))) continue;
            if (enforce_slice) {
                int touches_slice = bit_count_and(&x->support, &LAYER_ANCHORS) > 0 ||
                                    bit_count_and(&x->neg_support, &LAYER_ANCHORS) > 0 ||
                                    bit_count_and(&x->direct_support, &LAYER_ANCHORS) > 0 ||
                                    bit_count_and(&x->lexical_support, &LAYER_ANCHORS) > 0 ||
                                    (x->label_origin > 0 && bit_count_and(&x->label_support, &LAYER_ANCHORS) > 0) ||
                                    is_spec_operand ||
                                    is_gloss_reading_cell_id(st, &x->id) ||
                                    is_translate_reading_cell_id(st, &x->id) ||
                                    (st->predicate_ends && lp_idmap_find(st->predicate_ends, &x->id) >= 0 &&
                                     bit_count_and(&x->support, &st->open) >= 2);
                if (!touches_slice) { sliced_out++; continue; }
            }
            if (operand_read(st,hw,x,round)==PREDICATE_ENDPOINTS && lp_idmap_find(st->predicate_ends,&x->id)<0) { navigation_only++; continue; }
            c[m++] = x;
        }
        if (m > 0 || !enforce_slice) break;
    }
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] layer[%d] evidence_index=%s operands=%d navigation_only=%d sliced_out=%d\n",
                round,st->predicate_ends?"complete":"unrestricted",m,navigation_only,sliced_out);
    if (!m) { free(c); return 0; }
    LAYER_ST = st;
    lp_sort(c, (size_t)m, sizeof(Cell *), by_force_layer);
    int want_times = lp_program_cli_times || os_config()->times;
    double t_lr0 = now();
    /* Sorting defines reduction order, not membership. Intersect all
     * admitted operands against claim postings, including late keys. */
    lp_id *keys = malloc(sizeof(lp_id) * (size_t)m);
    lp_id *vias = malloc(sizeof(lp_id) * (size_t)m);
    lp_id *crels = malloc(sizeof(lp_id) * (size_t)m);
    Bits *sup = malloc(sizeof(Bits) * (size_t)m), *nsup = malloc(sizeof(Bits) * (size_t)m), *dsup = malloc(sizeof(Bits) * (size_t)m);
    double *fo = malloc(sizeof(double) * (size_t)m);
    double *cconf = malloc(sizeof(double) * (size_t)m);
    uint8_t *lat = malloc((size_t)m);
    uint8_t *cbridge = malloc((size_t)m);
    uint8_t *cseg = malloc((size_t)m);
    lp_rating *cr = malloc(sizeof(lp_rating) * (size_t)m);
    lp_id *ccid_snap = malloc(sizeof(lp_id) * (size_t)m);
    uint8_t *chas_r = malloc((size_t)m);
    Bits *spec_sup = calloc((size_t)(m ? m : 1), sizeof(Bits));
    double *spec_c = calloc((size_t)(m ? m : 1), sizeof(double));
    Bits *gen_sup = calloc((size_t)(m ? m : 1), sizeof(Bits));
    double *gen_c = calloc((size_t)(m ? m : 1), sizeof(double));
    uint8_t *spec_only = calloc((size_t)(m ? m : 1), 1);
    Bits *clex_sup = calloc((size_t)(m ? m : 1), sizeof(Bits));
    double *clex_conf = calloc((size_t)(m ? m : 1), sizeof(double));
    lp_id *clex_claim = calloc((size_t)(m ? m : 1), sizeof(lp_id));
    Bits *cev_sup = calloc((size_t)(m ? m : 1), sizeof(Bits));
    double *cev_conf = calloc((size_t)(m ? m : 1), sizeof(double));
    lp_id *cev_claim = calloc((size_t)(m ? m : 1), sizeof(lp_id));
    uint8_t *chas_ev = calloc((size_t)(m ? m : 1), 1);
    uint8_t *clabel_orig = calloc((size_t)(m ? m : 1), 1);
    Bits *clabel_sup = calloc((size_t)(m ? m : 1), sizeof(Bits));
    double *clabel_conf = calloc((size_t)(m ? m : 1), sizeof(double));
    lp_id *clabel_claim = calloc((size_t)(m ? m : 1), sizeof(lp_id));
    uint64_t *cmask = calloc((size_t)(m ? m : 1), sizeof(uint64_t));
    uint64_t *clf_bits = calloc((size_t)(m ? m : 1), sizeof(uint64_t));
    uint64_t *cwf_bits = calloc((size_t)(m ? m : 1), sizeof(uint64_t));
    uint8_t *chas_mask = calloc((size_t)(m ? m : 1), 1);
    int *partial=lp_zalloc((size_t)m*2*sizeof *partial);
    Ids ev_bridges = {0};
    /* Classify operands by actual structural relevance (WHERE-clause routing:
     * CONDITIONED_ENDPOINTS / GLOSS_ENDPOINTS / GEN_ENDPOINTS / ALL_ENDPOINTS),
     * then batch-fetch entity.mask and posting df ONLY for active endpoints. */
    for (int i = 0; i < m; i++)
        partial[2*i] = operand_read(st, hw, c[i], round);
    if (!st->witness_scoped && st->pg && m > 0 && require_probes(st, 1)) {
        lp_id *pk_ids = lp_alloc((size_t)m * sizeof *pk_ids);
        int *pk_map = lp_alloc((size_t)m * sizeof *pk_map);
        int npk = 0;
        for (int i = 0; i < m; i++) {
            if (partial[2*i] != ALL_ENDPOINTS && partial[2*i] != CONDITIONED_ENDPOINTS) continue;
            if (!c[i]->has_mask || !c[i]->has_df) {
                pk_ids[npk] = c[i]->id;
                pk_map[npk++] = i;
            }
        }
        if (npk > 0) {
            lp_mask *pkm = lp_zalloc((size_t)npk * sizeof *pkm);
            LpPostingStats *pks = lp_alloc((size_t)npk * sizeof *pks);
            posting_stats_of(st->pg, pk_ids, npk, pkm, NULL, pks);
            st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)npk;
            for (int u = 0; u < npk; u++) {
                Cell *uc = c[pk_map[u]];
                uc->mask = pkm[u]; uc->has_mask = 1;
                uc->cached_df = pks[u].df; uc->has_df = 1;
            }
            lp_free(pkm); lp_free(pks);
        }
        lp_free(pk_ids); lp_free(pk_map);
    }
    int promoted_sel_lbl = 0;
    Bits promoted_lbl_sups[8];
    int promoted_lbl_cnt[8];
    int n_prom_sups = 0;
    for (int i = 0; i < m; i++) {
        /* Hub-safe split: non-lexicalized mega-hubs (df > fw->fan) never run
         * unconditioned endpoint dumps; selective label_origin entities
         * (df <= fw->fan / 4, top-2 per anchor mask, cap 8) promote into
         * ALL_ENDPOINTS so multi-constraint catalog entities (e.g. Q49111 +
         * Q189004 -> Q49124) converge naturally through the same LAYER pass. */
        if (partial[2*i] == ALL_ENDPOINTS && c[i]->has_df && fw->fan > 0 &&
            c[i]->cached_df > (int64_t)fw->fan &&
            (round >= 2 || (!(c[i]->lexical_conf > 0.0) && !c[i]->activity_origin))) {
            partial[2*i] = CONDITIONED_ENDPOINTS;
        } else if (partial[2*i] == CONDITIONED_ENDPOINTS && c[i]->has_df && fw->fan > 0 &&
                   c[i]->cached_df > 0 && promoted_sel_lbl < 8 &&
                   (c[i]->label_origin != 2 || bit_count_and(&c[i]->evidence_support, &LAYER_ANCHORS) >= 2)) {
            int64_t df_lim = (c[i]->label_origin == 2) ? (int64_t)(fw->fan / 2) : (int64_t)(fw->fan / 4);
            if (df_lim < 256) df_lim = 256;
            if (c[i]->cached_df <= df_lim) {
                Bits sref = (c[i]->label_origin == 2) ? c[i]->evidence_support : c[i]->label_support;
                int slot_s = -1;
                for (int ps = 0; ps < n_prom_sups; ps++)
                    if (bit_equal(&promoted_lbl_sups[ps], &sref)) { slot_s = ps; break; }
                if (slot_s < 0 && n_prom_sups < 8) {
                    slot_s = n_prom_sups++;
                    promoted_lbl_sups[slot_s] = sref;
                    promoted_lbl_cnt[slot_s] = 0;
                }
                if (slot_s >= 0 && promoted_lbl_cnt[slot_s] < 2) {
                    partial[2*i] = ALL_ENDPOINTS;
                    promoted_lbl_cnt[slot_s]++;
                    promoted_sel_lbl++;
                }
            }
        }
        keys[i] = c[i]->id; vias[i] = c[i]->via; crels[i] = c[i]->rel;
        sup[i] = c[i]->support; nsup[i] = c[i]->neg_support; dsup[i] = c[i]->direct_support;
        fo[i] = c[i]->force; cconf[i] = c[i]->chain_conf; lat[i] = c[i]->lateral_hop ? 1 : 0;
        cbridge[i] = c[i]->bridge ? 1 : 0;
        cseg[i] = (c[i]->segment && !c[i]->has_r && !c[i]->routes[R_CLAIM] && !c[i]->routes[R_LAYER] && !c[i]->routes[R_SCAN]) ? 1 : 0;
        cr[i] = c[i]->r; ccid_snap[i] = c[i]->claim_id; chas_r[i] = c[i]->has_r ? 1 : 0;
        spec_sup[i] = c[i]->spec_support; spec_c[i] = c[i]->spec_conf;
        gen_sup[i] = c[i]->gen_support; gen_c[i] = c[i]->gen_conf;
        spec_only[i] = c[i]->lateral_hop ? 1 : 0;
        clabel_orig[i] = c[i]->label_origin;
        clabel_sup[i] = c[i]->label_support;
        clabel_conf[i] = c[i]->label_conf;
        clabel_claim[i] = c[i]->label_claim;
        cmask[i] = c[i]->mask; chas_mask[i] = c[i]->has_mask;
        clf_bits[i] = c[i]->lexfile_bits; cwf_bits[i] = c[i]->wnframe_bits;
        if (c[i]->has_mask && hw) {
            const lp_bank *lfb = lp_highway_bank(hw, "lexfile");
            const lp_bank *wfb = lp_highway_bank(hw, "wnframe");
            if (lfb) { int lfs = lp_mask_get(c[i]->mask, lfb); if (lfs >= 0 && lfs < 64) clf_bits[i] |= (UINT64_C(1) << lfs); }
            if (wfb) { int wfs = lp_mask_get(c[i]->mask, wfb); if (wfs >= 0 && wfs < 64) cwf_bits[i] |= (UINT64_C(1) << wfs); }
        }
        if (!c[i]->lateral_hop && c[i]->lexical_conf > 0.0 && !lp_id_eq(&c[i]->origin_claim, &(lp_id){{0}})) {
            clex_sup[i] = c[i]->lexical_support;
            clex_conf[i] = c[i]->lexical_conf;
            clex_claim[i] = c[i]->origin_claim;
        }
        if (!c[i]->lateral_hop && c[i]->evidence_conf > 0.0 &&
            !lp_id_eq(&c[i]->evidence, &(lp_id){{0}})) {
            chas_ev[i] = 1;
            cev_sup[i] = c[i]->evidence_support;
            cev_conf[i] = c[i]->evidence_conf;
            cev_claim[i] = c[i]->evidence;
            if (c[i]->bridge) lp_push(&ev_bridges, c[i]->id);
        }
    }
    free(c);
    if (ev_bridges.n > 0 && st->rd) {
        uint64_t r0 = reader_trips(st->rd);
        reader_prefetch_direct(st->rd, ev_bridges.v, ev_bridges.n);
        uint64_t rt = reader_trips(st->rd) - r0;
        st->trips += rt; st->work.db_probes += rt;
    }
    lp_vec_free(&ev_bridges);
    EndpointRows wave=layer_rows(st,fd,round,keys,m,partial,fw->nactivity>0 || fw->ngloss_predicate>0 || st->lexical.has_gloss);
    /* Refresh snapped evidence on converged intermediate cells upgraded by layer_rows'
     * conjunctive goal-constraint probe before reducing round-2 predicate hops. */
    if (round >= 2) {
        for (int i = 0; i < m; i++) {
            if (clabel_orig[i] == 2) {
                const Cell *ic = cell_find(fd, &keys[i]);
                if (ic && ic->evidence_conf > 0.0 && !lp_id_eq(&ic->evidence, &(lp_id){{0}})) {
                    chas_ev[i] = 1;
                    cev_sup[i] = ic->evidence_support;
                    cev_conf[i] = ic->evidence_conf;
                    cev_claim[i] = ic->evidence;
                }
            }
        }
    }
    int nh=wave.n;
    Hold *h=wave.rows;
    double t_lr1 = now();
    if (want_times && st->trace_out) {
        fprintf(st->trace_out, "[TIME] layer[%d] endpoints(%d)=%.1fms nh=%d\n", round, m, (t_lr1 - t_lr0) * 1000.0, nh);
        /* Identify the largest posting and its arrival claim without
         * rendering any labels or writing a line per input. */
        int *counts=lp_zalloc((size_t)m*sizeof *counts);
        for (int r=0;r<nh;r++) counts[h[r].src]++;
        int largest=0;
        for (int i=1;i<m;i++) if (counts[i]>counts[largest]) largest=i;
        if (nh) {
            char id[33],via[33],claim[33];
            id_text(keys+largest,id); id_text(vias+largest,via); id_text(ccid_snap+largest,claim);
            fprintf(st->trace_out,"[TIME] layer[%d] largest id=%s rows=%d via=%s claim=%s\n",
                    round,id,counts[largest],via,claim);
        }
        lp_free(counts);
    }
    lp_index_internal_heads(st, h, nh);
    if (nh > 0 && !envelope_hit(st)) {
        lp_idmap *lrels = lp_idmap_new();
        for (int r = 0; r < nh; r++) {
            if (!h[r].claim || !h[r].stood || !h[r].path || h[r].path_len <= 0) continue;
            lp_path pp = lp_path_of(h[r].path, (size_t)h[r].path_len);
            if (pp.n < 3) continue;
            lp_id rid = lp_path_id(pp, 1);
            if (!internal_head(st, &rid) && lp_idmap_find(st->occurrence_keys, &rid) < 0)
                lp_idmap_put(lrels, &rid, NULL);
        }
        if (lp_idmap_count(lrels) > 0 && !envelope_hit(st))
            lp_program_prepare_predicate_bridge(st, lp_idmap_keys(lrels), lp_idmap_count(lrels));
        lp_idmap_free(lrels);
    }
    EndpointBatch batch=project_endpoints(st,keys,m,h,nh,NULL,fw->breadth,"layer");
    walk_seed_batch(st,keys,m,h,nh,partial,&batch);
    lp_free(partial);
    double *role_mul = malloc(sizeof(double) * (size_t)m);
    for (int i = 0; i < m; i++) role_mul[i] = 0.0;
    for (int r = 0; r < nh; r++) {
        int s = h[r].src;
        if (!batch.rows[r].n) continue;
        const Endpoint rn=batch.rows[r];
        if (rn.n == 2) {
            int other_r = batch.rows[r].other;
            if (other_r >= 0) {
                for (int ri = 0; ri < fw->nrole; ri++) {
                    if (lp_id_eq(&fw->id.role[ri], &rn.to) && fw->role[ri] > role_mul[s])
                        role_mul[s] = fw->role[ri];
                }
            }
        }
    }
    for (int i = 0; i < m; i++) if (role_mul[i] > 0.0) fo[i] *= role_mul[i];
    free(role_mul);
    typedef struct { lp_id claim, subj, target; } GlossOrd;
    typedef struct { lp_id src, claim, desc; Bits src_sup; double src_conf, edge_conf; int is_cili; } GlossJoin;
    lp_vec(Description) descriptions = {0};
    lp_vec(GlossJoin) gloss_joins = {0};
    GlossOrd *gloss_ord = NULL;
    size_t gloss_cap=0;
    int ngloss_ord = 0;
    int fresh_n = hw_added;
    int total_layer_anc = bit_count_and(&LAYER_ANCHORS, &LAYER_ANCHORS);
    const lp_bank *lf_bank = hw ? lp_highway_bank(hw, "lexfile") : NULL;
    const lp_bank *wf_bank = hw ? lp_highway_bank(hw, "wnframe") : NULL;
    /* Per-hop typed-head cohesion set: on round >= 2, track the non-internal
     * relation heads already carrying grounded anchor support into this round
     * so stray unrelated relation spray attenuates smoothly by fw->lambda while
     * active typed heads, prompt predicates, and firmware reading/taxonomic
     * relations preserve full multi-hop cohesion. */
    lp_idmap *carried_heads = (round >= 2) ? lp_idmap_new() : NULL;
    if (carried_heads) {
        for (int i = 0; i < m; i++) {
            if (chas_r[i] && !lat[i] && !lp_id_eq(&crels[i], &(lp_id){{0}}) &&
                !internal_head(st, &crels[i]))
                lp_idmap_put(carried_heads, &crels[i], NULL);
        }
    }
    for (int r = 0; r < nh; r++) {
        int s = h[r].src;
        if (!batch.rows[r].n) continue;
        const Endpoint rn=batch.rows[r];
        if (rn.n == 2 && (lp_id_eq(&keys[s], &st->handle) || lp_id_eq(&keys[s], &st->prompt))) continue;
        int other = batch.rows[r].other;
        if (other < 0 || lp_id_eq(&rn.to, &keys[s]) || lp_id_eq(&rn.to, &st->prompt) || lp_id_eq(&rn.to, &st->handle) || lp_id_eq(&rn.to, &vias[s]) || (hw && lp_highway_bank_of(hw, &rn.to, NULL))) continue;

        lp_id rel = rn.n >= 3 ? rn.relation : keys[s];
        /* An entity that collides with an ISO-639 code (e.g. "hot", "ice", "cat")
         * is a language tag only when traversed along a language/property edge,
         * never when realized as a lexicalized word or content relation target. */
        if (lang_list && lp_highway_slot(hw, lang_list, &rn.to) >= 0 &&
            (rn.property != 0 || is_language_rel(st, &rel))) continue;

        lp_path path=endpoint_path(h+r);
        int claim_inlang = 0, claim_foreign = 0;
        if (st->nlang > 0 && lang_list) {
            int check_lang_slots = (rn.property != 0 || is_language_rel(st, &rel) ||
                                    (st->lexical.np >= 3 && path.n == (size_t)st->lexical.np &&
                                     !is_lexical_sense_rel(st, &rel)));
            for (size_t lp = 0; check_lang_slots && lp < path.n; lp++) {
                if (lp == 0) continue;
                lp_id part=lp_path_id(path,lp);
                if (lp_highway_slot(hw, lang_list, &part) < 0) continue;
                int matched_l = 0;
                for (int y = 0; y < st->nlang && !matched_l; y++)
                    matched_l = lp_id_eq(&part, &st->lang[y]);
                if (matched_l) claim_inlang = 1;
                else claim_foreign = 1;
            }
            if (claim_foreign && !claim_inlang) continue;
        }
        int rdeg = (rn.n >= 3 && rn.rel_deg > 0) ? (int)rn.rel_deg : 1;
        int flip = fw->nnegate_relation && lp_path_middle_any(path,fw->id.negate_relation,fw->nnegate_relation);
        double lat_mul = is_lateral_hop_rel(st, &rel) ? fw->lambda : 1.0;
        double edge_c = batch.rows[r].confidence;
        double step_c = (cconf[s] > 0.0) ? lp_cond_series(cconf[s], edge_c) : edge_c;
        double src_fo = fo[s];
        Bits pred_sup = { 0 }, pred_nsup = { 0 };
        int has_pred_occ = lp_match_predicate_runs(st, tuple_packed(path), &pred_sup, &pred_nsup, &src_fo);
        /* A positional axis property bundle (e.g. `property fnlu axis:3:upos`,
         * [LU, lexeme, UPOS, breakBefore, headword]) carries a lexeme word at
         * position 1 rather than a named relation; matching the prompt's noun
         * there must never promote its trailing boolean flags into an answer. */
        if (rn.property > 0 && rn.property <= fw->nproperty / 2 && fw->slot[rn.property - 1].position > 0) {
            has_pred_occ = 0;
            pred_sup = (Bits){0};
            pred_nsup = (Bits){0};
        }
        if (!has_pred_occ && other == 0 && rn.n == 3 &&
            lp_property_edge(fw, hw, &rn.to, &rel, 3, 2, tuple_packed(path)) != 0)
            continue;
        double sw = batch.rows[r].weight;
        double conf = lp_cond_series(lp_cond_series(edge_c, sw), lp_cond_series(lat_mul, src_fo)) / (double)rdeg;
        if (carried_heads && !has_pred_occ && !is_gloss_rel(st, &rel) && !is_lexical_sense_rel(st, &rel) &&
            !is_attribute_predicate_rel(st, &rel) && !is_specialize_rel(st, &rel) && !is_generalize_rel(st, &rel) &&
            lp_idmap_find(carried_heads, &rel) < 0) {
            const Cell *peek_x = cell_find(fd, &rn.to);
            int merges_multi = peek_x && (bit_count_and(&peek_x->support, &LAYER_ANCHORS) >= 2 ||
                                          (bit_count_and(&peek_x->support, &LAYER_ANCHORS) > 0 &&
                                           bit_count_and(&sup[s], &LAYER_ANCHORS) > 0 &&
                                           bit_count_and(&peek_x->support, &sup[s]) == 0));
            if (!merges_multi) {
                conf = lp_cond_series(conf, fw->lambda);
                step_c = lp_cond_series(step_c, fw->lambda);
            }
        }
        int is_spec_edge = (can_spec && rn.n == 3 && !flip && h[r].matches > 0 &&
                            h[r].r.rating > LP_GLICKO_RATING && sw > 0 &&
                            spec_c[s] > 0.0 && is_highway_concept_id(hw, st, &rn.to) &&
                            ((other == 2 && is_specialize_rel(st, &rel)) ||
                             (other == 0 && is_generalize_rel(st, &rel))));
        int is_gen_edge = (can_spec && rn.n == 3 && !flip && h[r].matches > 0 &&
                           h[r].r.rating > LP_GLICKO_RATING && sw > 0 &&
                           gen_c[s] > 0.0 && is_highway_concept_id(hw, st, &rn.to) &&
                           ((other == 2 && is_generalize_rel(st, &rel)) ||
                            (other == 0 && is_specialize_rel(st, &rel))));
        if (spec_only[s]) is_spec_edge = 0;
        int is_spec_gloss_only = (spec_only[s] && !is_gen_edge &&
                                  rn.n == 3 && other == 2 && !flip &&
                                  spec_c[s] > 0.0 && is_gloss_rel(st, &rel) && !internal_head(st, &rel) &&
                                  h[r].matches > 0 && h[r].r.rating > LP_GLICKO_RATING && sw > 0);
        if (spec_only[s] && !is_gen_edge && !is_spec_gloss_only) continue;
        if (is_spec_gloss_only) {
            if (multi_anchor && !lp_program_anchors_coordinated(st, hw) && gloss_joins.n < 1024u) {
                int gcov = bit_count_and(&spec_sup[s], &LAYER_ANCHORS);
                if (gcov > 0 && gcov < total_layer_anc) {
                    lp_push(&gloss_joins, ((GlossJoin){
                        .src = keys[s], .claim = h[r].entity, .desc = rn.to,
                        .src_sup = spec_sup[s], .src_conf = spec_c[s], .edge_conf = edge_c, .is_cili = 1
                    }));
                }
            }
            continue;
        }
        int before = fd->n; Cell *x = cell(fd, &rn.to);
        int is_new = (fd->n > before);
        int spec_converged = 0;
        if (is_spec_edge || is_gen_edge) {
            Bits meet_sup = {0};
            double meet_conf = 0.0;
            int prev_lex_cov = bit_count_and(&x->lexical_support, &LAYER_ANCHORS);
            if (is_spec_edge) {
                Bits pspec = spec_sup[s];
                bit_intersect(st->pool, &pspec, &LAYER_ANCHORS);
                if (bit_any(&pspec)) {
                    int prev_sp = bit_count_and(&x->spec_support, &LAYER_ANCHORS);
                    double edge_sc = lp_cond_series(spec_c[s], lp_cond_series(edge_c, sw));
                    bit_union(st->pool, &x->spec_support, &pspec);
                    int new_sp = bit_count_and(&x->spec_support, &LAYER_ANCHORS);
                    if (new_sp > prev_sp) {
                        x->spec_conf = (prev_sp > 0 && x->spec_conf > 0.0)
                            ? lp_cond_series(x->spec_conf, edge_sc) : edge_sc;
                        x->spec_claim = h[r].entity;
                        if (!is_new && x->layer < round) { x->layer = round; fresh_n++; }
                    } else {
                        x->spec_conf = lp_cond_parallel(x->spec_conf, edge_sc);
                    }
                    if (new_sp >= 2 && x->spec_conf > 0.0) {
                        meet_sup = x->spec_support;
                        meet_conf = x->spec_conf;
                    }
                }
            }
            if (is_gen_edge) {
                Bits pgen = gen_sup[s];
                bit_intersect(st->pool, &pgen, &LAYER_ANCHORS);
                if (bit_any(&pgen)) {
                    int prev_gp = bit_count_and(&x->gen_support, &LAYER_ANCHORS);
                    double edge_gc = lp_cond_series(gen_c[s], lp_cond_series(edge_c, sw));
                    bit_union(st->pool, &x->gen_support, &pgen);
                    int new_gp = bit_count_and(&x->gen_support, &LAYER_ANCHORS);
                    if (new_gp > prev_gp) {
                        x->gen_conf = (prev_gp > 0 && x->gen_conf > 0.0)
                            ? lp_cond_series(x->gen_conf, edge_gc) : edge_gc;
                        x->gen_claim = h[r].entity;
                        if (!is_new && x->layer < round) { x->layer = round; fresh_n++; }
                    } else {
                        x->gen_conf = lp_cond_parallel(x->gen_conf, edge_gc);
                    }
                }
            }
            /* Directed taxonomic subsumption (gen(A) ∩ spec(B) => A <= B):
             * require disjoint anchor sets from upward generalization and
             * downward specialization so sibling pairs sharing a distant
             * common ancestor (gen ∩ gen) never falsely converge. */
            if (x->spec_conf > 0.0 && x->gen_conf > 0.0) {
                Bits comb = x->spec_support;
                bit_union(st->pool, &comb, &x->gen_support);
                int c_all = bit_count_and(&comb, &LAYER_ANCHORS);
                int c_sp = bit_count_and(&x->spec_support, &LAYER_ANCHORS);
                int c_gn = bit_count_and(&x->gen_support, &LAYER_ANCHORS);
                if (c_all >= 2 && c_all > c_sp && c_all > c_gn) {
                    double mconf = lp_cond_series(x->spec_conf, x->gen_conf);
                    if (c_all > bit_count_and(&meet_sup, &LAYER_ANCHORS) ||
                        (c_all == bit_count_and(&meet_sup, &LAYER_ANCHORS) && mconf > meet_conf)) {
                        meet_sup = comb;
                        meet_conf = mconf;
                    }
                }
            }
            int meet_n = bit_count_and(&meet_sup, &LAYER_ANCHORS);
            if (meet_n >= 2 && meet_conf > 0.0) {
                spec_converged = 1;
                if (meet_n > prev_lex_cov || (meet_n == prev_lex_cov && meet_conf > x->lexical_conf)) {
                    x->lexical_support = meet_sup;
                    x->lexical_conf = meet_conf;
                    x->origin_claim = h[r].entity;
                    x->origin_sense = (lp_id){{0}};
                }
                x->lateral_hop = 0;
                x->onward = ROUTE_OPEN;
                bit_union(st->pool, &x->direct_support, &meet_sup);
                bit_union(st->pool, &x->support, &meet_sup);
                if (!x->has_r || meet_n > prev_lex_cov || meet_conf > x->chain_conf) {
                    x->r = h[r].r; x->has_r = 1; x->via = keys[s]; x->rel = rel; x->claim_id = h[r].entity;
                }
                if (meet_conf > x->chain_conf) x->chain_conf = meet_conf;
            }
            if (spec_only[s]) {
                if (is_new) { x->layer = round; x->lateral_hop = spec_converged ? 0 : 1; fresh_n++; }
                x->force = lp_cond_parallel(x->force, conf);
                x->routes[R_LAYER]++;
                continue;
            }
        }
        int first_claim = (!x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER] && !x->routes[R_SCAN] && !x->routes[R_DISCOURSE]);
        int is_sense_edge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel));
        int is_gloss_subj = (rn.n >= 3 && other == 0 && is_gloss_rel(st, &rel));
        int is_resp_obj = 0;
        if (cseg[s] && rn.n == 3 && other == 2 && !flip && h[r].matches > 0 &&
            h[r].r.rating > LP_GLICKO_RATING && sw > 0 && fw->nresponse_predicate > 0) {
            int n_anc_all = bit_count_and(&LAYER_ANCHORS, &LAYER_ANCHORS);
            if (n_anc_all >= 2 && bit_count_and(&dsup[s], &LAYER_ANCHORS) >= n_anc_all) {
                for (int ri = 0; ri < fw->nresponse_predicate && !is_resp_obj; ri++)
                    is_resp_obj = lp_id_eq(&rel, &fw->id.response_rel[ri]);
                if (is_resp_obj && !segment_matches_prompt_half(st, &keys[s]))
                    is_resp_obj = 0;
            }
        }
        if ((is_sense_edge && other == rn.n - 1) || is_gloss_subj) x->bridge = 1;
        else if (is_sense_edge && other == 0) x->bridge = 0;

        /* Prevent unattested bag-of-words prose containers (cseg[s]) from leaking multi-anchor direct_support
         * across unrelated post metadata ([post, source, "Stormfront"]); allow only definitional subjects (is_gloss_subj),
         * full-anchor conversational response contexts (is_resp_obj), or explicitly requested prompt predicates (has_pred_occ). */
        int unattested_seg_hop = (cseg[s] && !is_gloss_subj && !is_resp_obj && !has_pred_occ);

        if (fw->nactivity && is_gloss_subj && rn.n == 3 && !flip && !lat[s] &&
            h[r].matches > 0 && h[r].r.rating > LP_GLICKO_RATING && sw > 0 &&
            bit_count_and(&dsup[s], &LAYER_ANCHORS) >= 2 && is_highway_concept_id(hw, st, &x->id)) {
            Description d = {x->id,h[r].entity,keys[s],lp_cond_series(edge_c,sw)};
            lp_push(&descriptions,d);
        }
        int prev_anc = is_new ? 0 : bit_count_and(&x->support, &LAYER_ANCHORS);
        int prev_danc = is_new ? 0 : bit_count_and(&x->direct_support, &LAYER_ANCHORS);
        int prev_lat = (is_new || first_claim) ? 1 : x->lateral_hop;
        if (is_new) { x->layer = round; fresh_n++; }
        else if (first_claim) x->layer = round;
        x->force = lp_cond_parallel(x->force, conf); x->routes[R_LAYER]++;
        Bits prop_sup = sup[s], prop_nsup = nsup[s], prop_dsup = dsup[s];
        if (unattested_seg_hop) memset(&prop_dsup, 0, sizeof prop_dsup);
        if (has_pred_occ) {
            bit_union(st->pool, &prop_sup, &pred_sup);
            bit_union(st->pool, &prop_nsup, &pred_nsup);
            bit_union(st->pool, &prop_dsup, &pred_sup);
        }
        if (bit_count_and(&prop_sup, &LAYER_ANCHORS) > 0) {
            bit_intersect(st->pool, &prop_sup, &LAYER_ANCHORS);
        }
        if (bit_count_and(&prop_nsup, &LAYER_ANCHORS) > 0) {
            bit_intersect(st->pool, &prop_nsup, &LAYER_ANCHORS);
        }
        if (bit_count_and(&prop_dsup, &LAYER_ANCHORS) > 0) {
            bit_intersect(st->pool, &prop_dsup, &LAYER_ANCHORS);
        }
        int active_flip = flip && bit_count_and(&prop_nsup, &LAYER_ANCHORS) > 0;
        int sense_realize = (is_sense_edge && other == 0 && cbridge[s] && chas_ev[s] && !flip &&
                             h[r].matches > 0 && h[r].r.rating > LP_GLICKO_RATING && sw > 0);
        if (sense_realize && st->nlang > 0 && st->rd && st->lexical.np >= 3 &&
            st->lexical.lang >= 0 && st->lexical.lang < st->lexical.np) {
            lp_id sl = {{0}};
            int lang_ok = 0;
            if (reader_field(st->rd, &keys[s], (size_t)st->lexical.np, (size_t)st->lexical.lang, &sl)) {
                for (int y = 0; y < st->nlang && !lang_ok; y++)
                    lang_ok = lp_id_eq(&sl, &st->lang[y]);
            }
            if (!lang_ok) sense_realize = 0;
        }
        int nary_sibling_spray = (rn.n >= 4 && (other!=0) && !lp_id_eq(&rn.relation, &vias[s]));
        int forward_bridge_member = (rn.n == 2 && cbridge[s] && other == 1);
        int sibling_gloss_bounce = is_gloss_rel(st, &crels[s]) && is_gloss_rel(st, &rel);
        int edge_lat = (spec_converged || sense_realize) ? 0 : (lat[s] || unattested_seg_hop || sibling_gloss_bounce || (rn.n == 2 && !forward_bridge_member) || nary_sibling_spray || (!active_flip && is_lateral_hop_rel(st, &rel)) || (is_sense_edge && other == 0));
        int unanchored_pred = 0;
        if (rn.n >= 3 && lp_id_eq(&keys[s], &rel)) {
            Bits other_anc = sup[s];
            bit_clear(st->pool, &other_anc, &pred_sup);
            if (!bit_count_and(&other_anc, &LAYER_ANCHORS)) unanchored_pred = 1;
        }
        int was_property=x->onward==ROUTE_PROPERTY;
        lp_note_onward(x,edge_lat,rn.property);
        if (!unanchored_pred && (!rn.property || has_pred_occ))
            note_run_evidence(st, x, h[r].entity, keys[s], rel, edge_lat, has_pred_occ, step_c, tuple_packed(path));
        /* General multi-hop concept/chain predicate composition: when an attested
         * non-lateral source cell (lexical concept or earlier claim target) crosses
         * a prompt-matched predicate relation [source, rel_in_prompt, target],
         * compose the source's attested anchor support with pred_sup on target. */
        if (!edge_lat && !flip && has_pred_occ && !internal_head(st, &rel) &&
            h[r].matches > 0 && h[r].r.rating > LP_GLICKO_RATING && sw > 0 &&
            (clex_conf[s] > 0.0 || chas_ev[s])) {
            int lc_n = clex_conf[s] > 0.0 ? bit_count_and(&clex_sup[s], &LAYER_ANCHORS) : 0;
            int ev_n = chas_ev[s] ? bit_count_and(&cev_sup[s], &LAYER_ANCHORS) : 0;
            Bits src_s = (ev_n > lc_n || (ev_n == lc_n && cev_conf[s] > clex_conf[s])) ? cev_sup[s] : clex_sup[s];
            double src_c = (ev_n > lc_n || (ev_n == lc_n && cev_conf[s] > clex_conf[s])) ? cev_conf[s] : clex_conf[s];
            lp_id src_cl = (ev_n > lc_n || (ev_n == lc_n && cev_conf[s] > clex_conf[s])) ? cev_claim[s] : clex_claim[s];
            Bits comb = src_s;
            bit_union(st->pool, &comb, &pred_sup);
            if (src_c > 0.0 && bit_count_and(&comb, &LAYER_ANCHORS) > bit_count_and(&pred_sup, &LAYER_ANCHORS)) {
                double cconf_chain = lp_cond_series(src_c, edge_c);
                if (retain_tuple_support(st, x, h[r].entity, 1, cconf_chain, comb)) {
                    x->binding_claim = src_cl;
                    bit_union(st->pool, &x->direct_support, &comb);
                    bit_union(st->pool, &x->support, &comb);
                }
            }
        }
        if (active_flip && !edge_lat && h[r].matches > 0 && h[r].r.rating > LP_GLICKO_RATING &&
            sw > 0 && step_c > 0.0 && !internal_head(st, &rel)) {
            if (retain_tuple_support(st, x, h[r].entity, has_pred_occ, step_c, prop_nsup) && cbridge[s])
                x->bridge = 1;
        } else if (sense_realize) {
            double rconf = lp_cond_series(cev_conf[s], edge_c);
            if (retain_tuple_support(st, x, h[r].entity, 0, rconf, cev_sup[s])) {
                x->binding_claim = cev_claim[s];
                x->lexical_to = keys[s];
                x->inlang = 1;
            }
        } else if (is_resp_obj) {
            double rconf = lp_cond_series(edge_c, fo[s] > 0.0 ? lp_clamp01(fo[s]) : fw->lambda);
            if (retain_tuple_support(st, x, h[r].entity, 0, rconf, dsup[s])) {
                x->inlang = 1;
            }
        }
        if (!edge_lat && !flip && rn.n == 3 && other == 2 && h[r].matches>0 &&
            h[r].r.rating>LP_GLICKO_RATING && sw>0 &&
            is_gloss_rel(st, &rel) && !internal_head(st, &rel)) {
            project_evidence(st, fd, x, cell_find(fd, &keys[s]), h[r].entity, (lp_id){{0}}, edge_c);
            /* Queue concept/entity ∩ description/gloss convergence when source X covers
             * a strict subset of open anchors (e.g. spec(canine)->i46360 + gloss("domesticated"),
             * or Q49124({Cambridge,college}) + definition("women's college in Cambridge, Massachusetts")). */
            if (multi_anchor && !lp_program_anchors_coordinated(st, hw) && gloss_joins.n < 1024u) {
                int s_cili = is_highway_concept_id(hw, st, &keys[s]);
                Bits gsup = {0}; double gconf = 0.0;
                if (s_cili && (round >= 2 || lat[s]) && spec_c[s] > 0.0 && bit_count_and(&spec_sup[s], &LAYER_ANCHORS) > 0) {
                    gsup = spec_sup[s]; gconf = spec_c[s];
                } else if (chas_ev[s] && bit_count_and(&cev_sup[s], &LAYER_ANCHORS) > 0) {
                    gsup = cev_sup[s]; gconf = cev_conf[s];
                } else if (clabel_orig[s] == 1 && clabel_conf[s] > 0.0 && bit_count_and(&clabel_sup[s], &LAYER_ANCHORS) > 0) {
                    gsup = clabel_sup[s]; gconf = clabel_conf[s];
                }
                int gcov = bit_count_and(&gsup, &LAYER_ANCHORS);
                if (gcov > 0 && gcov < total_layer_anc && gconf > 0.0) {
                    lp_push(&gloss_joins, ((GlossJoin){
                        .src = keys[s], .claim = h[r].entity, .desc = rn.to,
                        .src_sup = gsup, .src_conf = gconf, .edge_conf = edge_c, .is_cili = s_cili
                    }));
                }
            }
        }
        /* Unified catalog/entity multi-anchor convergence inside LAYER:
         * 1. Statement [S, P, O] where P matches a disjoint-anchor label_origin cell in fd
         *    (e.g. [Q41567(Hamlet), P50(author), Q692], [Q142(France), P37(official language), Q150]).
         * 2. Conjunctive statement intersection where two distinct attested claims from
         *    disjoint anchor sets land on the same target entity X
         *    (e.g. [Q49124, P131, Q49111(Cambridge)] ∩ [Q49124, P31, Q189004(college)]). */
        int cat_converged = 0;
        if (!flip && rn.n == 3 && !rn.property && !internal_head(st, &rel) &&
            !is_label_pred_rel(st, &rel) && !is_language_rel(st, &rel) && !is_gloss_rel(st, &rel) &&
            h[r].r.rating > LP_GLICKO_RATING && sw > 0 && edge_c > 0.0 &&
            (clabel_orig[s] > 0 || chas_ev[s])) {
            Bits src_cat_sup = {0}; double src_cat_conf = 0.0; lp_id src_cat_claim = {{0}};
            if (clabel_orig[s] == 2 && chas_ev[s] && bit_count_and(&cev_sup[s], &LAYER_ANCHORS) >= 2) {
                src_cat_sup = cev_sup[s]; src_cat_conf = cev_conf[s]; src_cat_claim = cev_claim[s];
            } else if (clabel_orig[s] == 1 && clabel_conf[s] > 0.0 && bit_count_and(&clabel_sup[s], &LAYER_ANCHORS) > 0) {
                src_cat_sup = clabel_sup[s]; src_cat_conf = clabel_conf[s]; src_cat_claim = clabel_claim[s];
            }
            if (src_cat_conf > 0.0 && bit_count_and(&src_cat_sup, &LAYER_ANCHORS) > 0) {
                const Cell *pred_c = cell_find(fd, &rel);
                if (pred_c && pred_c->label_origin == 1 && pred_c->label_conf > 0.0 &&
                    (!pred_c->label_indirect || other == 2) &&
                    bit_count_and(&pred_c->label_support, &LAYER_ANCHORS) > 0 &&
                    bit_count_and(&src_cat_sup, &pred_c->label_support) == 0) {
                    Bits comb = src_cat_sup;
                    bit_union(st->pool, &comb, &pred_c->label_support);
                    double jconf = cbrt(lp_clamp01(src_cat_conf) * lp_clamp01(pred_c->label_conf) * lp_clamp01(edge_c));
                    if (other == 2) jconf = lp_cond_parallel(jconf, 0.01 * jconf);
                    /* If x already holds a distinct attested claim covering another disjoint
                     * anchor subset, conjunctively merge both statements on x and combine
                     * independent corroborating statements in parallel. */
                    if (x->evidence_conf > 0.0 && !lp_id_eq(&x->evidence, &h[r].entity) &&
                        bit_count_and(&comb, &LAYER_ANCHORS) > bit_count_and(&x->evidence_support, &comb)) {
                        Bits merged = x->evidence_support;
                        bit_union(st->pool, &merged, &comb);
                        if (bit_count_and(&merged, &LAYER_ANCHORS) > bit_count_and(&comb, &LAYER_ANCHORS)) {
                            comb = merged;
                            jconf = lp_cond_parallel(x->evidence_conf, jconf);
                        }
                    }
                    cat_converged = 1;
                    if (retain_tuple_support(st, x, h[r].entity, 1, jconf, comb)) {
                        x->binding_claim = src_cat_claim;
                        if (!x->label_origin) x->label_origin = 2;
                        x->lateral_hop = 0; x->onward = ROUTE_OPEN;
                        bit_union(st->pool, &x->direct_support, &comb);
                        bit_union(st->pool, &x->support, &comb);
                        if (x->layer < round) { x->layer = round; fresh_n++; }
                    }
                } else if (clabel_orig[s] == 1 && other == 0 && !lp_id_eq(&x->id, &rel)) {
                    /* Reverse entity constraint [X, P, label_origin]: converge two
                     * independent attested constraints landing on X. */
                    double step_cc = sqrt(lp_clamp01(src_cat_conf) * lp_clamp01(edge_c));
                    if (x->evidence_conf > 0.0 && !lp_id_eq(&x->evidence, &h[r].entity) &&
                        bit_count_and(&src_cat_sup, &LAYER_ANCHORS) > bit_count_and(&x->evidence_support, &src_cat_sup)) {
                        Bits merged = x->evidence_support;
                        bit_union(st->pool, &merged, &src_cat_sup);
                        double mconf = lp_cond_parallel(x->evidence_conf, step_cc);
                        cat_converged = 1;
                        if (retain_tuple_support(st, x, h[r].entity, 0, mconf, merged)) {
                            x->binding_claim = src_cat_claim;
                            if (!x->label_origin) x->label_origin = 2;
                            x->lateral_hop = 0; x->onward = ROUTE_OPEN;
                            bit_union(st->pool, &x->direct_support, &merged);
                            bit_union(st->pool, &x->support, &merged);
                            if (x->layer < round) { x->layer = round; fresh_n++; }
                        }
                    } else if (total_layer_anc >= 2 && !(x->evidence_conf > 0.0)) {
                        cat_converged = 1;
                        if (retain_tuple_support(st, x, h[r].entity, 0, step_cc, src_cat_sup)) {
                            x->binding_claim = src_cat_claim;
                            if (!x->label_origin) x->label_origin = 2;
                            x->lateral_hop = 0; x->onward = ROUTE_OPEN;
                            bit_union(st->pool, &x->direct_support, &src_cat_sup);
                            bit_union(st->pool, &x->support, &src_cat_sup);
                        }
                    }
                }
            }
        }
        /* Accumulate lossless lexfile/wnframe bitsets onto source cell directly from
         * observed claims via 0-ms tier0.highway bank lookup (multi-frame verbs can
         * carry up to 7 simultaneous wnframe slots). */
        if (hw && (lf_bank || wf_bank) && !flip && h[r].matches > 0 && lp_confidence(&h[r].r, fw->k) > 0.0) {
            int32_t bslot = -1;
            const lp_bank *tbk = lp_highway_bank_of(hw, &rn.to, &bslot);
            if (tbk && bslot >= 0 && bslot < 64) {
                Cell *sc_bank = cell_find(fd, &keys[s]);
                if (tbk == lf_bank) {
                    clf_bits[s] |= (UINT64_C(1) << bslot);
                    if (sc_bank) sc_bank->lexfile_bits |= (UINT64_C(1) << bslot);
                } else if (tbk == wf_bank) {
                    cwf_bits[s] |= (UINT64_C(1) << bslot);
                    if (sc_bank) sc_bank->wnframe_bits |= (UINT64_C(1) << bslot);
                }
            }
        }
        /* Highway-mask domain alignment (O(1) bitwise check on observed lexfile/wnframe
         * bitsets): when source and target both carry disjoint lexfile or wnframe sets,
         * attenuate cross-domain hops by (1 - fw->domain_penalty). */
        {
            uint64_t xlf = x->lexfile_bits;
            uint64_t xwf = x->wnframe_bits;
            if (x->has_mask && hw) {
                if (lf_bank) { int lfs = lp_mask_get(x->mask, lf_bank); if (lfs >= 0 && lfs < 64) xlf |= (UINT64_C(1) << lfs); }
                if (wf_bank) { int wfs = lp_mask_get(x->mask, wf_bank); if (wfs >= 0 && wfs < 64) xwf |= (UINT64_C(1) << wfs); }
            }
            if ((clf_bits[s] && xlf && !(clf_bits[s] & xlf)) ||
                (cwf_bits[s] && xwf && !(cwf_bits[s] & xwf))) {
                double keep_dom = lp_clamp01(1.0 - fw->domain_penalty);
                conf = lp_cond_series(conf, keep_dom);
                step_c = lp_cond_series(step_c, keep_dom);
            }
        }
        if (cat_converged) edge_lat = 0;
        if (is_new || first_claim) x->lateral_hop = edge_lat;
        else if (!edge_lat) x->lateral_hop = 0;
        if (flip) {
            bit_union(st->pool, &x->support, &prop_nsup);
            if (!internal_head(st, &rel)) bit_union(st->pool, &x->neg_support, &prop_sup);
        } else {
            if (is_new || first_claim || !edge_lat || x->lateral_hop) bit_union(st->pool, &x->support, &prop_sup);
            if (!internal_head(st, &rel)) bit_union(st->pool, &x->neg_support, &prop_nsup);
        }
        if (!edge_lat) {
            Bits cand_ds = flip ? prop_nsup : prop_dsup;
            int new_da = bit_count_and(&cand_ds, &LAYER_ANCHORS);
            int cur_da = bit_count_and(&x->direct_support, &LAYER_ANCHORS);
            int new_do = bit_count_and(&cand_ds, &st->open);
            int cur_do = bit_count_and(&x->direct_support, &st->open);
            if (has_pred_occ) {
                bit_union(st->pool, &x->direct_support, &cand_ds);
            } else if (new_da > cur_da ||
                       (new_da == cur_da && (new_do > cur_do ||
                        (new_do == cur_do && new_da > 0 && step_c > x->chain_conf))) ||
                       cur_da == 0) {
                x->direct_support = cand_ds;
            }
        }
        if (!is_new && x->layer < round &&
            (bit_count_and(&x->support, &LAYER_ANCHORS) > prev_anc ||
             bit_count_and(&x->direct_support, &LAYER_ANCHORS) > prev_danc ||
             (prev_lat && !x->lateral_hop) || (was_property && x->onward==ROUTE_OPEN))) {
            x->layer = round;
            fresh_n++;
        }
        if (!edge_lat) cell_note_head(x,&rel);
        if (heads_out) {
            bool f; HeadStat *hs = lp_idmap_at(heads_out, lp_idmap_put(heads_out, &rel, &f));
            if (f) memset(hs, 0, sizeof *hs);
            hs->strands++; hs->force = lp_cond_parallel(hs->force, conf);
            bit_union(st->pool, &hs->support, &prop_sup);
            bit_union(st->pool, &hs->support, &prop_nsup);
        }
        if (!x->has_r || bit_count_and(&prop_sup, &LAYER_ANCHORS) > prev_anc || step_c > x->chain_conf) {
            x->r = h[r].r; x->has_r = 1; x->via = keys[s]; x->rel = rel; x->claim_id = h[r].entity;
        }
        if (step_c > x->chain_conf) x->chain_conf = step_c;
        if (fw->order_witness && is_gloss_rel(st, &rel) && rdeg >= 2) {
            lp_reserve((void **)&gloss_ord,&gloss_cap,(size_t)ngloss_ord+1,sizeof *gloss_ord);
            gloss_ord[ngloss_ord++] = (GlossOrd){ h[r].entity, keys[s], rn.to };
        }
        if (claim_inlang) x->inlang = 1;
        double arg_share = rn.n > 2 ? (conf / (double)(rn.n - 2)) : conf;
        /* Only interior arguments beyond the predicate can contribute.
         * Skip an entire excluded run. For admitted repeats apply the same
         * ordered force and route updates without allocating a flat tuple. */
        size_t ordinal=0;
        for (size_t vertex=0; vertex<path.n; vertex++) {
            size_t begin=ordinal;
            ordinal+=lp_path_run(path,vertex);
            if (ordinal<=2 || begin+1>=(size_t)rn.n) continue;
            lp_id arg=lp_path_id(path,vertex);
            if (lp_id_eq(&arg, &keys[s]) || lp_id_eq(&arg, &st->prompt)) continue;
            if ((hw && lp_highway_bank_of(hw, &arg, NULL)) ||
                (lang_list && lp_highway_slot(hw, lang_list, &arg) >= 0 &&
                 (rn.property != 0 || is_language_rel(st, &rel)))) continue;
            for (size_t p=begin<2 ? 2 : begin; p<ordinal && p+1<(size_t)rn.n; p++) {
                int before2 = fd->n; Cell *xa = cell(fd, &arg);
                int is_new_xa = (fd->n > before2);
                int first_claim_xa = (!xa->has_r && !xa->routes[R_CLAIM] && !xa->routes[R_LAYER] && !xa->routes[R_SCAN] && !xa->routes[R_DISCOURSE]);
                if (is_new_xa) { xa->layer = round; xa->lateral_hop = edge_lat; fresh_n++; }
                else if (first_claim_xa) { xa->layer = round; xa->lateral_hop = edge_lat; }
                else if (!edge_lat) xa->lateral_hop = 0;
                lp_id subject=lp_path_id(path,0);
                int prop_xa=lp_property_edge(fw,hw,&subject,&rel,rn.n,(int)p,tuple_packed(path));
                lp_note_onward(xa,edge_lat,prop_xa);
                xa->force = lp_cond_parallel(xa->force, arg_share); xa->routes[R_LAYER]++;
                if (flip) {
                    bit_union(st->pool, &xa->support, &prop_nsup);
                    if (!internal_head(st, &rel)) bit_union(st->pool, &xa->neg_support, &prop_sup);
                } else {
                    if (is_new_xa || first_claim_xa || !edge_lat || xa->lateral_hop) bit_union(st->pool, &xa->support, &prop_sup);
                    if (!internal_head(st, &rel)) bit_union(st->pool, &xa->neg_support, &prop_nsup);
                }
                if (!edge_lat) {
                    Bits cand_ds = flip ? prop_nsup : prop_dsup;
                    int new_da = bit_count_and(&cand_ds, &LAYER_ANCHORS);
                    int cur_da = bit_count_and(&xa->direct_support, &LAYER_ANCHORS);
                    if (has_pred_occ) {
                        bit_union(st->pool, &xa->direct_support, &cand_ds);
                    } else if (new_da > cur_da || (new_da == cur_da && new_da > 0 && step_c > xa->chain_conf) || cur_da == 0) {
                        xa->direct_support = cand_ds;
                    }
                }
                if (!prop_xa || has_pred_occ)
                    note_run_evidence(st, xa, h[r].entity, keys[s], rel, edge_lat, has_pred_occ, step_c, tuple_packed(path));
                if (!xa->has_r) { xa->r = h[r].r; xa->has_r = 1; xa->via = keys[s]; xa->rel = rel; xa->claim_id = h[r].entity; }
                if (step_c > xa->chain_conf) xa->chain_conf = step_c;
            }
        }
    }

    lp_idmap_free(carried_heads);
    release_endpoints(&batch);
    release_endpoint_rows(&wave);
    if (descriptions.n) lp_program_activities(st, fd, hw, LAYER_ANCHORS, descriptions.v, descriptions.n);
    lp_vec_free(&descriptions);

    if (fw->order_witness && ngloss_ord >= 2 && st->pg && require_probes(st,1)) {
        lp_id *gclaims=lp_alloc(sizeof *gclaims*(size_t)ngloss_ord);
        for (int k = 0; k < ngloss_ord; k++) gclaims[k] = gloss_ord[k].claim;
        int ngh = 0;
        Hold *gh=holds_both_obs_scoped(st->pg,gclaims,ngloss_ord,NULL,-1,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,&ngh);
        lp_free(gclaims);
        st->trips++; st->work.db_probes++;
        /* Measure witness definition order strictly within each individual record
         * (keyed by record entity ID), never across distinct witness records whose
         * headers place their first definition at different offsets (e.g. an OMW
         * record at offset 3 vs an OEWN record with lexname at offset 4). */
        uint64_t *grank=lp_zalloc((size_t)ngloss_ord*sizeof *grank);
        uint64_t *rec_place=lp_zalloc((size_t)(ngh ? ngh : 1)*sizeof *rec_place);
        lp_idmap *rec_min=lp_idmap_sized(sizeof(uint64_t));
        for (int j=0;j<ngh;j++) {
            int k=gh[j].src;
            if (k<0 || k>=ngloss_ord || gh[j].claim) continue;
            uint64_t place=lp_program_record_place(gh+j,&gloss_ord[k].subj,&gloss_ord[k].claim);
            if (!place) continue;
            rec_place[j]=place;
            bool fresh=false;
            uint64_t *first=lp_idmap_get(rec_min,&gh[j].entity,&fresh);
            if (fresh || !*first || place<*first) *first=place;
        }
        for (int j=0;j<ngh;j++) {
            if (!rec_place[j]) continue;
            int k=gh[j].src;
            const uint64_t *min_p=lp_idmap_lookup(rec_min,&gh[j].entity);
            if (!min_p || !*min_p || rec_place[j]<*min_p) continue;
            uint64_t rel_rank=1u + (rec_place[j] - *min_p);
            if (!grank[k] || rel_rank<grank[k]) grank[k]=rel_rank;
        }
        holds_free(gh,ngh);
        lp_free(rec_place);
        lp_idmap_free(rec_min);
        for (int k=0;k<ngloss_ord;k++) {
            if (!grank[k]) continue;
            Cell *gx = cell_find(fd, &gloss_ord[k].target);
            if (gx) {
                uint64_t rel_rank = grank[k];
                if (!gx->best_pos || rel_rank < gx->best_pos) gx->best_pos = rel_rank;
                if (rel_rank > 1) {
                    double decay = 1.0 / (double)rel_rank;
                    gx->force = lp_cond_series(gx->force, decay);
                    gx->chain_conf = lp_cond_series(gx->chain_conf, decay);
                }
            }
        }
        lp_free(grank);
    }
    lp_free(gloss_ord);

    /* General Concept/Entity ∩ Description/Gloss convergence:
     * When a partial-anchor CILI concept (e.g. spec(canine)->i46360) or catalog
     * entity (e.g. Q49124 covering {Cambridge, college}) has an attested English/
     * prompt-language gloss/definition whose Plane-2 trajectory contains uncovered
     * open prompt anchors (e.g. "domesticated", "women's", "Massachusetts"),
     * converge A_1 ∪ A_2 directly onto X before unified lexical & label realization! */
    int gloss_has_full_ans = 0;
    if (gloss_joins.n > 0 && total_layer_anc > 0) {
        for (int z = 0; z < fd->n && !gloss_has_full_ans; z++) {
            const Cell *cx = &fd->c[z];
            if (!cx->lateral_hop && !cx->bridge && cx->evidence_conf > 0.0 &&
                !lp_id_eq(&cx->evidence, &(lp_id){{0}}) &&
                bit_count_and(&cx->evidence_support, &LAYER_ANCHORS) >= total_layer_anc &&
                lp_program_is_realizable_answer_cell(st, hw, cx))
                gloss_has_full_ans = 1;
        }
    }
    if (gloss_joins.n > 0 && !gloss_has_full_ans && st->rd && !envelope_hit(st)) {
        Ids dpre = {0};
        for (size_t i = 0; i < gloss_joins.n; i++) lp_push(&dpre, gloss_joins.v[i].desc);
        {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch_direct(st->rd, dpre.v, dpre.n);
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
        }
        lp_vec_free(&dpre);

        lp_id *text_ids = lp_alloc(gloss_joins.n * sizeof *text_ids);
        uint8_t *text_ok = lp_zalloc(gloss_joins.n);
        Ids tpre = {0};
        for (size_t i = 0; i < gloss_joins.n; i++) {
            lp_id d = gloss_joins.v[i].desc;
            lp_id parts[3];
            size_t np = reader_parts(st->rd, &d, parts, 3);
            if (np == 2 && (reader_is_tuple(st->rd, &d) ||
                            (lang_list && lp_highway_slot(hw, lang_list, &parts[0]) >= 0))) {
                /* Language-tagged definition tuple [lang, text]: require lang in st->lang
                 * (rejecting regional tags like be-tarask, zh-hant, etc.). */
                int lang_ok = (st->nlang == 0);
                for (int y = 0; y < st->nlang && !lang_ok; y++)
                    lang_ok = lp_id_eq(&parts[0], &st->lang[y]);
                if (!lang_ok) continue;
                text_ids[i] = parts[1];
                text_ok[i] = 1;
                lp_push(&tpre, parts[1]);
            } else {
                text_ids[i] = d;
                text_ok[i] = 1;
                lp_push(&tpre, d);
            }
        }
        if (tpre.n > 0) {
            uint64_t r0 = reader_trips(st->rd);
            reader_prefetch(st->rd, tpre.v, tpre.n, 256);
            uint64_t rt = reader_trips(st->rd) - r0;
            st->trips += rt; st->work.db_probes += rt;
        }
        lp_vec_free(&tpre);

        for (size_t i = 0; i < gloss_joins.n; i++) {
            if (!text_ok[i]) continue;
            const GlossJoin *gj = &gloss_joins.v[i];
            Bits found_occ = {0};
            const Cell *dc = cell_find(fd, &gj->desc);
            if (dc) bit_union(st->pool, &found_occ, &dc->support);
            if (!lp_id_eq(&text_ids[i], &gj->desc)) {
                const Cell *tc = cell_find(fd, &text_ids[i]);
                if (tc) bit_union(st->pool, &found_occ, &tc->support);
            }
            char *tx = reader_text(st->rd, &text_ids[i], 256);
            int *occ_pos = NULL;
            if (tx && *tx) {
                occ_pos = lp_alloc((size_t)(st->nocc > 0 ? st->nocc : 1) * sizeof *occ_pos);
                for (int oi = 0; oi < st->nocc; oi++) occ_pos[oi] = -1;
                PromptSegments gparts = {0}; PromptParents gnodes = {0}; Ref groot = {0};
                if (lp_program_text_parts(st->c, (const uint8_t *)tx, strlen(tx), 0, &groot, &gparts, &gnodes)) {
                    int tok_ord = 0;
                    for (size_t p = 0; p < gparts.n; p++) {
                        if (gparts.v[p].tier == 0) continue;
                        Bits seg_hit = {0};
                        const Bits *occ_hit = lp_idmap_lookup(st->occurrence_keys, &gparts.v[p].id);
                        if (occ_hit) bit_union(st->pool, &seg_hit, occ_hit);
                        if (st->forms) {
                            const Bits *f_hit = lp_idmap_lookup(st->forms, &gparts.v[p].id);
                            if (f_hit) bit_union(st->pool, &seg_hit, f_hit);
                        }
                        /* Also match lowercase surface form and pre-apostrophe stem
                         * (e.g. "women's" -> "women") against prompt occurrence_keys. */
                        if (!occ_hit && gparts.v[p].length > 0 && gparts.v[p].length < 120 &&
                            gparts.v[p].offset + gparts.v[p].length <= strlen(tx)) {
                            uint8_t low[256]; size_t nl = 0, stem_nl = 0;
                            const uint8_t *wb = (const uint8_t *)tx + gparts.v[p].offset;
                            for (size_t k = 0; k < gparts.v[p].length; ) {
                                uint32_t cp = 0;
                                if (!lp_utf8_next(wb, gparts.v[p].length, &k, &cp)) break;
                                if (!stem_nl && (cp == '\'' || cp == 0x2019u)) stem_nl = nl;
                                if (nl + 4 >= sizeof low) break;
                                nl += lp_utf8_put((uint32_t)u_tolower((UChar32)cp), low + nl);
                            }
                            if (nl > 0) {
                                lp_id lid = lp_text_decompose(st->c, low, nl, NULL, NULL).id;
                                const Bits *lhit = lp_idmap_lookup(st->occurrence_keys, &lid);
                                if (lhit) bit_union(st->pool, &seg_hit, lhit);
                                if (st->forms) {
                                    const Bits *flh = lp_idmap_lookup(st->forms, &lid);
                                    if (flh) bit_union(st->pool, &seg_hit, flh);
                                }
                            }
                            if (stem_nl > 0) {
                                lp_id sid = lp_text_decompose(st->c, low, stem_nl, NULL, NULL).id;
                                const Bits *shit = lp_idmap_lookup(st->occurrence_keys, &sid);
                                if (shit) bit_union(st->pool, &seg_hit, shit);
                                if (st->forms) {
                                    const Bits *fsh = lp_idmap_lookup(st->forms, &sid);
                                    if (fsh) bit_union(st->pool, &seg_hit, fsh);
                                }
                            }
                        }
                        if (bit_any(&seg_hit)) {
                            bit_union(st->pool, &found_occ, &seg_hit);
                            for (int w = 0; w < position_words(st); w++) {
                                for (uint64_t live = bit_word(&seg_hit, w); live; live &= live - 1) {
                                    int oi = 64 * w + __builtin_ctzll(live);
                                    if (oi < st->nocc && occ_pos[oi] < 0) occ_pos[oi] = tok_ord;
                                }
                            }
                        }
                        tok_ord++;
                    }
                }
                lp_vec_free(&gnodes); lp_vec_free(&gparts);
            }
            free(tx);

            /* Measure order concordance and excess gap across anchors matched inside
             * the description trajectory (continuous Plane-2 alignment using fw->lambda;
             * exact ordered adjacent phrases keep 1.0 while gapped or reversed matches
             * attenuate smoothly without hard-rejecting valid paraphrases). */
            double seq_align = 1.0;
            if (occ_pos) {
                int mocc[32], nm = 0;
                for (int oi = 0; oi < st->nocc && nm < 32; oi++) {
                    if (occ_pos[oi] >= 0 && bit_test(&LAYER_ANCHORS, oi)) mocc[nm++] = oi;
                }
                if (nm >= 2) {
                    int ordered_pairs = 0, total_pairs = 0;
                    double excess_sum = 0.0;
                    for (int a = 0; a < nm; a++) {
                        for (int b = a + 1; b < nm; b++) {
                            total_pairs++;
                            if (occ_pos[mocc[a]] < occ_pos[mocc[b]]) ordered_pairs++;
                        }
                        if (a + 1 < nm) {
                            int g_dist = abs(occ_pos[mocc[a + 1]] - occ_pos[mocc[a]]);
                            int p_words = 0;
                            for (int q = mocc[a] + 1; q <= mocc[a + 1]; q++) if (st->composed[q]) p_words++;
                            if (p_words < 1) p_words = 1;
                            if (g_dist > p_words) excess_sum += (double)(g_dist - p_words);
                        }
                    }
                    double mean_excess = excess_sum / (double)(nm - 1);
                    double gap_factor = 1.0 / (1.0 + mean_excess * st->fw->lambda);
                    double inv_frac = total_pairs > 0 ? (double)(total_pairs - ordered_pairs) / (double)total_pairs : 0.0;
                    double order_factor = 1.0 - inv_frac * st->fw->lambda;
                    seq_align = lp_cond_series(gap_factor, order_factor);
                }
                lp_free(occ_pos);
            }

            bit_intersect(st->pool, &found_occ, &LAYER_ANCHORS);
            bit_clear(st->pool, &found_occ, &gj->src_sup);
            if (!bit_any(&found_occ)) continue;

            Bits comb = gj->src_sup;
            bit_union(st->pool, &comb, &found_occ);
            int new_cov = bit_count_and(&comb, &LAYER_ANCHORS);
            if (new_cov <= bit_count_and(&gj->src_sup, &LAYER_ANCHORS)) continue;

            Cell *xc = cell_find(fd, &gj->src);
            if (!xc) continue;
            double jconf = lp_cond_series(lp_cond_series(gj->src_conf, gj->edge_conf), seq_align);
            if (gj->is_cili) {
                int prev_lc = bit_count_and(&xc->lexical_support, &LAYER_ANCHORS);
                if (new_cov > prev_lc || (new_cov == prev_lc && jconf > xc->lexical_conf)) {
                    xc->lexical_support = comb;
                    xc->lexical_conf = jconf;
                    xc->origin_claim = gj->claim;
                    xc->origin_sense = (lp_id){{0}};
                }
            }
            if (retain_tuple_support(st, xc, gj->claim, 0, jconf, comb)) {
                xc->lateral_hop = 0; xc->onward = ROUTE_OPEN;
                bit_union(st->pool, &xc->direct_support, &comb);
                bit_union(st->pool, &xc->support, &comb);
                fresh_n++;
            } else if (gj->is_cili) {
                xc->lateral_hop = 0; xc->onward = ROUTE_OPEN;
                bit_union(st->pool, &xc->direct_support, &comb);
                bit_union(st->pool, &xc->support, &comb);
                fresh_n++;
            }
        }
        lp_free(text_ids); lp_free(text_ok);
    }
    lp_vec_free(&gloss_joins);

    if (hw && st->nlang > 0 && st->lexical.np >= 3 &&
        st->lexical.concept >= 0 && st->lexical.concept < st->lexical.np &&
        st->lexical.lang >= 0 && st->lexical.lang < st->lexical.np) {
        size_t ccap = (size_t)m + (size_t)fd->n;
        lp_id *ckeys = malloc(sizeof(lp_id) * ccap);
        Bits *csup = malloc(sizeof(Bits) * ccap), *cdsup = malloc(sizeof(Bits) * ccap);
        double *cfo = malloc(sizeof(double) * ccap), *cccf = malloc(sizeof(double) * ccap);
        lp_rating *ccr = malloc(sizeof(lp_rating) * ccap);
        lp_id *ccid = malloc(sizeof(lp_id) * ccap);
        uint8_t *cchr = malloc(ccap);
        int nc = 0;
        lp_idmap *concepts=lp_idmap_new();
        for (int i = 0; i < m; i++) {
            if (lat[i] || !is_highway_concept_id(hw, st, &keys[i])) continue;
            if (use_slice && !bit_count_and(&sup[i], &LAYER_ANCHORS) && !bit_count_and(&dsup[i], &LAYER_ANCHORS)) continue;
            bool fresh; lp_idmap_put(concepts,&keys[i],&fresh);
            if (!fresh) continue;
            ckeys[nc] = keys[i]; csup[nc] = sup[i]; cdsup[nc] = dsup[i];
            cfo[nc] = fo[i]; cccf[nc] = cconf[i]; ccr[nc] = cr[i]; ccid[nc] = ccid_snap[i]; cchr[nc] = chas_r[i];
            nc++;
        }
        /* The round's inputs can still lead to navigation candidates.
         * For new terminal concepts, use the very same incoming testimony
         * project_evidence requires. Pooled route bits alone cannot license
         * a name. Keep those routes in the field for the other operators. */
        int navigation=nc;
        for (int z = 0; z < fd->n; z++) {
            const Cell *cx = &fd->c[z];
            if (!(cx->lexical_conf > 0.0) || bit_count_and(&cx->lexical_support, &st->open) < 2) continue;
            bool fresh; lp_idmap_put(concepts,&cx->id,&fresh);
            if (!fresh) continue;
            ckeys[nc] = cx->id; csup[nc] = cdsup[nc] = cx->lexical_support;
            cfo[nc] = cx->force; cccf[nc] = cx->lexical_conf; ccr[nc] = cx->r;
            ccid[nc] = cx->origin_claim; cchr[nc] = cx->has_r ? 1 : 0;
            nc++;
        }
        if (want_times && st->trace_out)
            fprintf(st->trace_out,"[TIME] layer[%d] field=%d lexical_inputs=%d additional_witnessed=%d\n",
                    round,fd->n,navigation,nc-navigation);
        if (nc > 0) {
            const lp_id *synset_words_rel = (fw->nsense_predicate > 1) ? &fw->id.sense_rel[1] : NULL;
            const lp_id *synonym_rel = (fw->nsense_predicate > 3) ? &fw->id.sense_rel[3] : NULL;
            double t_lx0=now();
            LexicalRows batch_lx=read_lexical_rows(st,ckeys,nc);
            LexicalRow *hlx=batch_lx.rows;
            int n=batch_lx.n;
            if (want_times && st->trace_out)
                fprintf(st->trace_out,"[TIME] layer[%d] lx_proj(nc=%d languages=%d)=%.1fms matched=%d\n",
                        round,nc,st->nlang,(now()-t_lx0)*1000.0,n);
            if (n>INT_MAX/3) { st->path_error=1; n=0; }
            if (n && require_probes(st,1)) {
                /* The three standings for every binding share the same
                 * scope. Resolve distinct claim IDs once for all languages. */
                size_t count=3u*(size_t)n;
                lp_id *st_ids=lp_alloc(count*sizeof *st_ids);
                lp_rating *st_rat=lp_alloc(count*sizeof *st_rat);
                int64_t *st_mat=lp_alloc(count*sizeof *st_mat);
                uint8_t *st_has=lp_alloc(count);
                for (int r=0;r<n;r++){
                    size_t at=(size_t)r*3;
                    st_ids[at]=hlx[r].entity;
                    lp_id w1[3]={hlx[r].word,st->lexical.sense,hlx[r].entity};
                    lp_id_compose(w1,3,st_ids+at+1);
                    if (synset_words_rel){
                        lp_id w2[3]={ckeys[hlx[r].src],*synset_words_rel,hlx[r].entity};
                        lp_id_compose(w2,3,st_ids+at+2);
                    } else st_ids[at+2]=hlx[r].entity;
                }
                standings_of_ids(st->pg,st_ids,(int)count,st->witness_scope,st->nwitness_scope,
                                 st->witness_scoped,st_rat,st_mat,st_has);
                st->trips++; st->work.db_probes++;
                /* Preserve per-language usage denominators and the former
                 * language/holder order for deterministic accumulation. */
                double *ci_tot_uses=lp_zalloc((size_t)nc*sizeof *ci_tot_uses);
                int *ci_cnt=lp_zalloc((size_t)nc*sizeof *ci_cnt);
                int start=0,end=0;
                for (int r=0;r<n;r++){
                    if (r==end) {
                        for (;start<r;start++) {
                            ci_cnt[hlx[start].src]=0;
                            ci_tot_uses[hlx[start].src]=0.0;
                        }
                        while (end<n && hlx[end].language==hlx[r].language){
                            int ci=hlx[end].src;
                            ci_cnt[ci]++;
                            if (st->lexical.has_usage && st_mat[3*end]>0)
                                ci_tot_uses[ci]+=(double)st_mat[3*end];
                            end++;
                        }
                    }
                    int ci=hlx[r].src;
                    size_t base=(size_t)r*3;
                    int64_t uses=st->lexical.has_usage ? st_mat[base] : 0;
                    const lp_id *word=&hlx[r].word;
                    if (lp_id_eq(word,&st->prompt) || lp_id_eq(word,&st->handle) ||
                        lp_idmap_find(st->occurrence_keys,word)>=0) continue;
                    int before_lx = fd->n;
                    Cell *lx_c = cell(fd, word);
                    int first_claim_lx = (!lx_c->has_r && !lx_c->routes[R_CLAIM] && !lx_c->routes[R_LAYER] && !lx_c->routes[R_SCAN] && !lx_c->routes[R_DISCOURSE]);
                    int is_new_lx = (fd->n > before_lx);
                    int single_anc_synonym = (round >= 1 && bit_count_and(&csup[ci], &LAYER_ANCHORS) < 2 &&
                                              (!synonym_rel || is_lateral_hop_rel(st, synonym_rel)));
                    if (single_anc_synonym) {
                        if (is_new_lx) fresh_n++;
                        if (is_new_lx || first_claim_lx) lx_c->layer = round;
                        if (!(lx_c->evidence_conf > 0.0) &&
                            (is_new_lx || first_claim_lx || lx_c->lateral_hop) &&
                            (!lx_c->has_r || !is_gloss_rel(st, &lx_c->rel)))
                            lx_c->lateral_hop = 1;
                    } else {
                        if (is_new_lx) fresh_n++;
                        if (is_new_lx || first_claim_lx) lx_c->layer = round;
                        lx_c->lateral_hop = 0;
                        cell_note_head(lx_c,&st->lexical.sense);
                    }
                    lx_c->inlang = 1;
                    double share = ci_tot_uses[ci] > 0.0
                        ? (((double)uses + 1.0) / (ci_tot_uses[ci] + (double)(ci_cnt[ci] > 0 ? ci_cnt[ci] : 1)))
                        : (1.0 / (double)(ci_cnt[ci] > 0 ? ci_cnt[ci] : 1));
                    double step_fo = lp_cond_series(single_anc_synonym ? fw->lambda : 1.0, lp_cond_series(cfo[ci], share));
                    lx_c->force = lp_cond_parallel(lx_c->force, step_fo);
                    if (uses > lx_c->best_uses) lx_c->best_uses = (int64_t)uses;
                    lx_c->routes[R_LAYER]++;
                    if (is_new_lx || first_claim_lx || !single_anc_synonym || lx_c->lateral_hop) {
                        Bits selected = csup[ci];
                        bit_intersect(st->pool, &selected, &LAYER_ANCHORS);
                        bit_union(st->pool, &lx_c->support, &selected);
                    }
                    if (!single_anc_synonym) {
                        Bits cand_ds = cdsup[ci];
                        bit_intersect(st->pool, &cand_ds, &LAYER_ANCHORS);
                        int new_da = bit_count_and(&cand_ds, &LAYER_ANCHORS);
                        int cur_da = bit_count_and(&lx_c->direct_support, &LAYER_ANCHORS);
                        if (new_da > cur_da || cur_da == 0) lx_c->direct_support = cand_ds;
                    }
                    int has_best = cchr[ci];
                    lp_rating best_r = ccr[ci];
                    lp_id best_cid = (cchr[ci] && !lp_id_eq(&ccid[ci], &(lp_id){{0}}))
                        ? ccid[ci]
                        : ((hlx[r].claim && st_has[base]) ? hlx[r].entity : (lp_id){{0}});
                    double lx_step_c = cccf[ci];
                    double row_hc = 0.0;
                    int row_has = 0;
                    for (size_t v = 0; v < 3u; v++) {
                        size_t si = base + v;
                        if (!st_has[si]) continue;
                        if (v > 0 && lp_id_eq(&st_ids[si], &st_ids[base])) continue;
                        double vc = lp_confidence(&st_rat[si], fw->k);
                        row_hc = row_has ? lp_cond_parallel(row_hc, vc) : vc;
                        row_has = 1;
                        if (!has_best || vc > lp_confidence(&best_r, fw->k) || lp_id_eq(&best_cid, &(lp_id){{0}})) {
                            if (!has_best || vc > lp_confidence(&best_r, fw->k)) best_r = st_rat[si];
                            best_cid = st_ids[si];
                            has_best = 1;
                        }
                    }
                    if (row_has) {
                        lx_step_c = cccf[ci] > 0.0 ? lp_cond_series(cccf[ci], row_hc) : row_hc;
                    }
                    /* Only the target's own attested sense licenses the
                     * surface. Concept membership or a route rating alone
                     * cannot supply an answer claim. */
                    const Cell *origin = cell_find(fd, &ckeys[ci]);
                    size_t target = base + 1u;
                    lp_id terminal[3] = {*word, st->lexical.sense, hlx[r].entity};
                    if (origin && bit_count_and(&origin->lexical_support, &st->open) >= 2 && st_has[target] &&
                        st_mat[target] > 0 && st_rat[target].rating > LP_GLICKO_RATING &&
                        !lp_id_eq(&origin->origin_sense, &hlx[r].entity) &&
                        head_read(fw, terminal, 3) && !internal_head(st, &terminal[1])) {
                        double t_conf = lp_confidence(&st_rat[target], fw->k);
                        if (st_has[base] && st_mat[base] > 0 && st_rat[base].rating > LP_GLICKO_RATING) {
                            double bc = lp_confidence(&st_rat[base], fw->k);
                            if (bc > 0.0) t_conf = lp_cond_parallel(t_conf, bc);
                        }
                        project_evidence(st, NULL, lx_c, origin, st_ids[target], hlx[r].entity, t_conf);
                    }
                    if (has_best && (!lx_c->has_r || lx_step_c > lx_c->chain_conf)) {
                        lx_c->r = best_r; lx_c->has_r = 1; lx_c->via = ckeys[ci]; lx_c->rel = st->lexical.sense; lx_c->claim_id = best_cid;
                    }
                    if (lx_step_c > lx_c->chain_conf) lx_c->chain_conf = lx_step_c;
                }
                lp_free(st_ids); lp_free(st_rat); lp_free(st_mat); lp_free(st_has);
                lp_free(ci_tot_uses); lp_free(ci_cnt);
            }
            lp_free(hlx);
        }
        lp_idmap_free(concepts);
        free(ckeys); free(csup); free(cdsup); free(cfo); free(cccf); free(ccr); free(ccid); free(cchr);
    }

    if (hw && st->ntarget_lang > 0 && st->lexical.np >= 3 &&
        st->lexical.concept >= 0 && st->lexical.concept < st->lexical.np &&
        st->lexical.lang >= 0 && st->lexical.lang < st->lexical.np) {
        lp_id *tkeys = malloc(sizeof(lp_id) * (size_t)(fd->n ? fd->n : 1));
        int tnc = 0;
        for (int z = 0; z < fd->n; z++) {
            const Cell *cx = &fd->c[z];
            if (cx->layer != round - 1 || !is_highway_concept_id(hw, st, &cx->id)) continue;
            if (!translate_source_valid(st, cx)) continue;
            tkeys[tnc++] = cx->id;
        }
        if (tnc > 0) {
            double t_tx0 = now();
            LexicalRows batch_tx = read_lexical_rows_langs(st, tkeys, tnc, st->target_lang, st->ntarget_lang);
            LexicalRow *htx = batch_tx.rows;
            int n = batch_tx.n;
            if (want_times && st->trace_out)
                fprintf(st->trace_out, "[TIME] layer[%d] tx_proj(nc=%d target_langs=%d)=%.1fms matched=%d\n",
                        round, tnc, st->ntarget_lang, (now() - t_tx0) * 1000.0, n);
            if (n > INT_MAX / 2) { st->path_error = 1; n = 0; }
            if (n && require_probes(st, 1)) {
                size_t count = 2u * (size_t)n;
                lp_id *st_ids = lp_alloc(count * sizeof *st_ids);
                lp_rating *st_rat = lp_alloc(count * sizeof *st_rat);
                int64_t *st_mat = lp_alloc(count * sizeof *st_mat);
                uint8_t *st_has = lp_alloc(count);
                for (int r = 0; r < n; r++) {
                    size_t at = (size_t)r * 2u;
                    st_ids[at] = htx[r].entity;
                    lp_id w1[3] = {htx[r].word, st->lexical.sense, htx[r].entity};
                    lp_id_compose(w1, 3, st_ids + at + 1u);
                }
                standings_of_ids(st->pg, st_ids, (int)count, st->witness_scope, st->nwitness_scope,
                                 st->witness_scoped, st_rat, st_mat, st_has);
                st->trips++; st->work.db_probes++;
                for (int r = 0; r < n; r++) {
                    int ci = htx[r].src;
                    size_t base = (size_t)r * 2u, target = base + 1u;
                    const lp_id *word = &htx[r].word;
                    if (lp_id_eq(word, &st->prompt) || lp_id_eq(word, &st->handle)) continue;
                    if (!st_has[target] || st_mat[target] <= 0 || !(st_rat[target].rating > LP_GLICKO_RATING)) continue;
                    lp_id terminal[3] = {*word, st->lexical.sense, htx[r].entity};
                    if (!head_read(fw, terminal, 3) || internal_head(st, &terminal[1])) continue;
                    /* Skip words that echo the translate operator or target language name. */
                    const Bits *occ_hit = lp_idmap_lookup(st->occurrence_keys, word);
                    if (occ_hit && (bit_count_and(occ_hit, &st->target_lang_support) > 0 ||
                                    (st->nsource_lang > 0 && bit_count_and(occ_hit, &st->source_lang_support) > 0))) continue;
                    int before_tx = fd->n;
                    Cell *lx_c = cell(fd, word);
                    int is_new_tx = (fd->n > before_tx);
                    const Cell *origin = cell_find(fd, &tkeys[ci]);
                    if (!origin || !translate_source_valid(st, origin)) continue;
                    const Cell *op = translate_operator(st, fd, origin);
                    if (op && occ_hit && bit_count_and(occ_hit, &op->lexical_support) > 0) continue;
                    if (lp_id_eq(&origin->origin_sense, &htx[r].entity)) continue;
                    if (is_new_tx) { lx_c->layer = round; fresh_n++; }
                    double t_conf = lp_confidence(&st_rat[target], fw->k);
                    if (st_has[base] && st_mat[base] > 0 && st_rat[base].rating > LP_GLICKO_RATING) {
                        double bc = lp_confidence(&st_rat[base], fw->k);
                        if (bc > 0.0) t_conf = lp_cond_parallel(t_conf, bc);
                    }
                    project_translate_evidence(st, lx_c, origin, op, st_ids[target], htx[r].entity, t_conf);
                    double step_c = lp_cond_series(origin->lexical_conf, t_conf);
                    lx_c->force = lp_cond_parallel(lx_c->force, lp_cond_series(origin->force, t_conf));
                    if (st->lexical.has_usage && st_mat[base] > lx_c->best_uses) lx_c->best_uses = st_mat[base];
                    lx_c->routes[R_LAYER]++;
                    cell_note_head(lx_c, &st->lexical.sense);
                    if (!lx_c->has_r || step_c > lx_c->chain_conf) {
                        lx_c->r = st_rat[target]; lx_c->has_r = 1;
                        lx_c->via = origin->id; lx_c->rel = st->lexical.sense; lx_c->claim_id = st_ids[target];
                    }
                    if (step_c > lx_c->chain_conf) lx_c->chain_conf = step_c;
                }
                lp_free(st_ids); lp_free(st_rat); lp_free(st_mat); lp_free(st_has);
            }
            lp_free(htx);
        }
        free(tkeys);
    }
    /* Cross-plane property-value ∩ taxonomic specialization intersection:
     * when one anchor attests a realizable property value V (e.g. [sky, HasProperty, blue])
     * and another anchor's concept specializes to a concept C that lexicalizes V
     * (e.g. color -> i63038 -> hyponym -> i63098 <- [blue, eng, i63098]), join their
     * disjoint anchor coverage directly on V in one batched lexical-sense probe. */
    if (can_spec && fw->nattribute_predicate > 0 && st->pg && st->rd && st->lexical.np >= 3 &&
        st->lexical.concept >= 0 && st->lexical.concept < st->lexical.np &&
        st->lexical.lang >= 0 && st->lexical.lang < st->lexical.np &&
        !lp_id_eq(&st->lexical.sense, &(lp_id){{0}})) {
        int n_layer_anc = bit_count_and(&LAYER_ANCHORS, &LAYER_ANCHORS);
        int has_spec_concepts = 0, has_full_ev = 0;
        for (int z = 0; z < fd->n; z++) {
            const Cell *cx = &fd->c[z];
            if (!has_spec_concepts && cx->spec_conf > 0.0 &&
                bit_count_and(&cx->spec_support, &LAYER_ANCHORS) > 0 &&
                is_highway_concept_id(hw, st, &cx->id))
                has_spec_concepts = 1;
            if (!has_full_ev && !cx->lateral_hop && !cx->bridge && cx->evidence_conf > 0.0 &&
                !lp_id_eq(&cx->evidence, &(lp_id){{0}}) &&
                bit_count_and(&cx->evidence_support, &LAYER_ANCHORS) >= n_layer_anc &&
                lp_program_is_realizable_answer_cell(st, hw, cx))
                has_full_ev = 1;
        }
        if (has_spec_concepts && !has_full_ev && n_layer_anc >= 2) {
            Ids v_ids = {0}, ev_pre = {0};
            for (int z = 0; z < fd->n; z++) {
                const Cell *vx = &fd->c[z];
                if (vx->lateral_hop || vx->bridge || !(vx->evidence_conf > 0.0) ||
                    lp_id_eq(&vx->evidence, &(lp_id){{0}})) continue;
                int vcov = bit_count_and(&vx->evidence_support, &LAYER_ANCHORS);
                if (vcov <= 0 || vcov >= n_layer_anc) continue;
                if (is_highway_concept_id(hw, st, &vx->id) ||
                    !lp_is_uax29_word_atom_id(&vx->id) ||
                    !lp_program_is_realizable_answer_cell(st, hw, vx)) continue;
                int has_attr_head = (vx->nheads == 0);
                for (size_t hi = 0; hi < vx->nheads && !has_attr_head; hi++) {
                    const lp_id *hd = cell_head(vx, hi);
                    if (is_attribute_predicate_rel(st, hd) && !is_activity_rel(st, hd) &&
                        !is_lateral_hop_rel(st, hd) && !is_language_rel(st, hd) && !internal_head(st, hd))
                        has_attr_head = 1;
                }
                if (!has_attr_head) continue;
                lp_push(&ev_pre, vx->evidence);
            }
            if (ev_pre.n > 0) {
                uint64_t r0 = reader_trips(st->rd);
                reader_prefetch_direct(st->rd, ev_pre.v, ev_pre.n);
                uint64_t rt = reader_trips(st->rd) - r0;
                st->trips += rt; st->work.db_probes += rt;
            }
            lp_vec_free(&ev_pre);
            for (int z = 0; z < fd->n; z++) {
                const Cell *vx = &fd->c[z];
                if (vx->lateral_hop || vx->bridge || !(vx->evidence_conf > 0.0) ||
                    lp_id_eq(&vx->evidence, &(lp_id){{0}})) continue;
                int vcov = bit_count_and(&vx->evidence_support, &LAYER_ANCHORS);
                if (vcov <= 0 || vcov >= n_layer_anc) continue;
                if (is_highway_concept_id(hw, st, &vx->id) ||
                    !lp_is_uax29_word_atom_id(&vx->id) ||
                    !lp_program_is_realizable_answer_cell(st, hw, vx)) continue;
                int has_attr_head = (vx->nheads == 0);
                for (size_t hi = 0; hi < vx->nheads && !has_attr_head; hi++) {
                    const lp_id *hd = cell_head(vx, hi);
                    if (is_attribute_predicate_rel(st, hd) && !is_activity_rel(st, hd) &&
                        !is_lateral_hop_rel(st, hd) && !is_language_rel(st, hd) && !internal_head(st, hd))
                        has_attr_head = 1;
                }
                if (!has_attr_head) continue;
                /* Require a forward firmware-declared attribution triple
                 * [subject, attribute_predicate, value] (e.g. HasProperty,
                 * MadeUpOf, MadeOf, attribute) so spatial locations, desires,
                 * or verb capabilities never collide with taxonomic hyponyms. */
                lp_id eparts[4];
                size_t enp = reader_parts(st->rd, &vx->evidence, eparts, 4);
                if (enp != 3 || !lp_id_eq(&eparts[2], &vx->id) ||
                    !is_attribute_predicate_rel(st, &eparts[1]) ||
                    is_activity_rel(st, &eparts[1]) || is_lateral_hop_rel(st, &eparts[1]) ||
                    is_language_rel(st, &eparts[1]) || internal_head(st, &eparts[1])) continue;
                lp_push(&v_ids, vx->id);
            }
            for (size_t at = 0; at < v_ids.n && !envelope_hit(st); ) {
                size_t len = v_ids.n - at;
                if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
                if (!require_probes(st, 1)) break;
                int nhv = 0;
                Hold *hv = holds_relations_scoped(st->pg, v_ids.v + at, (int)len, &st->lexical.sense,
                    st->witness_scope, st->nwitness_scope, st->witness_scoped, &nhv);
                st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nhv;
                if (nhv > 0) {
                    typedef struct { int src; lp_id sense, claim; double conf; } ValSense;
                    lp_vec(ValSense) vs = {0};
                    Ids s_pre = {0};
                    for (int r = 0; r < nhv; r++) {
                        int si = hv[r].src;
                        if (si < 0 || (size_t)si >= len || !hv[r].claim || !hv[r].stood ||
                            hv[r].matches <= 0 || !(hv[r].r.rating > LP_GLICKO_RATING)) continue;
                        lp_path vp = lp_path_of(hv[r].path, (size_t)hv[r].path_len);
                        if (vp.n != 3) continue;
                        lp_id v0 = lp_path_id(vp, 0), v1 = lp_path_id(vp, 1), v2 = lp_path_id(vp, 2);
                        if (!lp_id_eq(&v0, &v_ids.v[at + (size_t)si]) || !lp_id_eq(&v1, &st->lexical.sense)) continue;
                        double sc = lp_confidence(&hv[r].r, fw->k);
                        if (!(sc > 0.0)) continue;
                        lp_push(&vs, ((ValSense){ si, v2, hv[r].entity, sc }));
                        lp_push(&s_pre, v2);
                    }
                    if (s_pre.n > 0) {
                        uint64_t r0 = reader_trips(st->rd);
                        reader_prefetch_direct(st->rd, s_pre.v, s_pre.n);
                        uint64_t rt = reader_trips(st->rd) - r0;
                        st->trips += rt; st->work.db_probes += rt;
                        lp_id *sparts = lp_alloc((size_t)st->lexical.np * sizeof *sparts);
                        for (size_t j = 0; j < vs.n; j++) {
                            size_t np = reader_parts(st->rd, &vs.v[j].sense, NULL, 0);
                            if (np != (size_t)st->lexical.np ||
                                reader_parts(st->rd, &vs.v[j].sense, sparts, np) != np) continue;
                            if (st->nlang > 0) {
                                int lang_ok = 0;
                                for (int y = 0; y < st->nlang && !lang_ok; y++)
                                    lang_ok = lp_id_eq(&sparts[st->lexical.lang], &st->lang[y]);
                                if (!lang_ok) continue;
                            }
                            lp_id cid = sparts[st->lexical.concept];
                            const Cell *cc = cell_find(fd, &cid);
                            if (!cc || !(cc->spec_conf > 0.0) || !bit_count_and(&cc->spec_support, &LAYER_ANCHORS)) continue;
                            Cell *vc = cell_find(fd, &v_ids.v[at + (size_t)vs.v[j].src]);
                            if (!vc || !(vc->evidence_conf > 0.0)) continue;
                            Bits comb = vc->evidence_support;
                            bit_union(st->pool, &comb, &cc->spec_support);
                            if (bit_count_and(&comb, &LAYER_ANCHORS) <= bit_count_and(&vc->evidence_support, &LAYER_ANCHORS)) continue;
                            double jconf = lp_cond_series(vc->evidence_conf, lp_cond_series(vs.v[j].conf, cc->spec_conf));
                            lp_id orig_ev = vc->evidence;
                            int orig_pred = vc->evidence_predicate;
                            if (retain_tuple_support(st, vc, orig_ev, orig_pred, jconf, comb)) {
                                vc->binding_claim = cc->spec_claim;
                                vc->lexical_concept = cid;
                                vc->lexical_source = vs.v[j].claim;
                                vc->lexical_to = vs.v[j].sense;
                                vc->inlang = 1;
                                vc->lateral_hop = 0;
                                bit_union(st->pool, &vc->support, &comb);
                                bit_union(st->pool, &vc->direct_support, &comb);
                                fresh_n++;
                            }
                        }
                        lp_free(sparts);
                    }
                    lp_vec_free(&s_pre);
                    lp_vec_free(&vs);
                }
                holds_free(hv, nhv);
                at += len;
            }
            lp_vec_free(&v_ids);
        }
    }

    /* Unified catalog label realization right beside WordNet CILI lexicalization:
     * For converged non-CILI entities (e.g. Q692 -> "William Shakespeare",
     * Q150 -> "French", Q49124 -> "Radcliffe College"), fetch [X, label_rel[0], [lang, surf]]
     * in 1 batched GIN probe, mark X->bridge = 1 so raw catalog IDs never leak, and
     * project `surf` directly into `fd` with full attribution and inlang = 1. */
    if (fw->nlabel_predicate > 0 && st->nlang > 0 && st->pg && st->rd && !envelope_hit(st)) {
        int need_all = bit_count_and(&LAYER_ANCHORS, &LAYER_ANCHORS);
        int min_cov = need_all >= 2 ? need_all : 1;
        int lcap = (fw->breadth > 0 && fw->breadth <= 128) ? fw->breadth : 64;
        typedef struct { lp_id id; int cov; double conf, force; } LblCand;
        LblCand *lcands = NULL; size_t nlc = 0, lccap = 0;
        for (int z = 0; z < fd->n; z++) {
            const Cell *cx = &fd->c[z];
            if (cx->lateral_hop || !(cx->evidence_conf > 0.0) || lp_id_eq(&cx->evidence, &(lp_id){{0}})) continue;
            if (hw && is_highway_concept_id(hw, st, &cx->id)) continue;
            int cov = bit_count_and(&cx->evidence_support, &LAYER_ANCHORS);
            if (cov < min_cov) continue;
            if (cx->label_origin == 0 && !cx->bridge && lp_id_eq(&cx->binding_claim, &(lp_id){{0}})) continue;
            lp_reserve((void **)&lcands, &lccap, nlc + 1, sizeof *lcands);
            lcands[nlc++] = (LblCand){ cx->id, cov, cx->evidence_conf, cx->force };
        }
        /* Rank catalog candidates by (anchor coverage DESC, evidence_conf DESC, force DESC)
         * so high-standing entities are never truncated by fd insertion order. */
        for (size_t a = 1; a < nlc; a++) {
            LblCand cur = lcands[a];
            size_t p = a;
            while (p > 0) {
                const LblCand *pr = &lcands[p - 1];
                int better = (cur.cov != pr->cov) ? (cur.cov > pr->cov)
                           : (cur.conf != pr->conf) ? (cur.conf > pr->conf)
                           : (cur.force != pr->force) ? (cur.force > pr->force)
                           : (memcmp(cur.id.b, pr->id.b, 16) < 0);
                if (!better) break;
                lcands[p] = lcands[p - 1];
                p--;
            }
            lcands[p] = cur;
        }
        int nl = (int)(nlc < (size_t)lcap ? nlc : (size_t)lcap);
        lp_id *lids = nl > 0 ? lp_alloc((size_t)nl * sizeof *lids) : NULL;
        for (int i = 0; i < nl; i++) lids[i] = lcands[i].id;
        lp_free(lcands);

        /* Class-entity corroboration on competing converged catalog entities:
         * When a prompt anchor names both a property and a class (e.g. "country" ->
         * P17 "country" AND Q6256 "country"), verify [candidate, *, class_entity]
         * across competing candidates in 1 batched GIN probe so true instances of
         * the requested class (Q142 France -> Q6256 country) outrank non-country
         * historical regimes (Q2748708 military administration) on confidence. */
        if (nl >= 2 && min_cov >= 2 && require_probes(st, 1)) {
            lp_id class_ids[16];
            double class_conf[16];
            int nclass = 0;
            for (int z = 0; z < fd->n && nclass < 16; z++) {
                const Cell *gc = &fd->c[z];
                if (gc->label_origin != 1 || gc->label_indirect || !(gc->label_conf > 0.0)) continue;
                if (!bit_count_and(&gc->label_support, &LAYER_ANCHORS)) continue;
                class_ids[nclass] = gc->id;
                class_conf[nclass] = gc->label_conf;
                nclass++;
            }
            if (nclass > 0) {
                EndpointRows crows = read_opposite_endpoints(st, lids, nl, class_ids, nclass);
                Ids cpts = {0};
                double *best_cc = lp_zalloc((size_t)nl * sizeof *best_cc);
                for (int r = 0; r < crows.n; r++) {
                    int s = crows.rows[r].src;
                    if (s < 0 || s >= nl || !crows.rows[r].claim || !crows.rows[r].stood ||
                        !(crows.rows[r].r.rating > LP_GLICKO_RATING)) continue;
                    path_into(&cpts, endpoint_path(&crows.rows[r]));
                    if (cpts.n != 3 || !lp_id_eq(&cpts.v[0], &lids[s]) || !head_read(fw, cpts.v, 3)) continue;
                    double ec = lp_confidence(&crows.rows[r].r, fw->k);
                    if (!(ec > 0.0)) continue;
                    for (int g = 0; g < nclass; g++) {
                        if (!lp_id_eq(&cpts.v[2], &class_ids[g])) continue;
                        double cc = sqrt(lp_clamp01(class_conf[g]) * lp_clamp01(ec));
                        if (cc > best_cc[s]) best_cc[s] = cc;
                    }
                }
                for (int s = 0; s < nl; s++) {
                    if (!(best_cc[s] > 0.0)) continue;
                    Cell *ic = cell_find(fd, &lids[s]);
                    if (ic && ic->evidence_conf > 0.0)
                        ic->evidence_conf = lp_cond_parallel(ic->evidence_conf, best_cc[s]);
                }
                lp_free(best_cc);
                lp_vec_free(&cpts);
                release_endpoint_rows(&crows);
            }
        }
        if (nl > 0 && require_probes(st, 1)) {
            EndpointRows lrows = read_filtered_endpoints(st, lids, nl, &fw->id.label_rel[0], 1);
            typedef struct { int src; lp_id tuple, claim; double conf; } LblTup;
            LblTup *tups = NULL; size_t ntup = 0, tcap = 0;
            Ids tpre = {0};
            Ids pts = {0};
            for (int r = 0; r < lrows.n; r++) {
                int s = lrows.rows[r].src;
                if (s < 0 || s >= nl || !lrows.rows[r].claim || !lrows.rows[r].stood) continue;
                path_into(&pts, endpoint_path(&lrows.rows[r]));
                if (pts.n != 3 || !lp_id_eq(&pts.v[0], &lids[s]) || !lp_id_eq(&pts.v[1], &fw->id.label_rel[0])) continue;
                double lc = lp_confidence(&lrows.rows[r].r, fw->k);
                if (!(lc > 0.0)) continue;
                lp_reserve((void **)&tups, &tcap, ntup + 1, sizeof *tups);
                tups[ntup++] = (LblTup){ s, pts.v[2], lrows.rows[r].entity, lc };
                lp_push(&tpre, pts.v[2]);
            }
            lp_vec_free(&pts);
            if (tpre.n > 0) {
                uint64_t r0 = reader_trips(st->rd);
                reader_prefetch_direct(st->rd, tpre.v, tpre.n);
                uint64_t rt = reader_trips(st->rd) - r0;
                st->trips += rt; st->work.db_probes += rt;
            }
            lp_vec_free(&tpre);

            lp_id *best_surf = lp_zalloc((size_t)nl * sizeof *best_surf);
            lp_id *best_lclaim = lp_zalloc((size_t)nl * sizeof *best_lclaim);
            double *best_lconf = lp_zalloc((size_t)nl * sizeof *best_lconf);
            int *best_lrank = lp_alloc((size_t)nl * sizeof *best_lrank);
            for (int i = 0; i < nl; i++) best_lrank[i] = INT_MAX;
            for (size_t t = 0; t < ntup; t++) {
                lp_id pair[2];
                if (reader_parts(st->rd, &tups[t].tuple, pair, 2) != 2) continue;
                int lrank = -1;
                for (int y = 0; y < st->nlang; y++)
                    if (lp_id_eq(&pair[0], &st->lang[y])) { lrank = y; break; }
                if (lrank < 0) continue;
                int s = tups[t].src;
                if (lrank < best_lrank[s] || (lrank == best_lrank[s] && tups[t].conf > best_lconf[s])) {
                    best_lrank[s] = lrank;
                    best_lconf[s] = tups[t].conf;
                    best_surf[s] = pair[1];
                    best_lclaim[s] = tups[t].claim;
                }
            }
            for (int i = 0; i < nl; i++) {
                if (best_lrank[i] == INT_MAX || lp_id_eq(&best_surf[i], &(lp_id){{0}})) continue;
                Cell *src_c = cell_find(fd, &lids[i]);
                if (!src_c) continue;
                /* Snapshot source cell fields before cell() can realloc fd->c. */
                lp_id ev_id = src_c->evidence, rel_id = src_c->rel, via_id = src_c->id;
                lp_rating src_r = src_c->r;
                Bits ev_sup = src_c->evidence_support;
                double ev_conf = src_c->evidence_conf;
                int ev_pred = src_c->evidence_predicate;
                src_c->bridge = 1; /* Catalog entity has a language-tagged label; never emit raw ID. */

                Cell *sc = cell(fd, &best_surf[i]);
                double pconf = sqrt(lp_clamp01(ev_conf) * lp_clamp01(best_lconf[i]));
                sc->layer = round;
                sc->lateral_hop = 0;
                sc->onward = ROUTE_OPEN;
                sc->inlang = 1;
                sc->routes[R_LAYER]++;
                sc->force = lp_cond_parallel(sc->force, pconf);
                bit_union(st->pool, &sc->support, &ev_sup);
                bit_union(st->pool, &sc->direct_support, &ev_sup);
                cell_note_head(sc, &rel_id);
                if (retain_tuple_support(st, sc, ev_id, ev_pred, pconf, ev_sup)) {
                    sc->binding_claim = best_lclaim[i];
                    sc->r = src_r; sc->has_r = 1;
                    sc->via = via_id; sc->rel = rel_id; sc->claim_id = ev_id;
                    if (pconf > sc->chain_conf) sc->chain_conf = pconf;
                    fresh_n++;
                } else if (!sc->has_r || pconf > sc->chain_conf) {
                    sc->r = src_r; sc->has_r = 1;
                    sc->via = via_id; sc->rel = rel_id; sc->claim_id = ev_id;
                    sc->chain_conf = pconf;
                }
            }
            lp_free(best_surf); lp_free(best_lclaim); lp_free(best_lconf); lp_free(best_lrank);
            lp_free(tups);
            release_endpoint_rows(&lrows);
        }
        lp_free(lids);
    }

    free(clabel_orig); free(clabel_sup); free(clabel_conf); free(clabel_claim);
    free(cmask); free(clf_bits); free(cwf_bits); free(chas_mask);
    free(clex_sup); free(clex_conf); free(clex_claim);
    free(cev_sup); free(cev_conf); free(cev_claim); free(chas_ev);
    free(gen_sup); free(gen_c);
    free(spec_sup); free(spec_c); free(spec_only);
    free(keys); free(vias); free(crels); free(sup); free(nsup); free(dsup); free(fo); free(cconf); free(lat); free(cbridge); free(cseg); free(cr); free(ccid_snap); free(chas_r);
    return fresh_n;
}

int layer_round(State *st, Field *fd, int round, lp_idmap *heads_out){
    return lp_program_layer_round_sliced(st, fd, round, heads_out, NULL);
}

void heads_say(State *st, lp_idmap *hm, const char *label){
    size_t nhd = lp_idmap_count(hm);
    int *ord = malloc(sizeof(int) * (nhd ? nhd : 1));
    for (size_t i = 0; i < nhd; i++) ord[i] = (int)i;
    for (size_t i = 1; i < nhd; i++) {
        int v = ord[i]; size_t j = i; const HeadStat *a = lp_idmap_at(hm, (size_t)v);
        while (j > 0) {
            const HeadStat *b = lp_idmap_at(hm, (size_t)ord[j - 1]);
            if (b->force > a->force || (b->force == a->force && memcmp(lp_idmap_key(hm, (size_t)ord[j - 1]), lp_idmap_key(hm, (size_t)v), 16) < 0)) break;
            ord[j] = ord[j - 1]; j--;
        }
        ord[j] = v;
    }
    fprintf(st->trace_out,"           %s: %zu relations respond (descending force):", label, nhd);
    for (size_t i = 0; i < nhd; i++) {
        const HeadStat *a = lp_idmap_at(hm, (size_t)ord[i]);
        char tn[33];
        id_text(lp_idmap_key(hm,(size_t)ord[i]),tn);
        fprintf(st->trace_out," %s(%ld strands, %d words, %.2f)", tn, a->strands, bit_count_and(&a->support, &a->support), a->force);
    }
    fprintf(st->trace_out,"\n"); free(ord);
}

