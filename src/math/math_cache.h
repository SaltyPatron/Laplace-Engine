#ifndef LAPLACE_MATH_CACHE_H
#define LAPLACE_MATH_CACHE_H

#include "laplace/laplace.h"
#include "laplace/perfcache.h"
#include <stdbool.h>
#include <stddef.h>

/* Canonical path of tier0.math ($LAPLACE_MATH_CACHE, else tier0.bin with .math). */
const char *math_cache_path(void);

/* Memory-map tier0.math once per process (NULL if missing, invalid, or stale vs current tier0). */
const lp_perfcache *math_cache_map(void);

/* Reset the cached handle (e.g. after regenerating tier0.math in-process). */
void math_cache_reset(void);

/* O(1) expected ID lookup in tier0.math (0 DB trips). */
const lp_tier0_record *math_cache_find(const lp_id *id, const lp_section **sec_out);

/* Bind the load database so prune() skips already-admitted math perfcache records. */
void math_cache_database(const char *conninfo, uint8_t *(*recorded_fn)(const char *, const lp_id *, uint64_t));
int math_cache_admitted(const lp_id *id);

/* O(log n) deterministic crosswalk lookups (0 DB trips). */
bool math_cache_latex_to_unicode(const lp_id *latex_id, lp_id *unicode_id_out);
bool math_cache_unicode_to_latex(const lp_id *unicode_id, lp_id *latex_id_out);
bool math_cache_openmath_to_notation(const lp_id *openmath_id, lp_id *notation_id_out);
bool math_cache_notation_to_openmath(const lp_id *notation_id, lp_id *openmath_id_out);
bool math_cache_symbol_class(const lp_id *unicode_id, lp_id *class_id_out);

/* CLI command: laplace math-cache [-o FILE] [--data DIR] [--fingerprint] [--verify] [--lookup TOKEN] */
int cmd_math_cache(int argc, char **argv);

#endif
