#include "zip_input.h"
#include "laplace/os.h"
#include "third_party/minizip/unzip.h"
#include <stdlib.h>
#include <stdio.h>
#include <limits.h>
#include <string.h>

struct ZipStream {
    unzFile file;
    uint64_t remaining;
    int error;
};

static void invalid_zip(const char *path, const char *why){
    fprintf(stderr, "%s: %s\n", path, why);
    exit(2);
}

/* Paths are used for recipe matching and provenance only. Do not extract
 * members, follow links, or treat an archive path as a host file path. */
static int valid_member(const char *name){
    if (!*name || strpbrk(name, "\\:\r\n\t")) return 0;
    for (const char *p = name; *p;) {
        size_t n = strcspn(p, "/");
        if (!n || (n == 1 && *p == '.') || (n == 2 && !memcmp(p, "..", 2))) return 0;
        p += n;
        if (*p) p++;
    }
    return 1;
}

bool zip_visit(const char *path, const char *pattern, ZipVisitor visit, void *context, char *error, size_t capacity){
    const char *reason=NULL;
    unzFile file = unzOpen64(path);
    unz_global_info64 directory;
    if (!file || unzGetGlobalInfo64(file, &directory) != UNZ_OK)
        { reason="unreadable ZIP directory"; goto done; }
    int selected = 0;
    int rc = unzGoToFirstFile(file);
    for (uint64_t i = 0; i < directory.number_entry; i++) {
        unz_file_info64 info;
        char name[4096];
        if (rc != UNZ_OK || unzGetCurrentFileInfo64(file, &info, name, sizeof name, NULL, 0, NULL, 0) != UNZ_OK ||
            !info.size_filename || info.size_filename >= sizeof name ||
            strlen(name) != info.size_filename || !valid_member(name))
            { reason="invalid ZIP entry or member name"; goto done; }
        if (name[info.size_filename-1] != '/' && !os_fnmatch(pattern, name)) {
            unsigned mode = (info.external_fa >> 16) & 0170000;
            if (info.disk_num_start || (info.flag & 1) || (mode && mode != 0100000) ||
                (info.compression_method != 0 && info.compression_method != Z_DEFLATED))
                { reason="expected a regular, unencrypted, stored or deflated ZIP member"; goto done; }
            unz64_file_pos position;
            if (unzGetFilePos64(file, &position) != UNZ_OK) { reason="invalid ZIP member offset"; goto done; }
            ZipMember *member = malloc(sizeof *member + info.size_filename + 1);
            if (!member) { reason="out of memory reading ZIP directory"; goto done; }
            member->index = position.num_of_file;
            member->offset = position.pos_in_zip_directory;
            member->archive = path;
            member->size = info.uncompressed_size;
            member->compressed = info.compressed_size;
            member->crc = (uint32_t)info.crc;
            memcpy(member->name, name, info.size_filename + 1);
            if (!visit(context, member)) { unzClose(file); return false; }
            selected++;
        }
        rc = unzGoToNextFile(file);
    }
    if (rc != UNZ_END_OF_LIST_OF_FILE) reason="inconsistent ZIP directory";
    else if (!selected) reason="no members match declared ZIP pattern";
done:
    if (file && unzClose(file) != UNZ_OK && !reason) reason="cannot close ZIP directory";
    if (reason) snprintf(error,capacity,"%s: %s",path,reason);
    return reason==NULL;
}

ZipStream *zip_stream_open(const ZipMember *member){
    unzFile file = unzOpen64(member->archive);
    unz_file_info64 info;
    char name[4096];
    unz64_file_pos position = {member->offset, member->index};
    if (!file || unzGoToFilePos64(file, &position) != UNZ_OK ||
        unzGetCurrentFileInfo64(file, &info, name, sizeof name, NULL, 0, NULL, 0) != UNZ_OK ||
        info.size_filename != strlen(member->name) || strcmp(name, member->name) ||
        info.uncompressed_size != member->size || info.compressed_size != member->compressed ||
        info.crc != member->crc || (info.flag & 1) || unzOpenCurrentFile(file) != UNZ_OK)
        invalid_zip(member->archive, "missing, changed or unreadable ZIP member");
    ZipStream *stream = calloc(1, sizeof *stream);
    if (!stream) invalid_zip(member->archive, "out of memory reading ZIP member");
    stream->file = file;
    stream->remaining = member->size;
    return stream;
}

size_t zip_stream_read(ZipStream *input, uint8_t *data, size_t count){
    if (input->error || !count) return 0;
    int n = unzReadCurrentFile(input->file, data, (unsigned)(count > INT_MAX ? INT_MAX : count));
    if (n < 0 || (!n && input->remaining) || (uint64_t)n > input->remaining) {
        input->error = 1;
        return 0;
    }
    input->remaining -= (uint64_t)n;
    return (size_t)n;
}

int zip_stream_error(const ZipStream *input){ return input->error; }
int zip_stream_close(ZipStream *input){
    int ok = !input->error && !input->remaining;
    if (unzCloseCurrentFile(input->file) != UNZ_OK) ok = 0;  /* includes CRC */
    if (unzClose(input->file) != UNZ_OK) ok = 0;
    free(input);
    return ok;
}
