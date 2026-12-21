/* Forward multi-round LAYER propagation, CHAIN forks, and Laplacian Eigenmaps SPECTRAL field. */
#include "program_endpoints.h"
#include "laplace/geometry.h"

/* A firmware operator may itself be expressed by an attested sense.
 * Bind one independent reading in the subject's sentence. Navigation
 * support, the candidate's text and other senses of that word do not vote. */
static const Cell *gloss_operator(const State *st, const Field *fd, const Cell *origin){
    if (!fd || !st->fw->ngloss_reading || origin->activity_origin) return NULL;
    const Cell *best=NULL;
    for (int j=0;j<st->fw->ngloss_reading;j++){
        const Cell *op=cell_find(fd,&st->fw->gloss_reading_id[j]);
        if (!op || op==origin || !op->inlang || op->activity_origin || !(op->lexical_conf>0.0) ||
            lp_id_eq(&op->origin_claim,&(lp_id){{0}}) || lp_id_eq(&op->origin_sense,&(lp_id){{0}}) ||
            !bit_count_and(&op->lexical_support,&st->open) ||
            bit_count_and(&op->lexical_support,&origin->lexical_support)) continue;
        int same=1, first=-1;
        for (int i=0;i<st->nocc;i++){
            if (!bit_test(&origin->lexical_support,i) && !bit_test(&op->lexical_support,i)) continue;
            if (first<0) first=i;
            if (st->polarity[i]<0 || st->sentence[i]!=st->sentence[first]) { same=0; break; }
        }
        if (same && (!best || op->lexical_conf>best->lexical_conf ||
            (op->lexical_conf==best->lexical_conf &&
             memcmp(op->origin_claim.b,best->origin_claim.b,sizeof(lp_id))<0))) best=op;
    }
    return best;
}

/* Only a firmware operator can add a second reading. During navigation
 * a language match can change, so count even currently inactive readings.
 * Activity origins are accounted for separately. */
int lp_program_lexical_coverage(const State *st,const Field *fd,Bits anchors){
    int best=0,extra=0;
    for (int i=0;i<fd->n;i++){
        const Cell *origin=fd->c+i;
        if (!(origin->lexical_conf>0.0)) continue;
        int n=bit_count_and(&origin->lexical_support,&anchors);
        if (n>best) best=n;
    }
    for (int i=0;i<st->fw->ngloss_reading;i++){
        const Cell *op=cell_find(fd,&st->fw->gloss_reading_id[i]);
        if (!op || !(op->lexical_conf>0.0)) continue;
        int n=bit_count_and(&op->lexical_support,&anchors);
        if (n>extra) extra=n;
    }
    return best>INT_MAX-extra ? INT_MAX : best+extra;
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
    const Cell *op=gloss_operator(st,fd,origin);
    if (op) {
        bit_union(st->pool,&support,&op->lexical_support);
        conf=lp_cond_series(conf,op->lexical_conf);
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
    if (!lp_highway_contains(hw,id) || lp_highway_bank_of(hw, id, NULL) != NULL) return 0;
    for (int y = 0; st && y < st->nlang; y++) if (lp_id_eq(id, &st->lang[y])) return 0;
    for (size_t li = 0; li < hw->nlists; li++) {
        if (!strcmp(hw->list[li].name, "language")) continue;
        int is_bk = 0;
        for (size_t bk = 0; bk < hw->nbanks; bk++) is_bk |= hw->bank[bk].list == &hw->list[li];
        if (!is_bk && lp_highway_slot(hw, &hw->list[li], id) >= 0) return 1;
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
        if (k<0 || hub[2*k]) return NULL;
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
 * A projected definition, a class activity and a typed lexicalization
 * each have an independent route to evidence without a predicate hit. */
enum { ALL_ENDPOINTS, PREDICATE_ENDPOINTS, DESCRIPTION_ENDPOINTS };
static int operand_read(const State *st,const Cell *x){
    if (!st->predicate_ends || x->lexical_conf>0 || x->activity_origin ||
        lp_idmap_find(st->witness_positions,&x->id)>=0) return ALL_ENDPOINTS;
    /* Shared support nominates a possible description. It cannot bind the
     * same positions to every unrelated neighbour of that description. */
    return st->fw->nactivity && bit_count_and(&x->direct_support,&LAYER_ANCHORS)>=2
        ? DESCRIPTION_ENDPOINTS : PREDICATE_ENDPOINTS;
}

/* Scatter fresh reads back to their original force order. A predicate
 * posting may be owned by multiple occurrences, but each endpoint gets
 * the claim once. Recheck the same path filters in project_endpoints. */
static EndpointRows layer_rows(State *st,const lp_id *keys,int n,const int *partial,int matches,EndpointRows *described){
    lp_id *fetch=lp_alloc((size_t)n*sizeof *fetch);
    int *slot=lp_alloc((size_t)n*sizeof *slot),nf=0,nd=0;
    size_t reuse=0;
    for (int i=0;i<n;i++) {
        if (!partial[2*i]) { slot[nf]=i; fetch[nf++]=keys[i]; continue; }
        if (partial[2*i]==DESCRIPTION_ENDPOINTS) {
            ++nd;
            slot[n-nd]=i;
            fetch[n-nd]=keys[i];
        }
        const size_t *head=lp_idmap_lookup(st->predicate_ends,keys+i);
        for (size_t k=head?*head:0;k;k=st->predicate_hits.v[k-1].next) reuse++;
    }
    EndpointRows wave=read_endpoints(st,fetch,nf,matches);
    *described=read_descriptions(st,fetch+(n-nd),nd);
    lp_free(fetch);
    for (int r=0;r<wave.n;r++) wave.rows[r].src=slot[wave.rows[r].src];
    for (int r=0;r<described->n;r++) described->rows[r].src=slot[n-nd+described->rows[r].src];
    lp_free(slot);
    size_t extra=reuse+(size_t)described->n;
    if (!extra) return wave;
    if (extra>(size_t)(INT_MAX-wave.n)) { st->path_error=1; return wave; }
    wave.rows=lp_realloc(wave.rows,(wave.n+extra)*sizeof *wave.rows);
    for (int r=0;r<described->n;r++){
        Hold *hit=described->rows+r;
        /* The complete predicate posting below already owns this binding. */
        if (lp_match_predicate_runs(st,tuple_packed(endpoint_path(hit)),NULL,NULL,NULL)) continue;
        wave.rows[wave.n++]=*hit;
    }
    for (int i=0;i<n;i++) if (partial[2*i]) {
        const size_t *head=lp_idmap_lookup(st->predicate_ends,keys+i);
        for (size_t k=head?*head:0;k;k=st->predicate_hits.v[k-1].next) {
            wave.rows[wave.n]=*st->predicate_hits.v[k-1].row;
            wave.rows[wave.n++].src=i;
        }
    }
    if (wave.n>1) lp_sort(wave.rows,(size_t)wave.n,sizeof(Hold),hold_order);
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] layer indexed=%d predicate_only=%d descriptions=%d description_rows=%d reused_rows=%zu\n",
            nf,n-nf-nd,nd,described->n,reuse);
    return wave;
}

int layer_round(State *st, Field *fd, int round, lp_idmap *heads_out){
    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    const lp_list *lang_list = hw ? lp_highway_list(hw, "language") : NULL;
    memset(&LAYER_ANCHORS, 0, sizeof LAYER_ANCHORS);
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
    Cell **c = malloc(sizeof(Cell *) * (size_t)(fd->n ? fd->n : 1));
    int m = 0, navigation_only=0;
    for (int z = 0; z < fd->n; z++) {
        Cell *x = &fd->c[z];
        if (x->layer != round - 1 || x->onward==ROUTE_PROPERTY || x->hub || x->lateral_hop || !(x->force > 0) ||
            (!x->segment && x->traj_votes > 0 && !x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER]) ||
            (x->segment && !x->bridge && !x->routes[R_CLAIM] && !x->routes[R_LAYER] &&
             (bit_count_and(&x->support, &LAYER_ANCHORS) + bit_count_and(&x->neg_support, &LAYER_ANCHORS)) < 2)) continue;
        if (lp_prompt_first(st,&x->id)>=0 || !lp_is_uax29_word_atom_id(&x->id) || (hw && lp_highway_bank_of(hw, &x->id, NULL)) ||
            (lang_list && lp_highway_slot(hw, lang_list, &x->id) >= 0)) continue;
        if (operand_read(st,x)==PREDICATE_ENDPOINTS && lp_idmap_find(st->predicate_ends,&x->id)<0) { navigation_only++; continue; }
        c[m++] = x;
    }
    if (lp_program_cli_times && st->trace_out)
        fprintf(st->trace_out,"[TIME] layer[%d] evidence_index=%s operands=%d navigation_only=%d\n",
                round,st->predicate_ends?"complete":"unrestricted",m,navigation_only);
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
    int *partial=lp_zalloc((size_t)m*2*sizeof *partial);
    for (int i = 0; i < m; i++) {
        partial[2*i]=operand_read(st,c[i]);
        keys[i] = c[i]->id; vias[i] = c[i]->via; crels[i] = c[i]->rel;
        sup[i] = c[i]->support; nsup[i] = c[i]->neg_support; dsup[i] = c[i]->direct_support;
        fo[i] = c[i]->force; cconf[i] = c[i]->chain_conf; lat[i] = c[i]->lateral_hop ? 1 : 0;
        cbridge[i] = c[i]->bridge ? 1 : 0;
        cseg[i] = (c[i]->segment && !c[i]->has_r && !c[i]->routes[R_CLAIM] && !c[i]->routes[R_LAYER] && !c[i]->routes[R_SCAN]) ? 1 : 0;
        cr[i] = c[i]->r; ccid_snap[i] = c[i]->claim_id; chas_r[i] = c[i]->has_r ? 1 : 0;
    }
    free(c);
    EndpointRows described={0};
    EndpointRows wave=layer_rows(st,keys,m,partial,fw->nactivity>0 || fw->ngloss_predicate>0 || st->lexical.has_gloss,&described);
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
    EndpointBatch batch=project_endpoints(st,keys,m,h,nh,NULL,fw->breadth,"layer");
    walk_seed_batch(st,keys,m,h,nh,partial,&batch);
    lp_free(partial);
    lp_strmap *rel_deg = lp_strmap_sized(sizeof(int));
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
            continue;
        }
        lp_id rel_k = rn.relation;
        uint8_t sr_key[20];
        memcpy(sr_key, &s, 4);
        memcpy(sr_key + 4, rel_k.b, 16);
        (*(int *)lp_strmap_get(rel_deg, sr_key, 20, NULL))++;
    }
    for (int i = 0; i < m; i++) if (role_mul[i] > 0.0) fo[i] *= role_mul[i];
    free(role_mul);
    typedef struct { lp_id claim, subj, target; } GlossOrd;
    lp_vec(Description) descriptions = {0};
    GlossOrd *gloss_ord = NULL;
    size_t gloss_cap=0;
    int ngloss_ord = 0;
    int fresh_n = 0;
    for (int r = 0; r < nh; r++) {
        int s = h[r].src;
        if (!batch.rows[r].n) continue;
        const Endpoint rn=batch.rows[r];
        if (rn.n == 2 && (lp_id_eq(&keys[s], &st->handle) || lp_id_eq(&keys[s], &st->prompt))) continue;
        int other = batch.rows[r].other;
        if (other < 0 || lp_id_eq(&rn.to, &keys[s]) || lp_id_eq(&rn.to, &st->prompt) || lp_id_eq(&rn.to, &st->handle) || lp_id_eq(&rn.to, &vias[s]) || (hw && lp_highway_bank_of(hw, &rn.to, NULL)) || (lang_list && lp_highway_slot(hw, lang_list, &rn.to) >= 0)) continue;

        lp_path path=endpoint_path(h+r);
        int claim_inlang = 0, claim_foreign = 0;
        if (st->nlang > 0 && lang_list) {
            for (size_t lp = 0; lp < path.n; lp++) {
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
        lp_id rel = rn.n >= 3 ? rn.relation : keys[s];
        uint8_t sr_key[20];
        memcpy(sr_key, &s, 4);
        memcpy(sr_key + 4, rel.b, 16);
        const int *pdeg = lp_strmap_lookup(rel_deg, sr_key, 20);
        int rdeg = (pdeg && *pdeg > 0) ? *pdeg : 1;
        int flip = fw->nnegate_relation && lp_path_middle_any(path,fw->id.negate_relation,fw->nnegate_relation);
        double lat_mul = is_lateral_hop_rel(st, &rel) ? fw->lambda : 1.0;
        double edge_c = batch.rows[r].confidence;
        double step_c = (cconf[s] > 0.0) ? lp_cond_series(cconf[s], edge_c) : edge_c;
        double src_fo = fo[s];
        Bits pred_sup = { 0 }, pred_nsup = { 0 };
        int has_pred_occ = lp_match_predicate_runs(st, tuple_packed(path), &pred_sup, &pred_nsup, &src_fo);
        double sw = batch.rows[r].weight;
        double conf = lp_cond_series(lp_cond_series(edge_c, sw), lp_cond_series(lat_mul, src_fo)) / (double)rdeg;
        int before = fd->n; Cell *x = cell(fd, &rn.to);
        int is_new = (fd->n > before);
        int first_claim = (!x->has_r && !x->routes[R_CLAIM] && !x->routes[R_LAYER] && !x->routes[R_SCAN] && !x->routes[R_DISCOURSE]);
        int is_sense_edge = (rn.n >= 3 && is_lexical_sense_rel(st, &rel));
        int is_gloss_subj = (rn.n >= 3 && other == 0 && is_gloss_rel(st, &rel));
        if ((is_sense_edge && other == rn.n - 1) || is_gloss_subj) x->bridge = 1;
        else if (is_sense_edge && other == 0) x->bridge = 0;

        /* Prevent unattested bag-of-words prose containers (cseg[s]) from leaking multi-anchor direct_support
         * across unrelated post metadata ([post, source, "Stormfront"]); allow only definitional subjects (is_gloss_subj)
         * or explicitly requested prompt predicates (has_pred_occ). */
        int unattested_seg_hop = (cseg[s] && !is_gloss_subj && !has_pred_occ);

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
        int nary_sibling_spray = (rn.n >= 4 && (other!=0) && !lp_id_eq(&rn.relation, &vias[s]));
        int forward_bridge_member = (rn.n == 2 && cbridge[s] && other == 1);
        int sibling_gloss_bounce = is_gloss_rel(st, &crels[s]) && is_gloss_rel(st, &rel);
        int edge_lat = lat[s] || unattested_seg_hop || sibling_gloss_bounce || (rn.n == 2 && !forward_bridge_member) || nary_sibling_spray || (!active_flip && is_lateral_hop_rel(st, &rel)) || (is_sense_edge && other == 0);
        int was_property=x->onward==ROUTE_PROPERTY;
        lp_note_onward(x,edge_lat,rn.property);
        note_run_evidence(st, x, h[r].entity, keys[s], rel, edge_lat, has_pred_occ, step_c, tuple_packed(path));
        if (!edge_lat && !flip && rn.n == 3 && other == 2 && h[r].matches>0 &&
            h[r].r.rating>LP_GLICKO_RATING && sw>0 &&
            is_gloss_rel(st, &rel) && !internal_head(st, &rel))
            project_evidence(st, fd, x, cell_find(fd, &keys[s]), h[r].entity, (lp_id){{0}}, edge_c);
        if (is_new || first_claim) x->lateral_hop = edge_lat;
        else if (!edge_lat) x->lateral_hop = 0;
        if (flip) {
            bit_union(st->pool, &x->support, &prop_nsup);
            bit_union(st->pool, &x->neg_support, &prop_sup);
        } else {
            if (is_new || first_claim || !edge_lat || x->lateral_hop) bit_union(st->pool, &x->support, &prop_sup);
            bit_union(st->pool, &x->neg_support, &prop_nsup);
        }
        if (!edge_lat) {
            Bits cand_ds = flip ? prop_nsup : prop_dsup;
            int new_da = bit_count_and(&cand_ds, &LAYER_ANCHORS);
            int cur_da = bit_count_and(&x->direct_support, &LAYER_ANCHORS);
            if (has_pred_occ) {
                bit_union(st->pool, &x->direct_support, &cand_ds);
            } else if (new_da > cur_da || (new_da == cur_da && new_da > 0 && step_c > x->chain_conf) || cur_da == 0) {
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
                (lang_list && lp_highway_slot(hw, lang_list, &arg) >= 0)) continue;
            for (size_t p=begin<2 ? 2 : begin; p<ordinal && p+1<(size_t)rn.n; p++) {
                int before2 = fd->n; Cell *xa = cell(fd, &arg);
                int is_new_xa = (fd->n > before2);
                int first_claim_xa = (!xa->has_r && !xa->routes[R_CLAIM] && !xa->routes[R_LAYER] && !xa->routes[R_SCAN] && !xa->routes[R_DISCOURSE]);
                if (is_new_xa) { xa->layer = round; xa->lateral_hop = edge_lat; fresh_n++; }
                else if (first_claim_xa) { xa->layer = round; xa->lateral_hop = edge_lat; }
                else if (!edge_lat) xa->lateral_hop = 0;
                lp_id subject=lp_path_id(path,0);
                lp_note_onward(xa,edge_lat,lp_property_edge(fw,hw,&subject,&rel,rn.n,(int)p,tuple_packed(path)));
                xa->force = lp_cond_parallel(xa->force, arg_share); xa->routes[R_LAYER]++;
                if (flip) {
                    bit_union(st->pool, &xa->support, &prop_nsup);
                    bit_union(st->pool, &xa->neg_support, &prop_sup);
                } else {
                    if (is_new_xa || first_claim_xa || !edge_lat || xa->lateral_hop) bit_union(st->pool, &xa->support, &prop_sup);
                    bit_union(st->pool, &xa->neg_support, &prop_nsup);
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
                note_run_evidence(st, xa, h[r].entity, keys[s], rel, edge_lat, has_pred_occ, step_c, tuple_packed(path));
                if (!xa->has_r) { xa->r = h[r].r; xa->has_r = 1; xa->via = keys[s]; xa->rel = rel; xa->claim_id = h[r].entity; }
                if (step_c > xa->chain_conf) xa->chain_conf = step_c;
            }
        }
    }

    release_endpoints(&batch);
    release_endpoint_rows(&wave);
    release_endpoint_rows(&described);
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
        uint64_t *gplace=lp_zalloc((size_t)ngloss_ord*sizeof *gplace);
        lp_idmap *minima=lp_idmap_sized(sizeof(uint64_t));
        for (int j=0;j<ngh;j++) {
            int k=gh[j].src;
            if (k<0 || k>=ngloss_ord || gh[j].claim) continue;
            uint64_t place=lp_program_record_place(gh+j,&gloss_ord[k].subj,&gloss_ord[k].claim);
            if (!place || (gplace[k] && place>=gplace[k])) continue;
            gplace[k]=place;
            uint64_t *first=lp_idmap_get(minima,&gloss_ord[k].subj,NULL);
            if (!*first || place<*first) *first=place;
        }
        holds_free(gh,ngh);
        for (int k=0;k<ngloss_ord;k++) {
            if (!gplace[k]) continue;
            uint64_t min_p=*(const uint64_t *)lp_idmap_lookup(minima,&gloss_ord[k].subj);
            Cell *gx = cell_find(fd, &gloss_ord[k].target);
            if (gx) {
                uint64_t rel_rank = 1 + (gplace[k] - min_p);
                if (!gx->best_pos || rel_rank < gx->best_pos) gx->best_pos = rel_rank;
                if (rel_rank > 1) {
                    double decay = 1.0 / (double)rel_rank;
                    gx->force = lp_cond_series(gx->force, decay);
                    gx->chain_conf = lp_cond_series(gx->chain_conf, decay);
                }
            }
        }
        lp_idmap_free(minima);
        lp_free(gplace);
    }
    lp_free(gloss_ord);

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
            for (int y = 0; y < st->nlang && require_probes(st,1); y++) {
                double t_lx0 = now();
                int nh_lx = 0;
                Hold *hlx = holds_both_scoped(st->pg, ckeys, nc, &st->lang[y],
                    st->witness_scope, st->nwitness_scope, st->witness_scoped, &nh_lx);
                if (want_times && st->trace_out)
                    fprintf(st->trace_out, "[TIME] layer[%d] lx_proj(nc=%d)=%.1fms nh=%d\n", round, nc, (now() - t_lx0) * 1000.0, nh_lx);
                st->trips++; st->work.db_probes++; st->work.rows_scanned += (uint64_t)nh_lx;
                if (nh_lx > 0) {
                    /* Intersect arity, concept ordinal and language ordinal
                     * before requesting standings. Keep the exact lexical
                     * identity even when a word has several readings. */
                    typedef struct { lp_id word; int matched; } LexicalHit;
                    LexicalHit *lex=lp_zalloc((size_t)nh_lx*sizeof *lex);
                    #pragma omp parallel if(nh_lx>1)
                    {
                        Ids tuple={0};
                        #pragma omp for schedule(static)
                        for (int r=0;r<nh_lx;r++){
                            int ci=hlx[r].src;
                            if (ci<0 || ci>=nc) continue;
                            lp_path path=lp_path_of(hlx[r].path,(size_t)hlx[r].path_len);
                            if (lp_path_len(path)!=(size_t)st->lexical.np) continue;
                            path_into(&tuple,path);
                            if (!lp_id_eq(tuple.v+st->lexical.concept,ckeys+ci) ||
                                !lp_id_eq(tuple.v+st->lexical.lang,st->lang+y)) continue;
                            lex[r]=(LexicalHit){tuple.v[0],1};
                        }
                        lp_vec_free(&tuple);
                    }
                    size_t nmatch=0;
                    for (int r=0;r<nh_lx;r++) nmatch+=lex[r].matched;
                    if (nmatch>INT_MAX/3) {
                        lp_free(lex); holds_free(hlx,nh_lx); st->path_error=1; break;
                    }
                    size_t n_cand_st=nmatch*3u;
                    lp_id *st_ids = calloc(n_cand_st, sizeof(lp_id));
                    lp_rating *st_rat = calloc(n_cand_st, sizeof(lp_rating));
                    int64_t *st_mat = calloc(n_cand_st, sizeof(int64_t));
                    uint8_t *st_has = calloc(n_cand_st, 1);
                    long long *lx_uses = calloc((size_t)nh_lx, sizeof(long long));
                    double *ci_tot_uses = calloc((size_t)nc, sizeof(double));
                    int *ci_cnt = calloc((size_t)nc, sizeof(int));
                    size_t at=0;
                    for (int r=0;r<nh_lx;r++) if (lex[r].matched){
                        int ci=hlx[r].src;
                        lex[r].matched=(int)at+1;
                        st_ids[at]=hlx[r].entity;
                        lp_id w1[3]={lex[r].word,st->lexical.sense,hlx[r].entity};
                        lp_id_compose(w1,3,st_ids+at+1);
                        if (synset_words_rel){
                            lp_id w2[3]={ckeys[ci],*synset_words_rel,hlx[r].entity};
                            lp_id_compose(w2,3,st_ids+at+2);
                        } else st_ids[at+2]=hlx[r].entity;
                        ci_cnt[ci]++;
                        at+=3;
                    }
                    if (at && require_probes(st,1)) {
                        standings_of_ids(st->pg,st_ids,(int)at,
                            st->witness_scope,st->nwitness_scope,st->witness_scoped,st_rat,st_mat,st_has);
                        st->trips++; st->work.db_probes++;
                    }
                    if (st->lexical.has_usage) {
                        for (int r=0;r<nh_lx;r++) if (lex[r].matched){
                            lx_uses[r]=st_mat[lex[r].matched-1];
                            if (lx_uses[r]>0) ci_tot_uses[hlx[r].src]+=(double)lx_uses[r];
                        }
                    }
                    for (int r=0;r<nh_lx;r++){
                        if (!lex[r].matched) continue;
                        int ci=hlx[r].src;
                        size_t base=(size_t)(lex[r].matched-1);
                        const lp_id *word=&lex[r].word;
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
                            if (!lx_c->has_r || !is_gloss_rel(st, &lx_c->rel)) lx_c->lateral_hop = 1;
                        } else {
                            if (is_new_lx) fresh_n++;
                            if (is_new_lx || first_claim_lx) lx_c->layer = round;
                            lx_c->lateral_hop = 0;
                            cell_note_head(lx_c,&st->lexical.sense);
                        }
                        lx_c->inlang = 1;
                        double share = ci_tot_uses[ci] > 0.0
                            ? (((double)lx_uses[r] + 1.0) / (ci_tot_uses[ci] + (double)(ci_cnt[ci] > 0 ? ci_cnt[ci] : 1)))
                            : (1.0 / (double)(ci_cnt[ci] > 0 ? ci_cnt[ci] : 1));
                        double step_fo = lp_cond_series(single_anc_synonym ? fw->lambda : 1.0, lp_cond_series(cfo[ci], share));
                        lx_c->force = lp_cond_parallel(lx_c->force, step_fo);
                        if (lx_uses[r] > lx_c->best_uses) lx_c->best_uses = (int64_t)lx_uses[r];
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
                            : ((hlx[r].claim && hlx[r].stood) ? hlx[r].entity : (lp_id){{0}});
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
                        } else if (hlx[r].claim && hlx[r].stood) {
                            double hc = lp_confidence(&hlx[r].r, fw->k);
                            lx_step_c = cccf[ci] > 0.0 ? lp_cond_series(cccf[ci], hc) : hc;
                            if (!has_best || hc > lp_confidence(&best_r, fw->k) || lp_id_eq(&best_cid, &(lp_id){{0}})) {
                                if (!has_best || hc > lp_confidence(&best_r, fw->k)) best_r = hlx[r].r;
                                best_cid = hlx[r].entity;
                                has_best = 1;
                            }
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
                            head_read(fw, terminal, 3) && !internal_head(st, &terminal[1]))
                            project_evidence(st, NULL, lx_c, origin, st_ids[target], hlx[r].entity,
                                             lp_confidence(&st_rat[target], fw->k));
                        if (has_best && (!lx_c->has_r || lx_step_c > lx_c->chain_conf)) {
                            lx_c->r = best_r; lx_c->has_r = 1; lx_c->via = ckeys[ci]; lx_c->rel = st->lexical.sense; lx_c->claim_id = best_cid;
                        }
                        if (lx_step_c > lx_c->chain_conf) lx_c->chain_conf = lx_step_c;
                    }
                    lp_free(lex);
                    free(st_ids); free(st_rat); free(st_mat); free(st_has); free(lx_uses); free(ci_tot_uses); free(ci_cnt);
                }
                holds_free(hlx, nh_lx);
            }
        }
        lp_idmap_free(concepts);
        free(ckeys); free(csup); free(cdsup); free(cfo); free(cccf); free(ccr); free(ccid); free(cchr);
    }
    lp_strmap_free(rel_deg);
    free(keys); free(vias); free(crels); free(sup); free(nsup); free(dsup); free(fo); free(cconf); free(lat); free(cbridge); free(cseg); free(cr); free(ccid_snap); free(chas_r);
    return fresh_n;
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

typedef struct { State *st; const lp_id *word; int last_hold, last_n; } ForkCtx;
/* Structural arity is independent of the number of candidate branches. */
static size_t fork_parts(Reader *reader,const lp_id *id,Ids *scratch){
    size_t n=reader_parts(reader,id,NULL,0);
    if (!n) return 0;
    lp_vec_reserve(scratch,n);
    return reader_parts(reader,id,scratch->v,n);
}
static int fork_choice(void *vc, const Claim *cl, int n){
    ForkCtx *fc = vc; State *st = fc->st; const Firmware *fw = st->fw;
    lp_id *ends = malloc(sizeof(lp_id) * (size_t)n);
    for (int k = 0; k < n; k++) ends[k] = cl[k].part[cl[k].np - 1];
    lp_idmap **rec = calloc((size_t)n, sizeof *rec);
    for (int k = 0; k < n; k++) { bool f; rec[k] = lp_idmap_new(); lp_idmap_put(rec[k], &ends[k], &f); }
    Ids keys={0}, scratch={0}; lp_vec(int) branch={0};
    reader_prefetch_direct(st->rd,ends,(size_t)n);
    for (int k=0;k<n;k++) { lp_push(&keys,ends[k]); lp_push(&branch,k); }
    for (int k=0;k<n;k++) {
        size_t np=fork_parts(st->rd,&ends[k],&scratch);
        for (size_t v=0;v<np;v++) {
            lp_id child=scratch.v[v];
            if (lp_tier0_codepoint(T0,&child)>=0 || lp_id_eq(&child,fc->word) || table_find(&child)) continue;
            bool fresh; lp_idmap_put(rec[k],&child,&fresh);
            if (fresh) { lp_push(&keys,child); lp_push(&branch,k); }
        }
    }
    Ids rv = { 0 };
    for (size_t at=0;at<keys.n;) {
        size_t len=keys.n-at; if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
        int m1=0;
        Hold *c1=holds_capped_scoped(st->pg,keys.v+at,(int)len,-1,0,1,
            st->witness_scope,st->nwitness_scope,st->witness_scoped,NULL,&m1);
        st->trips++; st->work.db_probes++; st->work.rows_scanned+=(uint64_t)m1;
        for (int r=0;r<m1;r++) {
            int src=c1[r].src;
            if (src<0 || (size_t)src>=len || !c1[r].claim) continue;
            size_t pos=at+(size_t)src;
            path_into(&rv,lp_path_of(c1[r].path,(size_t)c1[r].path_len));
            int other=lp_tuple_other(rv.v,rv.n,&keys.v[pos]);
            if (other>=0) lp_idmap_put(rec[branch.v[pos]],&rv.v[other],NULL);
        }
        holds_free(c1,m1); at+=len;
    }
    lp_vec_free(&rv);
    /* Each identity is expanded at most once per branch. Prefetch the
     * whole next level, including branches with repeated descendants. */
    size_t *done=calloc((size_t)n,sizeof *done);
    for (;;) {
        keys.n=0;
        for (int k=0;k<n;k++) for (size_t i=done[k];i<lp_idmap_count(rec[k]);i++)
            lp_push(&keys,*lp_idmap_key(rec[k],i));
        if (!keys.n) break;
        reader_prefetch_direct(st->rd,keys.v,keys.n);
        for (int k=0;k<n;k++) {
            size_t end=lp_idmap_count(rec[k]);
            for (size_t i=done[k];i<end;i++) {
                lp_id id=*lp_idmap_key(rec[k],i);
                size_t np=fork_parts(st->rd,&id,&scratch);
                for (size_t v=0;v<np;v++) if (lp_tier0_codepoint(T0,&scratch.v[v])<0)
                    lp_idmap_put(rec[k],&scratch.v[v],NULL);
            }
            done[k]=end;
        }
    }
    free(done);

    /* RESOLVE supplies full frequencies or fails the turn. No composed keys
     * means no frequency evidence. This comparison uses postings and
     * claim walks only, never the size of the structural context map. */
    double *hold = calloc((size_t)n, sizeof(double)), *walks = calloc((size_t)n, sizeof(double)), *score = calloc((size_t)n, sizeof(double));
    for (int k = 0; k < n; k++) {
        size_t cnt = lp_idmap_count(rec[k]); double norm = sqrt((double)(cnt ? cnt : 1));
        for (int j = 0; j < st->npos; j++) {
            if (!st->composed[j] || st->oov_occ[j] || st->role[j] <= 0.0 || lp_id_eq(&st->occ[j], fc->word)) continue;
            if (lp_prompt_first(st,&st->occ[j])!=j) continue;
            double info = st->df_ready ? log((1.0 + st->df_max) / (1.0 + st->df[j])) : 0.0;
            if (info > 0.0 && lp_idmap_find(rec[k], &st->occ[j]) >= 0) hold[k] += st->role[j] * info;
            for (size_t i = 0; i < cnt; i++) walks[k] += st->role[j] * visits(st, lp_idmap_key(rec[k], i), j);
        }
        hold[k] /= norm; walks[k] /= norm;
        int rank = cl[k].position > 0 ? cl[k].position : k + 1;
        score[k] = -log((double)rank) + hold[k];
    }

    double *prev = calloc((size_t)n, sizeof(double)); double ptotal = 0.0;
    if (st->lexical.has_usage) {
        int64_t *uses = calloc((size_t)n, sizeof(int64_t));
        if (n && require_probes(st,1)) {
            standings_of_ids(st->pg, ends, n, st->witness_scope, st->nwitness_scope, st->witness_scoped, NULL, uses, NULL);
            st->trips++;
            st->work.db_probes++;
        }
        for (int branch = 0; branch < n; branch++) { prev[branch] = (double)uses[branch]; ptotal += prev[branch]; }
        free(uses);
    } else if (fw->prevalence[0]) {
        keys.n=branch.n=0;
        for (int k=0;k<n;k++) {
            size_t np=fork_parts(st->rd,&ends[k],&scratch);
            for (size_t v=0;v<np;v++) {
                lp_id child=scratch.v[v];
                if (lp_id_eq(&child,fc->word) || lp_tier0_codepoint(T0,&child)>=0) continue;
                lp_push(&keys,child); lp_push(&branch,k);
            }
        }
        Ids pv={0};
        for (size_t at=0;at<keys.n;) {
            size_t len=keys.n-at; if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
            int n2=0;
            Hold *h2=holds_both_scoped(st->pg,keys.v+at,(int)len,fc->word,
                st->witness_scope,st->nwitness_scope,st->witness_scoped,&n2);
            st->trips++;
            for (int r=0;r<n2;r++) {
                int src=h2[r].src;
                if (src<0 || (size_t)src>=len || !h2[r].claim || !h2[r].stood) continue;
                size_t pos=at+(size_t)src;
                path_into(&pv,lp_path_of(h2[r].path,(size_t)h2[r].path_len));
                if (pv.n!=(fw->prevalence_pair?2:3) || !lp_id_eq(&pv.v[0],fc->word) ||
                    (!fw->prevalence_pair && !lp_id_eq(&pv.v[1],&fw->id.prevalence)) ||
                    !lp_id_eq(&pv.v[pv.n-1],&keys.v[pos])) continue;
                prev[branch.v[pos]]+=(double)h2[r].matches; ptotal+=(double)h2[r].matches;
            }
            holds_free(h2,n2); at+=len;
        }
        lp_vec_free(&pv);
    }
    if (ptotal > 0.0) for (int k = 0; k < n; k++) score[k] = log((1.0 + prev[k]) / (1.0 + ptotal)) + hold[k];

    double *inlang = calloc((size_t)n, sizeof(double));
    if (st->nlang) {
        Ids sub={0};
        keys.n=branch.n=0;
        for (int k=0;k<n;k++) {
            size_t np=fork_parts(st->rd,&ends[k],&scratch);
            for (size_t v=0;v<np;v++) if (lp_tier0_codepoint(T0,&scratch.v[v])<0) {
                lp_push(&keys,scratch.v[v]); lp_push(&branch,k);
            }
        }
        reader_prefetch_direct(st->rd,keys.v,keys.n);
        size_t words=0;
        for (size_t i=0;i<keys.n;i++) {
            size_t ns=fork_parts(st->rd,&keys.v[i],&sub), atoms=0;
            while (atoms<ns && lp_tier0_codepoint(T0,&sub.v[atoms])>=0) atoms++;
            if (!ns || atoms!=ns) continue;
            keys.v[words]=keys.v[i]; branch.v[words++]=branch.v[i];
        }
        lp_vec_free(&sub);
        size_t *known=calloc((size_t)n,sizeof *known);
        for (size_t at=0;at<words;) {
            size_t len=words-at; if (len>DB_ID_WINDOW) len=DB_ID_WINDOW;
            WordLanguage *flags=calloc(len,sizeof *flags);
            word_languages(st,keys.v+at,(int)len,flags);
            for (size_t i=0;i<len;i++) if (flags[i].known) {
                int k=branch.v[at+i];
                known[k]++; inlang[k]+=flags[i].matches;
            }
            free(flags); at+=len;
        }
        for (int k=0;k<n;k++) if (known[k]) inlang[k]/=(double)known[k];
        free(known);
    }
    lp_vec_free(&keys); lp_vec_free(&branch); lp_vec_free(&scratch);

    int best = 0;
    for (int k = 1; k < n; k++) {
        double tol = fw->sure * sqrt((walks[k] + walks[best]) / 4.0);
        if (inlang[k] > inlang[best] || (inlang[k] == inlang[best] && (score[k] > score[best] || (score[k] == score[best] && walks[k] > walks[best] + tol))))
            best = k;
    }
    int told = 0;
    for (int k = 0; k < n; k++) {
        if (k != best && (inlang[best] > inlang[k] || (inlang[best] == inlang[k] && (score[best] > score[k] || walks[best] > walks[k] + fw->sure * sqrt((walks[k] + walks[best]) / 4.0)))))
            told++;
    }
    int pick = told == n - 1 ? best : -1;
    fc->last_hold = (int)(hold[best] * 1000 + 0.5); fc->last_n = n;
    for (int k = 0; k < n; k++) lp_idmap_free(rec[k]);
    free(rec); free(ends); free(hold); free(walks); free(score); free(inlang); free(prev);
    return pick;
}

int chain_from(State *st, const lp_id *word, const lp_id *reading, lp_id *answer, ClaimStanding *last){
    int alt; ForkCtx fc = { st, word, 0, 0 };
    int steps = chain_follow(st->pg, st->rd, (Firmware *)st->fw, word, reading, NULL, fork_choice, &fc, answer, last, &alt);
    return alt >= 0 && steps > 0;
}

void lp_spectral_field_free(SpectralField *sf){
    if (!sf) return;
    lp_idmap_free(sf->idx_of);
    lp_free(sf->Y);
    memset(sf, 0, sizeof *sf);
}

void lp_spectral_field_build(State *st, const Field *fd){
    if (!st) return;
    lp_spectral_field_free(&st->spectral);
    if (!fd || fd->n <= 0) return;

    const Firmware *fw = st->fw;
    const lp_highway *hw = lp_highway_map(NULL);
    if (!fw) { st->spectral_error=-1; return; }
    lp_idmap *raw_map=lp_idmap_sized(sizeof(double));

    for (int j = 0; j < st->nocc; j++) {
        if (!st->composed[j] || !(st->role[j] > 0.0)) continue;
        if (!bit_test(&st->open, j)) continue;
        bool fresh = false;
        double *mass=lp_idmap_get(raw_map,&st->occ[j],&fresh);
        *mass=fresh ? st->role[j] : lp_cond_parallel(*mass,st->role[j]);
    }

    if (fd->n > 0) {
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
        const Cell **sorted = lp_alloc(sizeof *sorted * (size_t)fd->n);
        for (int i = 0; i < fd->n; i++) sorted[i] = &fd->c[i];
        lp_sort(sorted, (size_t)fd->n, sizeof(const Cell *), by_force_layer);
        for (int i = 0; i < fd->n; i++) {
            const Cell *x = sorted[i];
            if (x->hub || !(x->force > 0.0)) continue;
            if (lp_id_eq(&x->id, &st->prompt) || lp_id_eq(&x->id, &st->handle)) continue;
            if (st->nocc > 1 && lp_tier0_codepoint(T0, &x->id) >= 0) continue;
            lp_idmap_put(raw_map,&x->id,NULL);
        }
        lp_free(sorted);
    }

    if (lp_idmap_count(raw_map)>INT_MAX) { lp_idmap_free(raw_map); st->spectral_error=-2; return; }
    int nr=(int)lp_idmap_count(raw_map);
    if (nr<3) { lp_idmap_free(raw_map); return; }
    const lp_id *raw_nodes=lp_idmap_keys(raw_map);
    lp_strmap *pairs=lp_strmap_sized(sizeof(double));
    double hop_keep=lp_clamp01(1.0-fw->lambda);
    double lam=lp_clamp01(fw->lambda);

    for (int r = 0; r < nr; r++) {
        const Cell *x = cell_find(fd, &raw_nodes[r]);
        if (x) {
            int64_t iv = lp_idmap_find(raw_map, &x->via);
            if (iv >= 0 && iv < nr && (int)iv != r) {
                double edge_g = x->chain_conf > 0.0 ? x->chain_conf : (x->has_r && fw ? lp_confidence(&x->r, fw->k) : x->force);
                if (x->lateral_hop) edge_g = lp_cond_series(edge_g, lam);
                lp_spectral_edge(pairs,r,(int)iv,edge_g);
            } else if (!lp_id_eq(&x->via, &(lp_id){{0}})) {
                const Cell *vx = cell_find(fd, &x->via);
                if (vx) {
                    int64_t iv2 = lp_idmap_find(raw_map, &vx->via);
                    if (iv2 >= 0 && iv2 < nr && (int)iv2 != r) {
                        double g1 = vx->chain_conf > 0.0 ? vx->chain_conf : vx->force;
                        double g2 = x->chain_conf > 0.0 ? x->chain_conf : x->force;
                        double g = lp_cond_series(g1, g2);
                        if (x->lateral_hop || vx->lateral_hop) g = lp_cond_series(g, lam);
                        lp_spectral_edge(pairs,r,(int)iv2,g);
                    }
                }
            }
            for (int j = 0; j < st->nocc; j++) {
                if (!st->composed[j] || !bit_test(&st->open, j)) continue;
                int64_t ij = lp_idmap_find(raw_map, &st->occ[j]);
                if (ij < 0 || ij >= nr || (int)ij == r) continue;
                int has_dir = bit_test(&x->direct_support, j) != 0;
                int has_sup = bit_test(&x->support, j) != 0;
                if (has_dir || has_sup) {
                    double g = lp_cond_series(st->role[j], x->force);
                    if (!has_dir || x->lateral_hop) g = lp_cond_series(g, lam);
                    lp_spectral_edge(pairs,r,(int)ij,g);
                }
            }
        }
        for (int j = 0; j < st->nocc; j++) {
            if (!st->composed[j] || !bit_test(&st->open, j)) continue;
            int64_t ij = lp_idmap_find(raw_map, &st->occ[j]);
            if (ij < 0 || ij >= nr || (int)ij == r) continue;
            if (fw && fw->walks > 0 && fw->steps > 0) {
                int v = visits(st, &raw_nodes[r], j);
                if (v > 0) {
                    double gw = lp_cond_series(st->role[j], (double)v / (double)(fw->walks * fw->steps));
                    lp_spectral_edge(pairs,r,(int)ij,gw);
                }
            }
            if (st->ctx_n[j] > 0) {
                int b = beside(st, j, &raw_nodes[r]);
                if (b >= 2) {
                    double gb = lp_cond_series(st->role[j], (double)b / (double)st->ctx_n[j]);
                    lp_spectral_edge(pairs,r,(int)ij,gb);
                }
            }
        }
        int list; uint32_t slot;
        if (lp_reading_of(hw,&raw_nodes[r],&list,&slot)) {
            for (size_t b = 0; b < hw->nlists; b++) {
                if (b == (size_t)list) continue;
                int b_bank = 0;
                for (size_t bk = 0; bk < hw->nbanks; bk++) b_bank |= (hw->bank[bk].list == &hw->list[b]);
                if (b_bank) continue;
                const lp_edge *edges = NULL;
                size_t ne = lp_highway_edges(hw, hw->list[list].name, slot, hw->list[b].name, &edges);
                for (size_t e = 0; e < ne; e++) {
                    const lp_tier0_record *rec = lp_highway_at(hw, &hw->list[b], edges[e].to);
                    if (!rec) continue;
                    int64_t it = lp_idmap_find(raw_map, &rec->id);
                    if (it < 0 || it >= nr || (int)it == r) continue;
                    lp_spectral_edge(pairs,r,(int)it,hop_keep);
                }
            }
        }
    }

    lp_spectral_solve(st,raw_map,pairs);
}

double lp_spectral_commute_cond(const SpectralField *sf, const lp_id *a, const lp_id *b){
    if (!sf || !sf->ready || !a || !b) return 0.0;
    if (lp_id_eq(a, b)) return 1.0;
    int64_t ia = lp_idmap_find(sf->idx_of, a), ib = lp_idmap_find(sf->idx_of, b);
    if (ia < 0 || ib < 0 || ia >= sf->n || ib >= sf->n) return 0.0;
    /* The projection estimates resistance within a component. Connectivity
     * itself is exact, even when the projection omits null modes. */
    if (*lp_idmap_value(sf->idx_of,(size_t)ia) != *lp_idmap_value(sf->idx_of,(size_t)ib) || sf->fiedler_mode<0) return 0.0;
    double r_eff = 0.0; int used = 0;
    for (int m = sf->fiedler_mode; m < sf->k; m++) {
        double d = sf->Y[(size_t)ia * (size_t)sf->k + (size_t)m] - sf->Y[(size_t)ib * (size_t)sf->k + (size_t)m];
        double d2 = d * d;
        r_eff += d2 / sf->lambda[m];
        used++;
    }
    if (!used || !isfinite(r_eff)) return 0.0;
    return 1.0 / (1.0 + r_eff);
}

double lp_spectral_basin_align(const SpectralField *sf, const lp_id *id){
    if (!sf || !sf->ready || !id || sf->k < 1 || sf->fiedler_mode < 0 || sf->fiedler_mode >= sf->k) return 1.0;
    if (sf->basin_pos > 0.0 && sf->basin_neg > 0.0) return 1.0;
    if (!(sf->basin_pos > 0.0) && !(sf->basin_neg > 0.0)) return 1.0;
    int64_t ix = lp_idmap_find(sf->idx_of, id);
    if (ix < 0 || ix >= sf->n) return 1.0;
    double u0 = sf->Y[(size_t)ix * (size_t)sf->k + (size_t)sf->fiedler_mode];
    if (u0 * sf->dom_basin >= -1e-9) return 1.0;
    return lp_clamp01(sf->fiedler_gap);
}
