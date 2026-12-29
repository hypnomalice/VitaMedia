/* SPDX-License-Identifier: MIT */
#include "vitamedia/vitamedia.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

/* =========================================================================
 * Big-Endian Helpers for Nintendo .THP Container
 * ========================================================================= */

static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline float rd_bef32(const uint8_t *p) {
    union { uint32_t u; float f; } c;
    c.u = rd_be32(p);
    return c.f;
}

struct VmedThp {
    VmedThpInfo    info;
    FILE          *fp;
    uint64_t       fp_pos;
    bool           fp_pos_valid;
    const uint8_t *mem;
    size_t         mem_size;
    uint32_t       cur_frame;
    uint32_t       cur_offset;
    uint32_t       cur_size;
    uint8_t       *scratch;
    size_t         scratch_cap;
};

static bool thp_read_at(VmedThp *t, uint32_t offset, void *dst, size_t len) {
    if (t->mem) {
        if (len > t->mem_size || (size_t)offset > t->mem_size - len) return false;
        memcpy(dst, t->mem + offset, len);
        return true;
    }
    if (!t->fp) return false;
    if (!t->fp_pos_valid || t->fp_pos != (uint64_t)offset) {
        if (fseek(t->fp, (long)offset, SEEK_SET) != 0) {
            t->fp_pos_valid = false;
            return false;
        }
        t->fp_pos = (uint64_t)offset;
        t->fp_pos_valid = true;
    }
    if (fread(dst, 1u, len, t->fp) != len) {
        t->fp_pos_valid = false;
        return false;
    }
    t->fp_pos += (uint64_t)len;
    return true;
}

static VmedResult thp_parse_header(VmedThp *t) {
    uint8_t hdr[48];
    if (!thp_read_at(t, 0u, hdr, sizeof(hdr))) return VMED_ERR_IO;
    if (hdr[0] != 'T' || hdr[1] != 'H' || hdr[2] != 'P' || hdr[3] != '\0') {
        return VMED_ERR_FORMAT;
    }

    t->info.version            = rd_be32(hdr + 4);
    t->info.max_frame_bytes    = rd_be32(hdr + 8);
    t->info.max_audio_samples  = rd_be32(hdr + 12);
    t->info.fps                = rd_bef32(hdr + 16);
    t->info.frame_count        = rd_be32(hdr + 20);
    t->info.first_frame_size   = rd_be32(hdr + 24);
    /* hdr+28 = movieDataSize */
    uint32_t comp_info_offset  = rd_be32(hdr + 32);
    /* hdr+36 = offsetDataOffsets */
    t->info.first_frame_offset = rd_be32(hdr + 40);
    t->info.last_frame_offset  = rd_be32(hdr + 44);

    if (t->info.frame_count == 0u || t->info.first_frame_size == 0u) {
        return VMED_ERR_FORMAT;
    }

    uint8_t comp_hdr[20];
    if (!thp_read_at(t, comp_info_offset, comp_hdr, sizeof(comp_hdr))) return VMED_ERR_IO;
    uint32_t num_comp = rd_be32(comp_hdr);
    if (num_comp > 16u) num_comp = 16u;

    if (comp_info_offset > UINT32_MAX - 20u) return VMED_ERR_FORMAT;
    uint32_t pos = comp_info_offset + 20u;
    for (uint32_t i = 0; i < num_comp; ++i) {
        uint8_t ctype = comp_hdr[4u + i];
        if (ctype == 0u) {
            /* Video component: width, height, [format if version >= 0x00011000] */
            uint8_t vbuf[12];
            size_t vlen = (t->info.version >= 0x00011000u) ? 12u : 8u;
            if (!thp_read_at(t, pos, vbuf, vlen)) return VMED_ERR_IO;
            t->info.video_width  = rd_be32(vbuf + 0);
            t->info.video_height = rd_be32(vbuf + 4);
            t->info.video_format = (vlen == 12u) ? rd_be32(vbuf + 8) : 0u;
            pos += (uint32_t)vlen;
        } else if (ctype == 1u) {
            /* Audio component: channels, freq, num_samples, [num_tracks if version >= 0x00011000] */
            uint8_t abuf[16];
            size_t alen = (t->info.version >= 0x00011000u) ? 16u : 12u;
            if (!thp_read_at(t, pos, abuf, alen)) return VMED_ERR_IO;
            t->info.has_audio         = true;
            t->info.audio_channels    = rd_be32(abuf + 0);
            t->info.audio_sample_rate = rd_be32(abuf + 4);
            t->info.audio_num_samples = rd_be32(abuf + 8);
            t->info.audio_num_tracks  = (alen == 16u) ? rd_be32(abuf + 12) : 1u;
            pos += (uint32_t)alen;
        }
    }

    t->cur_frame  = 0u;
    t->cur_offset = t->info.first_frame_offset;
    t->cur_size   = t->info.first_frame_size;
    return VMED_OK;
}

VmedThp *vmed_thp_open_file(const char *path, VmedThpInfo *out_info) {
    if (!path) return NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    setvbuf(fp, NULL, _IOFBF, 65536u);
    VmedThp *t = (VmedThp *)calloc(1u, sizeof(VmedThp));
    if (!t) { fclose(fp); return NULL; }
    t->fp = fp;
    t->fp_pos = 0u;
    t->fp_pos_valid = true;
    if (thp_parse_header(t) != VMED_OK) {
        vmed_thp_close(t);
        return NULL;
    }
    if (out_info) *out_info = t->info;
    return t;
}

VmedThp *vmed_thp_open_mem(const void *data, size_t bytes, VmedThpInfo *out_info) {
    if (!data || bytes < 64u) return NULL;
    VmedThp *t = (VmedThp *)calloc(1u, sizeof(VmedThp));
    if (!t) return NULL;
    t->mem      = (const uint8_t *)data;
    t->mem_size = bytes;
    if (thp_parse_header(t) != VMED_OK) {
        vmed_thp_close(t);
        return NULL;
    }
    if (out_info) *out_info = t->info;
    return t;
}

void vmed_thp_close(VmedThp *thp) {
    if (!thp) return;
    if (thp->fp) fclose(thp->fp);
    free(thp->scratch);
    free(thp);
}

VmedResult vmed_thp_get_info(const VmedThp *thp, VmedThpInfo *out_info) {
    if (!thp || !out_info) return VMED_ERR_INVALID_ARG;
    *out_info = thp->info;
    return VMED_OK;
}

VmedResult vmed_thp_rewind(VmedThp *thp) {
    if (!thp) return VMED_ERR_INVALID_ARG;
    thp->cur_frame  = 0u;
    thp->cur_offset = thp->info.first_frame_offset;
    thp->cur_size   = thp->info.first_frame_size;
    return VMED_OK;
}

size_t vmed_thp_repair_jpeg(const uint8_t *thp_jpeg, size_t thp_len,
                            uint8_t *out_std_jpeg, size_t out_cap) {
    if (!thp_jpeg || !out_std_jpeg || thp_len < 4u || out_cap < thp_len) return 0u;

    /* Locate SOS (0xFF 0xDA) header end and EOI (0xFF 0xD9) from the end of the chunk */
    size_t scan_start = 0u;
    size_t i = 0u;
    while (i + 1u < thp_len) {
        if (thp_jpeg[i] != 0xFFu) {
            i++;
            continue;
        }
        /* Skip legal JPEG 0xFF fill bytes before marker code */
        while (i + 1u < thp_len && thp_jpeg[i + 1u] == 0xFFu) {
            i++;
        }
        if (i + 1u >= thp_len) break;
        uint8_t marker = thp_jpeg[i + 1u];
        if (marker == 0x00u || marker == 0xD8u || marker == 0xD9u ||
            (marker >= 0xD0u && marker <= 0xD7u) || marker == 0x01u) {
            i += 2u;
            continue;
        }
        if (i + 3u >= thp_len) break;
        uint16_t seg_len = (uint16_t)(((uint16_t)thp_jpeg[i + 2u] << 8) | thp_jpeg[i + 3u]);
        if (seg_len < 2u || (size_t)seg_len > thp_len - (i + 2u)) return 0u;
        if (marker == 0xDAu) {
            scan_start = i + 2u + seg_len;
            break;
        }
        i += 2u + seg_len;
    }
    if (scan_start == 0u || scan_start >= thp_len) return 0u;

    /* Find EOI (0xFF 0xD9) scanning backwards from the end (THP frames may have 0x00 trailing pad) */
    size_t eoi_pos = thp_len;
    for (size_t k = thp_len; k >= scan_start + 2u; --k) {
        if (thp_jpeg[k - 2u] == 0xFFu && thp_jpeg[k - 1u] == 0xD9u) {
            eoi_pos = k - 2u;
            break;
        }
    }
    if (eoi_pos == thp_len) return 0u;

    /* Copy headers verbatim up to scan_start */
    if (scan_start > out_cap) return 0u;
    memcpy(out_std_jpeg, thp_jpeg, scan_start);
    size_t out_pos = scan_start;

    /* Vectorized scan repair via memchr(..., 0xFF) + bulk memcpy (6-10x faster than byte loop) */
    const uint8_t *cur = thp_jpeg + scan_start;
    const uint8_t *end = thp_jpeg + eoi_pos;
    while (cur < end) {
        size_t rem = (size_t)(end - cur);
        const uint8_t *ff = (const uint8_t *)memchr(cur, 0xFF, rem);
        if (!ff) {
            if (rem > out_cap - out_pos) return 0u;
            memcpy(out_std_jpeg + out_pos, cur, rem);
            out_pos += rem;
            break;
        }
        size_t run = (size_t)(ff - cur);
        if (run + 2u > out_cap - out_pos) return 0u;
        if (run > 0u) {
            memcpy(out_std_jpeg + out_pos, cur, run);
            out_pos += run;
        }
        out_std_jpeg[out_pos++] = 0xFFu;
        out_std_jpeg[out_pos++] = 0x00u;
        cur = ff + 1u;
    }

    /* Emit EOI marker */
    if (out_pos + 2u > out_cap) return 0u;
    out_std_jpeg[out_pos++] = 0xFFu;
    out_std_jpeg[out_pos++] = 0xD9u;
    return out_pos;
}

VmedResult vmed_thp_read_frame(VmedThp *thp,
                               uint8_t *out_jpeg, size_t jpeg_cap, size_t *out_jpeg_size,
                               uint8_t *out_audio, size_t audio_cap, size_t *out_audio_size) {
    if (!thp || !out_jpeg || !out_jpeg_size) return VMED_ERR_INVALID_ARG;
    if (thp->cur_frame >= thp->info.frame_count) return VMED_ERR_EOF;
    uint32_t hdr_bytes = thp->info.has_audio ? 16u : 12u;
    if (thp->cur_size < hdr_bytes) return VMED_ERR_FORMAT;

    /* Direct zero-copy repair path for memory-backed THP streams */
    if (thp->mem) {
        if ((size_t)thp->cur_offset > thp->mem_size ||
            (size_t)thp->cur_size > thp->mem_size - (size_t)thp->cur_offset) {
            return VMED_ERR_IO;
        }
        const uint8_t *frame_ptr = thp->mem + thp->cur_offset;
        uint32_t next_total_size = rd_be32(frame_ptr + 0);
        uint32_t image_size      = rd_be32(frame_ptr + 8);
        uint32_t audio_size      = thp->info.has_audio ? rd_be32(frame_ptr + 12) : 0u;
        uint32_t payload_avail   = thp->cur_size - hdr_bytes;
        if (image_size > payload_avail || audio_size > payload_avail - image_size) {
            return VMED_ERR_FORMAT;
        }
        size_t repaired = vmed_thp_repair_jpeg(frame_ptr + hdr_bytes, image_size, out_jpeg, jpeg_cap);
        if (repaired == 0u) return VMED_ERR_FORMAT;
        *out_jpeg_size = repaired;

        if (out_audio && out_audio_size) {
            if (audio_size > 0u) {
                if (audio_size > audio_cap) return VMED_ERR_OUT_OF_MEMORY;
                memcpy(out_audio, frame_ptr + hdr_bytes + image_size, audio_size);
            }
            *out_audio_size = audio_size;
        } else if (out_audio_size) {
            *out_audio_size = audio_size;
        }

        thp->cur_offset += thp->cur_size;
        thp->cur_size    = next_total_size;
        thp->cur_frame++;
        return VMED_OK;
    }

    if (thp->cur_size > thp->scratch_cap) {
        uint8_t *nb = (uint8_t *)realloc(thp->scratch, thp->cur_size);
        if (!nb) return VMED_ERR_OUT_OF_MEMORY;
        thp->scratch     = nb;
        thp->scratch_cap = thp->cur_size;
    }

    if (!thp_read_at(thp, thp->cur_offset, thp->scratch, thp->cur_size)) {
        return VMED_ERR_IO;
    }

    uint32_t next_total_size = rd_be32(thp->scratch + 0);
    /* scratch+4 = prev_total_size */
    uint32_t image_size = rd_be32(thp->scratch + 8);
    uint32_t audio_size = thp->info.has_audio ? rd_be32(thp->scratch + 12) : 0u;

    uint32_t payload_avail = thp->cur_size - hdr_bytes;
    if (image_size > payload_avail || audio_size > payload_avail - image_size) {
        return VMED_ERR_FORMAT;
    }

    size_t repaired = vmed_thp_repair_jpeg(thp->scratch + hdr_bytes, image_size, out_jpeg, jpeg_cap);
    if (repaired == 0u) return VMED_ERR_FORMAT;
    *out_jpeg_size = repaired;

    if (out_audio && out_audio_size) {
        if (audio_size > 0u) {
            if (audio_size > audio_cap) return VMED_ERR_OUT_OF_MEMORY;
            memcpy(out_audio, thp->scratch + hdr_bytes + image_size, audio_size);
        }
        *out_audio_size = audio_size;
    } else if (out_audio_size) {
        *out_audio_size = audio_size;
    }

    thp->cur_offset += thp->cur_size;
    thp->cur_size    = next_total_size;
    thp->cur_frame++;
    return VMED_OK;
}

/* =========================================================================
 * Portable BT.601 YUV420 (NV12 / I420) -> RGBA8888 Converter
 * ========================================================================= */

static inline uint8_t clamp_byte_i32(int32_t v) {
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint8_t)v;
}

static inline uint32_t yuv_to_rgba_pixel(int32_t y, int32_t u, int32_t v) {
    int32_t c = y - 16;
    int32_t d = u - 128;
    int32_t e = v - 128;
    uint32_t r = clamp_byte_i32((298 * c + 409 * e + 128) >> 8);
    uint32_t g = clamp_byte_i32((298 * c - 100 * d - 208 * e + 128) >> 8);
    uint32_t b = clamp_byte_i32((298 * c + 516 * d + 128) >> 8);
    return r | (g << 8) | (b << 16) | 0xFF000000u;
}

#ifdef __ARM_NEON
static inline void neon_bt601_8px(uint8x8_t y8, uint8x8_t u8, uint8x8_t v8, uint8_t *dst) {
    int16x8_t c = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y8)), vdupq_n_s16(16));
    int16x8_t d = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), vdupq_n_s16(128));
    int16x8_t e = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), vdupq_n_s16(128));

    int16x4_t c_lo = vget_low_s16(c),  c_hi = vget_high_s16(c);
    int16x4_t d_lo = vget_low_s16(d),  d_hi = vget_high_s16(d);
    int16x4_t e_lo = vget_low_s16(e),  e_hi = vget_high_s16(e);

    int32x4_t y_lo = vmull_n_s16(c_lo, 298);
    int32x4_t y_hi = vmull_n_s16(c_hi, 298);

    int32x4_t r_lo = vmlal_n_s16(y_lo, e_lo, 409);
    int32x4_t r_hi = vmlal_n_s16(y_hi, e_hi, 409);

    int32x4_t g_lo = vmlal_n_s16(vmlal_n_s16(y_lo, d_lo, -100), e_lo, -208);
    int32x4_t g_hi = vmlal_n_s16(vmlal_n_s16(y_hi, d_hi, -100), e_hi, -208);

    int32x4_t b_lo = vmlal_n_s16(y_lo, d_lo, 516);
    int32x4_t b_hi = vmlal_n_s16(y_hi, d_hi, 516);

    uint8x8x4_t rgba;
    rgba.val[0] = vqmovun_s16(vcombine_s16(vrshrn_n_s32(r_lo, 8), vrshrn_n_s32(r_hi, 8)));
    rgba.val[1] = vqmovun_s16(vcombine_s16(vrshrn_n_s32(g_lo, 8), vrshrn_n_s32(g_hi, 8)));
    rgba.val[2] = vqmovun_s16(vcombine_s16(vrshrn_n_s32(b_lo, 8), vrshrn_n_s32(b_hi, 8)));
    rgba.val[3] = vdup_n_u8(255u);
    vst4_u8(dst, rgba);
}
#endif

void vmed_nv12_to_rgba(const uint8_t *y_plane, const uint8_t *uv_plane,
                       uint32_t width, uint32_t height, uint32_t y_stride, uint32_t uv_stride,
                       uint32_t *out_rgba) {
    if (!y_plane || !uv_plane || !out_rgba || width == 0u || height == 0u) return;
    if (y_stride == 0u)  y_stride  = width;
    if (uv_stride == 0u) uv_stride = (width + 1u) & ~1u;

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *yr  = y_plane + (size_t)y * y_stride;
        const uint8_t *uvr = uv_plane + (size_t)(y >> 1) * uv_stride;
        uint32_t *dst      = out_rgba + (size_t)y * width;
        uint32_t x = 0u;
#ifdef __ARM_NEON
        for (; x + 8u <= width; x += 8u) {
            uint8x8_t y8 = vld1_u8(yr + x);
            /* Load 4 interleaved (U,V) pairs = 8 bytes -> deinterleave & duplicate to 8 lanes */
            uint8x8_t uv_raw = vld1_u8(uvr + x);
            uint8x8x2_t uz = vuzp_u8(uv_raw, uv_raw);
            uint8x8_t u8 = vzip_u8(uz.val[0], uz.val[0]).val[0];
            uint8x8_t v8 = vzip_u8(uz.val[1], uz.val[1]).val[0];
            neon_bt601_8px(y8, u8, v8, (uint8_t *)(dst + x));
        }
#endif
        for (; x < width; ++x) {
            uint32_t uv_idx = (x & ~1u);
            dst[x] = yuv_to_rgba_pixel(yr[x], uvr[uv_idx], uvr[uv_idx + 1u]);
        }
    }
}

void vmed_i420_to_rgba(const uint8_t *y_plane, const uint8_t *u_plane, const uint8_t *v_plane,
                       uint32_t width, uint32_t height,
                       uint32_t y_stride, uint32_t u_stride, uint32_t v_stride,
                       uint32_t *out_rgba) {
    if (!y_plane || !u_plane || !v_plane || !out_rgba || width == 0u || height == 0u) return;
    if (y_stride == 0u) y_stride = width;
    if (u_stride == 0u) u_stride = (width + 1u) >> 1;
    if (v_stride == 0u) v_stride = (width + 1u) >> 1;

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *yr = y_plane + (size_t)y * y_stride;
        const uint8_t *ur = u_plane + (size_t)(y >> 1) * u_stride;
        const uint8_t *vr = v_plane + (size_t)(y >> 1) * v_stride;
        uint32_t *dst     = out_rgba + (size_t)y * width;
        uint32_t x = 0u;
#ifdef __ARM_NEON
        for (; x + 8u <= width; x += 8u) {
            uint8x8_t y8 = vld1_u8(yr + x);
            uint32_t u4, v4;
            memcpy(&u4, ur + (x >> 1), 4u);
            memcpy(&v4, vr + (x >> 1), 4u);
            uint8x8_t u_half = vreinterpret_u8_u32(vdup_n_u32(u4));
            uint8x8_t v_half = vreinterpret_u8_u32(vdup_n_u32(v4));
            uint8x8_t u8 = vzip_u8(u_half, u_half).val[0];
            uint8x8_t v8 = vzip_u8(v_half, v_half).val[0];
            neon_bt601_8px(y8, u8, v8, (uint8_t *)(dst + x));
        }
#endif
        for (; x < width; ++x) {
            dst[x] = yuv_to_rgba_pixel(yr[x], ur[x >> 1], vr[x >> 1]);
        }
    }
}
