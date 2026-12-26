/* SPDX-License-Identifier: MIT */
/* VitaMedia Quickstart: Hardware SceAvPlayer MP4 playback loop */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <vitamedia/vitamedia.h>

int main(void) {
    VmedPlayerDesc desc;
    vmed_player_desc_defaults(&desc);
    desc.looping = false;

    VmedPlayer *player = vmed_player_open("ux0:data/intro.mp4", &desc);
    if (player) {
        VmedVideoFrame vf;
        VmedAudioFrame af;
        while (vmed_player_is_active(player)) {
            if (vmed_player_poll_video(player, &vf)) {
                /* Bind vf.data directly via vitamedia_vgxm.h or convert with vmed_nv12_to_rgba() */
            }
            if (vmed_player_poll_audio(player, &af)) {
                /* Push af.pcm into VitaAudio stream via vaud_stream_push_s16() */
            }
            sceKernelDelayThread(8000);
        }
        vmed_player_close(player);
    }

    sceKernelExitProcess(0);
    return 0;
}
