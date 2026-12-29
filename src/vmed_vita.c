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
VmedResult  vmed_jpeg_decode_yuv_gxm(const void *jpeg_bytes, size_t jpeg_size,
                                     struct SceGxmTexture *out_tex,
                                     uint32_t *out_w, uint32_t *out_h) {
    (void)jpeg_bytes; (void)jpeg_size; (void)out_tex; (void)out_w; (void)out_h;
    return VMED_ERR_UNSUPPORTED;
}

#else /* PS Vita Hardware Backend (SceAvPlayer + SceJpeg) */

#include <psp2/avplayer.h>
#include <psp2/gxm.h>
#include <psp2/jpeg.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#define VMED_MAX_MEMBLOCKS 16u

typedef struct {
    bool      used;
    SceUID    uid;
    void     *base;
} VmedMemBlock;

struct VmedPlayer {
    SceAvPlayerHandle    handle;
    VmedPlayerDesc       desc;
    VmedMemBlock         blocks[VMED_MAX_MEMBLOCKS];
    SceKernelLwMutexWork blocks_mtx;
    bool                 blocks_mtx_ok;
};

static bool                 s_avplayer_mod_loaded = false;
static bool                 s_jpeg_inited = false;
static SceUID               s_jpeg_phy_uid = -1;
static uint8_t             *s_jpeg_phy_base = NULL;
static size_t               s_jpeg_phy_size = 0u;
static bool                 s_jpeg_phy_gxm_mapped = false;
static int                  s_jpeg_info_fmt = -1; /* Cached working format (-1 or 0) */
static SceKernelLwMutexWork s_jpeg_mtx;
static int32_t              s_jpeg_mtx_state = 0; /* 0=uninit, 1=initing, 2=ready */

static bool vmed_jpeg_lock(void) {
    int32_t st = __atomic_load_n(&s_jpeg_mtx_state, __ATOMIC_ACQUIRE);
    if (st != 2) {
        int32_t expected = 0;
        if (__atomic_compare_exchange_n(&s_jpeg_mtx_state, &expected, 1,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (sceKernelCreateLwMutex(&s_jpeg_mtx, "VmedJpegMtx", 0, 0, NULL) < 0) {
                __atomic_store_n(&s_jpeg_mtx_state, 0, __ATOMIC_RELEASE);
                return false;
            }
            __atomic_store_n(&s_jpeg_mtx_state, 2, __ATOMIC_RELEASE);
        } else {
            while (__atomic_load_n(&s_jpeg_mtx_state, __ATOMIC_ACQUIRE) == 1) {
                sceKernelDelayThread(100);
            }
            if (__atomic_load_n(&s_jpeg_mtx_state, __ATOMIC_ACQUIRE) != 2) return false;
        }
    }
    sceKernelLockLwMutex(&s_jpeg_mtx, 1, NULL);
    return true;
}

static void vmed_jpeg_unlock(void) {
    sceKernelUnlockLwMutex(&s_jpeg_mtx, 1);
}

static void *vmed_default_alloc(void *arg, uint32_t align, uint32_t size) {
    (void)arg;
    size_t a = 16u;
    while (a < (size_t)align && a < (1u << 20)) a <<= 1;
    if (size == 0u) size = 16u;
    void *raw = malloc((size_t)size + a + sizeof(void *));
    if (!raw) return NULL;
    uintptr_t addr = ((uintptr_t)raw + sizeof(void *) + (a - 1u)) & ~(uintptr_t)(a - 1u);
    ((void **)addr)[-1] = raw;
    return (void *)addr;
}

static void vmed_default_free(void *arg, void *ptr) {
    (void)arg;
    if (!ptr) return;
    free(((void **)ptr)[-1]);
}

static void *vmed_frame_alloc(void *arg, uint32_t align, uint32_t size) {
    VmedPlayer *p = (VmedPlayer *)arg;
    if (p && p->desc.frame_alloc) {
        return p->desc.frame_alloc(p->desc.alloc_user, align, size);
    }
    /* SceAvPlayer hardware H.264 decoder requires physically contiguous uncached buffers
     * (1 MiB aligned USER_MAIN_PHYCONT_NC_RW, with 256 KiB aligned USER_CDRAM_RW fallback). */
    if (size > UINT32_MAX - 0xFFFFFu) return NULL;
    uint32_t phy_sz = (size + 0xFFFFFu) & ~0xFFFFFu;
    if (phy_sz == 0u) phy_sz = 0x100000u;
    SceUID uid = sceKernelAllocMemBlock("VmedFrame",
                                        SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,
                                        phy_sz, NULL);
    if (uid < 0) {
        if (size > UINT32_MAX - 0x3FFFFu) return NULL;
        uint32_t cd_sz = (size + 0x3FFFFu) & ~0x3FFFFu;
        if (cd_sz == 0u) cd_sz = 0x40000u;
        uid = sceKernelAllocMemBlock("VmedFrame",
                                     SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                     cd_sz, NULL);
    }
    if (uid < 0) return NULL;
    void *base = NULL;
    if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }
    if (p) {
        if (p->blocks_mtx_ok) sceKernelLockLwMutex(&p->blocks_mtx, 1, NULL);
        for (uint32_t i = 0; i < VMED_MAX_MEMBLOCKS; ++i) {
            if (!p->blocks[i].used) {
                p->blocks[i].used = true;
                p->blocks[i].uid  = uid;
                p->blocks[i].base = base;
                break;
            }
        }
        if (p->blocks_mtx_ok) sceKernelUnlockLwMutex(&p->blocks_mtx, 1);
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
    SceUID uid = -1;
    if (p) {
        if (p->blocks_mtx_ok) sceKernelLockLwMutex(&p->blocks_mtx, 1, NULL);
        for (uint32_t i = 0; i < VMED_MAX_MEMBLOCKS; ++i) {
            if (p->blocks[i].used && p->blocks[i].base == ptr) {
                uid = p->blocks[i].uid;
                p->blocks[i].used = false;
                p->blocks[i].base = NULL;
                p->blocks[i].uid  = -1;
                break;
            }
        }
        if (p->blocks_mtx_ok) sceKernelUnlockLwMutex(&p->blocks_mtx, 1);
    }
    if (uid < 0) {
        /* Fallback when >16 blocks are simultaneously live */
        uid = sceKernelFindMemBlockByAddr(ptr, 0);
    }
    if (uid >= 0) {
        sceKernelFreeMemBlock(uid);
    }
}

VmedPlayer *vmed_player_open(const char *path, const VmedPlayerDesc *desc) {
    if (!path) return NULL;
    if (!s_avplayer_mod_loaded) {
        if (sceSysmoduleIsLoaded(SCE_SYSMODULE_AVCDEC) != SCE_SYSMODULE_LOADED) {
            sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
        }
        if (sceSysmoduleIsLoaded(SCE_SYSMODULE_AUDIOCODEC) != SCE_SYSMODULE_LOADED) {
            sceSysmoduleLoadModule(SCE_SYSMODULE_AUDIOCODEC);
        }
        if (sceSysmoduleIsLoaded(SCE_SYSMODULE_AVPLAYER) != SCE_SYSMODULE_LOADED) {
            if (sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER) < 0) return NULL;
        }
        s_avplayer_mod_loaded = true;
    }

    VmedPlayer *p = (VmedPlayer *)calloc(1u, sizeof(VmedPlayer));
    if (!p) return NULL;
    if (sceKernelCreateLwMutex(&p->blocks_mtx, "VmedBlkMtx", 0, 0, NULL) < 0) {
        free(p);
        return NULL;
    }
    p->blocks_mtx_ok = true;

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

    /* Note: SceAvPlayerHandle is a pointer in Vita user RAM (0x81xxxxxx -> bit 31 set,
     * which appears negative as signed SceAvPlayerHandle/int); 0 indicates failure. */
    p->handle = sceAvPlayerInit(&init);
    if (p->handle == 0) {
        vmed_player_close(p);
        return NULL;
    }

    if (sceAvPlayerAddSource(p->handle, path) < 0) {
        vmed_player_close(p);
        return NULL;
    }

    if (p->desc.looping) {
        sceAvPlayerSetLooping(p->handle, SCE_TRUE);
    }
    return p;
}

void vmed_player_close(VmedPlayer *player) {
    if (!player) return;
    if (player->handle != 0) {
        sceAvPlayerStop(player->handle);
        sceAvPlayerClose(player->handle);
        player->handle = 0;
    }
    if (player->blocks_mtx_ok) sceKernelLockLwMutex(&player->blocks_mtx, 1, NULL);
    for (uint32_t i = 0; i < VMED_MAX_MEMBLOCKS; ++i) {
        if (player->blocks[i].used) {
            sceKernelFreeMemBlock(player->blocks[i].uid);
            player->blocks[i].used = false;
            player->blocks[i].base = NULL;
            player->blocks[i].uid  = -1;
        }
    }
    if (player->blocks_mtx_ok) {
        sceKernelUnlockLwMutex(&player->blocks_mtx, 1);
        sceKernelDeleteLwMutex(&player->blocks_mtx);
        player->blocks_mtx_ok = false;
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

static void vmed_jpeg_free_phycont_locked(void) {
    if (s_jpeg_phy_gxm_mapped && s_jpeg_phy_base) {
        sceGxmUnmapMemory(s_jpeg_phy_base);
        s_jpeg_phy_gxm_mapped = false;
    }
    if (s_jpeg_phy_uid >= 0) {
        sceKernelFreeMemBlock(s_jpeg_phy_uid);
        s_jpeg_phy_uid  = -1;
        s_jpeg_phy_base = NULL;
        s_jpeg_phy_size = 0u;
    }
}

static bool vmed_jpeg_ensure_gxm_mapped_locked(void) {
    if (!s_jpeg_phy_base || s_jpeg_phy_size == 0u) return false;
    if (s_jpeg_phy_gxm_mapped) return true;
    if (sceGxmMapMemory(s_jpeg_phy_base, (SceSize)s_jpeg_phy_size, SCE_GXM_MEMORY_ATTRIB_READ) < 0) {
        return false;
    }
    s_jpeg_phy_gxm_mapped = true;
    return true;
}

/* Single-call cached sceJpegGetOutputInfo helper (eliminates duplicate query per frame) */
static bool vmed_jpeg_query_info_locked(const uint8_t *phy_in, size_t jpeg_size, SceJpegOutputInfo *ji) {
    memset(ji, 0, sizeof(*ji));
    int rc = sceJpegGetOutputInfo(phy_in, (SceSize)jpeg_size, s_jpeg_info_fmt, 0, ji);
    if (rc >= 0 && ji->width > 0u && ji->height > 0u) {
        return true;
    }
    int alt = (s_jpeg_info_fmt == -1) ? 0 : -1;
    memset(ji, 0, sizeof(*ji));
    rc = sceJpegGetOutputInfo(phy_in, (SceSize)jpeg_size, alt, 0, ji);
    if (rc >= 0 && ji->width > 0u && ji->height > 0u) {
        s_jpeg_info_fmt = alt;
        return true;
    }
    return false;
}

static bool vmed_jpeg_ensure_phycont_locked(size_t need_bytes) {
    /* SceJpeg hardware DMA requires physically contiguous memory (1 MiB multiple). */
    if (need_bytes > SIZE_MAX - 0xFFFFFu) return false;
    size_t aligned = (need_bytes + 0xFFFFFu) & ~(size_t)0xFFFFFu;
    if (aligned < 4u * 1024u * 1024u) aligned = 4u * 1024u * 1024u;
    if (s_jpeg_phy_base && s_jpeg_phy_size >= aligned) return true;

    vmed_jpeg_free_phycont_locked();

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

static VmedResult vmed_jpeg_init_locked(int32_t decoder_count) {
    if (s_jpeg_inited) return VMED_OK;
    if (decoder_count <= 0) decoder_count = 1;
    if (!vmed_jpeg_ensure_phycont_locked(4u * 1024u * 1024u)) return VMED_ERR_OUT_OF_MEMORY;
    SceJpegMJpegInitParam param;
    param.size         = sizeof(param);
    param.decoderCount = decoder_count;
    param.options      = 1; /* LPDDR2 physically contiguous memory */
    int rc = sceJpegInitMJpegWithParam(&param);
    if (rc < 0) {
        rc = sceJpegInitMJpeg(decoder_count);
        if (rc < 0) {
            vmed_jpeg_free_phycont_locked();
            return VMED_ERR_SYS;
        }
    }
    s_jpeg_inited = true;
    return VMED_OK;
}

VmedResult vmed_jpeg_init(int32_t decoder_count) {
    if (!vmed_jpeg_lock()) return VMED_ERR_SYS;
    VmedResult r = vmed_jpeg_init_locked(decoder_count);
    vmed_jpeg_unlock();
    return r;
}

void vmed_jpeg_shutdown(void) {
    if (!vmed_jpeg_lock()) return;
    if (s_jpeg_inited) {
        sceJpegFinishMJpeg();
        s_jpeg_inited = false;
    }
    vmed_jpeg_free_phycont_locked();
    vmed_jpeg_unlock();
}

VmedResult vmed_jpeg_get_info(const void *jpeg_bytes, size_t jpeg_size, VmedJpegInfo *out_info) {
    if (!jpeg_bytes || jpeg_size == 0u || !out_info) return VMED_ERR_INVALID_ARG;
    if (jpeg_size > SIZE_MAX - 64u) return VMED_ERR_OUT_OF_MEMORY;
    if (!vmed_jpeg_lock()) return VMED_ERR_SYS;
    if (!s_jpeg_inited) {
        vmed_jpeg_unlock();
        return VMED_ERR_STATE;
    }
    if (!vmed_jpeg_ensure_phycont_locked(jpeg_size + 64u)) {
        vmed_jpeg_unlock();
        return VMED_ERR_OUT_OF_MEMORY;
    }
    memcpy(s_jpeg_phy_base, jpeg_bytes, jpeg_size);

    SceJpegOutputInfo ji;
    memset(&ji, 0, sizeof(ji));
    int rc = sceJpegGetOutputInfo(s_jpeg_phy_base, (SceSize)jpeg_size, 0, 0, &ji);
    vmed_jpeg_unlock();
    if (rc < 0) {
        return VMED_ERR_FORMAT;
    }
    out_info->width        = ji.width;
    out_info->height       = ji.height;
    out_info->output_bytes = ji.outputSize;
    out_info->color_space  = ji.colorSpace;
    return VMED_OK;
}

#ifdef __ARM_NEON
static inline void neon_jpeg_ycbcr_8px(uint8x8_t y8, uint8x8_t u8, uint8x8_t v8, uint8_t *dst) {
    int16x8_t y16 = vreinterpretq_s16_u16(vmovl_u8(y8));
    int16x8_t cb  = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), vdupq_n_s16(128));
    int16x8_t cr  = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), vdupq_n_s16(128));

    int32x4_t y_lo  = vshll_n_s16(vget_low_s16(y16), 8);
    int32x4_t y_hi  = vshll_n_s16(vget_high_s16(y16), 8);
    int16x4_t cb_lo = vget_low_s16(cb), cb_hi = vget_high_s16(cb);
    int16x4_t cr_lo = vget_low_s16(cr), cr_hi = vget_high_s16(cr);

    int32x4_t r_lo = vmlal_n_s16(y_lo, cr_lo, 359);
    int32x4_t r_hi = vmlal_n_s16(y_hi, cr_hi, 359);
    int32x4_t g_lo = vmlal_n_s16(vmlal_n_s16(y_lo, cb_lo, -88), cr_lo, -183);
    int32x4_t g_hi = vmlal_n_s16(vmlal_n_s16(y_hi, cb_hi, -88), cr_hi, -183);
    int32x4_t b_lo = vmlal_n_s16(y_lo, cb_lo, 454);
    int32x4_t b_hi = vmlal_n_s16(y_hi, cb_hi, 454);

    uint8x8x4_t rgba;
    rgba.val[0] = vqmovun_s16(vcombine_s16(vshrn_n_s32(r_lo, 8), vshrn_n_s32(r_hi, 8)));
    rgba.val[1] = vqmovun_s16(vcombine_s16(vshrn_n_s32(g_lo, 8), vshrn_n_s32(g_hi, 8)));
    rgba.val[2] = vqmovun_s16(vcombine_s16(vshrn_n_s32(b_lo, 8), vshrn_n_s32(b_hi, 8)));
    rgba.val[3] = vdup_n_u8(255u);
    vst4_u8(dst, rgba);
}
#endif

VmedResult vmed_jpeg_decode_rgba(const void *jpeg_bytes, size_t jpeg_size,
                                 uint32_t *out_rgba, size_t out_rgba_bytes,
                                 uint32_t *out_w, uint32_t *out_h) {
    if (!jpeg_bytes || jpeg_size == 0u || !out_rgba) return VMED_ERR_INVALID_ARG;
    if (jpeg_size > SIZE_MAX - 512u) return VMED_ERR_OUT_OF_MEMORY;

    if (!vmed_jpeg_lock()) return VMED_ERR_SYS;
    if (!s_jpeg_inited) {
        VmedResult ir = vmed_jpeg_init_locked(1);
        if (ir != VMED_OK) {
            vmed_jpeg_unlock();
            return ir;
        }
    }

    size_t in_aligned = (jpeg_size + 255u) & ~(size_t)255u;
    if (!vmed_jpeg_ensure_phycont_locked(in_aligned + 256u)) {
        vmed_jpeg_unlock();
        return VMED_ERR_OUT_OF_MEMORY;
    }
    memcpy(s_jpeg_phy_base, jpeg_bytes, jpeg_size);

    /* Single-call cached YCbCr output info query (eliminates duplicate sceJpegGetOutputInfo per frame) */
    SceJpegOutputInfo ji;
    if (!vmed_jpeg_query_info_locked(s_jpeg_phy_base, jpeg_size, &ji)) {
        vmed_jpeg_unlock();
        return VMED_ERR_FORMAT;
    }

    if ((uint64_t)ji.width * (uint64_t)ji.height > (uint64_t)(SIZE_MAX / 4u)) {
        vmed_jpeg_unlock();
        return VMED_ERR_FORMAT;
    }
    size_t rgba_need = (size_t)ji.width * (size_t)ji.height * 4u;
    if (out_rgba_bytes < rgba_need) {
        vmed_jpeg_unlock();
        return VMED_ERR_OUT_OF_MEMORY;
    }

    size_t yuv_need  = ji.outputSize > 0u ? (size_t)ji.outputSize : rgba_need;
    size_t work_need = ji.unk_0xc > 0u ? (size_t)ji.unk_0xc : (256u * 1024u);
    if (yuv_need > SIZE_MAX - 255u || work_need > SIZE_MAX - 255u) {
        vmed_jpeg_unlock();
        return VMED_ERR_OUT_OF_MEMORY;
    }
    size_t yuv_aligned  = (yuv_need + 255u) & ~(size_t)255u;
    size_t work_aligned = (work_need + 255u) & ~(size_t)255u;
    if (yuv_aligned > SIZE_MAX - in_aligned || work_aligned > SIZE_MAX - (in_aligned + yuv_aligned)) {
        vmed_jpeg_unlock();
        return VMED_ERR_OUT_OF_MEMORY;
    }
    size_t total_need = in_aligned + yuv_aligned + work_aligned;
    if (total_need > s_jpeg_phy_size) {
        if (!vmed_jpeg_ensure_phycont_locked(total_need)) {
            vmed_jpeg_unlock();
            return VMED_ERR_OUT_OF_MEMORY;
        }
        memcpy(s_jpeg_phy_base, jpeg_bytes, jpeg_size);
    }

    uint8_t *phy_in   = s_jpeg_phy_base;
    uint8_t *phy_yuv  = phy_in + in_aligned;
    uint8_t *phy_work = phy_yuv + yuv_aligned;

    /* Note: VitaSDK <psp2/jpeg.h> misplaces `mode` at arg 3; real SceJpeg ABI is
     * (pJpeg, isize, pYCbCr, osize, decodeMode, pCoefBuffer, coefBufferSize). */
    typedef int (*VmedJpegDecodeYCbCrFn)(const SceUInt8 *, SceSize, SceUInt8 *, SceSize,
                                         SceInt32, void *, SceSize);
    VmedJpegDecodeYCbCrFn dec_fn = (VmedJpegDecodeYCbCrFn)(uintptr_t)&sceJpegDecodeMJpegYCbCr;
    int dec_ret = dec_fn(phy_in, (SceSize)jpeg_size,
                         phy_yuv, (SceSize)yuv_need,
                         0, phy_work, (SceSize)work_need);
    if (dec_ret < 0) {
        vmed_jpeg_unlock();
        return VMED_ERR_FORMAT;
    }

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
        if ((uint64_t)y_stride * (uint64_t)h > (uint64_t)yuv_need) {
            vmed_jpeg_unlock();
            return VMED_ERR_FORMAT;
        }
        for (uint32_t y = 0u; y < h; ++y) {
            const uint8_t *yr = y_plane + (size_t)y * y_stride;
            uint32_t *dst = out_rgba + (size_t)y * w;
            uint32_t x = 0u;
#ifdef __ARM_NEON
            for (; x + 8u <= w; x += 8u) {
                uint8x8_t g8 = vld1_u8(yr + x);
                uint8x8x4_t rgba;
                rgba.val[0] = g8;
                rgba.val[1] = g8;
                rgba.val[2] = g8;
                rgba.val[3] = vdup_n_u8(255u);
                vst4_u8((uint8_t *)(dst + x), rgba);
            }
#endif
            for (; x < w; ++x) {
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

        uint64_t y_bytes = (uint64_t)y_stride * (uint64_t)y_rows;
        uint64_t u_bytes = (uint64_t)u_stride * (uint64_t)u_rows;
        uint64_t v_bytes = (uint64_t)v_stride * (uint64_t)ch;
        if (y_bytes > (uint64_t)yuv_need ||
            u_bytes > (uint64_t)yuv_need - y_bytes ||
            v_bytes > (uint64_t)yuv_need - y_bytes - u_bytes) {
            vmed_jpeg_unlock();
            return VMED_ERR_FORMAT;
        }

        const uint8_t *u_plane = y_plane + (size_t)y_bytes;
        const uint8_t *v_plane = u_plane + (size_t)u_bytes;

        for (uint32_t y = 0u; y < h; ++y) {
            uint32_t cy = (v_sub == 1u) ? y : ((v_sub == 2u) ? (y >> 1) : (y / v_sub));
            const uint8_t *yr = y_plane + (size_t)y * y_stride;
            const uint8_t *ur = u_plane + (size_t)cy * u_stride;
            const uint8_t *vr = v_plane + (size_t)cy * v_stride;
            uint32_t *dst = out_rgba + (size_t)y * w;
            uint32_t x = 0u;
#ifdef __ARM_NEON
            if (h_sub == 1u) {
                for (; x + 8u <= w; x += 8u) {
                    neon_jpeg_ycbcr_8px(vld1_u8(yr + x), vld1_u8(ur + x), vld1_u8(vr + x),
                                        (uint8_t *)(dst + x));
                }
            } else if (h_sub == 2u) {
                for (; x + 8u <= w; x += 8u) {
                    uint8x8_t y8 = vld1_u8(yr + x);
                    uint32_t u4, v4;
                    memcpy(&u4, ur + (x >> 1), 4u);
                    memcpy(&v4, vr + (x >> 1), 4u);
                    uint8x8_t uh = vreinterpret_u8_u32(vdup_n_u32(u4));
                    uint8x8_t vh = vreinterpret_u8_u32(vdup_n_u32(v4));
                    neon_jpeg_ycbcr_8px(y8, vzip_u8(uh, uh).val[0], vzip_u8(vh, vh).val[0],
                                        (uint8_t *)(dst + x));
                }
            }
#endif
            for (; x < w; ++x) {
                uint32_t cx = (h_sub == 1u) ? x : ((h_sub == 2u) ? (x >> 1) : (x / h_sub));
                int32_t Y  = (int32_t)yr[x];
                int32_t Cb = (int32_t)ur[cx] - 128;
                int32_t Cr = (int32_t)vr[cx] - 128;
                int32_t r  = Y + ((359 * Cr) >> 8);
                int32_t g  = Y + ((-88 * Cb - 183 * Cr) >> 8);
                int32_t b  = Y + ((454 * Cb) >> 8);
                if (r < 0) r = 0; else if (r > 255) r = 255;
                if (g < 0) g = 0; else if (g > 255) g = 255;
                if (b < 0) b = 0; else if (b > 255) b = 255;
                dst[x] = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | 0xFF000000u;
            }
        }
    }

    vmed_jpeg_unlock();
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return VMED_OK;
}

VmedResult vmed_jpeg_decode_yuv_gxm(const void *jpeg_bytes, size_t jpeg_size,
                                    struct SceGxmTexture *out_tex,
                                    uint32_t *out_w, uint32_t *out_h) {
    if (!jpeg_bytes || jpeg_size == 0u || !out_tex) return VMED_ERR_INVALID_ARG;
    if (jpeg_size > SIZE_MAX - 512u) return VMED_ERR_OUT_OF_MEMORY;

    if (!vmed_jpeg_lock()) return VMED_ERR_SYS;
    if (!s_jpeg_inited) {
        VmedResult ir = vmed_jpeg_init_locked(1);
        if (ir != VMED_OK) {
            vmed_jpeg_unlock();
            return ir;
        }
    }

    size_t in_aligned = (jpeg_size + 255u) & ~(size_t)255u;
    if (!vmed_jpeg_ensure_phycont_locked(in_aligned + 256u)) {
        vmed_jpeg_unlock();
        return VMED_ERR_OUT_OF_MEMORY;
    }
    memcpy(s_jpeg_phy_base, jpeg_bytes, jpeg_size);

    SceJpegOutputInfo ji;
    if (!vmed_jpeg_query_info_locked(s_jpeg_phy_base, jpeg_size, &ji)) {
        vmed_jpeg_unlock();
        return VMED_ERR_FORMAT;
    }

    uint32_t cs_type = ((uint32_t)ji.colorSpace >> 16) & 0xFFu;
    uint32_t h_sub   = ((uint32_t)ji.colorSpace >> 8) & 0xFFu;
    uint32_t v_sub   = ((uint32_t)ji.colorSpace) & 0xFFu;
    if (h_sub == 0u || h_sub > 4u) h_sub = 2u;
    if (v_sub == 0u || v_sub > 4u) v_sub = 2u;
    /* Hardware YUV420P3 texture requires 4:2:0 planar YCbCr */
    if (cs_type == 1u || h_sub != 2u || v_sub != 2u) {
        vmed_jpeg_unlock();
        return VMED_ERR_UNSUPPORTED;
    }

    size_t yuv_need  = ji.outputSize > 0u ? (size_t)ji.outputSize : ((size_t)ji.width * (size_t)ji.height * 3u / 2u);
    size_t work_need = ji.unk_0xc > 0u ? (size_t)ji.unk_0xc : (256u * 1024u);
    if (yuv_need > SIZE_MAX - 255u || work_need > SIZE_MAX - 255u) {
        vmed_jpeg_unlock();
        return VMED_ERR_OUT_OF_MEMORY;
    }
    size_t yuv_aligned  = (yuv_need + 255u) & ~(size_t)255u;
    size_t work_aligned = (work_need + 255u) & ~(size_t)255u;
    if (yuv_aligned > SIZE_MAX - in_aligned || work_aligned > SIZE_MAX - (in_aligned + yuv_aligned)) {
        vmed_jpeg_unlock();
        return VMED_ERR_OUT_OF_MEMORY;
    }
    size_t total_need = in_aligned + yuv_aligned + work_aligned;
    if (total_need > s_jpeg_phy_size) {
        if (!vmed_jpeg_ensure_phycont_locked(total_need)) {
            vmed_jpeg_unlock();
            return VMED_ERR_OUT_OF_MEMORY;
        }
        memcpy(s_jpeg_phy_base, jpeg_bytes, jpeg_size);
    }

    if (!vmed_jpeg_ensure_gxm_mapped_locked()) {
        vmed_jpeg_unlock();
        return VMED_ERR_SYS;
    }

    uint8_t *phy_in   = s_jpeg_phy_base;
    uint8_t *phy_yuv  = phy_in + in_aligned;
    uint8_t *phy_work = phy_yuv + yuv_aligned;

    typedef int (*VmedJpegDecodeYCbCrFn)(const SceUInt8 *, SceSize, SceUInt8 *, SceSize,
                                         SceInt32, void *, SceSize);
    VmedJpegDecodeYCbCrFn dec_fn = (VmedJpegDecodeYCbCrFn)(uintptr_t)&sceJpegDecodeMJpegYCbCr;
    int dec_ret = dec_fn(phy_in, (SceSize)jpeg_size,
                         phy_yuv, (SceSize)yuv_need,
                         0, phy_work, (SceSize)work_need);
    if (dec_ret < 0) {
        vmed_jpeg_unlock();
        return VMED_ERR_FORMAT;
    }

    uint32_t tex_w = (ji.pitch[0].x >= ji.width)  ? ji.pitch[0].x : ji.width;
    uint32_t tex_h = (ji.pitch[0].y >= ji.height) ? ji.pitch[0].y : ji.height;
    int gxm_rc = sceGxmTextureInitLinear(out_tex, phy_yuv,
                                         SCE_GXM_TEXTURE_FORMAT_YUV420P3_CSC0,
                                         tex_w, tex_h, 0);
    if (gxm_rc < 0) {
        vmed_jpeg_unlock();
        return VMED_ERR_SYS;
    }

    vmed_jpeg_unlock();
    if (out_w) *out_w = ji.width;
    if (out_h) *out_h = ji.height;
    return VMED_OK;
}

#endif /* !VITAMEDIA_HOST_ONLY */
