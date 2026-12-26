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

static bool s_avplayer_mod_loaded = false;
static bool s_jpeg_inited = false;
static uint8_t *s_jpeg_yuv_scratch = NULL;
static size_t   s_jpeg_yuv_cap = 0u;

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
 * Hardware SceJpeg MJPEG Decoder
 * ========================================================================= */

VmedResult vmed_jpeg_init(int32_t decoder_count) {
    if (s_jpeg_inited) return VMED_OK;
    if (decoder_count <= 0) decoder_count = 1;
    if (sceJpegInitMJpeg(decoder_count) < 0) return VMED_ERR_SYS;
    s_jpeg_inited = true;
    return VMED_OK;
}

void vmed_jpeg_shutdown(void) {
    if (s_jpeg_inited) {
        sceJpegFinishMJpeg();
        s_jpeg_inited = false;
    }
    free(s_jpeg_yuv_scratch);
    s_jpeg_yuv_scratch = NULL;
    s_jpeg_yuv_cap = 0u;
}

VmedResult vmed_jpeg_get_info(const void *jpeg_bytes, size_t jpeg_size, VmedJpegInfo *out_info) {
    if (!jpeg_bytes || jpeg_size == 0u || !out_info) return VMED_ERR_INVALID_ARG;
    SceJpegOutputInfo ji;
    memset(&ji, 0, sizeof(ji));
    if (sceJpegGetOutputInfo((const SceUInt8 *)jpeg_bytes, (SceSize)jpeg_size, 0, 0, &ji) < 0) {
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

    SceJpegOutputInfo ji;
    memset(&ji, 0, sizeof(ji));
    if (sceJpegGetOutputInfo((const SceUInt8 *)jpeg_bytes, (SceSize)jpeg_size, 0, 0, &ji) < 0) {
        return VMED_ERR_FORMAT;
    }
    size_t rgba_need = (size_t)ji.width * ji.height * 4u;
    if (out_rgba_bytes < rgba_need) return VMED_ERR_OUT_OF_MEMORY;

    size_t yuv_need = ji.outputSize > 0u ? (size_t)ji.outputSize : (rgba_need);
    if (yuv_need > s_jpeg_yuv_cap) {
        uint8_t *nb = (uint8_t *)realloc(s_jpeg_yuv_scratch, yuv_need);
        if (!nb) return VMED_ERR_OUT_OF_MEMORY;
        s_jpeg_yuv_scratch = nb;
        s_jpeg_yuv_cap     = yuv_need;
    }

    int dec_ret = sceJpegDecodeMJpegYCbCr((const SceUInt8 *)jpeg_bytes, (SceSize)jpeg_size,
                                          0, s_jpeg_yuv_scratch, (SceSize)yuv_need, NULL, 0u);
    if (dec_ret < 0) return VMED_ERR_FORMAT;

    int csc_ret = sceJpegMJpegCsc((SceUInt8 *)out_rgba, s_jpeg_yuv_scratch,
                                  (SceSize)yuv_need, (SceInt32)ji.width, 0, ji.colorSpace);
    if (csc_ret < 0) return VMED_ERR_SYS;

    if (out_w) *out_w = ji.width;
    if (out_h) *out_h = ji.height;
    return VMED_OK;
}

#endif /* !VITAMEDIA_HOST_ONLY */
