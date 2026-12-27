/* A named JSON array is packaging. Keep offsets in the decoded input and
 * give the grammar only complete, unmodified object ranges. The scanner
 * locates boundaries, never decodes fields or assigns semantic roles. */
#include "structure_internal.h"
#include <laplace/json.h>
#include <stdlib.h>
#include <string.h>

enum ArrayState { ENVELOPE, FIRST_ITEM, NEXT_ITEM, IN_ITEM, SEPARATOR, AFTER_ARRAY };
struct SArrayStream {
    enum ArrayState phase;
    uint32_t depth, at, start;
    int quoted, escape;
    TSPoint point, begin;
    lp_buf header;
    lp_vec(TSRange) ranges;
};

void s_array_close(SArrayStream *s){
    if (!s) return;
    lp_buf_free(&s->header);
    lp_vec_free(&s->ranges);
    free(s);
}

/* Parse the envelope independently of the array volume. The prefix must
 * already form an object ending in the requested member when closed here. */
static int array_start(SArrayStream *s, const uint8_t *bytes, size_t n, const char *name){
    s->header.n = 0;
    lp_buf_put(&s->header,bytes,n);
    lp_buf_put(&s->header,"]}",2);
    lp_json *j = lp_json_parse((const char *)s->header.b,s->header.n);
    s->header.n -= 2;
    if (!j) return -1;
    uint32_t count = lp_json_count(j,LP_JSON_ROOT);
    int match = count && !strcmp(name,lp_json_key(j,LP_JSON_ROOT,count-1));
    lp_json_free(j);
    return match;
}
static int array_end(SArrayStream *s, const uint8_t *tail, size_t n, const char *name){
    lp_buf_put(&s->header,tail,n);
    lp_json *j = lp_json_parse((const char *)s->header.b,s->header.n);
    if (!j) return 0;
    uint32_t found = 0;
    for (uint32_t i=0; i<lp_json_count(j,LP_JSON_ROOT); ++i)
        if (!strcmp(name,lp_json_key(j,LP_JSON_ROOT,i))) ++found;
    lp_json_free(j);
    return found == 1;
}

int s_array_window(SArrayStream **state, SRecords *records, const Layout *layout,
                   const uint8_t *source, size_t length, int final, size_t *consumed){
    if (!*state) *state = calloc(1,sizeof **state);
    SArrayStream *s = *state;
    if (!s || length > UINT32_MAX) return -1;
    const char *name = layout->g.array_member;
    *consumed = 0;
    while (s->at < length && s->phase != AFTER_ARRAY) {
        TSPoint before = s->point;
        uint32_t offset = s->at++;
        uint8_t c = source[offset];
        if (c == '\n') { s->point.row++; s->point.column = 0; }
        else s->point.column++;
        if (s->quoted) {
            if (s->escape) s->escape = 0;
            else if (c == '\\') s->escape = 1;
            else if (c == '"') s->quoted = 0;
            continue;
        }
        if (s->phase == ENVELOPE || s->phase == IN_ITEM) {
            if (c == '"') { s->quoted = 1; continue; }
            if (s->phase == ENVELOPE && s->depth == 1 && c == '[') {
                int match = array_start(s,source,s->at,name);
                if (match < 0) return -1;
                if (match) { s->phase = FIRST_ITEM; s->depth = 0; continue; }
            }
            if (c == '[' || c == '{') s->depth++;
            if (c == ']' || c == '}') {
                if (!s->depth) return -1;
                if (--s->depth || s->phase == ENVELOPE) continue;
                if (c != '}') return -1;
                TSRange r = {.start_byte=s->start,.end_byte=s->at,.start_point=s->begin,.end_point=s->point};
                lp_push(&s->ranges,r);
                s->phase = SEPARATOR;
            }
            continue;
        }
        if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
        if (c == ']' && s->phase != NEXT_ITEM) { s->phase = AFTER_ARRAY; s->start = offset; }
        else if (c == ',' && s->phase == SEPARATOR) s->phase = NEXT_ITEM;
        else if (c == '{' && s->phase != SEPARATOR) {
            s->start = offset; s->begin = before; s->depth = 1; s->phase = IN_ITEM;
        } else return -1;
    }
    if (final) {
        if (s->phase != AFTER_ARRAY || !array_end(s,source+s->start,length-s->start,name)) return -1;
        *consumed = length;
    } else if (s->ranges.n) *consumed = s->ranges.v[s->ranges.n-1].end_byte;
    else return 0;
    if (!s_records_ranges(records,layout,source,*consumed,s->ranges.v,(uint32_t)s->ranges.n)) return -1;
    if (!final) {
        TSPoint end = s->ranges.v[s->ranges.n-1].end_point;
        s->at -= (uint32_t)*consumed;
        if (s->point.row == end.row) s->point.column -= end.column;
        s->point.row -= end.row;
        if (s->phase == IN_ITEM || s->phase == AFTER_ARRAY) {
            s->start -= (uint32_t)*consumed;
            if (s->phase == IN_ITEM) {
                if (s->begin.row == end.row) s->begin.column -= end.column;
                s->begin.row -= end.row;
            }
        }
    }
    s->ranges.n = 0;
    return 1;
}
