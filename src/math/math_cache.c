/* The math perf-cache (LPPC0001, laplace/perfcache.h): deterministic, content-addressed,
 * memory-mapped ROM for mathematical constants, Unicode TR #25 math symbols and classes,
 * LaTeX math commands, OpenMath Content Dictionary symbols, and deterministic LaTeX <->
 * Unicode <-> OpenMath <-> MathClass crosswalks with 0 DB trips.
 *
 * Sections (records first, then pairs):
 *   constant        DENSE   canonical mathematical constants, sets, and core operators
 *   math_class      DENSE   the 15 Unicode TR #25 MathClass names
 *   unicode_symbol  SPARSE  Unicode TR #25 math symbols (Unicode-Math/projection/classes.tsv)
 *   latex_cmd       SPARSE  LaTeX math commands & notations (latex_commands.tsv + notation.tsv)
 *   openmath_sym    SPARSE  OpenMath Content Dictionary URIs and short cd#symbol handles
 *   math_triple     SPARSE  composed canonical crosswalk triples [a, rel, b]
 *   crosswalk       PAIRS   deterministic (id, tag_id) -> target_id crosswalk table */
#include "reader.h"
#include "math_cache.h"
#include "laplace/os.h"
#include "laplace/tier0.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const lp_tier0_record *mc_t0(void){
    return lp_tier0_map(NULL);
}

enum {
    MS_CONSTANT = 0,
    MS_MATH_CLASS,
    MS_UNICODE_SYM,
    MS_LATEX_CMD,
    MS_OPENMATH_SYM,
    MS_MATH_TRIPLE,
    MS_CROSSWALK,
    MS_NSECTIONS
};

static const char *const MATH_SECTION[MS_NSECTIONS] = {
    "constant", "math_class", "unicode_symbol", "latex_cmd",
    "openmath_sym", "math_triple", "crosswalk"
};

static const char *const MATH_CONSTANTS[] = {
    "0", "1", "2", "e", "i",
    "\xCF\x80",       /* π */
    "\xCF\x84",       /* τ */
    "\xCF\x86",       /* φ */
    "\xCE\xB3",       /* γ */
    "\xE2\x88\x9E",   /* ∞ */
    "\xE2\x88\x85",   /* ∅ */
    "\xE2\x84\x95",   /* ℕ */
    "\xE2\x84\xA4",   /* ℤ */
    "\xE2\x84\x9A",   /* ℚ */
    "\xE2\x84\x9D",   /* ℝ */
    "\xE2\x84\x82",   /* ℂ */
    "\xE2\x84\xB5",   /* ℵ */
    "\xE2\x84\x8F",   /* ℏ */
    "pi", "tau", "phi", "gamma", "euler", "infinity", "emptyset",
    "aleph", "hbar", "zeta", "Gamma", "Re", "Im",
    "sin", "cos", "tan", "exp", "log", "ln", "sqrt",
    "sum", "prod", "int", "lim", "gcd", "lcm"
};
#define N_MATH_CONSTANTS (sizeof(MATH_CONSTANTS) / sizeof(MATH_CONSTANTS[0]))

static const char *const MATH_CLASSES[] = {
    "Normal", "Alphabetic", "Binary", "Closing", "Diacritic",
    "Fence", "GlyphPart", "Large", "Opening", "Punctuation",
    "Relation", "Space", "Unary", "Vary", "Special"
};
#define N_MATH_CLASSES (sizeof(MATH_CLASSES) / sizeof(MATH_CLASSES[0]))

/* ---- canonical decomposition helpers ---- */
static lp_tier0_record rec_from_ref(lp_ref r, uint32_t slot){
    lp_tier0_record x;
    memset(&x, 0, sizeof x);
    x.id = r.id;
    memcpy(x.m, r.c.m, sizeof x.m);
    x.hilbert = lp_hilbert4(&r.c);
    x.rank = slot;
    x.pad = r.tier;
    return x;
}

static lp_ref decompose_text_ref(lp_text *tx, const char *s, size_t len){
    return lp_text_decompose(tx, (const uint8_t *)s, len, NULL, NULL);
}

static lp_ref compose_triple_ref(lp_ref a, lp_ref b, lp_ref c){
    lp_ref parts[3] = { a, b, c };
    return lp_ref_compose(parts, 3, lp_tier_above(parts, 3));
}

typedef struct {
    lp_tier0_record *v;
    size_t n, cap;
} RecVec;

typedef struct {
    lp_pair *v;
    size_t n, cap;
} PairVec;

static void rec_push(RecVec *rv, lp_tier0_record r){
    lp_reserve((void **)&rv->v, &rv->cap, rv->n + 1, sizeof *rv->v);
    rv->v[rv->n++] = r;
}

static void pair_push(PairVec *pv, lp_id a, lp_id b, lp_id c){
    lp_reserve((void **)&pv->v, &pv->cap, pv->n + 1, sizeof *pv->v);
    pv->v[pv->n++] = (lp_pair){ a, b, c };
}

static int cmp_rec_id(const void *a, const void *b){
    const lp_tier0_record *x = a, *y = b;
    return memcmp(x->id.b, y->id.b, 16);
}

static int cmp_pair_key(const void *a, const void *b){
    const lp_pair *x = a, *y = b;
    int c = memcmp(x->a.b, y->a.b, 16);
    return c ? c : memcmp(x->b.b, y->b.b, 16);
}

static void finalize_sparse(RecVec *rv){
    if (rv->n > 1) lp_sort(rv->v, rv->n, sizeof *rv->v, cmp_rec_id);
    size_t w = 0;
    for (size_t i = 0; i < rv->n; i++) {
        if (w > 0 && lp_id_eq(&rv->v[w - 1].id, &rv->v[i].id)) continue;
        rv->v[w] = rv->v[i];
        rv->v[w].rank = (uint32_t)w;
        w++;
    }
    rv->n = w;
}

static void finalize_pairs(PairVec *pv){
    if (pv->n > 1) lp_sort(pv->v, pv->n, sizeof *pv->v, cmp_pair_key);
    size_t w = 0;
    for (size_t i = 0; i < pv->n; i++) {
        if (w > 0 && lp_id_eq(&pv->v[w - 1].a, &pv->v[i].a) && lp_id_eq(&pv->v[w - 1].b, &pv->v[i].b))
            continue;
        pv->v[w++] = pv->v[i];
    }
    pv->n = w;
}

static size_t split_tsv(char *line, char **cols, size_t max_cols){
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
    size_t n = 0;
    char *p = line;
    while (n < max_cols) {
        cols[n++] = p;
        char *tab = strchr(p, '\t');
        if (!tab) break;
        *tab = 0;
        p = tab + 1;
    }
    return n;
}

/* ---- cached process mapping ---- */
static const lp_perfcache *MC;
static const lp_section *MSEC[MS_NSECTIONS];
static int mc_done;
static pthread_mutex_t mc_mu = PTHREAD_MUTEX_INITIALIZER;
static int tags_done;
static lp_id TAG_UNICODE, TAG_LATEX, TAG_OPENMATH, TAG_MATH_CLASS;

static void ensure_tags(void){
    if (__atomic_load_n(&tags_done, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&mc_mu);
    if (!tags_done) {
        const lp_tier0_record *t0 = mc_t0();
        lp_text *tx = t0 ? lp_text_new(t0) : NULL;
        if (tx) {
            TAG_UNICODE    = decompose_text_ref(tx, "unicode", 7).id;
            TAG_LATEX      = decompose_text_ref(tx, "latex", 5).id;
            TAG_OPENMATH   = decompose_text_ref(tx, "openmath", 8).id;
            TAG_MATH_CLASS = decompose_text_ref(tx, "math_class", 10).id;
            lp_text_free(tx);
            __atomic_store_n(&tags_done, 1, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&mc_mu);
}

const char *math_cache_path(void){
    static char path[4096];
    return lp_perfcache_beside_tier0("LAPLACE_MATH_CACHE", ".math", path, sizeof path);
}

void math_cache_reset(void){
    pthread_mutex_lock(&mc_mu);
    MC = NULL;
    memset(MSEC, 0, sizeof MSEC);
    __atomic_store_n(&mc_done, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&mc_mu);
}

const lp_perfcache *math_cache_map(void){
    if (!__atomic_load_n(&mc_done, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&mc_mu);
        if (!mc_done) {
            const char *p = math_cache_path();
            const lp_tier0_record *t0 = mc_t0();
            const lp_perfcache *c = (p && *p) ? lp_perfcache_map(p) : NULL;
            if (c && t0 && (!strcmp(c->module, "math")) && lp_perfcache_bound(c, t0)) {
                int ok = 1;
                for (int i = 0; i < MS_NSECTIONS; i++) {
                    MSEC[i] = lp_perfcache_section(c, MATH_SECTION[i]);
                    if (!MSEC[i]) ok = 0;
                }
                if (ok) MC = c;
            }
            __atomic_store_n(&mc_done, 1, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&mc_mu);
    }
    return MC;
}

const lp_tier0_record *math_cache_find(const lp_id *id, const lp_section **sec_out){
    const lp_perfcache *c = math_cache_map();
    if (!c || !id) return NULL;
    return lp_perfcache_find(c, id, sec_out);
}

static bool pair_lookup(const lp_id *a, const lp_id *tag, lp_id *out){
    const lp_perfcache *c = math_cache_map();
    if (!c || !a || !tag || !out || !MSEC[MS_CROSSWALK]) return false;
    const lp_pair *p = lp_perfcache_pair(c, MSEC[MS_CROSSWALK], a, tag);
    if (!p) return false;
    *out = p->c;
    return true;
}

bool math_cache_latex_to_unicode(const lp_id *latex_id, lp_id *unicode_id_out){
    ensure_tags();
    return pair_lookup(latex_id, &TAG_UNICODE, unicode_id_out);
}

bool math_cache_unicode_to_latex(const lp_id *unicode_id, lp_id *latex_id_out){
    ensure_tags();
    return pair_lookup(unicode_id, &TAG_LATEX, latex_id_out);
}

bool math_cache_openmath_to_notation(const lp_id *openmath_id, lp_id *notation_id_out){
    ensure_tags();
    return pair_lookup(openmath_id, &TAG_LATEX, notation_id_out);
}

bool math_cache_notation_to_openmath(const lp_id *notation_id, lp_id *openmath_id_out){
    ensure_tags();
    return pair_lookup(notation_id, &TAG_OPENMATH, openmath_id_out);
}

bool math_cache_symbol_class(const lp_id *unicode_id, lp_id *class_id_out){
    ensure_tags();
    return pair_lookup(unicode_id, &TAG_MATH_CLASS, class_id_out);
}

/* ---- builder & verifier ---- */
typedef struct {
    RecVec  sec[MS_CROSSWALK]; /* 6 record sections */
    PairVec pairs;
    size_t  files_read;
} MathBuild;

static void math_build_free(MathBuild *b){
    for (int i = 0; i < MS_CROSSWALK; i++) free(b->sec[i].v);
    free(b->pairs.v);
    memset(b, 0, sizeof *b);
}

static int math_build_collect(const char *data_root, MathBuild *b){
    memset(b, 0, sizeof *b);
    const lp_tier0_record *t0 = mc_t0();
    lp_text *tx = t0 ? lp_text_new(t0) : NULL;
    if (!tx) { fputs("math-cache: cannot initialize Native text context\n", stderr); return 1; }

    lp_ref rel_latex_cmd = decompose_text_ref(tx, "latex_command", 13);
    lp_ref rel_notation  = decompose_text_ref(tx, "notation", 8);
    lp_id tag_u = decompose_text_ref(tx, "unicode", 7).id;
    lp_id tag_l = decompose_text_ref(tx, "latex", 5).id;
    lp_id tag_o = decompose_text_ref(tx, "openmath", 8).id;
    lp_id tag_c = decompose_text_ref(tx, "math_class", 10).id;

    /* 1. Dense: constants */
    for (uint32_t i = 0; i < (uint32_t)N_MATH_CONSTANTS; i++) {
        lp_ref r = decompose_text_ref(tx, MATH_CONSTANTS[i], strlen(MATH_CONSTANTS[i]));
        rec_push(&b->sec[MS_CONSTANT], rec_from_ref(r, i));
    }
    /* 2. Dense: Unicode TR #25 MathClass names */
    for (uint32_t i = 0; i < (uint32_t)N_MATH_CLASSES; i++) {
        lp_ref r = decompose_text_ref(tx, MATH_CLASSES[i], strlen(MATH_CLASSES[i]));
        rec_push(&b->sec[MS_MATH_CLASS], rec_from_ref(r, i));
    }

    char path[4096], line[8192];
    char *cols[16];

    /* 3. Unicode-Math/projection/classes.tsv: symbol, codepoint, math_class, math_class_name, ... */
    snprintf(path, sizeof path, "%s/Unicode-Math/projection/classes.tsv", data_root);
    FILE *f = fopen(path, "r");
    if (f) {
        b->files_read++;
        int first = 1;
        while (fgets(line, sizeof line, f)) {
            if (first) { first = 0; continue; }
            size_t nc = split_tsv(line, cols, 8);
            if (nc < 4 || !cols[0][0] || !cols[3][0]) continue;
            lp_ref sym = decompose_text_ref(tx, cols[0], strlen(cols[0]));
            lp_ref cls = decompose_text_ref(tx, cols[3], strlen(cols[3]));
            rec_push(&b->sec[MS_UNICODE_SYM], rec_from_ref(sym, 0));
            pair_push(&b->pairs, sym.id, tag_c, cls.id);
        }
        fclose(f);
    }

    /* 4. Unicode-Math/projection/latex_commands.tsv: symbol, command, tex_class, description */
    snprintf(path, sizeof path, "%s/Unicode-Math/projection/latex_commands.tsv", data_root);
    f = fopen(path, "r");
    if (f) {
        b->files_read++;
        int first = 1;
        while (fgets(line, sizeof line, f)) {
            if (first) { first = 0; continue; }
            size_t nc = split_tsv(line, cols, 8);
            if (nc < 2 || !cols[0][0] || !cols[1][0]) continue;
            lp_ref sym = decompose_text_ref(tx, cols[0], strlen(cols[0]));
            lp_ref cmd = decompose_text_ref(tx, cols[1], strlen(cols[1]));
            lp_ref tri = compose_triple_ref(cmd, rel_latex_cmd, sym);
            rec_push(&b->sec[MS_UNICODE_SYM], rec_from_ref(sym, 0));
            rec_push(&b->sec[MS_LATEX_CMD], rec_from_ref(cmd, 0));
            rec_push(&b->sec[MS_MATH_TRIPLE], rec_from_ref(tri, 0));
            pair_push(&b->pairs, cmd.id, tag_u, sym.id);
            pair_push(&b->pairs, sym.id, tag_l, cmd.id);
        }
        fclose(f);
    }

    /* 4b. Unicode-Math/projection/tex_aliases.tsv: symbol, command */
    snprintf(path, sizeof path, "%s/Unicode-Math/projection/tex_aliases.tsv", data_root);
    f = fopen(path, "r");
    if (f) {
        b->files_read++;
        int first = 1;
        while (fgets(line, sizeof line, f)) {
            if (first) { first = 0; continue; }
            size_t nc = split_tsv(line, cols, 4);
            if (nc < 2 || !cols[0][0] || !cols[1][0]) continue;
            lp_ref sym = decompose_text_ref(tx, cols[0], strlen(cols[0]));
            lp_ref cmd = decompose_text_ref(tx, cols[1], strlen(cols[1]));
            lp_ref tri = compose_triple_ref(cmd, rel_latex_cmd, sym);
            rec_push(&b->sec[MS_UNICODE_SYM], rec_from_ref(sym, 0));
            rec_push(&b->sec[MS_LATEX_CMD], rec_from_ref(cmd, 0));
            rec_push(&b->sec[MS_MATH_TRIPLE], rec_from_ref(tri, 0));
            pair_push(&b->pairs, cmd.id, tag_u, sym.id);
            pair_push(&b->pairs, sym.id, tag_l, cmd.id);
        }
        fclose(f);
    }

    /* 4c. Standard LaTeX short Greek/operator aliases (unicode-math-table uses \mupzeta / \mitzeta;
     * bind classic \alpha..\omega and core operators to their canonical Unicode codepoints). */
    static const struct { const char *cmd; const char *sym; } STD_LATEX[] = {
        { "\\alpha", "\xCE\xB1" }, { "\\beta", "\xCE\xB2" }, { "\\gamma", "\xCE\xB3" }, { "\\delta", "\xCE\xB4" },
        { "\\epsilon", "\xCE\xB5" }, { "\\zeta", "\xCE\xB6" }, { "\\eta", "\xCE\xB7" }, { "\\theta", "\xCE\xB8" },
        { "\\iota", "\xCE\xB9" }, { "\\kappa", "\xCE\xBA" }, { "\\lambda", "\xCE\xBB" }, { "\\mu", "\xCE\xBC" },
        { "\\nu", "\xCE\xBD" }, { "\\xi", "\xCE\xBE" }, { "\\pi", "\xCF\x80" }, { "\\rho", "\xCF\x81" },
        { "\\sigma", "\xCF\x83" }, { "\\tau", "\xCF\x84" }, { "\\upsilon", "\xCF\x85" }, { "\\phi", "\xCF\x86" },
        { "\\chi", "\xCF\x87" }, { "\\psi", "\xCF\x88" }, { "\\omega", "\xCF\x89" },
        { "\\Gamma", "\xCE\x93" }, { "\\Delta", "\xCE\x94" }, { "\\Theta", "\xCE\x98" }, { "\\Lambda", "\xCE\x9B" },
        { "\\Xi", "\xCE\x9E" }, { "\\Pi", "\xCE\xA0" }, { "\\Sigma", "\xCE\xA3" }, { "\\Phi", "\xCE\xA6" },
        { "\\Psi", "\xCE\xA8" }, { "\\Omega", "\xCE\xA9" },
        { "\\infty", "\xE2\x88\x9E" }, { "\\partial", "\xE2\x88\x82" }, { "\\nabla", "\xE2\x88\x87" },
        { "\\sum", "\xE2\x88\x91" }, { "\\prod", "\xE2\x88\x8F" }, { "\\int", "\xE2\x88\xAB" },
        { "\\forall", "\xE2\x88\x80" }, { "\\exists", "\xE2\x88\x83" }, { "\\in", "\xE2\x88\x88" },
        { "\\notin", "\xE2\x88\x89" }, { "\\subset", "\xE2\x8A\x82" }, { "\\subseteq", "\xE2\x8A\x86" },
        { "\\cup", "\xE2\x88\xAA" }, { "\\cap", "\xE2\x88\xA9" }, { "\\emptyset", "\xE2\x88\x85" },
        { "\\leq", "\xE2\x89\xA4" }, { "\\geq", "\xE2\x89\xA5" }, { "\\neq", "\xE2\x89\xA0" },
        { "\\approx", "\xE2\x89\x88" }, { "\\equiv", "\xE2\x89\xA1" }, { "\\pm", "\xC2\xB1" },
        { "\\times", "\xC3\x97" }, { "\\cdot", "\xC2\xB7" }, { "\\sqrt", "\xE2\x88\x9A" },
        { "\\Rightarrow", "\xE2\x87\x92" }, { "\\iff", "\xE2\x87\x94" }
    };
    for (size_t i = 0; i < sizeof(STD_LATEX) / sizeof(STD_LATEX[0]); i++) {
        lp_ref cmd = decompose_text_ref(tx, STD_LATEX[i].cmd, strlen(STD_LATEX[i].cmd));
        lp_ref sym = decompose_text_ref(tx, STD_LATEX[i].sym, strlen(STD_LATEX[i].sym));
        lp_ref tri = compose_triple_ref(cmd, rel_latex_cmd, sym);
        rec_push(&b->sec[MS_UNICODE_SYM], rec_from_ref(sym, 0));
        rec_push(&b->sec[MS_LATEX_CMD], rec_from_ref(cmd, 0));
        rec_push(&b->sec[MS_MATH_TRIPLE], rec_from_ref(tri, 0));
        pair_push(&b->pairs, cmd.id, tag_u, sym.id);
    }

    /* 5. OpenMath/projection/symbols.tsv: id, dictionary, symbol, role, description, ... */
    snprintf(path, sizeof path, "%s/OpenMath/projection/symbols.tsv", data_root);
    f = fopen(path, "r");
    if (f) {
        b->files_read++;
        int first = 1;
        while (fgets(line, sizeof line, f)) {
            if (first) { first = 0; continue; }
            size_t nc = split_tsv(line, cols, 8);
            if (nc < 3 || !cols[0][0]) continue;
            lp_ref uri = decompose_text_ref(tx, cols[0], strlen(cols[0]));
            rec_push(&b->sec[MS_OPENMATH_SYM], rec_from_ref(uri, 0));
            if (cols[1][0] && cols[2][0]) {
                char short_id[256];
                int sl = snprintf(short_id, sizeof short_id, "%s#%s", cols[1], cols[2]);
                if (sl > 0 && (size_t)sl < sizeof short_id) {
                    lp_ref sh = decompose_text_ref(tx, short_id, (size_t)sl);
                    rec_push(&b->sec[MS_OPENMATH_SYM], rec_from_ref(sh, 0));
                    pair_push(&b->pairs, sh.id, tag_o, uri.id);
                }
            }
        }
        fclose(f);
    }

    /* 6. LaTeX-Math/notation.tsv: id, notation */
    snprintf(path, sizeof path, "%s/LaTeX-Math/notation.tsv", data_root);
    f = fopen(path, "r");
    if (f) {
        b->files_read++;
        int first = 1;
        while (fgets(line, sizeof line, f)) {
            if (first) { first = 0; continue; }
            size_t nc = split_tsv(line, cols, 4);
            if (nc < 2 || !cols[0][0] || !cols[1][0]) continue;
            lp_ref om  = decompose_text_ref(tx, cols[0], strlen(cols[0]));
            lp_ref not = decompose_text_ref(tx, cols[1], strlen(cols[1]));
            lp_ref tri = compose_triple_ref(om, rel_notation, not);
            rec_push(&b->sec[MS_OPENMATH_SYM], rec_from_ref(om, 0));
            rec_push(&b->sec[MS_LATEX_CMD], rec_from_ref(not, 0));
            rec_push(&b->sec[MS_MATH_TRIPLE], rec_from_ref(tri, 0));
            pair_push(&b->pairs, om.id, tag_l, not.id);
            pair_push(&b->pairs, not.id, tag_o, om.id);
        }
        fclose(f);
    }

    for (int i = MS_UNICODE_SYM; i <= MS_MATH_TRIPLE; i++) finalize_sparse(&b->sec[i]);
    finalize_pairs(&b->pairs);
    lp_text_free(tx);
    return 0;
}

static void print_hex32(const uint8_t h[32], char out[65]){
    lp_hex(h, 32, out);
}

int cmd_math_cache(int argc, char **argv){
    const char *out_path = NULL;
    const char *data_dir = NULL;
    const char *lookup_tok = NULL;
    int want_fp = 0, want_verify = 0;

    for (int i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-o") || !strcmp(argv[i], "--output")) && i + 1 < argc) {
            out_path = argv[++i];
        } else if (!strcmp(argv[i], "--data") && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (!strcmp(argv[i], "--lookup") && i + 1 < argc) {
            lookup_tok = argv[++i];
        } else if (!strcmp(argv[i], "--fingerprint")) {
            want_fp = 1;
        } else if (!strcmp(argv[i], "--verify")) {
            want_verify = 1;
        } else if (!strcmp(argv[i], "-o") || !strcmp(argv[i], "--output") ||
                   !strcmp(argv[i], "--data") || !strcmp(argv[i], "--lookup")) {
            fprintf(stderr, "math-cache: missing argument for %s\n", argv[i]);
            return 2;
        } else {
            fprintf(stderr, "math-cache: unknown argument '%s'\n", argv[i]);
            return 2;
        }
    }

    const lp_tier0_record *t0 = mc_t0();
    if (!t0) { fputs("math-cache: tier0.bin unavailable\n", stderr); return 1; }
    const char *path = (out_path && *out_path) ? out_path : math_cache_path();
    const char *droot = (data_dir && *data_dir) ? data_dir : os_config()->data;

    if (want_fp) {
        const lp_perfcache *c = lp_perfcache_map(path);
        if (!c || strcmp(c->module, "math") != 0) {
            fprintf(stderr, "math-cache: cannot map %s\n", path);
            return 1;
        }
        uint8_t fp[32]; char hex[65];
        lp_perfcache_fingerprint(c, fp);
        print_hex32(fp, hex);
        printf("%s\n", hex);
        if (!lp_perfcache_bound(c, t0)) {
            fputs("math-cache: stale against current tier0.bin\n", stderr);
            return 1;
        }
        return 0;
    }

    if (lookup_tok) {
        const lp_perfcache *c = lp_perfcache_map(path);
        if (!c || strcmp(c->module, "math") != 0 || !lp_perfcache_bound(c, t0)) {
            fprintf(stderr, "math-cache: cannot map valid bound cache at %s\n", path);
            return 1;
        }
        lp_text *tx = lp_text_new(t0);
        lp_ref r = decompose_text_ref(tx, lookup_tok, strlen(lookup_tok));
        const lp_section *sec = NULL;
        const lp_tier0_record *rec = lp_perfcache_find(c, &r.id, &sec);
        char id_hex[33]; lp_id_hex(&r.id, id_hex);
        double xy[4]; lp_coord_xyzm(&r.c, xy);
        printf("token=%s id=%s tier=%u hilbert=%lld coord=(%.6f,%.6f,%.6f,%.6f) hit=%s section=%s\n",
               lookup_tok, id_hex, (unsigned)r.tier, (long long)lp_hilbert4(&r.c),
               xy[0], xy[1], xy[2], xy[3], rec ? "true" : "false", sec ? sec->name : "-");
        const lp_section *xsec = lp_perfcache_section(c, "crosswalk");
        if (xsec) {
            const char *tags[4] = { "unicode", "latex", "openmath", "math_class" };
            for (int t = 0; t < 4; t++) {
                lp_id tid = decompose_text_ref(tx, tags[t], strlen(tags[t])).id;
                const lp_pair *pr = lp_perfcache_pair(c, xsec, &r.id, &tid);
                if (pr) {
                    char th[33]; lp_id_hex(&pr->c, th);
                    printf("  crosswalk[%s] -> %s\n", tags[t], th);
                }
            }
        }
        lp_text_free(tx);
        return rec ? 0 : 1;
    }

    if (!droot || !*droot) {
        fputs("math-cache: LAPLACE_DATA or --data DIR is required\n", stderr);
        return 2;
    }

    MathBuild b;
    if (math_build_collect(droot, &b) != 0) return 1;

    if (want_verify) {
        const lp_perfcache *c = lp_perfcache_map(path);
        if (!c || strcmp(c->module, "math") != 0 || !lp_perfcache_bound(c, t0)) {
            fprintf(stderr, "math-cache: verify failed: cannot map bound cache at %s\n", path);
            math_build_free(&b);
            return 1;
        }
        size_t total_rec = 0;
        for (int i = 0; i < MS_CROSSWALK; i++) total_rec += b.sec[i].n;
        if (c->nrec != total_rec || c->npairs != b.pairs.n) {
            fprintf(stderr, "math-cache: verify mismatch: file has %zu records / %zu pairs, expected %zu / %zu\n",
                    c->nrec, c->npairs, total_rec, b.pairs.n);
            math_build_free(&b);
            return 1;
        }
        size_t off = 0;
        for (int i = 0; i < MS_CROSSWALK; i++) {
            const lp_section *s = lp_perfcache_section(c, MATH_SECTION[i]);
            if (!s || s->count != b.sec[i].n) {
                fprintf(stderr, "math-cache: verify section '%s' count mismatch\n", MATH_SECTION[i]);
                math_build_free(&b);
                return 1;
            }
            if (b.sec[i].n > 0 && memcmp(c->rec + off, b.sec[i].v, b.sec[i].n * sizeof(lp_tier0_record)) != 0) {
                fprintf(stderr, "math-cache: verify section '%s' record content mismatch\n", MATH_SECTION[i]);
                math_build_free(&b);
                return 1;
            }
            off += b.sec[i].n;
        }
        if (b.pairs.n > 0 && memcmp(c->pair, b.pairs.v, b.pairs.n * sizeof(lp_pair)) != 0) {
            fprintf(stderr, "math-cache: verify crosswalk pairs mismatch\n");
            math_build_free(&b);
            return 1;
        }
        uint8_t fp[32]; char hex[65];
        lp_perfcache_fingerprint(c, fp);
        print_hex32(fp, hex);
        printf("math-cache verified: %s (%zu records, %zu crosswalk pairs, %zu sources, fp=%s)\n",
               path, c->nrec, c->npairs, b.files_read, hex);
        math_build_free(&b);
        return 0;
    }

    size_t total_rec = 0;
    for (int i = 0; i < MS_CROSSWALK; i++) total_rec += b.sec[i].n;
    lp_tier0_record *all = total_rec ? malloc(total_rec * sizeof *all) : NULL;
    if (total_rec && !all) { math_build_free(&b); return 1; }

    lp_section sections[MS_NSECTIONS];
    memset(sections, 0, sizeof sections);
    size_t off = 0;
    for (int i = 0; i < MS_CROSSWALK; i++) {
        snprintf(sections[i].name, sizeof sections[i].name, "%s", MATH_SECTION[i]);
        sections[i].kind = (i <= MS_MATH_CLASS) ? LP_PERFCACHE_DENSE : LP_PERFCACHE_SPARSE;
        sections[i].count = (uint32_t)b.sec[i].n;
        if (b.sec[i].n > 0) {
            memcpy(all + off, b.sec[i].v, b.sec[i].n * sizeof(lp_tier0_record));
            off += b.sec[i].n;
        }
    }
    snprintf(sections[MS_CROSSWALK].name, sizeof sections[MS_CROSSWALK].name, "%s", MATH_SECTION[MS_CROSSWALK]);
    sections[MS_CROSSWALK].kind = LP_PERFCACHE_PAIRS;
    sections[MS_CROSSWALK].count = (uint32_t)b.pairs.n;

    uint8_t t0_fp[32], fp[32];
    lp_tier0_fingerprint(t0, t0_fp);
    bool ok = lp_perfcache_write(path, "math", t0_fp, sections, MS_NSECTIONS,
                                 all, total_rec, b.pairs.v, b.pairs.n, fp);
    free(all);
    if (!ok) {
        fprintf(stderr, "math-cache: failed to write %s (errno=%d)\n", path, errno);
        math_build_free(&b);
        return 1;
    }
    math_cache_reset();
    char hex[65]; print_hex32(fp, hex);
    printf("math-cache written: %s (%zu records: %zu constants, %zu classes, %zu unicode, %zu latex, %zu openmath, %zu triples; %zu crosswalk pairs; %zu sources; fp=%s)\n",
           path, total_rec,
           b.sec[MS_CONSTANT].n, b.sec[MS_MATH_CLASS].n, b.sec[MS_UNICODE_SYM].n,
           b.sec[MS_LATEX_CMD].n, b.sec[MS_OPENMATH_SYM].n, b.sec[MS_MATH_TRIPLE].n,
           b.pairs.n, b.files_read, hex);
    math_build_free(&b);
    return 0;
}
