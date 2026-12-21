#pragma once
#include "engine.h"

typedef struct SourceErratum SourceErratum;
int source_add_erratum(Source *, char *spec);
void source_free_errata(Source *);
const SourceErratum *source_erratum(const File *);
uint8_t *source_correct_input(const SourceErratum *, File *, size_t *length);
