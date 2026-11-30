/*
  Simple DirectMedia Layer
  Copyright (C) 2026 Jonathan Taylor

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not
     be misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/
#include "SDL_internal.h"

#ifndef SDL_bel2audio_h_
#define SDL_bel2audio_h_

#include <termios.h>
#include "../SDL_sysaudio.h"

typedef enum {
    BEL2_TRANS_S16LE = 0,
    BEL2_TRANS_OPUS  = 1,
    BEL2_TRANS_SHM   = 2
} BEL2_TransportMode;

struct SDL_PrivateAudioData {
    int tty_fd;
    bool close_tty_fd;
    bool tty_raw_saved;
    struct termios orig_termios;
    Uint32 stream_id;
    Uint32 seq;
    Uint32 rx_frames;
    Uint64 pts_us;
    Uint64 next_tick_ns;
    Uint64 frame_period_ns;
    BEL2_TransportMode transport;

    Uint8 *mixbuf;
    char *wire_buf;
    size_t wire_cap;

    /* Recording APC parser scratch + decoded PCM FIFO */
    int rx_state;
    char *rx_apc;
    size_t rx_apc_len;
    size_t rx_apc_cap;
    Uint8 *rec_pcm;
    size_t rec_pcm_len;
    size_t rec_pcm_cap;

    /* Optional local POSIX SHM ring (t=s) */
    void *shm_base;
    size_t shm_len;
    Uint32 shm_ring_bytes;
    char shm_path[128];

    /* Optional runtime-loaded libopus encoder/decoder (zero compile-time dep) */
    SDL_SharedObject *opus_so;
    void *opus_enc;
    void *opus_dec;
    void *(*fn_opus_encoder_create)(Sint32 fs, int channels, int application, int *error);
    void (*fn_opus_encoder_destroy)(void *st);
    Sint32 (*fn_opus_encode)(void *st, const Sint16 *pcm, int frame_size, unsigned char *data, Sint32 max_data_bytes);
    int (*fn_opus_encoder_ctl)(void *st, int request, ...);
    void *(*fn_opus_decoder_create)(Sint32 fs, int channels, int *error);
    void (*fn_opus_decoder_destroy)(void *st);
    int (*fn_opus_decode)(void *st, const unsigned char *data, Sint32 len, Sint16 *pcm, int frame_size, int decode_fec);
};

#endif /* SDL_bel2audio_h_ */
