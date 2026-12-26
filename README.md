# VitaMedia

Clean-room, MIT-licensed PS Vita hardware media library wrapping **`SceAvPlayer`** (H.264/MP4), **`SceJpeg`** (hardware MJPEG/JPEG), and **GameCube/Wii `.THP`** containers, with an optional header-only zero-copy **`VitaGXM` NV12 (`YUV420P2`)** texture bridge.

## Features
- **Hardware MP4 / H.264 Player (`SceAvPlayer`)**: Auto-loads `SCE_SYSMODULE_AVPLAYER`, supports custom GPU-mappable frame allocators (for zero-copy `SceGxm` display), play/pause/seek/loop controls, and PCM16 audio frame polling ready for `VitaAudio`.
- **Zero-Copy `VitaGXM` Bridge ([vitamedia_vgxm.h](include/vitamedia/vitamedia_vgxm.h))**: Header-only bridge wrapping NV12 video frames via `vgxm_texture_wrap_external` / `vgxm_texture_set_external_data` with hardware BT.601 / BT.709 CSC — zero CPU copies and zero hard dependency on `VitaGXM` if unused.
- **Hardware JPEG / MJPEG (`SceJpeg`)**: Single-call `vmed_jpeg_decode_rgba()` using Vita's hardware MJPEG silicon + CSC.
- **GameCube / Wii `.THP` Container & JPEG Repair**: Streams `.THP` video + DSP-ADPCM audio chunks from disk or memory and automatically restores missing JPEG `0xFF 0x00` scan byte-stuffing so `.THP` frames decode directly on Vita's `SceJpeg` hardware.
- **Portable BT.601 YUV420 (NV12 / I420) → RGBA8888 Converter**: Useful for thumbnails, host unit tests, or non-YUV renderers.

## Building (VitaSDK)
```bash
cmake -B build \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
cmake --install build --prefix "$VITASDK/arm-vita-eabi"
```

## License
MIT — see [LICENSE](LICENSE).
