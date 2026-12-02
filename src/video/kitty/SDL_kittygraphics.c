/*
  Simple DirectMedia Layer
  Copyright (C) 2026 Visionik <visionik@pobox.com>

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
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/

/*
 * Kitty graphics protocol over the tty: raw mode, CSI sizing, SGR mouse,
 * and APC image transmit (POSIX SHM, zlib, or chunked base64 direct).
 */
#include "SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_KITTY

#include "SDL_kittygraphics.h"
#include "SDL_kittyparallel.h"
#include "SDL_kittyprobe.h"
#include "SDL_kittyprofile.h"
#include "SDL_kittyrect.h"
#ifdef SDL_KITTY_HAVE_LIBKITTYOPS
#include "kittyops.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <termios.h>
#include <unistd.h>
#include <zlib.h>
#ifdef SDL_KITTY_HAVE_LIBDEFLATE
#include <libdeflate.h>
#endif
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define KITTY_HAVE_NEON64 1
#elif (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define KITTY_HAVE_X86_B64 1

static int KITTY_GetX86B64Level(void)
{
    static int cached = -1;
    int lv = cached;
    if (lv < 0) {
        if (__builtin_cpu_supports("avx2")) {
            lv = 2;
        } else if (__builtin_cpu_supports("ssse3")) {
            lv = 1;
        } else {
            lv = 0;
        }
        cached = lv;
    }
    return lv;
}

__attribute__((target("ssse3")))
static size_t KITTY_Base64Encode_SSSE3(const Uint8 *src, size_t src_len, size_t full_bytes, char *dst)
{
    const __m128i shuf = _mm_setr_epi8(1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10);
    const __m128i mask0 = _mm_set1_epi32(0x0FC0FC00);
    const __m128i mul0 = _mm_set1_epi32(0x04000040);
    const __m128i mask1 = _mm_set1_epi32(0x003F03F0);
    const __m128i mul1 = _mm_set1_epi32(0x01000010);
    const __m128i c51 = _mm_set1_epi8(51);
    const __m128i c26 = _mm_set1_epi8(26);
    const __m128i c13 = _mm_set1_epi8(13);
    const __m128i lut = _mm_setr_epi8(71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -19, -16, 65, 0, 0);
    size_t i = 0, o = 0;

    /* Safe 16-byte load requires i + 16 <= src_len (and i + 12 <= full_bytes). */
    while (i + 16u <= src_len && i + 12u <= full_bytes) {
        const __m128i raw = _mm_loadu_si128((const __m128i *)(src + i));
        const __m128i in = _mm_shuffle_epi8(raw, shuf);
        const __m128i t0 = _mm_and_si128(in, mask0);
        const __m128i t1 = _mm_mulhi_epu16(t0, mul0);
        const __m128i t2 = _mm_and_si128(in, mask1);
        const __m128i t3 = _mm_mullo_epi16(t2, mul1);
        const __m128i idx = _mm_or_si128(t1, t3);
        const __m128i sub = _mm_subs_epu8(idx, c51);
        const __m128i less = _mm_cmpgt_epi8(c26, idx);
        const __m128i sel = _mm_or_si128(sub, _mm_and_si128(less, c13));
        const __m128i out = _mm_add_epi8(idx, _mm_shuffle_epi8(lut, sel));
        _mm_storeu_si128((__m128i *)(dst + o), out);
        i += 12u;
        o += 16u;
    }
    return i;
}

__attribute__((target("avx2")))
static size_t KITTY_Base64Encode_AVX2(const Uint8 *src, size_t src_len, size_t full_bytes, char *dst)
{
    const __m256i shuf = _mm256_setr_epi8(
        1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10,
        1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10);
    const __m256i mask0 = _mm256_set1_epi32(0x0FC0FC00);
    const __m256i mul0 = _mm256_set1_epi32(0x04000040);
    const __m256i mask1 = _mm256_set1_epi32(0x003F03F0);
    const __m256i mul1 = _mm256_set1_epi32(0x01000010);
    const __m256i c51 = _mm256_set1_epi8(51);
    const __m256i c26 = _mm256_set1_epi8(26);
    const __m256i c13 = _mm256_set1_epi8(13);
    const __m256i lut = _mm256_setr_epi8(
        71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -19, -16, 65, 0, 0,
        71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -19, -16, 65, 0, 0);
    size_t i = 0, o = 0;

    /* Safe load of src[i+12..i+27] requires i + 28 <= src_len (and i + 24 <= full_bytes). */
    while (i + 28u <= src_len && i + 24u <= full_bytes) {
        const __m128i lo = _mm_loadu_si128((const __m128i *)(src + i));
        const __m128i hi = _mm_loadu_si128((const __m128i *)(src + i + 12));
        const __m256i raw = _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1);
        const __m256i in = _mm256_shuffle_epi8(raw, shuf);
        const __m256i t0 = _mm256_and_si256(in, mask0);
        const __m256i t1 = _mm256_mulhi_epu16(t0, mul0);
        const __m256i t2 = _mm256_and_si256(in, mask1);
        const __m256i t3 = _mm256_mullo_epi16(t2, mul1);
        const __m256i idx = _mm256_or_si256(t1, t3);
        const __m256i sub = _mm256_subs_epu8(idx, c51);
        const __m256i less = _mm256_cmpgt_epi8(c26, idx);
        const __m256i sel = _mm256_or_si256(sub, _mm256_and_si256(less, c13));
        const __m256i out = _mm256_add_epi8(idx, _mm256_shuffle_epi8(lut, sel));
        _mm256_storeu_si256((__m256i *)(dst + o), out);
        i += 24u;
        o += 32u;
    }
    return i;
}
#endif

#ifndef MAP_FAILED
#define MAP_FAILED ((void *)-1)
#endif

/* Fallback APC chunk when no profile is available yet. */
#define KITTY_CHUNK_DEFAULT ((size_t)2 * 1024 * 1024)

static struct termios KITTY_saved_termios;
static bool KITTY_termios_saved = false;

static const char KITTY_b64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/*
 * Encode src as standard base64 into dst (NUL-terminated when capacity
 * allows). Returns bytes written excluding the terminator.
 */
static size_t KITTY_Base64Encode(const Uint8 *src, size_t src_len, char *dst, size_t dst_cap)
{
    size_t i = 0, o = 0;
    size_t max_triples;
    size_t cap_triples;

    if (dst_cap == 0) {
        return 0;
    }
    max_triples = src_len / 3u;
    cap_triples = (dst_cap - 1u) / 4u;
    if (max_triples > cap_triples) {
        max_triples = cap_triples;
    }
    const size_t full_bytes = max_triples * 3u;

#ifdef KITTY_HAVE_NEON64
    if (full_bytes >= 48u) {
        uint8x16x4_t tbl;
        const uint8x16_t mask6 = vdupq_n_u8(0x3Fu);
        tbl.val[0] = vld1q_u8((const uint8_t *)(KITTY_b64_table + 0));
        tbl.val[1] = vld1q_u8((const uint8_t *)(KITTY_b64_table + 16));
        tbl.val[2] = vld1q_u8((const uint8_t *)(KITTY_b64_table + 32));
        tbl.val[3] = vld1q_u8((const uint8_t *)(KITTY_b64_table + 48));
        while (i + 96u <= full_bytes) {
            const uint8x16x3_t in0 = vld3q_u8((const uint8_t *)(src + i));
            const uint8x16x3_t in1 = vld3q_u8((const uint8_t *)(src + i + 48));
            uint8x16x4_t out0, out1;
            out0.val[0] = vqtbl4q_u8(tbl, vshrq_n_u8(in0.val[0], 2));
            out0.val[1] = vqtbl4q_u8(tbl, vandq_u8(vorrq_u8(vshlq_n_u8(in0.val[0], 4), vshrq_n_u8(in0.val[1], 4)), mask6));
            out0.val[2] = vqtbl4q_u8(tbl, vandq_u8(vorrq_u8(vshlq_n_u8(in0.val[1], 2), vshrq_n_u8(in0.val[2], 6)), mask6));
            out0.val[3] = vqtbl4q_u8(tbl, vandq_u8(in0.val[2], mask6));
            out1.val[0] = vqtbl4q_u8(tbl, vshrq_n_u8(in1.val[0], 2));
            out1.val[1] = vqtbl4q_u8(tbl, vandq_u8(vorrq_u8(vshlq_n_u8(in1.val[0], 4), vshrq_n_u8(in1.val[1], 4)), mask6));
            out1.val[2] = vqtbl4q_u8(tbl, vandq_u8(vorrq_u8(vshlq_n_u8(in1.val[1], 2), vshrq_n_u8(in1.val[2], 6)), mask6));
            out1.val[3] = vqtbl4q_u8(tbl, vandq_u8(in1.val[2], mask6));
            vst4q_u8((uint8_t *)(dst + o), out0);
            vst4q_u8((uint8_t *)(dst + o + 64), out1);
            i += 96u;
            o += 128u;
        }
        while (i + 48u <= full_bytes) {
            const uint8x16x3_t in = vld3q_u8((const uint8_t *)(src + i));
            const uint8x16_t b0 = in.val[0];
            const uint8x16_t b1 = in.val[1];
            const uint8x16_t b2 = in.val[2];
            const uint8x16_t idx0 = vshrq_n_u8(b0, 2);
            const uint8x16_t idx1 = vandq_u8(vorrq_u8(vshlq_n_u8(b0, 4), vshrq_n_u8(b1, 4)), mask6);
            const uint8x16_t idx2 = vandq_u8(vorrq_u8(vshlq_n_u8(b1, 2), vshrq_n_u8(b2, 6)), mask6);
            const uint8x16_t idx3 = vandq_u8(b2, mask6);
            uint8x16x4_t out;
            out.val[0] = vqtbl4q_u8(tbl, idx0);
            out.val[1] = vqtbl4q_u8(tbl, idx1);
            out.val[2] = vqtbl4q_u8(tbl, idx2);
            out.val[3] = vqtbl4q_u8(tbl, idx3);
            vst4q_u8((uint8_t *)(dst + o), out);
            i += 48u;
            o += 64u;
        }
    }
#elif defined(KITTY_HAVE_X86_B64)
    if (full_bytes >= 24u) {
        const int lv = KITTY_GetX86B64Level();
        if (lv >= 2 && src_len >= 28u) {
            i = KITTY_Base64Encode_AVX2(src, src_len, full_bytes, dst);
            o = (i / 3u) * 4u;
        } else if (lv >= 1 && src_len >= 16u) {
            i = KITTY_Base64Encode_SSSE3(src, src_len, full_bytes, dst);
            o = (i / 3u) * 4u;
        }
    }
#endif

    while (i < full_bytes) {
        const Uint32 n = ((Uint32)src[i] << 16) | ((Uint32)src[i + 1] << 8) | src[i + 2];
        dst[o]     = KITTY_b64_table[(n >> 18) & 63];
        dst[o + 1] = KITTY_b64_table[(n >> 12) & 63];
        dst[o + 2] = KITTY_b64_table[(n >> 6) & 63];
        dst[o + 3] = KITTY_b64_table[n & 63];
        i += 3u;
        o += 4u;
    }
    if (i < src_len && o + 4u < dst_cap) {
        Uint32 n = (Uint32)src[i] << 16;
        dst[o++] = KITTY_b64_table[(n >> 18) & 63];
        if (i + 1 < src_len) {
            n |= (Uint32)src[i + 1] << 8;
            dst[o++] = KITTY_b64_table[(n >> 12) & 63];
            dst[o++] = KITTY_b64_table[(n >> 6) & 63];
            dst[o++] = '=';
        } else {
            dst[o++] = KITTY_b64_table[(n >> 12) & 63];
            dst[o++] = '=';
            dst[o++] = '=';
        }
    }
    dst[o] = '\0';
    return o;
}

static pthread_mutex_t KITTY_tty_write_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * Write the full buffer to fd, retrying on EINTR and waiting via poll() on
 * EAGAIN/EWOULDBLOCK so large APCs never abort mid-escape-sequence.
 * Guarded by KITTY_tty_write_mutex so ESC _ G video frames and ESC _ A BEL2
 * audio packets never interleave on the shared PTY fd.
 */
static bool KITTY_WriteAllUnlocked(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    while (len > 0) {
        const ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd;
                int pr;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                pr = poll(&pfd, 1, 500);
                if (pr > 0 && !(pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    continue;
                }
                if (pr < 0 && errno == EINTR) {
                    continue;
                }
            }
            return SDL_SetError("kitty write failed: %s", strerror(errno));
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

static int KITTY_tmux_cached = -1;

static bool KITTY_TmuxPassthroughEnabled(void)
{
    if (KITTY_tmux_cached < 0) {
        const char *env = SDL_getenv("SDL_KITTY_TMUX");
        if (env && env[0]) {
            KITTY_tmux_cached = (env[0] == '1' || SDL_strcasecmp(env, "true") == 0 ||
                                 SDL_strcasecmp(env, "yes") == 0 || SDL_strcasecmp(env, "on") == 0) ? 1 : 0;
        } else {
            const char *tmux = SDL_getenv("TMUX");
            KITTY_tmux_cached = (tmux && tmux[0]) ? 1 : 0;
        }
    }
    return KITTY_tmux_cached == 1;
}

static bool KITTY_FastTmuxEnabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = SDL_getenv("SDL_KITTY_FAST_TMUX");
        cached = (env && env[0] == '0') ? 0 : 1;
    }
    return cached != 0;
}

static char *KITTY_tmux_wrap_buf = NULL;
static size_t KITTY_tmux_wrap_cap = 0;

static char *KITTY_EnsureTmuxBufUnlocked(size_t need)
{
    if (KITTY_tmux_wrap_cap >= need) {
        return KITTY_tmux_wrap_buf;
    }
    {
        size_t ncap = KITTY_tmux_wrap_cap ? KITTY_tmux_wrap_cap : 65536u;
        char *nb;
        while (ncap < need) {
            ncap *= 2u;
        }
        nb = (char *)SDL_realloc(KITTY_tmux_wrap_buf, ncap);
        if (!nb) {
            return NULL;
        }
        KITTY_tmux_wrap_buf = nb;
        KITTY_tmux_wrap_cap = ncap;
        return nb;
    }
}

static bool KITTY_WriteTmuxWrappedUnlocked(int fd, const Uint8 *src, size_t len)
{
    if (KITTY_FastTmuxEnabled()) {
        size_t pos = 0;
        size_t out_len = 0;
        if (!KITTY_EnsureTmuxBufUnlocked(len + 64u)) {
            return SDL_OutOfMemory();
        }
        while (pos < len) {
            if (pos + 3u <= len && src[pos] == 0x1bu && src[pos + 1] == '_' && src[pos + 2] == 'G') {
                size_t scan = pos + 3u;
                size_t end = len;
                while (scan + 1u < len) {
                    const Uint8 *e = (const Uint8 *)memchr(src + scan, 0x1b, len - 1u - scan);
                    if (!e) {
                        break;
                    }
                    if (e[1] == '\\') {
                        end = (size_t)(e - src) + 2u;
                        break;
                    }
                    scan = (size_t)(e - src) + 1u;
                }
                {
                    const size_t seg = end - pos;
                    const size_t need_seg = seg * 2u + 16u;
                    char *dst = KITTY_EnsureTmuxBufUnlocked(out_len + need_seg);
                    size_t wn = 0;
                    if (!dst) {
                        return SDL_OutOfMemory();
                    }
#ifdef SDL_KITTY_HAVE_LIBKITTYOPS
                    wn = kops_wrap_tmux_dcs((const char *)(src + pos), seg, dst + out_len, need_seg);
#else
                    {
                        size_t i;
                        SDL_memcpy(dst + out_len, "\x1bPtmux;", 7u);
                        wn = 7u;
                        for (i = 0; i < seg; ++i) {
                            if (src[pos + i] == 0x1bu) { dst[out_len + wn++] = '\x1b'; }
                            dst[out_len + wn++] = (char)src[pos + i];
                        }
                        dst[out_len + wn++] = '\x1b';
                        dst[out_len + wn++] = '\\';
                    }
#endif
                    if (wn == 0) {
                        return false;
                    }
                    out_len += wn;
                }
                pos = end;
            } else {
                size_t scan = pos + 1u;
                size_t next = len;
                while (scan + 2u < len) {
                    const Uint8 *e = (const Uint8 *)memchr(src + scan, 0x1b, len - 2u - scan);
                    if (!e) {
                        break;
                    }
                    if (e[1] == '_' && e[2] == 'G') {
                        next = (size_t)(e - src);
                        break;
                    }
                    scan = (size_t)(e - src) + 1u;
                }
                {
                    const size_t run = next - pos;
                    char *dst = KITTY_EnsureTmuxBufUnlocked(out_len + run);
                    if (!dst) {
                        return SDL_OutOfMemory();
                    }
                    SDL_memcpy(dst + out_len, src + pos, run);
                    out_len += run;
                }
                pos = next;
            }
        }
        return (out_len == 0) || KITTY_WriteAllUnlocked(fd, KITTY_tmux_wrap_buf, out_len);
    }

    {
        size_t pos = 0;
        while (pos < len) {
            if (pos + 3u <= len && src[pos] == 0x1bu && src[pos + 1] == '_' && src[pos + 2] == 'G') {
                size_t end = pos + 3u;
                bool found_st = false;
                while (end + 1u < len) {
                    if (src[end] == 0x1bu && src[end + 1] == '\\') {
                        end += 2u;
                        found_st = true;
                        break;
                    }
                    end++;
                }
                if (!found_st) {
                    end = len;
                }
                {
                    const size_t seg = end - pos;
                    const size_t cap = seg * 2u + 16u;
                    char *wbuf = (char *)SDL_malloc(cap);
                    size_t wn = 0;
                    bool ok = false;
                    if (!wbuf) {
                        return SDL_OutOfMemory();
                    }
#ifdef SDL_KITTY_HAVE_LIBKITTYOPS
                    wn = kops_wrap_tmux_dcs((const char *)(src + pos), seg, wbuf, cap);
#else
                    {
                        size_t i;
                        SDL_memcpy(wbuf, "\x1bPtmux;", 7u);
                        wn = 7u;
                        for (i = 0; i < seg; ++i) {
                            if (src[pos + i] == 0x1bu) { wbuf[wn++] = '\x1b'; }
                            wbuf[wn++] = (char)src[pos + i];
                        }
                        wbuf[wn++] = '\x1b';
                        wbuf[wn++] = '\\';
                    }
#endif
                    ok = (wn > 0) && KITTY_WriteAllUnlocked(fd, wbuf, wn);
                    SDL_free(wbuf);
                    if (!ok) {
                        return false;
                    }
                }
                pos = end;
            } else {
                size_t next = pos + 1u;
                while (next + 2u < len &&
                       !(src[next] == 0x1bu && src[next + 1] == '_' && src[next + 2] == 'G')) {
                    next++;
                }
                if (next + 2u >= len) {
                    next = len;
                }
                if (!KITTY_WriteAllUnlocked(fd, src + pos, next - pos)) {
                    return false;
                }
                pos = next;
            }
        }
        return true;
    }
}

bool KITTY_WriteAtomicTTY(int fd, const void *buf, size_t len)
{
    bool ok;
    pthread_mutex_lock(&KITTY_tty_write_mutex);
    if (KITTY_TmuxPassthroughEnabled() && len >= 3u) {
        ok = KITTY_WriteTmuxWrappedUnlocked(fd, (const Uint8 *)buf, len);
    } else {
        ok = KITTY_WriteAllUnlocked(fd, buf, len);
    }
    pthread_mutex_unlock(&KITTY_tty_write_mutex);
    return ok;
}

static bool KITTY_WriteAll(int fd, const void *buf, size_t len)
{
    return KITTY_WriteAtomicTTY(fd, buf, len);
}

/*
 * Scatter-gather writev() loop sending header + payload + ST in a single
 * syscall per APC chunk, with EINTR retry and poll(POLLOUT) on EAGAIN.
 */
static bool KITTY_WritevAllUnlocked(int fd, struct iovec *iov, int iovcnt)
{
    int idx = 0;
    while (idx < iovcnt) {
        ssize_t n;
        if (iov[idx].iov_len == 0) {
            idx++;
            continue;
        }
        n = writev(fd, iov + idx, iovcnt - idx);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd;
                int pr;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                pr = poll(&pfd, 1, 500);
                if (pr > 0 && !(pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    continue;
                }
                if (pr < 0 && errno == EINTR) {
                    continue;
                }
            }
            return SDL_SetError("kitty writev failed: %s", strerror(errno));
        }
        {
            size_t rem = (size_t)n;
            while (idx < iovcnt && rem >= iov[idx].iov_len) {
                rem -= iov[idx].iov_len;
                idx++;
            }
            if (idx < iovcnt && rem > 0) {
                iov[idx].iov_base = (char *)iov[idx].iov_base + rem;
                iov[idx].iov_len -= rem;
            }
        }
    }
    return true;
}

static bool KITTY_WritevAll(int fd, struct iovec *iov, int iovcnt)
{
    bool ok;
    pthread_mutex_lock(&KITTY_tty_write_mutex);
    if (KITTY_TmuxPassthroughEnabled()) {
        size_t total = 0;
        int i;
        for (i = 0; i < iovcnt; ++i) {
            total += iov[i].iov_len;
        }
        if (total == 0) {
            ok = true;
        } else {
            Uint8 *flat = (Uint8 *)SDL_malloc(total);
            if (!flat) {
                ok = SDL_OutOfMemory();
            } else {
                size_t off = 0;
                for (i = 0; i < iovcnt; ++i) {
                    if (iov[i].iov_len > 0) {
                        SDL_memcpy(flat + off, iov[i].iov_base, iov[i].iov_len);
                        off += iov[i].iov_len;
                    }
                }
                ok = KITTY_WriteTmuxWrappedUnlocked(fd, flat, total);
                SDL_free(flat);
            }
        }
    } else {
        ok = KITTY_WritevAllUnlocked(fd, iov, iovcnt);
    }
    pthread_mutex_unlock(&KITTY_tty_write_mutex);
    return ok;
}

static bool KITTY_PollReadable(int fd, int timeout_ms)
{
    struct pollfd pfd;
    int pr;
    if (fd < 0) {
        return false;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    pr = poll(&pfd, 1, timeout_ms);
    return pr > 0 && (pfd.revents & POLLIN) != 0;
}

#define KITTY_PZ_MAX_SLICES 24
#define KITTY_PZ_MIN_BYTES ((size_t)224 * 1024)

/* 128-byte aligned per-worker slice eliminates false sharing on Apple Silicon
 * (where L1 cache lines are 128 B and sizeof(z_stream) == 112 B). */
typedef struct __attribute__((aligned(128))) KITTY_ParallelZlibSlice
{
    z_stream stream;
    bool stream_init;
    Uint8 *in_buf;
    size_t in_cap;
    Uint8 *out_buf;
    size_t out_cap;
    size_t off;
    size_t in_len;
    int y0;
    int y1;
    size_t out_len;
    uLong adler;
    bool ok;
} KITTY_ParallelZlibSlice;

typedef struct KITTY_ParallelZlibCtx
{
    KITTY_ParallelZlibSlice slices[KITTY_PZ_MAX_SLICES];
    int max_slices;
    const Uint8 *src;
    bool strided;
    size_t row_bytes;
    size_t src_stride;
    int active_slices;
} KITTY_ParallelZlibCtx;

static void KITTY_FreeParallelZlib(SDL_VideoData *vdata)
{
    KITTY_ParallelZlibCtx *ctx;
    int i;
    if (!vdata || !vdata->tx_pz_ctx) {
        return;
    }
    ctx = (KITTY_ParallelZlibCtx *)vdata->tx_pz_ctx;
    for (i = 0; i < KITTY_PZ_MAX_SLICES; ++i) {
        if (ctx->slices[i].stream_init) {
            deflateEnd(&ctx->slices[i].stream);
            ctx->slices[i].stream_init = false;
        }
        SDL_free(ctx->slices[i].in_buf);
        ctx->slices[i].in_buf = NULL;
        ctx->slices[i].in_cap = 0;
        SDL_free(ctx->slices[i].out_buf);
        ctx->slices[i].out_buf = NULL;
        ctx->slices[i].out_cap = 0;
    }
    SDL_free(ctx);
    vdata->tx_pz_ctx = NULL;
}

static void KITTY_ParallelZlibWorker(void *arg, size_t idx)
{
    KITTY_ParallelZlibCtx *ctx = (KITTY_ParallelZlibCtx *)arg;
    KITTY_ParallelZlibSlice *sl = &ctx->slices[idx];
    z_stream *zs = &sl->stream;
    const Uint8 *in;
    size_t in_len;
    const int flush = ((int)idx + 1 == ctx->active_slices) ? Z_FINISH : Z_SYNC_FLUSH;
    int zerr;

    sl->ok = false;
    sl->out_len = 0;

    if (ctx->strided) {
        const int rows = sl->y1 - sl->y0;
        const size_t rb = ctx->row_bytes;
        const size_t st = ctx->src_stride;
        const Uint8 *rs = ctx->src + (size_t)sl->y0 * st;
        in_len = (size_t)rows * rb;
        if (rb == st) {
            in = rs;
        } else {
            Uint8 *dst = sl->in_buf;
            int r;
            if (!dst || sl->in_cap < in_len) {
                return;
            }
            for (r = 0; r < rows; ++r) {
                SDL_memcpy(dst, rs, rb);
                dst += rb;
                rs += st;
            }
            in = sl->in_buf;
        }
        sl->in_len = in_len;
    } else {
        in = ctx->src + sl->off;
        in_len = sl->in_len;
    }
#ifdef SDL_KITTY_HAVE_LIBDEFLATE
    sl->adler = (uLong)libdeflate_adler32(1u, in, in_len);
#else
    sl->adler = adler32(adler32(0L, Z_NULL, 0), in, (uInt)in_len);
#endif

    zerr = deflateReset(zs);
    if (zerr != Z_OK) {
        return;
    }
    zs->next_in = (Bytef *)in;
    zs->avail_in = (uInt)in_len;
    zs->next_out = (Bytef *)sl->out_buf;
    zs->avail_out = (uInt)sl->out_cap;

    zerr = deflate(zs, flush);
    if (flush == Z_FINISH ? (zerr != Z_STREAM_END) : (zerr != Z_OK || zs->avail_in != 0)) {
        return;
    }
    sl->out_len = (size_t)zs->total_out;
    sl->ok = true;
}

#define KITTY_MR_MAX 24

typedef struct __attribute__((aligned(128))) KITTY_MultiRectSlot
{
    z_stream zs;
    bool zs_init;
#ifdef SDL_KITTY_HAVE_LIBDEFLATE
    struct libdeflate_compressor *ld_comp;
    int ld_level;
#endif
    Uint8 *pack_buf;
    size_t pack_cap;
    Uint8 *z_buf;
    size_t z_cap;
    char *apc_buf;
    size_t apc_cap;
    SDL_Rect rect;
    size_t raw_len;
    size_t wire_len;
    bool ok;
} KITTY_MultiRectSlot;

typedef struct KITTY_MultiRectCtx
{
    KITTY_MultiRectSlot slots[KITTY_MR_MAX];
    const Uint8 *rgb_scratch;
    int fb_w;
    int fb_h;
    int kitty_f;
    Uint32 image_id;
    Uint32 frame_num;
    size_t chunk_cap;
    int zlevel;
    bool want_zlib;
} KITTY_MultiRectCtx;

static void KITTY_FreeMultiRectCtx(SDL_VideoData *vdata)
{
    KITTY_MultiRectCtx *ctx;
    int i;
    if (!vdata || !vdata->tx_mr_ctx) {
        return;
    }
    ctx = (KITTY_MultiRectCtx *)vdata->tx_mr_ctx;
    for (i = 0; i < KITTY_MR_MAX; ++i) {
        if (ctx->slots[i].zs_init) {
            deflateEnd(&ctx->slots[i].zs);
            ctx->slots[i].zs_init = false;
        }
#ifdef SDL_KITTY_HAVE_LIBDEFLATE
        if (ctx->slots[i].ld_comp) {
            libdeflate_free_compressor(ctx->slots[i].ld_comp);
            ctx->slots[i].ld_comp = NULL;
        }
#endif
        SDL_free(ctx->slots[i].pack_buf);
        SDL_free(ctx->slots[i].z_buf);
        SDL_free(ctx->slots[i].apc_buf);
    }
    SDL_free(ctx);
    vdata->tx_mr_ctx = NULL;
}

static void KITTY_MultiRectWorker(void *arg, size_t idx)
{
    KITTY_MultiRectCtx *ctx = (KITTY_MultiRectCtx *)arg;
    KITTY_MultiRectSlot *s = &ctx->slots[idx];
    const int bpp = (ctx->kitty_f == 32) ? 4 : 3;
    const size_t raw_len = (size_t)s->rect.w * (size_t)s->rect.h * (size_t)bpp;
    const Uint8 *raw_src;
    const Uint8 *body;
    size_t body_len;
    bool use_z = ctx->want_zlib && raw_len > 48u;
    size_t b64_len, encoded;
    char header[160];
    int header_len;

    s->ok = false;
    s->raw_len = raw_len;
    s->wire_len = 0;

    if (s->rect.x == 0 && s->rect.w == ctx->fb_w) {
        /* Contiguous full-width band in rgb_scratch: zero-copy, skip pack_buf. */
        raw_src = ctx->rgb_scratch + (size_t)s->rect.y * (size_t)ctx->fb_w * (size_t)bpp;
    } else {
        size_t packed_len = 0;
        bool pack_ok;
        if (s->pack_cap < raw_len) {
            Uint8 *nb = (Uint8 *)SDL_realloc(s->pack_buf, raw_len);
            if (!nb) {
                return;
            }
            s->pack_buf = nb;
            s->pack_cap = raw_len;
        }
        pack_ok = (bpp == 4)
                      ? KITTY_PackRGBARect(ctx->rgb_scratch, ctx->fb_w, ctx->fb_h, &s->rect,
                                           s->pack_buf, s->pack_cap, &packed_len)
                      : KITTY_PackRGBRect(ctx->rgb_scratch, ctx->fb_w, ctx->fb_h, &s->rect,
                                          s->pack_buf, s->pack_cap, &packed_len);
        if (!pack_ok) {
            return;
        }
        raw_src = s->pack_buf;
    }

    body = raw_src;
    body_len = raw_len;
    if (use_z) {
#ifdef SDL_KITTY_HAVE_LIBDEFLATE
        const int lv = (ctx->zlevel >= 1 && ctx->zlevel <= 12) ? ctx->zlevel : 1;
        size_t bound, zlen;
        if (!s->ld_comp || s->ld_level != lv) {
            if (s->ld_comp) {
                libdeflate_free_compressor(s->ld_comp);
            }
            s->ld_comp = libdeflate_alloc_compressor(lv);
            s->ld_level = lv;
            if (!s->ld_comp) {
                return;
            }
        }
        bound = libdeflate_zlib_compress_bound(s->ld_comp, raw_len);
        if (s->z_cap < bound) {
            Uint8 *nb = (Uint8 *)SDL_realloc(s->z_buf, bound);
            if (!nb) {
                return;
            }
            s->z_buf = nb;
            s->z_cap = bound;
        }
        zlen = libdeflate_zlib_compress(s->ld_comp, raw_src, raw_len, s->z_buf, s->z_cap);
        if (zlen > 0 && zlen < raw_len) {
            body = s->z_buf;
            body_len = zlen;
        } else {
            use_z = false;
        }
#else
        uLongf bound;
        if (!s->zs_init) {
            if (deflateInit2(&s->zs, ctx->zlevel, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
                return;
            }
            s->zs_init = true;
        } else if (deflateReset(&s->zs) != Z_OK) {
            return;
        }
        bound = deflateBound(&s->zs, (uLong)raw_len);
        if (s->z_cap < (size_t)bound) {
            Uint8 *nb = (Uint8 *)SDL_realloc(s->z_buf, (size_t)bound);
            if (!nb) {
                return;
            }
            s->z_buf = nb;
            s->z_cap = (size_t)bound;
        }
        s->zs.next_in = (Bytef *)raw_src;
        s->zs.avail_in = (uInt)raw_len;
        s->zs.next_out = (Bytef *)s->z_buf;
        s->zs.avail_out = (uInt)bound;
        if (deflate(&s->zs, Z_FINISH) != Z_STREAM_END) {
            return;
        }
        if ((size_t)s->zs.total_out < raw_len) {
            body = s->z_buf;
            body_len = (size_t)s->zs.total_out;
        } else {
            use_z = false;
        }
#endif
    }

    b64_len = ((body_len + 2u) / 3u) * 4u;
    if (b64_len + 160u <= ctx->chunk_cap) {
        header_len = SDL_snprintf(header, sizeof(header),
                                  "\033_Ga=f,f=%d,t=d,%si=%u,r=%u,X=1,x=%d,y=%d,s=%d,v=%d,q=2;",
                                  ctx->kitty_f, use_z ? "o=z," : "", (unsigned)ctx->image_id,
                                  (unsigned)(ctx->frame_num ? ctx->frame_num : 1u),
                                  s->rect.x, s->rect.y, s->rect.w, s->rect.h);
        if (header_len <= 0) {
            return;
        }
        {
            const size_t need = (size_t)header_len + b64_len + 3u;
            if (s->apc_cap < need) {
                char *nb = (char *)SDL_realloc(s->apc_buf, need);
                if (!nb) {
                    return;
                }
                s->apc_buf = nb;
                s->apc_cap = need;
            }
            SDL_memcpy(s->apc_buf, header, (size_t)header_len);
            encoded = KITTY_Base64Encode(body, body_len, s->apc_buf + header_len, b64_len + 1u);
            if (encoded == 0) {
                return;
            }
            s->apc_buf[(size_t)header_len + encoded] = '\033';
            s->apc_buf[(size_t)header_len + encoded + 1u] = '\\';
            s->wire_len = (size_t)header_len + encoded + 2u;
            s->ok = true;
        }
    } else if (ctx->chunk_cap >= 512u) {
        /* Band exceeds host max_escape_bytes (e.g. Kitty 256 KiB cap on 1080p):
         * chunk into m=1..m=0 a=f APCs directly in parallel on this worker. */
        const size_t max_b64_chunk = (ctx->chunk_cap - 160u) & ~(size_t)3u;
        const size_t raw_per_chunk = (max_b64_chunk / 4u) * 3u;
        const size_t n_chunks = (body_len + raw_per_chunk - 1u) / raw_per_chunk;
        const size_t need = b64_len + n_chunks * 32u + 200u;
        size_t raw_off = 0, pos = 0;
        bool first = true;
        if (s->apc_cap < need) {
            char *nb = (char *)SDL_realloc(s->apc_buf, need);
            if (!nb) {
                return;
            }
            s->apc_buf = nb;
            s->apc_cap = need;
        }
        while (raw_off < body_len) {
            const size_t take = (body_len - raw_off > raw_per_chunk)
                                    ? raw_per_chunk
                                    : (body_len - raw_off);
            const bool more = (raw_off + take < body_len);
            const size_t c_b64 = ((take + 2u) / 3u) * 4u;
            if (first) {
                header_len = SDL_snprintf(header, sizeof(header),
                                          "\033_Ga=f,f=%d,t=d,%si=%u,r=%u,X=1,x=%d,y=%d,s=%d,v=%d,q=2,m=%d;",
                                          ctx->kitty_f, use_z ? "o=z," : "", (unsigned)ctx->image_id,
                                          (unsigned)(ctx->frame_num ? ctx->frame_num : 1u),
                                          s->rect.x, s->rect.y, s->rect.w, s->rect.h,
                                          more ? 1 : 0);
                first = false;
            } else {
                header_len = SDL_snprintf(header, sizeof(header),
                                          "\033_Ga=f,q=2,m=%d;", more ? 1 : 0);
            }
            if (header_len <= 0) {
                return;
            }
            SDL_memcpy(s->apc_buf + pos, header, (size_t)header_len);
            pos += (size_t)header_len;
            encoded = KITTY_Base64Encode(body + raw_off, take, s->apc_buf + pos, c_b64 + 1u);
            if (encoded == 0) {
                return;
            }
            pos += encoded;
            s->apc_buf[pos++] = '\033';
            s->apc_buf[pos++] = '\\';
            raw_off += take;
        }
        s->wire_len = pos;
        s->ok = true;
    }
}

/*
 * Depth-1 double-buffered async PTY writer thread. Overlaps CPU work
 * (convert/diff/zlib/base64) of frame N+1 with kernel PTY write of frame N,
 * while strictly preserving FIFO order and backpressure (max 1 buffer in flight).
 */
static size_t KITTY_AsyncMaxBytes(void)
{
    static size_t cached = 0;
    if (cached == 0) {
        const char *env = SDL_getenv("SDL_KITTY_ASYNC_MAX_KB");
        const int kb = (env && env[0]) ? SDL_atoi(env) : 0;
        cached = (kb >= 64 && kb <= 16384) ? ((size_t)kb * 1024u) : ((size_t)4u * 1024u * 1024u);
    }
    return cached;
}
#define KITTY_ASYNC_MAX_BYTES KITTY_AsyncMaxBytes()

typedef struct KITTY_AsyncWriter
{
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv_work;
    pthread_cond_t cv_idle;
    int fd;
    char *buf;
    size_t cap;
    size_t len;
    char *stage_buf;
    size_t stage_cap;
    size_t stage_len;
    /* Optional latest-frame drop mailbox (for full a=T frames over SSH/slow PTY). */
    char *pending_buf;
    size_t pending_cap;
    size_t pending_len;
    int pending_fd;
    bool has_pending;
    bool drop_stale;
    Uint64 dropped_frames;
    bool batching;
    bool busy;
    bool writer_sleeping;
    bool main_waiting;
    bool stop;
    bool write_err;
    bool started;
} KITTY_AsyncWriter;

static void *KITTY_AsyncWriterMain(void *arg)
{
    KITTY_AsyncWriter *w = (KITTY_AsyncWriter *)arg;
    pthread_mutex_lock(&w->mu);
    for (;;) {
        while (!w->busy && !w->has_pending && !w->stop) {
            w->writer_sleeping = true;
            pthread_cond_wait(&w->cv_work, &w->mu);
            w->writer_sleeping = false;
        }
        if (!w->busy && w->has_pending) {
            char *tmp_buf = w->buf;
            size_t tmp_cap = w->cap;
            w->buf = w->pending_buf;
            w->cap = w->pending_cap;
            w->pending_buf = tmp_buf;
            w->pending_cap = tmp_cap;
            w->fd = w->pending_fd;
            w->len = w->pending_len;
            w->pending_len = 0;
            w->has_pending = false;
            w->busy = true;
        }
        if (!w->busy && w->stop) {
            break;
        }
        {
            const int fd = w->fd;
            const char *buf = w->buf;
            const size_t len = w->len;
            bool ok;
            pthread_mutex_unlock(&w->mu);
            ok = KITTY_WriteAll(fd, buf, len);
            pthread_mutex_lock(&w->mu);
            if (!ok) {
                w->write_err = true;
            }
            w->busy = false;
            w->len = 0;
            if (!w->has_pending && w->main_waiting) {
                pthread_cond_signal(&w->cv_idle);
            }
        }
    }
    pthread_mutex_unlock(&w->mu);
    return NULL;
}

static KITTY_AsyncWriter *KITTY_GetAsyncWriter(SDL_VideoData *vdata)
{
    KITTY_AsyncWriter *w;
    if (!vdata) {
        return NULL;
    }
    if (vdata->tx_async) {
        w = (KITTY_AsyncWriter *)vdata->tx_async;
        w->drop_stale = vdata->cfg_async_drop;
        return w;
    }
    w = (KITTY_AsyncWriter *)SDL_calloc(1, sizeof(KITTY_AsyncWriter));
    if (!w) {
        return NULL;
    }
    if (pthread_mutex_init(&w->mu, NULL) != 0) {
        SDL_free(w);
        return NULL;
    }
    if (pthread_cond_init(&w->cv_work, NULL) != 0) {
        pthread_mutex_destroy(&w->mu);
        SDL_free(w);
        return NULL;
    }
    if (pthread_cond_init(&w->cv_idle, NULL) != 0) {
        pthread_cond_destroy(&w->cv_work);
        pthread_mutex_destroy(&w->mu);
        SDL_free(w);
        return NULL;
    }
    if (pthread_create(&w->thread, NULL, KITTY_AsyncWriterMain, w) != 0) {
        pthread_cond_destroy(&w->cv_idle);
        pthread_cond_destroy(&w->cv_work);
        pthread_mutex_destroy(&w->mu);
        SDL_free(w);
        return NULL;
    }
    w->drop_stale = vdata->cfg_async_drop;
    w->started = true;
    vdata->tx_async = w;
    return w;
}

static char *KITTY_AsyncEnsureStage(KITTY_AsyncWriter *w, size_t need)
{
    size_t cap;
    char *p;
    if (w->stage_buf && w->stage_cap >= need) {
        return w->stage_buf;
    }
    cap = w->stage_cap ? w->stage_cap : 16384u;
    while (cap < need) {
        cap *= 2u;
    }
    p = (char *)SDL_realloc(w->stage_buf, cap);
    if (!p) {
        return NULL;
    }
    w->stage_buf = p;
    w->stage_cap = cap;
    return p;
}

static bool KITTY_AsyncSubmitStage(SDL_VideoData *vdata, KITTY_AsyncWriter *w, int fd, size_t len,
                                   bool droppable)
{
    bool prev_err;
    char *tmp_buf;
    size_t tmp_cap;
    const Uint64 st0 = (vdata && vdata->bench) ? SDL_GetTicksNS() : 0u;

    pthread_mutex_lock(&w->mu);
    if (droppable && w->drop_stale && w->busy) {
        /* Non-blocking latest-frame mailbox: swap stage into pending slot so the
         * app/emulator loop never stalls on a slow SSH/WAN PTY drain. */
        if (w->has_pending) {
            w->dropped_frames++;
            if (vdata) {
                vdata->async_dropped_frames = w->dropped_frames;
            }
        }
        prev_err = w->write_err;
        w->write_err = false;
        tmp_buf = w->pending_buf;
        tmp_cap = w->pending_cap;
        w->pending_buf = w->stage_buf;
        w->pending_cap = w->stage_cap;
        w->stage_buf = tmp_buf;
        w->stage_cap = tmp_cap;
        w->pending_fd = fd;
        w->pending_len = len;
        w->has_pending = true;
        w->stage_len = 0;
        pthread_mutex_unlock(&w->mu);
        if (st0) {
            vdata->last_ms_submit += (double)(SDL_GetTicksNS() - st0) / 1000000.0;
        }
        return !prev_err;
    }
    while (w->busy || w->has_pending) {
        w->main_waiting = true;
        pthread_cond_wait(&w->cv_idle, &w->mu);
        w->main_waiting = false;
    }
    prev_err = w->write_err;
    w->write_err = false;
    tmp_buf = w->buf;
    tmp_cap = w->cap;
    w->buf = w->stage_buf;
    w->cap = w->stage_cap;
    w->stage_buf = tmp_buf;
    w->stage_cap = tmp_cap;
    w->fd = fd;
    w->len = len;
    w->busy = true;
    w->stage_len = 0;
    if (w->writer_sleeping) {
        pthread_cond_signal(&w->cv_work);
    }
    pthread_mutex_unlock(&w->mu);
    if (st0) {
        vdata->last_ms_submit += (double)(SDL_GetTicksNS() - st0) / 1000000.0;
    }
    return !prev_err;
}

void KITTY_BeginAsyncBatch(SDL_VideoData *vdata)
{
    KITTY_AsyncWriter *w = KITTY_GetAsyncWriter(vdata);
    if (!w) {
        return;
    }
    w->stage_len = 0;
    w->batching = true;
}

bool KITTY_AppendRawAsyncApc(SDL_VideoData *vdata, const char *apc, size_t len)
{
    KITTY_AsyncWriter *w;
    if (!vdata || !apc || len == 0) {
        return true;
    }
    w = KITTY_GetAsyncWriter(vdata);
    if (w && w->batching) {
        char *dst;
        if (w->stage_len + len > KITTY_ASYNC_MAX_BYTES && w->stage_len > 0) {
            if (!KITTY_AsyncSubmitStage(vdata, w, vdata->tty_fd, w->stage_len, false)) {
                return false;
            }
        }
        dst = KITTY_AsyncEnsureStage(w, w->stage_len + len + 1u);
        if (!dst) {
            return false;
        }
        SDL_memcpy(dst + w->stage_len, apc, len);
        w->stage_len += len;
    } else if (w && len <= KITTY_ASYNC_MAX_BYTES) {
        char *dst = KITTY_AsyncEnsureStage(w, len + 1u);
        if (!dst) {
            return false;
        }
        SDL_memcpy(dst, apc, len);
        if (!KITTY_AsyncSubmitStage(vdata, w, vdata->tty_fd, len, false)) {
            return false;
        }
    } else {
        KITTY_FlushAsyncWriter(vdata);
        if (!KITTY_WriteAll(vdata->tty_fd, apc, len)) {
            return false;
        }
    }
    vdata->last_wire_bytes += len;
    vdata->total_wire_bytes += len;
    return true;
}

void KITTY_CancelAsyncBatch(SDL_VideoData *vdata)
{
    KITTY_AsyncWriter *w;
    if (!vdata || !vdata->tx_async) {
        return;
    }
    w = (KITTY_AsyncWriter *)vdata->tx_async;
    w->stage_len = 0;
    w->batching = false;
}

bool KITTY_CommitAsyncBatch(SDL_VideoData *vdata)
{
    KITTY_AsyncWriter *w;
    size_t len;
    if (!vdata || !vdata->tx_async) {
        return true;
    }
    w = (KITTY_AsyncWriter *)vdata->tx_async;
    len = w->stage_len;
    w->batching = false;
    w->stage_len = 0;
    if (len == 0) {
        return true;
    }
    if (!KITTY_AsyncSubmitStage(vdata, w, vdata->tty_fd, len, false)) {
        return SDL_SetError("kitty async batch write failed");
    }
    return true;
}

void KITTY_FlushAsyncWriter(SDL_VideoData *vdata)
{
    KITTY_AsyncWriter *w;
    if (!vdata || !vdata->tx_async) {
        return;
    }
    w = (KITTY_AsyncWriter *)vdata->tx_async;
    pthread_mutex_lock(&w->mu);
    while (w->busy || w->has_pending) {
        w->main_waiting = true;
        pthread_cond_wait(&w->cv_idle, &w->mu);
        w->main_waiting = false;
    }
    pthread_mutex_unlock(&w->mu);
}

static void KITTY_DestroyAsyncWriter(SDL_VideoData *vdata)
{
    KITTY_AsyncWriter *w;
    if (!vdata || !vdata->tx_async) {
        return;
    }
    w = (KITTY_AsyncWriter *)vdata->tx_async;
    if (w->started) {
        pthread_mutex_lock(&w->mu);
        w->stop = true;
        pthread_cond_signal(&w->cv_work);
        pthread_mutex_unlock(&w->mu);
        pthread_join(w->thread, NULL);
        w->started = false;
    }
    pthread_cond_destroy(&w->cv_idle);
    pthread_cond_destroy(&w->cv_work);
    pthread_mutex_destroy(&w->mu);
    SDL_free(w->buf);
    SDL_free(w->stage_buf);
    SDL_free(w->pending_buf);
    SDL_free(w);
    vdata->tx_async = NULL;
}

/*
 * Background POSIX SHM slot pre-allocator & async munmap/close pool.
 * Keeps 1 freshly created, ftruncated, mmapped SHM segment ready so
 * KITTY_TransmitShm avoids shm_open/ftruncate/mmap/munmap/close syscalls on
 * the app's present critical path while honoring Kitty's unique-name unlink rule.
 */
typedef struct KITTY_ShmPool
{
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool started;
    bool stop;
    Uint32 seq;

    bool ready_valid;
    char ready_name[80];
    int ready_fd;
    void *ready_map;
    size_t ready_len;

    size_t want_len;

    bool retire_valid;
    int retire_fd;
    void *retire_map;
    size_t retire_len;
} KITTY_ShmPool;

static void *KITTY_ShmPoolMain(void *arg)
{
    KITTY_ShmPool *p = (KITTY_ShmPool *)arg;
    pthread_mutex_lock(&p->mu);
    for (;;) {
        while (!p->stop && !p->retire_valid &&
               !(p->want_len > 0 && (!p->ready_valid || p->ready_len != p->want_len))) {
            pthread_cond_wait(&p->cv, &p->mu);
        }
        if (p->retire_valid) {
            void *rmap = p->retire_map;
            size_t rlen = p->retire_len;
            int rfd = p->retire_fd;
            p->retire_valid = false;
            p->retire_map = MAP_FAILED;
            p->retire_fd = -1;
            pthread_mutex_unlock(&p->mu);
            if (rmap != MAP_FAILED && rlen > 0) {
                munmap(rmap, rlen);
            }
            if (rfd >= 0) {
                close(rfd);
            }
            pthread_mutex_lock(&p->mu);
            continue;
        }
        if (p->stop) {
            break;
        }
        if (p->want_len > 0 && (!p->ready_valid || p->ready_len != p->want_len)) {
            char old_name[80];
            void *old_map = MAP_FAILED;
            size_t old_len = 0;
            int old_fd = -1;
            bool had_old = p->ready_valid;
            size_t need_len = p->want_len;
            Uint32 seq = ++p->seq;
            char new_name[80];
            int new_fd;
            void *new_map = MAP_FAILED;

            if (had_old) {
                SDL_strlcpy(old_name, p->ready_name, sizeof(old_name));
                old_map = p->ready_map;
                old_len = p->ready_len;
                old_fd = p->ready_fd;
                p->ready_valid = false;
                p->ready_map = MAP_FAILED;
                p->ready_fd = -1;
                p->ready_len = 0;
            }
            pthread_mutex_unlock(&p->mu);

            if (had_old) {
                if (old_map != MAP_FAILED && old_len > 0) {
                    munmap(old_map, old_len);
                }
                if (old_fd >= 0) {
                    close(old_fd);
                }
                shm_unlink(old_name);
            }

            SDL_snprintf(new_name, sizeof(new_name), "/sk-%x-p-%x", (unsigned)getpid(), (unsigned)seq);
            new_fd = shm_open(new_name, O_CREAT | O_RDWR | O_EXCL, 0600);
            if (new_fd < 0 && errno == EEXIST) {
                shm_unlink(new_name);
                new_fd = shm_open(new_name, O_CREAT | O_RDWR | O_EXCL, 0600);
            }
            if (new_fd >= 0) {
                if (ftruncate(new_fd, (off_t)need_len) == 0) {
                    new_map = mmap(NULL, need_len, PROT_READ | PROT_WRITE, MAP_SHARED, new_fd, 0);
                    if (new_map != MAP_FAILED) {
                        /* Pre-fault every 4 KB page on the background thread so hot-path
                         * memcpy incurs zero minor page faults. */
                        size_t pg;
                        for (pg = 0; pg < need_len; pg += 4096u) {
                            ((volatile Uint8 *)new_map)[pg] = 0u;
                        }
                    }
                }
                if (new_map == MAP_FAILED) {
                    close(new_fd);
                    shm_unlink(new_name);
                    new_fd = -1;
                }
            }

            pthread_mutex_lock(&p->mu);
            if (new_fd >= 0 && new_map != MAP_FAILED) {
                if (!p->stop && p->want_len == need_len && !p->ready_valid) {
                    SDL_strlcpy(p->ready_name, new_name, sizeof(p->ready_name));
                    p->ready_fd = new_fd;
                    p->ready_map = new_map;
                    p->ready_len = need_len;
                    p->ready_valid = true;
                } else {
                    pthread_mutex_unlock(&p->mu);
                    munmap(new_map, need_len);
                    close(new_fd);
                    shm_unlink(new_name);
                    pthread_mutex_lock(&p->mu);
                }
            } else {
                /* Avoid tight spin on transient SHM failure. */
                p->want_len = 0;
            }
        }
    }
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

static KITTY_ShmPool *KITTY_GetShmPool(SDL_VideoData *vdata)
{
    KITTY_ShmPool *p;
    if (!vdata) {
        return NULL;
    }
    if (vdata->tx_shm_pool) {
        return (KITTY_ShmPool *)vdata->tx_shm_pool;
    }
    p = (KITTY_ShmPool *)SDL_calloc(1, sizeof(KITTY_ShmPool));
    if (!p) {
        return NULL;
    }
    p->ready_fd = -1;
    p->ready_map = MAP_FAILED;
    p->retire_fd = -1;
    p->retire_map = MAP_FAILED;
    if (pthread_mutex_init(&p->mu, NULL) != 0) {
        SDL_free(p);
        return NULL;
    }
    if (pthread_cond_init(&p->cv, NULL) != 0) {
        pthread_mutex_destroy(&p->mu);
        SDL_free(p);
        return NULL;
    }
    if (pthread_create(&p->thread, NULL, KITTY_ShmPoolMain, p) != 0) {
        pthread_cond_destroy(&p->cv);
        pthread_mutex_destroy(&p->mu);
        SDL_free(p);
        return NULL;
    }
    p->started = true;
    vdata->tx_shm_pool = p;
    return p;
}

static void KITTY_DestroyShmPool(SDL_VideoData *vdata)
{
    KITTY_ShmPool *p;
    if (!vdata || !vdata->tx_shm_pool) {
        return;
    }
    p = (KITTY_ShmPool *)vdata->tx_shm_pool;
    if (p->started) {
        pthread_mutex_lock(&p->mu);
        p->stop = true;
        pthread_cond_signal(&p->cv);
        pthread_mutex_unlock(&p->mu);
        pthread_join(p->thread, NULL);
        p->started = false;
    }
    if (p->ready_valid) {
        if (p->ready_map != MAP_FAILED && p->ready_len > 0) {
            munmap(p->ready_map, p->ready_len);
        }
        if (p->ready_fd >= 0) {
            close(p->ready_fd);
        }
        shm_unlink(p->ready_name);
    }
    if (p->retire_valid) {
        if (p->retire_map != MAP_FAILED && p->retire_len > 0) {
            munmap(p->retire_map, p->retire_len);
        }
        if (p->retire_fd >= 0) {
            close(p->retire_fd);
        }
    }
    pthread_cond_destroy(&p->cv);
    pthread_mutex_destroy(&p->mu);
    SDL_free(p);
    vdata->tx_shm_pool = NULL;
}

/*
 * Free persistent transmit scratch buffers and reusable z_stream on vdata.
 */
void KITTY_FreeTransmitBuffers(SDL_VideoData *vdata)
{
    if (!vdata) {
        return;
    }
    KITTY_DestroyAsyncWriter(vdata);
    KITTY_DestroyShmPool(vdata);
    KITTY_FreeParallelZlib(vdata);
    KITTY_FreeMultiRectCtx(vdata);
#ifdef SDL_KITTY_HAVE_LIBDEFLATE
    if (vdata->tx_ld_comp) {
        libdeflate_free_compressor((struct libdeflate_compressor *)vdata->tx_ld_comp);
        vdata->tx_ld_comp = NULL;
        vdata->tx_ld_level = 0;
    }
#endif
    if (vdata->tx_zstream) {
        deflateEnd((z_stream *)vdata->tx_zstream);
        SDL_free(vdata->tx_zstream);
        vdata->tx_zstream = NULL;
    }
    SDL_free(vdata->tx_z_buf);
    vdata->tx_z_buf = NULL;
    vdata->tx_z_cap = 0;
    SDL_free(vdata->tx_b64_buf);
    vdata->tx_b64_buf = NULL;
    vdata->tx_b64_cap = 0;
}

static char *KITTY_EnsureB64Buf(SDL_VideoData *vdata, size_t need)
{
    char *p;
    if (vdata->tx_b64_buf && vdata->tx_b64_cap >= need) {
        return vdata->tx_b64_buf;
    }
    p = (char *)SDL_realloc(vdata->tx_b64_buf, need);
    if (!p) {
        return NULL;
    }
    vdata->tx_b64_buf = p;
    vdata->tx_b64_cap = need;
    return p;
}

static Uint8 *KITTY_EnsureZBuf(SDL_VideoData *vdata, size_t need)
{
    Uint8 *p;
    if (vdata->tx_z_buf && vdata->tx_z_cap >= need) {
        return vdata->tx_z_buf;
    }
    p = (Uint8 *)SDL_realloc(vdata->tx_z_buf, need);
    if (!p) {
        return NULL;
    }
    vdata->tx_z_buf = p;
    vdata->tx_z_cap = need;
    return p;
}

static KITTY_ParallelZlibCtx *KITTY_EnsureParallelZlibCtx(SDL_VideoData *vdata)
{
    KITTY_ParallelZlibCtx *ctx = (KITTY_ParallelZlibCtx *)vdata->tx_pz_ctx;
    int i;
    if (ctx) {
        return ctx;
    }
    ctx = (KITTY_ParallelZlibCtx *)SDL_calloc(1, sizeof(KITTY_ParallelZlibCtx));
    if (!ctx) {
        return NULL;
    }
    {
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        int max_s = (ncpu >= KITTY_PZ_MAX_SLICES) ? KITTY_PZ_MAX_SLICES
                                                  : (ncpu >= 2 ? (int)ncpu : 2);
        bool init_ok = true;
        const int pz_level = (vdata->cfg_zlib_level >= 1 && vdata->cfg_zlib_level <= 9)
                                 ? vdata->cfg_zlib_level
                                 : 3;
        ctx->max_slices = max_s;
        for (i = 0; i < max_s; ++i) {
            /* Default level 3 stays on Apple's fast deflate path while shrinking
             * wire bytes enough to reduce overlapped PTY drain time; override
             * with SDL_KITTY_ZLIB_LEVEL=1..9 (e.g. 4 for ~2x smaller wire over SSH). */
            if (deflateInit2(&ctx->slices[i].stream, pz_level, Z_DEFLATED, -15, 8,
                             Z_DEFAULT_STRATEGY) != Z_OK) {
                init_ok = false;
                break;
            }
            ctx->slices[i].stream_init = true;
        }
        vdata->tx_pz_ctx = ctx;
        if (!init_ok) {
            KITTY_FreeParallelZlib(vdata);
            return NULL;
        }
    }
    return ctx;
}

static bool KITTY_SliceScaleEnabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = SDL_getenv("SDL_KITTY_SLICE_SCALE");
        cached = (env && env[0] == '0') ? 0 : 1;
    }
    return cached != 0;
}

static int KITTY_ChooseParallelSlices(int max_slices, size_t raw_len)
{
    int n_slices;
    const size_t full_thresh = KITTY_SliceScaleEnabled() ? ((size_t)1024u * 1024u) : ((size_t)1536u * 1024u);
    if (raw_len >= full_thresh) {
        n_slices = max_slices;
    } else if (raw_len >= 512u * 1024u) {
        n_slices = 12;
    } else if (raw_len >= 256u * 1024u) {
        n_slices = 8;
    } else {
        n_slices = 4;
    }
    if (n_slices > max_slices) {
        n_slices = max_slices;
    }
    if (n_slices < 2) {
        n_slices = 2;
    }
    return n_slices;
}

static bool KITTY_AssembleParallelZlib(SDL_VideoData *vdata, KITTY_ParallelZlibCtx *ctx, int n_slices,
                                       Uint8 **out_buf, size_t *out_len)
{
    int i;
    size_t total = 2u + 4u; /* 2B zlib header + 4B adler32 trailer */
    Uint8 *dst;
    uLong combined;
    size_t pos;

    for (i = 0; i < n_slices; ++i) {
        if (!ctx->slices[i].ok) {
            return false;
        }
        total += ctx->slices[i].out_len;
    }
    dst = KITTY_EnsureZBuf(vdata, total);
    if (!dst) {
        return false;
    }
    combined = ctx->slices[0].adler;
    pos = 2u;
    dst[0] = 0x78u; /* CM=8 deflate, CINFO=7 (32K window) */
    dst[1] = 0x01u; /* FLEVEL=0, FCHECK=1 (0x7801 % 31 == 0) */
    for (i = 0; i < n_slices; ++i) {
        SDL_memcpy(dst + pos, ctx->slices[i].out_buf, ctx->slices[i].out_len);
        pos += ctx->slices[i].out_len;
        if (i > 0) {
            combined = adler32_combine(combined, ctx->slices[i].adler,
                                       (z_off_t)ctx->slices[i].in_len);
        }
    }
    dst[pos + 0] = (Uint8)((combined >> 24) & 0xFFu);
    dst[pos + 1] = (Uint8)((combined >> 16) & 0xFFu);
    dst[pos + 2] = (Uint8)((combined >> 8) & 0xFFu);
    dst[pos + 3] = (Uint8)(combined & 0xFFu);
    *out_buf = dst;
    *out_len = total;
    return true;
}

/*
 * Strided zero-copy parallel-pack + parallel-zlib directly from full-FB
 * rgb_scratch for large a=f dirty rectangles (>= 128 KB). Each worker packs
 * only its row band into an L2-hot slice buffer, hashes adler32, and deflates.
 */
static bool KITTY_ZlibCompressRect(SDL_VideoData *vdata, const Uint8 *rgb_scratch,
                                   int fb_w, int fb_h, const SDL_Rect *rect, int bpp,
                                   Uint8 **out_buf, size_t *out_len)
{
    const Uint64 zt0 = (vdata && vdata->bench) ? SDL_GetTicksNS() : 0u;
    KITTY_ParallelZlibCtx *ctx;
    size_t row_bytes, src_stride, raw_len;
    int n_slices, i;

    if (!vdata || !rgb_scratch || !rect || !out_buf || !out_len ||
        fb_w <= 0 || fb_h <= 0 || rect->w <= 0 || rect->h < 4 ||
        rect->x < 0 || rect->y < 0 || rect->x + rect->w > fb_w || rect->y + rect->h > fb_h) {
        return false;
    }
    row_bytes = (size_t)rect->w * (size_t)bpp;
    src_stride = (size_t)fb_w * (size_t)bpp;
    raw_len = row_bytes * (size_t)rect->h;
    if (raw_len < KITTY_PZ_MIN_BYTES) {
        return false;
    }

    ctx = KITTY_EnsureParallelZlibCtx(vdata);
    if (!ctx) {
        return false;
    }
    n_slices = KITTY_ChooseParallelSlices(ctx->max_slices, raw_len);
    if (n_slices > rect->h) {
        n_slices = rect->h;
    }
    ctx->src = rgb_scratch + ((size_t)rect->y * (size_t)fb_w + (size_t)rect->x) * (size_t)bpp;
    ctx->strided = true;
    ctx->row_bytes = row_bytes;
    ctx->src_stride = src_stride;
    ctx->active_slices = n_slices;

    for (i = 0; i < n_slices; ++i) {
        KITTY_ParallelZlibSlice *sl = &ctx->slices[i];
        const int y0 = (i * rect->h) / n_slices;
        const int y1 = ((i + 1) * rect->h) / n_slices;
        const size_t slen = (size_t)(y1 - y0) * row_bytes;
        const size_t sbound = (size_t)deflateBound(&sl->stream, (uLong)slen) + 16u;
        sl->y0 = y0;
        sl->y1 = y1;
        sl->in_len = slen;
        if (row_bytes != src_stride && sl->in_cap < slen) {
            Uint8 *nb = (Uint8 *)SDL_realloc(sl->in_buf, slen);
            if (!nb) {
                return false;
            }
            sl->in_buf = nb;
            sl->in_cap = slen;
        }
        if (sl->out_cap < sbound) {
            Uint8 *nb = (Uint8 *)SDL_realloc(sl->out_buf, sbound);
            if (!nb) {
                return false;
            }
            sl->out_buf = nb;
            sl->out_cap = sbound;
        }
    }

    KITTY_ParallelFor((size_t)n_slices, KITTY_ParallelZlibWorker, ctx);
    if (!KITTY_AssembleParallelZlib(vdata, ctx, n_slices, out_buf, out_len)) {
        return false;
    }
    if (zt0) {
        vdata->last_ms_compress += (double)(SDL_GetTicksNS() - zt0) / 1000000.0;
    }
    return true;
}

/*
 * Compress src into vdata->tx_z_buf reusing a persistent z_stream (deflateReset)
 * so we never pay deflateInit/deflateEnd (~256 KB alloc+memset) per frame/rect.
 */
static bool KITTY_ZlibCompress(SDL_VideoData *vdata, const Uint8 *src, size_t src_len,
                               Uint8 **out_buf, size_t *out_len)
{
    z_stream *zs;
    uLongf bound;
    Uint8 *dst;
    int zerr;
    const Uint64 zt0 = (vdata && vdata->bench) ? SDL_GetTicksNS() : 0u;

    if (!vdata || !src || src_len == 0 || !out_buf || !out_len) {
        return false;
    }

    /* Multi-core RFC 1950 zlib for large full-frame payloads: up to 24 raw
     * deflate slices concatenated via Z_SYNC_FLUSH + Z_FINISH + adler32_combine. */
    if (src_len >= KITTY_PZ_MIN_BYTES) {
        KITTY_ParallelZlibCtx *ctx = KITTY_EnsureParallelZlibCtx(vdata);
        int i;
        if (ctx) {
            const int n_slices = KITTY_ChooseParallelSlices(ctx->max_slices, src_len);
            const size_t base = src_len / (size_t)n_slices;
            size_t off = 0;
            bool cap_ok = true;
            ctx->src = src;
            ctx->strided = false;
            ctx->active_slices = n_slices;
            for (i = 0; i < n_slices; ++i) {
                KITTY_ParallelZlibSlice *sl = &ctx->slices[i];
                const size_t slen = (i + 1 == n_slices) ? (src_len - off) : base;
                const size_t sbound = (size_t)deflateBound(&sl->stream, (uLong)slen) + 16u;
                sl->off = off;
                sl->in_len = slen;
                off += slen;
                if (sl->out_cap < sbound) {
                    Uint8 *nb = (Uint8 *)SDL_realloc(sl->out_buf, sbound);
                    if (!nb) {
                        cap_ok = false;
                        break;
                    }
                    sl->out_buf = nb;
                    sl->out_cap = sbound;
                }
            }
            if (cap_ok) {
                KITTY_ParallelFor((size_t)n_slices, KITTY_ParallelZlibWorker, ctx);
                if (KITTY_AssembleParallelZlib(vdata, ctx, n_slices, out_buf, out_len)) {
                    if (zt0) {
                        vdata->last_ms_compress += (double)(SDL_GetTicksNS() - zt0) / 1000000.0;
                    }
                    return true;
                }
            }
        }
    }
#ifdef SDL_KITTY_HAVE_LIBDEFLATE
    {
        const int ld_level = (vdata->cfg_zlib_level >= 1 && vdata->cfg_zlib_level <= 12)
                                 ? vdata->cfg_zlib_level
                                 : 1;
        struct libdeflate_compressor *comp = (struct libdeflate_compressor *)vdata->tx_ld_comp;
        size_t bound_ld, zlen;
        if (!comp || vdata->tx_ld_level != ld_level) {
            if (comp) {
                libdeflate_free_compressor(comp);
            }
            comp = libdeflate_alloc_compressor(ld_level);
            vdata->tx_ld_comp = comp;
            vdata->tx_ld_level = comp ? ld_level : 0;
        }
        if (comp) {
            bound_ld = libdeflate_zlib_compress_bound(comp, src_len);
            dst = KITTY_EnsureZBuf(vdata, bound_ld);
            if (!dst) {
                return false;
            }
            zlen = libdeflate_zlib_compress(comp, src, src_len, dst, bound_ld);
            if (zlen > 0) {
                *out_buf = dst;
                *out_len = zlen;
                if (zt0) {
                    vdata->last_ms_compress += (double)(SDL_GetTicksNS() - zt0) / 1000000.0;
                }
                return true;
            }
        }
    }
#endif
    if (!vdata->tx_zstream) {
        const int serial_level = (vdata->cfg_zlib_level >= 1 && vdata->cfg_zlib_level <= 9)
                                     ? vdata->cfg_zlib_level
                                     : Z_BEST_SPEED;
        zs = (z_stream *)SDL_calloc(1, sizeof(z_stream));
        if (!zs) {
            return false;
        }
        zerr = deflateInit2(zs, serial_level, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY);
        if (zerr != Z_OK) {
            SDL_free(zs);
            return SDL_SetError("zlib deflateInit2 failed (%d)", zerr);
        }
        vdata->tx_zstream = zs;
    } else {
        zs = (z_stream *)vdata->tx_zstream;
        zerr = deflateReset(zs);
        if (zerr != Z_OK) {
            return SDL_SetError("zlib deflateReset failed (%d)", zerr);
        }
    }

    bound = deflateBound(zs, (uLong)src_len);
    dst = KITTY_EnsureZBuf(vdata, (size_t)bound);
    if (!dst) {
        return false;
    }

    zs->next_in = (Bytef *)src;
    zs->avail_in = (uInt)src_len;
    zs->next_out = (Bytef *)dst;
    zs->avail_out = (uInt)bound;

    zerr = deflate(zs, Z_FINISH);
    if (zerr != Z_STREAM_END) {
        return SDL_SetError("zlib deflate failed (%d)", zerr);
    }

    *out_buf = dst;
    *out_len = (size_t)zs->total_out;
    if (zt0) {
        vdata->last_ms_compress += (double)(SDL_GetTicksNS() - zt0) / 1000000.0;
    }
    return true;
}

/*
 * Chunked direct (t=d) a=T transmit: stream-encode base64 in L1/L2-friendly
 * 48 KB raw -> 64 KB b64 blocks directly to the tty so the terminal reader
 * starts draining immediately while keeping exact APC chunk_cap boundaries.
 * extra_keys may add o=z or overlay z/X/Y. out_wire_bytes gets bytes sent.
 */
static bool KITTY_ParB64Enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = SDL_getenv("SDL_KITTY_PAR_B64");
        cached = (env && env[0] == '0') ? 0 : 1;
    }
    return cached != 0;
}

static size_t KITTY_Base64EncodeParallel(const Uint8 *src, size_t src_len, char *dst, size_t dst_cap)
{
#ifdef SDL_KITTY_HAVE_LIBKITTYOPS
    if (src_len >= (size_t)448 * 1024u && KITTY_ParB64Enabled()) {
        return kops_base64_encode(src, src_len, dst, dst_cap);
    }
#endif
    return KITTY_Base64Encode(src, src_len, dst, dst_cap);
}

static bool KITTY_AsyncMultiChunkEnabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = SDL_getenv("SDL_KITTY_ASYNC_MULTICHUNK");
        cached = (env && env[0] == '0') ? 0 : 1;
    }
    return cached != 0;
}

static bool KITTY_TransmitDirectPayload(SDL_VideoData *vdata, int fd, Uint32 image_id, int w, int h,
                                        int place_cols, int place_rows,
                                        const char *extra_keys,
                                        const Uint8 *payload, size_t payload_len,
                                        int kitty_f, bool home_cursor,
                                        size_t chunk_bytes,
                                        size_t *out_wire_bytes)
{
    const size_t b64_total = ((payload_len + 2u) / 3u) * 4u;
    const size_t chunk_cap = chunk_bytes > 0 ? chunk_bytes : KITTY_CHUNK_DEFAULT;
    const bool mc_async = KITTY_AsyncMultiChunkEnabled();
    size_t wire = 0;

    if (payload_len == 0) {
        return SDL_SetError("base64 encode failed");
    }

    /* Prefer KITTY_WritePlaceOrigin at the call site (viewport CUP). This
     * fallback homes to 1;1 when a caller still passes home_cursor. */
    if (home_cursor) {
        KITTY_FlushAsyncWriter(vdata);
        if (!KITTY_WriteAll(fd, "\033[H", 3)) {
            return false;
        }
        wire += 3;
    }

    /* Single- or multi-chunk payloads <= KITTY_ASYNC_MAX_BYTES: encode directly
     * into the double-buffered async PTY writer stage buffer so the previous
     * frame's PTY drain overlaps this frame's CPU work (1 coalesced write). */
    if (!home_cursor &&
        ((mc_async && b64_total <= KITTY_ASYNC_MAX_BYTES) ||
         (!mc_async && b64_total <= KITTY_ASYNC_MAX_BYTES && b64_total <= chunk_cap))) {
        KITTY_AsyncWriter *aw = KITTY_GetAsyncWriter(vdata);
        const size_t raw_per_chunk = (chunk_cap >= 4u) ? ((chunk_cap / 4u) * 3u) : 3072u;
        const size_t n_chunks = (b64_total <= chunk_cap)
                                    ? 1u
                                    : ((payload_len + raw_per_chunk - 1u) / raw_per_chunk);
        const size_t est_wire = b64_total + n_chunks * 28u + 256u;
        if (aw && est_wire <= KITTY_ASYNC_MAX_BYTES) {
            size_t base;
            char *dst;
            size_t pos = 0;
            if (aw->batching && aw->stage_len + est_wire > KITTY_ASYNC_MAX_BYTES && aw->stage_len > 0) {
                if (!KITTY_AsyncSubmitStage(vdata, aw, fd, aw->stage_len, false)) {
                    return SDL_SetError("kitty async direct flush failed");
                }
            }
            base = aw->batching ? aw->stage_len : 0u;
            dst = KITTY_AsyncEnsureStage(aw, base + est_wire + 1u);
            if (!dst) {
                return false;
            }
            dst += base;
            if (n_chunks == 1u) {
                char header[256];
                char ctrl[192];
                const int ctrl_len = KITTY_FormatTransmitHeader(ctrl, sizeof(ctrl), 'd', image_id,
                                                                w, h, place_cols, place_rows,
                                                                false, extra_keys, 0, kitty_f);
                int header_len;
                size_t encoded;
                if (ctrl_len <= 0) {
                    return SDL_SetError("transmit header format failed");
                }
                header_len = SDL_snprintf(header, sizeof(header), "\033_G%s;", ctrl);
                if (header_len <= 0) {
                    return SDL_SetError("header snprintf failed");
                }
                SDL_memcpy(dst, header, (size_t)header_len);
                encoded = KITTY_Base64EncodeParallel(payload, payload_len, dst + header_len, b64_total + 1u);
                if (encoded == 0) {
                    return SDL_SetError("base64 encode failed");
                }
                dst[(size_t)header_len + encoded] = '\033';
                dst[(size_t)header_len + encoded + 1u] = '\\';
                pos = (size_t)header_len + encoded + 2u;
            } else {
                size_t raw_off = 0;
                bool first = true;
                while (raw_off < payload_len) {
                    const size_t take = (payload_len - raw_off > raw_per_chunk)
                                            ? raw_per_chunk
                                            : (payload_len - raw_off);
                    const bool more = (raw_off + take < payload_len);
                    char header[256];
                    int header_len;
                    size_t c_b64 = ((take + 2u) / 3u) * 4u;
                    size_t encoded;
                    if (first) {
                        char ctrl[192];
                        const int ctrl_len = KITTY_FormatTransmitHeader(ctrl, sizeof(ctrl), 'd', image_id,
                                                                        w, h, place_cols, place_rows,
                                                                        more, extra_keys, 0, kitty_f);
                        if (ctrl_len <= 0) {
                            return SDL_SetError("transmit header format failed");
                        }
                        header_len = SDL_snprintf(header, sizeof(header), "\033_G%s;", ctrl);
                        first = false;
                    } else {
                        header_len = SDL_snprintf(header, sizeof(header), "\033_Gm=%d;", more ? 1 : 0);
                    }
                    if (header_len <= 0) {
                        return SDL_SetError("header snprintf failed");
                    }
                    SDL_memcpy(dst + pos, header, (size_t)header_len);
                    pos += (size_t)header_len;
                    encoded = KITTY_Base64Encode(payload + raw_off, take, dst + pos, c_b64 + 1u);
                    if (encoded == 0) {
                        return SDL_SetError("base64 encode failed");
                    }
                    pos += encoded;
                    dst[pos++] = '\033';
                    dst[pos++] = '\\';
                    raw_off += take;
                }
            }
            wire = pos;
            if (aw->batching) {
                aw->stage_len = base + wire;
            } else if (!KITTY_AsyncSubmitStage(vdata, aw, fd, wire, true)) {
                return SDL_SetError("kitty async write failed");
            }
            if (out_wire_bytes) {
                *out_wire_bytes = wire;
            }
            return true;
        }
    }

    if (vdata->tx_async && ((KITTY_AsyncWriter *)vdata->tx_async)->batching) {
        KITTY_CommitAsyncBatch(vdata);
    }
    KITTY_FlushAsyncWriter(vdata);

    /* Small payloads (e.g. zlib-compressed frames <= 192 KB) fit in L2 and
     * go out in a single writev() call; large raw payloads stream in 48 KB raw
     * -> 64 KB b64 blocks so encoding overlaps PTY drain and avoids a multi-MB
     * b64 scratch buffer. */
    if (b64_total <= 196608u) {
        char *b64 = KITTY_EnsureB64Buf(vdata, b64_total + 1u);
        size_t encoded;
        size_t offset = 0;
        bool first = true;
        if (!b64) {
            return false;
        }
        encoded = KITTY_Base64Encode(payload, payload_len, b64, b64_total + 1u);
        if (encoded == 0) {
            return SDL_SetError("base64 encode failed");
        }
        while (offset < encoded) {
            size_t chunk = encoded - offset;
            int more;
            char header[256];
            int header_len;
            if (chunk > chunk_cap) {
                chunk = chunk_cap;
            }
            more = (offset + chunk < encoded) ? 1 : 0;
            if (first) {
                char ctrl[192];
                const int ctrl_len = KITTY_FormatTransmitHeader(ctrl, sizeof(ctrl), 'd', image_id,
                                                                w, h, place_cols, place_rows,
                                                                more != 0, extra_keys, 0, kitty_f);
                if (ctrl_len <= 0) {
                    return SDL_SetError("transmit header format failed");
                }
                header_len = SDL_snprintf(header, sizeof(header), "\033_G%s;", ctrl);
                first = false;
            } else {
                header_len = SDL_snprintf(header, sizeof(header), "\033_Gm=%d;", more);
            }
            if (header_len <= 0) {
                return SDL_SetError("header snprintf failed");
            }
            {
                struct iovec iov[3];
                iov[0].iov_base = header;
                iov[0].iov_len = (size_t)header_len;
                iov[1].iov_base = b64 + offset;
                iov[1].iov_len = chunk;
                iov[2].iov_base = (void *)"\033\\";
                iov[2].iov_len = 2;
                if (!KITTY_WritevAll(fd, iov, 3)) {
                    return false;
                }
            }
            wire += (size_t)header_len + chunk + 2u;
            offset += chunk;
        }
    } else {
        /* Stream base64 in 48 KB raw (64 KB b64) L1/L2-friendly slices while
         * respecting chunk_cap APC boundaries (aligned to 4-byte b64 quantum). */
        enum { RAW_SLICE = 49152 }; /* 48 KB raw -> 65536 B base64 */
        char *sbuf = KITTY_EnsureB64Buf(vdata, 65536u + 1u);
        size_t chunk_cap_aligned = (chunk_cap / 4u) * 4u;
        size_t raw_off = 0;
        size_t b64_off = 0;
        bool first = true;
        if (!sbuf) {
            return false;
        }
        if (chunk_cap_aligned < 4u) {
            chunk_cap_aligned = 4u;
        }
        while (raw_off < payload_len) {
            size_t chunk_b64_rem = b64_total - b64_off;
            int more;
            char header[256];
            int header_len;
            bool need_hdr = true;
            if (chunk_b64_rem > chunk_cap_aligned) {
                chunk_b64_rem = chunk_cap_aligned;
            }
            more = (b64_off + chunk_b64_rem < b64_total) ? 1 : 0;
            if (first) {
                char ctrl[192];
                const int ctrl_len = KITTY_FormatTransmitHeader(ctrl, sizeof(ctrl), 'd', image_id,
                                                                w, h, place_cols, place_rows,
                                                                more != 0, extra_keys, 0, kitty_f);
                if (ctrl_len <= 0) {
                    return SDL_SetError("transmit header format failed");
                }
                header_len = SDL_snprintf(header, sizeof(header), "\033_G%s;", ctrl);
                first = false;
            } else {
                header_len = SDL_snprintf(header, sizeof(header), "\033_Gm=%d;", more);
            }
            if (header_len <= 0) {
                return SDL_SetError("header snprintf failed");
            }
            wire += (size_t)header_len + chunk_b64_rem + 2u;

            while (chunk_b64_rem > 0) {
                size_t want_b64 = chunk_b64_rem;
                size_t raw_take;
                size_t enc;
                bool last_in_apc;
                if (want_b64 > 65536u) {
                    want_b64 = 65536u;
                }
                raw_take = (want_b64 / 4u) * 3u;
                if (raw_take > payload_len - raw_off) {
                    raw_take = payload_len - raw_off;
                }
                enc = KITTY_Base64Encode(payload + raw_off, raw_take, sbuf, 65536u + 1u);
                if (enc == 0) {
                    return SDL_SetError("base64 stream encode failed");
                }
                raw_off += raw_take;
                b64_off += enc;
                chunk_b64_rem -= enc;
                last_in_apc = (chunk_b64_rem == 0);
                {
                    struct iovec iov[3];
                    int niov = 0;
                    if (need_hdr) {
                        iov[niov].iov_base = header;
                        iov[niov].iov_len = (size_t)header_len;
                        niov++;
                        need_hdr = false;
                    }
                    iov[niov].iov_base = sbuf;
                    iov[niov].iov_len = enc;
                    niov++;
                    if (last_in_apc) {
                        iov[niov].iov_base = (void *)"\033\\";
                        iov[niov].iov_len = 2;
                        niov++;
                    }
                    if (!KITTY_WritevAll(fd, iov, niov)) {
                        return false;
                    }
                }
            }
        }
    }

    if (out_wire_bytes) {
        *out_wire_bytes = wire;
    }
    return true;
}

/*
 * zlib-compress RGB/RGBA then transmit as direct a=T with o=z.
 * out_raw_bytes receives compressed payload size (pre-base64).
 */
static bool KITTY_TransmitDirectZlib(SDL_VideoData *vdata, int fd, Uint32 image_id, const Uint8 *rgb, int w, int h,
                                     int place_cols, int place_rows, int kitty_f, bool home_cursor,
                                     size_t chunk_bytes, size_t *out_wire_bytes, size_t *out_raw_bytes)
{
    const int bpp = (kitty_f == 32) ? 4 : 3;
    const size_t raw_len = (size_t)w * (size_t)h * (size_t)bpp;
    Uint8 *compressed = NULL;
    size_t out_len = 0;
    if (!KITTY_ZlibCompress(vdata, rgb, raw_len, &compressed, &out_len)) {
        return false;
    }
    /* Adaptive bypass: if zlib expanded incompressible pixels, send raw without o=z. */
    if (out_len >= raw_len) {
        if (out_raw_bytes) {
            *out_raw_bytes = raw_len;
        }
        return KITTY_TransmitDirectPayload(vdata, fd, image_id, w, h, place_cols, place_rows,
                                           "", rgb, raw_len, kitty_f,
                                           home_cursor, chunk_bytes, out_wire_bytes);
    }
    if (out_raw_bytes) {
        *out_raw_bytes = out_len; /* compressed payload size (pre-b64) */
    }
    return KITTY_TransmitDirectPayload(vdata, fd, image_id, w, h, place_cols, place_rows,
                                       "o=z", compressed, out_len, kitty_f,
                                       home_cursor, chunk_bytes, out_wire_bytes);
}

/*
 * Transmit uncompressed RGB/RGBA as direct a=T (no o=z).
 * out_raw_bytes receives the raw pixel byte count.
 */
static bool KITTY_TransmitDirectRaw(SDL_VideoData *vdata, int fd, Uint32 image_id, const Uint8 *rgb, int w, int h,
                                    int place_cols, int place_rows, int kitty_f, bool home_cursor,
                                    size_t chunk_bytes, size_t *out_wire_bytes, size_t *out_raw_bytes)
{
    const int bpp = (kitty_f == 32) ? 4 : 3;
    const size_t raw_len = (size_t)w * (size_t)h * (size_t)bpp;
    if (out_raw_bytes) {
        *out_raw_bytes = raw_len;
    }
    return KITTY_TransmitDirectPayload(vdata, fd, image_id, w, h, place_cols, place_rows, "", rgb, raw_len,
                                       kitty_f, home_cursor, chunk_bytes, out_wire_bytes);
}

/*
 * POSIX SHM transmit (t=s): unique /sdl-kitty-* name per call, mmap+copy
 * pixels, send base64 path in one APC. Unlink on failure or when the
 * profile sets shm_unlink_after_send; otherwise the host unlinks.
 */
static bool KITTY_TransmitShm(SDL_VideoData *vdata, Uint32 image_id, const Uint8 *rgb, int w, int h,
                              int place_cols, int place_rows, int kitty_f, bool home_cursor)
{
    char name[80];
    const int bpp = (kitty_f == 32) ? 4 : 3;
    const size_t raw_len = (size_t)w * (size_t)h * (size_t)bpp;
    int shm_fd = -1;
    void *map = MAP_FAILED;
    bool ok = false;
    bool from_pool = false;
    KITTY_ShmPool *pool = NULL;
    int fd;

    if (!vdata) {
        return SDL_SetError("invalid SHM transmit");
    }
    fd = vdata->tty_fd;

    /* Fast path: pop a pre-created, pre-ftruncated, pre-mmapped SHM segment
     * from the background pool (zero shm_open/ftruncate/mmap on main thread). */
    pool = KITTY_GetShmPool(vdata);
    if (pool) {
        pthread_mutex_lock(&pool->mu);
        if (pool->ready_valid && pool->ready_len == raw_len) {
            SDL_strlcpy(name, pool->ready_name, sizeof(name));
            shm_fd = pool->ready_fd;
            map = pool->ready_map;
            pool->ready_valid = false;
            pool->ready_fd = -1;
            pool->ready_map = MAP_FAILED;
            pool->ready_len = 0;
            from_pool = true;
        }
        pool->want_len = raw_len;
        pthread_cond_signal(&pool->cv);
        pthread_mutex_unlock(&pool->mu);
    }

    if (!from_pool) {
        const Uint32 seq = ++vdata->shm_seq;
        /* Keep name well under macOS PSHMNAMLEN (31 bytes). Unique per (pid, id, seq)
         * so skip the guaranteed-ENOENT pre-unlink unless EEXIST actually happens. */
        SDL_snprintf(name, sizeof(name), "/sk-%x-%x-%x", (unsigned)getpid(), (unsigned)image_id,
                     (unsigned)seq);

        shm_fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
        if (shm_fd < 0 && errno == EEXIST) {
            shm_unlink(name);
            shm_fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
        }
        if (shm_fd < 0) {
            return SDL_SetError("shm_open failed: %s", strerror(errno));
        }
        if (ftruncate(shm_fd, (off_t)raw_len) != 0) {
            SDL_SetError("ftruncate shm failed: %s", strerror(errno));
            goto done;
        }
        map = mmap(NULL, raw_len, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
        if (map == MAP_FAILED) {
            SDL_SetError("mmap shm failed: %s", strerror(errno));
            goto done;
        }
    }
    SDL_memcpy(map, rgb, raw_len);

    {
        char name_b64[128];
        const size_t nlen = SDL_strlen(name);
        const size_t encoded = KITTY_Base64Encode((const Uint8 *)name, nlen, name_b64, sizeof(name_b64));
        char ctrl[192];
        char apc[400];
        int ctrl_len, apc_len;
        const bool client_unlink = (vdata->term_profile && vdata->term_profile->shm_unlink_after_send);

        if (encoded == 0) {
            SDL_SetError("shm name base64 failed");
            goto done;
        }
        if (home_cursor && !KITTY_WritePlaceOrigin(vdata)) {
            goto done;
        }
        ctrl_len = KITTY_FormatTransmitHeader(ctrl, sizeof(ctrl), 's', image_id,
                                              w, h, place_cols, place_rows,
                                              false, NULL, raw_len, kitty_f);
        if (ctrl_len <= 0) {
            SDL_SetError("shm header format failed");
            goto done;
        }
        apc_len = SDL_snprintf(apc, sizeof(apc), "\033_G%s;%s\033\\", ctrl, name_b64);
        if (apc_len <= 0 || (size_t)apc_len >= sizeof(apc)) {
            SDL_SetError("shm apc snprintf failed");
            goto done;
        }
        if (!home_cursor && !client_unlink) {
            KITTY_AsyncWriter *aw = KITTY_GetAsyncWriter(vdata);
            if (aw) {
                char *dst = KITTY_AsyncEnsureStage(aw, (size_t)apc_len + 1u);
                if (dst) {
                    SDL_memcpy(dst, apc, (size_t)apc_len);
                    if (!KITTY_AsyncSubmitStage(vdata, aw, fd, (size_t)apc_len, false)) {
                        SDL_SetError("kitty async shm write failed");
                        goto done;
                    }
                    ok = true;
                }
            }
        }
        if (!ok) {
            KITTY_FlushAsyncWriter(vdata);
            if (!KITTY_WriteAll(fd, apc, (size_t)apc_len)) {
                goto done;
            }
            ok = true;
        }
    }

done:
    if (ok && pool && map != MAP_FAILED && shm_fd >= 0 &&
        !(vdata->term_profile && vdata->term_profile->shm_unlink_after_send)) {
        /* Retire munmap+close on the background pool thread to avoid VM churn on main thread. */
        bool retired = false;
        pthread_mutex_lock(&pool->mu);
        if (!pool->retire_valid) {
            pool->retire_map = map;
            pool->retire_len = raw_len;
            pool->retire_fd = shm_fd;
            pool->retire_valid = true;
            pthread_cond_signal(&pool->cv);
            retired = true;
        }
        pthread_mutex_unlock(&pool->mu);
        if (retired) {
            map = MAP_FAILED;
            shm_fd = -1;
        }
    }
    if (map != MAP_FAILED) {
        munmap(map, raw_len);
    }
    if (shm_fd >= 0) {
        close(shm_fd);
    }
    /* Protocol: the terminal unlinks after reading. Only unlink on failure, or
     * when the profile explicitly asks for client unlink (legacy / buggy hosts). */
    if (!ok || (vdata->term_profile && vdata->term_profile->shm_unlink_after_send)) {
        shm_unlink(name);
    }
    return ok;
}

/*
 * Return true when stdout is a tty and the host looks like a Kitty-protocol
 * terminal (SDL_HINT_VIDEO_DRIVER, or the environment names a terminal in
 * terminals.toml).
 */
bool KITTY_ProbeSupport(void)
{
    /* Need a tty for graphics out; keyboard prefers stdin when available. */
    if (!isatty(STDOUT_FILENO) && !isatty(STDIN_FILENO)) {
        return false;
    }
    if (!isatty(STDOUT_FILENO)) {
        return false;
    }

    const char *hint = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    if (hint && SDL_strstr(hint, KITTYVID_DRIVER_NAME) != NULL) {
        return true;
    }

    /* The environment names a terminal in terminals.toml. */
    return KITTY_EnvMatchesLoadedProfile();
}

/*
 * Non-blocking drain of tty_in and clear the pending CSI/APC carry buffer.
 * Used before size queries so stale replies are not misparsed.
 */
static void KITTY_DrainTTY(SDL_VideoData *data)
{
    unsigned char junk[256];
    for (;;) {
        if (!KITTY_PollReadable(data->tty_in, 0)) {
            break;
        }
        if (read(data->tty_in, junk, sizeof(junk)) <= 0) {
            break;
        }
    }
    data->tty_pending_len = 0;
}

/*
 * Query cell size (CSI 16 t → 6;h;w t) and text-area pixels (CSI 14 t →
 * 4;h;w t). Prefer 14t for pixel_w/h; derive cells from area/grid if needed.
 */
static bool KITTY_QueryPixelSizeCSI(SDL_VideoData *data)
{
    static const char query[] = "\033[16t\033[14t";
    unsigned char buf[512];
    size_t total = 0;
    int cell_w = 0, cell_h = 0, area_w = 0, area_h = 0;
    int got_cell = 0, got_area = 0;

    KITTY_DrainTTY(data);
    if (!KITTY_WriteAll(data->tty_out, query, sizeof(query) - 1)) {
        return false;
    }

    for (int attempt = 0; attempt < 60 && !(got_cell && got_area); ++attempt) {
        if (!KITTY_PollReadable(data->tty_in, 25)) {
            continue;
        }
        {
            const ssize_t n = read(data->tty_in, buf + total, sizeof(buf) - 1 - total);
            if (n <= 0) {
                continue;
            }
            total += (size_t)n;
            buf[total] = '\0';
        }

        for (size_t i = 0; i + 3 < total; ++i) {
            int a = 0, b = 0, c = 0;
            char term = 0;
            if (buf[i] != 0x1b || buf[i + 1] != '[') {
                continue;
            }
            if (SDL_sscanf((const char *)buf + i + 2, "%d;%d;%d%c", &a, &b, &c, &term) == 4 && term == 't') {
                if (a == 6 && b > 0 && c > 0) {
                    cell_h = b;
                    cell_w = c;
                    got_cell = 1;
                } else if (a == 4 && b > 0 && c > 0) {
                    area_h = b;
                    area_w = c;
                    got_area = 1;
                }
            }
        }
        if (total >= sizeof(buf) - 1) {
            break;
        }
    }

    /* Prefer CSI 14t text-area pixels for the framebuffer. On Ghostty/Rex
     * probes, CSI 16t×grid matches 14t; still prefer 14t when both arrive. */
    if (got_area) {
        data->pixel_w = area_w;
        data->pixel_h = area_h;
    }
    if (got_cell) {
        data->cell_w = cell_w;
        data->cell_h = cell_h;
    } else if (got_area && data->cols > 0 && data->rows > 0) {
        data->cell_w = area_w / data->cols;
        data->cell_h = area_h / data->rows;
    }
    if (!got_area && data->cell_w > 0 && data->cell_h > 0 && data->cols > 0 && data->rows > 0) {
        data->pixel_w = data->cols * data->cell_w;
        data->pixel_h = data->rows * data->cell_h;
    }

    return data->pixel_w > 0 && data->pixel_h > 0 && data->cell_w > 0 && data->cell_h > 0;
}

/*
 * Set mouse_coord_w/h from cols×cell when known; else fall back to pixel_w/h.
 * Used if SGR-pixels (1016) ever disagree with CSI 14t.
 */
static void KITTY_UpdateMouseCoordSpace(SDL_VideoData *data)
{
    if (data->cols > 0 && data->rows > 0 && data->cell_w > 0 && data->cell_h > 0) {
        data->mouse_coord_w = data->cols * data->cell_w;
        data->mouse_coord_h = data->rows * data->cell_h;
    } else {
        data->mouse_coord_w = data->pixel_w;
        data->mouse_coord_h = data->pixel_h;
    }
}

/*
 * Optional size policy so a single-chunk texture fits hosts that drop huge
 * multi-chunk direct RGB (observed blank on Rex at ~2800×2000).
 * With place_cells, c/r stretch fills the pane; without it the image is
 * native 1:1 at the chosen size.
 *
 * SDL_KITTY_FB_FIXED=WxH — exact FB size (resize keeps pixels; a=p re-stretch).
 * SDL_KITTY_FB_MAX=W[xH] — aspect-fit into a max box (e.g. 800 or 800x600).
 * Unset → transport-aware profile soft-max (shm vs direct; docs/terminals.md).
 */
static void KITTY_ApplyFramebufferCapInner(SDL_VideoData *data);

/*
 * SDL_KITTY_PLACE_ASPECT: set the live viewport to the centred aspect-fit box
 * for the current grid, cell size and FB. An explicit SDL_KITTY_VIEWPORT wins.
 */
static void KITTY_FitAspectViewport(SDL_VideoData *data)
{
    int col, row, c, r;

    if (!data->place_aspect || !data->place_cells || data->vp_cols_req > 0) {
        return;
    }
    if (KITTY_FitAspectCells(data->cols, data->rows, data->cell_w, data->cell_h,
                             data->pixel_w, data->pixel_h, &col, &row, &c, &r)) {
        data->vp_col = col;
        data->vp_row = row;
        data->vp_cols = c;
        data->vp_rows = r;
    }
}

void KITTY_ApplyFramebufferCap(SDL_VideoData *data)
{
    if (!data) {
        return;
    }
    KITTY_ApplyFramebufferCapInner(data);
    KITTY_FitAspectViewport(data);
}

static void KITTY_ApplyFramebufferCapInner(SDL_VideoData *data)
{
    const char *fixed;
    const char *env;
    const KITTY_TerminalProfile *prof;
    int max_w = 0, max_h = 0;
    int w, h;

    if (!data) {
        return;
    }

    fixed = SDL_getenv("SDL_KITTY_FB_FIXED");
    if (fixed && *fixed &&
        !(fixed[0] == '0' || SDL_strcasecmp(fixed, "off") == 0 ||
          SDL_strcasecmp(fixed, "none") == 0)) {
        int fw = 0, fh = 0;
        if (SDL_sscanf(fixed, "%dx%d", &fw, &fh) != 2) {
            fw = (int)SDL_strtol(fixed, NULL, 10);
            fh = fw;
        }
        if (fw >= 16 && fh >= 16) {
            data->pixel_w = fw;
            data->pixel_h = fh;
            KITTY_UpdateMouseCoordSpace(data);
            return;
        }
    }

    env = SDL_getenv("SDL_KITTY_FB_MAX");
    if (env && (env[0] == '0' || SDL_strcasecmp(env, "off") == 0 ||
                SDL_strcasecmp(env, "none") == 0)) {
        return; /* explicit uncapped */
    }
    if (env && *env) {
        if (SDL_sscanf(env, "%dx%d", &max_w, &max_h) != 2) {
            max_w = (int)SDL_strtol(env, NULL, 10);
            max_h = max_w;
        }
    } else {
        prof = data->term_profile;
        if (prof) {
            const bool use_shm =
                (data->transmit_mode == KITTY_TRANSMIT_SHM && !data->shm_failed);
            if (use_shm && prof->default_fb_max_shm_w > 0 &&
                prof->default_fb_max_shm_h > 0) {
                max_w = prof->default_fb_max_shm_w;
                max_h = prof->default_fb_max_shm_h;
            } else if (!use_shm && prof->default_fb_max_direct_w > 0 &&
                       prof->default_fb_max_direct_h > 0) {
                max_w = prof->default_fb_max_direct_w;
                max_h = prof->default_fb_max_direct_h;
            } else if (prof->default_fb_max_w > 0 && prof->default_fb_max_h > 0) {
                max_w = prof->default_fb_max_w;
                max_h = prof->default_fb_max_h;
            }
        }
        if (max_w < 16 || max_h < 16) {
            return; /* profile says no default cap */
        }
    }
    if (max_w < 16 || max_h < 16) {
        return;
    }
    w = data->pixel_w;
    h = data->pixel_h;
    if (w <= max_w && h <= max_h) {
        return;
    }
    if (w > max_w) {
        h = h * max_w / w;
        w = max_w;
    }
    if (h > max_h) {
        w = w * max_h / h;
        h = max_h;
    }
    if (w < 1) {
        w = 1;
    }
    if (h < 1) {
        h = 1;
    }
    data->pixel_w = w;
    data->pixel_h = h;
    KITTY_UpdateMouseCoordSpace(data);
}

void KITTY_ApplyViewportEnv(SDL_VideoData *data)
{
    const char *vp;
    const char *alt;
    int col = 0, row = 0, w = 0, h = 0;

    if (!data) {
        return;
    }
    data->vp_col_req = 0;
    data->vp_row_req = 0;
    data->vp_cols_req = 0;
    data->vp_rows_req = 0;
    data->vp_col = 0;
    data->vp_row = 0;
    data->vp_cols = 0;
    data->vp_rows = 0;
    data->use_alt_screen = true;
    data->leave_images = false;
    data->card_chrome = false;

    vp = SDL_getenv("SDL_KITTY_VIEWPORT");
    if (vp && *vp && SDL_sscanf(vp, "%d,%d,%d,%d", &col, &row, &w, &h) == 4 &&
        col > 0 && row > 0 && w > 0 && h > 0) {
        data->vp_col_req = col;
        data->vp_row_req = row;
        data->vp_cols_req = w;
        data->vp_rows_req = h;
        data->vp_col = col;
        data->vp_row = row;
        data->vp_cols = w;
        data->vp_rows = h;
        /* Card mode: leave primary buffer for TUI chrome unless forced on. */
        data->use_alt_screen = false;
    }

    alt = SDL_getenv("SDL_KITTY_ALTSCREEN");
    if (alt && *alt) {
        if (alt[0] == '0' || SDL_strcasecmp(alt, "false") == 0 ||
            SDL_strcasecmp(alt, "off") == 0 || SDL_strcasecmp(alt, "no") == 0) {
            data->use_alt_screen = false;
        } else {
            data->use_alt_screen = true;
        }
    }

    {
        const char *leave = SDL_getenv("SDL_KITTY_LEAVE_IMAGES");
        if (leave && *leave && leave[0] != '0' &&
            SDL_strcasecmp(leave, "false") != 0 &&
            SDL_strcasecmp(leave, "off") != 0 &&
            SDL_strcasecmp(leave, "no") != 0) {
            data->leave_images = true;
        }
    }
    {
        const char *aspect = SDL_getenv("SDL_KITTY_PLACE_ASPECT");
        data->place_aspect = aspect && *aspect && aspect[0] != '0' &&
                             SDL_strcasecmp(aspect, "false") != 0 &&
                             SDL_strcasecmp(aspect, "off") != 0 &&
                             SDL_strcasecmp(aspect, "no") != 0;
    }
    {
        const char *chrome = SDL_getenv("SDL_KITTY_CARD_CHROME");
        if (chrome && *chrome && chrome[0] != '0' &&
            SDL_strcasecmp(chrome, "false") != 0 &&
            SDL_strcasecmp(chrome, "off") != 0 &&
            SDL_strcasecmp(chrome, "no") != 0) {
            data->card_chrome = true;
        }
    }
}

void KITTY_ClampViewport(SDL_VideoData *data)
{
    if (!data || data->vp_cols_req <= 0 || data->vp_rows_req <= 0) {
        return;
    }
    /* Always restart from the requested env rect, then fit the live grid. */
    data->vp_col = data->vp_col_req;
    data->vp_row = data->vp_row_req;
    data->vp_cols = data->vp_cols_req;
    data->vp_rows = data->vp_rows_req;
    if (data->cols > 0 && data->vp_col > data->cols) {
        data->vp_col = data->cols;
    }
    if (data->rows > 0 && data->vp_row > data->rows) {
        data->vp_row = data->rows;
    }
    if (data->cols > 0 && data->vp_col + data->vp_cols - 1 > data->cols) {
        data->vp_cols = data->cols - data->vp_col + 1;
    }
    if (data->rows > 0 && data->vp_row + data->vp_rows - 1 > data->rows) {
        data->vp_rows = data->rows - data->vp_row + 1;
    }
    if (data->vp_cols < 1) {
        data->vp_cols = 1;
    }
    if (data->vp_rows < 1) {
        data->vp_rows = 1;
    }
}

void KITTY_GetPlaceCells(const SDL_VideoData *data, int *out_cols, int *out_rows)
{
    int pc = 0, pr = 0;
    if (data && data->place_cells) {
        if (data->vp_cols > 0 && data->vp_rows > 0) {
            pc = data->vp_cols;
            pr = data->vp_rows;
        } else if (data->cols > 0 && data->rows > 0) {
            pc = data->cols;
            pr = data->rows;
        }
    }
    if (out_cols) {
        *out_cols = pc;
    }
    if (out_rows) {
        *out_rows = pr;
    }
}

bool KITTY_WritePlaceOrigin(SDL_VideoData *data)
{
    char buf[32];
    int n;
    if (!data) {
        return false;
    }
    KITTY_FlushAsyncWriter(data);
    if (data->vp_cols > 0 && data->vp_rows > 0 && data->vp_col > 0 && data->vp_row > 0) {
        n = SDL_snprintf(buf, sizeof(buf), "\033[%d;%dH", data->vp_row, data->vp_col);
    } else {
        n = SDL_snprintf(buf, sizeof(buf), "\033[H");
    }
    if (n <= 0) {
        return false;
    }
    return KITTY_WriteAll(data->tty_fd, buf, (size_t)n);
}

bool KITTY_DrawViewportChrome(SDL_VideoData *data)
{
    char buf[64];
    int x0, y0, x1, y1, n, r, i, w;
    int fd;

    if (!data || !data->card_chrome || data->vp_cols <= 0 || data->vp_rows <= 0 ||
        data->vp_col < 2 || data->vp_row < 2) {
        return true;
    }
    fd = data->tty_out >= 0 ? data->tty_out : data->tty_fd;
    if (fd < 0) {
        return false;
    }
    KITTY_FlushAsyncWriter(data);

    x0 = data->vp_col - 1;
    y0 = data->vp_row - 1;
    x1 = data->vp_col + data->vp_cols;
    y1 = data->vp_row + data->vp_rows;
    w = data->vp_cols;

    n = SDL_snprintf(buf, sizeof(buf), "\033[%d;%dH+", y0, x0);
    if (n <= 0 || !KITTY_WriteAll(fd, buf, (size_t)n)) {
        return false;
    }
    for (i = 0; i < w; ++i) {
        if (!KITTY_WriteAll(fd, "-", 1)) {
            return false;
        }
    }
    if (!KITTY_WriteAll(fd, "+", 1)) {
        return false;
    }
    for (r = 0; r < data->vp_rows; ++r) {
        n = SDL_snprintf(buf, sizeof(buf), "\033[%d;%dH|\033[%d;%dH|",
                         data->vp_row + r, x0, data->vp_row + r, x1);
        if (n <= 0 || !KITTY_WriteAll(fd, buf, (size_t)n)) {
            return false;
        }
    }
    n = SDL_snprintf(buf, sizeof(buf), "\033[%d;%dH+", y1, x0);
    if (n <= 0 || !KITTY_WriteAll(fd, buf, (size_t)n)) {
        return false;
    }
    for (i = 0; i < w; ++i) {
        if (!KITTY_WriteAll(fd, "-", 1)) {
            return false;
        }
    }
    if (!KITTY_WriteAll(fd, "+", 1)) {
        return false;
    }
    return true;
}

/*
 * Refresh cols/rows via TIOCGWINSZ; fill pixels from ioctl, CSI 14t/16t,
 * or scaled prior size; then apply FB caps and mouse coord space.
 */
bool KITTY_QueryTerminalSize(SDL_VideoData *data)
{
    struct winsize ws;
    const int prev_cols = data->cols;
    const int prev_rows = data->rows;
    const int prev_pw = data->pixel_w;
    const int prev_ph = data->pixel_h;

    SDL_zero(ws);
    if (ioctl(data->tty_in, TIOCGWINSZ, &ws) != 0) {
        return SDL_SetError("TIOCGWINSZ failed: %s", strerror(errno));
    }

    data->cols = ws.ws_col > 0 ? ws.ws_col : 80;
    data->rows = ws.ws_row > 0 ? ws.ws_row : 24;
    data->pixel_w = ws.ws_xpixel;
    data->pixel_h = ws.ws_ypixel;
    KITTY_ClampViewport(data);

    /* Some hosts fill ws_xpixel/ws_ypixel with cell*grid (HiDPI), which is much
     * larger than the CSI 14t drawable area and produces frames the host drops.
     * Profile ignore_ioctl_pixels (Rex) clears them; prefer CSI / scaled prior. */
    if (data->term_profile && data->term_profile->ignore_ioctl_pixels) {
        data->pixel_w = 0;
        data->pixel_h = 0;
    }

    if (data->pixel_w > 0 && data->pixel_h > 0) {
        data->cell_w = data->pixel_w / data->cols;
        data->cell_h = data->pixel_h / data->rows;
        if (data->cell_w <= 0) {
            data->cell_w = 1;
        }
        if (data->cell_h <= 0) {
            data->cell_h = 1;
        }
        KITTY_ApplyFramebufferCap(data);
        KITTY_UpdateMouseCoordSpace(data);
        return true;
    }

    /* Rex often reports a stub 80x24 (CSI 14t 640x384) at process start, then
     * SIGWINCH with the real grid. Always prefer a fresh CSI 14t/16t when
     * ioctl pixels are missing so we do not scale from the stub forever. */
    if (KITTY_QueryPixelSizeCSI(data)) {
        KITTY_ApplyFramebufferCap(data);
        KITTY_UpdateMouseCoordSpace(data);
        return true;
    }

    /* Last resort: scale prior CSI area by the grid change (no CSI reply). */
    if (prev_pw > 0 && prev_ph > 0 && prev_cols > 0 && prev_rows > 0) {
        data->pixel_w = prev_pw * data->cols / prev_cols;
        data->pixel_h = prev_ph * data->rows / prev_rows;
        if (data->pixel_w <= 0) {
            data->pixel_w = 1;
        }
        if (data->pixel_h <= 0) {
            data->pixel_h = 1;
        }
        data->cell_w = data->pixel_w / data->cols;
        data->cell_h = data->pixel_h / data->rows;
        if (data->cell_w <= 0) {
            data->cell_w = 1;
        }
        if (data->cell_h <= 0) {
            data->cell_h = 1;
        }
        KITTY_ApplyFramebufferCap(data);
        KITTY_UpdateMouseCoordSpace(data);
        return true;
    }

    data->cell_w = 8;
    data->cell_h = 16;
    data->pixel_w = data->cols * data->cell_w;
    data->pixel_h = data->rows * data->cell_h;
    KITTY_ApplyFramebufferCap(data);
    KITTY_UpdateMouseCoordSpace(data);
    return true;
}

/*
 * Put tty_in into raw mode (cfmakeraw) while keeping ISIG for Ctrl+C/Z.
 * Saves prior termios for KITTY_LeaveRawMode; VMIN/VTIME are non-blocking.
 */
bool KITTY_EnterRawMode(SDL_VideoData *data)
{
    struct termios raw;
    /* Raw mode must apply to the input tty so keyboard reads see uncooked bytes. */
    if (tcgetattr(data->tty_in, &KITTY_saved_termios) != 0) {
        return SDL_SetError("tcgetattr failed: %s", strerror(errno));
    }
    KITTY_termios_saved = true;
    raw = KITTY_saved_termios;
    cfmakeraw(&raw);
    /* Keep ISIG so Ctrl+C / Ctrl+Z still generate signals — otherwise a
     * stuck app with a broken quit path cannot be killed from the tty. */
    raw.c_lflag |= ISIG;
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(data->tty_in, TCSANOW, &raw) != 0) {
        return SDL_SetError("tcsetattr failed: %s", strerror(errno));
    }
    return true;
}

/*
 * Restore saved termios on tty_in if KITTY_EnterRawMode succeeded earlier.
 */
void KITTY_LeaveRawMode(SDL_VideoData *data)
{
    if (KITTY_termios_saved && data) {
        tcsetattr(data->tty_in, TCSANOW, &KITTY_saved_termios);
        KITTY_termios_saved = false;
    }
}

/*
 * Swallow unread APC/CSI (e.g. Gi=1,p=1;OK) so the next shell prompt
 * does not treat graphics replies as typed input. Quiet waits and pass
 * count come from the terminal profile (defaults 8×15ms).
 */
static void KITTY_DrainInput(SDL_VideoData *data)
{
    unsigned char junk[512];
    int passes;
    const int max_passes =
        (data && data->term_profile && data->term_profile->drain_passes > 0)
            ? data->term_profile->drain_passes
            : 8;
    const int quiet_us =
        (data && data->term_profile && data->term_profile->drain_quiet_us > 0)
            ? data->term_profile->drain_quiet_us
            : 15000;

    if (!data || data->tty_in < 0) {
        return;
    }
    data->tty_pending_len = 0;

    /* Non-blocking drain, then a few short waits for late host replies
     * (delete / last a=T without q=2 often arrive after restore starts). */
    for (passes = 0; passes < max_passes; ++passes) {
        for (;;) {
            if (!KITTY_PollReadable(data->tty_in, 0)) {
                break;
            }
            if (read(data->tty_in, junk, sizeof(junk)) <= 0) {
                break;
            }
        }
        if (passes < max_passes - 1) {
            int quiet_ms = (quiet_us + 999) / 1000;
            if (quiet_ms < 1) {
                quiet_ms = 1;
            }
            if (!KITTY_PollReadable(data->tty_in, quiet_ms)) {
                break;
            }
            (void)read(data->tty_in, junk, sizeof(junk));
        }
    }
}

/*
 * Default true (SGR-pixels / 1016). SDL_KITTY_MOUSE_PIXELS=0|false|no|off|cell|1006
 * forces cell SGR (1006).
 */
static bool KITTY_WantMousePixels(void)
{
    const char *env = SDL_getenv("SDL_KITTY_MOUSE_PIXELS");
    if (!env || !*env) {
        return true;
    }
    if (SDL_strcmp(env, "0") == 0 || SDL_strcasecmp(env, "false") == 0 ||
        SDL_strcasecmp(env, "no") == 0 || SDL_strcasecmp(env, "off") == 0 ||
        SDL_strcasecmp(env, "cell") == 0 || SDL_strcasecmp(env, "1006") == 0) {
        return false;
    }
    return true;
}

/*
 * DECRQM probe: CSI ? mode $ p → CSI ? mode ; value $ y.
 * Returns true when value is non-zero (recognized set/reset/permanent).
 */
static bool KITTY_ModeRecognized(SDL_VideoData *data, int mode)
{
    char query[32];
    unsigned char buf[64];
    size_t total = 0;
    const int qlen = SDL_snprintf(query, sizeof(query), "\033[?%d$p", mode);
    if (qlen <= 0 || !KITTY_WriteAll(data->tty_out, query, (size_t)qlen)) {
        return false;
    }
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (!KITTY_PollReadable(data->tty_in, 25)) {
            continue;
        }
        const ssize_t n = read(data->tty_in, buf + total, sizeof(buf) - 1 - total);
        if (n <= 0) {
            continue;
        }
        total += (size_t)n;
        buf[total] = '\0';
        for (size_t i = 0; i + 4 < total; ++i) {
            int m = 0, v = -1;
            if (buf[i] == 0x1b && buf[i + 1] == '[' &&
                SDL_sscanf((char *)buf + i + 2, "?%d;%d", &m, &v) >= 2 && m == mode) {
                return v != 0; /* 0 = not recognized */
            }
        }
        if (total >= sizeof(buf) - 1) {
            break;
        }
    }
    return false;
}

/*
 * Query whether the host honored Kitty keyboard push (CSI > 27 u).
 * Sends CSI ? u and waits briefly for CSI ? <flags> u. WezTerm only replies
 * when enable_kitty_keyboard=true; otherwise the query is ignored.
 */
static bool KITTY_ProbeKittyKeyboard(SDL_VideoData *data)
{
    static const char query[] = "\033[?u";
    unsigned char buf[64];
    size_t total = 0;

    if (!data || data->tty_in < 0 || data->tty_out < 0) {
        return false;
    }
    if (!KITTY_WriteAll(data->tty_out, query, sizeof(query) - 1)) {
        return false;
    }
    for (int attempt = 0; attempt < 16; ++attempt) {
        if (!KITTY_PollReadable(data->tty_in, 25)) {
            continue;
        }
        {
            const ssize_t n = read(data->tty_in, buf + total, sizeof(buf) - 1 - total);
            if (n <= 0) {
                continue;
            }
            total += (size_t)n;
            buf[total] = '\0';
        }
        for (size_t i = 0; i + 3 < total; ++i) {
            unsigned flags = 0;
            if (buf[i] == 0x1b && buf[i + 1] == '[' && buf[i + 2] == '?' &&
                SDL_sscanf((char *)buf + i + 3, "%u", &flags) == 1) {
                /* Reply is CSI ? <flags> u — confirm trailing 'u'. */
                const char *p = (char *)buf + i + 3;
                while (*p >= '0' && *p <= '9') {
                    p++;
                }
                if (*p == 'u') {
                    return true;
                }
            }
        }
        if (total >= sizeof(buf) - 1) {
            break;
        }
    }
    return false;
}

/*
 * Enter alt screen, hide cursor, home/clear, and request Kitty keyboard
 * (CSI > 27 u = flags 1|2|8|16: disambiguate, event types, all keys as CSI,
 * associated text). Then probe with CSI ? u; sets data->kitty_keyboard_ok.
 * Mouse is deferred to KITTY_EnableMouse so reports do not flood size queries.
 */
bool KITTY_SetupTerminal(SDL_VideoData *data)
{
    /* Full-pane: alt screen + clear. Card mode (use_alt_screen=false): keep
     * primary buffer so a host TUI can draw chrome around the viewport. */
    static const char setup_alt[] =
        "\033[?1049h"
        "\033[?25l"
        "\033[H"
        "\033[2J"
        "\033[>27u";
    static const char setup_card[] =
        "\033[?25l"
        "\033[>27u";

    data->mouse_sgr_pixels = false;
    data->mouse_enabled = false;
    data->place_homed = false;
    data->placed_cols = 0;
    data->placed_rows = 0;
    data->kitty_keyboard_ok = false;
    if (data->use_alt_screen) {
        if (!KITTY_WriteAll(data->tty_out, setup_alt, sizeof(setup_alt) - 1)) {
            return false;
        }
    } else if (!KITTY_WriteAll(data->tty_out, setup_card, sizeof(setup_card) - 1)) {
        return false;
    }
    /* Viewport ASCII chrome is drawn after QueryTerminalSize / stub WINCH
     * wait in VideoInit, and again on resize replace. */
    data->kitty_keyboard_ok = KITTY_ProbeKittyKeyboard(data);
    if (!data->kitty_keyboard_ok && data->term_profile &&
        data->term_profile->facts.keyboard_config[0]) {
        /* keyboard.kitty_protocol_config: the terminal needs configuring.
         * Always warn (not RUNTIME_DEBUG): games need press/release. */
        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                    "kitty: kitty keyboard inactive (CSI ? u unanswered). "
                    "Set %s for press/release keys; until then arrow holds "
                    "use OS key-repeat.",
                    data->term_profile->facts.keyboard_config);
    }
#ifdef SDL_KITTY_RUNTIME_DEBUG
    if (KITTY_DebugEnabled()) {
        KITTY_DebugLog("kitty: keyboard_protocol %s",
                       data->kitty_keyboard_ok ? "ok" : "off");
    }
#endif
    return true;
}

/*
 * Enable SGR mouse tracking (1000/1002/1003). Prefer SGR-pixels (1016)
 * when DECRQM recognizes it and WantMousePixels is true; else 1006.
 */
bool KITTY_EnableMouse(SDL_VideoData *data)
{
    static const char tracking[] =
        "\033[?1000h"
        "\033[?1002h"
        "\033[?1003h";

    data->mouse_sgr_pixels = false;
    if (KITTY_WantMousePixels()) {
        data->mouse_sgr_pixels = KITTY_ModeRecognized(data, 1016);
    }

    if (!KITTY_WriteAll(data->tty_out, tracking, sizeof(tracking) - 1)) {
        return false;
    }
    if (data->mouse_sgr_pixels) {
        if (!KITTY_WriteAll(data->tty_out, "\033[?1016h", 8)) {
            return false;
        }
    } else if (!KITTY_WriteAll(data->tty_out, "\033[?1006h", 8)) {
        return false;
    }
    data->mouse_enabled = true;
    return true;
}

/*
 * Optionally delete all images, disable mouse/keyboard modes, leave alt screen,
 * drain late APC replies, and restore cooked termios.
 * Card mode: park the cursor on the row below the viewport chrome so the
 * next shell prompt does not sit inside the card.
 * SDL_KITTY_LEAVE_IMAGES=1 skips a=d,d=A so the last place remains visible.
 */
void KITTY_RestoreTerminal(SDL_VideoData *data)
{
    static const char restore_modes[] =
        "\033[?1016l"
        "\033[?1006l"
        "\033[?1003l"
        "\033[?1002l"
        "\033[?1000l"
        "\033[<u"
        "\033[?25h";
    static const char leave_alt[] = "\033[?1049l";
    KITTY_FlushAsyncWriter(data);
    if (!data->leave_images) {
        KITTY_DeleteAllImages(data->tty_out);
    }
    KITTY_WriteAll(data->tty_out, restore_modes, sizeof(restore_modes) - 1);
    if (data->use_alt_screen) {
        KITTY_WriteAll(data->tty_out, leave_alt, sizeof(leave_alt) - 1);
    } else if (data->vp_cols > 0 && data->vp_rows > 0 && data->vp_row > 0) {
        /* Bottom chrome border is at vp_row+vp_rows; next row is below it.
         * Without a border (origin too tight), land just under the viewport.
         * Do not ED-clear here — on a short stub grid that would wipe the
         * bottom border when below is clamped to the last row. */
        char cup[40];
        int below = data->vp_row + data->vp_rows;
        int n;
        if (data->vp_col >= 2 && data->vp_row >= 2) {
            below += 1;
        }
        if (below < 1) {
            below = 1;
        }
        if (data->rows > 0 && below > data->rows) {
            /* No room under the card: sit on the last row and scroll one line. */
            n = SDL_snprintf(cup, sizeof(cup), "\033[%d;1H\n", data->rows);
        } else {
            n = SDL_snprintf(cup, sizeof(cup), "\033[%d;1H", below);
        }
        if (n > 0) {
            KITTY_WriteAll(data->tty_out, cup, (size_t)n);
        }
    }
    /* Rex omits q=2 on a=T/SHM, so hosts reply with APC OK. Drain before
     * cooked mode or the next prompt shows Gi=1,p=1;OK as typed text. */
    KITTY_DrainInput(data);
    data->place_homed = false;
    data->placed_cols = 0;
    data->placed_rows = 0;
    KITTY_LeaveRawMode(data);
}

/*
 * Async-signal-safe emergency restore for SIGINT/SIGTERM handlers.
 * Uses only raw write() and tcsetattr() so Ctrl+C / kill never wedges the tty.
 */
void KITTY_EmergencyRestore(int tty_in, int tty_out, bool use_alt_screen, bool leave_images)
{
    static const char del_all[] = "\033_Ga=d,d=A,q=2\033\\";
    static const char del_all_tmux[] = "\033Ptmux;\033\033_Ga=d,d=A,q=2\033\033\\\033\\";
    static const char restore_modes[] =
        "\033[?1016l"
        "\033[?1006l"
        "\033[?1003l"
        "\033[?1002l"
        "\033[?1000l"
        "\033[<u"
        "\033[?25h";
    static const char leave_alt[] = "\033[?1049l";

    if (tty_out >= 0) {
        ssize_t r;
        if (!leave_images) {
            if (KITTY_tmux_cached == 1) {
                r = write(tty_out, del_all_tmux, sizeof(del_all_tmux) - 1);
            } else {
                r = write(tty_out, del_all, sizeof(del_all) - 1);
            }
            (void)r;
        }
        r = write(tty_out, restore_modes, sizeof(restore_modes) - 1);
        (void)r;
        if (use_alt_screen) {
            r = write(tty_out, leave_alt, sizeof(leave_alt) - 1);
            (void)r;
        }
    }
    if (KITTY_termios_saved && tty_in >= 0) {
        (void)tcsetattr(tty_in, TCSANOW, &KITTY_saved_termios);
        KITTY_termios_saved = false;
    }
}

/*
 * Delete every Kitty image on fd (a=d,d=A,q=2).
 */
bool KITTY_DeleteAllImages(int fd)
{
    static const char del[] = "\033_Ga=d,d=A,q=2\033\\";
    return KITTY_WriteAll(fd, del, sizeof(del) - 1);
}

/*
 * Delete one Kitty image by id on fd (a=d,d=I,q=2).
 */
bool KITTY_DeleteImage(int fd, Uint32 image_id)
{
    char cmd[64];
    const int n = SDL_snprintf(cmd, sizeof(cmd), "\033_Ga=d,d=I,i=%u,q=2\033\\", (unsigned)image_id);
    if (n <= 0) {
        return false;
    }
    return KITTY_WriteAll(fd, cmd, (size_t)n);
}

/*
 * Delete active dirty_at overlay images and clear wdata->overlay_count.
 */
void KITTY_ClearOverlays(SDL_VideoData *vdata, SDL_WindowData *wdata)
{
    int i;
    if (!wdata) {
        return;
    }
    if (vdata && wdata->overlay_count > 0) {
        KITTY_FlushAsyncWriter(vdata);
        for (i = 0; i < wdata->overlay_count; ++i) {
            if (wdata->overlay_ids[i] != 0) {
                KITTY_DeleteImage(vdata->tty_fd, wdata->overlay_ids[i]);
            }
        }
    }
    wdata->overlay_count = 0;
}

/*
 * Transmit+place a packed rect as its own a=T image at a 1-based CSI CUP
 * cell. DECSC/DECRC bracket CUP; place_cols/rows 0 = natural size; z/X/Y
 * go in extra APC keys. Refuses payloads above profile max_direct_bytes.
 */
bool KITTY_TransmitRGBRectPlace(SDL_VideoData *vdata, Uint32 image_id,
                                const Uint8 *packed_rgb, int rw, int rh,
                                int place_col, int place_row,
                                int place_cols, int place_rows,
                                int cell_X, int cell_Y, int z, int kitty_f)
{
    const int bpp = (kitty_f == 32) ? 4 : 3;
    const size_t payload_len = (size_t)rw * (size_t)rh * (size_t)bpp;
    char cup[32];
    char extra[64];
    int cup_len;
    int extra_len;
    size_t max_direct;
    size_t chunk_bytes;

    if (kitty_f != 24 && kitty_f != 32) {
        kitty_f = 24;
    }
    if (!vdata || !packed_rgb || image_id == 0 || rw <= 0 || rh <= 0 ||
        place_col < 1 || place_row < 1) {
        return SDL_SetError("invalid RGB rect place");
    }

    max_direct = (vdata->term_profile && vdata->term_profile->max_direct_bytes > 0)
                     ? vdata->term_profile->max_direct_bytes
                     : ((size_t)1920 * 1080 * 4);
    if (payload_len > max_direct) {
        return SDL_SetError(
            "kitty: refusing direct a=T overlay of %dx%d (~%zu bytes)",
            rw, rh, payload_len);
    }

    if (cell_X < 0) {
        cell_X = 0;
    }
    if (cell_Y < 0) {
        cell_Y = 0;
    }
    if (z == 0) {
        z = 10; /* above default base placements */
    }

    /* Save/restore cursor so CUP for overlays does not drift the base origin. */
    KITTY_FlushAsyncWriter(vdata);
    if (!KITTY_WriteAll(vdata->tty_fd, "\0337", 2)) {
        return false;
    }

    cup_len = SDL_snprintf(cup, sizeof(cup), "\033[%d;%dH", place_row, place_col);
    if (cup_len <= 0 || !KITTY_WriteAll(vdata->tty_fd, cup, (size_t)cup_len)) {
        KITTY_WriteAll(vdata->tty_fd, "\0338", 2);
        return false;
    }

    if (cell_X > 0 || cell_Y > 0) {
        extra_len = SDL_snprintf(extra, sizeof(extra), "z=%d,X=%d,Y=%d", z, cell_X, cell_Y);
    } else {
        extra_len = SDL_snprintf(extra, sizeof(extra), "z=%d", z);
    }
    if (extra_len <= 0) {
        KITTY_WriteAll(vdata->tty_fd, "\0338", 2);
        return SDL_SetError("overlay extra keys failed");
    }

    chunk_bytes = KITTY_ProfileApcChunkBytes(vdata->term_profile);
    {
        size_t wire = 0;
        const bool ok = KITTY_TransmitDirectPayload(vdata, vdata->tty_fd, image_id, rw, rh,
                                                   place_cols, place_rows, extra,
                                                   packed_rgb, payload_len, kitty_f,
                                                   false, chunk_bytes, &wire);
        KITTY_WriteAll(vdata->tty_fd, "\0338", 2); /* DECRC */
        if (ok) {
            vdata->last_wire_bytes = wire + (size_t)cup_len + 4; /* + DECSC/DECRC */
            vdata->last_raw_bytes = payload_len;
            vdata->total_wire_bytes += vdata->last_wire_bytes;
            vdata->wire_presents += 1;
        }
        return ok;
    }
}

bool KITTY_EditsCompressed(const SDL_VideoData *vdata)
{
    const char *z;
    if (vdata && vdata->cfg_cached) {
        return vdata->cfg_af_zlib;
    }
    z = SDL_getenv("SDL_KITTY_AF_ZLIB");
    if (z && (z[0] == '0' || z[0] == '1') && z[1] == '\0') {
        return z[0] == '1';
    }
    return vdata && vdata->term_profile && vdata->term_profile->af_zlib;
}

static bool KITTY_EmitRectEditPayload(SDL_VideoData *vdata, Uint32 image_id,
                                      const Uint8 *body, size_t body_len, size_t payload_len,
                                      bool zlib_edit, int x, int y, int rw, int rh, int kitty_f,
                                      Uint64 edit_t0)
{
    const size_t b64_len = ((body_len + 2u) / 3u) * 4u;
    const size_t chunk_cap = vdata->cfg_cached
                                 ? vdata->cfg_apc_chunk_bytes
                                 : KITTY_ProfileApcChunkBytes(vdata->term_profile);
    char *b64;
    size_t encoded;
    size_t offset = 0;
    bool first = true;

    if (b64_len <= KITTY_ASYNC_MAX_BYTES && b64_len <= chunk_cap) {
        KITTY_AsyncWriter *aw = KITTY_GetAsyncWriter(vdata);
        if (aw) {
            char header[160];
            const Uint32 edit_frame = vdata->active_edit_frame ? vdata->active_edit_frame : 1u;
            const int header_len = SDL_snprintf(header, sizeof(header),
                                                "\033_Ga=f,f=%d,t=d,%si=%u,r=%u,X=1,x=%d,y=%d,s=%d,v=%d,q=2;",
                                                kitty_f, zlib_edit ? "o=z," : "", (unsigned)image_id,
                                                (unsigned)edit_frame, x, y, rw, rh);
            size_t add;
            char *dst;
            size_t wire;
            if (header_len <= 0) {
                return SDL_SetError("frame-edit header snprintf failed");
            }
            add = (size_t)header_len + b64_len + 2u;
            if (aw->batching && aw->stage_len + add > KITTY_ASYNC_MAX_BYTES && aw->stage_len > 0) {
                if (!KITTY_AsyncSubmitStage(vdata, aw, vdata->tty_fd, aw->stage_len, false)) {
                    return SDL_SetError("kitty async rect-edit flush failed");
                }
            }
            {
                const size_t base = aw->batching ? aw->stage_len : 0u;
                dst = KITTY_AsyncEnsureStage(aw, base + add + 1u);
                if (!dst) {
                    return false;
                }
                dst += base;
                SDL_memcpy(dst, header, (size_t)header_len);
                encoded = KITTY_Base64Encode(body, body_len, dst + header_len, b64_len + 1u);
                if (encoded == 0) {
                    return SDL_SetError("base64 encode failed");
                }
                dst[(size_t)header_len + encoded] = '\033';
                dst[(size_t)header_len + encoded + 1u] = '\\';
                wire = (size_t)header_len + encoded + 2u;
                if (aw->batching) {
                    aw->stage_len = base + wire;
                } else if (!KITTY_AsyncSubmitStage(vdata, aw, vdata->tty_fd, wire, false)) {
                    return SDL_SetError("kitty async rect-edit write failed");
                }
            }
            {
                const double ms = (double)(SDL_GetTicksNS() - edit_t0) / 1000000.0;
                vdata->last_wire_bytes += wire;
                vdata->last_raw_bytes += payload_len;
                vdata->last_ms_tx += ms;
                vdata->last_ms_ack = -1.0;
                vdata->last_af_rects += 1;
                vdata->total_wire_bytes += wire;
                vdata->total_ms_tx += ms;
                vdata->wire_presents += 1;
            }
            return true;
        }
    }

    KITTY_FlushAsyncWriter(vdata);

    b64 = KITTY_EnsureB64Buf(vdata, b64_len + 1u);
    if (!b64) {
        return false;
    }
    encoded = KITTY_Base64Encode(body, body_len, b64, b64_len + 1u);
    if (encoded == 0) {
        return SDL_SetError("base64 encode failed");
    }

    /* Edit root frame in place — do not home cursor or re-place. */
    {
        size_t wire = 0;
        const Uint64 t0 = SDL_GetTicksNS();

        while (offset < encoded) {
            size_t chunk = encoded - offset;
            char header[256];
            int header_len;
            int more;
            if (chunk > chunk_cap) {
                chunk = chunk_cap;
            }
            more = (offset + chunk < encoded) ? 1 : 0;
            if (first) {
                /* r=edit_frame edits active frame; X=1 overwrite; q=2 quiet (no APC OK). */
                const Uint32 edit_frame = vdata->active_edit_frame ? vdata->active_edit_frame : 1u;
                header_len = SDL_snprintf(header, sizeof(header),
                                          "\033_Ga=f,f=%d,t=d,%si=%u,r=%u,X=1,x=%d,y=%d,s=%d,v=%d,q=2%s;",
                                          kitty_f, zlib_edit ? "o=z," : "", (unsigned)image_id,
                                          (unsigned)edit_frame, x, y, rw, rh,
                                          more ? ",m=1" : "");
                first = false;
            } else {
                header_len = SDL_snprintf(header, sizeof(header), "\033_Ga=f,m=%d;", more);
            }
            if (header_len <= 0) {
                return SDL_SetError("frame-edit header snprintf failed");
            }
            {
                struct iovec iov[3];
                iov[0].iov_base = header;
                iov[0].iov_len = (size_t)header_len;
                iov[1].iov_base = b64 + offset;
                iov[1].iov_len = chunk;
                iov[2].iov_base = (void *)"\033\\";
                iov[2].iov_len = 2;
                if (!KITTY_WritevAll(vdata->tty_fd, iov, 3)) {
                    return false;
                }
            }
            wire += (size_t)header_len + chunk + 2u;
            offset += chunk;
        }

        {
            const Uint64 t1 = SDL_GetTicksNS();
            const double ms = (double)(t1 - t0) / 1000000.0;
            /* Accumulate: framebuffer zeros last_* at present start (multi a=f). */
            vdata->last_wire_bytes += wire;
            vdata->last_raw_bytes += payload_len;
            vdata->last_ms_tx += ms;
            vdata->last_ms_ack = -1.0;
            vdata->last_af_rects += 1;
            vdata->total_wire_bytes += wire;
            vdata->total_ms_tx += ms;
            vdata->wire_presents += 1;
        }
    }
    return true;
}

/*
 * Edit root frame (r=1) in place with packed RGB/RGBA for rectangle
 * x,y,s,v (Kitty a=f, t=d only). Chunked base64; does not home or re-place.
 */
bool KITTY_TransmitRGBRectEdit(SDL_VideoData *vdata, Uint32 image_id,
                               const Uint8 *packed_rgb, int x, int y, int rw, int rh, int kitty_f)
{
    const Uint64 edit_t0 = SDL_GetTicksNS();
    const int bpp = (kitty_f == 32) ? 4 : 3;
    const size_t payload_len = (size_t)rw * (size_t)rh * (size_t)bpp;
    bool zlib_edit;
    Uint8 *compressed = NULL;
    const Uint8 *body = packed_rgb;
    size_t body_len = payload_len;

    if (kitty_f != 24 && kitty_f != 32) {
        kitty_f = 24;
    }
    if (!vdata || !packed_rgb || image_id == 0 || rw <= 0 || rh <= 0 || x < 0 || y < 0) {
        return SDL_SetError("invalid RGB rect edit");
    }

    /* Direct a=f ceiling — huge chunks paint base64 when the host drops the APC. */
    {
        const size_t max_direct = vdata->cfg_cached
                                      ? vdata->cfg_max_direct_bytes
                                      : ((vdata->term_profile && vdata->term_profile->max_direct_bytes > 0)
                                             ? vdata->term_profile->max_direct_bytes
                                             : ((size_t)1920 * 1080 * 4));
        if (payload_len > max_direct) {
            return SDL_SetError(
                "kitty: refusing direct a=f of %dx%d (~%zu bytes); use smaller FB or SHM full present",
                rw, rh, payload_len);
        }
    }

    zlib_edit = KITTY_EditsCompressed(vdata) && payload_len > 48u;
    if (zlib_edit) {
        size_t zlen = 0;
        if (!KITTY_ZlibCompress(vdata, packed_rgb, payload_len, &compressed, &zlen)) {
            return false;
        }
        if (zlen < payload_len) {
            body = compressed;
            body_len = zlen;
        } else {
            zlib_edit = false;
        }
    }

    return KITTY_EmitRectEditPayload(vdata, image_id, body, body_len, payload_len,
                                     zlib_edit, x, y, rw, rh, kitty_f, edit_t0);
}

static bool KITTY_TransmitRectBands(SDL_VideoData *vdata, Uint32 image_id,
                                    const Uint8 *rgb_scratch, int fb_w, int fb_h,
                                    const SDL_Rect *rect, int kitty_f,
                                    bool droppable_full_frame);

bool KITTY_TransmitRGBRectEditFromScratch(SDL_VideoData *vdata, Uint32 image_id,
                                          const Uint8 *rgb_scratch, int fb_w, int fb_h,
                                          const SDL_Rect *rect, int kitty_f)
{
    const Uint64 edit_t0 = SDL_GetTicksNS();
    const int bpp = (kitty_f == 32) ? 4 : 3;
    size_t payload_len;
    size_t max_direct;
    Uint8 *compressed = NULL;
    size_t zlen = 0;

    if (kitty_f != 24 && kitty_f != 32) {
        kitty_f = 24;
    }
    if (!vdata || !rgb_scratch || !rect || image_id == 0 || !KITTY_EditsCompressed(vdata) ||
        fb_w <= 0 || fb_h <= 0 || rect->w <= 0 || rect->h < 4 ||
        rect->x < 0 || rect->y < 0 || rect->x + rect->w > fb_w || rect->y + rect->h > fb_h) {
        return false;
    }
    payload_len = (size_t)rect->w * (size_t)rect->h * (size_t)bpp;
    if (payload_len < KITTY_PZ_MIN_BYTES) {
        return false;
    }
    max_direct = vdata->cfg_cached
                     ? vdata->cfg_max_direct_bytes
                     : ((vdata->term_profile && vdata->term_profile->max_direct_bytes > 0)
                            ? vdata->term_profile->max_direct_bytes
                            : ((size_t)1920 * 1080 * 4));
    if (payload_len > max_direct) {
        return false;
    }
    /* Split large a=f rects (>= 128 KB, h >= 32) into parallel libdeflate bands
     * + parallel NEON Base64 instead of parallel Apple zlib + serial Base64. */
    if (vdata->cfg_cached && vdata->cfg_multi_band_full && rect->h >= 32) {
        const bool is_full = (rect->x == 0 && rect->y == 0 && rect->w == fb_w && rect->h == fb_h);
        if (KITTY_TransmitRectBands(vdata, image_id, rgb_scratch, fb_w, fb_h,
                                    rect, kitty_f, is_full)) {
            return true;
        }
    }
    if (!KITTY_ZlibCompressRect(vdata, rgb_scratch, fb_w, fb_h, rect, bpp, &compressed, &zlen) ||
        zlen >= payload_len) {
        return false;
    }
    return KITTY_EmitRectEditPayload(vdata, image_id, compressed, zlen, payload_len,
                                     true, rect->x, rect->y, rect->w, rect->h, kitty_f, edit_t0);
}

static bool KITTY_ParMR2Enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = SDL_getenv("SDL_KITTY_PAR_MR2");
        cached = (env && env[0] == '0') ? 0 : 1;
    }
    return cached != 0;
}

static bool KITTY_TransmitMultiRectEditEx(SDL_VideoData *vdata, Uint32 image_id,
                                          const Uint8 *rgb_scratch, int fb_w, int fb_h,
                                          const SDL_Rect *rects, int n_rects, int kitty_f,
                                          bool balanced_bands, bool droppable, size_t *out_upload_px)
{
    const Uint64 mr_t0 = SDL_GetTicksNS();
    KITTY_MultiRectCtx *ctx;
    KITTY_AsyncWriter *aw;
    SDL_Rect fb;
    int valid_n = 0;
    size_t total_px = 0;
    size_t total_wire = 0;
    size_t total_raw = 0;
    int i;
    char *dst;
    const bool mr2_enabled = KITTY_ParMR2Enabled();
    const int min_rects = (balanced_bands || !mr2_enabled) ? 3 : 2;

    if (!vdata || !rgb_scratch || !rects || image_id == 0 ||
        fb_w <= 0 || fb_h <= 0 || n_rects < min_rects || n_rects > KITTY_MR_MAX) {
        return false;
    }
    if (kitty_f != 24 && kitty_f != 32) {
        kitty_f = 24;
    }
    if (!KITTY_EditsCompressed(vdata)) {
        return false;
    }

    ctx = (KITTY_MultiRectCtx *)vdata->tx_mr_ctx;
    if (!ctx) {
        ctx = (KITTY_MultiRectCtx *)SDL_calloc(1, sizeof(KITTY_MultiRectCtx));
        if (!ctx) {
            return false;
        }
        vdata->tx_mr_ctx = ctx;
    }

    {
        const size_t bpp = (kitty_f == 32) ? 4u : 3u;
        SDL_Rect clipped[KITTY_MR_MAX];
        int n_clip = 0;
        size_t max_rect_bytes = 0;
        size_t min_rect_bytes = (size_t)-1;
        const size_t max_allowed_rect = balanced_bands ? ((size_t)1024u * 1024u) : ((size_t)256u * 1024u);
        fb.x = 0;
        fb.y = 0;
        fb.w = fb_w;
        fb.h = fb_h;
        for (i = 0; i < n_rects; ++i) {
            SDL_Rect c;
            if (!SDL_GetRectIntersection(&rects[i], &fb, &c) || c.w <= 0 || c.h <= 0) {
                continue;
            }
            clipped[n_clip++] = c;
        }
        if (n_clip < min_rects) {
            return false;
        }
        if (!balanced_bands && mr2_enabled) {
            /* Sub-split any large rect (>= 128 KB, h >= 32) into horizontal bands
             * inside the single KITTY_ParallelFor wave so large + small rects
             * compress and NEON-Base64 concurrently without straggler workers. */
            const size_t band_target = (size_t)96u * 1024u;
            int budget = KITTY_MR_MAX - n_clip;
            for (i = 0; i < n_clip; ++i) {
                const SDL_Rect c = clipped[i];
                const size_t rpx = (size_t)c.w * (size_t)c.h;
                const size_t rbytes = rpx * bpp;
                total_px += rpx;
                if (rbytes >= (size_t)128u * 1024u && c.h >= 32 && budget > 0) {
                    int want = (int)((rbytes + band_target - 1u) / band_target);
                    int max_by_h = c.h / 16;
                    int max_per = (n_clip <= 2) ? 8 : 6;
                    int extra, nb, b;
                    if (want > max_by_h) {
                        want = max_by_h;
                    }
                    if (want > max_per) {
                        want = max_per;
                    }
                    if (want < 2) {
                        want = 2;
                    }
                    extra = want - 1;
                    if (extra > budget) {
                        extra = budget;
                    }
                    nb = extra + 1;
                    budget -= extra;
                    for (b = 0; b < nb; ++b) {
                        const int y0 = c.y + (b * c.h) / nb;
                        const int y1 = c.y + ((b + 1) * c.h) / nb;
                        SDL_Rect band = { c.x, y0, c.w, y1 - y0 };
                        const size_t bbytes = (size_t)band.w * (size_t)band.h * bpp;
                        if (bbytes > max_rect_bytes) {
                            max_rect_bytes = bbytes;
                        }
                        if (bbytes < min_rect_bytes) {
                            min_rect_bytes = bbytes;
                        }
                        ctx->slots[valid_n++].rect = band;
                    }
                } else {
                    if (rbytes > max_rect_bytes) {
                        max_rect_bytes = rbytes;
                    }
                    if (rbytes < min_rect_bytes) {
                        min_rect_bytes = rbytes;
                    }
                    ctx->slots[valid_n++].rect = c;
                }
            }
            if (valid_n < 2) {
                return false;
            }
            if (valid_n == 2 && (total_px < 8192u || min_rect_bytes < 4096u)) {
                return false;
            }
            if (valid_n >= 3 && total_px < 4096u) {
                return false;
            }
            if (max_rect_bytes >= (size_t)1024u * 1024u) {
                return false;
            }
        } else {
            for (i = 0; i < n_clip; ++i) {
                const SDL_Rect c = clipped[i];
                const size_t rpx = (size_t)c.w * (size_t)c.h;
                const size_t rbytes = rpx * bpp;
                if (rbytes > max_rect_bytes) {
                    max_rect_bytes = rbytes;
                }
                ctx->slots[valid_n].rect = c;
                total_px += rpx;
                valid_n++;
            }
            /* For sparse multi-rect edits, don't serialize one huge rect (>= 256 KB) on
             * 1 worker thread; balanced_bands splits evenly across all cores instead. */
            if (valid_n < 3 || total_px < 4096u || max_rect_bytes >= max_allowed_rect) {
                return false;
            }
        }
    }

    ctx->rgb_scratch = rgb_scratch;
    ctx->fb_w = fb_w;
    ctx->fb_h = fb_h;
    ctx->kitty_f = kitty_f;
    ctx->image_id = image_id;
    ctx->frame_num = vdata->active_edit_frame ? vdata->active_edit_frame : 1u;
    ctx->chunk_cap = vdata->cfg_cached
                         ? vdata->cfg_apc_chunk_bytes
                         : KITTY_ProfileApcChunkBytes(vdata->term_profile);
    ctx->zlevel = (vdata->cfg_zlib_level >= 1 && vdata->cfg_zlib_level <= 9)
                      ? vdata->cfg_zlib_level
                      : ((balanced_bands && (droppable || total_px * ((kitty_f == 32) ? 4u : 3u) >= (size_t)1536u * 1024u))
                             ? 2
                             : Z_BEST_SPEED);
    ctx->want_zlib = true;

    {
        const Uint64 pt0 = vdata->bench ? SDL_GetTicksNS() : 0u;
        KITTY_ParallelFor((size_t)valid_n, KITTY_MultiRectWorker, ctx);
        if (pt0) {
            vdata->last_ms_compress += (double)(SDL_GetTicksNS() - pt0) / 1000000.0;
        }
    }

    for (i = 0; i < valid_n; ++i) {
        if (!ctx->slots[i].ok) {
            return false;
        }
        total_wire += ctx->slots[i].wire_len;
        total_raw += ctx->slots[i].raw_len;
    }
    if (total_wire == 0) {
        return false;
    }

    aw = KITTY_GetAsyncWriter(vdata);
    if (!aw) {
        return false;
    }
    if (aw->batching) {
        size_t pos;
        if (total_wire > KITTY_ASYNC_MAX_BYTES) {
            return false;
        }
        if (aw->stage_len + total_wire > KITTY_ASYNC_MAX_BYTES && aw->stage_len > 0) {
            if (!KITTY_AsyncSubmitStage(vdata, aw, vdata->tty_fd, aw->stage_len, false)) {
                return false;
            }
        }
        dst = KITTY_AsyncEnsureStage(aw, aw->stage_len + total_wire + 1u);
        if (!dst) {
            return false;
        }
        pos = aw->stage_len;
        for (i = 0; i < valid_n; ++i) {
            SDL_memcpy(dst + pos, ctx->slots[i].apc_buf, ctx->slots[i].wire_len);
            pos += ctx->slots[i].wire_len;
        }
        aw->stage_len = pos;
    } else if (total_wire <= KITTY_ASYNC_MAX_BYTES) {
        dst = KITTY_AsyncEnsureStage(aw, total_wire + 1u);
        if (!dst) {
            return false;
        }
        {
            size_t pos = 0;
            for (i = 0; i < valid_n; ++i) {
                SDL_memcpy(dst + pos, ctx->slots[i].apc_buf, ctx->slots[i].wire_len);
                pos += ctx->slots[i].wire_len;
            }
        }
        if (!KITTY_AsyncSubmitStage(vdata, aw, vdata->tty_fd, total_wire, droppable)) {
            return false;
        }
    } else {
        /* Large multi-band wire (> 1 MiB): emit in <= 1 MiB async batches. */
        size_t pos = 0;
        for (i = 0; i < valid_n; ++i) {
            const size_t slen = ctx->slots[i].wire_len;
            if (pos > 0 && pos + slen > KITTY_ASYNC_MAX_BYTES) {
                if (!KITTY_AsyncSubmitStage(vdata, aw, vdata->tty_fd, pos, false)) {
                    return false;
                }
                pos = 0;
            }
            if (slen > KITTY_ASYNC_MAX_BYTES) {
                KITTY_FlushAsyncWriter(vdata);
                if (!KITTY_WriteAll(vdata->tty_fd, ctx->slots[i].apc_buf, slen)) {
                    return false;
                }
                continue;
            }
            dst = KITTY_AsyncEnsureStage(aw, pos + slen + 1u);
            if (!dst) {
                return false;
            }
            SDL_memcpy(dst + pos, ctx->slots[i].apc_buf, slen);
            pos += slen;
        }
        if (pos > 0) {
            if (!KITTY_AsyncSubmitStage(vdata, aw, vdata->tty_fd, pos, false)) {
                return false;
            }
        }
    }

    {
        const double ms = (double)(SDL_GetTicksNS() - mr_t0) / 1000000.0;
        vdata->last_wire_bytes += total_wire;
        vdata->last_raw_bytes += total_raw;
        vdata->last_ms_tx += ms;
        vdata->last_ms_ack = -1.0;
        vdata->last_af_rects += valid_n;
        vdata->total_wire_bytes += total_wire;
        vdata->total_ms_tx += ms;
        vdata->wire_presents += (Uint32)valid_n;
    }
    if (out_upload_px) {
        *out_upload_px = total_px;
    }
    return true;
}

bool KITTY_TransmitMultiRectEdit(SDL_VideoData *vdata, Uint32 image_id,
                                 const Uint8 *rgb_scratch, int fb_w, int fb_h,
                                 const SDL_Rect *rects, int n_rects, int kitty_f,
                                 size_t *out_upload_px)
{
    return KITTY_TransmitMultiRectEditEx(vdata, image_id, rgb_scratch, fb_w, fb_h,
                                         rects, n_rects, kitty_f, false, false, out_upload_px);
}

static bool KITTY_TransmitRectBands(SDL_VideoData *vdata, Uint32 image_id,
                                    const Uint8 *rgb_scratch, int fb_w, int fb_h,
                                    const SDL_Rect *rect, int kitty_f,
                                    bool droppable_full_frame)
{
    SDL_Rect bands[KITTY_MR_MAX];
    const size_t bpp = (kitty_f == 32) ? 4u : 3u;
    size_t raw_len, chunk_cap;
    long ncpu;
    int max_b, n_bands, i;

    if (!vdata || !rgb_scratch || !rect || image_id == 0 ||
        fb_w <= 0 || fb_h <= 0 || rect->w <= 0 || rect->h < 32 ||
        rect->x < 0 || rect->y < 0 || rect->x + rect->w > fb_w || rect->y + rect->h > fb_h ||
        !KITTY_EditsCompressed(vdata)) {
        return false;
    }
    raw_len = (size_t)rect->w * (size_t)rect->h * bpp;
    if (raw_len < KITTY_PZ_MIN_BYTES) {
        return false;
    }

    ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    {
        const int cap_b = KITTY_SliceScaleEnabled() ? KITTY_MR_MAX : 16;
        max_b = (ncpu >= cap_b) ? cap_b : (ncpu >= 4 ? (int)ncpu : 4);
    }
    n_bands = KITTY_ChooseParallelSlices(max_b, raw_len);
    if (n_bands < 8 && max_b >= 8 && raw_len >= 256u * 1024u) {
        n_bands = 8;
    }
    chunk_cap = vdata->cfg_cached
                    ? vdata->cfg_apc_chunk_bytes
                    : KITTY_ProfileApcChunkBytes(vdata->term_profile);
    while (n_bands < KITTY_MR_MAX) {
        const size_t band_raw = (raw_len + (size_t)n_bands - 1u) / (size_t)n_bands;
        const size_t band_b64 = ((band_raw + 2u) / 3u) * 4u;
        if (band_b64 + 256u <= chunk_cap) {
            break;
        }
        n_bands++;
    }
    if (n_bands > rect->h / 16) {
        n_bands = rect->h / 16;
    }
    if (n_bands < 4) {
        return false;
    }
    if (n_bands > KITTY_MR_MAX) {
        n_bands = KITTY_MR_MAX;
    }

    for (i = 0; i < n_bands; ++i) {
        const int y0 = rect->y + (i * rect->h) / n_bands;
        const int y1 = rect->y + ((i + 1) * rect->h) / n_bands;
        bands[i].x = rect->x;
        bands[i].y = y0;
        bands[i].w = rect->w;
        bands[i].h = y1 - y0;
    }
    return KITTY_TransmitMultiRectEditEx(vdata, image_id, rgb_scratch, fb_w, fb_h,
                                         bands, n_bands, kitty_f, true, droppable_full_frame, NULL);
}

bool KITTY_TransmitFullFrameBands(SDL_VideoData *vdata, Uint32 image_id,
                                  const Uint8 *rgb_scratch, int fb_w, int fb_h,
                                  int kitty_f)
{
    SDL_Rect full;
    full.x = 0;
    full.y = 0;
    full.w = fb_w;
    full.h = fb_h;
    return KITTY_TransmitRectBands(vdata, image_id, rgb_scratch, fb_w, fb_h, &full, kitty_f, true);
}

/*
 * Re-place an existing image with new c/r (a=p only; no pixel upload).
 * Homes the cursor and updates placed_cols/rows / place_homed.
 */
bool KITTY_PlaceExistingImage(SDL_VideoData *vdata, Uint32 image_id,
                              int place_cols, int place_rows)
{
    char cmd[160];
    int n;

    if (!vdata || image_id == 0) {
        return SDL_SetError("invalid place-existing args");
    }
    if (!KITTY_WritePlaceOrigin(vdata)) {
        return false;
    }
    if (place_cols > 0 && place_rows > 0) {
        n = SDL_snprintf(cmd, sizeof(cmd),
                         "\033_Ga=p,i=%u,p=1,C=1,c=%d,r=%d,q=2\033\\",
                         (unsigned)image_id, place_cols, place_rows);
    } else {
        n = SDL_snprintf(cmd, sizeof(cmd),
                         "\033_Ga=p,i=%u,p=1,C=1,q=2\033\\",
                         (unsigned)image_id);
    }
    if (n <= 0) {
        return SDL_SetError("place-existing snprintf failed");
    }
    if (!KITTY_WriteAll(vdata->tty_fd, cmd, (size_t)n)) {
        return false;
    }
    vdata->placed_cols = place_cols;
    vdata->placed_rows = place_rows;
    vdata->place_homed = true;
    return true;
}

/*
 * Full-frame transmit+place (a=T): try SHM, then zlib direct, then raw
 * base64 per transmit_mode / SDL_KITTY_TRANSMIT. place_cells stretches to
 * the grid; homes only when place size changes. Tracks wire timing stats.
 */
bool KITTY_TransmitRGB(SDL_VideoData *vdata, Uint32 image_id, const Uint8 *rgb, int w, int h, int kitty_f)
{
    if (!vdata || !rgb || w <= 0 || h <= 0) {
        return SDL_SetError("invalid RGB buffer");
    }
    if (kitty_f != 24 && kitty_f != 32) {
        kitty_f = 24;
    }

    if (!vdata->cfg_cached) {
        const char *force = SDL_getenv("SDL_KITTY_TRANSMIT");
        if (force) {
            if (SDL_strcasecmp(force, "direct") == 0) {
                vdata->transmit_mode = KITTY_TRANSMIT_DIRECT;
            } else if (SDL_strcasecmp(force, "zlib") == 0) {
                vdata->transmit_mode = KITTY_TRANSMIT_DIRECT_ZLIB;
            } else if (SDL_strcasecmp(force, "shm") == 0) {
                vdata->transmit_mode = KITTY_TRANSMIT_SHM;
            }
        }
    }

    {
        /* place_cells: stretch to viewport (card) or full grid. Else 1:1. */
        int place_cols = 0, place_rows = 0;
        bool home_cursor;
        bool ok = false;
        size_t wire_bytes = 0;
        size_t raw_bytes = 0;
        const Uint64 t0 = SDL_GetTicksNS();

        KITTY_GetPlaceCells(vdata, &place_cols, &place_rows);
        home_cursor =
            !vdata->place_homed ||
            vdata->placed_cols != place_cols ||
            vdata->placed_rows != place_rows;
        if (home_cursor) {
            if (!KITTY_WritePlaceOrigin(vdata)) {
                return false;
            }
            /* Lower helpers must not emit a second CUP/home. */
            home_cursor = false;
        }

        {
            const int bpp = (kitty_f == 32) ? 4 : 3;
            const size_t raw_len = (size_t)w * (size_t)h * (size_t)bpp;
            /* Multi-chunk direct of huge FBs often lands as literal base64 in the
             * tty when the host rejects/drops the APC (seen with dvd_sprite on
             * Kitty.app at ~3360x2100 after SHM failure). Refuse giant direct;
             * ceiling comes from the host profile (docs/terminals.md). */
            const size_t max_direct = vdata->cfg_cached
                                          ? vdata->cfg_max_direct_bytes
                                          : ((vdata->term_profile && vdata->term_profile->max_direct_bytes > 0)
                                                 ? vdata->term_profile->max_direct_bytes
                                                 : ((size_t)1920 * 1080 * 4));
            const size_t apc_chunk = vdata->cfg_cached
                                         ? vdata->cfg_apc_chunk_bytes
                                         : KITTY_ProfileApcChunkBytes(vdata->term_profile);

            if (vdata->transmit_mode == KITTY_TRANSMIT_SHM && !vdata->shm_failed) {
                if (KITTY_TransmitShm(vdata, image_id, rgb, w, h, place_cols, place_rows, kitty_f,
                                      home_cursor)) {
                    ok = true;
                    raw_bytes = raw_len;
                    /* SHM APC is path-sized; approximate from name+header ~200B. */
                    wire_bytes = 256;
                } else {
                    /* One retry with a fresh object name (seq bumps inside). */
                    SDL_ClearError();
                    if (KITTY_TransmitShm(vdata, image_id, rgb, w, h, place_cols, place_rows, kitty_f,
                                          home_cursor)) {
                        ok = true;
                        raw_bytes = raw_len;
                        wire_bytes = 256;
                    } else {
                        const bool prefer_direct =
                            vdata->term_profile && vdata->term_profile->prefer_direct;
                        /* Kitty/Ghostty: never fall back to giant direct — that is the
                         * mid-run base64 flood. Rex may still use direct. */
                        const bool allow_direct_fallback =
                            prefer_direct ||
                            raw_len <= KITTY_ProfileDirectFallbackBytes(vdata->term_profile);
                        if (!allow_direct_fallback) {
                            return SDL_SetError(
                                "kitty: SHM transmit failed (%s); refusing direct fallback "
                                "of %zux%zu (~%zu bytes) to avoid base64 flood",
                                SDL_GetError(), (size_t)w, (size_t)h, raw_len);
                        }
                        vdata->shm_failed = true;
                        vdata->transmit_mode =
                            (vdata->term_profile && vdata->term_profile->prefer_zlib)
                                ? KITTY_TRANSMIT_DIRECT_ZLIB
                                : KITTY_TRANSMIT_DIRECT;
                        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO,
                                    "kitty: SHM transmit failed (%s); falling back to %s",
                                    SDL_GetError(),
                                    (vdata->transmit_mode == KITTY_TRANSMIT_DIRECT_ZLIB) ? "zlib" : "direct");
                        SDL_ClearError();
                    }
                }
            }

            if (!ok && vdata->transmit_mode == KITTY_TRANSMIT_DIRECT_ZLIB) {
                if (KITTY_TransmitDirectZlib(vdata, vdata->tty_fd, image_id, rgb, w, h, place_cols, place_rows,
                                             kitty_f, home_cursor,
                                             apc_chunk,
                                             &wire_bytes, &raw_bytes)) {
                    ok = true;
                } else {
                    vdata->transmit_mode = KITTY_TRANSMIT_DIRECT;
                    SDL_ClearError();
                }
            }

            if (!ok) {
                if (raw_len > max_direct) {
                    return SDL_SetError(
                        "kitty: refusing direct transmit of %zux%zu (~%zu bytes); "
                        "set SDL_KITTY_FB_MAX=1280x720 or fix SHM",
                        (size_t)w, (size_t)h, raw_len);
                }
                ok = KITTY_TransmitDirectRaw(vdata, vdata->tty_fd, image_id, rgb, w, h, place_cols, place_rows,
                                             kitty_f, home_cursor,
                                             apc_chunk,
                                             &wire_bytes, &raw_bytes);
            }
        }
        {
            const Uint64 t1 = SDL_GetTicksNS();
            vdata->last_ms_tx = (double)(t1 - t0) / 1000000.0;
            vdata->last_ms_ack = -1.0;
        }
        if (ok) {
            vdata->placed_cols = place_cols;
            vdata->placed_rows = place_rows;
            vdata->place_homed = true;
            vdata->last_wire_bytes = wire_bytes;
            vdata->last_raw_bytes = raw_bytes;
            vdata->total_wire_bytes += wire_bytes;
            vdata->total_ms_tx += vdata->last_ms_tx;
            vdata->wire_presents += 1;

#ifdef SDL_KITTY_PERF_ACK
            /* Optional host round-trip: wait for Gi=<id>;OK after a=T.
             * Compile with -DSDL_KITTY_PERF_ACK=ON; then SDL_KITTY_PERF_ACK=1 at run. */
            {
                bool want_ack = vdata->cfg_cached ? vdata->cfg_perf_ack : false;
                if (!vdata->cfg_cached) {
                    const char *ack_env = SDL_getenv("SDL_KITTY_PERF_ACK");
                    want_ack = (ack_env && (ack_env[0] == '1' || SDL_strcasecmp(ack_env, "true") == 0 ||
                                            SDL_strcasecmp(ack_env, "yes") == 0 ||
                                            SDL_strcasecmp(ack_env, "on") == 0));
                }
                if (want_ack) {
                    KITTY_FlushAsyncWriter(vdata);
                    const Uint64 a0 = SDL_GetTicksNS();
                    const KITTY_GraphicsQueryStatus st =
                        KITTY_AwaitGraphicsAck(vdata->tty_in, image_id, 100);
                    const Uint64 a1 = SDL_GetTicksNS();
                    if (st == KITTY_GQ_OK || st == KITTY_GQ_ERROR) {
                        vdata->last_ms_ack = (double)(a1 - a0) / 1000000.0;
                        vdata->total_ms_ack += vdata->last_ms_ack;
                        vdata->ack_presents += 1;
                    }
                }
            }
#endif /* SDL_KITTY_PERF_ACK */
        }
        return ok;
    }
}

static int KITTY_B64Val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a') + 26;
    if (c >= '0' && c <= '9') return (int)(c - '0') + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool KITTY_Osc52SetClipboard(SDL_VideoData *vdata, const char *utf8)
{
    size_t len, b64_cap, enc;
    char *buf;
    size_t hdr_len = 7; /* "\033]52;c;" */
    bool ok;

    if (!vdata || vdata->tty_out < 0 || !utf8) {
        return false;
    }
    len = SDL_strlen(utf8);
    if (len > 65536u) {
        len = 65536u;
    }
    b64_cap = ((len + 2u) / 3u) * 4u + 1u;
    buf = (char *)SDL_malloc(hdr_len + b64_cap + 2u);
    if (!buf) {
        return false;
    }
    SDL_memcpy(buf, "\033]52;c;", hdr_len);
    if (len > 0) {
        enc = KITTY_Base64Encode((const Uint8 *)utf8, len, buf + hdr_len, b64_cap);
    } else {
        enc = 0;
    }
    buf[hdr_len + enc + 0] = '\033';
    buf[hdr_len + enc + 1] = '\\';

    KITTY_FlushAsyncWriter(vdata);
    ok = KITTY_WriteAll(vdata->tty_out, buf, hdr_len + enc + 2u);
    SDL_free(buf);
    return ok;
}

char *KITTY_Osc52GetClipboard(SDL_VideoData *vdata, int timeout_ms)
{
    char resp[8192];
    size_t rlen = 0;
    const Uint64 deadline = SDL_GetTicks() + (Uint64)(timeout_ms > 0 ? timeout_ms : 60);
    const char *p, *b64_start = NULL, *b64_end = NULL;

    if (!vdata || vdata->tty_out < 0 || vdata->tty_in < 0) {
        return NULL;
    }
    KITTY_FlushAsyncWriter(vdata);
    if (!KITTY_WriteAll(vdata->tty_out, "\033]52;c;?\033\\", 10)) {
        return NULL;
    }
    while (SDL_GetTicks() < deadline && rlen + 1 < sizeof(resp)) {
        const Uint64 now = SDL_GetTicks();
        const int rem = (now < deadline) ? (int)(deadline - now) : 0;
        ssize_t n;
        if (!KITTY_PollReadable(vdata->tty_in, rem > 0 ? rem : 1)) {
            break;
        }
        n = read(vdata->tty_in, resp + rlen, sizeof(resp) - 1u - rlen);
        if (n <= 0) {
            break;
        }
        rlen += (size_t)n;
        resp[rlen] = '\0';
        p = SDL_strstr(resp, "\033]52;");
        if (p) {
            const char *semi = SDL_strchr(p + 5, ';');
            if (semi) {
                const char *st = SDL_strstr(semi + 1, "\033\\");
                const char *bel = SDL_strchr(semi + 1, '\007');
                if (st || bel) {
                    b64_start = semi + 1;
                    b64_end = (st && (!bel || st < bel)) ? st : bel;
                    break;
                }
            }
        }
    }
    if (!b64_start || !b64_end || b64_end < b64_start) {
        return NULL;
    }
    {
        const size_t blen = (size_t)(b64_end - b64_start);
        char *out = (char *)SDL_malloc((blen * 3u) / 4u + 4u);
        size_t o = 0;
        Uint32 accum = 0;
        int bits = 0;
        size_t i;
        if (!out) {
            return NULL;
        }
        for (i = 0; i < blen; ++i) {
            const unsigned char ch = (unsigned char)b64_start[i];
            int v;
            if (ch == '=') break;
            v = KITTY_B64Val(ch);
            if (v < 0) continue;
            accum = (accum << 6) | (Uint32)v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out[o++] = (char)((accum >> bits) & 0xFFu);
            }
        }
        out[o] = '\0';
        return out;
    }
}

#endif // SDL_VIDEO_DRIVER_KITTY
