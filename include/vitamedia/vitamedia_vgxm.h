/* SPDX-License-Identifier: MIT */
/* Optional header-only zero-copy VitaMedia -> VitaGXM NV12 (YUV420P2) texture bridge. */
#ifndef VITAMEDIA_VGXM_H
#define VITAMEDIA_VGXM_H

#include "vitamedia.h"
#include <vitagxm/vitagxm.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    VgxmTexture *tex;
    uint32_t     width;
    uint32_t     height;
    bool         bt709;
} VmedVgxmBridge;

static inline void vmed_vgxm_bridge_init(VmedVgxmBridge *bridge) {
    if (bridge) memset(bridge, 0, sizeof(*bridge));
}

static inline void vmed_vgxm_bridge_destroy(VmedVgxmBridge *bridge) {
    if (!bridge) return;
    if (bridge->tex) {
        vgxm_texture_destroy(bridge->tex);
        bridge->tex = NULL;
    }
    bridge->width = 0u;
    bridge->height = 0u;
}

/**
 * Wrap or repoint a zero-copy hardware-CSC VgxmTexture to `frame->data` (NV12 / YUV420P2).
 * `frame->data` must reside in GPU-mapped memory (e.g. allocated via VmedPlayerDesc.frame_alloc
 * using sceGxmMapMemory or vgxm_buffer_create).
 */
static inline const VgxmTexture *vmed_vgxm_bridge_update(VmedVgxmBridge *bridge,
                                                         const VmedVideoFrame *frame,
                                                         bool bt709) {
    if (!bridge || !frame || !frame->data || frame->format != VMED_PIXFMT_NV12) return NULL;
    if (frame->width == 0u || frame->height == 0u) return NULL;

    if (bridge->tex && bridge->width == frame->width && bridge->height == frame->height &&
        bridge->bt709 == bt709) {
        vgxm_texture_set_external_data(bridge->tex, (void *)frame->data);
        return bridge->tex;
    }

    vmed_vgxm_bridge_destroy(bridge);
    VgxmTextureDesc td;
    memset(&td, 0, sizeof(td));
    td.width      = frame->width;
    td.height     = frame->height;
    td.mip_levels = 1u;
    td.format     = bt709 ? VGXM_TEX_YUV420P2_BT709 : VGXM_TEX_YUV420P2_BT601;
    td.domain     = VGXM_MEM_LPDDR;
    td.swizzled   = false;
    td.min_filter = VGXM_FILTER_LINEAR;
    td.mag_filter = VGXM_FILTER_LINEAR;
    td.wrap_u     = VGXM_WRAP_CLAMP;
    td.wrap_v     = VGXM_WRAP_CLAMP;

    bridge->tex = vgxm_texture_wrap_external(&td, (void *)frame->data);
    if (!bridge->tex) return NULL;
    bridge->width  = frame->width;
    bridge->height = frame->height;
    bridge->bt709  = bt709;
    return bridge->tex;
}

#ifdef __cplusplus
}
#endif

#endif /* VITAMEDIA_VGXM_H */
