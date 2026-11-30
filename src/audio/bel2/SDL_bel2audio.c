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

#ifdef SDL_AUDIO_DRIVER_BEL2

/*
 * BEL2 (ESC _ A ... ESC \) Terminal Audio Driver for SDL3.
 * Spec: https://github.com/visionik/bel2
 *
 * Transport selection (SDL_BEL2_TRANSPORT=auto|shm|opus|s16le):
 *   - Local host (no SSH_CONNECTION/SSH_TTY): zero-copy POSIX SHM ring (t=s).
 *   - Remote / SSH: runtime dlopen("libopus") 96 kbps stereo (~17.4 KB/s),
 *     falling back cleanly to chunked inline s16le if libopus is not installed.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../SDL_sysaudio.h"
#include "SDL_bel2audio.h"

#ifdef SDL_VIDEO_DRIVER_KITTY
extern bool KITTY_WriteAtomicTTY(int fd, const void *buf, size_t len);
#endif

#define BEL2_PROTO_VERSION    1u
#define BEL2_SHM_MAGIC        0x42454C32u /* "BEL2" */
#define BEL2_SHM_FMT_S16LE    1u
#define BEL2_SHM_RING_BYTES   65536u /* ~341 ms @ 48 kHz stereo s16le (power of 2) */
#define BEL2_MAX_B64_CHUNK    4096u

#define OPUS_OK                     0
#define OPUS_APPLICATION_AUDIO      2049
#define OPUS_SET_BITRATE_REQUEST    4002

/* 3 x 64-byte cache-line-aligned lock-free SPSC SHM header (matches bel2.h & shm.zig) */
typedef struct {
    Uint32 magic;
    Uint32 version;
    Uint32 format;
    Uint32 sample_rate;
    Uint32 channels;
    Uint32 ring_bytes;
    Uint32 flags;
    Uint32 channel_layout;
    Uint64 pad0[4];

    _Atomic Uint64 write_pos;
    _Atomic Uint64 write_pts_us;
    Uint64 pad1[6];

    _Atomic Uint64 read_pos;
    _Atomic Uint64 played_pts_us;
    _Atomic Uint32 underruns;
    _Atomic Uint32 overruns;
    Uint64 pad2[5];
} BEL2_ShmHeader;

SDL_COMPILE_TIME_ASSERT(bel2_shm_hdr_size, sizeof(BEL2_ShmHeader) == 192);

static SDL_AtomicInt g_next_stream_id = { 100 };

static bool BEL2_WriteAPC(int fd, const void *buf, size_t len)
{
#ifdef SDL_VIDEO_DRIVER_KITTY
    return KITTY_WriteAtomicTTY(fd, buf, len);
#else
    const char *p = (const char *)buf;
    while (len > 0) {
        const ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                if (poll(&pfd, 1, 200) > 0) continue;
            }
            return false;
        }
        if (n == 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
#endif
}

static size_t BEL2_Base64Encode(const Uint8 *src, size_t len, char *dst)
{
    static const char tbl[65] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, o = 0;
    while (i + 3u <= len) {
        const Uint32 v = ((Uint32)src[i] << 16) | ((Uint32)src[i + 1u] << 8) | src[i + 2u];
        dst[o++] = tbl[(v >> 18) & 63u];
        dst[o++] = tbl[(v >> 12) & 63u];
        dst[o++] = tbl[(v >> 6) & 63u];
        dst[o++] = tbl[v & 63u];
        i += 3u;
    }
    if (i < len) {
        const Uint32 a = src[i];
        const Uint32 b = (i + 1u < len) ? src[i + 1u] : 0u;
        const Uint32 v = (a << 16) | (b << 8);
        dst[o++] = tbl[(v >> 18) & 63u];
        dst[o++] = tbl[(v >> 12) & 63u];
        dst[o++] = (i + 1u < len) ? tbl[(v >> 6) & 63u] : '=';
        dst[o++] = '=';
    }
    dst[o] = '\0';
    return o;
}

static bool BEL2_TryLoadOpus(struct SDL_PrivateAudioData *h, int freq, int channels)
{
    static const char *const candidates[] = {
#if defined(__APPLE__)
        "libopus.0.dylib",
        "/opt/homebrew/lib/libopus.0.dylib",
        "/opt/homebrew/lib/libopus.dylib",
        "/usr/local/lib/libopus.0.dylib",
        "libopus.dylib",
#else
        "libopus.so.0",
        "libopus.so",
#endif
    };

    for (size_t i = 0; i < SDL_arraysize(candidates); ++i) {
        h->opus_so = SDL_LoadObject(candidates[i]);
        if (h->opus_so) break;
    }
    if (!h->opus_so) return false;

    h->fn_opus_encoder_create = (void *(*)(Sint32, int, int, int *))SDL_LoadFunction(h->opus_so, "opus_encoder_create");
    h->fn_opus_encoder_destroy = (void (*)(void *))SDL_LoadFunction(h->opus_so, "opus_encoder_destroy");
    h->fn_opus_encode = (Sint32 (*)(void *, const Sint16 *, int, unsigned char *, Sint32))SDL_LoadFunction(h->opus_so, "opus_encode");
    h->fn_opus_encoder_ctl = (int (*)(void *, int, ...))SDL_LoadFunction(h->opus_so, "opus_encoder_ctl");

    if (!h->fn_opus_encoder_create || !h->fn_opus_encoder_destroy || !h->fn_opus_encode) {
        SDL_UnloadObject(h->opus_so);
        h->opus_so = NULL;
        return false;
    }

    int err = 0;
    h->opus_enc = h->fn_opus_encoder_create((Sint32)freq, channels, OPUS_APPLICATION_AUDIO, &err);
    if (!h->opus_enc || err != OPUS_OK) {
        SDL_UnloadObject(h->opus_so);
        h->opus_so = NULL;
        h->opus_enc = NULL;
        return false;
    }
    if (h->fn_opus_encoder_ctl) {
        const Sint32 bitrate = (channels == 1) ? 32000 : 96000;
        (void)h->fn_opus_encoder_ctl(h->opus_enc, OPUS_SET_BITRATE_REQUEST, bitrate);
    }
    return true;
}

static bool BEL2_TryOpenShm(struct SDL_PrivateAudioData *h, int freq, int channels)
{
    const size_t total = sizeof(BEL2_ShmHeader) + BEL2_SHM_RING_BYTES;
    SDL_snprintf(h->shm_path, sizeof(h->shm_path), "/bel2-%d-%u", (int)getpid(), (unsigned)h->stream_id);

    (void)shm_unlink(h->shm_path);
    const int fd = shm_open(h->shm_path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;

    if (ftruncate(fd, (off_t)total) != 0) {
        close(fd);
        (void)shm_unlink(h->shm_path);
        return false;
    }

    void *ptr = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) {
        (void)shm_unlink(h->shm_path);
        return false;
    }

    SDL_memset(ptr, 0, total);
    BEL2_ShmHeader *hdr = (BEL2_ShmHeader *)ptr;
    hdr->magic = BEL2_SHM_MAGIC;
    hdr->version = BEL2_PROTO_VERSION;
    hdr->format = BEL2_SHM_FMT_S16LE;
    hdr->sample_rate = (Uint32)freq;
    hdr->channels = (Uint32)channels;
    hdr->ring_bytes = BEL2_SHM_RING_BYTES;
    hdr->channel_layout = (channels == 1) ? 1u : 2u;

    h->shm_base = ptr;
    h->shm_len = total;
    h->shm_ring_bytes = BEL2_SHM_RING_BYTES;
    return true;
}

static bool BEL2_SendWriteInline(struct SDL_PrivateAudioData *h, const Uint8 *payload, size_t len)
{
    const size_t b64_len = ((len + 2u) / 3u) * 4u;
    const size_t need = b64_len + 160u;
    if (need > h->wire_cap) {
        char *nb = (char *)SDL_realloc(h->wire_buf, need);
        if (!nb) return false;
        h->wire_buf = nb;
        h->wire_cap = need;
    }

    /* Small payload (e.g. Opus packet): single atomic APC frame */
    if (b64_len <= BEL2_MAX_B64_CHUNK) {
        const int hlen = SDL_snprintf(
            h->wire_buf, h->wire_cap,
            "\033_Aa=w,i=%u,n=%u,T=%llu,q=2;",
            (unsigned)h->stream_id, (unsigned)h->seq, (unsigned long long)h->pts_us);
        if (hlen < 0) return false;
        const size_t elen = BEL2_Base64Encode(payload, len, h->wire_buf + hlen);
        h->wire_buf[(size_t)hlen + elen] = '\033';
        h->wire_buf[(size_t)hlen + elen + 1u] = '\\';
        return BEL2_WriteAPC(h->tty_fd, h->wire_buf, (size_t)hlen + elen + 2u);
    }

    /* Multi-chunk inline payload (raw s16le fallback): 3072 raw bytes -> 4096 b64 chars per chunk */
    const size_t raw_chunk = (BEL2_MAX_B64_CHUNK / 4u) * 3u;
    size_t off = 0;
    while (off < len) {
        const size_t chunk = (len - off > raw_chunk) ? raw_chunk : (len - off);
        const bool more = (off + chunk) < len;
        int hlen;
        if (off == 0) {
            hlen = SDL_snprintf(
                h->wire_buf, h->wire_cap,
                "\033_Aa=w,i=%u,n=%u,T=%llu,q=2,m=%d;",
                (unsigned)h->stream_id, (unsigned)h->seq, (unsigned long long)h->pts_us, more ? 1 : 0);
        } else {
            hlen = SDL_snprintf(h->wire_buf, h->wire_cap, "\033_Am=%d;", more ? 1 : 0);
        }
        if (hlen < 0) return false;
        const size_t elen = BEL2_Base64Encode(payload + off, chunk, h->wire_buf + hlen);
        h->wire_buf[(size_t)hlen + elen] = '\033';
        h->wire_buf[(size_t)hlen + elen + 1u] = '\\';
        if (!BEL2_WriteAPC(h->tty_fd, h->wire_buf, (size_t)hlen + elen + 2u)) {
            return false;
        }
        off += chunk;
    }
    return true;
}

static bool BEL2AUDIO_WaitDevice(SDL_AudioDevice *device)
{
    struct SDL_PrivateAudioData *h = device->hidden;
    const Uint64 now = SDL_GetTicksNS();
    if (h->next_tick_ns == 0) {
        h->next_tick_ns = now + h->frame_period_ns;
        return true;
    }
    if (now < h->next_tick_ns) {
        SDL_DelayNS(h->next_tick_ns - now);
    }
    h->next_tick_ns += h->frame_period_ns;
    /* Prevent runaway catch-up after pause/suspend */
    if (now > h->next_tick_ns + h->frame_period_ns * 4u) {
        h->next_tick_ns = now + h->frame_period_ns;
    }
    return true;
}

static bool BEL2AUDIO_PlayDevice(SDL_AudioDevice *device, const Uint8 *buffer, int buffer_size)
{
    struct SDL_PrivateAudioData *h = device->hidden;
    if (!h || buffer_size <= 0) return true;

    h->seq += 1u;
    const Uint64 frame_us = ((Uint64)device->sample_frames * 1000000ULL) / (Uint64)device->spec.freq;

    if (h->transport == BEL2_TRANS_SHM && h->shm_base) {
        BEL2_ShmHeader *hdr = (BEL2_ShmHeader *)h->shm_base;
        Uint8 *ring = (Uint8 *)h->shm_base + sizeof(BEL2_ShmHeader);
        const Uint64 mask = (Uint64)h->shm_ring_bytes - 1u;
        const Uint64 w = atomic_load_explicit(&hdr->write_pos, memory_order_relaxed);
        const Uint64 r = atomic_load_explicit(&hdr->read_pos, memory_order_acquire);
        const Uint64 used = (w >= r) ? (w - r) : 0u;
        const Uint64 avail = (used < h->shm_ring_bytes) ? (h->shm_ring_bytes - used) : 0u;
        const size_t to_write = ((Uint64)buffer_size <= avail) ? (size_t)buffer_size : (size_t)avail;

        if (to_write > 0) {
            const size_t pos = (size_t)(w & mask);
            const size_t first = (h->shm_ring_bytes - pos < to_write) ? (h->shm_ring_bytes - pos) : to_write;
            SDL_memcpy(ring + pos, buffer, first);
            if (to_write > first) {
                SDL_memcpy(ring, buffer + first, to_write - first);
            }
            atomic_store_explicit(&hdr->write_pts_us, h->pts_us, memory_order_relaxed);
            atomic_store_explicit(&hdr->write_pos, w + (Uint64)to_write, memory_order_release);
        }
        h->pts_us += frame_us;
        return true;
    }

    if (h->transport == BEL2_TRANS_OPUS && h->opus_enc && h->fn_opus_encode) {
        unsigned char opus_pkt[1024];
        const Sint32 n = h->fn_opus_encode(
            h->opus_enc,
            (const Sint16 *)buffer,
            device->sample_frames,
            opus_pkt,
            (Sint32)sizeof(opus_pkt));
        if (n > 0) {
            (void)BEL2_SendWriteInline(h, opus_pkt, (size_t)n);
        }
        h->pts_us += frame_us;
        return true;
    }

    (void)BEL2_SendWriteInline(h, buffer, (size_t)buffer_size);
    h->pts_us += frame_us;
    return true;
}

static Uint8 *BEL2AUDIO_GetDeviceBuf(SDL_AudioDevice *device, int *buffer_size)
{
    (void)buffer_size;
    return device->hidden->mixbuf;
}

static void BEL2AUDIO_CloseDevice(SDL_AudioDevice *device)
{
    struct SDL_PrivateAudioData *h = device->hidden;
    if (!h) return;

    if (h->tty_fd >= 0 && h->stream_id != 0) {
        char close_seq[64];
        const int n = SDL_snprintf(close_seq, sizeof(close_seq), "\033_Aa=c,i=%u,q=2\033\\", (unsigned)h->stream_id);
        if (n > 0) {
            (void)BEL2_WriteAPC(h->tty_fd, close_seq, (size_t)n);
        }
    }
    if (h->shm_base) {
        munmap(h->shm_base, h->shm_len);
        h->shm_base = NULL;
    }
    if (h->shm_path[0]) {
        (void)shm_unlink(h->shm_path);
        h->shm_path[0] = '\0';
    }
    if (h->opus_enc && h->fn_opus_encoder_destroy) {
        h->fn_opus_encoder_destroy(h->opus_enc);
        h->opus_enc = NULL;
    }
    if (h->opus_so) {
        SDL_UnloadObject(h->opus_so);
        h->opus_so = NULL;
    }
    if (h->close_tty_fd && h->tty_fd >= 0) {
        close(h->tty_fd);
    }
    SDL_free(h->wire_buf);
    SDL_free(h->mixbuf);
    SDL_free(h);
    device->hidden = NULL;
}

static bool BEL2AUDIO_OpenDevice(SDL_AudioDevice *device)
{
    if (device->recording) {
        return SDL_SetError("BEL2 recording not yet implemented in SDL3 driver");
    }

    struct SDL_PrivateAudioData *h = (struct SDL_PrivateAudioData *)SDL_calloc(1, sizeof(*h));
    if (!h) return false;
    device->hidden = h;
    h->tty_fd = -1;

    /* Standardize on 48 kHz S16 stereo 20ms (960 frames) — matches Opus & BEL2 defaults */
    device->spec.format = SDL_AUDIO_S16;
    device->spec.freq = 48000;
    device->spec.channels = (device->spec.channels == 1) ? 1 : 2;
    device->sample_frames = 960; /* 20 ms @ 48 kHz */
    SDL_UpdatedAudioDeviceFormat(device);

    h->mixbuf = (Uint8 *)SDL_malloc((size_t)device->buffer_size);
    if (!h->mixbuf) return false;
    SDL_memset(h->mixbuf, device->silence_value, (size_t)device->buffer_size);

    /* Prefer /dev/tty so redirected stdout doesn't corrupt BEL2 control frames */
    h->tty_fd = open("/dev/tty", O_WRONLY | O_NOCTTY);
    if (h->tty_fd >= 0) {
        h->close_tty_fd = true;
    } else {
        h->tty_fd = STDOUT_FILENO;
        h->close_tty_fd = false;
    }

    h->stream_id = (Uint32)SDL_AddAtomicInt(&g_next_stream_id, 1);
    h->frame_period_ns = ((Uint64)device->sample_frames * 1000000000ULL) / (Uint64)device->spec.freq;

    const char *env_trans = SDL_getenv("SDL_BEL2_TRANSPORT");
    const bool is_ssh = (SDL_getenv("SSH_CONNECTION") != NULL) || (SDL_getenv("SSH_TTY") != NULL);
    const bool want_shm = (!env_trans || SDL_strcasecmp(env_trans, "auto") == 0) ? !is_ssh : (SDL_strcasecmp(env_trans, "shm") == 0);
    const bool want_opus = (!env_trans || SDL_strcasecmp(env_trans, "auto") == 0 || SDL_strcasecmp(env_trans, "opus") == 0);

    char open_seq[384];
    int n = 0;

    if (want_shm && BEL2_TryOpenShm(h, device->spec.freq, device->spec.channels)) {
        char b64_path[256];
        BEL2_Base64Encode((const Uint8 *)h->shm_path, SDL_strlen(h->shm_path), b64_path);
        h->transport = BEL2_TRANS_SHM;
        n = SDL_snprintf(
            open_seq, sizeof(open_seq),
            "\033_Aa=o,i=%u,d=out,f=s16le,r=%d,c=%d,t=s,q=2;%s\033\\",
            (unsigned)h->stream_id, device->spec.freq, device->spec.channels, b64_path);
    } else if (want_opus && BEL2_TryLoadOpus(h, device->spec.freq, device->spec.channels)) {
        h->transport = BEL2_TRANS_OPUS;
        n = SDL_snprintf(
            open_seq, sizeof(open_seq),
            "\033_Aa=o,i=%u,d=out,f=opus,r=%d,c=%d,t=d,q=2\033\\",
            (unsigned)h->stream_id, device->spec.freq, device->spec.channels);
    } else {
        h->transport = BEL2_TRANS_S16LE;
        n = SDL_snprintf(
            open_seq, sizeof(open_seq),
            "\033_Aa=o,i=%u,d=out,f=s16le,r=%d,c=%d,t=d,q=2\033\\",
            (unsigned)h->stream_id, device->spec.freq, device->spec.channels);
    }

    if (n <= 0 || !BEL2_WriteAPC(h->tty_fd, open_seq, (size_t)n)) {
        return SDL_SetError("BEL2: failed to write stream open sequence");
    }

    return true;
}

static void BEL2AUDIO_DetectDevices(SDL_AudioDevice **default_playback, SDL_AudioDevice **default_recording)
{
    SDL_AudioSpec spec;
    spec.format = SDL_AUDIO_S16;
    spec.channels = 2;
    spec.freq = 48000;
    (void)default_recording;
    *default_playback = SDL_AddAudioDevice(false, "BEL2 Terminal Output", &spec, (void *)0x1);
}

static bool BEL2AUDIO_Init(SDL_AudioDriverImpl *impl)
{
    impl->OpenDevice = BEL2AUDIO_OpenDevice;
    impl->WaitDevice = BEL2AUDIO_WaitDevice;
    impl->PlayDevice = BEL2AUDIO_PlayDevice;
    impl->GetDeviceBuf = BEL2AUDIO_GetDeviceBuf;
    impl->CloseDevice = BEL2AUDIO_CloseDevice;
    impl->DetectDevices = BEL2AUDIO_DetectDevices;
    impl->OnlyHasDefaultPlaybackDevice = true;
    return true;
}

AudioBootStrap BEL2AUDIO_bootstrap = {
    "bel2", "BEL2 terminal audio (ESC _ A)", BEL2AUDIO_Init, true, false
};

#endif /* SDL_AUDIO_DRIVER_BEL2 */
