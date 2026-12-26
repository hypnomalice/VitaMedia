# Changelog

## 1.0.0 — Initial Release
- Hardware `SceAvPlayer` MP4/H.264 player wrapper with custom GPU-mappable frame allocator hooks and PCM16 audio polling.
- Hardware `SceJpeg` MJPEG decoder wrapper (`vmed_jpeg_get_info` / `vmed_jpeg_decode_rgba`).
- Nintendo GameCube/Wii `.THP` container parser (file & memory) with automatic `0xFF 0x00` scan byte-stuffing repair for hardware JPEG decoding.
- Optional header-only `vitamedia_vgxm.h` zero-copy `VGXM_TEX_YUV420P2_BT601/BT709` bridge.
- Portable BT.601 NV12 & I420 → RGBA8888 converter and host unit tests (`-DVITAMEDIA_HOST_ONLY`).
