/* Unified closed-loop OODA (Talking = InternalMonologue 0.10 = ToolchainVerification 0.90 Coding). */
#include "ooda.h"
#include "ooda_experiment.h"
#include "db/pg_plan.h"
#include "program_stages.h"
#include "codecs/codecs.h"
#include "ingest/structure.h"
#include "laplace/linalg.h"
#include "laplace/os.h"
#include <tree_sitter/api.h>
#include <ctype.h>
#include <math.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_whole_file(const char *path, size_t *len_out){
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0;
    fclose(f);
    buf[got] = 0;
    if (len_out) *len_out = got;
    return buf;
}

static int write_whole_file(const char *path, const char *buf, size_t len){
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t put = len > 0 ? fwrite(buf, 1, len, f) : 0;
    int close_rc = fclose(f);
    return (put == len && close_rc == 0) ? 0 : -1;
}

int lp_ooda_splice(const char *src, size_t len, uint32_t start_byte, uint32_t end_byte,
                   const char *delta, size_t delta_len, char **out_buf, size_t *out_len){
    if (!src || !out_buf || !out_len) return 1;
    if (start_byte > len) start_byte = (uint32_t)len;
    if (end_byte > len) end_byte = (uint32_t)len;
    if (end_byte < start_byte) end_byte = start_byte;
    if (!delta) delta_len = 0;
    size_t next_len = (size_t)start_byte + delta_len + (len - (size_t)end_byte);
    char *next = malloc(next_len + 1);
    if (!next) return 1;
    if (start_byte > 0) memcpy(next, src, start_byte);
    if (delta_len > 0) memcpy(next + start_byte, delta, delta_len);
    if (end_byte < len) memcpy(next + start_byte + delta_len, src + end_byte, len - end_byte);
    next[next_len] = 0;
    *out_buf = next;
    *out_len = next_len;
    return 0;
}

static int is_comment_node_type(const char *tp){
    return tp && strstr(tp, "comment") != NULL;
}

int lp_ooda_qr_residuals(const double *basis_vecs, size_t n_basis,
                         const double *cand_vecs, size_t n_cand,
                         size_t dim, double *residuals_out){
    if (!cand_vecs || !residuals_out || dim == 0) return -1;
    if (n_cand == 0) return 0;

    double *Q = NULL;
    size_t rank = 0;
    if (basis_vecs && n_basis > 0) {
        size_t max_r = n_basis < dim ? n_basis : dim;
        Q = calloc(max_r * dim, sizeof(double));
        if (!Q) return -1;
        for (size_t i = 0; i < n_basis && rank < max_r; i++) {
            (void)lp_qr_basis_append(Q, &rank, max_r, dim, basis_vecs + i * dim, 1e-9, NULL);
        }
    }

    for (size_t i = 0; i < n_cand; i++) {
        const double *cv = cand_vecs + i * dim;
        double n2 = 0.0;
        for (size_t k = 0; k < dim; k++) n2 += cv[k] * cv[k];
        if (!(n2 > 1e-24)) {
            residuals_out[i] = 0.0;
            continue;
        }
        double r_norm = 0.0;
        if (lp_qr_basis_residual(Q, rank, dim, cv, NULL, &r_norm) == 0) {
            double rel = r_norm / sqrt(n2);
            residuals_out[i] = rel > 1.0 ? 1.0 : (rel < 0.0 ? 0.0 : rel);
        } else {
            residuals_out[i] = 0.0;
        }
    }

    free(Q);
    return 0;
}

/* A proposal is a form comparison, never an inferred win. Prefer a
 * lower observed loss first. Only equal testimony lets the two ordered
 * distances break a tie. Equal distances preserve declaration order. */
int lp_ooda_rank_curves(PGconn *pg, const LpOodaRequest *req, const Ref *nodes, size_t n,
                        LpOodaCurve *curves, size_t count, size_t *pick){
    if (!req || !nodes || !n || n > INT_MAX || count < 2 || !curves || !pick) return -1;
    size_t offset = 0;
    for (size_t i = 0; i < count; i++) {
        if (curves[i].start != offset || !curves[i].count || curves[i].count > n - offset) return -1;
        offset += curves[i].count;
    }
    if (offset != n) return -1;
    lp_id *ids = xrealloc(NULL, n * sizeof *ids);
    double *points = xrealloc(NULL, 4 * n * sizeof *points);
    uint8_t *stored = xrealloc(NULL, n);
    memset(stored, 0, n);
    for (size_t i = 0; i < n; i++) ids[i] = nodes[i].id;
    LpSalienceRow *sal = NULL;
    int rc = -1;
    if (pg) {
        int rows = 0;
        if (coords_bounded(pg, ids, (int)n, points, stored, UINT64_MAX, NULL) < 0) goto done;
        sal = salience_with_variants_of(pg, ids, (int)n, req->witness_scope, req->nwitness_scope,
                                       req->witness_scoped, NULL, 0, NULL, NULL, false, NULL, false, &rows);
        if (!sal || rows != (int)n) goto done;
    }
    /* Newly composed edits can have no stored parent yet. text_ref has
     * the exact fixed-point centroid from the canonical decomposer. */
    size_t composed = 0;
    for (size_t i = 0; i < n; i++) {
        if (!stored[i]) { lp_coord_xyzm(&nodes[i].c, points + 4*i); composed++; }
        if (sal && !isfinite(sal[i].loss_contrast)) goto done;
    }
    double original_loss = 0;
    size_t best = 1;
    for (size_t i = 0; i < count; i++) {
        LpOodaCurve *c = &curves[i];
        double loss = 0;
        if (sal) for (size_t j = 0; j < c->count; j++)
            loss += sal[c->start + j].loss_contrast;
        loss /= (double)c->count;
        if (!i) { original_loss = loss; continue; }
        c->loss_change = loss - original_loss;
        const double *branch = points + 4*c->start;
        c->frechet = lp_frechet4(points, curves[0].count, branch, c->count);
        c->edits = lp_edr4(points, curves[0].count, branch, c->count, 0.0);
        if (!isfinite(c->frechet)) goto done;
        const LpOodaCurve *b = &curves[best];
        if (c->loss_change < b->loss_change ||
            (c->loss_change == b->loss_change && (c->frechet < b->frechet ||
              (c->frechet == b->frechet && c->edits < b->edits)))) best = i;
    }
    *pick = best;
    if (req->receipt_out)
        fprintf(req->receipt_out, "{\"event\":\"ooda_curve\",\"candidates\":%zu,\"vertices\":%zu,"
                "\"composed\":%zu,\"scoped\":%d,\"testimony_read\":%d,\"loss_change\":%.17g,"
                "\"frechet\":%.17g,\"edr\":%zu}\n", count-1, n, composed, req->witness_scoped,
                sal != NULL, curves[best].loss_change, curves[best].frechet, curves[best].edits);
    rc = 0;
done:
    free(sal); free(stored); free(points); free(ids);
    return rc;
}

/* Tree-sitter addresses source spans in uint32_t bytes. The cursor carries
 * the traversal stack, so neither nesting nor sibling count selects nodes. */
static void collect_ts_nodes(TSNode root, const char *src, size_t len,
                             Ref **nodes, uint32_t **starts, uint32_t **ends,
                             size_t *n, size_t *cap){
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    typedef struct { uint32_t sb, eb; } Span;
    lp_vec(Span) ancestors = {0};
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (!is_comment_node_type(ts_node_type(node))) {
            uint32_t sb = ts_node_start_byte(node), eb = ts_node_end_byte(node);
            if (ancestors.n && eb > sb && eb <= len) {
                Span parent = ancestors.v[ancestors.n - 1];
                if (ts_node_is_error(node) || ts_node_is_missing(node) ||
                    (ts_node_is_named(node) && (sb != parent.sb || eb != parent.eb))) {
                    if (*n == *cap) {
                        *cap = *cap ? *cap * 2 : 32;
                        *nodes = xrealloc(*nodes, *cap * sizeof(Ref));
                        *starts = xrealloc(*starts, *cap * sizeof(uint32_t));
                        *ends = xrealloc(*ends, *cap * sizeof(uint32_t));
                    }
                    (*nodes)[*n] = text_ref(CTX[0], (const uint8_t *)(src + sb), (size_t)(eb - sb));
                    (*starts)[*n] = sb;
                    (*ends)[*n] = eb;
                    (*n)++;
                }
            }
            if (ts_tree_cursor_goto_first_child(&cursor)) {
                lp_push(&ancestors, ((Span){sb, eb}));
                continue;
            }
        }
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) goto done;
            ancestors.n--;
        }
    }
done:
    lp_vec_free(&ancestors);
    ts_tree_cursor_delete(&cursor);
}

int lp_ooda_decompose_ast(const char *src, size_t len, const char *lang,
                          Ref *root_out, Ref **nodes_out, uint32_t **starts_out, uint32_t **ends_out, size_t *count_out){
    if (len > UINT32_MAX || !src || !root_out || !nodes_out || !starts_out || !ends_out || !count_out) return 1;
    tier0_open(NULL); table_init(); ctx_open(1);

    Ref *nodes = NULL; uint32_t *starts = NULL, *ends = NULL; size_t n = 0, cap = 0;
    uint16_t gid = (lang && *lang) ? grammar_id_for(lang) : 0;
    TSParser *ps = gid ? lp_tls_parser(gid) : NULL;
    TSTree *tree = ps ? ts_parser_parse_string(ps, NULL, src, (uint32_t)len) : NULL;
    if (tree) {
        TSNode root = ts_tree_root_node(tree);
        collect_ts_nodes(root, src, len, &nodes, &starts, &ends, &n, &cap);
        ts_tree_delete(tree);
    }
    if (n == 0 && len > 0) {
        size_t pos = 0;
        while (pos < len) {
            while (pos < len && (src[pos] == '\n' || src[pos] == '\r')) pos++;
            if (pos >= len) break;
            size_t end = pos;
            while (end < len && src[end] != '\n' && src[end] != '\r') end++;
            if (end > pos) {
                if (n == cap) {
                    cap = cap ? cap * 2 : 32;
                    nodes = xrealloc(nodes, cap * sizeof(Ref));
                    starts = xrealloc(starts, cap * sizeof(uint32_t));
                    ends = xrealloc(ends, cap * sizeof(uint32_t));
                }
                nodes[n] = text_ref(CTX[0], (const uint8_t *)(src + pos), end - pos);
                starts[n] = (uint32_t)pos;
                ends[n] = (uint32_t)end;
                n++;
            }
            pos = end + 1;
        }
    }

    *root_out = len > 0 ? text_ref(CTX[0], (const uint8_t *)src, len) : text_ref(CTX[0], (const uint8_t *)"", 0);
    *nodes_out = nodes;
    *starts_out = starts;
    *ends_out = ends;
    *count_out = n;
    return 0;
}

typedef lp_vec(char *) VerifyArgs;

/* The verifier must see the full argument vector. An unterminated quote
 * is an invalid invocation and cannot testify about a source program. */
static int parse_verify_argv(char *cmd, VerifyArgs *args){
    char *p = cmd;
    while (*p) {
        while (isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char *word = p, *w = p, quote = 0;
        while (*p && (quote || !isspace((unsigned char)*p))) {
            if (quote && *p == quote) { quote = 0; p++; }
            else if (!quote && (*p == '"' || *p == '\'')) quote = *p++;
            else *w++ = *p++;
        }
        if (quote) return 0;
        if (*p) p++;
        *w = 0;
        lp_push(args, word);
    }
    lp_push(args, NULL);
    return args->n > 1;
}

static char *resolve_exe_on_path(const char *exe){
    if (!exe || !*exe) return NULL;
    if (strchr(exe, '/') || strchr(exe, '\\')) {
        if (!os_exists(exe) || os_is_dir(exe)) return NULL;
        return strdup(exe);
    }
    const char *p = getenv("PATH");
    if (!p || !*p) return NULL;
    char separator = strchr(p, ';') ? ';' : ':';
    while (*p) {
        const char *q = strchr(p, separator);
        size_t len = q ? (size_t)(q - p) : strlen(p);
        if (len) {
            char *path = malloc(len + strlen(exe) + sizeof("/.exe"));
            if (!path) return NULL;
            memcpy(path, p, len);
            if (p[len-1] != '/' && p[len-1] != '\\') path[len++] = '/';
            strcpy(path + len, exe);
            os_slashes(path);
            if (os_exists(path) && !os_is_dir(path)) return path;
            if (!strstr(exe, ".exe")) {
                strcat(path, ".exe");
                if (os_exists(path) && !os_is_dir(path)) return path;
            }
            free(path);
        }
        if (!q) break;
        p = q + 1;
    }
    return NULL;
}

/* Parse 1-based line and optional 1-based column from compiler diagnostic log. */
int lp_ooda_extract_error_loc(const char *log, int *col_out){
    if (col_out) *col_out = -1;
    if (!log) return -1;
    const char *err = strstr(log, "error:");
    if (!err) err = strstr(log, "Error");
    if (!err) return -1;
    const char *scan = err;
    while (scan > log && *scan != '\n') scan--;
    if (*scan == '\n') scan++;
    for (const char *p = scan; p < err; p++) {
        if ((*p == ':' || *p == '(') && isdigit((unsigned char)p[1])) {
            char *endp = NULL;
            int ln = (int)strtol(p + 1, &endp, 10);
            if (ln > 0) {
                if (col_out && endp && (*endp == ':' || *endp == ',') && isdigit((unsigned char)endp[1])) {
                    int col = (int)strtol(endp + 1, NULL, 10);
                    if (col > 0) *col_out = col;
                }
                return ln;
            }
        }
    }
    return -1;
}

void lp_ooda_line_byte_range(const char *src, size_t len, int target_line, uint32_t *sb_out, uint32_t *eb_out){
    int cur = 1; size_t pos = 0;
    while (pos < len && cur < target_line) {
        if (src[pos] == '\n') cur++;
        pos++;
    }
    size_t end = pos;
    while (end < len && src[end] != '\n' && src[end] != '\r') end++;
    *sb_out = (uint32_t)pos;
    *eb_out = (uint32_t)end;
}

static int emit_monologue_witness(const LpOodaRequest *req, const Ref *subject, const char *note, uint32_t pos_idx){
    const char *conninfo=req->conninfo;
    const char *root="ooda-monologue";
    const char *name=req->monologue_name ? req->monologue_name : root;
    if (!*name || !subject || !note) return 1;
    const lp_trust_class *mc = lp_trust_class_named("InternalMonologue");
    if (!mc) return 1;
    double trust = mc->prior;
    Ref wref = text_ref(CTX[0], (const uint8_t *)name, strlen(name));
    Ref lineage = text_ref(CTX[0], (const uint8_t *)root, strlen(root));
    Ref nref = text_ref(CTX[0], (const uint8_t *)note, strlen(note));
    Ref rel = text_ref(CTX[0], (const uint8_t *)"InternalMonologue", 17);
    Ref subj = *subject; subj.said = subj.outcome = subj.position = subj.spare = 0;
    Ref cp[3] = { subj, rel, nref };
    Ref obs = said_claim(compose(cp, 3, ref_above(cp, 3)));
    obs.position = pos_idx ? pos_idx : 1u;
    Ref tr[2] = { said_metadata(wref), obs };
    Ref trunk = compose(tr, 2, ref_above(tr, 2));
    File f; memset(&f, 0, sizeof f);
    f.path = name; f.witness = wref; f.lineage = lineage; f.has_lineage = 1;
    f.trust = trust; f.trunk = trunk; f.file = trunk; f.has_file = 1;
    Event mev = {
        .claim = obs.id, .witnessed = obs.id,
        .score = 0.5f, .enter_rating = 1500.0f,
        .position = obs.position, .kind = EV_CLAIM, .run = 1
    };
    ev_push(&f.ev, &mev);
    Fold *fold = fold_new();
    fold_events(fold, &f, 1);
    LoadWitness lw = { .id = trunk.id, .lineage = lineage.id, .trust = trust, .has_lineage = 1 };
    LoadStats ls = { 0 };
    int failed = load(conninfo, 1, &f, 1, &ls) ||
                 load_register(conninfo, 1, &lw, 1, &f, 1) || merge(conninfo, 1, &ls);
    fold_free(fold);
    free(f.ev.e);
    return failed;
}



static char *verify_argument(const char *src, const char *needle, const char *file){
    lp_buf buf = {0};
    const char *hit;
    while ((hit = strstr(src, needle)) != NULL) {
        lp_buf_put(&buf, src, (size_t)(hit - src));
        lp_buf_cstr(&buf, file);
        src = hit + strlen(needle);
    }
    lp_buf_cstr(&buf, src);
    return lp_buf_take(&buf);
}

static int verify_source(const LpOodaRequest *req, const char *file, char **log, int *code){
    VerifyArgs args = {0};
    char *cmd = strdup(req->verify_cmd);
    int ran = 0;
    if (cmd && parse_verify_argv(cmd, &args)) {
        char *exe = resolve_exe_on_path(args.v[0]);
        if (exe) {
            args.v[0] = exe;
            /* Substitute after parsing. A space in a file path must not
             * turn part of that path into a separate verifier option. */
            for (size_t i = 1; i + 1 < args.n; i++) {
                const char *needle = file && req->code_path && *req->code_path &&
                    strstr(args.v[i], req->code_path) ? req->code_path : "{file}";
                args.v[i] = verify_argument(args.v[i], needle, file ? file : req->code_path);
            }
            ran = os_run_captured(args.v, req->verify_timeout_s, LP_CAPTURE_ALL, log, code);
            for (size_t i = 1; i + 1 < args.n; i++) lp_free(args.v[i]);
            free(exe);
        }
    }
    lp_vec_free(&args);
    free(cmd);
    return ran;
}

static char *ooda_make_tmp_path(const char *code_path, const char *lang){
    const char *ext = ".c";
    if (code_path && *code_path) {
        const char *dot = strrchr(code_path, '.');
        const char *sl = strrchr(code_path, '/');
        const char *bs = strrchr(code_path, '\\');
        const char *sep = !sl || (bs && bs > sl) ? bs : sl;
        if (dot && (!sep || dot > sep)) ext = dot;
    } else if (lang) {
        if (!strcmp(lang, "python") || !strcmp(lang, "py")) ext = ".py";
        else if (!strcmp(lang, "csharp") || !strcmp(lang, "cs")) ext = ".cs";
        else if (!strcmp(lang, "cpp") || !strcmp(lang, "cxx")) ext = ".cpp";
        else if (!strcmp(lang, "lean")) ext = ".lean";
    }
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = getenv("TEMP");
    if (!dir || !*dir) dir = getenv("TMP");
    if (!dir || !*dir) dir = "/tmp";
    static uint64_t seq = 0;
    uint64_t id = ++seq ^ os_monotonic_ns();
    lp_buf path = {0};
    lp_buf_fmt(&path, "%s/laplace_ooda_%llx%s", dir, (unsigned long long)id, ext);
    char *out = lp_buf_take(&path);
    os_slashes(out);
    return out;
}

/* Localize using the verifier's source coordinates before looking up
 * evidence. Keep all enclosing tiers. A missing or unusable coordinate
 * leaves the whole AST eligible. Ordinals map repeated occurrences back
 * to their own spans, even when several nodes share an identity. */
static int localize_failure(PGconn *pg, const LpOodaRequest *req, const char *src, size_t len,
                            const Ref *nodes, const uint32_t *start, const uint32_t *end, size_t count,
                            LpOodaResult *out) {
    out->culprit_id = (lp_id){0};
    out->culprit_start = out->culprit_end = 0;
    out->culprit_contrast = 0;
    if (!count) return 0;
    int column;
    int line = lp_ooda_extract_error_loc(out->verifier_log, &column);
    uint32_t lo = 0, hi = 0;
    if (line > 0) lp_ooda_line_byte_range(src, len, line, &lo, &hi);
    /* With tabs or multibyte text the tool's display column need not
     * equal a byte offset. Retain the complete line in that case. */
    if (column > 0 && (uint32_t)column <= hi - lo) {
        uint32_t pos = lo + (uint32_t)column - 1;
        uint32_t i = lo;
        while (i <= pos && src[i] >= ' ' && (unsigned char)src[i] < 127) i++;
        if (i > pos) { lo = pos; hi = pos + 1; }
    }
    size_t *index = xrealloc(NULL, count * sizeof *index);
    size_t n = 0;
    if (hi > lo) for (size_t k = 0; k < count; k++)
        if (start[k] < hi && end[k] > lo) index[n++] = k;
    int located = n != 0;
    if (!located) for (size_t k = 0; k < count; k++) index[n++] = k;
    LpSalienceRow *sal = NULL;
    if (pg) {
        if (n > INT_MAX) { free(index); return -1; }
        lp_id *ids = xrealloc(NULL, n * sizeof *ids);
        for (size_t k = 0; k < n; k++) ids[k] = nodes[index[k]].id;
        int rows = 0;
        sal = salience_with_variants_of(pg, ids, (int)n,
            req->witness_scope, req->nwitness_scope, req->witness_scoped, NULL, 0, NULL, NULL, false, NULL, false, &rows);
        free(ids);
        if (!sal || rows != (int)n) { free(index); free(sal); return -1; }
    }
    size_t pick = index[0];
    double best = -INFINITY;
    for (size_t r = 0; r < n; r++) {
        if (sal && (sal[r].ord < 1 || (size_t)sal[r].ord > n)) { free(sal); free(index); return -1; }
        size_t k = index[sal ? (size_t)sal[r].ord - 1 : r];
        double score = sal ? sal[r].loss_contrast : 0;
        if (score > best || (located && score == best && end[k] - start[k] < end[pick] - start[pick])) {
            best = score;
            pick = k;
        }
    }
    out->culprit_id = nodes[pick].id;
    out->culprit_start = start[pick];
    out->culprit_end = end[pick];
    out->culprit_contrast = best;
    free(sal); free(index);
    return 0;
}

int lp_ooda_run(const LpOodaRequest *req, LpOodaResult *out){
    if (!req || !out || req->verify_timeout_s < 0 || req->max_rounds < 0) return 2;
    memset(out, 0, sizeof *out);

    size_t cur_len = 0, orig_len = 0; char *cur_src = NULL, *orig_src = NULL;
    if (req->code_text) {
        cur_len = req->code_len ? req->code_len : strlen(req->code_text);
        cur_src = malloc(cur_len + 1);
        memcpy(cur_src, req->code_text, cur_len); cur_src[cur_len] = 0;
    } else if (req->code_path && *req->code_path) {
        cur_src = read_whole_file(req->code_path, &cur_len);
        if (cur_src) {
            orig_len = cur_len;
            orig_src = malloc(orig_len + 1);
            memcpy(orig_src, cur_src, orig_len + 1);
        }
    } else if (req->prompt && *req->prompt) {
        cur_len = strlen(req->prompt);
        cur_src = malloc(cur_len + 1);
        memcpy(cur_src, req->prompt, cur_len); cur_src[cur_len] = 0;
    }
    if (cur_len > UINT32_MAX) {
        free(cur_src); free(orig_src);
        snprintf(out->disposition, sizeof out->disposition, "error: source exceeds Tree-sitter byte-offset range");
        return 2;
    }
    if (!cur_src) {
        snprintf(out->disposition, sizeof out->disposition, "error: missing or unreadable source");
        return 1;
    }

    bool empirical=req->fw && req->fw->discover;
    const char *lang = empirical?"observation":(req->lang && *req->lang) ? req->lang : "c";
    /* Missing verifier: fail loud if write_file or active repair rounds were requested; otherwise mark unverified draft */
    if (!req->verify_cmd || !*req->verify_cmd) {
        Ref root0 = { 0 }; Ref *nodes = NULL; uint32_t *sb = NULL, *eb = NULL; size_t n_nodes = 0;
        lp_ooda_decompose_ast(cur_src, cur_len, lang, &root0, &nodes, &sb, &eb, &n_nodes);
        out->source_id = root0.id;
        out->patched_id = root0.id;
        free(nodes); free(sb); free(eb);
        if (req->write_file || req->max_rounds > 0) {
            free(orig_src);
            free(cur_src);
            out->unverified_by_toolchain = 1;
            out->verified = 0;
            out->exit_code = 2;
            out->verifier_log = strdup("error: toolchain verification command (verify_cmd) is required for OODA repair or file write");
            snprintf(out->disposition, sizeof out->disposition, "error: missing verify_cmd");
            return 2;
        }
        if (!req->read_only && req->conninfo && *req->conninfo &&
            emit_monologue_witness(req, &root0, req->prompt ? req->prompt : "unverified draft", 1u)) {
            free(orig_src); free(cur_src);
            snprintf(out->disposition,sizeof out->disposition,"error: OODA draft publication failed");
            return 2;
        }
        free(orig_src);
        out->unverified_by_toolchain = 1;
        out->verified = 0;
        out->patched_code = cur_src;
        out->patched_len = cur_len;
        snprintf(out->disposition, sizeof out->disposition, "unverified_by_toolchain");
        return 0;
    }

    /* With no repair program, verify the supplied source exactly once. */
    int max_rounds = req->max_rounds > 0 ? req->max_rounds : (req->fw && req->fw->ooda_rounds > 0 ? req->fw->ooda_rounds : 1);
    const char *witness = (req->witness_name && *req->witness_name) ? req->witness_name : "toolchain";
    int owns_pg = 0;
    PGconn *pg = req->pg;
    if (!pg && req->conninfo && *req->conninfo) { pg = db_try(req->conninfo); owns_pg = (pg != NULL); }

    if (!pg && (req->witness_scoped || (req->conninfo && *req->conninfo))) {
        snprintf(out->disposition, sizeof out->disposition, "error: cannot open OODA evidence database");
        free(cur_src); free(orig_src);
        return 2;
    }
    if (pg && !empirical && max_rounds > 1 &&
        (!req->fw || !req->fw->declaration_relation[0] ||
         firmware_ids_checked(req->fw, out->disposition, sizeof out->disposition))) {
        if (!out->disposition[0])
            snprintf(out->disposition, sizeof out->disposition, "error: missing firmware declaration binding");
        if (owns_pg) PQfinish(pg);
        free(cur_src); free(orig_src);
        return 2;
    }
    if(owns_pg && req->fw && (req->fw->contrast_relation[0] || empirical) && !db_read_begin(pg,NULL)){
        snprintf(out->disposition,sizeof out->disposition,"error: OODA evidence snapshot failed");
        PQfinish(pg); free(cur_src); free(orig_src);
        return 2;
    }
    LpOodaRequest evidence = *req;
    lp_id *owned_scope = NULL;
    if (pg && req->fw && req->fw->nrefuse_witness > 0) {
        State *policy = calloc(1,sizeof *policy);
        if (!policy) { perror("OODA witness policy"); exit(2); }
        policy->pg = pg;
        policy->rd = reader_new(pg);
        policy->fw = req->fw;
        policy->witness_scope = req->witness_scope;
        policy->nwitness_scope = req->nwitness_scope;
        policy->witness_scoped = req->witness_scoped;
        lp_program_apply_refuse_witness_scope(policy);
        owned_scope = policy->owned_witness_scope;
        evidence.witness_scope = policy->witness_scope;
        evidence.nwitness_scope = policy->nwitness_scope;
        evidence.witness_scoped = policy->witness_scoped;
        reader_free(policy->rd);
        lp_idmap_free(policy->registered_sources);
        free(policy);
    }

    LpOodaExperiment experiment={0};
    if(!lp_ooda_experiment_open(&experiment,&evidence,pg,witness,lang,req->witness_scoped!=0,cur_src,cur_len)){
        lp_experiment_free(&experiment.x);
        if(owns_pg) PQfinish(pg);
        free(owned_scope); free(cur_src); free(orig_src);
        snprintf(out->disposition,sizeof out->disposition,"%s",experiment.error?experiment.error:"error: cannot resolve the requested experiment");
        return 2;
    }

    /* Use a scratch file whenever !write_file or no code_path was supplied so user files are never overwritten in read-only mode
     * and code_text repairs are always materialized on disk for verify_cmd. */
    int use_tmp = (!req->write_file || !req->code_path || !*req->code_path);
    char *tmp_path = use_tmp ? ooda_make_tmp_path(req->code_path, lang) : NULL;

    /* Never forget a failed hypothesis during a long verifier run. */
    lp_vec(lp_id) tried_roots = {0};
    char *winning_log=NULL;
    lp_id winning_id={0};

    for (int round = 0; round < max_rounds; round++) {
        out->rounds_run = round + 1;
        Ref cur_root = { 0 }; Ref *ast = NULL; uint32_t *as = NULL, *ae = NULL; size_t nast = 0;
        if(empirical && experiment.x.paths){
            if(!lp_experiment_decode(cur_src,cur_len,&cur_root.id,NULL)){
                snprintf(out->disposition,sizeof out->disposition,"error: invalid experiment trajectory");
                break;
            }
        }else if(empirical){
            table_init(); ctx_open(1);
            cur_root=text_ref(CTX[0],(const uint8_t *)cur_src,cur_len);
        }else lp_ooda_decompose_ast(cur_src, cur_len, lang, &cur_root, &ast, &as, &ae, &nast);
        if (!round) out->source_id = cur_root.id;
        out->patched_id = cur_root.id;

        char *vlog = NULL;
        int vcode = 127;
        int materialized = !use_tmp && round == 0 && !req->code_text;
        if (!materialized)
            materialized = write_whole_file(use_tmp ? tmp_path : req->code_path, cur_src, cur_len) == 0;
        int ran = materialized && verify_source(req, tmp_path, &vlog, &vcode);
        if (!ran) {
            free(vlog);
            vlog = strdup(materialized ? "failed to run verifier or capture its output" : "failed to write verifier input");
            vcode = 127;
        }
        free(out->verifier_log);
        out->verifier_log = vlog;
        out->exit_code = vcode;

        /* A failed launch or an operational timeout is no evidence for
         * or against this source. Never submit it as a compiler loss. */
        if (!ran || vcode == 124 || vcode == 127) {
            out->unverified_by_toolchain = 1;
            if(!lp_ooda_observation(&experiment,req,out,cur_src,cur_len,LP_ABSENT,NULL,false,NULL,NULL))
                snprintf(out->disposition,sizeof out->disposition,"error: cannot report verifier interruption");
            free(ast); free(as); free(ae);
            break;
        }

        int passed = (ran && vcode == 0);
        lp_id trunk, *published=NULL;
        if (!req->read_only && req->conninfo && *req->conninfo) {
            LpToolchainReport rep = {
                .conninfo = req->conninfo,
                .witness_name = witness,
                .target_label = req->code_path ? req->code_path : lang,
                .subject = &cur_root,
                .constituents = ast,
                .nconstituents = nast,
                .passed = passed,
                .position = (uint32_t)(round + 1),
                .protocol = experiment.protocol,
                .outcome_relation = experiment.x.tx?req->fw->contrast_relation:NULL,
                .outcome_object = experiment.x.tx?req->fw->contrast_object:NULL,
                .trunk_out = &trunk
            };
            if(lp_toolchain_witness(&rep, NULL, NULL)){
                snprintf(out->disposition,sizeof out->disposition,"error: failed to publish toolchain outcome");
                free(ast); free(as); free(ae);
                break;
            }
            published=&trunk;
        }

        char *next_src = NULL; size_t next_len = 0;
        if(!lp_ooda_observation(&experiment,req,out,cur_src,cur_len,passed?LP_POSITIVE:LP_NEGATIVE,
                                published,round+1<max_rounds,&next_src,&next_len)){
            snprintf(out->disposition,sizeof out->disposition,"error: cannot record OODA observation");
            free(next_src); free(ast); free(as); free(ae);
            break;
        }
        /* Preserve the first verified output. Controls may fail by design.
         * They consume the same firmware budget and use the same verifier,
         * but never replace that output or drive a new repair branch. */
        if(passed || out->verified){
            if(!out->verified){
                out->verified=1;
                out->patched_code=cur_src;
                out->patched_len=cur_len;
                winning_id=cur_root.id;
                winning_log=out->verifier_log;
                out->verifier_log=NULL;
            }else free(cur_src);
            free(ast); free(as); free(ae);
            cur_src=next_src;
            cur_len=next_len;
            if(!cur_src) break;
            if(!use_tmp){
                tmp_path=ooda_make_tmp_path(req->code_path,lang);
                use_tmp=1;
            }
            continue;
        }

        if(empirical && !next_src){free(ast);free(as);free(ae);break;}
        if (!next_src && localize_failure(pg, &evidence, cur_src, cur_len, ast, as, ae, nast, out)) {
            snprintf(out->disposition, sizeof out->disposition, "error: incomplete OODA salience result");
            free(ast); free(as); free(ae);
            break;
        }
        uint32_t cul_sb = out->culprit_start, cul_eb = out->culprit_end;

        if (!req->read_only && req->conninfo && *req->conninfo &&
            emit_monologue_witness(req, &cur_root, out->verifier_log ? out->verifier_log : "repair hypothesis", (uint32_t)(round + 1))) {
            snprintf(out->disposition,sizeof out->disposition,"error: OODA hypothesis publication failed");
            free(next_src); free(ast); free(as); free(ae);
            break;
        }

        /* No unverified final edit can become the returned candidate. */
        if (round + 1 == max_rounds) { free(ast); free(as); free(ae); break; }
        lp_push(&tried_roots, cur_root.id);

        int patched = next_src?0:lp_ooda_synthesize_delta(pg, &evidence, lang, cur_src, cur_len, out->verifier_log, cul_sb, cul_eb, tried_roots.v, tried_roots.n, &next_src, &next_len);
        free(ast); free(as); free(ae);

        if (patched < 0)
            snprintf(out->disposition, sizeof out->disposition, "error: incomplete OODA substrate read");
        if (patched != 0 || !next_src || (next_len == cur_len && memcmp(next_src, cur_src, cur_len) == 0)) {
            free(next_src);
            break;
        }
        free(cur_src);
        cur_src = next_src;
        cur_len = next_len;
    }

    if (tmp_path) { remove(tmp_path); lp_free(tmp_path); }
    if (!out->verified && !use_tmp && orig_src && req->code_path && *req->code_path &&
        write_whole_file(req->code_path, orig_src, orig_len))
        snprintf(out->disposition,sizeof out->disposition,"error: could not restore source");
    free(orig_src);
    lp_vec_free(&tried_roots);
    lp_experiment_free(&experiment.history);
    lp_experiment_free(&experiment.x);
    free(owned_scope);
    if (owns_pg) PQfinish(pg);
    if(out->verified){
        free(cur_src);
        free(out->verifier_log);
        out->verifier_log=winning_log;
        out->patched_id=winning_id;
        out->exit_code=0;
        if(out->disposition[0]) return 2;
        snprintf(out->disposition,sizeof out->disposition,out->unverified_by_toolchain?
                 "verified: toolchain passed (WIN), control interrupted":"verified: toolchain passed (WIN)");
        out->unverified_by_toolchain=0;
        return 0;
    }
    out->patched_code = cur_src;
    out->patched_len = cur_len;
    if (out->disposition[0]) return 2;
    snprintf(out->disposition, sizeof out->disposition, "WHY_NOT: verifier exited %d after %d rounds (culprit %u..%u)", out->exit_code, out->rounds_run, out->culprit_start, out->culprit_end);
    return 1;
}

void lp_ooda_result_free(LpOodaResult *out){
    if (!out) return;
    free(out->patched_code);
    free(out->verifier_log);
    memset(out, 0, sizeof *out);
}
