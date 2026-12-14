#ifndef LAPLACE_ZIP_INPUT_H
#define LAPLACE_ZIP_INPUT_H

#include "engine.h"

/* The local path remains a separate operand. A user-supplied filename is
 * never reinterpreted as an archive address by a delimiter in its spelling. */
typedef struct ZipMember {
    const char *archive;
    uint64_t size, compressed, offset, index;
    uint32_t crc;
    char name[];
} ZipMember;
typedef struct ZipStream ZipStream;
typedef void (*ZipVisitor)(void *, ZipMember *);
void zip_visit(const char *path, const char *pattern, ZipVisitor visit, void *context);
ZipStream *zip_stream_open(const ZipMember *member);
size_t zip_stream_read(ZipStream *input, uint8_t *data, size_t count);
int zip_stream_error(const ZipStream *input);
int zip_stream_close(ZipStream *input);

File *ingest_inputs(int first, Recipe *recipes, int nrecipes, int *count, int plan);
void release_inputs(File *files, int count);
uint64_t input_bytes(const File *file);
int aligned_inputs(const File *files, int count);
#endif
