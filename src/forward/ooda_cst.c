#include "ooda.h"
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

static inline int is_comment_node_type(const char *tp){
    return tp && strstr(tp, "comment") != NULL;
}
static inline int is_string_or_comment_type(const char *tp){
    return tp && (strstr(tp, "comment") != NULL || strstr(tp, "string") != NULL || strstr(tp, "char") != NULL);
}
static inline int is_ident_node_type(const char *tp){
    if (!tp) return 0;
    return !strcmp(tp, "identifier") ||
           !strcmp(tp, "field_identifier") ||
           !strcmp(tp, "property_identifier") ||
           !strcmp(tp, "shorthand_property_identifier_pattern") ||
           !strcmp(tp, "type_identifier");
}
int lp_ooda_extract_error_loc(const char *log, int *col_out);
void lp_ooda_line_byte_range(const char *src, size_t len, int target_line, uint32_t *sb_out, uint32_t *eb_out);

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
        if (tlen) {
            *byte_out = ts_node_start_byte(node);
            *tok_out = tp;
            return 1;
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

typedef lp_vec(Ref) AstRefs;

/* A declaration edit changes one identifier and its enclosing syntax.
 * Keep every distinct enclosing span, in leaf-to-root order. Do not
 * include an unrelated sibling just because its spelling is repeated. */
static int edit_branch(TSTree *tree, const char *src, size_t len, uint32_t lo, uint32_t hi,
                       AstRefs *refs, LpOodaCurve *curve){
    if (!tree || hi <= lo || hi > len) return 0;
    curve->start = refs->n;
    TSNode node = ts_node_named_descendant_for_byte_range(ts_tree_root_node(tree), lo, hi);
    uint32_t prev_start = 0, prev_end = 0;
    for (; !ts_node_is_null(node); node = ts_node_parent(node)) {
        uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
        if (start == prev_start && end == prev_end) continue;
        if (end <= start || end > len) return 0;
        lp_push(refs, text_ref(CTX[0], (const uint8_t *)src + start, end - start));
        prev_start = start;
        prev_end = end;
    }
    curve->count = refs->n - curve->start;
    return curve->count != 0;
}

static int check_candidate(const char *cand, size_t cand_len, const char *lang,
                           int max_allowed_errors, const lp_id *tried, size_t ntried,
                           TSTree **keep){
    if (!cand || cand_len > UINT32_MAX) return 0;
    Ref cref = text_ref(CTX[0], (const uint8_t *)cand, cand_len);
    for (size_t i = 0; i < ntried; i++)
        if (lp_id_eq(&cref.id, &tried[i])) return 0;
    TSTree *tree = parse_cst(cand, cand_len, lang);
    if (tree && count_cst_errors(ts_tree_root_node(tree)) > max_allowed_errors) {
        ts_tree_delete(tree);
        return 0;
    }
    if (keep) *keep = tree;
    else if (tree) ts_tree_delete(tree);
    return 1;
}

static int candidate_is_new_and_valid(const char *cand, size_t cand_len, const char *lang,
                                      int max_allowed_errors, const lp_id *tried, size_t ntried){
    return check_candidate(cand, cand_len, lang, max_allowed_errors, tried, ntried, NULL);
}

/* Parsers usually report a missing terminal where recovery stopped. The
 * verifier can independently mark an earlier boundary. Try that boundary
 * first, preserving the input's line ending and checking the entire tree. */
static bool insert_before_observation(const char *src,size_t len,const char *lang,
        uint32_t boundary,uint32_t recovered,const char *token,int errors,
        const lp_id *tried,size_t ntried,char **out,size_t *out_len){
    if(!boundary || boundary>=len || boundary>=recovered || !token || !*token) return false;
    uint32_t at=boundary;
    while(at && isspace((unsigned char)src[at-1])) at--;
    while(at<boundary && src[at]!='\n') at++;
    if(at==boundary) return false;
    bool cr=at && src[at-1]=='\r';
    at++;
    lp_buf addition={0};
    lp_buf_cstr(&addition,token);
    lp_buf_cstr(&addition,cr?"\r\n":"\n");
    char *candidate=NULL;
    size_t n=0;
    int rc=lp_ooda_splice(src,len,at,at,(const char *)addition.b,addition.n,&candidate,&n);
    lp_buf_free(&addition);
    if(!rc && candidate_is_new_and_valid(candidate,n,lang,errors-1,tried,ntried)){
        *out=candidate; *out_len=n;
        return true;
    }
    free(candidate);
    return false;
}

/* When the failing check is outside the source, there may be no source
 * token to localize. Parallel subtrees supply alternatives at the same
 * grammar slot. Keep named operands intact and let the verifier decide. */
static bool transfer_terminal(TSNode parent,const char *src,size_t len,const char *lang,
        const lp_id *tried,size_t ntried,char **out,size_t *out_len){
    if(ts_node_is_null(parent) || is_string_or_comment_type(ts_node_type(parent))) return false;
    uint32_t n=ts_node_named_child_count(parent);
    for(uint32_t i=0;i<n;i++){
        TSNode a=ts_node_named_child(parent,i);
        uint32_t arity=ts_node_child_count(a);
        if(!arity || !ts_node_named_child_count(a) || is_string_or_comment_type(ts_node_type(a))) continue;
        for(uint32_t j=0;j<n;j++){
            if(i==j) continue;
            TSNode b=ts_node_named_child(parent,j);
            if(ts_node_symbol(a)!=ts_node_symbol(b) || arity!=ts_node_child_count(b)) continue;
            uint32_t variant=UINT32_MAX;
            bool compatible=true;
            for(uint32_t k=0;k<arity;k++){
                TSNode left=ts_node_child(a,k),right=ts_node_child(b,k);
                if(ts_node_is_named(left)!=ts_node_is_named(right)){ compatible=false; break; }
                if(ts_node_is_named(left) || ts_node_symbol(left)==ts_node_symbol(right)) continue;
                if(variant!=UINT32_MAX || ts_node_child_count(left) || ts_node_child_count(right)){
                    compatible=false; break;
                }
                variant=k;
            }
            if(!compatible || variant==UINT32_MAX) continue;
            TSNode slot=ts_node_child(a,variant), donor=ts_node_child(b,variant);
            uint32_t start=ts_node_start_byte(donor),end=ts_node_end_byte(donor);
            if(end<=start || end>len) continue;
            char *candidate=NULL;
            size_t bytes=0;
            if(lp_ooda_splice(src,len,ts_node_start_byte(slot),ts_node_end_byte(slot),
                              src+start,end-start,&candidate,&bytes)) continue;
            if(candidate_is_new_and_valid(candidate,bytes,lang,0,tried,ntried)){
                *out=candidate; *out_len=bytes;
                return true;
            }
            free(candidate);
        }
        if(transfer_terminal(a,src,len,lang,tried,ntried,out,out_len)) return true;
    }
    return false;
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

static int format_lang_import(const char *lang, const char *fname, const char *sym, lp_buf *out){
    if (!lang || !fname || !*fname || !out) return 0;
    size_t fl = strlen(fname);
    if (!strcmp(lang, "c") || !strcmp(lang, "cpp")) {
        int is_hdr = (fl > 2 && !strcmp(fname + fl - 2, ".h")) || (fl > 4 && !strcmp(fname + fl - 4, ".hpp"));
        if (!is_hdr) return 0;
        lp_buf_fmt(out, "#include \"%s\"\n", fname);
        return 1;
    }
    if (!strcmp(lang, "python") && fl > 3 && !strcmp(fname + fl - 3, ".py") && sym && *sym) {
        lp_buf_fmt(out, "from %.*s import %s\n", (int)(fl - 3), fname, sym);
        return 1;
    }
    if ((!strcmp(lang, "javascript") || !strcmp(lang, "typescript")) &&
        ((fl > 3 && (!strcmp(fname + fl - 3, ".js") || !strcmp(fname + fl - 3, ".ts"))) ||
         (fl > 4 && (!strcmp(fname + fl - 4, ".jsx") || !strcmp(fname + fl - 4, ".tsx")))) &&
        sym && *sym) {
        size_t stem = (fname[fl - 4] == '.') ? (fl - 4) : (fl - 3);
        lp_buf_fmt(out, "import { %s } from \"./%.*s\";\n", sym, (int)stem, fname);
        return 1;
    }
    return 0;
}

/* Block on the width of the wire mask, then deduplicate every matching
 * declaration file before requesting metadata. */
static int import_candidate(PGconn *pg, Reader *rd, const LpOodaRequest *request, const lp_id *keys, size_t n,
                            const char *lang, const char *sym, const char *src, size_t len,
                            int errors, const lp_id *tried, size_t ntried,
                            char **patched_out, size_t *patched_len_out){
    lp_idmap *files = lp_idmap_new();
    const size_t width = sizeof(uint64_t) * CHAR_BIT;
    for (size_t start = 0; start < n; start += width) {
        size_t amount = n - start < width ? n - start : width;
        uint64_t hubs; int levels, cut; size_t nf;
        HeldFile *found = held_in_scoped(pg, request->witness_scope, request->nwitness_scope,
                                  request->witness_scoped, keys + start, (int)amount, -1, INT64_MAX,
                                  &hubs, &levels, &cut, &nf);
        if (hubs || cut) {
            lp_free(found);
            lp_idmap_free(files);
            return -1;
        }
        /* Preserve declaration precedence across and within transport blocks. */
        for (size_t i = 0; i < amount; i++)
            for (size_t j = 0; j < nf; j++)
                if (found[j].keys & (UINT64_C(1) << i))
                    lp_idmap_put(files, &found[j].file, NULL);
        lp_free(found);
    }
    size_t nf = lp_idmap_count(files);
    ReaderFileMeta *meta = nf ? xrealloc(NULL, nf * sizeof *meta) : NULL;
    int result = reader_file_meta_many(rd, lp_idmap_keys(files), nf, meta) ? 1 : -1;
    lp_idmap_free(files);
    lp_buf inc = {0};
    for (size_t i = 0; i < nf && result == 1; i++) {
        const char *fname = meta[i].filename;
        if (!fname && meta[i].pathname) {
            fname = meta[i].pathname;
            for (const char *p = fname; *p; p++)
                if (*p == '/' || *p == '\\') fname = p + 1;
        }
        if (!fname || !*fname || strstr(src, fname)) continue;
        lp_buf_clear(&inc);
        if (!format_lang_import(lang, fname, sym, &inc)) continue;
        char *cand = NULL; size_t cand_len = 0;
        if (lp_ooda_splice(src, len, 0, 0, (const char *)inc.b, inc.n, &cand, &cand_len)) continue;
        if (candidate_is_new_and_valid(cand, cand_len, lang, errors, tried, ntried)) {
            *patched_out = cand; *patched_len_out = cand_len;
            result = 0;
        } else free(cand);
    }
    lp_buf_free(&inc);
    for (size_t i = 0; i < nf; i++) reader_file_meta_free(meta + i);
    free(meta);
    return result;
}

/* Import requires a witnessed declaration in the selected scope. A use
 * of the same spelling in another file is not a declaration. */
static int substrate_ast_resolve_symbol(PGconn *pg, const LpOodaRequest *request, const char *lang, const char *src, size_t len,
                                        const char *sym, int orig_errors,
                                        const lp_id *tried, size_t ntried,
                                        char **patched_out, size_t *patched_len_out){
    if (!pg || !lang || !*lang || !sym || !*sym) return 1;
    Ref sym_ref = text_ref(CTX[0], (const uint8_t *)sym, strlen(sym));
    const lp_id *rel_decl = &request->fw->id.declaration_relation;
    int nh = 0;
    Hold *h = holds_both_scoped(pg, &sym_ref.id, 1, rel_decl, request->witness_scope,
                                 request->nwitness_scope,request->witness_scoped,&nh);

    Reader *rd = reader_new(pg);
    lp_idmap *declarations = lp_idmap_new();
    for (int i = 0; i < nh; i++) {
        if (!h[i].claim) continue;
        lp_claim_parts p;
        if (lp_claim_decode(lp_path_of(h[i].path, (size_t)h[i].path_len), &p) && p.arity == 3 &&
            lp_id_eq(&p.rel, rel_decl) && lp_id_eq(&p.obj, &sym_ref.id))
            lp_idmap_put(declarations, &h[i].entity, NULL);
    }
    holds_free(h, nh);
    int result = import_candidate(pg, rd, request, lp_idmap_keys(declarations), lp_idmap_count(declarations),
                                  lang, sym, src, len, orig_errors, tried, ntried, patched_out, patched_len_out);
    lp_idmap_free(declarations);
    reader_free(rd);
    return result;
}

/* Synthesize minimal targeted AST/scope/substrate patch Δ guided by loss_contrast culprit + CST + substrate. */
int lp_ooda_synthesize_delta(PGconn *pg, const LpOodaRequest *request, const char *lang,
                            const char *src, size_t len, const char *log,
                            uint32_t culprit_sb, uint32_t culprit_eb,
                            const lp_id *tried, size_t ntried,
                            char **patched_out, size_t *patched_len_out){
    Firmware *fw = request->fw;
    const char *prompt = request->prompt;
    if (!log) log = "";
    int err_col = -1;
    int err_line = lp_ooda_extract_error_loc(log, &err_col);
    uint32_t lsb = 0, leb = (uint32_t)len;
    if (err_line > 0) lp_ooda_line_byte_range(src, len, err_line, &lsb, &leb);
    else if (culprit_eb > culprit_sb && culprit_eb <= len) { lsb = culprit_sb; leb = culprit_eb; }

    TSTree *tree = parse_cst(src, len, lang);
    int orig_errors = tree ? count_cst_errors(ts_tree_root_node(tree)) : 0;

    /* Stage A: Formal Grammar Repair (Tree-sitter MISSING token & CST delimiter balance) */
    if (tree && orig_errors > 0) {
        TSNode root = ts_tree_root_node(tree);
        uint32_t ins_byte = 0; const char *tok = NULL;
        if (find_first_missing_token(root, &ins_byte, &tok) && tok) {
            if(err_line>0 && insert_before_observation(src,len,lang,lsb,ins_byte,tok,orig_errors,
                                                        tried,ntried,patched_out,patched_len_out)){
                ts_tree_delete(tree);
                return 0;
            }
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
            if(err_line>0 && insert_before_observation(src,len,lang,lsb,(uint32_t)len,
                    open_ch=='{'?"}":closer,orig_errors,tried,ntried,patched_out,patched_len_out)){
                ts_tree_delete(tree);
                return 0;
            }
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

    /* Stage B: break spelling ties by scoped outcomes and ordered form.
     * Neither spelling length nor declaration order is a reason to drop
     * the only possible repair. The verifier still decides acceptance. */
    if (tree) {
        TSNode root = ts_tree_root_node(tree);
        lp_strmap *decls = lp_strmap_sized(sizeof(int));
        SymbolUses uses = {0};
        collect_ast_declared_idents(root, src, len, 0, 0, decls);
        collect_span_idents(root, src, len, lsb, leb, 0, &uses);
        size_t ndecls = lp_strmap_count(decls);
        int resolved = 0, read_error = 0;
        lp_vec(size_t) closest = {0};
        for (size_t i = 0; i < uses.n && !resolved && !read_error; i++) {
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
            /* When no local declaration is a plausible spelling typo of `use.name`
             * (e.g. an external type/function like `LpEngineHandle` vs local `h`),
             * resolve exact `declared identifier` substrate imports BEFORE trying
             * distant local renames that waste repair rounds. */
            size_t ulen = strlen(use.name);
            int close_local_typo = (closest.n > 0 && best <= 2 && best * 2 < ulen);
            if (!close_local_typo && pg) {
                int result = substrate_ast_resolve_symbol(pg, request, lang, src, len, use.name, orig_errors,
                    tried, ntried, patched_out, patched_len_out);
                if (result < 0) { read_error = 1; break; }
                resolved = result == 0;
            }
            if (!resolved && closest.n) {
                AstRefs refs = {0};
                LpOodaCurve *curves = lp_zalloc((closest.n + 1) * sizeof *curves);
                size_t valid = 0;
                if (closest.n > 1 && !edit_branch(tree, src, len, use.start, use.end, &refs, curves))
                    read_error = 1;
                for (size_t j = 0; j < closest.n && !read_error; j++) {
                    size_t size;
                    const char *replacement = lp_strmap_key(decls, closest.v[j], &size);
                    char *cand = NULL; size_t cand_len = 0;
                    TSTree *parsed = NULL;
                    if (lp_ooda_splice(src, len, use.start, use.end, replacement, size, &cand, &cand_len)) {
                        read_error = 1;
                        break;
                    }
                    if (check_candidate(cand, cand_len, lang, orig_errors, tried, ntried, &parsed)) {
                        closest.v[valid++] = closest.v[j];
                        if (closest.n > 1 && !edit_branch(parsed, cand, cand_len, use.start,
                                                           use.start + (uint32_t)size, &refs, curves + valid))
                            read_error = 1;
                    }
                    if (parsed) ts_tree_delete(parsed);
                    free(cand);
                }
                size_t pick = 1;
                if (!read_error && valid > 1 &&
                    lp_ooda_rank_curves(pg, request, refs.v, refs.n, curves, valid + 1, &pick) < 0)
                    read_error = 1;
                lp_vec_free(&refs);
                lp_free(curves);
                if (read_error) break;
                if (valid) {
                    size_t size;
                    const char *replacement = lp_strmap_key(decls, closest.v[pick - 1], &size);
                    if (lp_ooda_splice(src, len, use.start, use.end, replacement, size,
                                       patched_out, patched_len_out)) read_error = 1;
                    else resolved = 1;
                }
            }
            if (!read_error && !resolved && close_local_typo && pg) {
                int result = substrate_ast_resolve_symbol(pg, request, lang, src, len, use.name, orig_errors,
                    tried, ntried, patched_out, patched_len_out);
                read_error = result < 0;
                resolved = result == 0;
            }
        }
        lp_vec_free(&closest);
        for (size_t i = 0; i < uses.n; i++) lp_free(uses.v[i].name);
        lp_vec_free(&uses);
        lp_strmap_free(decls);
        if(!resolved && !read_error && !orig_errors && err_line>0 && lsb>=len)
            resolved=transfer_terminal(root,src,len,lang,tried,ntried,patched_out,patched_len_out);
        ts_tree_delete(tree);
        if (read_error) return -1;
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
            .pg = pg, .fw = fw, .in_ooda_probe = 1,
            .witness_scope = request->witness_scope, .nwitness_scope = request->nwitness_scope,
            .witness_scoped = request->witness_scoped,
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

