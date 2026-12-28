#ifndef LAPLACE_CONTRAST_H
#define LAPLACE_CONTRAST_H

#include "laplace/laplace.h"

/* Paths can be from any modality. Lengths count occurrences, never distinct IDs.
 * The caller supplies observations of the same outcome under the same conditions.
 * Missing evidence is not a loss. Repeated states never increase coverage. */
enum { LP_ABSENT = 0, LP_NEGATIVE = 1, LP_POSITIVE = 2, LP_CONFLICT = 3, LP_SCORED = 4 };
typedef struct {
    const lp_id *path;
    size_t n;
    unsigned evidence;
} LpObservation;
typedef struct {
    size_t first, end, value; /* half-open occurrence span, local value index */
} LpVariant;
typedef struct {
    size_t positive,negative,conflict,scored;
} LpLevelSupport;
typedef struct {
    LpVariant *rows;
    LpLevelSupport *support;
    size_t levels;
    size_t alternative;  /* another successful level, or SIZE_MAX */
    size_t control;      /* same as the selected success except this factor */
    bool sufficient;
} LpFactor;
typedef struct {
    LpFactor *factors;
    size_t n, combinations, observed, success, conflicts, scored, wins;
    size_t required;
    size_t *missing; /* one unobserved setting, indexed by factor, never evidence */
    bool overflow, complete, jointly_sufficient;
} LpContrast;
/* Conserved occurrence ordinals. SIZE_MAX marks an unmatched source
 * occurrence. The terminal slot maps to the length of the target. */
size_t *lp_contrast_align(const LpObservation *source,const LpObservation *target);
LpContrast lp_contrast(const LpObservation *observations, size_t n);
/* Emit a proposed path as ordered source spans. It has no outcome until
 * an independent observation arrives. The observations must match result. */
typedef void (*LpContrastSpan)(void *ctx, size_t row, size_t first, size_t end);
bool lp_contrast_propose(const LpContrast *result, const LpObservation *observations,
                         size_t n, LpContrastSpan emit, void *ctx);
/* One inclusion-minimal conjunction per observed setting. A non-null
 * control at j witnesses why that condition could not be eliminated. */
bool lp_contrast_reason(const LpContrast *r, const LpObservation *o, size_t n,
                        size_t row, size_t *controls);
void lp_contrast_free(LpContrast *result);

#endif
