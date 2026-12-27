/* Laplace handle-stream REALIZE renderer (`laplace realize`):
 * Resolves a stream of content-addressed BLAKE3-128 handles (`<lp:32-hex>` or bare 32-hex)
 * emitted by a molded GGUF/SafeTensors dumb terminal (or any substrate operator) back into
 * lossless physical form via `physicality`, optional CILI highway localization (`--lang`),
 * optional witness-entitlement gating (`--witness`), and witness/Glicko-2 provenance. */
#include "mold_internal.h"
#include "laplace/json.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int is_hex_n(const char *s, size_t n){
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return 0;
    }
    return 1;
}

static void extract_handles_from_text(const char *s, size_t len, Ids *out){
    size_t i = 0;
    while (i < len) {
        if (i + 37u <= len && !memcmp(s + i, "<lp:", 4) && s[i + 36u] == '>' && is_hex_n(s + i + 4u, 32u)) {
            lp_id id;
            if (lp_id_unhex(s + i + 4u, &id)) lp_push(out, id);
            i += 37u;
            continue;
        }
        if (i + 32u <= len && is_hex_n(s + i, 32u) &&
            (i == 0 || !isalnum((unsigned char)s[i - 1])) &&
            (i + 32u == len || !isalnum((unsigned char)s[i + 32u]))) {
            lp_id id;
            if (lp_id_unhex(s + i, &id)) lp_push(out, id);
            i += 32u;
            continue;
        }
        i++;
    }
}

static void collect_equiv_codes(PGconn *pg, const Lexicalization *lx, const lp_id *code, lp_idmap *out){
    lp_idmap_put(out, code, NULL);
    if (!lx || lx->neq <= 0) return;
    Ids q = { 0 };
    lp_push(&q, *code);
    Ids pts = { 0 };
    for (size_t qi = 0; qi < q.n && qi < 16u; qi++) {
        for (int e = 0; e < lx->neq; e++) {
            int nh = 0;
            Hold *h = holds_both_scoped(pg, &q.v[qi], 1, &lx->eq[e], NULL, 0, 0, &nh);
            for (int r = 0; r < nh; r++) {
                if (!h[r].claim || !h[r].stood) continue;
                path_into(&pts, lp_path_of(h[r].path, (size_t)h[r].path_len));
                if (pts.n < 3) continue;
                int o = lp_tuple_other(pts.v, pts.n, &q.v[qi]);
                if (o < 0) continue;
                bool fresh = false;
                lp_idmap_put(out, &pts.v[o], &fresh);
                if (fresh) lp_push(&q, pts.v[o]);
            }
            holds_free(h, nh);
        }
    }
    lp_vec_free(&pts);
    lp_vec_free(&q);
}

static char *localize_via_cili(PGconn *pg, Reader *rd, const Firmware *fw, const Lexicalization *lx,
                               const lp_idmap *target_langs, const lp_id *handle,
                               const lp_id *wscope, int nwscope, int scoped){
    if (!lx || !target_langs || lp_idmap_count(target_langs) == 0) return NULL;
    double fw_k = fw->k > 0.0 ? fw->k : 2.0;

    /* Walk handle -> Sense -> CILI concept (or directly if handle already is a CILI concept). */
    Ids concepts = { 0 };
    double *c_score = NULL;
    size_t c_cap = 0;
    Ids pts = { 0 };

    int ns = 0;
    Hold *hs = holds_both_scoped(pg, handle, 1, &lx->sense, wscope, nwscope, scoped, &ns);
    lp_idmap *sense_map = lp_idmap_new();
    double *sense_conf = calloc((size_t)(ns ? ns : 1), sizeof(double));
    for (int r = 0; r < ns; r++) {
        if (!hs[r].claim || !hs[r].stood) continue;
        path_into(&pts, lp_path_of(hs[r].path, (size_t)hs[r].path_len));
        if (pts.n < 3) continue;
        int o = lp_tuple_other(pts.v, pts.n, handle);
        if (o < 0) continue;
        bool fresh = false;
        size_t si = lp_idmap_put(sense_map, &pts.v[o], &fresh);
        double conf = lp_confidence(&hs[r].r, fw_k);
        if (fresh || conf > sense_conf[si]) sense_conf[si] = conf;
    }
    holds_free(hs, ns);

    size_t n_senses = lp_idmap_count(sense_map);
    if (n_senses > 0) {
        const lp_id *sids = lp_idmap_keys(sense_map);
        long long *uses = calloc(n_senses, sizeof(long long));
        {
            Args ga = { 0 };
            arg_ids(&ga, sids, n_senses);
            PGresult *gq = db_call_try(pg, LP_SQL_ATTESTATION_GAMES, &ga, NULL, 0);
            args_free(&ga);
            if (gq) {
                for (int j = 0; j < PQntuples(gq); j++) {
                    int ent = (int)col_i64(gq, j, 0) - 1;
                    long long v = (long long)col_i64(gq, j, 1);
                    if (ent >= 0 && (size_t)ent < n_senses && v > uses[ent]) uses[ent] = v;
                }
                PQclear(gq);
            }
        }
        int nps = 0;
        Hold *sp = paths_of(pg, sids, (int)n_senses, &nps);
        lp_idmap *cseen = lp_idmap_sized(sizeof(size_t));
        for (int r = 0; r < nps; r++) {
            int s = sp[r].src;
            if (s < 0 || (size_t)s >= n_senses) continue;
            path_into(&pts, lp_path_of(sp[r].path, (size_t)sp[r].path_len));
            if ((int)pts.n != lx->np) continue;
            const lp_id *cid = &pts.v[lx->concept];
            double sc = sense_conf[s] * (1.0 + log1p((double)uses[s]));
            bool fresh = false;
            size_t *slot = lp_idmap_get(cseen, cid, &fresh);
            if (fresh) {
                if (concepts.n == c_cap) {
                    c_cap = c_cap ? c_cap * 2u : 8u;
                    c_score = xrealloc(c_score, sizeof(double) * c_cap);
                }
                *slot = concepts.n;
                c_score[concepts.n] = sc;
                lp_push(&concepts, *cid);
            } else if (sc > c_score[*slot]) {
                c_score[*slot] = sc;
            }
        }
        holds_free(sp, nps);
        lp_idmap_free(cseen);
        free(uses);
    } else {
        /* Handle itself may already be a CILI concept (e.g. i46360). */
        c_score = malloc(sizeof(double));
        c_score[0] = 1.0;
        lp_push(&concepts, *handle);
    }
    lp_idmap_free(sense_map);
    free(sense_conf);

    /* Pick the top-scored concept that has a target-language lexicalization. */
    char *result = NULL;
    if (concepts.n > 0) {
        size_t *ord = malloc(sizeof(size_t) * concepts.n);
        for (size_t i = 0; i < concepts.n; i++) ord[i] = i;
        for (size_t i = 1; i < concepts.n; i++) {
            size_t v = ord[i], j = i;
            while (j > 0 && c_score[ord[j - 1]] < c_score[v]) { ord[j] = ord[j - 1]; j--; }
            ord[j] = v;
        }
        size_t try_n = concepts.n < 8u ? concepts.n : 8u;
        lp_id *top_c = malloc(sizeof(lp_id) * try_n);
        for (size_t i = 0; i < try_n; i++) top_c[i] = concepts.v[ord[i]];

        int nh = 0;
        int *hub = calloc(try_n * 2u, sizeof(int));
        Hold *h = holds_capped_scoped(pg, top_c, (int)try_n, 256, 0, 3, wscope, nwscope, scoped, hub, &nh);
        free(hub);

        Ids tgt_senses = { 0 };
        int *tgt_cidx = malloc(sizeof(int) * (size_t)(nh ? nh : 1));
        for (int r = 0; r < nh; r++) {
            int s = h[r].src;
            if (s < 0 || (size_t)s >= try_n) continue;
            path_into(&pts, lp_path_of(h[r].path, (size_t)h[r].path_len));
            if ((int)pts.n == lx->np && lp_id_eq(&pts.v[lx->concept], &top_c[s]) &&
                lp_idmap_find(target_langs, &pts.v[lx->lang]) >= 0) {
                tgt_cidx[tgt_senses.n] = s;
                lp_push(&tgt_senses, h[r].entity);
            }
        }
        holds_free(h, nh);

        if (tgt_senses.n > 0) {
            int nd = 0;
            Hold *dn = holds_both_scoped(pg, tgt_senses.v, (int)tgt_senses.n, &lx->sense,
                                         wscope, nwscope, scoped, &nd);
            int best_cidx = INT_MAX;
            double best_conf = -1.0;
            lp_id best_word = { { 0 } };
            int found = 0;
            for (int r = 0; r < nd; r++) {
                if (!dn[r].claim || !dn[r].stood) continue;
                int ts = dn[r].src;
                if (ts < 0 || (size_t)ts >= tgt_senses.n) continue;
                path_into(&pts, lp_path_of(dn[r].path, (size_t)dn[r].path_len));
                if (pts.n < 3) continue;
                int o = lp_tuple_other(pts.v, pts.n, &tgt_senses.v[ts]);
                if (o < 0) continue;
                int ci = tgt_cidx[ts];
                double conf = lp_confidence(&dn[r].r, fw_k);
                if (!found || ci < best_cidx || (ci == best_cidx && conf > best_conf)) {
                    found = 1;
                    best_cidx = ci;
                    best_conf = conf;
                    best_word = pts.v[o];
                }
            }
            holds_free(dn, nd);
            if (found) {
                reader_want(rd, &best_word);
                result = reader_text(rd, &best_word, 512);
            }
        }
        lp_vec_free(&tgt_senses);
        free(tgt_cidx);
        free(top_c);
        free(ord);
    }
    lp_vec_free(&concepts);
    lp_vec_free(&pts);
    free(c_score);
    return result;
}

int cmd_realize(int argc, char **argv){
    const char *conninfo = laplace_db();
    const char *lang_arg = NULL;
    int want_prov = 0, want_json = 0;
    const char *wit_args[64];
    size_t n_wit_args = 0;
    Ids handles = { 0 };

    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "-d") && a + 1 < argc) conninfo = argv[++a];
        else if (!strcmp(argv[a], "--lang") && a + 1 < argc) lang_arg = argv[++a];
        else if (!strcmp(argv[a], "--provenance")) want_prov = 1;
        else if (!strcmp(argv[a], "--json")) want_json = 1;
        else if (!strcmp(argv[a], "--witness") && a + 1 < argc) {
            if (n_wit_args >= 64u) { fprintf(stderr, "laplace realize: too many --witness arguments\n"); return 2; }
            wit_args[n_wit_args++] = argv[++a];
        } else if (!strcmp(argv[a], "-h") || !strcmp(argv[a], "--help")) {
            fprintf(stderr, "usage: laplace realize [-d conninfo] [--lang CODE] [--provenance] [--json] [--witness W ...] [HANDLE...]\n");
            lp_vec_free(&handles);
            return 0;
        } else if (argv[a][0] == '-' && argv[a][1] != '\0') {
            fprintf(stderr, "laplace realize: unrecognized option '%s'\n", argv[a]);
            lp_vec_free(&handles);
            return 2;
        } else {
            extract_handles_from_text(argv[a], strlen(argv[a]), &handles);
        }
    }

    if (handles.n == 0) {
        lp_buf in = { 0 };
        char chunk[4096];
        size_t nr;
        while ((nr = fread(chunk, 1, sizeof chunk, stdin)) > 0) lp_buf_put(&in, chunk, nr);
        if (in.n > 0) extract_handles_from_text((const char *)in.b, in.n, &handles);
        lp_buf_free(&in);
    }

    if (handles.n == 0) {
        if (want_json) puts("{\"handles\":[],\"text\":\"\"}");
        else puts("");
        lp_vec_free(&handles);
        return 0;
    }

    tier0_open(NULL);
    lp_text *tx = lp_text_new(T0);
    PGconn *pg = db_read(conninfo);

    /* Load witness directory for --witness resolution and --provenance display names. */
    lp_idmap *wname_map = lp_idmap_sized(sizeof(char *));
    lp_id scoped_wits[64];
    {
        Args wa = { 0 };
        PGresult *wq = db_call_try(pg, LP_SQL_WITNESSES_NAMED, &wa, NULL, 0);
        args_free(&wa);
        if (wq) {
            for (int r = 0; r < PQntuples(wq); r++) {
                const lp_id *wid = col_id(wq, r, 0);
                const char *nm = col_str(wq, r, 4);
                bool fresh = false;
                char **slot = lp_idmap_get(wname_map, wid, &fresh);
                if (fresh) {
                    char hex[33];
                    lp_id_hex(wid, hex);
                    *slot = strdup((nm && *nm) ? nm : hex);
                }
            }
            for (size_t i = 0; i < n_wit_args; i++) {
                int resolved = 0;
                if (strlen(wit_args[i]) == 32u && lp_id_unhex(wit_args[i], &scoped_wits[i])) {
                    resolved = 1;
                } else {
                    for (int r = 0; r < PQntuples(wq); r++) {
                        const char *nm = col_str(wq, r, 4);
                        if (nm && !strcasecmp(nm, wit_args[i])) {
                            scoped_wits[i] = *col_id(wq, r, 0);
                            resolved = 1;
                            break;
                        }
                    }
                }
                if (!resolved) {
                    fprintf(stderr, "laplace realize: witness '%s' not found in substrate\n", wit_args[i]);
                    PQclear(wq);
                    goto fail_clean;
                }
            }
            PQclear(wq);
        } else if (n_wit_args > 0) {
            fprintf(stderr, "laplace realize: failed to query substrate witnesses\n");
            goto fail_clean;
        }
    }

    int scoped = n_wit_args > 0 ? 1 : 0;
    size_t nh = handles.n;
    int *tiers = calloc(nh, sizeof(int));
    uint8_t *exists = calloc(nh, 1);
    uint8_t *auth_ok = calloc(nh, 1);
    tiers_of(pg, handles.v, (int)nh, tiers);
    posting_stats_of(pg, handles.v, (int)nh, NULL, exists, NULL);

    if (!scoped) {
        memcpy(auth_ok, exists, nh);
    } else {
        /* Strict witness-scoped authorization: only rows attested by or structurally
         * held within scoped_wits grant access (never treat unscoped hub flags as auth). */
        int *hub = calloc(nh * 2u, sizeof(int));
        ForwardHolders fh = forward_holders(pg, handles.v, (int)nh, 16, scoped_wits, (int)n_wit_args, 1, hub, 3, (LpFormFilter){0});
        for (int r = 0; r < fh.n; r++) {
            if (fh.rows[r].src >= 0 && (size_t)fh.rows[r].src < nh) auth_ok[fh.rows[r].src] = 1;
        }
        forward_holders_free(&fh);
        free(hub);
        int natt = 0;
        Attested *att = attested(pg, handles.v, (int)nh, &natt, NULL);
        for (int r = 0; r < natt; r++) {
            int okw = 0;
            for (size_t wi = 0; wi < n_wit_args; wi++) {
                if (att[r].witness && lp_id_eq(&att[r].trunk, &scoped_wits[wi])) { okw = 1; break; }
            }
            if (!okw) continue;
            for (size_t hi = 0; hi < nh; hi++) {
                if (lp_id_eq(&handles.v[hi], &att[r].claim)) auth_ok[hi] = 1;
            }
        }
        free(att);
    }

    Reader *rd = reader_new(pg);
    Ids to_prefetch = { 0 };
    for (size_t i = 0; i < nh; i++) if (auth_ok[i]) lp_push(&to_prefetch, handles.v[i]);
    if (to_prefetch.n > 0) reader_prefetch(rd, to_prefetch.v, to_prefetch.n, 0);
    lp_vec_free(&to_prefetch);

    Firmware tfw;
    memset(&tfw, 0, sizeof tfw);
    Lexicalization lx;
    memset(&lx, 0, sizeof lx);
    lp_idmap *target_langs = NULL;
    if (lang_arg && *lang_arg) {
        char ferr[256] = "";
        if (firmware_load_checked(NULL, FW_TRANSLATE, &tfw, ferr, sizeof ferr) == 0 &&
            firmware_ids_checked(&tfw, ferr, sizeof ferr) == 0 &&
            lexicalization_of(tx, &tfw, &lx)) {
            target_langs = lp_idmap_new();
            lp_id lcode = lp_text_decompose(tx, (const uint8_t *)lang_arg, strlen(lang_arg), NULL, NULL).id;
            collect_equiv_codes(pg, &lx, &lcode, target_langs);
        }
    }

    char **texts = calloc(nh, sizeof(char *));
    char **localized = calloc(nh, sizeof(char *));
    double *best_rating = calloc(nh, sizeof(double));
    double *best_dev = calloc(nh, sizeof(double));
    int *wit_counts = calloc(nh, sizeof(int));
    char **prov_wits = calloc(nh, sizeof(char *));

    for (size_t i = 0; i < nh; i++) {
        if (!auth_ok[i]) continue;
        texts[i] = reader_text(rd, &handles.v[i], 0);
        if (target_langs && tiers[i] <= 1) {
            localized[i] = localize_via_cili(pg, rd, &tfw, &lx, target_langs, &handles.v[i],
                                             scoped ? scoped_wits : NULL, (int)n_wit_args, scoped);
        }
    }

    if (want_prov) {
        Ids claim_q = { 0 };
        int *claim_src = NULL;
        size_t cs_cap = 0;
        for (size_t i = 0; i < nh; i++) {
            if (!auth_ok[i]) continue;
            if (claim_q.n == cs_cap) { cs_cap = cs_cap ? cs_cap * 2u : 64u; claim_src = xrealloc(claim_src, sizeof(int) * cs_cap); }
            claim_src[claim_q.n] = (int)i;
            lp_push(&claim_q, handles.v[i]);
            int nc = 0;
            Claim *cl = claims_of(pg, &handles.v[i], 16, 2.0, &nc, NULL);
            for (int c = 0; c < nc; c++) {
                if (cl[c].r.rating > best_rating[i]) {
                    best_rating[i] = cl[c].r.rating;
                    best_dev[i] = cl[c].r.deviation;
                }
                if (claim_q.n == cs_cap) { cs_cap = cs_cap ? cs_cap * 2u : 64u; claim_src = xrealloc(claim_src, sizeof(int) * cs_cap); }
                claim_src[claim_q.n] = (int)i;
                lp_push(&claim_q, cl[c].id);
            }
            free(cl);
        }

        if (claim_q.n > 0) {
            int natt = 0;
            Attested *att = attested(pg, claim_q.v, (int)claim_q.n, &natt, NULL);
            lp_buf *wbufs = calloc(nh, sizeof(lp_buf));
            lp_idmap **wseen = calloc(nh, sizeof(lp_idmap *));
            int *wcnt = calloc(nh, sizeof(int));
            for (int r = 0; r < natt; r++) {
                if (!att[r].witness) continue;
                if (scoped) {
                    int okw = 0;
                    for (size_t wi = 0; wi < n_wit_args; wi++) {
                        if (lp_id_eq(&att[r].trunk, &scoped_wits[wi])) { okw = 1; break; }
                    }
                    if (!okw) continue;
                }
                int64_t wi = lp_idmap_find(wname_map, &att[r].trunk);
                const char *wn = wi >= 0 ? *(char **)lp_idmap_at(wname_map, (size_t)wi) : NULL;
                if (!wn) continue;
                for (size_t qi = 0; qi < claim_q.n; qi++) {
                    if (!lp_id_eq(&claim_q.v[qi], &att[r].claim)) continue;
                    int s = claim_src[qi];
                    if (!wseen[s]) wseen[s] = lp_idmap_new();
                    bool fresh = false;
                    lp_idmap_put(wseen[s], &att[r].trunk, &fresh);
                    if (!fresh) continue;
                    wit_counts[s]++;
                    if (wcnt[s] < 4) {
                        if (wcnt[s] > 0) lp_buf_put(&wbufs[s], ", ", 2);
                        lp_buf_put(&wbufs[s], wn, strlen(wn));
                        wcnt[s]++;
                    }
                }
            }
            free(att);
            for (size_t i = 0; i < nh; i++) {
                if (wbufs[i].n > 0) {
                    lp_buf_put(&wbufs[i], "", 1);
                    prov_wits[i] = strdup((const char *)wbufs[i].b);
                }
                lp_buf_free(&wbufs[i]);
                if (wseen[i]) lp_idmap_free(wseen[i]);
            }
            free(wbufs); free(wseen); free(wcnt);
        }
        lp_vec_free(&claim_q);
        free(claim_src);
    }

    if (want_json) {
        lp_buf jb = { 0 };
        lp_buf_put(&jb, "{\"handles\":[", 12);
        lp_buf joined = { 0 };
        for (size_t i = 0; i < nh; i++) {
            char hex[33], htok[40];
            lp_id_hex(&handles.v[i], hex);
            snprintf(htok, sizeof htok, "<lp:%s>", hex);
            if (i > 0) lp_buf_put(&jb, ",", 1);
            lp_buf_put(&jb, "{", 1);
            bool first = true;
            lp_json_key_out(&jb, "handle", &first); lp_json_cstr(&jb, htok);
            lp_json_key_out(&jb, "id", &first); lp_json_cstr(&jb, hex);
            lp_json_key_out(&jb, "exists", &first); lp_buf_put(&jb, exists[i] ? "true" : "false", exists[i] ? 4 : 5);
            lp_json_key_out(&jb, "authorized", &first); lp_buf_put(&jb, auth_ok[i] ? "true" : "false", auth_ok[i] ? 4 : 5);
            lp_json_key_out(&jb, "tier", &first); lp_json_i64(&jb, tiers[i]);
            const char *render = localized[i] ? localized[i] : texts[i];
            lp_json_key_out(&jb, "text", &first);
            if (texts[i]) lp_json_cstr(&jb, texts[i]); else lp_buf_put(&jb, "null", 4);
            if (lang_arg && *lang_arg) {
                lp_json_key_out(&jb, "localized", &first);
                if (localized[i]) lp_json_cstr(&jb, localized[i]); else lp_buf_put(&jb, "null", 4);
            }
            if (want_prov) {
                lp_json_key_out(&jb, "witnesses", &first);
                if (prov_wits[i]) lp_json_cstr(&jb, prov_wits[i]); else lp_buf_put(&jb, "null", 4);
                lp_json_key_out(&jb, "rating", &first); lp_json_f64(&jb, best_rating[i]);
                lp_json_key_out(&jb, "deviation", &first); lp_json_f64(&jb, best_dev[i]);
                lp_json_key_out(&jb, "witness_count", &first); lp_json_i64(&jb, wit_counts[i]);
            }
            lp_buf_put(&jb, "}", 1);
            if (render && *render) {
                if (joined.n > 0) lp_buf_put(&joined, " ", 1);
                lp_buf_put(&joined, render, strlen(render));
            }
        }
        lp_buf_put(&jb, "],\"text\":", 9);
        lp_json_str(&jb, joined.b ? (const char *)joined.b : "", joined.n);
        lp_buf_put(&jb, "}\n", 2);
        fwrite(jb.b, 1, jb.n, stdout);
        lp_buf_free(&joined);
        lp_buf_free(&jb);
    } else {
        for (size_t i = 0; i < nh; i++) {
            const char *render = localized[i] ? localized[i] : texts[i];
            if (i > 0) fputc(want_prov ? '\n' : ' ', stdout);
            if (!exists[i]) {
                char hex[33]; lp_id_hex(&handles.v[i], hex);
                printf("[absent:<lp:%s>]", hex);
            } else if (!auth_ok[i]) {
                char hex[33]; lp_id_hex(&handles.v[i], hex);
                printf("[unauthorized:<lp:%s>]", hex);
            } else {
                fputs(render ? render : "", stdout);
                if (want_prov) {
                    char hex[33]; lp_id_hex(&handles.v[i], hex);
                    printf("  [tier=%d id=%s", tiers[i], hex);
                    if (best_rating[i] > 0.0) printf(" standing=%.0f+-%.0f", best_rating[i], best_dev[i]);
                    if (prov_wits[i]) printf(" witnesses(%d)=\"%s\"", wit_counts[i], prov_wits[i]);
                    fputs("]", stdout);
                }
            }
        }
        fputc('\n', stdout);
    }

    for (size_t i = 0; i < nh; i++) { free(texts[i]); free(localized[i]); free(prov_wits[i]); }
    free(texts); free(localized); free(prov_wits);
    free(best_rating); free(best_dev); free(wit_counts);
    free(tiers); free(exists); free(auth_ok);
    if (target_langs) lp_idmap_free(target_langs);
    reader_free(rd);
    for (size_t i = 0; i < lp_idmap_count(wname_map); i++) free(*(char **)lp_idmap_at(wname_map, i));
    lp_idmap_free(wname_map);
    PQfinish(pg);
    lp_text_free(tx);
    lp_vec_free(&handles);
    return 0;

fail_clean:
    for (size_t i = 0; i < lp_idmap_count(wname_map); i++) free(*(char **)lp_idmap_at(wname_map, i));
    lp_idmap_free(wname_map);
    PQfinish(pg);
    lp_text_free(tx);
    lp_vec_free(&handles);
    return 2;
}
