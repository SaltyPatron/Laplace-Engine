/* Terminal trust follows the selected proof. Navigation may have a better
 * standing on another claim. Hop and branching costs only rank paths. */
#include "program_evidence.h"
#include "program_endpoints.h"

/* Explicitly scoped navigation has already folded these exact witnesses.
 * Reuse that standing only when no source is removed by factual policy. */
static bool testimony_narrows(const State *st){
    if (!st->fw->nobservation_witness) return false;
    if (!st->witness_scoped || (st->pg && !st->registered_sources)) return true;
    for (int i=0;i<st->nwitness_scope;i++)
        if (lp_observation_source(st,st->witness_scope+i)) return true;
    return false;
}

/* Preserve the caller's full navigation scope. Intersect only factual
 * testimony and ordered continuation sources with the firmware policy. */
bool lp_program_testimony_scope(State *st,const lp_id **ids,int *count,int *scoped){
    *ids=st->witness_scope;
    *count=st->nwitness_scope;
    *scoped=st->witness_scoped;
    if (st->pg && st->fw->nobservation_witness && !lp_program_witnesses(st)) return false;
    if (!testimony_narrows(st)) return !*scoped || *count>0;
    if (!st->testimony_scope) {
        if (!*scoped) {
            const lp_idmap *reg=lp_program_witnesses(st);
            if (!reg) return false;
            *ids=lp_idmap_keys(reg);
            *count=(int)lp_idmap_count(reg);
        }
        st->testimony_scope=lp_idmap_new();
        for (int j=0;j<*count;j++) {
            const lp_id *source=*ids+j;
            if (!lp_observation_source(st,source))
                lp_idmap_put(st->testimony_scope,source,NULL);
        }
    }
    *ids=lp_idmap_keys(st->testimony_scope);
    *count=(int)lp_idmap_count(st->testimony_scope);
    *scoped=1;
    return *count>0;
}

/* Navigation may see source code. Before counting distinct trajectories as
 * factual corroboration, require a direct or inherited content witness on
 * each trajectory. Keep the order of the caller's keys across transfers. */
void lp_program_testimony_paths(State *st,lp_idmap *paths){
    size_t n=lp_idmap_count(paths);
    /* An ancestor returned by ABOVE has no inherited query scope. Even
     * when every selected witness may testify, its parents must qualify
     * independently. An empty explicit scope can never grant access. */
    if (!n || !st->pg || (!st->witness_scoped && !testimony_narrows(st))) return;
    const lp_id *scope=NULL, *keys=lp_idmap_keys(paths);
    int ns=0,scoped=0;
    if (!lp_program_testimony_scope(st,&scope,&ns,&scoped) || !scoped) {
        lp_idmap_clear(paths);
        return;
    }
    /* Same read snapshot and factual witness set as terminal_confidence.
     * A permission to use a trajectory says nothing about its standing.
     * Keep both positive and negative decisions, never incomplete pages. */
    if (!st->path_testimony) st->path_testimony=lp_idmap_sized(sizeof(uint8_t));
    Ids needed={0};
    for (size_t i=0;i<n;i++)
        if (!lp_idmap_lookup(st->path_testimony,keys+i)) lp_push(&needed,keys[i]);
    size_t base=0;
    while (base<needed.n && require_probes(st,1)) {
        size_t count=needed.n-base;
        if (count>DB_ID_WINDOW) count=DB_ID_WINDOW;
        Args args={0};
        arg_ids(&args,needed.v+base,count);
        arg_ids(&args,scope,(size_t)ns);
        PGresult *q=call_st(st,LP_SQL_TESTIFIED_ENTITIES,&args);
        args_free(&args);
        if (!q) { st->path_error=1; break; }
        uint8_t *allowed=lp_zalloc(count);
        for (int r=0;r<PQntuples(q);r++) {
            int64_t ordinal=col_i64(q,r,0);
            if (ordinal<1 || (size_t)ordinal>count || PQgetlength(q,r,1)!=sizeof(lp_id) ||
                allowed[ordinal-1] || !lp_id_eq(col_id(q,r,1),needed.v+base+ordinal-1)) {
                st->path_error=1;
                break;
            }
            allowed[ordinal-1]=1;
        }
        PQclear(q);
        if (!st->path_error) for (size_t i=0;i<count;i++)
            *(uint8_t *)lp_idmap_get(st->path_testimony,needed.v+base+i,NULL)=allowed[i];
        lp_free(allowed);
        if (st->path_error) break;
        base+=count;
    }
    Ids visible={0};
    if (base==needed.n && !st->path_error)
        for (size_t i=0;i<n;i++) {
            const uint8_t *allowed=lp_idmap_lookup(st->path_testimony,keys+i);
            if (allowed && *allowed) lp_push(&visible,keys[i]);
        }
    lp_vec_free(&needed);
    lp_idmap_clear(paths);
    for (size_t i=0;i<visible.n;i++) lp_idmap_put(paths,visible.v+i,NULL);
    lp_vec_free(&visible);
}

static int local_trust(const State *st, const Cell *x, lp_id proof, double *trust){
    if (missing(proof)) { *trust = 0.0; return 1; }
    if (lp_ordered_evidence(x, proof)) { *trust = x->evidence_conf; return 1; }
    /* A navigation standing may contain observation-only votes. */
    if (x && x->has_r && eq(proof, x->claim_id) && !testimony_narrows(st)) {
        *trust = lp_confidence(&x->r, st->fw->k);
        return 1;
    }
    const double *cached = st->terminal_confidence ?
        lp_idmap_lookup(st->terminal_confidence, &proof) : NULL;
    if (!cached) return 0;
    *trust = *cached;
    return 1;
}

double lp_terminal_trust(const State *st, const Cell *x, lp_id proof){
    double trust;
    return local_trust(st, x, proof, &trust) ? trust : 0.0;
}

int lp_terminal_admitted(const State *st, const Cell *x, lp_id proof){
    if (!catalog_time(st,&proof,x?&x->evidence_support:NULL,NULL)) return 0;
    if (!st->pg) return 1;
    double c=lp_terminal_trust(st,x,proof);
    return (!st->fw->nobservation_witness || c>0.0) && c>=st->fw->confidence_floor;
}

static void collect_terminal(const State *st, const Cell *x, lp_id proof, lp_idmap *ids){
    double trust;
    if (!local_trust(st, x, proof, &trust)) lp_idmap_put(ids, &proof, NULL);
}

/* Resolve distinct uncached claims in one set per transport window.
 * Cache a missing standing too, but never cache an unfinished batch. */
static int resolve_set(State *st, lp_idmap *ids){
    const size_t count = lp_idmap_count(ids);
    const lp_id *keys = lp_idmap_keys(ids);
    const lp_id *scope=NULL;
    int ns=0,scoped=0;
    if (count && !lp_program_testimony_scope(st,&scope,&ns,&scoped)) {
        lp_idmap_free(ids);
        return !st->path_error && !envelope_hit(st);
    }
    if (count && !st->terminal_confidence)
        st->terminal_confidence = lp_idmap_sized(sizeof(double));
    size_t at = 0;
    while (at < count && require_probes(st, 1)) {
        size_t len = count - at;
        if (len > DB_ID_WINDOW) len = DB_ID_WINDOW;
        lp_rating *ratings = lp_zalloc(len * sizeof *ratings);
        uint8_t *has = lp_zalloc(len);
        standings_of_ids(st->pg, keys + at, (int)len, scope, ns, scoped, ratings, NULL, has);
        st->work.db_probes++;
        st->trips++;
        for (size_t i = 0; i < len; i++) {
            st->work.rows_scanned += has[i] != 0;
            double *value = lp_idmap_get(st->terminal_confidence, &keys[at+i], NULL);
            *value = has[i] ? lp_confidence(&ratings[i], st->fw->k) : 0.0;
        }
        lp_free(has);
        lp_free(ratings);
        at += len;
    }
    lp_idmap_free(ids);
    return at == count;
}

int lp_terminal_field(State *st, const Field *fd, const Bits *anchors){
    if (!st->pg || (!(st->fw->confidence_floor > 0.0) && !testimony_narrows(st))) return 1;
    lp_idmap *ids = lp_idmap_new();
    for (int i = 0; i < fd->n; i++) {
        const Cell *x = &fd->c[i];
        if (x->has_r && !x->lateral_hop && x->evidence_conf > 0.0 &&
            bit_count_and(&x->direct_support, anchors) &&
            bit_count_and(&x->evidence_support, anchors))
            collect_terminal(st, x, x->evidence, ids);
    }
    return resolve_set(st, ids);
}

static lp_id proof_of(const Prop *p, const Cell *x){
    return missing(p->chain_claim) && x ? x->evidence : p->chain_claim;
}

/* A displayed label, its operand and the names of predicates all belong
 * to the proof. Scope them in the same batch as the terminal statement. */
static void collect_catalog(const State *st,const Cell *x,lp_idmap *ids){
    if (!missing(x->binding_claim)) collect_terminal(st,NULL,x->binding_claim,ids);
    for (size_t k=x->catalog_proof;k;k=st->catalog.v[k-1].previous)
        collect_terminal(st,NULL,st->catalog.v[k-1].claim,ids);
    for (size_t k=x->catalog_bindings;k;k=st->bindings.v[k-1].previous) {
        const CatalogBinding *b=st->bindings.v+k-1;
        collect_terminal(st,NULL,b->statement,ids);
        collect_terminal(st,NULL,b->label,ids);
        for (size_t j=b->dates;j;j=st->catalog.v[j-1].previous)
            collect_terminal(st,NULL,st->catalog.v[j-1].claim,ids);
    }
}

static bool supported_links(const State *st,size_t head){
    for (size_t k=head;k;k=st->catalog.v[k-1].previous)
        if (!lp_terminal_admitted(st,NULL,st->catalog.v[k-1].claim)) return false;
    return true;
}

/* A distinct relation can disambiguate an operand without creating a
 * second witness. Never combine two senses of the same surface, two
 * occurrences with different obligations, or copies of one predicate. */
static void binding_support(State *st,const Cell *x,Prop *p){
    const CatalogBinding *chosen=NULL;
    for (size_t k=x->catalog_bindings;k;k=st->bindings.v[k-1].previous) {
        const CatalogBinding *b=st->bindings.v+k-1;
        if (eq(b->statement,x->evidence) && bit_equal(&b->positions,&x->evidence_support)) {
            chosen=b;
            break;
        }
    }
    if (!chosen) return;
    lp_idmap *seen=lp_idmap_new();
    lp_idmap_put(seen,&chosen->predicate,NULL);
    for (size_t k=x->catalog_bindings;k;k=st->bindings.v[k-1].previous) {
        const CatalogBinding *b=st->bindings.v+k-1;
        if (!eq(chosen->operand,b->operand) || !bit_equal(&chosen->positions,&b->positions) ||
            lp_idmap_find(seen,&b->predicate)>=0 || !lp_terminal_admitted(st,x,b->statement) ||
            !lp_terminal_admitted(st,NULL,b->label) || !supported_links(st,b->dates)) continue;
        lp_idmap_put(seen,&b->predicate,NULL);
        p->bindings++;
        p->binding_proof=catalog_append(st,p->binding_proof,b->statement);
        p->binding_proof=catalog_append(st,p->binding_proof,b->label);
        p->binding_proof=catalog_dates_proof(st,p->binding_proof,&b->statement);
    }
    lp_idmap_free(seen);
}

int lp_terminal_proposals(State *st, const Field *fd, Prop *pp, int n){
    if (!st->pg || !n) return n;
    lp_idmap *ids = lp_idmap_new();
    bool bindings=false;
    for (int i=0;i<st->fw->nelect;i++) bindings |= st->fw->elect[i]==FW_E_BINDINGS;
    for (int i = 0; i < n; i++) {
        if (pp[i].kind != P_CHAIN) continue;
        const Cell *x = fd->m ? cell_find(fd, &pp[i].id) : NULL;
        lp_id proof=proof_of(&pp[i],x);
        collect_terminal(st,x,proof,ids);
        if (x && x->catalog_proof && eq(proof,x->evidence)) collect_catalog(st,x,ids);
    }
    if (!resolve_set(st, ids)) return 0;
    int kept = 0;
    for (int i = 0; i < n; i++) {
        if (pp[i].kind == P_CHAIN) {
            const Cell *x = fd->m ? cell_find(fd, &pp[i].id) : NULL;
            lp_id proof=proof_of(&pp[i],x);
            if (!lp_terminal_admitted(st,x,proof)) { st->refused++; continue; }
            if (x && x->catalog_proof && eq(proof,x->evidence)) {
                if (!supported_links(st,x->catalog_proof) ||
                    (!missing(x->binding_claim) && !lp_terminal_admitted(st,NULL,x->binding_claim))) {
                    st->refused++;
                    continue;
                }
                if (bindings) binding_support(st,x,pp+i);
            }
            if (st->fw->nobservation_witness) {
                double trust=lp_terminal_trust(st,x,proof);
                if (pp[i].conf>trust) pp[i].conf=trust;
            }
        }
        pp[kept++] = pp[i];
    }
    return kept;
}
