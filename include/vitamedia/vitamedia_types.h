/* SPDX-License-Identifier: MIT */
#ifndef VITAMEDIA_TYPES_H
#define VITAMEDIA_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VITAMEDIA_VERSION_MAJOR 1
#define VITAMEDIA_VERSION_MINOR 0
#define VITAMEDIA_VERSION_PATCH 0

typedef enum {
    VMED_OK = 0,
    VMED_ERR_INVALID_ARG = -1,
    VMED_ERR_OUT_OF_MEMORY = -2,
    VMED_ERR_IO = -3,
    VMED_ERR_FORMAT = -4,
    VMED_ERR_SYS = -5,
    VMED_ERR_EOF = -6,
    VMED_ERR_UNSUPPORTED = -7,
    VMED_ERR_STATE = -8
} VmedResult;

typedef enum {
    VMED_PIXFMT_NV12     = 0, /* YUV420P2 (Y plane + interleaved UV plane, SceAvPlayer native) */
    VMED_PIXFMT_I420     = 1, /* YUV420P3 (Y + U + V planes) */
    VMED_PIXFMT_RGBA8888 = 2  /* Linear 32-bit RGBA8888 */
} VmedPixelFormat;

/** Optional callback to GPU-map allocated video frame buffers (e.g. sceGxmMapMemory). */
typedef void *(*VmedFrameAllocFn)(void *user, uint32_t align, uint32_t size);
typedef void  (*VmedFrameFreeFn)(void *user, void *ptr);

typedef struct {
    int32_t          num_frame_buffers; /* Default: 3 (triple-buffered NV12 video frames) */
    bool             auto_start;        /* Default: true */
    bool             looping;           /* Default: false */
    VmedFrameAllocFn frame_alloc;       /* Optional GPU-mapped frame allocator (NULL = default) */
    VmedFrameFreeFn  frame_free;        /* Optional GPU-mapped frame free (NULL = default) */
    void            *alloc_user;
} VmedPlayerDesc;

typedef struct VmedPlayer VmedPlayer;

typedef struct {
    const uint8_t  *data;         /* NV12 Y+UV frame buffer (GPU-mapped when frame_alloc maps it) */
    uint32_t        width;
    uint32_t        height;
    uint64_t        timestamp_ms;
    VmedPixelFormat format;
} VmedVideoFrame;

typedef struct {
    const int16_t *pcm;           /* Interleaved signed 16-bit PCM samples */
    uint32_t       bytes;         /* Payload size in bytes */
    uint32_t       sample_rate;   /* Hz (e.g. 48000, 44100) */
    uint16_t       channels;      /* 1 = mono, 2 = stereo */
    uint64_t       timestamp_ms;
} VmedAudioFrame;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t output_bytes;
    int32_t  color_space;
} VmedJpegInfo;

/* =========================================================================
 * Nintendo GameCube / Wii .THP Container Types
 * ========================================================================= */

typedef struct {
    uint32_t version;             /* Typically 0x00011000 (v1.1) or 0x00010000 (v1.0) */
    uint32_t max_frame_bytes;
    uint32_t max_audio_samples;
    float    fps;
    uint32_t frame_count;
    uint32_t first_frame_size;
    uint32_t first_frame_offset;
    uint32_t last_frame_offset;
    uint32_t video_width;
    uint32_t video_height;
    uint32_t video_format;        /* 0 = non-interlaced, 1 = odd, 2 = even */
    bool     has_audio;
    uint32_t audio_channels;
    uint32_t audio_sample_rate;
    uint32_t audio_num_samples;
    uint32_t audio_num_tracks;
} VmedThpInfo;

typedef struct VmedThp VmedThp;

#ifdef __cplusplus
}
#endif

#endif /* VITAMEDIA_TYPES_H */
