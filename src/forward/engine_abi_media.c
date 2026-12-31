#include "engine_abi_reads.h"
#include "codecs/codecs.h"
#include "core/engine.h"
#include "db/reader.h"
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(LpEngineMediaInfo) == 128, "LpEngineMediaInfo ABI layout");

void lp_engine_media_free(LpEngineMediaBlob *blob){
    if (!blob) return;
    free(blob->data);
    blob->data = NULL;
    blob->bytes = 0;
}

static int probe_media_node(LpCodecReader *cr, const lp_id *id, int depth, LpEngineMediaInfo *out){
    if (depth > 3) return 0;
    lp_realize_child *ch = NULL;
    size_t nch = 0;
    if (!lp_codec_node_runs(cr, id, &ch, &nch)) return 0;

    if (nch >= 2 && ch[0].run == 1) {
        lp_realize_child *hch = NULL;
        size_t nh = 0;
        if (lp_codec_node_runs(cr, &ch[0].id, &hch, &nh)) {
            lp_id hp[6];
            size_t hexp = 0;
            if (nh >= 2 && nh <= 8) {
                for (size_t i = 0; i < nh && hexp < 6; i++) {
                    for (uint32_t r = 0; r < hch[i].run && hexp < 6; r++) {
                        hp[hexp++] = hch[i].id;
                    }
                }
            }
            free(hch);
            if (hexp >= 2) {
                char *magic = NULL;
                size_t ml = 0;
                if (lp_codec_realize_text_cr(cr, &hp[0], &magic, &ml) && magic && ml > 0) {
                    if (((ml == 11 && !memcmp(magic, "lp-image-v1", 11))
                         || (ml == 11 && !memcmp(magic, "lp-image-v2", 11))) && hexp >= 4) {
                        uint64_t w = 0, h = 0, c = 4;
                        if (lp_codec_decode_u64_cr(cr, &hp[1], &w)
                            && lp_codec_decode_u64_cr(cr, &hp[2], &h)
                            && w > 0 && h > 0) {
                            (void)lp_codec_decode_u64_cr(cr, &hp[3], &c);
                            memset(out, 0, sizeof *out);
                            out->found = 1;
                            out->width = (uint32_t)w;
                            out->height = (uint32_t)h;
                            out->channels = (uint32_t)(c ? c : 4);
                            snprintf(out->mime_type, sizeof out->mime_type, "image/png");
                            snprintf(out->codec, sizeof out->codec, "%.*s", (int)(ml < 31 ? ml : 31), magic);
                            free(magic);
                            free(ch);
                            return 1;
                        }
                    } else if ((ml == 11 && !memcmp(magic, "lp-audio-v1", 11))
                            || (ml == 10 && !memcmp(magic, "lp-opus-v1", 10))) {
                        int is_opus = (ml == 10);
                        uint64_t sr = 0, c = 0;
                        if (hexp >= 3) {
                            (void)lp_codec_decode_u64_cr(cr, &hp[1], &sr);
                            (void)lp_codec_decode_u64_cr(cr, &hp[2], &c);
                        }
                        memset(out, 0, sizeof *out);
                        out->found = 2;
                        out->sample_rate = (uint32_t)sr;
                        out->channels = (uint32_t)c;
                        snprintf(out->mime_type, sizeof out->mime_type, "%s", is_opus ? "audio/ogg" : "audio/wav");
                        snprintf(out->codec, sizeof out->codec, "%.*s", (int)(ml < 31 ? ml : 31), magic);
                        free(magic);
                        free(ch);
                        return 1;
                    } else if ((ml == 11 && !memcmp(magic, "lp-video-v1", 11))
                            || (ml == 18 && !memcmp(magic, "lp-video-raster-v1", 18))
                            || (ml == 18 && !memcmp(magic, "lp-video-packet-v1", 18))) {
                        uint64_t w = 0, h = 0, fc = 0;
                        if (hexp >= 4) {
                            (void)lp_codec_decode_u64_cr(cr, &hp[1], &w);
                            (void)lp_codec_decode_u64_cr(cr, &hp[2], &h);
                            (void)lp_codec_decode_u64_cr(cr, &hp[3], &fc);
                        }
                        memset(out, 0, sizeof *out);
                        out->found = 3;
                        out->width = (uint32_t)w;
                        out->height = (uint32_t)h;
                        out->frame_count = fc;
                        snprintf(out->mime_type, sizeof out->mime_type, "image/png");
                        snprintf(out->codec, sizeof out->codec, "%.*s", (int)(ml < 31 ? ml : 31), magic);
                        free(magic);
                        free(ch);
                        return 1;
                    }
                }
                free(magic);
            }
        }
    }

    /* Only recurse through small wrapper containers (e.g. file/witness headers), never pixel rows or large docs. */
    if (nch <= 8) {
        for (size_t i = 0; i < nch; i++) {
            if (probe_media_node(cr, &ch[i].id, depth + 1, out)) {
                free(ch);
                return 1;
            }
        }
    }
    free(ch);
    return 0;
}

typedef struct {
    lp_id             id;
    int64_t           frame_index;
    int               realize;
    LpEngineMediaBlob blob;
} MediaReadCtx;

static int media_page_read(PGconn *pg, void *context, char *error, size_t cap){
    MediaReadCtx *m = context;
    Reader *rd = reader_new(pg);
    if (!rd) {
        snprintf(error, cap, "Cannot initialize media reader");
        return -1;
    }
    reader_error_buffer(rd, error, cap);

    LpCodecReader cr;
    lp_codec_reader_init(&cr, T0, rd);
    /* Direct header probe only: never prefetch the full pixel/sample DAG on /media/meta. */
    int found = probe_media_node(&cr, &m->id, 0, &m->blob.info);
    lp_codec_reader_close(&cr);

    if (*error) {
        reader_free(rd);
        return -1;
    }
    if (!found || !m->realize) {
        reader_free(rd);
        return found;
    }

    uint8_t *bytes = NULL;
    size_t len = 0;
    int ok = 0;
    if (m->blob.info.found == 1) {
        ok = m->frame_index == -2
            ? lp_image_realize_thumb_png_reader(&m->id, T0, rd, &bytes, &len)
            : lp_image_realize_png_reader(&m->id, T0, rd, &bytes, &len);
    } else if (m->blob.info.found == 2) {
        ok = lp_audio_realize_reader(&m->id, T0, rd, &bytes, &len);
    } else if (m->blob.info.found == 3) {
        if (m->frame_index >= 0) {
            ok = lp_video_realize_frame_png_reader(&m->id, T0, rd, (uint64_t)m->frame_index, &bytes, &len);
        } else {
            ok = lp_video_realize_reader(&m->id, T0, rd, &bytes, &len);
            if (ok) snprintf(m->blob.info.mime_type, sizeof m->blob.info.mime_type, "application/octet-stream");
        }
    }
    reader_free(rd);

    if (!ok || !bytes || !len) {
        free(bytes);
        if (!*error) snprintf(error, cap, "Cannot realize %s media payload", m->blob.info.codec);
        return -1;
    }
    m->blob.data = bytes;
    m->blob.bytes = len;
    return 1;
}

int32_t lp_engine_probe_media(LpEngineHandle *h, const lp_id *id, const char *snapshot,
    const LpEngineAuthorityScope *scope, LpEngineCancelled cancel, void *ctx,
    LpEngineMediaInfo *out, char *err, size_t cap){
    if (!out || !err || cap < 2) return 2;
    memset(out, 0, sizeof *out);
    *err = 0;
    if (!h || !id) { snprintf(err, cap, "Invalid media probe request"); return 2; }
    MediaReadCtx m = { .id = *id, .frame_index = 0, .realize = 0 };
    int rc = lp_engine_read_page(h, scope, snapshot, cancel, ctx, media_page_read, &m, err, cap);
    if (!rc) *out = m.blob.info;
    return rc;
}

int32_t lp_engine_realize_media(LpEngineHandle *h, const lp_id *id, int64_t frame_index,
    const char *snapshot, const LpEngineAuthorityScope *scope, LpEngineCancelled cancel, void *ctx,
    LpEngineMediaBlob *out, char *err, size_t cap){
    if (!out || !err || cap < 2) return 2;
    memset(out, 0, sizeof *out);
    *err = 0;
    if (!h || !id) { snprintf(err, cap, "Invalid media realize request"); return 2; }
    MediaReadCtx m = { .id = *id, .frame_index = frame_index, .realize = 1 };
    int rc = lp_engine_read_page(h, scope, snapshot, cancel, ctx, media_page_read, &m, err, cap);
    if (rc) lp_engine_media_free(&m.blob);
    else *out = m.blob;
    return rc;
}
