/* Multi-Channel Substrate Extraction & Glicko-2 Fisher Attribution for Mold-a-Model (Sequence 25 / Export.md §25.2-25.7). */
#include "mold_internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char  *wit_hex;
    char  *lineage_str;
    double trust;
} WitMeta;

typedef struct {
    size_t first;
    size_t count;
} ClaimSpan;

typedef struct {
    char  *wit;
    char  *lin;
    double share;
} ClaimAttribution;

void lp_mold_resolve_claim_attributions(PGconn *pg, const lp_idmap *touched_claims,
                                       const lp_id *wscope, int nwscope, int scoped,
                                       const Firmware *fw, int has_fw,
                                       EdgeBuf *ebufs, size_t n_planes,
                                       LpMoldFact *qa_facts, size_t *n_qa_facts){
    size_t n_tc = lp_idmap_count(touched_claims);
    if (n_tc == 0) return;

    lp_idmap *wmeta_map = lp_idmap_sized(sizeof(WitMeta));
    {
        Args wa = { 0 };
        PGresult *wq = db_call_try(pg, LP_SQL_WITNESSES_NAMED, &wa, NULL, 0);
        args_free(&wa);
        if (wq) {
            for (int r = 0; r < PQntuples(wq); r++) {
                const lp_id *wid = col_id(wq, r, 0);
                double wtrust = col_f64(wq, r, 1);
                char whex[33], lhex[33];
                lp_id_hex(wid, whex);
                if (!PQgetisnull(wq, r, 2)) lp_id_hex(col_id(wq, r, 2), lhex);
                else memcpy(lhex, whex, 33);
                const char *wname = col_str(wq, r, 4);
                bool fresh = false;
                WitMeta *wm = lp_idmap_get(wmeta_map, wid, &fresh);
                if (fresh) {
                    wm->wit_hex = strdup((wname && *wname) ? wname : whex);
                    wm->lineage_str = strdup(lhex);
                    wm->trust = wtrust;
                }
            }
            PQclear(wq);
        }
    }

    lp_idmap *c2span = lp_idmap_sized(sizeof(ClaimSpan));
    ClaimAttribution *cattrs = NULL;
    size_t n_cattrs = 0, cap_cattrs = 0;
    const lp_id *tc_keys = lp_idmap_keys(touched_claims);

    for (size_t off = 0; off < n_tc; off += (size_t)DB_ID_WINDOW) {
        size_t chunk = n_tc - off < (size_t)DB_ID_WINDOW ? n_tc - off : (size_t)DB_ID_WINDOW;
        int natt = 0;
        Attested *att = attested(pg, tc_keys + off, (int)chunk, &natt, NULL);
        if (!att || natt <= 0) { free(att); continue; }

        int i = 0;
        while (i < natt) {
            lp_id cid = att[i].claim;
            int j = i;
            while (j < natt && lp_id_eq(&att[j].claim, &cid)) j++;

            size_t kcap = (size_t)(j - i);
            lp_series_entry *sent = malloc(sizeof(lp_series_entry) * kcap);
            lp_id *wtrunk = malloc(sizeof(lp_id) * kcap);
            size_t nk = 0;

            for (int r = i; r < j; r++) {
                if (!att[r].witness) continue;
                if (scoped) {
                    int in_scope = 0;
                    for (int wi = 0; wi < nwscope && !in_scope; wi++)
                        in_scope = lp_id_eq(&att[r].trunk, &wscope[wi]);
                    if (!in_scope) continue;
                }
                lp_id dep_root = att[r].trunk;
                WitMeta *wm = lp_idmap_lookup(wmeta_map, &att[r].trunk);
                if (lp_mold_is_refused_witness(fw, has_fw, &att[r].trunk, wm ? wm->wit_hex : NULL)) continue;
                if (wm && wm->lineage_str && strlen(wm->lineage_str) == 32u)
                    (void)lp_id_unhex(wm->lineage_str, &dep_root);
                lp_series_entry se;
                if (lp_series_attested(dep_root, (double)att[r].games, att[r].score, att[r].trust, &se)) {
                    wtrunk[nk] = att[r].trunk;
                    sent[nk++] = se;
                }
            }

            if (nk > 0) {
                lp_rating prior = lp_rating_stock();
                lp_standing st_out;
                lp_series_information *infos = malloc(sizeof(lp_series_information) * nk);
                size_t ninfo = 0;
                bool eval_ok = lp_series_evaluate(&prior, sent, nk, &st_out, infos, nk, &ninfo);

                double info_sum = 0.0;
                if (eval_ok) {
                    for (size_t z = 0; z < ninfo; z++) if (infos[z].information > 0.0) info_sum += infos[z].information;
                }

                size_t span_first = n_cattrs;
                if (eval_ok && info_sum > 0.0) {
                    for (size_t z = 0; z < ninfo; z++) {
                        if (!(infos[z].information > 0.0)) continue;
                        lp_id rep_w = infos[z].dependence_root;
                        for (size_t q = 0; q < nk; q++) {
                            if (lp_id_eq(&sent[q].dependence_root, &infos[z].dependence_root)) {
                                rep_w = wtrunk[q];
                                break;
                            }
                        }
                        WitMeta *wm = lp_idmap_lookup(wmeta_map, &rep_w);
                        char whex[33], lhex[33];
                        lp_id_hex(&rep_w, whex);
                        lp_id_hex(&infos[z].dependence_root, lhex);
                        if (n_cattrs == cap_cattrs) {
                            cap_cattrs = cap_cattrs ? cap_cattrs * 2u : 256u;
                            cattrs = xrealloc(cattrs, sizeof(ClaimAttribution) * cap_cattrs);
                        }
                        cattrs[n_cattrs++] = (ClaimAttribution){
                            .wit = strdup(wm ? wm->wit_hex : whex),
                            .lin = strdup(wm ? wm->lineage_str : lhex),
                            .share = infos[z].information / info_sum
                        };
                    }
                } else {
                    WitMeta *wm = lp_idmap_lookup(wmeta_map, &wtrunk[0]);
                    char whex[33], lhex[33];
                    lp_id_hex(&wtrunk[0], whex);
                    lp_id_hex(&sent[0].dependence_root, lhex);
                    if (n_cattrs == cap_cattrs) {
                        cap_cattrs = cap_cattrs ? cap_cattrs * 2u : 256u;
                        cattrs = xrealloc(cattrs, sizeof(ClaimAttribution) * cap_cattrs);
                    }
                    cattrs[n_cattrs++] = (ClaimAttribution){
                        .wit = strdup(wm ? wm->wit_hex : whex),
                        .lin = strdup(wm ? wm->lineage_str : lhex),
                        .share = 1.0
                    };
                }
                size_t span_cnt = n_cattrs - span_first;
                if (span_cnt > 0) {
                    bool fresh = false;
                    ClaimSpan *sp = lp_idmap_get(c2span, &cid, &fresh);
                    if (fresh) *sp = (ClaimSpan){ span_first, span_cnt };
                }
                free(infos);
            }
            free(sent); free(wtrunk);
            i = j;
        }
        free(att);
    }

    static const lp_id zero_id = { { 0 } };
    int has_refused_wit = (has_fw && fw && fw->nrefuse_witness > 0);
    for (size_t p = 0; p < n_planes; p++) {
        size_t orig_n = ebufs[p].n;
        for (size_t e = 0; e < orig_n; e++) {
            if (ebufs[p].witnesses[e] || lp_id_eq(&ebufs[p].claim_ids[e], &zero_id)) continue;
            ClaimSpan *sp = lp_idmap_lookup(c2span, &ebufs[p].claim_ids[e]);
            if (!sp || sp->count == 0) {
                /* If firmware refused witnesses and every witness for this claim
                 * was excluded, drop its weight so it never enters exported tensors. */
                if (has_refused_wit && lp_idmap_find(touched_claims, &ebufs[p].claim_ids[e]) >= 0)
                    ebufs[p].weights[e] = 0.0;
                continue;
            }
            double base_w = ebufs[p].weights[e];
            lp_id cid = ebufs[p].claim_ids[e];
            int r0 = ebufs[p].rows[e], c0 = ebufs[p].cols[e];
            const ClaimAttribution *a0 = &cattrs[sp->first];
            ebufs[p].weights[e] = base_w * a0->share;
            ebufs[p].witnesses[e] = strdup(a0->wit);
            ebufs[p].lineages[e] = strdup(a0->lin);
            for (size_t k = 1; k < sp->count; k++) {
                const ClaimAttribution *ak = &cattrs[sp->first + k];
                lp_mold_eb_push_full(&ebufs[p], r0, c0, base_w * ak->share, &cid, ak->wit, ak->lin);
            }
        }
    }

    if (has_refused_wit && qa_facts && n_qa_facts && *n_qa_facts > 0) {
        size_t kept = 0;
        for (size_t fi = 0; fi < *n_qa_facts; fi++) {
            if (!lp_id_eq(&qa_facts[fi].claim_id, &zero_id) &&
                lp_idmap_find(touched_claims, &qa_facts[fi].claim_id) >= 0) {
                ClaimSpan *sp = lp_idmap_lookup(c2span, &qa_facts[fi].claim_id);
                if (!sp || sp->count == 0) continue;
            }
            qa_facts[kept++] = qa_facts[fi];
        }
        *n_qa_facts = kept;
    }

    for (size_t i = 0; i < n_cattrs; i++) { free(cattrs[i].wit); free(cattrs[i].lin); }
    free(cattrs);
    lp_idmap_free(c2span);
    for (size_t i = 0; i < lp_idmap_count(wmeta_map); i++) {
        WitMeta *wm = lp_idmap_at(wmeta_map, i);
        free(wm->wit_hex); free(wm->lineage_str);
    }
    lp_idmap_free(wmeta_map);
}

