/* SPDX-License-Identifier: MIT */
#include "vitamedia/vitamedia.h"
#include <stdlib.h>
#include <string.h>

void vmed_player_desc_defaults(VmedPlayerDesc *desc) {
    if (!desc) return;
    memset(desc, 0, sizeof(*desc));
    desc->num_frame_buffers = 3;
    desc->auto_start        = true;
    desc->looping           = false;
}

#ifdef VITAMEDIA_HOST_ONLY

VmedPlayer *vmed_player_open(const char *path, const VmedPlayerDesc *desc) { (void)path; (void)desc; return NULL; }
void        vmed_player_close(VmedPlayer *player) { (void)player; }
VmedResult  vmed_player_start(VmedPlayer *player) { (void)player; return VMED_ERR_UNSUPPORTED; }
VmedResult  vmed_player_stop(VmedPlayer *player) { (void)player; return VMED_ERR_UNSUPPORTED; }
VmedResult  vmed_player_pause(VmedPlayer *player) { (void)player; return VMED_ERR_UNSUPPORTED; }
VmedResult  vmed_player_resume(VmedPlayer *player) { (void)player; return VMED_ERR_UNSUPPORTED; }
VmedResult  vmed_player_set_looping(VmedPlayer *player, bool looping) { (void)player; (void)looping; return VMED_ERR_UNSUPPORTED; }
VmedResult  vmed_player_seek_ms(VmedPlayer *player, uint64_t time_ms) { (void)player; (void)time_ms; return VMED_ERR_UNSUPPORTED; }
bool        vmed_player_is_active(const VmedPlayer *player) { (void)player; return false; }
uint64_t    vmed_player_time_ms(const VmedPlayer *player) { (void)player; return 0u; }
bool        vmed_player_poll_video(VmedPlayer *player, VmedVideoFrame *out_frame) { (void)player; (void)out_frame; return false; }
bool        vmed_player_poll_audio(VmedPlayer *player, VmedAudioFrame *out_audio) { (void)player; (void)out_audio; return false; }
VmedResult  vmed_jpeg_init(int32_t decoder_count) { (void)decoder_count; return VMED_OK; }
void        vmed_jpeg_shutdown(void) {}
VmedResult  vmed_jpeg_get_info(const void *jpeg_bytes, size_t jpeg_size, VmedJpegInfo *out_info) {
    (void)jpeg_bytes; (void)jpeg_size; (void)out_info; return VMED_ERR_UNSUPPORTED;
}
VmedResult  vmed_jpeg_decode_rgba(const void *jpeg_bytes, size_t jpeg_size,
                                  uint32_t *out_rgba, size_t out_rgba_bytes,
                                  uint32_t *out_w, uint32_t *out_h) {
    (void)jpeg_bytes; (void)jpeg_size; (void)out_rgba; (void)out_rgba_bytes; (void)out_w; (void)out_h;
    return VMED_ERR_UNSUPPORTED;
}

#else /* PS Vita Hardware Backend (SceAvPlayer + SceJpeg) */

#include <psp2/avplayer.h>
#include <psp2/jpeg.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/sysmodule.h>

#define VMED_MAX_MEMBLOCKS 16u

typedef struct {
    bool      used;
    SceUID    uid;
    void     *base;
} VmedMemBlock;

struct VmedPlayer {
    SceAvPlayerHandle handle;
    VmedPlayerDesc    desc;
    VmedMemBlock      blocks[VMED_MAX_MEMBLOCKS];
};

static bool     s_avplayer_mod_loaded = false;
static bool     s_jpeg_inited = false;
static SceUID   s_jpeg_phy_uid = -1;
static uint8_t *s_jpeg_phy_base = NULL;
static size_t   s_jpeg_phy_size = 0u;

static void *vmed_default_alloc(void *arg, uint32_t align, uint32_t size) {
    (void)arg;
    if (align < 16u) align = 16u;
    size_t a = (size_t)align;
    size_t sz = ((size_t)size + a - 1u) & ~(a - 1u);
    if (sz == 0u) sz = a;
    return aligned_alloc(a, sz);
}

static void vmed_default_free(void *arg, void *ptr) {
    (void)arg;
    free(ptr);
}

static void *vmed_frame_alloc(void *arg, uint32_t align, uint32_t size) {
    VmedPlayer *p = (VmedPlayer *)arg;
    if (p && p->desc.frame_alloc) {
        return p->desc.frame_alloc(p->desc.alloc_user, align, size);
    }
    /* Allocate 4 KiB-aligned LPDDR memblock (ready for sceGxmMapMemory or CPU reads) */
    uint32_t aligned = (size + 4095u) & ~4095u;
    SceUID uid = sceKernelAllocMemBlock("VmedFrame", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, aligned, NULL);
    if (uid < 0) return NULL;
    void *base = NULL;
    if (sceKernelGetMemBlockBase(uid, &base) < 0) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }
    if (p) {
        for (uint32_t i = 0; i < VMED_MAX_MEMBLOCKS; ++i) {
            if (!p->blocks[i].used) {
                p->blocks[i].used = true;
                p->blocks[i].uid  = uid;
                p->blocks[i].base = base;
                break;
            }
        }
    }
    return base;
}

static void vmed_frame_free(void *arg, void *ptr) {
    VmedPlayer *p = (VmedPlayer *)arg;
    if (!ptr) return;
    if (p && p->desc.frame_free) {
        p->desc.frame_free(p->desc.alloc_user, ptr);
        return;
    }
    if (p) {
        for (uint32_t i = 0; i < VMED_MAX_MEMBLOCKS; ++i) {
            if (p->blocks[i].used && p->blocks[i].base == ptr) {
                sceKernelFreeMemBlock(p->blocks[i].uid);
                p->blocks[i].used = false;
                return;
            }
        }
    }
}

VmedPlayer *vmed_player_open(const char *path, const VmedPlayerDesc *desc) {
    if (!path) return NULL;
    if (!s_avplayer_mod_loaded) {
        if (sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER) < 0) return NULL;
        s_avplayer_mod_loaded = true;
    }

    VmedPlayer *p = (VmedPlayer *)calloc(1u, sizeof(VmedPlayer));
    if (!p) return NULL;
    if (desc) {
        p->desc = *desc;
    } else {
        vmed_player_desc_defaults(&p->desc);
    }
    if (p->desc.num_frame_buffers <= 0) p->desc.num_frame_buffers = 3;

    SceAvPlayerInitData init;
    memset(&init, 0, sizeof(init));
    init.memoryReplacement.objectPointer     = p;
    init.memoryReplacement.allocate          = vmed_default_alloc;
    init.memoryReplacement.deallocate        = vmed_default_free;
    init.memoryReplacement.allocateTexture   = vmed_frame_alloc;
    init.memoryReplacement.deallocateTexture = vmed_frame_free;
    init.basePriority                        = 0xA0u;
    init.numOutputVideoFrameBuffers          = p->desc.num_frame_buffers;
    init.autoStart                           = p->desc.auto_start ? SCE_TRUE : SCE_FALSE;

    p->handle = sceAvPlayerInit(&init);
    if (p->handle < 0) {
        free(p);
        return NULL;
    }

    if (sceAvPlayerAddSource(p->handle, path) < 0) {
        sceAvPlayerClose(p->handle);
        free(p);
        return NULL;
    }

    if (p->desc.looping) {
        sceAvPlayerSetLooping(p->handle, SCE_TRUE);
    }
    return p;
}

void vmed_player_close(VmedPlayer *player) {
    if (!player) return;
    if (player->handle >= 0) {
        sceAvPlayerStop(player->handle);
        sceAvPlayerClose(player->handle);
    }
    for (uint32_t i = 0; i < VMED_MAX_MEMBLOCKS; ++i) {
        if (player->blocks[i].used) {
            sceKernelFreeMemBlock(player->blocks[i].uid);
            player->blocks[i].used = false;
        }
    }
    free(player);
}

VmedResult vmed_player_start(VmedPlayer *player) {
    if (!player) return VMED_ERR_INVALID_ARG;
    return sceAvPlayerStart(player->handle) >= 0 ? VMED_OK : VMED_ERR_SYS;
}

VmedResult vmed_player_stop(VmedPlayer *player) {
    if (!player) return VMED_ERR_INVALID_ARG;
    return sceAvPlayerStop(player->handle) >= 0 ? VMED_OK : VMED_ERR_SYS;
}

VmedResult vmed_player_pause(VmedPlayer *player) {
    if (!player) return VMED_ERR_INVALID_ARG;
    return sceAvPlayerPause(player->handle) >= 0 ? VMED_OK : VMED_ERR_SYS;
}

VmedResult vmed_player_resume(VmedPlayer *player) {
    if (!player) return VMED_ERR_INVALID_ARG;
    return sceAvPlayerResume(player->handle) >= 0 ? VMED_OK : VMED_ERR_SYS;
}

VmedResult vmed_player_set_looping(VmedPlayer *player, bool looping) {
    if (!player) return VMED_ERR_INVALID_ARG;
    return sceAvPlayerSetLooping(player->handle, looping ? SCE_TRUE : SCE_FALSE) >= 0 ? VMED_OK : VMED_ERR_SYS;
}

VmedResult vmed_player_seek_ms(VmedPlayer *player, uint64_t time_ms) {
    if (!player) return VMED_ERR_INVALID_ARG;
    return sceAvPlayerJumpToTime(player->handle, time_ms) >= 0 ? VMED_OK : VMED_ERR_SYS;
}

bool vmed_player_is_active(const VmedPlayer *player) {
    if (!player) return false;
    return sceAvPlayerIsActive(player->handle) == SCE_TRUE;
}

uint64_t vmed_player_time_ms(const VmedPlayer *player) {
    if (!player) return 0u;
    return sceAvPlayerCurrentTime(player->handle);
}

bool vmed_player_poll_video(VmedPlayer *player, VmedVideoFrame *out_frame) {
    if (!player || !out_frame) return false;
    SceAvPlayerFrameInfo info;
    memset(&info, 0, sizeof(info));
    if (sceAvPlayerGetVideoData(player->handle, &info) != SCE_TRUE) return false;
    out_frame->data         = info.pData;
    out_frame->width        = info.details.video.width;
    out_frame->height       = info.details.video.height;
    out_frame->timestamp_ms = info.timeStamp;
    out_frame->format       = VMED_PIXFMT_NV12;
    return true;
}

bool vmed_player_poll_audio(VmedPlayer *player, VmedAudioFrame *out_audio) {
    if (!player || !out_audio) return false;
    SceAvPlayerFrameInfo info;
    memset(&info, 0, sizeof(info));
    if (sceAvPlayerGetAudioData(player->handle, &info) != SCE_TRUE) return false;
    out_audio->pcm          = (const int16_t *)info.pData;
    out_audio->bytes        = info.details.audio.size;
    out_audio->sample_rate  = info.details.audio.sampleRate;
    out_audio->channels     = info.details.audio.channelCount;
    out_audio->timestamp_ms = info.timeStamp;
    return true;
}

/* =========================================================================
 * Hardware SceJpeg MJPEG Decoder (Physically Contiguous Staging Buffer)
 * ========================================================================= */

static bool vmed_jpeg_ensure_phycont(size_t need_bytes) {
    /* SceJpeg hardware DMA requires physically contiguous memory (1 MiB multiple). */
    size_t aligned = (need_bytes + 0xFFFFFu) & ~(size_t)0xFFFFFu;
    if (aligned < 4u * 1024u * 1024u) aligned = 4u * 1024u * 1024u;
    if (s_jpeg_phy_base && s_jpeg_phy_size >= aligned) return true;

    if (s_jpeg_phy_uid >= 0) {
        sceKernelFreeMemBlock(s_jpeg_phy_uid);
        s_jpeg_phy_uid  = -1;
        s_jpeg_phy_base = NULL;
        s_jpeg_phy_size = 0u;
    }

    SceUID uid = sceKernelAllocMemBlock("VmedJpegPhy",
                                        SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW,
                                        (SceSize)aligned, NULL);
    if (uid < 0) return false;
    void *base = NULL;
    if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base) {
        sceKernelFreeMemBlock(uid);
        return false;
    }
    s_jpeg_phy_uid  = uid;
    s_jpeg_phy_base = (uint8_t *)base;
    s_jpeg_phy_size = aligned;
    return true;
}

VmedResult vmed_jpeg_init(int32_t decoder_count) {
    if (s_jpeg_inited) return VMED_OK;
    if (decoder_count <= 0) decoder_count = 1;
    if (!vmed_jpeg_ensure_phycont(4u * 1024u * 1024u)) return VMED_ERR_OUT_OF_MEMORY;
    SceJpegMJpegInitParam param;
    param.size         = sizeof(param);
    param.decoderCount = decoder_count;
    param.options      = 1; /* LPDDR2 physically contiguous memory */
    int rc = sceJpegInitMJpegWithParam(&param);
    if (rc < 0) {
        rc = sceJpegInitMJpeg(decoder_count);
        if (rc < 0) return VMED_ERR_SYS;
    }
    s_jpeg_inited = true;
    return VMED_OK;
}

void vmed_jpeg_shutdown(void) {
    if (s_jpeg_inited) {
        sceJpegFinishMJpeg();
        s_jpeg_inited = false;
    }
    if (s_jpeg_phy_uid >= 0) {
        sceKernelFreeMemBlock(s_jpeg_phy_uid);
        s_jpeg_phy_uid  = -1;
        s_jpeg_phy_base = NULL;
        s_jpeg_phy_size = 0u;
    }
}

VmedResult vmed_jpeg_get_info(const void *jpeg_bytes, size_t jpeg_size, VmedJpegInfo *out_info) {
    if (!jpeg_bytes || jpeg_size == 0u || !out_info) return VMED_ERR_INVALID_ARG;
    if (!vmed_jpeg_ensure_phycont(jpeg_size + 64u)) return VMED_ERR_OUT_OF_MEMORY;
    memcpy(s_jpeg_phy_base, jpeg_bytes, jpeg_size);

    SceJpegOutputInfo ji;
    memset(&ji, 0, sizeof(ji));
    if (sceJpegGetOutputInfo(s_jpeg_phy_base, (SceSize)jpeg_size, 0, 0, &ji) < 0) {
        return VMED_ERR_FORMAT;
    }
    out_info->width        = ji.width;
    out_info->height       = ji.height;
    out_info->output_bytes = ji.outputSize;
    out_info->color_space  = ji.colorSpace;
    return VMED_OK;
}

VmedResult vmed_jpeg_decode_rgba(const void *jpeg_bytes, size_t jpeg_size,
                                 uint32_t *out_rgba, size_t out_rgba_bytes,
                                 uint32_t *out_w, uint32_t *out_h) {
    if (!jpeg_bytes || jpeg_size == 0u || !out_rgba) return VMED_ERR_INVALID_ARG;
    if (!s_jpeg_inited) {
        VmedResult ir = vmed_jpeg_init(1);
        if (ir != VMED_OK) return ir;
    }

    size_t in_aligned = (jpeg_size + 255u) & ~(size_t)255u;
    if (!vmed_jpeg_ensure_phycont(in_aligned + 256u)) return VMED_ERR_OUT_OF_MEMORY;
    memcpy(s_jpeg_phy_base, jpeg_bytes, jpeg_size);

    /* Query YCbCr output info (format = -1 / NO_CSC_OUTPUT) with fallback to format = 0 */
    SceJpegOutputInfo ji;
    memset(&ji, 0, sizeof(ji));
    int info_ret = sceJpegGetOutputInfo(s_jpeg_phy_base, (SceSize)jpeg_size, -1, 0, &ji);
    if (info_ret < 0 || ji.width == 0u || ji.height == 0u) {
        memset(&ji, 0, sizeof(ji));
        info_ret = sceJpegGetOutputInfo(s_jpeg_phy_base, (SceSize)jpeg_size, 0, 0, &ji);
        if (info_ret < 0 || ji.width == 0u || ji.height == 0u) {
            return VMED_ERR_FORMAT;
        }
    }

    size_t rgba_need = (size_t)ji.width * ji.height * 4u;
    if (out_rgba_bytes < rgba_need) return VMED_ERR_OUT_OF_MEMORY;

    size_t yuv_need     = ji.outputSize > 0u ? (size_t)ji.outputSize : rgba_need;
    size_t work_need    = ji.unk_0xc > 0u ? (size_t)ji.unk_0xc : (256u * 1024u);
    size_t yuv_aligned  = (yuv_need + 255u) & ~(size_t)255u;
    size_t work_aligned = (work_need + 255u) & ~(size_t)255u;
    size_t rgba_aligned = (rgba_need + 255u) & ~(size_t)255u;
    size_t total_need   = in_aligned + yuv_aligned + work_aligned + rgba_aligned;
    if (total_need > s_jpeg_phy_size) {
        if (!vmed_jpeg_ensure_phycont(total_need)) return VMED_ERR_OUT_OF_MEMORY;
        memcpy(s_jpeg_phy_base, jpeg_bytes, jpeg_size);
    }

    uint8_t *phy_in   = s_jpeg_phy_base;
    uint8_t *phy_yuv  = phy_in + in_aligned;
    uint8_t *phy_work = phy_yuv + yuv_aligned;
    uint8_t *phy_rgba = phy_work + work_aligned;

    /* Note: VitaSDK <psp2/jpeg.h> misplaces `mode` at arg 3; real SceJpeg ABI is
     * (pJpeg, isize, pYCbCr, osize, decodeMode, pCoefBuffer, coefBufferSize). */
    typedef int (*VmedJpegDecodeYCbCrFn)(const SceUInt8 *, SceSize, SceUInt8 *, SceSize,
                                         SceInt32, void *, SceSize);
    VmedJpegDecodeYCbCrFn dec_fn = (VmedJpegDecodeYCbCrFn)(uintptr_t)&sceJpegDecodeMJpegYCbCr;
    int dec_ret = dec_fn(phy_in, (SceSize)jpeg_size,
                         phy_yuv, (SceSize)yuv_need,
                         0, phy_work, (SceSize)work_need);
    if (dec_ret < 0) return VMED_ERR_FORMAT;

    /* Convert hardware-decoded full-range JPEG YCbCr planes (4:2:0 / 4:2:2 / 4:4:4 / gray)
     * directly to RGBA8888 (avoids VitaSDK sceJpegMJpegCsc ABI mismatches). */
    uint32_t w = ji.width;
    uint32_t h = ji.height;
    uint32_t y_stride = (ji.pitch[0].x >= w) ? ji.pitch[0].x : w;
    uint32_t y_rows   = (ji.pitch[0].y >= h) ? ji.pitch[0].y : h;
    uint32_t cs_type  = ((uint32_t)ji.colorSpace >> 16) & 0xFFu;
    uint32_t h_sub    = ((uint32_t)ji.colorSpace >> 8) & 0xFFu;
    uint32_t v_sub    = ((uint32_t)ji.colorSpace) & 0xFFu;
    if (h_sub == 0u || h_sub > 4u) h_sub = 2u;
    if (v_sub == 0u || v_sub > 4u) v_sub = 2u;

    const uint8_t *y_plane = phy_yuv;
    if (cs_type == 1u) {
        /* Grayscale (Y-only) */
        for (uint32_t y = 0u; y < h; ++y) {
            const uint8_t *yr = y_plane + (size_t)y * y_stride;
            uint32_t *dst = out_rgba + (size_t)y * w;
            for (uint32_t x = 0u; x < w; ++x) {
                uint32_t g = yr[x];
                dst[x] = g | (g << 8) | (g << 16) | 0xFF000000u;
            }
        }
    } else {
        uint32_t cw = (w + h_sub - 1u) / h_sub;
        uint32_t ch = (h + v_sub - 1u) / v_sub;
        uint32_t u_stride = (ji.pitch[1].x >= cw) ? ji.pitch[1].x : cw;
        uint32_t u_rows   = (ji.pitch[1].y >= ch) ? ji.pitch[1].y : ch;
        uint32_t v_stride = (ji.pitch[2].x >= cw) ? ji.pitch[2].x : cw;
        const uint8_t *u_plane = y_plane + (size_t)y_stride * y_rows;
        const uint8_t *v_plane = u_plane + (size_t)u_stride * u_rows;

        for (uint32_t y = 0u; y < h; ++y) {
            const uint8_t *yr = y_plane + (size_t)y * y_stride;
            const uint8_t *ur = u_plane + (size_t)(y / v_sub) * u_stride;
            const uint8_t *vr = v_plane + (size_t)(y / v_sub) * v_stride;
            uint32_t *dst = out_rgba + (size_t)y * w;
            for (uint32_t x = 0u; x < w; ++x) {
                int32_t Y  = (int32_t)yr[x];
                int32_t Cb = (int32_t)ur[x / h_sub] - 128;
                int32_t Cr = (int32_t)vr[x / h_sub] - 128;
                int32_t r  = Y + ((359 * Cr) >> 8);
                int32_t g  = Y - ((88 * Cb + 183 * Cr) >> 8);
                int32_t b  = Y + ((454 * Cb) >> 8);
                if (r < 0) r = 0; else if (r > 255) r = 255;
                if (g < 0) g = 0; else if (g > 255) g = 255;
                if (b < 0) b = 0; else if (b > 255) b = 255;
                dst[x] = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | 0xFF000000u;
            }
        }
    }

    (void)phy_rgba;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return VMED_OK;
}

#endif /* !VITAMEDIA_HOST_ONLY */
