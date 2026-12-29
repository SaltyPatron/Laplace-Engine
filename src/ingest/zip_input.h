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
typedef bool (*ZipVisitor)(void *, ZipMember *);
bool zip_visit(const char *path, const char *pattern, ZipVisitor visit, void *context, char *error, size_t capacity);
ZipStream *zip_stream_open(const ZipMember *member);
size_t zip_stream_read(ZipStream *input, uint8_t *data, size_t count);
int zip_stream_error(const ZipStream *input);
int zip_stream_close(ZipStream *input);

File *ingest_inputs(int first, Recipe *recipes, int nrecipes, int *count, int plan);
File *try_ingest_inputs(int first, Recipe *recipes, int nrecipes, int *count, int plan, char *error, size_t capacity);
void release_inputs(File *files, int count);
uint64_t input_bytes(const File *file);
int aligned_inputs(const File *files, int count);
#endif
