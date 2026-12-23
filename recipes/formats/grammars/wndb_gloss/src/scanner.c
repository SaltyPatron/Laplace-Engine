/* External scanner for wndb_gloss: separates WordNet 3.0 gloss definitions
 * from trailing semicolon-/colon-delimited quoted examples and attributions
 * in a single linear pass with zero backtracking allocations. */
#include "tree_sitter/parser.h"
#include <stdbool.h>
#include <stdint.h>

enum Token {
    DEFINITION,
    EXAMPLE_SEP,
    EXAMPLE,
    ATTRIBUTION,
    TAIL
};

static inline bool is_ws(int32_t c){ return c == ' ' || c == '\t'; }
static inline bool is_end(int32_t c){ return c == 0 || c == '\r' || c == '\n'; }

void *tree_sitter_wndb_gloss_external_scanner_create(void){ return NULL; }
void tree_sitter_wndb_gloss_external_scanner_destroy(void *p){ (void)p; }
unsigned tree_sitter_wndb_gloss_external_scanner_serialize(void *p, char *b){ (void)p; (void)b; return 0; }
void tree_sitter_wndb_gloss_external_scanner_deserialize(void *p, const char *b, unsigned n){ (void)p; (void)b; (void)n; }

static bool is_example_after_delim(TSLexer *l, bool *consumed_non_ws){
    /* Lookahead starting right after ';' or ':'. Returns true when optional
     * spaces, an opening '"', body, closing '"', and a valid post-quote
     * boundary (EOF/EOL/;/:/-) follow. Advances lexer past inspected bytes;
     * callers rely on mark_end() for rewinding on confirmed boundaries. */
    *consumed_non_ws = false;
    while (is_ws(l->lookahead)) l->advance(l, false);
    if (l->lookahead != '"') return false;
    l->advance(l, false);
    *consumed_non_ws = true;
    while (!is_end(l->lookahead) && l->lookahead != '"') l->advance(l, false);
    if (l->lookahead != '"') return false;
    l->advance(l, false);
    while (is_ws(l->lookahead)) l->advance(l, false);
    int32_t c = l->lookahead;
    return is_end(c) || c == ';' || c == ':' || c == '-';
}

bool tree_sitter_wndb_gloss_external_scanner_scan(void *payload, TSLexer *l, const bool *valid){
    (void)payload;

    if (valid[EXAMPLE]) {
        bool any = false;
        while (!is_end(l->lookahead) && l->lookahead != '"') {
            l->advance(l, false);
            any = true;
        }
        if (any && l->lookahead == '"') {
            l->mark_end(l);
            l->result_symbol = EXAMPLE;
            return true;
        }
        return false;
    }

    if (valid[ATTRIBUTION]) {
        /* Only match an attribution directly following a closing quote:
         * optional spaces then '-' (e.g. "- Henry Miller", "--Thomas Paine").
         * When no '-' follows (e.g. next '; "..."' example), fall through to EXAMPLE_SEP/TAIL. */
        bool saw_non_ws = false;
        while (is_ws(l->lookahead)) l->advance(l, true);
        if (l->lookahead == '-') {
            l->mark_end(l);
            while (!is_end(l->lookahead) && l->lookahead != ';' && l->lookahead != ':') {
                int32_t c = l->lookahead;
                l->advance(l, false);
                if (!is_ws(c)) {
                    l->mark_end(l);
                    saw_non_ws = true;
                }
            }
            if (saw_non_ws) {
                l->result_symbol = ATTRIBUTION;
                return true;
            }
        }
    }

    if (valid[DEFINITION]) {
        while (is_ws(l->lookahead)) l->advance(l, true);
        if (is_end(l->lookahead) || l->lookahead == '"') return false;
        bool any = false;
        l->mark_end(l);
        while (!is_end(l->lookahead)) {
            int32_t c = l->lookahead;
            if (c == ';' || c == ':') {
                /* Tentative boundary: mark_end stays BEFORE this delimiter while
                 * we check if a quoted example follows. */
                l->advance(l, false);
                bool saw_quote = false;
                if (is_example_after_delim(l, &saw_quote)) {
                    if (!any) return false;
                    l->result_symbol = DEFINITION;
                    return true;
                }
                /* Not an example boundary: if EOF follows a trailing delimiter+ws,
                 * keep mark_end before the trailing delimiter; otherwise continue
                 * scanning the rest of the definition. */
                if (!is_end(l->lookahead) || saw_quote) {
                    any = true;
                    if (saw_quote) l->mark_end(l);
                }
                continue;
            }
            l->advance(l, false);
            if (!is_ws(c)) {
                any = true;
                l->mark_end(l);
            }
        }
        if (any) {
            l->result_symbol = DEFINITION;
            return true;
        }
        return false;
    }

    if (valid[EXAMPLE_SEP]) {
        bool saw_delim = false;
        while (is_ws(l->lookahead) || l->lookahead == ';' || l->lookahead == ':') {
            if (l->lookahead == ';' || l->lookahead == ':') saw_delim = true;
            l->advance(l, false);
        }
        if (l->lookahead == '"') {
            l->mark_end(l);
            /* Verify a matching closing quote exists so stray quotes fall to TAIL. */
            l->advance(l, false);
            while (!is_end(l->lookahead) && l->lookahead != '"') l->advance(l, false);
            if (l->lookahead == '"') {
                (void)saw_delim;
                l->result_symbol = EXAMPLE_SEP;
                return true;
            }
        }
        /* Not a valid example clause: fall through to TAIL if valid. */
        if (valid[TAIL]) {
            while (!is_end(l->lookahead)) l->advance(l, false);
            l->mark_end(l);
            l->result_symbol = TAIL;
            return true;
        }
        return false;
    }

    if (valid[TAIL] && !is_end(l->lookahead)) {
        while (!is_end(l->lookahead)) l->advance(l, false);
        l->mark_end(l);
        l->result_symbol = TAIL;
        return true;
    }

    return false;
}
