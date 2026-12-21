/* Unified closed-loop OODA (Talking = InternalMonologue 0.10 = ToolchainVerification 0.90 Coding). */
#include "ooda.h"
#include "codecs/codecs.h"
#include "ingest/structure.h"
#include "laplace/linalg.h"
#include "laplace/os.h"
#include <tree_sitter/api.h>
#include <ctype.h>
#include <math.h>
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

static int is_string_or_comment_type(const char *tp){
    return tp && (strstr(tp, "comment") != NULL || strstr(tp, "string") != NULL || strstr(tp, "char") != NULL);
}

static int is_ident_node_type(const char *tp){
    if (!tp) return 0;
    return !strcmp(tp, "identifier") ||
           !strcmp(tp, "field_identifier") ||
           !strcmp(tp, "property_identifier") ||
           !strcmp(tp, "shorthand_property_identifier_pattern") ||
           !strcmp(tp, "type_identifier");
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

static void ooda_embed_ast_feature(const char *src, size_t len, const char *lang, double out[LP_OODA_VEC_DIM]){
    memset(out, 0, sizeof(double) * LP_OODA_VEC_DIM);
    if (!src || len == 0) return;
    Ref root = { 0 }; Ref *nodes = NULL; uint32_t *sb = NULL, *eb = NULL; size_t nn = 0;
    if (lp_ooda_decompose_ast(src, len, lang, &root, &nodes, &sb, &eb, &nn) == 0) {
        lp_coord rc;
        memcpy(rc.m, root.c.m, sizeof rc.m);
        double rpt[4];
        lp_coord_xyzm(&rc, rpt);
        for (int d = 0; d < 4; d++) out[d] = rpt[d];
        for (size_t i = 0; i < nn; i++) {
            uint32_t bucket = 4u + ((uint32_t)nodes[i].id.b[0] % (LP_OODA_VEC_DIM - 4u));
            double sgn = (nodes[i].id.b[1] & 1u) ? -1.0 : 1.0;
            out[bucket] += sgn;
        }
    }
    free(nodes); free(sb); free(eb);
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
static int extract_error_loc(const char *log, int *col_out){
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

static void line_byte_range(const char *src, size_t len, int target_line, uint32_t *sb_out, uint32_t *eb_out){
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

static void emit_monologue_witness(const char *conninfo, const Ref *subject, const char *note, uint32_t pos_idx){
    if (!conninfo || !*conninfo || !subject || !note) return;
    const lp_trust_class *mc = lp_trust_class_named("InternalMonologue");
    double trust = mc ? mc->prior : 0.10;
    Ref wref = text_ref(CTX[0], (const uint8_t *)"ooda-monologue", 14);
    Ref nref = text_ref(CTX[0], (const uint8_t *)note, strlen(note));
    Ref rel = text_ref(CTX[0], (const uint8_t *)"InternalMonologue", 17);
    Ref subj = *subject; subj.said = subj.outcome = subj.position = subj.spare = 0;
    Ref cp[3] = { subj, rel, nref };
    Ref obs = said_claim(compose(cp, 3, ref_above(cp, 3)));
    obs.position = pos_idx ? pos_idx : 1u;
    Ref tr[2] = { said_metadata(wref), obs };
    Ref trunk = compose(tr, 2, ref_above(tr, 2));
    File f; memset(&f, 0, sizeof f);
    f.path = "ooda-monologue"; f.witness = wref; f.lineage = wref; f.has_lineage = 1;
    f.trust = trust; f.trunk = trunk; f.file = trunk; f.has_file = 1;
    Event mev = {
        .claim = obs.id, .witnessed = obs.id,
        .score = 0.5f, .enter_rating = 1500.0f,
        .position = obs.position, .kind = EV_CLAIM, .run = 1
    };
    ev_push(&f.ev, &mev);
    Fold *fold = fold_new();
    fold_events(fold, &f, 1);
    LoadWitness lw = { .id = trunk.id, .lineage = wref.id, .trust = trust, .has_lineage = 1 };
    LoadStats ls = { 0 };
    if (load(conninfo, 1, &f, 1, &ls) == 0) {
        if (load_register(conninfo, 1, &lw, 1, &f, 1) == 0) merge(conninfo, 1, &ls);
    }
    fold_free(fold);
    free(f.ev.e);
}

static TSTree *parse_cst(const char *src, size_t len, const char *lang){
    if (!src || !lang || !*lang) return NULL;
    uint16_t gid = grammar_id_for(lang);
    TSParser *ps = gid ? lp_tls_parser(gid) : NULL;
    return ps ? ts_parser_parse_string(ps, NULL, src, (uint32_t)len) : NULL;
}

static int count_cst_errors(TSNode node){
    if (ts_node_is_null(node)) return 0;
    int err = (ts_node_is_error(node) || ts_node_is_missing(node)) ? 1 : 0;
    uint32_t nc = ts_node_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        err += count_cst_errors(ts_node_child(node, i));
    }
    return err;
}

static int find_first_missing_token(TSNode node, uint32_t *byte_out, const char **tok_out){
    if (ts_node_is_null(node)) return 0;
    if (ts_node_is_missing(node) && !ts_node_is_named(node)) {
        const char *tp = ts_node_type(node);
        size_t tlen = tp ? strlen(tp) : 0;
        if (tlen >= 1 && tlen <= 8) {
            int ok = 1;
            for (size_t k = 0; k < tlen; k++) {
                unsigned char ch = (unsigned char)tp[k];
                if (ch < 0x20 || ch >= 0x7f) { ok = 0; break; }
            }
            if (ok) {
                *byte_out = ts_node_start_byte(node);
                *tok_out = tp;
                return 1;
            }
        }
    }
    uint32_t nc = ts_node_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        if (find_first_missing_token(ts_node_child(node, i), byte_out, tok_out)) return 1;
    }
    return 0;
}

static void find_unclosed_delimiter_cst(TSNode node, const char *src, size_t len, lp_buf *stack){
    if (ts_node_is_null(node)) return;
    const char *tp = ts_node_type(node);
    if (is_string_or_comment_type(tp)) return;
    uint32_t nc = ts_node_child_count(node);
    if (nc == 0 && !ts_node_is_missing(node)) {
        uint32_t sb = ts_node_start_byte(node), eb = ts_node_end_byte(node);
        if (eb == sb + 1 && eb <= len) {
            char ch = src[sb];
            if (ch == '(' || ch == '{' || ch == '[') {
                lp_buf_byte(stack, (uint8_t)ch);
            } else if (ch == ')' || ch == '}' || ch == ']') {
                char want = (ch == ')') ? '(' : (ch == '}') ? '{' : '[';
                if (stack->n && stack->b[stack->n - 1] == (uint8_t)want) stack->n--;
            }
        }
        return;
    }
    for (uint32_t i = 0; i < nc; i++) {
        find_unclosed_delimiter_cst(ts_node_child(node, i), src, len, stack);
    }
}

static int candidate_is_new_and_valid(const char *cand, size_t cand_len, const char *lang,
                                      int max_allowed_errors, const lp_id *tried, size_t ntried){
    if (!cand) return 0;
    Ref cref = text_ref(CTX[0], (const uint8_t *)cand, cand_len);
    for (size_t i = 0; i < ntried; i++) {
        if (lp_id_eq(&cref.id, &tried[i])) return 0;
    }
    TSTree *tree = parse_cst(cand, cand_len, lang);
    if (tree) {
        int errs = count_cst_errors(ts_tree_root_node(tree));
        ts_tree_delete(tree);
        if (errs > max_allowed_errors) return 0;
    }
    return 1;
}

/* A declaration is indexed by its complete source bytes. A use is an
 * occurrence and must retain its own span even when the name repeats. */
typedef struct { char *name; uint32_t start, end; int callee; } SymbolUse;
typedef lp_vec(SymbolUse) SymbolUses;

static void record_decl_ident(const char *src, size_t len, uint32_t sb, uint32_t eb,
                              int is_fn, lp_strmap *decls){
    if (eb <= sb || eb > len) return;
    bool fresh;
    int *kind = lp_strmap_get(decls, src + sb, eb - sb, &fresh);
    if (fresh || is_fn) *kind = is_fn;
}

static void collect_ast_declared_idents(TSNode node, const char *src, size_t len, int in_decl, int in_fn_decl,
                                        lp_strmap *decls){
    if (ts_node_is_null(node)) return;
    const char *tp = ts_node_type(node);
    if (!tp || is_comment_node_type(tp)) return;
    if (is_ident_node_type(tp) && in_decl) {
        if (!strcmp(tp, "type_identifier") && in_decl < 2) return;
        record_decl_ident(src, len, ts_node_start_byte(node), ts_node_end_byte(node), in_fn_decl, decls);
        return;
    }
    if (!strcmp(tp, "compound_statement") || !strcmp(tp, "block") ||
        !strcmp(tp, "argument_list") || !strcmp(tp, "arguments")) {
        in_decl = 0;
        in_fn_decl = 0;
    }
    if (!strcmp(tp, "init_declarator") || !strcmp(tp, "variable_declarator")) {
        TSNode d = ts_node_child_by_field_name(node, "declarator", 10);
        if (ts_node_is_null(d)) d = ts_node_child_by_field_name(node, "name", 4);
        TSNode v = ts_node_child_by_field_name(node, "value", 5);
        if (!ts_node_is_null(d)) collect_ast_declared_idents(d, src, len, 1, in_fn_decl, decls);
        if (!ts_node_is_null(v)) collect_ast_declared_idents(v, src, len, 0, 0, decls);
        return;
    }
    if (!strcmp(tp, "assignment") || !strcmp(tp, "let_declaration")) {
        TSNode lhs = ts_node_child_by_field_name(node, "left", 4);
        if (ts_node_is_null(lhs)) lhs = ts_node_child_by_field_name(node, "pattern", 7);
        TSNode rhs = ts_node_child_by_field_name(node, "right", 5);
        if (ts_node_is_null(rhs)) rhs = ts_node_child_by_field_name(node, "value", 5);
        if (!ts_node_is_null(lhs)) collect_ast_declared_idents(lhs, src, len, 1, 0, decls);
        if (!ts_node_is_null(rhs)) collect_ast_declared_idents(rhs, src, len, 0, 0, decls);
        return;
    }
    if (!strcmp(tp, "preproc_def")) {
        TSNode nm = ts_node_child_by_field_name(node, "name", 4);
        if (!ts_node_is_null(nm)) collect_ast_declared_idents(nm, src, len, 1, 0, decls);
        return;
    }
    if (!strcmp(tp, "function_definition") || !strcmp(tp, "function_item") ||
        !strcmp(tp, "function_declaration") || !strcmp(tp, "method_declaration") ||
        !strcmp(tp, "method_definition")) {
        TSNode nm = ts_node_child_by_field_name(node, "name", 4);
        if (!ts_node_is_null(nm)) collect_ast_declared_idents(nm, src, len, 1, 1, decls);
    }
    int next_decl = in_decl;
    int next_fn = in_fn_decl;
    if (!strcmp(tp, "function_declarator")) {
        TSNode fn = ts_node_child_by_field_name(node, "declarator", 10);
        TSNode pl = ts_node_child_by_field_name(node, "parameters", 10);
        if (!ts_node_is_null(fn)) collect_ast_declared_idents(fn, src, len, 1, 1, decls);
        if (!ts_node_is_null(pl)) collect_ast_declared_idents(pl, src, len, 0, 0, decls);
        return;
    }
    if (!strcmp(tp, "type_definition") || !strcmp(tp, "class_declaration") || !strcmp(tp, "interface_declaration")) {
        next_decl = 2;
        next_fn = 0;
    } else if ((!strcmp(tp, "struct_specifier") || !strcmp(tp, "enum_specifier") || !strcmp(tp, "union_specifier")) &&
               !ts_node_is_null(ts_node_child_by_field_name(node, "body", 4))) {
        TSNode nm = ts_node_child_by_field_name(node, "name", 4);
        if (!ts_node_is_null(nm)) collect_ast_declared_idents(nm, src, len, 2, 0, decls);
        TSNode bd = ts_node_child_by_field_name(node, "body", 4);
        if (!ts_node_is_null(bd)) collect_ast_declared_idents(bd, src, len, 0, 0, decls);
        return;
    } else if (!strcmp(tp, "parameter_declaration") || !strcmp(tp, "field_declaration") || !strcmp(tp, "declaration")) {
        uint32_t nc_d = ts_node_child_count(node);
        for (uint32_t i = 0; i < nc_d; i++) {
            const char *fnm = ts_node_field_name_for_child(node, i);
            int child_decl = (fnm && !strcmp(fnm, "type")) ? 0 : 1;
            collect_ast_declared_idents(ts_node_child(node, i), src, len, child_decl, 0, decls);
        }
        return;
    } else if (!strcmp(tp, "parameter") || !strcmp(tp, "typed_parameter") ||
               !strcmp(tp, "default_parameter") || !strcmp(tp, "formal_parameters") || !strcmp(tp, "parameters")) {
        next_decl = 1;
        next_fn = 0;
    }
    uint32_t nc = ts_node_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        collect_ast_declared_idents(ts_node_child(node, i), src, len, next_decl, next_fn, decls);
    }
}

static void collect_span_idents(TSNode node, const char *src, size_t len, uint32_t sb, uint32_t eb, int is_callee,
                                SymbolUses *uses){
    if (ts_node_is_null(node)) return;
    uint32_t nsb = ts_node_start_byte(node), neb = ts_node_end_byte(node);
    if (neb <= sb || nsb >= eb) return;
    const char *tp = ts_node_type(node);
    if (is_ident_node_type(tp) && neb > nsb && neb <= len) {
        size_t size = neb - nsb;
        char *name = lp_alloc(size + 1);
        memcpy(name, src + nsb, size);
        name[size] = 0;
        lp_push(uses, ((SymbolUse){name, nsb, neb, is_callee}));
        return;
    }
    if (tp && (!strcmp(tp, "call_expression") || !strcmp(tp, "call") || !strcmp(tp, "invocation_expression"))) {
        TSNode fn = ts_node_child_by_field_name(node, "function", 8);
        TSNode args = ts_node_child_by_field_name(node, "arguments", 9);
        if (!ts_node_is_null(fn)) collect_span_idents(fn, src, len, sb, eb, 1, uses);
        if (!ts_node_is_null(args)) collect_span_idents(args, src, len, sb, eb, 0, uses);
        return;
    }
    uint32_t nc = ts_node_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        collect_span_idents(ts_node_child(node, i), src, len, sb, eb, 0, uses);
    }
}

/* The edit metric is unchanged. Keep a single row, sized by the shorter
 * identifier. No length sentinel doubles as an observed distance. */
static size_t symbol_distance(const char *a, const char *b){
    size_t la = strlen(a), lb = strlen(b);
    if (la < lb) return symbol_distance(b, a);
    size_t *dp = lp_alloc((lb + 1) * sizeof *dp);
    for (size_t j = 0; j <= lb; j++) dp[j] = j;
    for (size_t i = 1; i <= la; i++) {
        size_t diag = dp[0];
        dp[0] = i;
        for (size_t j = 1; j <= lb; j++) {
            size_t change = diag + (a[i-1] != b[j-1]);
            size_t shift = 1 + (dp[j-1] < dp[j] ? dp[j-1] : dp[j]);
            diag = dp[j];
            dp[j] = change < shift ? change : shift;
        }
    }
    size_t result = dp[lb];
    lp_free(dp);
    return result;
}

static char *ooda_file_basename(Reader *rd, const lp_id *file){
    lp_id q[32]; int qd[32]; int head = 0, tail = 0;
    q[tail] = *file; qd[tail++] = 0;
    lp_id fn_id = text_ref(CTX[0], (const uint8_t *)"filename", 8).id;
    lp_id pn_id = text_ref(CTX[0], (const uint8_t *)"pathname", 8).id;
    while (head < tail) {
        lp_id at = q[head]; int depth = qd[head++];
        lp_id kid[64];
        size_t n = reader_parts(rd, &at, kid, 64);
        if (!n) continue;
        if (n == 2 && lp_id_eq(&kid[0], &fn_id))
            return reader_text(rd, &kid[1], 256);
        if (n == 2 && lp_id_eq(&kid[0], &pn_id)) {
            lp_id segs[64];
            size_t ns = reader_parts(rd, &kid[1], segs, 64);
            if (ns > 0 && ns <= 64) return reader_text(rd, &segs[ns - 1], 256);
            return reader_text(rd, &kid[1], 256);
        }
        for (size_t i = 0; i < n && i < 64; i++) {
            lp_id two[4];
            size_t tn = reader_parts(rd, &kid[i], two, 4);
            if (tn == 2 && lp_id_eq(&two[0], &fn_id))
                return reader_text(rd, &two[1], 256);
            if (tn == 2 && lp_id_eq(&two[0], &pn_id)) {
                lp_id segs[64];
                size_t ns = reader_parts(rd, &two[1], segs, 64);
                if (ns > 0 && ns <= 64) return reader_text(rd, &segs[ns - 1], 256);
                return reader_text(rd, &two[1], 256);
            }
            if (depth < 3 && i < 4 && tail < 32 && lp_tier0_codepoint(T0, &kid[i]) < 0) {
                q[tail] = kid[i]; qd[tail++] = depth + 1;
            }
        }
    }
    return NULL;
}

static int format_lang_import(const char *lang, const char *fname, const char *sym, char *out, size_t cap){
    if (!lang || !fname || !*fname || !out || !cap) return 0;
    size_t fl = strlen(fname);
    if (!strcmp(lang, "c") || !strcmp(lang, "cpp")) {
        int is_hdr = (fl > 2 && !strcmp(fname + fl - 2, ".h")) || (fl > 4 && !strcmp(fname + fl - 4, ".hpp"));
        if (!is_hdr) return 0;
        snprintf(out, cap, "#include \"%s\"\n", fname);
        return 1;
    }
    if (!strcmp(lang, "python") && fl > 3 && !strcmp(fname + fl - 3, ".py") && sym && *sym) {
        snprintf(out, cap, "from %.*s import %s\n", (int)(fl - 3), fname, sym);
        return 1;
    }
    if ((!strcmp(lang, "javascript") || !strcmp(lang, "typescript")) &&
        ((fl > 3 && (!strcmp(fname + fl - 3, ".js") || !strcmp(fname + fl - 3, ".ts"))) ||
         (fl > 4 && (!strcmp(fname + fl - 4, ".jsx") || !strcmp(fname + fl - 4, ".tsx")))) &&
        sym && *sym) {
        size_t stem = (fname[fl - 4] == '.') ? (fl - 4) : (fl - 3);
        snprintf(out, cap, "import { %s } from \"./%.*s\";\n", sym, (int)stem, fname);
        return 1;
    }
    return 0;
}

/* Stage C1: Substrate Workspace AST resolution — resolve undeclared symbols directly from ingested
 * `declared identifier` / `declaration signature` AST claims in PostgreSQL (zero hardcoded stdlib tables). */
static int substrate_ast_resolve_symbol(PGconn *pg, const char *lang, const char *src, size_t len,
                                        const char *sym, int orig_errors,
                                        const lp_id *tried, size_t ntried,
                                        char **patched_out, size_t *patched_len_out){
    if (!pg || !lang || !*lang || !sym || !*sym) return 1;
    Ref sym_ref = text_ref(CTX[0], (const uint8_t *)sym, strlen(sym));
    Ref rel_decl = text_ref(CTX[0], (const uint8_t *)"declared identifier", 19);
    int nh = 0;
    Hold *h = holds_both(pg, &sym_ref.id, 1, &rel_decl.id, &nh);

    Reader *rd = reader_new(pg);
    int resolved = 0;
    for (int i = 0; h && i < nh && !resolved; i++) {
        if (!h[i].claim) continue;
        lp_id parts[4];
        size_t np = lp_path_ids(h[i].path, (size_t)h[i].path_len, parts, 4);
        if (np != 3 || !lp_id_eq(&parts[1], &rel_decl.id) || !lp_id_eq(&parts[2], &sym_ref.id)) continue;

        HeldUp up;
        held_up(pg, &h[i].entity, 1, HELD_CONTENT, -1, INT32_MAX, &up);
        for (size_t k = 0; k < up.n && !resolved; k++) {
            if (!up.node[k].file) continue;
            char *fname = ooda_file_basename(rd, &up.node[k].id);
            if (!fname) continue;
            char inc[320];
            if (strstr(src, fname) == NULL && format_lang_import(lang, fname, sym, inc, sizeof inc)) {
                char *cand = NULL; size_t cand_len = 0;
                if (lp_ooda_splice(src, len, 0u, 0u, inc, strlen(inc), &cand, &cand_len) == 0) {
                    if (candidate_is_new_and_valid(cand, cand_len, lang, orig_errors, tried, ntried)) {
                        *patched_out = cand; *patched_len_out = cand_len;
                        resolved = 1;
                    } else {
                        free(cand);
                    }
                }
            }
            free(fname);
        }
        held_up_free(&up);
    }
    if (!resolved) {
        HeldUp up;
        held_up(pg, &sym_ref.id, 1, HELD_CONTENT, -1, INT32_MAX, &up);
        for (size_t k = 0; k < up.n && !resolved; k++) {
            if (!up.node[k].file) continue;
            char *fname = ooda_file_basename(rd, &up.node[k].id);
            if (!fname) continue;
            char inc[320];
            if (strstr(src, fname) == NULL && format_lang_import(lang, fname, sym, inc, sizeof inc)) {
                char *cand = NULL; size_t cand_len = 0;
                if (lp_ooda_splice(src, len, 0u, 0u, inc, strlen(inc), &cand, &cand_len) == 0) {
                    if (candidate_is_new_and_valid(cand, cand_len, lang, orig_errors, tried, ntried)) {
                        *patched_out = cand; *patched_len_out = cand_len;
                        resolved = 1;
                    } else {
                        free(cand);
                    }
                }
            }
            free(fname);
        }
        held_up_free(&up);
    }
    reader_free(rd);
    holds_free(h, nh);
    return resolved ? 0 : 1;
}

/* Synthesize minimal targeted AST/scope/substrate patch Δ guided by loss_contrast culprit + CST + substrate. */
static int synthesize_delta(PGconn *pg, Firmware *fw, const char *prompt, const char *lang,
                            const char *src, size_t len, const char *log,
                            uint32_t culprit_sb, uint32_t culprit_eb,
                            const lp_id *tried, size_t ntried,
                            char **patched_out, size_t *patched_len_out){
    if (!log) log = "";
    int err_col = -1;
    int err_line = extract_error_loc(log, &err_col);
    uint32_t lsb = 0, leb = (uint32_t)len;
    if (err_line > 0) line_byte_range(src, len, err_line, &lsb, &leb);
    else if (culprit_eb > culprit_sb && culprit_eb <= len) { lsb = culprit_sb; leb = culprit_eb; }

    TSTree *tree = parse_cst(src, len, lang);
    int orig_errors = tree ? count_cst_errors(ts_tree_root_node(tree)) : 0;

    /* Stage A: Formal Grammar Repair (Tree-sitter MISSING token & CST delimiter balance) */
    if (tree && orig_errors > 0) {
        TSNode root = ts_tree_root_node(tree);
        uint32_t ins_byte = 0; const char *tok = NULL;
        if (find_first_missing_token(root, &ins_byte, &tok) && tok) {
            char *cand = NULL; size_t cand_len = 0;
            if (lp_ooda_splice(src, len, ins_byte, ins_byte, tok, strlen(tok), &cand, &cand_len) == 0) {
                if (candidate_is_new_and_valid(cand, cand_len, lang, orig_errors - 1, tried, ntried)) {
                    ts_tree_delete(tree);
                    *patched_out = cand; *patched_len_out = cand_len;
                    return 0;
                }
                free(cand);
            }
        }
        lp_buf stack = {0};
        find_unclosed_delimiter_cst(root, src, len, &stack);
        char open_ch = stack.n ? (char)stack.b[stack.n - 1] : 0;
        lp_buf_free(&stack);
        if (open_ch) {
            const char *closer = (open_ch == '(') ? ")" : (open_ch == '[') ? "]" : "\n}\n";
            uint32_t pos = (open_ch == '{') ? (uint32_t)len : leb;
            if (open_ch != '{' && pos > lsb) {
                while (pos > lsb && (src[pos - 1] == ' ' || src[pos - 1] == ';' || src[pos - 1] == '\t')) pos--;
            }
            char *cand = NULL; size_t cand_len = 0;
            if (lp_ooda_splice(src, len, pos, pos, closer, strlen(closer), &cand, &cand_len) == 0) {
                if (candidate_is_new_and_valid(cand, cand_len, lang, orig_errors - 1, tried, ntried)) {
                    ts_tree_delete(tree);
                    *patched_out = cand; *patched_len_out = cand_len;
                    return 0;
                }
                free(cand);
            }
        }
    }

    /* Stage B: rank eligible declarations by edit distance, then residual.
     * Neither spelling length nor declaration order is a reason to drop
     * the only possible repair. The verifier still decides acceptance. */
    if (tree) {
        TSNode root = ts_tree_root_node(tree);
        lp_strmap *decls = lp_strmap_sized(sizeof(int));
        SymbolUses uses = {0};
        collect_ast_declared_idents(root, src, len, 0, 0, decls);
        collect_span_idents(root, src, len, lsb, leb, 0, &uses);
        size_t ndecls = lp_strmap_count(decls);
        int resolved = 0;
        lp_vec(size_t) closest = {0};
        for (size_t i = 0; i < uses.n && !resolved; i++) {
            SymbolUse use = uses.v[i];
            if (lp_strmap_find(decls, use.name, strlen(use.name)) >= 0) continue;
            size_t best = SIZE_MAX;
            closest.n = 0;
            for (size_t d = 0; d < ndecls; d++) {
                if (use.callee && !*(int *)lp_strmap_at(decls, d)) continue;
                size_t distance = symbol_distance(use.name, lp_strmap_key(decls, d, NULL));
                if (distance > best) continue;
                if (distance < best) { best = distance; closest.n = 0; }
                lp_push(&closest, d);
            }
            if (closest.n) {
                double src_vec[LP_OODA_VEC_DIM];
                if (closest.n > 1) ooda_embed_ast_feature(src, len, lang, src_vec);
                char *best_cand = NULL; size_t best_cand_len = 0; double best_res = -1.0;
                for (size_t j = 0; j < closest.n; j++) {
                    size_t size;
                    const char *replacement = lp_strmap_key(decls, closest.v[j], &size);
                    char *cand = NULL; size_t cand_len = 0;
                    if (lp_ooda_splice(src, len, use.start, use.end, replacement, size, &cand, &cand_len) != 0)
                        continue;
                    if (!candidate_is_new_and_valid(cand, cand_len, lang, orig_errors, tried, ntried)) {
                        free(cand);
                        continue;
                    }
                    double qres = 0.0;
                    if (closest.n > 1) {
                        double cvec[LP_OODA_VEC_DIM];
                        ooda_embed_ast_feature(cand, cand_len, lang, cvec);
                        lp_ooda_qr_residuals(src_vec, 1u, cvec, 1u, LP_OODA_VEC_DIM, &qres);
                    }
                    if (!best_cand || qres > best_res) {
                        free(best_cand);
                        best_cand = cand;
                        best_cand_len = cand_len;
                        best_res = qres;
                    } else {
                        free(cand);
                    }
                }
                if (best_cand) {
                    *patched_out = best_cand; *patched_len_out = best_cand_len;
                    resolved = 1;
                }
            }
            if (!resolved && pg)
                resolved = substrate_ast_resolve_symbol(pg, lang, src, len, use.name, orig_errors,
                    tried, ntried, patched_out, patched_len_out) == 0;
        }
        lp_vec_free(&closest);
        for (size_t i = 0; i < uses.n; i++) lp_free(uses.v[i].name);
        lp_vec_free(&uses);
        lp_strmap_free(decls);
        ts_tree_delete(tree);
        if (resolved) return 0;
    }

    /* Stage C: Substrate-Coupled Repair via lp_forward_execute */
    if (pg && fw) {
        size_t cul_n = (culprit_eb > culprit_sb && culprit_eb <= len) ? (size_t)(culprit_eb - culprit_sb) : 0;
        /* Byte prefixes could split a Unicode scalar or remove the diagnostic. */
        lp_buf diagnostic = {0};
        lp_buf_cstr(&diagnostic, prompt);
        lp_buf_byte(&diagnostic, ' ');
        if (cul_n) lp_buf_put(&diagnostic, src + culprit_sb, cul_n);
        lp_buf_byte(&diagnostic, ' ');
        lp_buf_cstr(&diagnostic, log);
        lp_envelope env = lp_envelope_preset(LP_ENVELOPE_STANDARD);
        LpForwardRequest freq = {
            .pg = pg, .fw = fw,
            .prompt_text = diagnostic.b,
            .prompt_len = diagnostic.n,
            .read_only = 1, .max_emit = 0, /* use firmware emit */ .temperature = -1.0,
            .envelope = &env
        };
        LpForwardResult fres = { 0 };
        int rc = lp_forward_execute(&freq, &fres);
        lp_buf_free(&diagnostic);
        if (rc == 0 && fres.text && fres.text_len > 0) {
            int prepend = (!strncmp(fres.text, "#include", 8) || !strncmp(fres.text, "import ", 7) ||
                           !strncmp(fres.text, "using ", 6));
            uint32_t sp_sb = prepend ? 0u : (culprit_eb > culprit_sb && culprit_eb <= len ? culprit_sb : 0u);
            uint32_t sp_eb = prepend ? 0u : (culprit_eb > culprit_sb && culprit_eb <= len ? culprit_eb : 0u);
            if (prepend || culprit_eb > culprit_sb) {
                char *cand = NULL; size_t cand_len = 0;
                if (lp_ooda_splice(src, len, sp_sb, sp_eb, fres.text, fres.text_len, &cand, &cand_len) == 0) {
                    if (candidate_is_new_and_valid(cand, cand_len, lang, orig_errors, tried, ntried)) {
                        lp_forward_result_free(&fres);
                        *patched_out = cand; *patched_len_out = cand_len;
                        return 0;
                    }
                    free(cand);
                }
            }
        }
        lp_forward_result_free(&fres);
    }

    return 1;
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
            ran = os_run_captured(args.v, req->verify_timeout_s, 0, log, code);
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

    const char *lang = (req->lang && *req->lang) ? req->lang : "c";
    Ref root0 = { 0 }; Ref *nodes = NULL; uint32_t *sb = NULL, *eb = NULL; size_t n_nodes = 0;
    lp_ooda_decompose_ast(cur_src, cur_len, lang, &root0, &nodes, &sb, &eb, &n_nodes);
    out->source_id = root0.id;
    out->patched_id = root0.id;
    free(nodes); free(sb); free(eb);

    /* Missing verifier: fail loud if write_file or active repair rounds were requested; otherwise mark unverified draft */
    if (!req->verify_cmd || !*req->verify_cmd) {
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
        if (!req->read_only && req->conninfo && *req->conninfo)
            emit_monologue_witness(req->conninfo, &root0, req->prompt ? req->prompt : "unverified draft", 1u);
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

    /* Use a scratch file whenever !write_file or no code_path was supplied so user files are never overwritten in read-only mode
     * and code_text repairs are always materialized on disk for verify_cmd. */
    int use_tmp = (!req->write_file || !req->code_path || !*req->code_path);
    char *tmp_path = use_tmp ? ooda_make_tmp_path(req->code_path, lang) : NULL;

    /* Never forget a failed hypothesis during a long verifier run. */
    lp_vec(lp_id) tried_roots = {0};

    for (int round = 0; round < max_rounds; round++) {
        out->rounds_run = round + 1;
        Ref cur_root = { 0 }; Ref *ast = NULL; uint32_t *as = NULL, *ae = NULL; size_t nast = 0;
        lp_ooda_decompose_ast(cur_src, cur_len, lang, &cur_root, &ast, &as, &ae, &nast);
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
            free(ast); free(as); free(ae);
            break;
        }

        int passed = (ran && vcode == 0);
        if (!req->read_only && req->conninfo && *req->conninfo) {
            LpToolchainReport rep = {
                .conninfo = req->conninfo,
                .witness_name = witness,
                .target_label = req->code_path ? req->code_path : lang,
                .subject = &cur_root,
                .constituents = ast,
                .nconstituents = nast,
                .passed = passed,
                .position = (uint32_t)(round + 1)
            };
            lp_toolchain_witness(&rep, NULL, NULL);
        }

        if (passed) {
            out->verified = 1;
            out->patched_code = cur_src;
            out->patched_len = cur_len;
            snprintf(out->disposition, sizeof out->disposition, "verified: toolchain passed (WIN)");
            if (tmp_path) { remove(tmp_path); lp_free(tmp_path); }
            if (!use_tmp && req->write_file && req->code_path && *req->code_path)
                write_whole_file(req->code_path, cur_src, cur_len);
            free(orig_src);
            free(ast); free(as); free(ae);
            lp_vec_free(&tried_roots);
            if (owns_pg) PQfinish(pg);
            return 0;
        }

        /* Causal localization via microsecond salience_of(loss_contrast), aligned with verifier error line. */
        uint32_t cul_sb = 0, cul_eb = 0; double best_lc = -1.0; lp_id cul_id = { 0 };
        double *node_lc = nast > 0 ? calloc(nast, sizeof(double)) : NULL;
        if (pg && nast > 0) {
            lp_id *aids = malloc(sizeof(lp_id) * nast);
            for (size_t k = 0; k < nast; k++) aids[k] = ast[k].id;
            int nsal = 0;
            LpSalienceRow *sal = salience_of(pg, aids, (int)nast, NULL, 0, &nsal);
            for (int r = 0; r < nsal; r++) {
                double score = sal[r].loss_contrast;
                if (sal[r].ord >= 1 && (size_t)sal[r].ord <= nast) {
                    size_t idx = (size_t)sal[r].ord - 1;
                    node_lc[idx] = score;
                    if (score > best_lc) {
                        best_lc = score; cul_id = sal[r].id;
                        cul_sb = as[idx]; cul_eb = ae[idx];
                    }
                }
            }
            free(sal); free(aids);
        }
        int err_line = extract_error_loc(out->verifier_log, NULL);
        if (err_line > 0 && nast > 0) {
            uint32_t lsb = 0, leb = 0;
            line_byte_range(cur_src, cur_len, err_line, &lsb, &leb);
            double line_best_lc = -2.0;
            int line_pick = -1;
            for (size_t k = 0; k < nast; k++) {
                if (as[k] >= lsb && ae[k] <= leb) {
                    double lc = node_lc ? node_lc[k] : 0.0;
                    if (line_pick < 0 || lc > line_best_lc) { line_best_lc = lc; line_pick = (int)k; }
                }
            }
            if (line_pick >= 0 && (best_lc <= 0.0 || line_best_lc >= best_lc * 0.5)) {
                cul_id = ast[line_pick].id; cul_sb = as[line_pick]; cul_eb = ae[line_pick];
                if (line_best_lc > best_lc) best_lc = line_best_lc;
            }
        }
        free(node_lc);
        out->culprit_id = cul_id;
        out->culprit_contrast = best_lc > 0.0 ? best_lc : 0.0;
        out->culprit_start = cul_sb;
        out->culprit_end = cul_eb;

        if (!req->read_only && req->conninfo && *req->conninfo)
            emit_monologue_witness(req->conninfo, &cur_root, out->verifier_log ? out->verifier_log : "repair hypothesis", (uint32_t)(round + 1));

        /* No unverified final edit can become the returned candidate. */
        if (round + 1 == max_rounds) { free(ast); free(as); free(ae); break; }
        lp_push(&tried_roots, cur_root.id);

        char *next_src = NULL; size_t next_len = 0;
        int patched = synthesize_delta(pg, req->fw, req->prompt, lang, cur_src, cur_len, out->verifier_log, cul_sb, cul_eb, tried_roots.v, tried_roots.n, &next_src, &next_len);
        free(ast); free(as); free(ae);

        if (patched != 0 || !next_src || (next_len == cur_len && memcmp(next_src, cur_src, cur_len) == 0)) {
            free(next_src);
            break;
        }
        free(cur_src);
        cur_src = next_src;
        cur_len = next_len;
    }

    if (tmp_path) { remove(tmp_path); lp_free(tmp_path); }
    if (!use_tmp && orig_src && req->code_path && *req->code_path)
        write_whole_file(req->code_path, orig_src, orig_len);
    free(orig_src);
    lp_vec_free(&tried_roots);
    if (owns_pg) PQfinish(pg);
    out->verified = 0;
    out->patched_code = cur_src;
    out->patched_len = cur_len;
    snprintf(out->disposition, sizeof out->disposition, "WHY_NOT: verifier exited %d after %d rounds (culprit %u..%u)", out->exit_code, out->rounds_run, out->culprit_start, out->culprit_end);
    return 1;
}

void lp_ooda_result_free(LpOodaResult *out){
    if (!out) return;
    free(out->patched_code);
    free(out->verifier_log);
    memset(out, 0, sizeof *out);
}
