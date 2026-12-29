/* SPDX-License-Identifier: MIT */
#include "vitamedia/vitamedia.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void wr_bef32(uint8_t *p, float f) {
    union { float f; uint32_t u; } c;
    c.f = f;
    wr_be32(p, c.u);
}

static void test_thp_jpeg_repair(void) {
    /* Synthetic THP JPEG: SOI + SOS(len=4, 2 payload bytes) + scan(0x12, 0xFF, 0x34, 0xFF) + EOI + 0x00 pad */
    const uint8_t raw_thp[] = {
        0xFF, 0xD8,             /* SOI */
        0xFF, 0xDA, 0x00, 0x04, 0x01, 0x00, /* SOS header */
        0x12, 0xFF, 0x34, 0xFF, /* Entropy scan with unstuffed 0xFF bytes */
        0xFF, 0xD9,             /* EOI */
        0x00, 0x00              /* THP alignment padding */
    };
    uint8_t repaired[64];
    size_t len = vmed_thp_repair_jpeg(raw_thp, sizeof(raw_thp), repaired, sizeof(repaired));
    assert(len == 16u); /* 8 header + 6 stuffed scan + 2 EOI */
    assert(repaired[0] == 0xFF && repaired[1] == 0xD8);
    assert(repaired[8] == 0x12);
    assert(repaired[9] == 0xFF && repaired[10] == 0x00);
    assert(repaired[11] == 0x34);
    assert(repaired[12] == 0xFF && repaired[13] == 0x00);
    assert(repaired[14] == 0xFF && repaired[15] == 0xD9);

    /* Legal JPEG 0xFF fill bytes before SOS marker */
    const uint8_t fill_thp[] = {
        0xFF, 0xD8,
        0xFF, 0xFF, 0xDA, 0x00, 0x04, 0x01, 0x00,
        0x33, 0xFF, 0x44,
        0xFF, 0xD9
    };
    len = vmed_thp_repair_jpeg(fill_thp, sizeof(fill_thp), repaired, sizeof(repaired));
    assert(len == 15u);
    assert(repaired[10] == 0xFF && repaired[11] == 0x00);
    assert(repaired[13] == 0xFF && repaired[14] == 0xD9);

    /* Large THP frame with scattered 0xFF bytes + zero-FF run + tight capacity check */
    uint8_t big_thp[512];
    uint8_t big_out[600];
    big_thp[0] = 0xFF; big_thp[1] = 0xD8;
    big_thp[2] = 0xFF; big_thp[3] = 0xDA;
    big_thp[4] = 0x00; big_thp[5] = 0x04;
    big_thp[6] = 0x01; big_thp[7] = 0x00;
    size_t ff_count = 0u;
    for (size_t i = 8u; i < 508u; ++i) {
        if ((i % 37u) == 0u || i == 8u || i == 507u) {
            big_thp[i] = 0xFFu;
            ff_count++;
        } else {
            big_thp[i] = (uint8_t)((i * 7u) & 0x7Fu);
        }
    }
    big_thp[508] = 0xFF; big_thp[509] = 0xD9;
    big_thp[510] = 0x00; big_thp[511] = 0x00;
    size_t expect_len = 510u + ff_count;
    assert(vmed_thp_repair_jpeg(big_thp, sizeof(big_thp), big_out, expect_len) == expect_len);
    assert(vmed_thp_repair_jpeg(big_thp, sizeof(big_thp), big_out, expect_len - 1u) == 0u);
    assert(big_out[expect_len - 2u] == 0xFF && big_out[expect_len - 1u] == 0xD9);
}

static void test_thp_container_stream(void) {
    /* Build a minimal valid v1.1 THP container in memory with 2 video+audio frames */
    uint8_t buf[256];
    memset(buf, 0, sizeof(buf));
    memcpy(buf, "THP\0", 4u);
    wr_be32(buf + 4, 0x00011000u);  /* version 1.1 */
    wr_be32(buf + 8, 64u);          /* max frame bytes */
    wr_be32(buf + 12, 512u);        /* max audio samples */
    wr_bef32(buf + 16, 29.97f);     /* fps */
    wr_be32(buf + 20, 2u);          /* frame_count = 2 */
    wr_be32(buf + 24, 36u);         /* first_frame_size */
    wr_be32(buf + 32, 48u);         /* comp_info_offset */
    wr_be32(buf + 40, 100u);        /* first_frame_offset */
    wr_be32(buf + 44, 136u);        /* last_frame_offset */

    /* Component info at offset 48 (20 bytes header + 12B video + 16B audio = 48B) */
    wr_be32(buf + 48, 2u);          /* 2 components: video (0), audio (1) */
    buf[52] = 0u;
    buf[53] = 1u;
    /* Video component at 68 */
    wr_be32(buf + 68, 640u);
    wr_be32(buf + 72, 480u);
    wr_be32(buf + 76, 0u);
    /* Audio component at 80 */
    wr_be32(buf + 80, 2u);          /* stereo */
    wr_be32(buf + 84, 32000u);      /* 32 kHz */
    wr_be32(buf + 88, 1024u);
    wr_be32(buf + 92, 1u);

    /* Frame 0 at offset 100 (36 bytes): 16B header + 14B thp-jpeg + 6B audio */
    const uint8_t frame_jpg[14] = { 0xFF,0xD8, 0xFF,0xDA,0x00,0x04,0x01,0x00, 0xAA,0xFF,0xBB,0xCC, 0xFF,0xD9 };
    const uint8_t frame_aud[6]  = { 1, 2, 3, 4, 5, 6 };
    wr_be32(buf + 100, 36u); /* next frame size */
    wr_be32(buf + 104, 0u);  /* prev frame size */
    wr_be32(buf + 108, 14u); /* image size */
    wr_be32(buf + 112, 6u);  /* audio size */
    memcpy(buf + 116, frame_jpg, 14u);
    memcpy(buf + 130, frame_aud, 6u);

    /* Frame 1 at offset 136 (36 bytes) */
    wr_be32(buf + 136, 0u);
    wr_be32(buf + 140, 36u);
    wr_be32(buf + 144, 14u);
    wr_be32(buf + 148, 6u);
    memcpy(buf + 152, frame_jpg, 14u);
    memcpy(buf + 166, frame_aud, 6u);

    VmedThpInfo info;
    VmedThp *thp = vmed_thp_open_mem(buf, sizeof(buf), &info);
    assert(thp != NULL);
    assert(info.video_width == 640u && info.video_height == 480u);
    assert(info.frame_count == 2u && info.has_audio);
    assert(info.audio_channels == 2u && info.audio_sample_rate == 32000u);

    uint8_t jout[64], aout[16];
    size_t jsz = 0, asz = 0;
    assert(vmed_thp_read_frame(thp, jout, sizeof(jout), &jsz, aout, sizeof(aout), &asz) == VMED_OK);
    assert(jsz == 15u && asz == 6u && aout[5] == 6u);
    assert(vmed_thp_read_frame(thp, jout, sizeof(jout), &jsz, aout, sizeof(aout), &asz) == VMED_OK);
    assert(vmed_thp_read_frame(thp, jout, sizeof(jout), &jsz, aout, sizeof(aout), &asz) == VMED_ERR_EOF);
    assert(vmed_thp_rewind(thp) == VMED_OK);
    assert(vmed_thp_read_frame(thp, jout, sizeof(jout), &jsz, aout, sizeof(aout), &asz) == VMED_OK);

    vmed_thp_close(thp);
}

static void test_yuv_csc(void) {
    /* White in BT.601 studio range: Y=235, U=128, V=128 -> RGBA ~(255,255,255,255) */
    uint8_t y[4]  = { 235, 16, 235, 16 };
    uint8_t uv[2] = { 128, 128 };
    uint32_t rgba[4];
    vmed_nv12_to_rgba(y, uv, 2u, 2u, 2u, 2u, rgba);
    assert((rgba[0] & 0xFFu) >= 253u && ((rgba[0] >> 8) & 0xFFu) >= 253u && ((rgba[0] >> 24) == 0xFFu));
    assert((rgba[1] & 0xFFu) <= 2u   && ((rgba[1] >> 8) & 0xFFu) <= 2u   && ((rgba[1] >> 24) == 0xFFu));

    uint8_t u1[1] = { 128 }, v1[1] = { 128 };
    uint32_t rgba2[4];
    vmed_i420_to_rgba(y, u1, v1, 2u, 2u, 2u, 1u, 1u, rgba2);
    assert(memcmp(rgba, rgba2, sizeof(rgba)) == 0);

    /* Odd-width (3x2) NV12 with default uv_stride=0 -> (3+1)&~1 = 4 bytes/row */
    uint8_t y3[6]  = { 235, 16, 235, 16, 235, 16 };
    uint8_t uv3[4] = { 128, 128, 128, 128 };
    uint32_t rgba3[6];
    vmed_nv12_to_rgba(y3, uv3, 3u, 2u, 0u, 0u, rgba3);
    assert((rgba3[2] & 0xFFu) >= 253u && (rgba3[5] & 0xFFu) <= 2u);
}

int main(void) {
    test_thp_jpeg_repair();
    test_thp_container_stream();
    test_yuv_csc();
    printf("test_vitamedia: ALL PASSED\n");
    return 0;
}
