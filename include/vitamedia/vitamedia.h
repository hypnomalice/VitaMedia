/* SPDX-License-Identifier: MIT */
#ifndef VITAMEDIA_H
#define VITAMEDIA_H

#include "vitamedia_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Hardware MP4 / H.264 Video Player (SceAvPlayer)
 * ========================================================================= */

void        vmed_player_desc_defaults(VmedPlayerDesc *desc);
VmedPlayer *vmed_player_open(const char *path, const VmedPlayerDesc *desc);
void        vmed_player_close(VmedPlayer *player);

VmedResult  vmed_player_start(VmedPlayer *player);
VmedResult  vmed_player_stop(VmedPlayer *player);
VmedResult  vmed_player_pause(VmedPlayer *player);
VmedResult  vmed_player_resume(VmedPlayer *player);
VmedResult  vmed_player_set_looping(VmedPlayer *player, bool looping);
VmedResult  vmed_player_seek_ms(VmedPlayer *player, uint64_t time_ms);

bool        vmed_player_is_active(const VmedPlayer *player);
uint64_t    vmed_player_time_ms(const VmedPlayer *player);

/** Poll for a newly decoded NV12 video frame (returns true if `out_frame` was populated). */
bool        vmed_player_poll_video(VmedPlayer *player, VmedVideoFrame *out_frame);

/** Poll for newly decoded PCM16 audio samples (returns true if `out_audio` was populated). */
bool        vmed_player_poll_audio(VmedPlayer *player, VmedAudioFrame *out_audio);

/* =========================================================================
 * Hardware JPEG / MJPEG Decoder (SceJpeg)
 * ========================================================================= */

VmedResult  vmed_jpeg_init(int32_t decoder_count);
void        vmed_jpeg_shutdown(void);
VmedResult  vmed_jpeg_get_info(const void *jpeg_bytes, size_t jpeg_size, VmedJpegInfo *out_info);

struct SceGxmTexture;

/**
 * Decode a baseline JPEG (or converted .THP frame) into RGBA8888 pixels.
 * `out_rgba` must have at least `info.width * info.height * 4` bytes.
 */
VmedResult  vmed_jpeg_decode_rgba(const void *jpeg_bytes, size_t jpeg_size,
                                  uint32_t *out_rgba, size_t out_rgba_bytes,
                                  uint32_t *out_w, uint32_t *out_h);

/**
 * Zero-copy GPU-mapped JPEG/THP hardware decode directly into a YUV420P3 SceGxmTexture
 * (`SCE_GXM_TEXTURE_FORMAT_YUV420P3_CSC0`: 0 CPU CSC, 62.5% less bandwidth).
 * The backing PHYCONT memory stays valid until the next vmed_jpeg_decode_*() or shutdown.
 */
VmedResult  vmed_jpeg_decode_yuv_gxm(const void *jpeg_bytes, size_t jpeg_size,
                                     struct SceGxmTexture *out_tex,
                                     uint32_t *out_w, uint32_t *out_h);

/* =========================================================================
 * GameCube / Wii .THP Video Container + Standard JPEG Repair
 * ========================================================================= */

VmedThp    *vmed_thp_open_file(const char *path, VmedThpInfo *out_info);
VmedThp    *vmed_thp_open_mem(const void *data, size_t bytes, VmedThpInfo *out_info);
void        vmed_thp_close(VmedThp *thp);
VmedResult  vmed_thp_get_info(const VmedThp *thp, VmedThpInfo *out_info);

/** Reset playback cursor to frame 0. */
VmedResult  vmed_thp_rewind(VmedThp *thp);

/**
 * Read the next .THP frame packet.
 * - `out_jpeg`: receives the standard-repaired baseline JPEG bytes (ready for vmed_jpeg_decode_rgba)
 * - `out_audio`: optional; receives the raw THP audio chunk (GC DSP-ADPCM block) if present
 */
VmedResult  vmed_thp_read_frame(VmedThp *thp,
                                uint8_t *out_jpeg, size_t jpeg_cap, size_t *out_jpeg_size,
                                uint8_t *out_audio, size_t audio_cap, size_t *out_audio_size);

/**
 * Convert a raw Nintendo .THP video chunk into a standard baseline JPEG stream by inserting
 * missing 0x00 byte-stuffing after literal 0xFF bytes between SOS (0xFF 0xDA) and EOI (0xFF 0xD9).
 * Returns the repaired JPEG length in bytes, or 0 on error / insufficient capacity.
 */
size_t      vmed_thp_repair_jpeg(const uint8_t *thp_jpeg, size_t thp_len,
                                 uint8_t *out_std_jpeg, size_t out_cap);

/* =========================================================================
 * Portable YUV420 (NV12 / I420) -> RGBA8888 Color-Space Conversion (BT.601)
 * ========================================================================= */

void        vmed_nv12_to_rgba(const uint8_t *y_plane, const uint8_t *uv_plane,
                              uint32_t width, uint32_t height, uint32_t y_stride, uint32_t uv_stride,
                              uint32_t *out_rgba);

void        vmed_i420_to_rgba(const uint8_t *y_plane, const uint8_t *u_plane, const uint8_t *v_plane,
                              uint32_t width, uint32_t height,
                              uint32_t y_stride, uint32_t u_stride, uint32_t v_stride,
                              uint32_t *out_rgba);

#ifdef __cplusplus
}
#endif

#endif /* VITAMEDIA_H */
