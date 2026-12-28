#include "codecs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Emit a ToolchainVerification (trust 0.90) claim carrying explicit WIN/LOSS outcome
 * bits (lp_outcome_of) anchored onto universal AST/diagnostic pattern entities — never
 * ephemeral file paths — so witnessing one bug or compiler/test fix transfers across all
 * structural variants ("find 1 bug, fix 50,000"). File-path provenance is retained
 * strictly as LP_SAID_METADATA inside the witness record envelope. */

int lp_toolchain_witness(const LpToolchainReport *rep, lp_id *claim_out, LoadStats *stats){
    if (!rep || !rep->subject || !rep->witness_name || !*rep->witness_name) return 1;

    const lp_trust_class *tc = lp_trust_class_named("ToolchainVerification");
    double trust = tc ? tc->prior : 0.90;
    double score = rep->passed ? 1.0 : 0.0;
    const char *raw_label = (rep->target_label && *rep->target_label) ? rep->target_label : NULL;

    char *norm_label = NULL;
    if (raw_label) {
        size_t llen = strlen(raw_label);
        norm_label = malloc(llen + 1u);
        if (!norm_label) return 1;
        for (size_t i = 0; i < llen; i++)
            norm_label[i] = (raw_label[i] == '\\') ? '/' : raw_label[i];
        norm_label[llen] = 0;
    }

    Ref wref   = text_ref(CTX[0], (const uint8_t *)rep->witness_name, strlen(rep->witness_name));
    const char *relation=rep->outcome_relation?rep->outcome_relation:"ToolchainVerification";
    const char *object=rep->outcome_object?rep->outcome_object:"verified";
    Ref domain = text_ref(CTX[0], (const uint8_t *)relation, strlen(relation));
    Ref vref   = text_ref(CTX[0], (const uint8_t *)object, strlen(object));

    Ref subj = *rep->subject;
    subj.said = subj.outcome = subj.position = subj.spare = 0;
    Ref cp[3] = { subj, domain, vref };
    Ref cl = said_claim(compose(cp, 3, ref_above(cp, 3)));
    cl.outcome = (uint8_t)lp_outcome_of(score, &cl.spare);
    cl.position = rep->position ? rep->position : 1u;

    File f;
    memset(&f, 0, sizeof f);
    f.path = norm_label ? norm_label : "verify";
    f.witness = wref;
    f.lineage = wref;
    f.has_lineage = 1;
    f.trust = trust;

    Event main_ev = {
        .claim = cl.id, .witnessed = cl.id,
        .score = (float)score, .enter_rating = 1500.0f,
        .position = cl.position, .kind = EV_CLAIM, .run = 1
    };
    ev_push(&f.ev, &main_ev);

    lp_vec(Ref) parts = { 0 };
    lp_push(&parts, cl);
    if (rep->constituents && rep->nconstituents) {
        Ref crel = text_ref(CTX[0], (const uint8_t *)"constituent", 11);
        lp_idmap *seen_const = lp_idmap_new();
        uint32_t next_pos = 2u;
        for (size_t i = 0; i < rep->nconstituents; i++) {
            Ref c = rep->constituents[i];
            c.said = c.outcome = c.position = c.spare = 0;
            Ref p3[3] = { c, domain, crel };
            Ref cc = said_claim(compose(p3, 3, ref_above(p3, 3)));
            cc.outcome = (uint8_t)lp_outcome_of(score, &cc.spare);

            bool fresh = false;
            size_t slot = lp_idmap_put(seen_const, &cc.id, &fresh);
            if (!fresh) {
                uint32_t ev_idx = *lp_idmap_value(seen_const, slot);
                if (ev_idx < f.ev.n && f.ev.e[ev_idx].run < (1u << LP_M_RUN_BITS) - 1u)
                    f.ev.e[ev_idx].run++;
                lp_push(&parts, cc);
                continue;
            }
            cc.position = next_pos++;
            *lp_idmap_value(seen_const, slot) = (uint32_t)f.ev.n;
            Event ce = {
                .claim = cc.id, .witnessed = cc.id,
                .score = (float)score, .enter_rating = 1500.0f,
                .position = cc.position, .kind = EV_CLAIM, .run = 1
            };
            ev_push(&f.ev, &ce);
            lp_push(&parts, cc);
        }
        lp_idmap_free(seen_const);
    }

    Ref body = parts.n == 1u ? parts.v[0] : compose(parts.v, (uint32_t)parts.n, ref_above(parts.v, parts.n));
    lp_vec_free(&parts);

    if (norm_label) {
        Ref tkey = text_ref(CTX[0], (const uint8_t *)"target", 6);
        Ref tval = text_ref(CTX[0], (const uint8_t *)norm_label, strlen(norm_label));
        Ref kv[2] = { tkey, tval };
        Ref target_meta = said_metadata(said_tuple(compose(kv, 2, ref_above(kv, 2))));
        Ref env[2] = { target_meta, body };
        body = said_record(compose(env, 2, ref_above(env, 2)));
    }

    /* Outcome bits live on occurrences and do not change content identity.
     * Bind the observation to the verdict too, so a changed outcome under
     * the same protocol cannot collide with the earlier witness trunk. */
    Ref record=wref;
    if(rep->protocol && *rep->protocol){
        Ref tag=text_ref(CTX[0],(const uint8_t *)rep->protocol,strlen(rep->protocol));
        Ref binding[]={wref,tag};
        record=compose(binding,2,ref_above(binding,2));
        Ref verdict=text_ref(CTX[0],(const uint8_t *)(rep->passed?"1":"0"),1);
        Ref observation[]={said_metadata(verdict),body};
        body=said_record(compose(observation,2,ref_above(observation,2)));
    }
    Ref tr[2] = { said_metadata(record), body };
    Ref trunk = compose(tr, 2, ref_above(tr, 2));
    f.trunk = trunk;
    f.file = trunk;
    f.has_file = 1;

    if (claim_out) *claim_out = cl.id;
    if (rep->trunk_out) *rep->trunk_out=trunk.id;

    if (!rep->conninfo || !*rep->conninfo) {
        free(f.ev.e);
        free(norm_label);
        return 0;
    }

    Fold *fold = fold_new();
    fold_events(fold, &f, 1);
    LoadStats local = { 0 };
    LoadStats *ls = stats ? stats : &local;
    LoadWitness lw = { .id = trunk.id, .lineage = wref.id, .trust = trust, .has_lineage = 1 };
    int rc = load(rep->conninfo, 1, &f, 1, ls);
    fold_free(fold);
    free(f.ev.e);
    if (rc || load_register(rep->conninfo, 1, &lw, 1, &f, 1) || merge(rep->conninfo, 1, ls)) {
        free(norm_label);
        return 1;
    }
    free(norm_label);
    return 0;
}
