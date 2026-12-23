#ifndef LAPLACE_MEDIA_VIDEO_INTERNAL_H
#define LAPLACE_MEDIA_VIDEO_INTERNAL_H
#include "codecs.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VIDEO_MAGIC        "lp-video-v1"
#define VIDEO_RASTER_MAGIC "lp-video-raster-v1"
#define VIDEO_PACKET_MAGIC "lp-video-packet-v1"
#define VIDEO_TILE_DIM     16u

static inline uint32_t rd_be32(const uint8_t *p){
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline uint64_t rd_be64(const uint8_t *p){
    return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}
static inline uint16_t rd_be16(const uint8_t *p){
    return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}
static inline uint32_t rd_le32(const uint8_t *p){
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint16_t rd_le16(const uint8_t *p){
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

typedef struct {
    char     container[16];
    char     codec[32];
    uint32_t width, height;
    uint32_t fps_num, fps_den;
    uint64_t duration;
    uint64_t frame_count;
    int      avi_top_down;
    uint16_t avi_bpp;
} VideoMeta;

typedef struct {
    int mode;
} VideoRecipe;

typedef struct {
    uint64_t pts;
    size_t   payload_off;
    uint32_t payload_len;
    uint8_t *rgba;          /* non-NULL when decoded to width * height * 4 RGBA */
} FrameDesc;

typedef lp_vec(FrameDesc) FrameVec;


uint8_t *try_decode_frame_rgba(const VideoMeta *meta, const uint8_t *pay, size_t len);
int lp_video_parse_isobmff(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames);
int lp_video_parse_avi(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames);
int lp_video_parse_ebml(const uint8_t *src, size_t n, VideoMeta *meta, FrameVec *frames);

#endif
