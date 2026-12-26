/* PDFium owns the PDF grammar, font maps and reading order. Its Unicode
 * text layer is a projection. Always verify the original byte trajectory
 * independently, including fonts, images and other non-text content. */
#include "codecs.h"
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
#include <unicode/utf8.h>

/* Same lifetime as the loaded Tree-sitter languages. PDFium requires
 * process-wide serialization. Other readers do not take this lock. */
static pthread_mutex_t pdf_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    void (*InitLibrary)(void);
    void *(*LoadMemDocument64)(const void *, size_t, const char *);
    int (*GetPageCount)(void *);
    void *(*LoadPage)(void *, int);
    void *(*Text_LoadPage)(void *);
    int (*Text_CountChars)(void *);
    unsigned (*Text_GetUnicode)(void *, int);
    int (*Text_IsHyphen)(void *, int);
    int (*Text_HasUnicodeMapError)(void *, int);
    void (*Text_ClosePage)(void *);
    void (*ClosePage)(void *);
    void (*CloseDocument)(void *);
} api;

static int pdf_init(void){
    if (api.InitLibrary) return 0;
    char path[4096];
    const char *lib = getenv("LAPLACE_PDFIUM");
    if (!lib || !*lib) {
        int size = snprintf(path, sizeof path, "%s/pdfium" OS_DLL_SUFFIX, laplace_grammars());
        if (size < 0 || (size_t)size >= sizeof path) { fputs("PDFium path too long\n", stderr); return -1; }
        lib = path;
    }
    void *handle = os_dl_open(lib);
    if (!handle) {
        fprintf(stderr, "Cannot load PDFium at %s (%s). Set LAPLACE_PDFIUM to the PDFium library.\n",
                lib, os_dl_error());
        return -1;
    }
#define PDF_FUNCTION(name, symbol) do { \
    api.name = (__typeof__(api.name))os_dl_sym(handle, "FPDF" symbol); \
    if (!api.name) { fprintf(stderr, "%s: missing FPDF%s\n", lib, symbol); return -1; } \
} while (0)
    PDF_FUNCTION(InitLibrary, "_InitLibrary");
    PDF_FUNCTION(LoadMemDocument64, "_LoadMemDocument64");
    PDF_FUNCTION(GetPageCount, "_GetPageCount");
    PDF_FUNCTION(LoadPage, "_LoadPage");
    PDF_FUNCTION(Text_LoadPage, "Text_LoadPage");
    PDF_FUNCTION(Text_CountChars, "Text_CountChars");
    PDF_FUNCTION(Text_GetUnicode, "Text_GetUnicode");
    PDF_FUNCTION(Text_IsHyphen, "Text_IsHyphen");
    PDF_FUNCTION(Text_HasUnicodeMapError, "Text_HasUnicodeMapError");
    PDF_FUNCTION(Text_ClosePage, "Text_ClosePage");
    PDF_FUNCTION(ClosePage, "_ClosePage");
    PDF_FUNCTION(CloseDocument, "_CloseDocument");
#undef PDF_FUNCTION
    api.InitLibrary();
    return 0;
}

static int read_page(void *doc, int index, const char *path, size_t *issues, Ref *out_ref){
    void *page = api.LoadPage(doc, index);
    void *text = page ? api.Text_LoadPage(page) : NULL;
    int count = text ? api.Text_CountChars(text) : -1;
    if (count < 0) {
        if (text) api.Text_ClosePage(text);
        if (page) api.ClosePage(page);
        fprintf(stderr, "%s page %d: PDFium could not read text\n", path, index + 1);
        return -1;
    }
    if (count == 0) {
        if (text) api.Text_ClosePage(text);
        if (page) api.ClosePage(page);
        ++*issues;
        fprintf(stderr, "%s page %d: no text layer (scanned/image-only page preserved in byte packaging)\n", path, index + 1);
        char marker[64];
        int ml = snprintf(marker, sizeof marker, "pdf_page_no_text_layer:%d", index + 1);
        *out_ref = text_ref(CTX[omp_get_thread_num()], (const uint8_t *)marker, (size_t)(ml > 0 ? ml : 0));
        return 0;
    }
    uint8_t *bytes = malloc((size_t)count * U8_MAX_LENGTH);
    if (!bytes) {
        api.Text_ClosePage(text);
        api.ClosePage(page);
        perror("PDF text");
        return -1;
    }
    size_t len = 0;
    for (int i = 0; i < count; ++i) {
        unsigned cp = api.Text_GetUnicode(text, i);
        /* PDFium exposes discretionary line breaks as STX per glyph
         * (or U+FFFE via its UTF-16 range API). Preserve the soft hyphen
         * in the text product only when the character is flagged. */
        if (cp == 2 && api.Text_IsHyphen(text, i) == 1) cp = 0x00ad;
        int error = api.Text_HasUnicodeMapError(text, i);
        if (error < 0) {
            free(bytes);
            api.Text_ClosePage(text);
            api.ClosePage(page);
            fprintf(stderr, "%s page %d: PDFium character query failed\n", path, index + 1);
            return -1;
        }
        /* A missing ToUnicode map can still have a usable fallback.
         * Keep the library's reading and expose the exact uncertainty. */
        int invalid = !cp || cp > 0x10ffffu || U_IS_SURROGATE(cp);
        if (error || invalid) {
            ++*issues;
            fprintf(stderr, "%s page %d character %d: PDFium font map fallback U+%04X%s\n",
                    path, index + 1, i + 1, cp, invalid ? " invalid, rendered U+FFFD" : "");
        }
        if (invalid) cp = 0xfffd;
        U8_APPEND_UNSAFE(bytes, len, cp);
    }
    api.Text_ClosePage(text);
    api.ClosePage(page);
    Ref result = text_ref(CTX[omp_get_thread_num()], bytes, len);
    if (!file_matches_bytes(&result.id, bytes, len)) {
        free(bytes);
        fprintf(stderr, "%s page %d: text did not recompose\n", path, index + 1);
        return -1;
    }
    free(bytes);
    *out_ref = result;
    return 0;
}

static lp_ref pdf_compose(void *unused, const lp_ref *children, uint32_t count, uint8_t tier){
    (void)unused;
    return compose(children, count, tier);
}

static void pdf_read(const Recipe *r, File *f, const uint8_t *src, size_t n){
    (void)r;
    pthread_mutex_lock(&pdf_lock);
    if (pdf_init() != 0) {
        pthread_mutex_unlock(&pdf_lock);
        f->invalid = 1;
        return;
    }
    void *doc = api.LoadMemDocument64(src, n, NULL);
    int count = doc ? api.GetPageCount(doc) : 0;
    if (count <= 0) {
        if (doc) api.CloseDocument(doc);
        pthread_mutex_unlock(&pdf_lock);
        fprintf(stderr, "%s: unreadable or empty PDF\n", f->path);
        f->invalid = 1;
        return;
    }
    Ref *pages = malloc((size_t)count * sizeof *pages);
    if (!pages) {
        api.CloseDocument(doc);
        pthread_mutex_unlock(&pdf_lock);
        perror("PDF pages");
        f->invalid = 1;
        return;
    }
    size_t issues = 0;
    int rc = 0;
    for (int i = 0; i < count; ++i) {
        if (read_page(doc, i, f->path, &issues, &pages[i]) != 0) { rc = -1; break; }
    }
    api.CloseDocument(doc);
    pthread_mutex_unlock(&pdf_lock);
    if (rc != 0) {
        free(pages);
        f->invalid = 1;
        return;
    }
    f->trunk = lp_codec_blocks(pages, (size_t)count);
    free(pages);

    /* The byte length distinguishes a terminal decimal scalar from a
     * list, even where a final singleton has collapsed. */
    char size[32];
    int digits = snprintf(size, sizeof size, "%zu", n);
    /* Scalar compositions must be present even after the previous
     * ingest batch has released its local table. */
    lp_scalars *sc = lp_scalars_of(T0, pdf_compose, NULL);
    Ref parts[] = {
        string_ref((const uint8_t *)PDF_MEDIA_TYPE, sizeof PDF_MEDIA_TYPE - 1),
        string_ref((const uint8_t *)size, (size_t)digits),
        lp_codec_bytes(sc, src, n)
    };
    lp_scalars_free(sc);
    f->packaging = compose(parts, 3, ref_above(parts, 3));
    LpCodecReader reader;
    lp_codec_reader_init(&reader, T0, NULL);
    uint8_t *restored = malloc(n);
    if (!restored || !lp_codec_unpack_bytes(&reader, &parts[2].id, n, restored) || memcmp(src, restored, n)) {
        fprintf(stderr, "%s: PDF packaging did not recompose\n", f->path);
        free(restored);
        lp_codec_reader_close(&reader);
        f->invalid = 1;
        return;
    }
    free(restored);
    lp_codec_reader_close(&reader);
    f->has_packaging = 1;
    fprintf(stderr, "%s: %d PDF text pages, %zu font map warnings, %zu original bytes verified\n",
            f->path, count, issues, n);
}

static int pdf_says(Recipe *r, const char *path, char *tok){
    (void)r; (void)path; (void)tok;
    return 0;
}
static int pdf_done(Recipe *r, const char *path){
    if (r->decoder || r->input_frame.width) {
        fprintf(stderr, "%s: PDFium requires the complete binary input\n", path);
        return 0;
    }
    r->curated = 1;
    return 1;
}

const NativeGrammar pdf_grammar = {"pdfium", pdf_says, pdf_done, pdf_read, NULL, NULL, NULL};
