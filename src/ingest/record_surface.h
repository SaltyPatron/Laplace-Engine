#ifndef LAPLACE_RECORD_SURFACE_H
#define LAPLACE_RECORD_SURFACE_H

/* Compiled indexed-sequence composition over prepared semantic operands.
 * Packaging grammars and corpus policies remain outside this module. */
#include "record_worker.h"

void record_surface_annotations(RecordWorker *, const SemanticRecord *, int32_t);
void record_prepare_field_axes(RecordWorker *, const SemanticRecord *);
int record_fields_aligned(const RecordWorker *, const SemanticRecord *, int32_t, const FieldAlignment *);
int record_surface_text(RecordWorker *, const SemanticRecord *, int32_t, Ref *);
uint32_t record_surface_parts(RecordWorker *, const SemanticRecord *, int32_t, Ref *, uint32_t);
int record_surface_position(RecordWorker *, const SemanticRecord *, int32_t, int, Ref *, int);

#endif
