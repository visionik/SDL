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
 * BEL2 (ESC _ A ... ESC \) Terminal Audio Driver for SDL3 — Playback & Capture.
 * Spec: https://github.com/visionik/bel2
 *
 * Transport selection (SDL_BEL2_TRANSPORT=auto|shm|opus|s16le):
 *   - Playback (local, no SSH_CONNECTION/SSH_TTY): zero-copy POSIX SHM ring (t=s).
 *   - Playback (remote / SSH): runtime dlopen("libopus") 96 kbps stereo (~17.4 KB/s),
 *     falling back cleanly to chunked inline s16le if libopus is not installed.
 *   - Capture (mic, d=in): receives credit-paced `a=r` frames over PTY stdin (Opus or
 *     s16le), replenishing credits via `a=b,W=8,q=2`.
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
#define BEL2_MAX_RX_APC       32768u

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

static int BEL2_B64Val(unsigned char ch)
{
    if (ch >= 'A' && ch <= 'Z') return (int)(ch - 'A');
    if (ch >= 'a' && ch <= 'z') return (int)(ch - 'a' + 26);
    if (ch >= '0' && ch <= '9') return (int)(ch - '0' + 52);
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}

static size_t BEL2_Base64Decode(const char *src, size_t len, Uint8 *dst, size_t cap)
{
    size_t o = 0;
    Uint32 acc = 0;
    int bits = 0;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char ch = (unsigned char)src[i];
        if (ch == '=') break;
        const int v = BEL2_B64Val(ch);
        if (v < 0) continue;
        acc = (acc << 6) | (Uint32)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o < cap) {
                dst[o++] = (Uint8)((acc >> bits) & 0xFFu);
            }
        }
    }
    return o;
}

static bool BEL2_LoadOpusLibrary(struct SDL_PrivateAudioData *h)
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

    if (h->opus_so) return true;
    for (size_t i = 0; i < SDL_arraysize(candidates); ++i) {
        h->opus_so = SDL_LoadObject(candidates[i]);
        if (h->opus_so) break;
    }
    if (!h->opus_so) return false;

    h->fn_opus_encoder_create = (void *(*)(Sint32, int, int, int *))SDL_LoadFunction(h->opus_so, "opus_encoder_create");
    h->fn_opus_encoder_destroy = (void (*)(void *))SDL_LoadFunction(h->opus_so, "opus_encoder_destroy");
    h->fn_opus_encode = (Sint32 (*)(void *, const Sint16 *, int, unsigned char *, Sint32))SDL_LoadFunction(h->opus_so, "opus_encode");
    h->fn_opus_encoder_ctl = (int (*)(void *, int, ...))SDL_LoadFunction(h->opus_so, "opus_encoder_ctl");
    h->fn_opus_decoder_create = (void *(*)(Sint32, int, int *))SDL_LoadFunction(h->opus_so, "opus_decoder_create");
    h->fn_opus_decoder_destroy = (void (*)(void *))SDL_LoadFunction(h->opus_so, "opus_decoder_destroy");
    h->fn_opus_decode = (int (*)(void *, const unsigned char *, Sint32, Sint16 *, int, int))SDL_LoadFunction(h->opus_so, "opus_decode");
    return true;
}

static bool BEL2_TryLoadOpusEncoder(struct SDL_PrivateAudioData *h, int freq, int channels)
{
    if (!BEL2_LoadOpusLibrary(h) || !h->fn_opus_encoder_create || !h->fn_opus_encoder_destroy || !h->fn_opus_encode) {
        return false;
    }
    int err = 0;
    h->opus_enc = h->fn_opus_encoder_create((Sint32)freq, channels, OPUS_APPLICATION_AUDIO, &err);
    if (!h->opus_enc || err != OPUS_OK) {
        h->opus_enc = NULL;
        return false;
    }
    if (h->fn_opus_encoder_ctl) {
        const Sint32 bitrate = (channels == 1) ? 32000 : 96000;
        (void)h->fn_opus_encoder_ctl(h->opus_enc, OPUS_SET_BITRATE_REQUEST, bitrate);
    }
    return true;
}

static bool BEL2_TryLoadOpusDecoder(struct SDL_PrivateAudioData *h, int freq, int channels)
{
    if (!BEL2_LoadOpusLibrary(h) || !h->fn_opus_decoder_create || !h->fn_opus_decoder_destroy || !h->fn_opus_decode) {
        return false;
    }
    int err = 0;
    h->opus_dec = h->fn_opus_decoder_create((Sint32)freq, channels, &err);
    if (!h->opus_dec || err != OPUS_OK) {
        h->opus_dec = NULL;
        return false;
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

static void BEL2_AppendRecPCM(struct SDL_PrivateAudioData *h, const Uint8 *bytes, size_t len)
{
    if (len == 0) return;
    if (h->rec_pcm_len + len > h->rec_pcm_cap) {
        size_t new_cap = h->rec_pcm_cap ? h->rec_pcm_cap * 2u : 16384u;
        while (new_cap < h->rec_pcm_len + len) new_cap *= 2u;
        if (new_cap > 262144u) {
            /* Drop oldest if consumer stalled */
            h->rec_pcm_len = 0;
            new_cap = 262144u;
        }
        Uint8 *nb = (Uint8 *)SDL_realloc(h->rec_pcm, new_cap);
        if (!nb) return;
        h->rec_pcm = nb;
        h->rec_pcm_cap = new_cap;
    }
    SDL_memcpy(h->rec_pcm + h->rec_pcm_len, bytes, len);
    h->rec_pcm_len += len;
}

/* Process a complete incoming BEL2 APC body (`a=r,...;<b64>` or reply `i=..;OK|ERR`) */
static void BEL2_HandleIncomingBody(struct SDL_PrivateAudioData *h, const char *body, size_t len,
                                    char *reply_out, size_t reply_cap, bool *got_reply)
{
    const char *semi = SDL_strchr(body, ';');
    const char *ctrl = body;
    const size_t ctrl_len = semi ? (size_t)(semi - body) : len;
    const char *pay = semi ? (semi + 1) : NULL;
    const size_t pay_len = semi ? (len - ctrl_len - 1u) : 0u;

    /* Check if this is an `a=r` capture frame */
    if (ctrl_len >= 3 && SDL_strstr(ctrl, "a=r") != NULL && pay && pay_len > 0) {
        Uint8 raw[8192];
        const size_t raw_len = BEL2_Base64Decode(pay, pay_len, raw, sizeof(raw));
        const bool is_opus = (SDL_strstr(ctrl, "f=opus") != NULL);
        if (is_opus && h->opus_dec && h->fn_opus_decode && raw_len > 0) {
            Sint16 pcm[2880]; /* up to 60ms mono @ 48kHz */
            const int frames = h->fn_opus_decode(h->opus_dec, raw, (Sint32)raw_len, pcm, 2880, 0);
            if (frames > 0) {
                BEL2_AppendRecPCM(h, (const Uint8 *)pcm, (size_t)frames * sizeof(Sint16));
            }
        } else if (!is_opus && raw_len > 0) {
            BEL2_AppendRecPCM(h, raw, raw_len);
        }
        h->rx_frames += 1u;
        if ((h->rx_frames % 8u) == 0u) {
            char cred[64];
            const int cn = SDL_snprintf(cred, sizeof(cred), "\033_Aa=b,i=%u,W=8,q=2\033\\", (unsigned)h->stream_id);
            if (cn > 0) {
                (void)BEL2_WriteAPC(h->tty_fd, cred, (size_t)cn);
            }
        }
        return;
    }

    /* Otherwise treat as reply (`i=<id>,...;OK` or `EPERM:...`) */
    if (got_reply && reply_out && reply_cap > 0 && pay && pay_len > 0) {
        const size_t n = (pay_len < reply_cap - 1u) ? pay_len : (reply_cap - 1u);
        SDL_memcpy(reply_out, pay, n);
        reply_out[n] = '\0';
        *got_reply = true;
    }
}

static void BEL2_FeedIncomingBytes(struct SDL_PrivateAudioData *h, const char *data, size_t len,
                                   char *reply_out, size_t reply_cap, bool *got_reply)
{
    /* States: 0=normal, 1=ESC, 2=ESC _, 3=in ESC _ A, 4=in ESC _ A saw ESC */
    for (size_t i = 0; i < len; ++i) {
        const unsigned char b = (unsigned char)data[i];
        switch (h->rx_state) {
        case 0:
            if (b == 0x1B) h->rx_state = 1;
            break;
        case 1:
            h->rx_state = (b == '_') ? 2 : ((b == 0x1B) ? 1 : 0);
            break;
        case 2:
            if (b == 'A') {
                h->rx_apc_len = 0;
                h->rx_state = 3;
            } else {
                h->rx_state = (b == 0x1B) ? 1 : 0;
            }
            break;
        case 3:
            if (b == 0x1B) {
                h->rx_state = 4;
            } else if (b == 0x18 || b == 0x1A) {
                h->rx_apc_len = 0;
                h->rx_state = 0;
            } else if (h->rx_apc_len + 1u < BEL2_MAX_RX_APC) {
                if (h->rx_apc_len + 2u > h->rx_apc_cap) {
                    const size_t nc = h->rx_apc_cap ? h->rx_apc_cap * 2u : 4096u;
                    char *nb = (char *)SDL_realloc(h->rx_apc, nc);
                    if (!nb) {
                        h->rx_state = 0;
                        break;
                    }
                    h->rx_apc = nb;
                    h->rx_apc_cap = nc;
                }
                h->rx_apc[h->rx_apc_len++] = (char)b;
            }
            break;
        case 4:
            if (b == '\\') {
                if (h->rx_apc && h->rx_apc_len > 0) {
                    h->rx_apc[h->rx_apc_len] = '\0';
                    BEL2_HandleIncomingBody(h, h->rx_apc, h->rx_apc_len, reply_out, reply_cap, got_reply);
                }
                h->rx_apc_len = 0;
                h->rx_state = 0;
            } else if (b != 0x1B) {
                h->rx_apc_len = 0;
                h->rx_state = 0;
            }
            break;
        }
    }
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
    if (now > h->next_tick_ns + h->frame_period_ns * 4u) {
        h->next_tick_ns = now + h->frame_period_ns;
    }
    return true;
}

static bool BEL2AUDIO_WaitRecordingDevice(SDL_AudioDevice *device)
{
    struct SDL_PrivateAudioData *h = device->hidden;
    if (h->rec_pcm_len >= (size_t)device->buffer_size) {
        return true;
    }
    struct pollfd pfd;
    pfd.fd = h->tty_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    const int pr = poll(&pfd, 1, 25);
    if (pr > 0 && (pfd.revents & POLLIN)) {
        char buf[4096];
        const ssize_t n = read(h->tty_fd, buf, sizeof(buf));
        if (n > 0) {
            BEL2_FeedIncomingBytes(h, buf, (size_t)n, NULL, 0, NULL);
        }
    }
    return true;
}

static int BEL2AUDIO_RecordDevice(SDL_AudioDevice *device, void *buffer, int buflen)
{
    struct SDL_PrivateAudioData *h = device->hidden;
    if (!h || buflen <= 0) return 0;

    if (h->rec_pcm_len == 0) {
        SDL_memset(buffer, device->silence_value, (size_t)buflen);
        return buflen;
    }

    const size_t take = (h->rec_pcm_len < (size_t)buflen) ? h->rec_pcm_len : (size_t)buflen;
    SDL_memcpy(buffer, h->rec_pcm, take);
    if (take < h->rec_pcm_len) {
        SDL_memmove(h->rec_pcm, h->rec_pcm + take, h->rec_pcm_len - take);
    }
    h->rec_pcm_len -= take;
    if (take < (size_t)buflen) {
        SDL_memset((Uint8 *)buffer + take, device->silence_value, (size_t)buflen - take);
    }
    return buflen;
}

static void BEL2AUDIO_FlushRecording(SDL_AudioDevice *device)
{
    if (device->hidden) {
        device->hidden->rec_pcm_len = 0;
    }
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
    if (h->tty_raw_saved && h->tty_fd >= 0) {
        (void)tcsetattr(h->tty_fd, TCSANOW, &h->orig_termios);
        h->tty_raw_saved = false;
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
    if (h->opus_dec && h->fn_opus_decoder_destroy) {
        h->fn_opus_decoder_destroy(h->opus_dec);
        h->opus_dec = NULL;
    }
    if (h->opus_so) {
        SDL_UnloadObject(h->opus_so);
        h->opus_so = NULL;
    }
    if (h->close_tty_fd && h->tty_fd >= 0) {
        close(h->tty_fd);
    }
    SDL_free(h->rx_apc);
    SDL_free(h->rec_pcm);
    SDL_free(h->wire_buf);
    SDL_free(h->mixbuf);
    SDL_free(h);
    device->hidden = NULL;
}

static bool BEL2AUDIO_OpenDevice(SDL_AudioDevice *device)
{
    struct SDL_PrivateAudioData *h = (struct SDL_PrivateAudioData *)SDL_calloc(1, sizeof(*h));
    if (!h) return false;
    device->hidden = h;
    h->tty_fd = -1;

    device->spec.format = SDL_AUDIO_S16;
    device->spec.freq = 48000;
    device->spec.channels = device->recording ? 1 : ((device->spec.channels == 1) ? 1 : 2);
    device->sample_frames = 960; /* 20 ms @ 48 kHz */
    SDL_UpdatedAudioDeviceFormat(device);

    h->stream_id = (Uint32)SDL_AddAtomicInt(&g_next_stream_id, 1);
    h->frame_period_ns = ((Uint64)device->sample_frames * 1000000000ULL) / (Uint64)device->spec.freq;

    if (device->recording) {
        h->tty_fd = open("/dev/tty", O_RDWR | O_NOCTTY);
        if (h->tty_fd >= 0) {
            h->close_tty_fd = true;
        } else {
            h->tty_fd = STDIN_FILENO;
            h->close_tty_fd = false;
        }
        if (isatty(h->tty_fd) && tcgetattr(h->tty_fd, &h->orig_termios) == 0) {
            struct termios raw = h->orig_termios;
            raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON);
            raw.c_cc[VMIN] = 0;
            raw.c_cc[VTIME] = 0;
            if (tcsetattr(h->tty_fd, TCSANOW, &raw) == 0) {
                h->tty_raw_saved = true;
            }
        }

        const bool use_opus = BEL2_TryLoadOpusDecoder(h, device->spec.freq, 1);
        h->transport = use_opus ? BEL2_TRANS_OPUS : BEL2_TRANS_S16LE;

        char open_seq[256];
        const int n = SDL_snprintf(
            open_seq, sizeof(open_seq),
            "\033_Aa=o,i=%u,d=in,f=%s,r=48000,c=1,E=aec+ns,W=16\033\\",
            (unsigned)h->stream_id, use_opus ? "opus" : "s16le");
        if (n <= 0 || !BEL2_WriteAPC(h->tty_fd, open_seq, (size_t)n)) {
            return SDL_SetError("BEL2: failed to send mic open sequence");
        }

        /* Await host consent OK / EPERM reply (up to 2.5s) */
        char reply[192] = "";
        bool got_reply = false;
        const Uint64 deadline = SDL_GetTicksNS() + 2500000000ULL;
        while (!got_reply && SDL_GetTicksNS() < deadline) {
            struct pollfd pfd;
            pfd.fd = h->tty_fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            if (poll(&pfd, 1, 50) > 0 && (pfd.revents & POLLIN)) {
                char buf[1024];
                const ssize_t r = read(h->tty_fd, buf, sizeof(buf));
                if (r > 0) {
                    BEL2_FeedIncomingBytes(h, buf, (size_t)r, reply, sizeof(reply), &got_reply);
                }
            }
        }
        if (!got_reply || SDL_strncmp(reply, "OK", 2) != 0) {
            return SDL_SetError("BEL2 mic open rejected: %s", got_reply ? reply : "timeout (no BEL2 host)");
        }
        return true;
    }

    /* Playback open */
    h->mixbuf = (Uint8 *)SDL_malloc((size_t)device->buffer_size);
    if (!h->mixbuf) return false;
    SDL_memset(h->mixbuf, device->silence_value, (size_t)device->buffer_size);

    h->tty_fd = open("/dev/tty", O_WRONLY | O_NOCTTY);
    if (h->tty_fd >= 0) {
        h->close_tty_fd = true;
    } else {
        h->tty_fd = STDOUT_FILENO;
        h->close_tty_fd = false;
    }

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
    } else if (want_opus && BEL2_TryLoadOpusEncoder(h, device->spec.freq, device->spec.channels)) {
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
    SDL_AudioSpec play_spec = { SDL_AUDIO_S16, 2, 48000 };
    SDL_AudioSpec rec_spec  = { SDL_AUDIO_S16, 1, 48000 };
    *default_playback  = SDL_AddAudioDevice(false, "BEL2 Terminal Output", &play_spec, (void *)0x1);
    *default_recording = SDL_AddAudioDevice(true,  "BEL2 Terminal Mic",    &rec_spec,  (void *)0x2);
}

static bool BEL2AUDIO_Init(SDL_AudioDriverImpl *impl)
{
    impl->OpenDevice = BEL2AUDIO_OpenDevice;
    impl->WaitDevice = BEL2AUDIO_WaitDevice;
    impl->WaitRecordingDevice = BEL2AUDIO_WaitRecordingDevice;
    impl->PlayDevice = BEL2AUDIO_PlayDevice;
    impl->GetDeviceBuf = BEL2AUDIO_GetDeviceBuf;
    impl->RecordDevice = BEL2AUDIO_RecordDevice;
    impl->FlushRecording = BEL2AUDIO_FlushRecording;
    impl->CloseDevice = BEL2AUDIO_CloseDevice;
    impl->DetectDevices = BEL2AUDIO_DetectDevices;
    impl->HasRecordingSupport = true;
    return true;
}

AudioBootStrap BEL2AUDIO_bootstrap = {
    "bel2", "BEL2 terminal audio (ESC _ A)", BEL2AUDIO_Init, true, false
};

#endif /* SDL_AUDIO_DRIVER_BEL2 */
