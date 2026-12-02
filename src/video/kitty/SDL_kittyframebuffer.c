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
 * Kitty video driver window framebuffer: create/update/destroy the SDL
 * software surface and present it over the Kitty graphics protocol.
 * Update path prefers sparse dirty BW a=f edits, tile-diff / upload_skip
 * elision, optional dirty_at overlays, then full a=T (SHM or direct, with
 * optional pingpong image ids). Scratch RGB(A) buffers hold the last frame
 * for diffing and packing.
 */
#include "SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_KITTY

#include "../../SDL_properties_c.h"
#include "../SDL_sysvideo.h"
#include "SDL_kittycapture.h"
#include "SDL_kittyframebuffer_c.h"
#include "SDL_kittygraphics.h"
#include "SDL_kittyhud.h"
#include "SDL_kittyoverlay.h"
#include "SDL_kittyprobe.h"
#include "SDL_kittyprofile.h"
#include "SDL_kittyrect.h"
#ifdef SDL_KITTY_HAVE_LIBKITTYOPS
#include <kittyops.h>
#endif

#include <stdio.h>
#include <stdlib.h>

#define KITTY_SURFACE "SDL.internal.window.surface"

/*
 * Optional zero-overhead per-frame stage profiler (enabled only when
 * SDL_KITTY_BENCH_JSON=<path> is set). Writes a summary JSON on VideoQuit.
 */
#define KITTY_BENCH_MAX_SAMPLES 32768u

enum
{
    KITTY_BMODE_DIFF_SKIP = 0,
    KITTY_BMODE_UPLOAD_SKIP = 1,
    KITTY_BMODE_AF_MULTI = 2,
    KITTY_BMODE_AF_SINGLE = 3,
    KITTY_BMODE_DIRTY_AT = 4,
    KITTY_BMODE_FULL_ZLIB = 5,
    KITTY_BMODE_FULL_DIRECT = 6,
    KITTY_BMODE_FULL_SHM = 7
};

typedef struct KITTY_BenchSample
{
    float present_us;
    float diff_conv_us;
    float hud_us;
    float compress_us;
    float submit_us;
    float dirty_pct;
    Uint32 wire_bytes;
    Uint32 raw_bytes;
    Uint16 n_rects;
    Uint8 mode;
} KITTY_BenchSample;

typedef struct KITTY_BenchRecorder
{
    char path[512];
    KITTY_BenchSample *samples;
    Uint32 count;
    Uint32 cap;
    Uint64 total_frames;
    Uint64 first_ns;
    Uint64 last_ns;
    Uint64 mode_counts[8];
    Uint64 total_wire_bytes;
    Uint64 total_raw_bytes;
    int fb_w;
    int fb_h;
} KITTY_BenchRecorder;

static int KITTY_CmpFloatAsc(const void *a, const void *b)
{
    const float fa = *(const float *)a;
    const float fb = *(const float *)b;
    return (fa > fb) - (fa < fb);
}

static void KITTY_WriteStatsObj(FILE *fp, const char *name, const float *vals, Uint32 n, bool comma)
{
    float *sorted;
    double sum = 0.0;
    float p50 = 0.0f, p95 = 0.0f, p99 = 0.0f, mx = 0.0f;
    Uint32 i;
    if (n == 0) {
        fprintf(fp, "  \"%s\": {\"mean\": 0, \"p50\": 0, \"p95\": 0, \"p99\": 0, \"max\": 0}%s\n",
                name, comma ? "," : "");
        return;
    }
    sorted = (float *)SDL_malloc((size_t)n * sizeof(float));
    if (!sorted) {
        for (i = 0; i < n; ++i) {
            sum += (double)vals[i];
            if (vals[i] > mx) mx = vals[i];
        }
        fprintf(fp, "  \"%s\": {\"mean\": %.2f, \"p50\": 0, \"p95\": 0, \"p99\": 0, \"max\": %.2f}%s\n",
                name, sum / (double)n, (double)mx, comma ? "," : "");
        return;
    }
    for (i = 0; i < n; ++i) {
        sorted[i] = vals[i];
        sum += (double)vals[i];
    }
    qsort(sorted, (size_t)n, sizeof(float), KITTY_CmpFloatAsc);
    p50 = sorted[(Uint32)((double)(n - 1) * 0.50)];
    p95 = sorted[(Uint32)((double)(n - 1) * 0.95)];
    p99 = sorted[(Uint32)((double)(n - 1) * 0.99)];
    mx = sorted[n - 1];
    SDL_free(sorted);
    fprintf(fp, "  \"%s\": {\"mean\": %.2f, \"p50\": %.2f, \"p95\": %.2f, \"p99\": %.2f, \"max\": %.2f}%s\n",
            name, sum / (double)n, (double)p50, (double)p95, (double)p99, (double)mx,
            comma ? "," : "");
}

void KITTY_BenchInit(SDL_VideoData *vdata, const char *json_path)
{
    KITTY_BenchRecorder *b;
    if (!vdata || !json_path || !json_path[0]) {
        return;
    }
    b = (KITTY_BenchRecorder *)SDL_calloc(1, sizeof(KITTY_BenchRecorder));
    if (!b) {
        return;
    }
    SDL_strlcpy(b->path, json_path, sizeof(b->path));
    b->cap = 4096u;
    b->samples = (KITTY_BenchSample *)SDL_malloc((size_t)b->cap * sizeof(KITTY_BenchSample));
    if (!b->samples) {
        SDL_free(b);
        return;
    }
    vdata->bench = b;
}

static void KITTY_BenchRecord(SDL_VideoData *vdata, int fb_w, int fb_h, Uint64 now_ns,
                              double present_us, double diff_conv_us, double hud_us,
                              double compress_us, double submit_us,
                              size_t wire_bytes, size_t raw_bytes, float dirty_pct,
                              Uint8 mode, int n_rects)
{
    KITTY_BenchRecorder *b;
    if (!vdata || !vdata->bench) {
        return;
    }
    b = (KITTY_BenchRecorder *)vdata->bench;
    if (b->first_ns == 0) {
        b->first_ns = now_ns;
    }
    b->last_ns = now_ns;
    b->fb_w = fb_w;
    b->fb_h = fb_h;
    b->total_frames += 1;
    if (mode < 8) {
        b->mode_counts[mode] += 1;
    }
    b->total_wire_bytes += (Uint64)wire_bytes;
    b->total_raw_bytes += (Uint64)raw_bytes;

    if (b->count < KITTY_BENCH_MAX_SAMPLES) {
        if (b->count >= b->cap) {
            Uint32 ncap = b->cap * 2u;
            KITTY_BenchSample *ns;
            if (ncap > KITTY_BENCH_MAX_SAMPLES) {
                ncap = KITTY_BENCH_MAX_SAMPLES;
            }
            ns = (KITTY_BenchSample *)SDL_realloc(b->samples, (size_t)ncap * sizeof(KITTY_BenchSample));
            if (ns) {
                b->samples = ns;
                b->cap = ncap;
            }
        }
        if (b->count < b->cap) {
            KITTY_BenchSample *s = &b->samples[b->count++];
            s->present_us = (float)present_us;
            s->diff_conv_us = (float)diff_conv_us;
            s->hud_us = (float)hud_us;
            s->compress_us = (float)compress_us;
            s->submit_us = (float)submit_us;
            s->dirty_pct = dirty_pct;
            s->wire_bytes = (Uint32)(wire_bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : wire_bytes);
            s->raw_bytes = (Uint32)(raw_bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : raw_bytes);
            s->n_rects = (Uint16)(n_rects > 0 ? n_rects : 0);
            s->mode = mode;
        }
    }
}

void KITTY_BenchQuit(SDL_VideoData *vdata)
{
    KITTY_BenchRecorder *b;
    FILE *fp;
    double elapsed_s = 0.0;
    double fps = 0.0;
    double mb_per_sec = 0.0;
    Uint32 start_i = 0;
    Uint32 n = 0;
    float *tmp = NULL;
    Uint32 i;

    if (!vdata || !vdata->bench) {
        return;
    }
    b = (KITTY_BenchRecorder *)vdata->bench;
    vdata->bench = NULL;

    if (b->last_ns > b->first_ns) {
        elapsed_s = (double)(b->last_ns - b->first_ns) / 1e9;
    }
    if (elapsed_s > 0.001 && b->total_frames > 1) {
        fps = (double)(b->total_frames - 1) / elapsed_s;
        mb_per_sec = ((double)b->total_wire_bytes / (1024.0 * 1024.0)) / elapsed_s;
    }
    if (b->count >= 30u) {
        start_i = 5u; /* skip first 5 startup frames for percentiles */
    }
    n = (b->count > start_i) ? (b->count - start_i) : 0u;

    fp = fopen(b->path, "w");
    if (fp) {
        fprintf(fp, "{\n");
        fprintf(fp, "  \"term\": \"%s\",\n", vdata->term_profile ? vdata->term_profile->name : "unknown");
        fprintf(fp, "  \"fb_w\": %d, \"fb_h\": %d, \"cols\": %d, \"rows\": %d,\n",
                b->fb_w, b->fb_h, vdata->cols, vdata->rows);
        fprintf(fp, "  \"elapsed_s\": %.3f, \"total_frames\": %llu, \"fps\": %.2f,\n",
                elapsed_s, (unsigned long long)b->total_frames, fps);
        fprintf(fp, "  \"total_wire_mb\": %.3f, \"wire_mb_per_s\": %.3f,\n",
                (double)b->total_wire_bytes / (1024.0 * 1024.0), mb_per_sec);
        fprintf(fp, "  \"total_raw_mb\": %.3f, \"async_drops\": %llu,\n",
                (double)b->total_raw_bytes / (1024.0 * 1024.0),
                (unsigned long long)vdata->async_dropped_frames);
        fprintf(fp, "  \"modes\": {\"diff_skip\": %llu, \"upload_skip\": %llu, \"af_multi\": %llu, "
                    "\"af_single\": %llu, \"dirty_at\": %llu, \"full_zlib\": %llu, "
                    "\"full_direct\": %llu, \"full_shm\": %llu},\n",
                (unsigned long long)b->mode_counts[0], (unsigned long long)b->mode_counts[1],
                (unsigned long long)b->mode_counts[2], (unsigned long long)b->mode_counts[3],
                (unsigned long long)b->mode_counts[4], (unsigned long long)b->mode_counts[5],
                (unsigned long long)b->mode_counts[6], (unsigned long long)b->mode_counts[7]);
        tmp = n > 0 ? (float *)SDL_malloc((size_t)n * sizeof(float)) : NULL;
        if (tmp) {
            for (i = 0; i < n; ++i) tmp[i] = b->samples[start_i + i].present_us / 1000.0f;
            KITTY_WriteStatsObj(fp, "present_ms", tmp, n, true);
            for (i = 0; i < n; ++i) tmp[i] = b->samples[start_i + i].diff_conv_us / 1000.0f;
            KITTY_WriteStatsObj(fp, "diff_conv_ms", tmp, n, true);
            for (i = 0; i < n; ++i) tmp[i] = b->samples[start_i + i].compress_us / 1000.0f;
            KITTY_WriteStatsObj(fp, "compress_ms", tmp, n, true);
            for (i = 0; i < n; ++i) tmp[i] = b->samples[start_i + i].submit_us / 1000.0f;
            KITTY_WriteStatsObj(fp, "submit_ms", tmp, n, true);
            for (i = 0; i < n; ++i) tmp[i] = b->samples[start_i + i].hud_us / 1000.0f;
            KITTY_WriteStatsObj(fp, "hud_ms", tmp, n, true);
            for (i = 0; i < n; ++i) tmp[i] = (float)b->samples[start_i + i].wire_bytes / 1024.0f;
            KITTY_WriteStatsObj(fp, "wire_kb", tmp, n, true);
            for (i = 0; i < n; ++i) tmp[i] = (float)b->samples[start_i + i].raw_bytes / 1024.0f;
            KITTY_WriteStatsObj(fp, "raw_kb", tmp, n, true);
            for (i = 0; i < n; ++i) tmp[i] = b->samples[start_i + i].dirty_pct;
            KITTY_WriteStatsObj(fp, "dirty_pct", tmp, n, true);
            for (i = 0; i < n; ++i) tmp[i] = (float)b->samples[start_i + i].n_rects;
            KITTY_WriteStatsObj(fp, "af_rects", tmp, n, false);
            SDL_free(tmp);
        } else {
            fprintf(fp, "  \"samples\": 0\n");
        }
        fprintf(fp, "}\n");
        fclose(fp);
    }

    SDL_free(b->samples);
    SDL_free(b);
}

/*
 * Free rgb_scratch/pack_scratch and reset present state on wdata: dimensions,
 * live_image_id, overlay_count, and last_upload_hash. Safe if wdata is NULL.
 */
static void KITTY_FreeRGBScratch(SDL_WindowData *wdata)
{
    if (!wdata) {
        return;
    }
    SDL_free(wdata->rgb_scratch);
    wdata->rgb_scratch = NULL;
    SDL_free(wdata->prev_rgb_scratch);
    wdata->prev_rgb_scratch = NULL;
    SDL_free(wdata->pack_scratch);
    wdata->pack_scratch = NULL;
    wdata->pack_scratch_cap = 0;
    wdata->rgb_w = 0;
    wdata->rgb_h = 0;
    wdata->scratch_bpp = 0;
    wdata->rgb_valid = false;
    wdata->prev_rgb_valid = false;
    wdata->live_image_id = 0;
    wdata->active_frame = 1u;
    wdata->frame2_created = false;
    wdata->overlay_count = 0;
    wdata->last_upload_hash = 0;
    wdata->last_upload_hash_valid = false;
}

/*
 * Ensure rgb_scratch buffer exists for w×h at bpp 3 or 4.
 * Reuses existing buffer when size/bpp match; otherwise frees and mallocs.
 * Clears rgb_valid and live_image_id on realloc. Returns false on OOM/bad args.
 */
static bool KITTY_EnsureRGBScratch(SDL_WindowData *wdata, int w, int h, int bpp)
{
    size_t need;
    if (!wdata || w <= 0 || h <= 0 || (bpp != 3 && bpp != 4)) {
        return false;
    }
    need = (size_t)w * (size_t)h * (size_t)bpp;
    if (wdata->rgb_scratch && wdata->rgb_w == w && wdata->rgb_h == h &&
        wdata->scratch_bpp == bpp) {
        return true;
    }
    KITTY_FreeRGBScratch(wdata);
    wdata->rgb_scratch = (Uint8 *)SDL_malloc(need);
    if (!wdata->rgb_scratch) {
        KITTY_FreeRGBScratch(wdata);
        return false;
    }
    wdata->rgb_w = w;
    wdata->rgb_h = h;
    wdata->scratch_bpp = bpp;
    wdata->rgb_valid = false;
    wdata->live_image_id = 0;
    return true;
}

static Uint8 *KITTY_EnsurePackScratch(SDL_WindowData *wdata, size_t need)
{
    Uint8 *p;
    if (!wdata || need == 0) {
        return NULL;
    }
    if (wdata->pack_scratch && wdata->pack_scratch_cap >= need) {
        return wdata->pack_scratch;
    }
    p = (Uint8 *)SDL_realloc(wdata->pack_scratch, need);
    if (!p) {
        return NULL;
    }
    wdata->pack_scratch = p;
    wdata->pack_scratch_cap = need;
    return p;
}

/*
 * Create the window's software framebuffer surface (ARGB8888 or XRGB8888 per
 * SDL_KITTY_FB_ALPHA / KITTY_SelectFbAlpha). Stores it under KITTY_SURFACE,
 * frees any prior RGB scratch, and returns format, pixels, and pitch to SDL.
 */
bool SDL_KITTY_CreateWindowFramebuffer(SDL_VideoDevice *_this, SDL_Window *window, SDL_PixelFormat *format, void **pixels, int *pitch)
{
    SDL_WindowData *wdata = window ? (SDL_WindowData *)window->internal : NULL;
    SDL_Surface *surface;
    const bool want_alpha = KITTY_SelectFbAlpha(SDL_getenv("SDL_KITTY_FB_ALPHA"));
    const SDL_PixelFormat surface_format = want_alpha ? SDL_PIXELFORMAT_ARGB8888 : SDL_PIXELFORMAT_XRGB8888;
    int w, h;
    (void)_this;

    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w <= 0 || h <= 0) {
        return SDL_SetError("invalid kitty framebuffer size");
    }
    surface = SDL_CreateSurface(w, h, surface_format);
    if (!surface) {
        return false;
    }

    if (wdata) {
        KITTY_FreeRGBScratch(wdata);
        wdata->fb_surface = surface;
    }

    SDL_SetSurfaceProperty(SDL_GetWindowProperties(window), KITTY_SURFACE, surface);
    *format = surface_format;
    *pixels = surface->pixels;
    *pitch = surface->pitch;
    return true;
}

static bool KITTY_RectOverlapsDirty(const SDL_Rect *r, KITTY_PresentConvertMode convert_mode,
                                    const SDL_Rect *multi_rects, int multi_numrects,
                                    const SDL_Rect *dirty)
{
    int i;
    if (!r || r->w <= 0 || r->h <= 0) {
        return false;
    }
    if (convert_mode != KITTY_CONVERT_DIRTY) {
        return true;
    }
    if (multi_rects && multi_numrects > 1) {
        for (i = 0; i < multi_numrects; ++i) {
            if (SDL_HasRectIntersection(r, &multi_rects[i])) {
                return true;
            }
        }
        return false;
    }
    return dirty ? SDL_HasRectIntersection(r, dirty) : true;
}

/*
 * Present window surface dirty rects over Kitty graphics. Converts to RGB(A)
 * scratch; may tile-diff (identical → early out), upload_skip on matching
 * FNV hash, sparse multi/single a=f (dirty BW, q=2 quiet edits), dirty_at /
 * dirty_union a=T overlays, or full a=T with optional pingpong image swap.
 * Updates live_image_id, rgb_valid, overlays, and perf counters on success.
 */
bool SDL_KITTY_UpdateWindowFramebuffer(SDL_VideoDevice *_this, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    SDL_VideoData *vdata = (SDL_VideoData *)_this->internal;
    SDL_WindowData *wdata = (SDL_WindowData *)window->internal;
    SDL_Surface *surface;
    bool ok = false;
    Uint32 image_id;
    SDL_Rect dirty;
    KITTY_PresentConvertMode convert_mode;
    KITTY_PresentWireMode wire_mode = KITTY_WIRE_FULL;
    SDL_Rect full;
    size_t convert_px;
    size_t upload_px;
    Uint8 *packed = NULL;

    if (!vdata || !wdata) {
        return SDL_SetError("kitty video/window data missing");
    }
    surface = wdata->fb_surface;
    if (!surface) {
        surface = (SDL_Surface *)SDL_GetPointerProperty(SDL_GetWindowProperties(window), KITTY_SURFACE, NULL);
        if (!surface) {
            return SDL_SetError("Couldn't find kitty surface for window");
        }
        wdata->fb_surface = surface;
    }

    /* Card viewport still clamped to a stub grid (e.g. 80×24 while req is
     * 76×38): skip presents so the first paint lands after WINCH grows the
     * pane. Avoids the first-click jump where a=p leaves the image off-chrome. */
    if (vdata->vp_cols_req > 0 && vdata->vp_rows_req > 0 &&
        vdata->vp_rows > 0 && vdata->vp_rows < vdata->vp_rows_req) {
#ifdef SDL_KITTY_RUNTIME_DEBUG
        if (KITTY_DebugEnabled()) {
            static int skip_n;
            if ((skip_n++ % 60) == 0) {
                SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO,
                             "kitty: defer present until viewport fits (live %dx%d req %dx%d grid %dx%d)",
                             vdata->vp_cols, vdata->vp_rows,
                             vdata->vp_cols_req, vdata->vp_rows_req,
                             vdata->cols, vdata->rows);
            }
        }
#endif
        return true;
    }

    /* Reset per-present perf fields (TransmitRGB / a=f refresh on success). */
    vdata->last_wire_bytes = 0;
    vdata->last_raw_bytes = 0;
    vdata->last_ms_tx = 0.0;
    vdata->last_ms_ack = -1.0;
    vdata->last_ms_compress = 0.0;
    vdata->last_ms_submit = 0.0;
    vdata->last_af_rects = 0;

    {
        const Uint64 present_t0 = SDL_GetTicksNS();
        const Uint64 now_ms = SDL_GetTicks();
        Uint64 diff_conv_ns = 0;
        Uint64 hud_ns = 0;
        Uint64 stage_t0 = 0;
        const bool use_rgba = SDL_ISPIXELFORMAT_ALPHA(surface->format);
        const int bpp = use_rgba ? 4 : 3;
        const int kitty_f = use_rgba ? 32 : 24;
        bool diff_proved_changed = false;
        bool upload_skip_enabled = false;
        bool have_pre_hash = false;
        bool single_prepacked = false;
        bool ov_active = false;
        bool ov_needs_redraw = false;
        bool ov_applied = false;
        Uint8 ov_alpha = 0;
        SDL_Rect ov_rect = { 0, 0, 0, 0 };
        bool hud_active = false;
        bool hud_needs_redraw = false;
        bool hud_applied = false;
        SDL_Rect hud_rect = { 0, 0, 0, 0 };
        bool scroll_compose_ok = false;
        bool scroll_compose_hit = false;
        bool scroll_inplace_hit = false;
        bool scroll_roi_active = false;
        const bool prev_rgb_was_valid = wdata->prev_rgb_valid;
        SDL_Rect scroll_roi_rect = { 0, 0, 0, 0 };
        int scroll_dx = 0;
        int scroll_dy = 0;
        SDL_Rect scroll_rects[16];
        int scroll_numrects = 0;
        Uint64 pre_hash = 0;
        SDL_Rect diff_rects[16];
        int diff_n = 0;
        const SDL_Rect *multi_rects = rects;
        int multi_numrects = numrects;

        if (vdata->bench) {
            stage_t0 = SDL_GetTicksNS();
        }
        if (vdata->hud && vdata->capture) {
            Uint64 rec_start = 0;
            const bool is_rec = KITTY_CaptureIsRecording((const KITTY_Capture *)vdata->capture, &rec_start);
            KITTY_HudSetRecording((KITTY_PerfHud *)vdata->hud, is_rec, rec_start);
        }
        if (vdata->overlay) {
            ov_active = KITTY_OverlayEvaluate((KITTY_ToastOverlay *)vdata->overlay,
                                              surface->w, surface->h, now_ms,
                                              &ov_rect, &ov_alpha, &ov_needs_redraw);
        }
        if (vdata->hud) {
            hud_active = KITTY_HudEvaluate((KITTY_PerfHud *)vdata->hud,
                                           surface->w, surface->h, now_ms,
                                           &hud_rect, &hud_needs_redraw);
        }
        if (vdata->bench) {
            hud_ns += SDL_GetTicksNS() - stage_t0;
        }

        if (!KITTY_EnsureRGBScratch(wdata, surface->w, surface->h, bpp)) {
            return false;
        }
        if (vdata->bench) {
            stage_t0 = SDL_GetTicksNS();
        }

        if (vdata->cfg_cached) {
            if (!vdata->cfg_dirty_enabled || !wdata->rgb_valid || surface->w <= 0 || surface->h <= 0 ||
                !KITTY_UnionRects(surface->w, surface->h, rects, numrects, &dirty)) {
                dirty.x = 0;
                dirty.y = 0;
                dirty.w = surface->w;
                dirty.h = surface->h;
                convert_mode = KITTY_CONVERT_FULL;
            } else {
                convert_mode = KITTY_CONVERT_DIRTY;
            }
        } else {
            convert_mode = KITTY_ChooseConvertMode(surface->w, surface->h, rects, numrects,
                                                   wdata->rgb_valid, &dirty);
        }
        full.x = 0;
        full.y = 0;
        full.w = surface->w;
        full.h = surface->h;

        /*
         * Fused convert + multi-rect tile-diff for full-frame presents (MAME
         * soft always flips the whole surface) AND large single coarse dirty
         * rects (e.g. particle bursts unioned into one 50% bbox over a static
         * photographic backdrop). Compares surface pixels directly against
         * rgb_scratch in one pass, updating changed tiles in-place and carving
         * sparse clusters into up to 14 parallel a=f patches.
         */
        {
            const float app_cov = KITTY_CoverageRatio(surface->w, surface->h, &dirty);
            const size_t dirty_area = (dirty.w > 0 && dirty.h > 0)
                                          ? ((size_t)dirty.w * (size_t)dirty.h)
                                          : 0u;
            const bool fb_diff_on = vdata->cfg_cached
                                        ? vdata->cfg_fb_diff
                                        : KITTY_SelectFbDiff(SDL_getenv("SDL_KITTY_FB_DIFF"),
                                                             vdata->term_profile ? vdata->term_profile->fb_diff : true);
#if defined(SDL_KITTY_HAVE_LIBKITTYOPS) && (SDL_BYTEORDER == SDL_LIL_ENDIAN)
            const bool single_coarse_roi =
                (rects && numrects == 1 && app_cov < 0.90f &&
                 (app_cov >= 0.12f || dirty_area >= 49152u) &&
                 (surface->format == SDL_PIXELFORMAT_XRGB8888 ||
                  surface->format == SDL_PIXELFORMAT_ARGB8888));
#else
            const bool single_coarse_roi = false;
            (void)dirty_area;
#endif
            const bool want_diff = fb_diff_on && wdata->rgb_valid && (app_cov >= 0.90f || single_coarse_roi);
            if (want_diff) {
                {
                    const int tile = vdata->cfg_cached
                                         ? vdata->cfg_fb_diff_tile
                                         : KITTY_SelectFbDiffTile(
                                               SDL_getenv("SDL_KITTY_FB_DIFF_TILE"),
                                               vdata->term_profile ? vdata->term_profile->fb_diff_tile : 32);
                    const float cover = vdata->cfg_cached
                                            ? vdata->cfg_fb_diff_cover
                                            : KITTY_SelectFbDiffCover(
                                                  SDL_getenv("SDL_KITTY_FB_DIFF_COVER"),
                                                  vdata->term_profile ? vdata->term_profile->fb_diff_cover : 0.45f);
                    const SDL_Rect *diff_roi = single_coarse_roi ? &dirty : NULL;
                    /* Reserve 2 slots in diff_rects[16] for overlay + HUD appends so
                     * multi_numrects stays <= KITTY_MR_MAX (16) and never drops HUD redraws. */
                    const KITTY_DiffOutcome diff =
                        KITTY_ConvertAndTileDiffRectsROI(surface, wdata->rgb_scratch, use_rgba,
                                                         diff_roi, tile, cover, diff_rects,
                                                         (int)(sizeof(diff_rects) / sizeof(diff_rects[0])) - 2,
                                                         &diff_n, &dirty);
                    if (diff == KITTY_DIFF_NONE) {
                        if (vdata->capture && wdata->rgb_scratch) {
                            char cap_toast[192];
                            if (KITTY_CaptureOnFrame((KITTY_Capture *)vdata->capture,
                                                     wdata->rgb_scratch, surface->w, surface->h, bpp,
                                                     now_ms, cap_toast, sizeof(cap_toast))) {
                                KITTY_OverlayShowTransient((KITTY_ToastOverlay **)&vdata->overlay,
                                                           cap_toast, 2800u, now_ms);
                                ov_active = KITTY_OverlayEvaluate((KITTY_ToastOverlay *)vdata->overlay,
                                                                  surface->w, surface->h, now_ms,
                                                                  &ov_rect, &ov_alpha, &ov_needs_redraw);
                                if (vdata->hud) {
                                    Uint64 rec_start = 0;
                                    const bool is_rec = KITTY_CaptureIsRecording((const KITTY_Capture *)vdata->capture, &rec_start);
                                    KITTY_HudSetRecording((KITTY_PerfHud *)vdata->hud, is_rec, rec_start);
                                    hud_active = KITTY_HudEvaluate((KITTY_PerfHud *)vdata->hud,
                                                                   surface->w, surface->h, now_ms,
                                                                   &hud_rect, &hud_needs_redraw);
                                }
                            }
                        }
                        if ((ov_needs_redraw || hud_needs_redraw) && wdata->placed) {
                            dirty = ov_needs_redraw ? ov_rect : hud_rect;
                            multi_rects = NULL;
                            multi_numrects = 0;
                            diff_proved_changed = true;
                            convert_mode = KITTY_CONVERT_DIRTY;
                            goto kitty_present_after_convert;
                        }
                        if (vdata->bench) {
                            const Uint64 t1 = SDL_GetTicksNS();
                            diff_conv_ns += t1 - stage_t0;
                            KITTY_BenchRecord(vdata, surface->w, surface->h, t1,
                                              (double)(t1 - present_t0) / 1000.0,
                                              (double)diff_conv_ns / 1000.0,
                                              (double)hud_ns / 1000.0,
                                              0.0, 0.0, 0u, 0u, 0.0f,
                                              KITTY_BMODE_DIFF_SKIP, 0);
                        }
                        if (vdata->hud) {
                            KITTY_HudRecordFrame((KITTY_PerfHud *)vdata->hud, SDL_GetTicksNS(),
                                                 (double)(SDL_GetTicksNS() - present_t0) / 1000000.0,
                                                 0u, 0.0f, "SKIP", vdata->cfg_async_drop,
                                                 vdata->async_dropped_frames);
                        }
#ifdef SDL_KITTY_RUNTIME_DEBUG
                        if (KITTY_DebugEnabled()) {
                            static int skips;
                            if (skips < 4 || (skips % 120) == 0) {
                                SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO,
                                             "kitty: present diff_skip (identical FB)");
                            }
                            skips++;
                        }
#endif
                        return true;
                    }
                    diff_proved_changed = true;
                    if (diff == KITTY_DIFF_RECT && diff_n > 1) {
                        multi_rects = diff_rects;
                        multi_numrects = diff_n;
                    } else if (diff == KITTY_DIFF_RECT && diff_n == 1) {
                        dirty = diff_rects[0];
                    }
                    /* DIFF_FULL / DIFF_RECT both keep the tile-change bbox (do not
                     * expand to the full FB). af_max_coverage then chooses sparse a=f
                     * vs zlib/direct full a=T. Expanding to full used to force
                     * full-frame a=f on Rex (af_max=1.01) even when only ~half the
                     * tiles changed. */
#ifdef SDL_KITTY_RUNTIME_DEBUG
                    if (KITTY_DebugEnabled() && diff == KITTY_DIFF_FULL) {
                        static int fulls;
                        if (fulls < 4 || (fulls % 60) == 0) {
                            const float bc = KITTY_CoverageRatio(surface->w, surface->h, &dirty);
                            SDL_LogDebug(SDL_LOG_CATEGORY_VIDEO,
                                         "kitty: tile-diff FULL bbox=%dx%d cov=%.2f (kept bbox)",
                                         dirty.w, dirty.h, (double)bc);
                        }
                        fulls++;
                    }
#endif
                    convert_mode = KITTY_CONVERT_DIRTY;
                }
                goto kitty_present_after_convert;
            }
        }

        if (convert_mode == KITTY_CONVERT_DIRTY) {
            if (rects && numrects == 1) {
                /* Single explicit dirty rect: convert, diff-check, and pack into
                 * pack_scratch on Core 0 in one L1-hot pass (zero scratch read-back). */
                const size_t rpx = (size_t)dirty.w * (size_t)dirty.h;
                const size_t pack_cap = rpx * (size_t)bpp;
                const size_t max_af_px = vdata->cfg_cached
                                             ? vdata->cfg_af_max_pixels
                                             : ((vdata->term_profile && vdata->term_profile->af_max_pixels > 0)
                                                    ? vdata->term_profile->af_max_pixels
                                                    : ((size_t)160 * 1024));
                bool rchg = false;
                bool conv_ok = false;
                if (rpx > 0 && rpx <= max_af_px) {
                    Uint8 *pbuf = KITTY_EnsurePackScratch(wdata, pack_cap);
                    if (pbuf) {
                        size_t plen = 0;
                        conv_ok = KITTY_ConvertSurfaceRectCheckAndPack(
                            surface, &dirty, wdata->rgb_scratch, pbuf, pack_cap,
                            use_rgba, &rchg, &plen);
                        if (conv_ok && rchg) {
                            single_prepacked = true;
                        }
                    }
                }
                if (!conv_ok) {
                    conv_ok = KITTY_ConvertSurfaceRectCheckChanged(
                        surface, &dirty, wdata->rgb_scratch, use_rgba, &rchg);
                }
                if (!conv_ok) {
                    convert_mode = KITTY_CONVERT_FULL;
                } else if (!rchg && wdata->placed) {
                    const bool cap_pending = KITTY_CaptureHasPending((const KITTY_Capture *)vdata->capture);
                    if (ov_needs_redraw || hud_needs_redraw || cap_pending) {
                        dirty = ov_needs_redraw ? ov_rect : (hud_needs_redraw ? hud_rect : dirty);
                        multi_rects = NULL;
                        multi_numrects = 0;
                        single_prepacked = false;
                        diff_proved_changed = true;
                    } else {
                        ok = true;
                        wire_mode = KITTY_WIRE_UPLOAD_SKIP;
                        convert_px = 0;
                        upload_px = 0;
                        vdata->skip_presents += 1;
                        goto kitty_present_log;
                    }
                } else {
                    diff_proved_changed = true;
                }
            } else if (rects && numrects > 1) {
                /* Convert ONLY the app-supplied dirty rects (not their bloated
                 * union bounding box) while checking whether any pixel changed.
                 * Leaves rgb_scratch 100% up-to-date and avoids a full-FB hash. */
                SDL_Rect changed_rects[32];
                int changed_n = 0;
                bool overflow_changed = false;
                bool any_changed = false;
                bool any_valid = false;
                int ri;
                for (ri = 0; ri < numrects; ++ri) {
                    bool rchg = false;
                    if (KITTY_ConvertSurfaceRectCheckChanged(surface, &rects[ri],
                                                             wdata->rgb_scratch, use_rgba, &rchg)) {
                        any_valid = true;
                        if (rchg) {
                            any_changed = true;
                            if (changed_n < (int)(sizeof(changed_rects) / sizeof(changed_rects[0]))) {
                                changed_rects[changed_n++] = rects[ri];
                            } else {
                                overflow_changed = true;
                            }
                        }
                    }
                }
                if (!any_valid) {
                    convert_mode = KITTY_CONVERT_FULL;
                } else if (!any_changed && wdata->placed) {
                    const bool cap_pending = KITTY_CaptureHasPending((const KITTY_Capture *)vdata->capture);
                    if (ov_needs_redraw || hud_needs_redraw || cap_pending) {
                        dirty = ov_needs_redraw ? ov_rect : (hud_needs_redraw ? hud_rect : dirty);
                        multi_rects = NULL;
                        multi_numrects = 0;
                        diff_proved_changed = true;
                    } else {
                        /* Every pixel in every dirty rect matched rgb_scratch! */
                        ok = true;
                        wire_mode = KITTY_WIRE_UPLOAD_SKIP;
                        convert_px = 0;
                        upload_px = 0;
                        vdata->skip_presents += 1;
                        goto kitty_present_log;
                    }
                } else {
                    diff_proved_changed = true;
                    if (!overflow_changed && changed_n > 0) {
                        if (changed_n == 1) {
                            dirty = changed_rects[0];
                            multi_rects = NULL;
                            multi_numrects = 0;
                        } else if (changed_n <= (int)(sizeof(diff_rects) / sizeof(diff_rects[0]))) {
                            int ci;
                            for (ci = 0; ci < changed_n; ++ci) {
                                diff_rects[ci] = changed_rects[ci];
                            }
                            multi_rects = diff_rects;
                            multi_numrects = changed_n;
                            KITTY_UnionRects(surface->w, surface->h, diff_rects, changed_n, &dirty);
                        }
                    }
                }
            } else {
                const bool conv_ok = use_rgba
                                         ? KITTY_ConvertSurfaceRectToRGBA(surface, &dirty, wdata->rgb_scratch)
                                         : KITTY_ConvertSurfaceRectToRGB(surface, &dirty, wdata->rgb_scratch);
                if (!conv_ok) {
                    convert_mode = KITTY_CONVERT_FULL;
                }
            }
        }
        if (convert_mode == KITTY_CONVERT_FULL) {
            const bool conv_ok = use_rgba
                                     ? KITTY_ConvertSurfaceRectToRGBA(surface, &full, wdata->rgb_scratch)
                                     : KITTY_ConvertSurfaceRectToRGB(surface, &full, wdata->rgb_scratch);
            if (!conv_ok) {
                return SDL_SetError("kitty RGB convert failed");
            }
            dirty = full;
        }

    kitty_present_after_convert:
        if (vdata->bench && stage_t0) {
            diff_conv_ns += SDL_GetTicksNS() - stage_t0;
            stage_t0 = 0;
        }
        convert_px = (size_t)dirty.w * (size_t)dirty.h;
        upload_px = (size_t)surface->w * (size_t)surface->h;
        wire_mode = (convert_mode == KITTY_CONVERT_DIRTY) ? KITTY_WIRE_DIRTY_CPU : KITTY_WIRE_FULL;

        /*
         * Exp 6: if the full scratch matches the last successful upload, skip
         * the wire (covers dirty_cpu full a=T storms when pixels did not change).
         * Skip hashing completely when tile-diff already proved pixels changed
         * (tile-diff handles identical full-surface frames in ~80 us), and
         * reuse pre_hash after upload so we never hash twice in one frame.
         */
        upload_skip_enabled = vdata->cfg_cached
                                  ? vdata->cfg_upload_skip
                                  : KITTY_SelectUploadSkip(
                                        SDL_getenv("SDL_KITTY_UPLOAD_SKIP"),
                                        vdata->term_profile ? vdata->term_profile->upload_skip : true);
        if (upload_skip_enabled && !diff_proved_changed && !ov_needs_redraw && !hud_needs_redraw &&
            !KITTY_CaptureHasPending((const KITTY_Capture *)vdata->capture) && wdata->rgb_scratch) {
            const size_t bytes =
                (size_t)surface->w * (size_t)surface->h * (size_t)bpp;
            pre_hash = KITTY_FastHash64(wdata->rgb_scratch, bytes);
            have_pre_hash = true;
            if (wdata->placed && wdata->last_upload_hash_valid &&
                pre_hash == wdata->last_upload_hash) {
                ok = true;
                wire_mode = KITTY_WIRE_UPLOAD_SKIP;
                upload_px = 0;
                vdata->skip_presents += 1;
                goto kitty_present_log;
            }
        }

        /* Run pending F10 PNG screenshot or active Shift+F10 video capture on
         * pristine game pixels (before HUD/toast compositing). */
        if (vdata->capture && wdata->rgb_scratch) {
            char cap_toast[192];
            if (KITTY_CaptureOnFrame((KITTY_Capture *)vdata->capture,
                                     wdata->rgb_scratch, surface->w, surface->h, bpp,
                                     now_ms, cap_toast, sizeof(cap_toast))) {
                KITTY_OverlayShowTransient((KITTY_ToastOverlay **)&vdata->overlay,
                                           cap_toast, 2800u, now_ms);
                ov_active = KITTY_OverlayEvaluate((KITTY_ToastOverlay *)vdata->overlay,
                                                  surface->w, surface->h, now_ms,
                                                  &ov_rect, &ov_alpha, &ov_needs_redraw);
                if (vdata->hud) {
                    Uint64 rec_start = 0;
                    const bool is_rec = KITTY_CaptureIsRecording((const KITTY_Capture *)vdata->capture, &rec_start);
                    KITTY_HudSetRecording((KITTY_PerfHud *)vdata->hud, is_rec, rec_start);
                    hud_active = KITTY_HudEvaluate((KITTY_PerfHud *)vdata->hud,
                                                   surface->w, surface->h, now_ms,
                                                   &hud_rect, &hud_needs_redraw);
                }
            }
        }

#ifdef SDL_KITTY_HAVE_LIBKITTYOPS
        /* Scroll detection + shifted diff on pristine game pixels (before HUD blend)
         * when terminal supports a=c compose. Uses 2-frame ping-pong when 2 RGBA
         * frames fit in storage_bytes, or single-frame disjoint-strip in-place a=c
         * (0 extra frame RAM) when only 1 RGBA frame fits (e.g. Retina Rex 10 MB cap). */
        {
            const size_t storage_lim = vdata->term_profile ? vdata->term_profile->facts.storage_bytes : 0u;
            const size_t one_frame_rgba = (size_t)surface->w * (size_t)surface->h * 4u;
            const size_t two_frame_rgba = one_frame_rgba * 2u;
            const bool scroll_two_frame_ok = (storage_lim == 0u || two_frame_rgba <= storage_lim);
            /* Single-frame in-place a=c (r=1,c=1) allocates 0 extra terminal bytes:
             * once frame 1 is already placed, it is safe regardless of storage_lim
             * (e.g. 1:1 Retina panes with SDL_KITTY_FB_MAX=0 on Rex). */
            const bool scroll_inplace_ok = !scroll_two_frame_ok;
            scroll_compose_ok =
                vdata->cfg_cached && vdata->cfg_scroll_compose && vdata->cfg_dirty_bw &&
                wdata->rgb_scratch != NULL &&
                (scroll_two_frame_ok || scroll_inplace_ok);
            if (scroll_compose_ok && !wdata->prev_rgb_scratch) {
                wdata->prev_rgb_scratch = (Uint8 *)SDL_malloc((size_t)surface->w * (size_t)surface->h * (size_t)bpp);
                wdata->prev_rgb_valid = false;
            }
            if (scroll_compose_ok && wdata->prev_rgb_scratch && wdata->prev_rgb_valid &&
                wdata->placed && wdata->live_image_id != 0 &&
                convert_mode == KITTY_CONVERT_DIRTY &&
                KITTY_CoverageRatio(surface->w, surface->h, &dirty) >= 0.20f) {
                /* Adaptive backoff: after 4 consecutive misses (e.g. fractionally-scaled
                 * emulator or 3D scene), probe only every 30th large frame (~0 overhead). */
                const bool probe_now = (wdata->scroll_miss_streak < 4) ||
                                       ((wdata->scroll_miss_streak % 30) == 0);
                kops_rect kroi = { dirty.x, dirty.y, dirty.w, dirty.h };
                int32_t sdx = 0, sdy = 0;
                float sconf = 0.0f;
                if (probe_now &&
                    kops_detect_scroll(wdata->prev_rgb_scratch, wdata->rgb_scratch,
                                       surface->w, surface->h, bpp, &kroi, &sdx, &sdy, &sconf)) {
                    kops_rect ksrects[12];
                    kops_rect ksbbox;
                    int32_t ksn = 0;
                    const int tile = vdata->cfg_fb_diff_tile > 0 ? vdata->cfg_fb_diff_tile : 32;
                    const int32_t abs_dx = sdx >= 0 ? sdx : -sdx;
                    const int32_t abs_dy = sdy >= 0 ? sdy : -sdy;
                    const bool use_roi =
                        (KITTY_CoverageRatio(surface->w, surface->h, &dirty) < 0.85f) &&
                        (kroi.w > abs_dx) && (kroi.h > abs_dy);
                    int32_t inplace_strips = 0;
                    bool inplace_feasible = false;
                    if (scroll_inplace_ok) {
                        static int max_strips_cached = -1;
                        const kops_rect sbox = use_roi ? kroi : (kops_rect){ 0, 0, surface->w, surface->h };
                        if (max_strips_cached < 0) {
                            const char *env = SDL_getenv("SDL_KITTY_INPLACE_MAX_STRIPS");
                            const int v = (env && env[0]) ? SDL_atoi(env) : 0;
                            max_strips_cached = (v > 0) ? v : 2200;
                        }
                        inplace_strips = kops_inplace_scroll_strip_count(&sbox, sdx, sdy);
                        inplace_feasible = (inplace_strips > 0 && inplace_strips <= max_strips_cached);
                    }
                    if ((scroll_two_frame_ok || inplace_feasible) &&
                        kops_diff_shifted_rects_roi(wdata->prev_rgb_scratch, wdata->rgb_scratch,
                                                    surface->w, surface->h, bpp,
                                                    use_roi ? &kroi : NULL, sdx, sdy, tile, 0.90f,
                                                    ksrects, 12, &ksn, &ksbbox) == KOPS_DIFF_RECT && ksn > 0) {
                        size_t shifted_px = 0, unshifted_px = 0;
                        int si;
                        for (si = 0; si < ksn; ++si) {
                            shifted_px += (size_t)ksrects[si].w * (size_t)ksrects[si].h;
                        }
                        if (multi_rects && multi_numrects > 1) {
                            for (si = 0; si < multi_numrects; ++si) {
                                unshifted_px += (size_t)multi_rects[si].w * (size_t)multi_rects[si].h;
                            }
                        } else {
                            unshifted_px = (size_t)dirty.w * (size_t)dirty.h;
                        }
                        {
                            const size_t eff_shifted_px =
                                scroll_two_frame_ok ? shifted_px : (shifted_px + (size_t)inplace_strips * 240u);
                            if (eff_shifted_px * 5u < unshifted_px * 3u) {
                                for (si = 0; si < ksn && si < 12; ++si) {
                                    scroll_rects[si].x = ksrects[si].x;
                                    scroll_rects[si].y = ksrects[si].y;
                                    scroll_rects[si].w = ksrects[si].w;
                                    scroll_rects[si].h = ksrects[si].h;
                                }
                                scroll_numrects = ksn;
                                scroll_dx = (int)sdx;
                                scroll_dy = (int)sdy;
                                scroll_roi_active = use_roi;
                                if (use_roi) {
                                    scroll_roi_rect = dirty;
                                }
                                scroll_inplace_hit = !scroll_two_frame_ok;
                                scroll_compose_hit = true;
                                wdata->scroll_miss_streak = 0;
                            }
                        }
                    }
                }
                if (!scroll_compose_hit) {
                    wdata->scroll_miss_streak++;
                }
            }
        }
#endif

        /* Temporarily composite active HUD toast & F12 perf HUD onto rgb_scratch
         * ONLY when their rect is actually going to be transmitted (redrawing or
         * overlapping dirty rects). Skips 80-90% of HUD blend+restore work on
         * sparse/pillarboxed frames; full a=T fallback applies lazily if needed. */
        if (vdata->bench) {
            stage_t0 = SDL_GetTicksNS();
        }
        if (ov_active && wdata->rgb_scratch &&
            (scroll_compose_hit || ov_needs_redraw || KITTY_RectOverlapsDirty(&ov_rect, convert_mode, multi_rects, multi_numrects, &dirty))) {
            ov_applied = KITTY_OverlayApply((KITTY_ToastOverlay *)vdata->overlay,
                                            wdata->rgb_scratch, surface->w, surface->h,
                                            bpp, ov_alpha);
            if (ov_applied && single_prepacked && SDL_HasRectIntersection(&dirty, &ov_rect)) {
                single_prepacked = false;
            }
        }
        if (hud_active && wdata->rgb_scratch &&
            (scroll_compose_hit || hud_needs_redraw || KITTY_RectOverlapsDirty(&hud_rect, convert_mode, multi_rects, multi_numrects, &dirty))) {
            hud_applied = KITTY_HudApply((KITTY_PerfHud *)vdata->hud,
                                         wdata->rgb_scratch, surface->w, surface->h, bpp);
            if (hud_applied && single_prepacked && SDL_HasRectIntersection(&dirty, &hud_rect)) {
                single_prepacked = false;
            }
        }
        if (vdata->bench && stage_t0) {
            hud_ns += SDL_GetTicksNS() - stage_t0;
            stage_t0 = 0;
        }
        if (ov_needs_redraw && convert_mode == KITTY_CONVERT_DIRTY && ov_rect.w > 0 && ov_rect.h > 0) {
            /* Ensure ov_rect is transmitted even if game dirty rects were elsewhere. */
            if (multi_rects && multi_numrects > 1) {
                if (multi_rects != diff_rects && multi_numrects < 15) {
                    int mi;
                    for (mi = 0; mi < multi_numrects; ++mi) {
                        diff_rects[mi] = multi_rects[mi];
                    }
                    diff_rects[multi_numrects] = ov_rect;
                    multi_rects = diff_rects;
                    multi_numrects += 1;
                } else if (multi_rects == diff_rects && multi_numrects < 16) {
                    diff_rects[multi_numrects++] = ov_rect;
                }
                KITTY_UnionRects(surface->w, surface->h, multi_rects, multi_numrects, &dirty);
            } else if (!(dirty.x == ov_rect.x && dirty.y == ov_rect.y &&
                         dirty.w == ov_rect.w && dirty.h == ov_rect.h)) {
                diff_rects[0] = dirty;
                diff_rects[1] = ov_rect;
                multi_rects = diff_rects;
                multi_numrects = 2;
                KITTY_UnionRects(surface->w, surface->h, diff_rects, 2, &dirty);
                single_prepacked = false;
            }
            convert_px = (size_t)dirty.w * (size_t)dirty.h;
        }
        if (hud_needs_redraw && convert_mode == KITTY_CONVERT_DIRTY && hud_rect.w > 0 && hud_rect.h > 0) {
            SDL_Rect hud_prev_rect;
            const bool hud_moved = KITTY_HudGetPrevRectIfMoved((const KITTY_PerfHud *)vdata->hud, &hud_prev_rect);
            if (multi_rects && multi_numrects > 1) {
                if (multi_rects != diff_rects && multi_numrects < 14) {
                    int mi;
                    for (mi = 0; mi < multi_numrects; ++mi) {
                        diff_rects[mi] = multi_rects[mi];
                    }
                    diff_rects[multi_numrects++] = hud_rect;
                    if (hud_moved && hud_prev_rect.w > 0 && hud_prev_rect.h > 0) {
                        diff_rects[multi_numrects++] = hud_prev_rect;
                    }
                    multi_rects = diff_rects;
                } else if (multi_rects == diff_rects && multi_numrects < 15) {
                    diff_rects[multi_numrects++] = hud_rect;
                    if (hud_moved && hud_prev_rect.w > 0 && hud_prev_rect.h > 0 && multi_numrects < 16) {
                        diff_rects[multi_numrects++] = hud_prev_rect;
                    }
                }
                KITTY_UnionRects(surface->w, surface->h, multi_rects, multi_numrects, &dirty);
            } else if (!(dirty.x == hud_rect.x && dirty.y == hud_rect.y &&
                         dirty.w == hud_rect.w && dirty.h == hud_rect.h)) {
                diff_rects[0] = dirty;
                diff_rects[1] = hud_rect;
                multi_numrects = 2;
                if (hud_moved && hud_prev_rect.w > 0 && hud_prev_rect.h > 0) {
                    diff_rects[2] = hud_prev_rect;
                    multi_numrects = 3;
                }
                multi_rects = diff_rects;
                KITTY_UnionRects(surface->w, surface->h, diff_rects, multi_numrects, &dirty);
                single_prepacked = false;
            } else if (hud_moved && hud_prev_rect.w > 0 && hud_prev_rect.h > 0) {
                diff_rects[0] = hud_rect;
                diff_rects[1] = hud_prev_rect;
                multi_rects = diff_rects;
                multi_numrects = 2;
                KITTY_UnionRects(surface->w, surface->h, diff_rects, 2, &dirty);
                single_prepacked = false;
            }
            convert_px = (size_t)dirty.w * (size_t)dirty.h;
        }

        /* Sparse direct a=f. Prefer per-rect edits when the app passed multiple
         * dirty rects (alpha_blit discs) — a single union of far-apart rects is
         * huge and either flashes (full a=T) or risks base64 (giant direct a=f).
         * SHM a=f blanked on Kitty.app; keep a=f on t=d only. */
        {
            const float cov = KITTY_CoverageRatio(surface->w, surface->h, &dirty);
            float max_cov;
            size_t max_af_px;
            bool dirty_bw_on;
            if (vdata->cfg_cached) {
                max_cov = vdata->cfg_af_max_coverage;
                max_af_px = vdata->cfg_af_max_pixels;
                dirty_bw_on = vdata->cfg_dirty_bw;
            } else {
                const char *cov_env = SDL_getenv("SDL_KITTY_AF_MAX_COVERAGE");
                max_cov = (vdata->term_profile && vdata->term_profile->af_max_coverage > 0.0f)
                              ? vdata->term_profile->af_max_coverage
                              : 0.40f;
                if (cov_env && cov_env[0]) {
                    max_cov = (float)SDL_atof(cov_env);
                }
                max_af_px = (vdata->term_profile && vdata->term_profile->af_max_pixels > 0)
                                ? vdata->term_profile->af_max_pixels
                                : ((size_t)160 * 1024);
                dirty_bw_on = KITTY_SelectDirtyBW(SDL_getenv("SDL_KITTY_DIRTY_BW"), vdata->frame_edit_ok);
            }
            /* Kitty SHM sessions: skip direct a=f unless the profile allows it
             * (direct_af_when_shm). Rex keeps direct a=f; Kitty uses full SHM a=T. */
            const bool shm_session =
                (vdata->transmit_mode == KITTY_TRANSMIT_SHM && !vdata->shm_failed);
            const bool allow_direct_af =
                !shm_session ||
                (vdata->term_profile && vdata->term_profile->direct_af_when_shm);
            const bool want_af =
                convert_mode == KITTY_CONVERT_DIRTY &&
                allow_direct_af &&
                dirty_bw_on &&
                wdata->placed &&
                wdata->live_image_id != 0;

            vdata->active_edit_frame = wdata->active_frame ? wdata->active_frame : 1u;

#ifdef SDL_KITTY_HAVE_LIBKITTYOPS
            if (want_af && scroll_compose_hit && scroll_numrects > 0) {
                const Uint32 src_f = wdata->active_frame ? wdata->active_frame : 1u;
                const Uint32 dst_f = scroll_inplace_hit ? src_f : ((src_f == 1u) ? 2u : 1u);
                const SDL_Rect fb_box = { 0, 0, surface->w, surface->h };
                const SDL_Rect shift_box = scroll_roi_active ? scroll_roi_rect : fb_box;
                const int copy_w = shift_box.w - (scroll_dx >= 0 ? scroll_dx : -scroll_dx);
                const int copy_h = shift_box.h - (scroll_dy >= 0 ? scroll_dy : -scroll_dy);
                const int src_x = shift_box.x + (scroll_dx < 0 ? -scroll_dx : 0);
                const int src_y = shift_box.y + (scroll_dy < 0 ? -scroll_dy : 0);
                const int dst_x = shift_box.x + (scroll_dx > 0 ? scroll_dx : 0);
                const int dst_y = shift_box.y + (scroll_dy > 0 ? scroll_dy : 0);
                SDL_Rect patch_buf[16];
                int patch_n = scroll_numrects;
                char cmd[192];
                size_t clen;
                bool sc_ok = true;
                size_t sc_upload = 0;

                /* Include fixed HUD/overlay + their shifted ghosts (when overlapping shift_box). */
                if (hud_active && hud_rect.w > 0 && hud_rect.h > 0 && patch_n + 2 <= 16) {
                    const bool overlaps_shift = !scroll_roi_active || SDL_HasRectIntersection(&hud_rect, &shift_box);
                    if (overlaps_shift) {
                        SDL_Rect ghost = { hud_rect.x + scroll_dx, hud_rect.y + scroll_dy, hud_rect.w, hud_rect.h };
                        SDL_Rect gclip;
                        if (SDL_GetRectIntersection(&ghost, &shift_box, &gclip) && gclip.w > 0 && gclip.h > 0) {
                            scroll_rects[patch_n++] = gclip;
                        }
                        scroll_rects[patch_n++] = hud_rect;
                    } else if (hud_needs_redraw) {
                        scroll_rects[patch_n++] = hud_rect;
                    }
                }
                if (ov_active && ov_rect.w > 0 && ov_rect.h > 0 && patch_n + 2 <= 16) {
                    const bool overlaps_shift = !scroll_roi_active || SDL_HasRectIntersection(&ov_rect, &shift_box);
                    if (overlaps_shift) {
                        SDL_Rect ghost = { ov_rect.x + scroll_dx, ov_rect.y + scroll_dy, ov_rect.w, ov_rect.h };
                        SDL_Rect gclip;
                        if (SDL_GetRectIntersection(&ghost, &shift_box, &gclip) && gclip.w > 0 && gclip.h > 0) {
                            scroll_rects[patch_n++] = gclip;
                        }
                        scroll_rects[patch_n++] = ov_rect;
                    } else if (ov_needs_redraw) {
                        scroll_rects[patch_n++] = ov_rect;
                    }
                }
                {
                    const int cn = KITTY_CoalesceRects(surface->w, surface->h, scroll_rects, patch_n,
                                                       2, patch_buf, 16);
                    if (cn > 0) {
                        patch_n = cn;
                    } else {
                        SDL_memcpy(patch_buf, scroll_rects, (size_t)patch_n * sizeof(SDL_Rect));
                    }
                }

                KITTY_BeginAsyncBatch(vdata);
                if (scroll_inplace_hit) {
                    /* Single-frame in-place disjoint-strip a=c via libkittyops (0 extra terminal RAM,
                     * zero per-frame heap churn via persistent grow-only scroll_apc_scratch). */
                    const kops_rect sbox = { shift_box.x, shift_box.y, shift_box.w, shift_box.h };
                    const int32_t ns = kops_inplace_scroll_strip_count(&sbox, scroll_dx, scroll_dy);
                    const size_t need = (ns > 0) ? ((size_t)ns * 96u + 64u) : 0u;
                    if (need > 0 && wdata->scroll_apc_scratch_cap < need) {
                        char *nb = (char *)SDL_realloc(wdata->scroll_apc_scratch, need);
                        if (nb) {
                            wdata->scroll_apc_scratch = nb;
                            wdata->scroll_apc_scratch_cap = need;
                        }
                    }
                    if (need == 0 || wdata->scroll_apc_scratch_cap < need || !wdata->scroll_apc_scratch) {
                        sc_ok = false;
                    } else {
                        const size_t slen = kops_emit_inplace_scroll_apcs(
                            wdata->scroll_apc_scratch, wdata->scroll_apc_scratch_cap,
                            wdata->live_image_id, src_f, &sbox, scroll_dx, scroll_dy);
                        if (slen == 0 || !KITTY_AppendRawAsyncApc(vdata, wdata->scroll_apc_scratch, slen)) {
                            sc_ok = false;
                        }
                    }
                } else {
                    if (!wdata->frame2_created) {
                        const int fn = SDL_snprintf(cmd, sizeof(cmd),
                                                    "\033_Ga=f,i=%u,f=24,s=1,v=1,t=d,q=2;AAAA\033\\",
                                                    (unsigned)wdata->live_image_id);
                        if (fn <= 0 || !KITTY_AppendRawAsyncApc(vdata, cmd, (size_t)fn)) {
                            sc_ok = false;
                        } else {
                            wdata->frame2_created = true;
                        }
                    }
                    if (sc_ok && scroll_roi_active) {
                        /* Copy stationary chrome outside shift_box unshifted (0 pixel upload). */
                        clen = kops_format_compose_apc(cmd, sizeof(cmd), wdata->live_image_id,
                                                       src_f, dst_f, 0, 0, 0, 0,
                                                       surface->w, surface->h);
                        if (clen == 0 || !KITTY_AppendRawAsyncApc(vdata, cmd, clen)) {
                            sc_ok = false;
                        }
                    }
                    if (sc_ok) {
                        clen = kops_format_compose_apc(cmd, sizeof(cmd), wdata->live_image_id,
                                                       src_f, dst_f, src_x, src_y, dst_x, dst_y,
                                                       copy_w, copy_h);
                        if (clen == 0 || !KITTY_AppendRawAsyncApc(vdata, cmd, clen)) {
                            sc_ok = false;
                        }
                    }
                }
                if (sc_ok) {
                    vdata->active_edit_frame = dst_f;
                    if (patch_n >= 3 && patch_n <= 16 &&
                        KITTY_TransmitMultiRectEdit(vdata, wdata->live_image_id, wdata->rgb_scratch,
                                                    surface->w, surface->h, patch_buf, patch_n,
                                                    kitty_f, &sc_upload)) {
                        /* batched into active async stage */
                    } else {
                        int pi;
                        for (pi = 0; sc_ok && pi < patch_n; ++pi) {
                            SDL_Rect cl;
                            size_t rpx, plen = 0;
                            if (!SDL_GetRectIntersection(&patch_buf[pi], &fb_box, &cl) || cl.w <= 0 || cl.h <= 0) {
                                continue;
                            }
                            rpx = (size_t)cl.w * (size_t)cl.h;
                            if (KITTY_TransmitRGBRectEditFromScratch(vdata, wdata->live_image_id,
                                                                     wdata->rgb_scratch, surface->w, surface->h,
                                                                     &cl, kitty_f)) {
                                sc_upload += rpx;
                                continue;
                            }
                            SDL_ClearError();
                            packed = KITTY_EnsurePackScratch(wdata, rpx * (size_t)bpp);
                            if (!packed ||
                                !(use_rgba
                                      ? KITTY_PackRGBARect(wdata->rgb_scratch, surface->w, surface->h, &cl, packed, rpx * (size_t)bpp, &plen)
                                      : KITTY_PackRGBRect(wdata->rgb_scratch, surface->w, surface->h, &cl, packed, rpx * (size_t)bpp, &plen)) ||
                                !KITTY_TransmitRGBRectEdit(vdata, wdata->live_image_id, packed, cl.x, cl.y, cl.w, cl.h, kitty_f)) {
                                sc_ok = false;
                                break;
                            }
                            sc_upload += rpx;
                        }
                    }
                }
                if (sc_ok && !scroll_inplace_hit) {
                    clen = kops_format_animate_select_apc(cmd, sizeof(cmd), wdata->live_image_id, dst_f);
                    if (clen == 0 || !KITTY_AppendRawAsyncApc(vdata, cmd, clen)) {
                        sc_ok = false;
                    }
                }
                if (sc_ok && KITTY_CommitAsyncBatch(vdata)) {
                    ok = true;
                    wire_mode = KITTY_WIRE_DIRTY_BW;
                    upload_px = sc_upload;
                    wdata->rgb_valid = true;
                    wdata->active_frame = dst_f;
                    KITTY_ClearOverlays(vdata, wdata);
                } else {
                    KITTY_CancelAsyncBatch(vdata);
                    vdata->active_edit_frame = src_f;
                    scroll_compose_hit = false;
                }
            }
#endif

            if (!ok && want_af && multi_rects && multi_numrects > 1) {
                bool multi_ok = true;
                size_t multi_upload = 0;
                size_t multi_total_px = 0;
                int ri;
                SDL_Rect fb = { 0, 0, surface->w, surface->h };
                SDL_Rect coal_buf[32];
                const SDL_Rect *af_rects = multi_rects;
                int af_n = multi_numrects;
                const int gap = vdata->cfg_cached
                                    ? vdata->cfg_coalesce_gap
                                    : KITTY_SelectCoalesceGap(
                                          SDL_getenv("SDL_KITTY_COALESCE_GAP"),
                                          vdata->term_profile ? vdata->term_profile->coalesce_gap_px : 0);

                /* Exp 5: merge near/overlapping dirty rects before multi a=f,
                 * but reject merges that heavily bloat dead/clean pixels (e.g.
                 * a 4:3 game bbox overlapping a corner HUD card). */
                if (gap > 0) {
                    const int cn = KITTY_CoalesceRects(
                        surface->w, surface->h, multi_rects, multi_numrects, gap, coal_buf,
                        (int)(sizeof(coal_buf) / sizeof(coal_buf[0])));
                    if (cn > 0) {
                        size_t raw_px = 0, coal_px = 0;
                        int ci;
                        for (ci = 0; ci < multi_numrects; ++ci) {
                            SDL_Rect cl;
                            if (SDL_GetRectIntersection(&multi_rects[ci], &fb, &cl) && cl.w > 0 && cl.h > 0) {
                                raw_px += (size_t)cl.w * (size_t)cl.h;
                            }
                        }
                        for (ci = 0; ci < cn; ++ci) {
                            coal_px += (size_t)coal_buf[ci].w * (size_t)coal_buf[ci].h;
                        }
                        if (coal_px <= raw_px + 65536u) {
                            af_rects = coal_buf;
                            af_n = cn;
#ifdef SDL_KITTY_RUNTIME_DEBUG
                            if (KITTY_DebugEnabled() && cn != multi_numrects) {
                                KITTY_DebugLog("kitty: coalesce %d -> %d rects (gap=%d)",
                                               multi_numrects, cn, gap);
                            }
#endif
                        }
                    }
                }

                /* Gate on actual total dirty pixels and actual multi-rect pixel
                 * coverage (not the bloated bounding-box union of far corners). */
                for (ri = 0; ri < af_n; ++ri) {
                    SDL_Rect clipped;
                    if (!SDL_GetRectIntersection(&af_rects[ri], &fb, &clipped) ||
                        clipped.w <= 0 || clipped.h <= 0) {
                        continue;
                    }
                    multi_total_px += (size_t)clipped.w * (size_t)clipped.h;
                }
                {
                    const float fb_area = (float)surface->w * (float)surface->h;
                    const float multi_cov = fb_area > 0.0f ? ((float)multi_total_px / fb_area) : 1.0f;
                    if (multi_cov >= max_cov || multi_total_px > max_af_px || multi_total_px == 0) {
                        multi_ok = false;
                    }
                }

                if (multi_ok) {
                    size_t par_upload = 0;
                    if (af_n >= 2 && af_n <= 16 &&
                        KITTY_TransmitMultiRectEdit(vdata, wdata->live_image_id, wdata->rgb_scratch,
                                                    surface->w, surface->h, af_rects, af_n,
                                                    kitty_f, &par_upload)) {
                        ok = true;
                        wire_mode = KITTY_WIRE_DIRTY_BW;
                        upload_px = par_upload;
                        wdata->rgb_valid = true;
                        KITTY_ClearOverlays(vdata, wdata);
                    }
                }

                if (!ok && multi_ok) {
                    KITTY_BeginAsyncBatch(vdata);

                    for (ri = 0; multi_ok && ri < af_n; ++ri) {
                        SDL_Rect clipped;
                        size_t rpx;
                        size_t packed_len = 0;
                        bool pack_ok = false;

                        if (!SDL_GetRectIntersection(&af_rects[ri], &fb, &clipped) ||
                            clipped.w <= 0 || clipped.h <= 0) {
                            continue;
                        }
                        rpx = (size_t)clipped.w * (size_t)clipped.h;
                        if (rpx > max_af_px) {
                            multi_ok = false;
                            break;
                        }
                        if (KITTY_TransmitRGBRectEditFromScratch(vdata, wdata->live_image_id,
                                                                 wdata->rgb_scratch, surface->w, surface->h,
                                                                 &clipped, kitty_f)) {
                            multi_upload += rpx;
                            continue;
                        }
                        SDL_ClearError();
                        packed = KITTY_EnsurePackScratch(wdata, rpx * (size_t)bpp);
                        if (!packed) {
                            multi_ok = false;
                            break;
                        }
                        pack_ok = use_rgba
                                      ? KITTY_PackRGBARect(wdata->rgb_scratch, surface->w, surface->h,
                                                           &clipped, packed, rpx * (size_t)bpp, &packed_len)
                                      : KITTY_PackRGBRect(wdata->rgb_scratch, surface->w, surface->h,
                                                          &clipped, packed, rpx * (size_t)bpp, &packed_len);
                        if (!pack_ok ||
                            !KITTY_TransmitRGBRectEdit(vdata, wdata->live_image_id, packed,
                                                       clipped.x, clipped.y, clipped.w, clipped.h,
                                                       kitty_f)) {
                            multi_ok = false;
                            SDL_ClearError();
                        } else {
                            multi_upload += rpx;
                        }
                        packed = NULL;
                    }

                    if (multi_ok && multi_upload > 0 && multi_upload <= max_af_px) {
                        if (KITTY_CommitAsyncBatch(vdata)) {
                            ok = true;
                            wire_mode = KITTY_WIRE_DIRTY_BW;
                            upload_px = multi_upload;
                            wdata->rgb_valid = true;
                            KITTY_ClearOverlays(vdata, wdata);
                        } else {
                            SDL_ClearError();
                        }
                    } else {
                        KITTY_CancelAsyncBatch(vdata);
                    }
                }
            }

            if (!ok && want_af) {
                const bool af_small = (cov < max_cov) && (convert_px <= max_af_px);
                if (af_small) {
                    if (!single_prepacked &&
                        KITTY_TransmitRGBRectEditFromScratch(vdata, wdata->live_image_id,
                                                             wdata->rgb_scratch, surface->w, surface->h,
                                                             &dirty, kitty_f)) {
                        ok = true;
                        wire_mode = KITTY_WIRE_DIRTY_BW;
                        upload_px = convert_px;
                        wdata->rgb_valid = true;
                        KITTY_ClearOverlays(vdata, wdata);
                    } else {
                        size_t packed_len = 0;
                        const size_t pack_cap = convert_px * (size_t)bpp;
                        bool pack_ok = false;
                        SDL_ClearError();
                        if (single_prepacked && wdata->pack_scratch && wdata->pack_scratch_cap >= pack_cap) {
                            packed = wdata->pack_scratch;
                            pack_ok = true;
                        } else {
                            packed = KITTY_EnsurePackScratch(wdata, pack_cap);
                            if (packed) {
                                pack_ok = use_rgba
                                              ? KITTY_PackRGBARect(wdata->rgb_scratch, surface->w, surface->h,
                                                                   &dirty, packed, pack_cap, &packed_len)
                                              : KITTY_PackRGBRect(wdata->rgb_scratch, surface->w, surface->h,
                                                                  &dirty, packed, pack_cap, &packed_len);
                            }
                        }
                        if (pack_ok &&
                            KITTY_TransmitRGBRectEdit(vdata, wdata->live_image_id, packed,
                                                      dirty.x, dirty.y, dirty.w, dirty.h, kitty_f)) {
                            ok = true;
                            wire_mode = KITTY_WIRE_DIRTY_BW;
                            upload_px = convert_px;
                            wdata->rgb_valid = true;
                            /* a=f patched the base; drop any leftover overlays. */
                            KITTY_ClearOverlays(vdata, wdata);
                        } else {
                            SDL_ClearError();
                        }
                        packed = NULL;
                    }
                }
            }

            /*
             * Exp 3: single union a=T overlay (safer than multi dirty_at).
             * DECSC/DECRC in TransmitRGBRectPlace; skip if cell box hits edge.
             */
            if (!ok) {
                const bool union_on = vdata->cfg_cached
                                          ? vdata->cfg_dirty_union_at
                                          : KITTY_SelectDirtyUnionAT(SDL_getenv("SDL_KITTY_DIRTY_UNION_AT"),
                                                                     vdata->term_profile &&
                                                                         vdata->term_profile->dirty_union_at);
                const bool want_union =
                    convert_mode == KITTY_CONVERT_DIRTY &&
                    union_on &&
                    wdata->placed &&
                    wdata->live_image_id != 0 &&
                    cov < max_cov &&
                    convert_px <= max_af_px &&
                    dirty.w > 0 && dirty.h > 0;
                if (want_union) {
                    int col0 = 0, row0 = 0, place_c = 0, place_r = 0;
                    int cell_X = 0, cell_Y = 0;
                    bool mapped = false;
                    bool edge = true;

                    if (vdata->place_cells) {
                        int grid_c = 0, grid_r = 0;
                        int origin_c = 0, origin_r = 0;
                        KITTY_GetPlaceCells(vdata, &grid_c, &grid_r);
                        if (vdata->vp_cols > 0 && vdata->vp_rows > 0 &&
                            vdata->vp_col > 0 && vdata->vp_row > 0) {
                            origin_c = vdata->vp_col - 1;
                            origin_r = vdata->vp_row - 1;
                        }
                        if (grid_c > 0 && grid_r > 0) {
                            mapped = KITTY_FbRectToPlaceCells(surface->w, surface->h, &dirty,
                                                             grid_c, grid_r,
                                                             &col0, &row0, &place_c, &place_r);
                            edge = KITTY_PlaceCellsTouchesEdge(col0, row0, place_c, place_r,
                                                              grid_c, grid_r);
                            col0 += origin_c;
                            row0 += origin_r;
                        }
                    } else if (vdata->cell_w > 0 && vdata->cell_h > 0) {
                        mapped = KITTY_FbPixelToCellCursor(dirty.x, dirty.y,
                                                          vdata->cell_w, vdata->cell_h,
                                                          &col0, &row0, &cell_X, &cell_Y);
                        place_c = 0;
                        place_r = 0;
                        /* 1:1: treat last cell row/col as edge. */
                        edge = (col0 <= 0 || row0 <= 0 ||
                                (vdata->cols > 0 && col0 >= vdata->cols - 1) ||
                                (vdata->rows > 0 && row0 >= vdata->rows - 1));
                    }

                    if (mapped && !edge) {
                        size_t packed_len = 0;
                        const size_t pack_cap = convert_px * (size_t)bpp;
                        bool pack_ok = false;
                        packed = KITTY_EnsurePackScratch(wdata, pack_cap);
                        if (packed) {
                            pack_ok = use_rgba
                                          ? KITTY_PackRGBARect(wdata->rgb_scratch, surface->w,
                                                               surface->h, &dirty, packed,
                                                               pack_cap, &packed_len)
                                          : KITTY_PackRGBRect(wdata->rgb_scratch, surface->w,
                                                              surface->h, &dirty, packed,
                                                              pack_cap, &packed_len);
                        }
                        KITTY_ClearOverlays(vdata, wdata);
                        /* place_cells: stretch with c/r so overlay matches base scale.
                         * Edge skip + DECSC/DECRC mitigate WezTerm assign_image hang;
                         * natural size (0,0) was small/jumpy and left trails. */
                        if (pack_ok &&
                            KITTY_TransmitRGBRectPlace(vdata, wdata->overlay_ids[0], packed,
                                                       dirty.w, dirty.h,
                                                       col0 + 1, row0 + 1,
                                                       place_c, place_r,
                                                       cell_X, cell_Y, 10, kitty_f)) {
                            ok = true;
                            wire_mode = KITTY_WIRE_DIRTY_AT;
                            upload_px = convert_px;
                            wdata->overlay_count = 1;
                            wdata->rgb_valid = true;
                        } else {
                            SDL_ClearError();
                            wdata->overlay_count = 0;
                        }
                        packed = NULL;
                    }
                }
            }

            /* Multi a=T overlays (dirty_at_overlays) — default off after WezTerm hang. */
            if (!ok) {
                const bool at_on = vdata->cfg_cached
                                       ? vdata->cfg_dirty_at
                                       : KITTY_SelectDirtyAT(SDL_getenv("SDL_KITTY_DIRTY_AT"),
                                                             vdata->term_profile &&
                                                                 vdata->term_profile->dirty_at_overlays);
                const bool want_at =
                    convert_mode == KITTY_CONVERT_DIRTY &&
                    at_on &&
                    wdata->placed &&
                    wdata->live_image_id != 0 &&
                    cov < max_cov &&
                    convert_px <= max_af_px;
                if (want_at) {
                    const SDL_Rect *at_rects = rects;
                    int at_n = numrects;
                    SDL_Rect one = dirty;
                    int placed_n = 0;
                    size_t at_upload = 0;
                    bool at_ok = true;
                    int ri;

                    if (!at_rects || at_n <= 0) {
                        at_rects = &one;
                        at_n = 1;
                    }
                    if (at_n > KITTY_OVERLAY_MAX) {
                        at_ok = false;
                    }

                    /* Drop previous overlays before placing this frame's set. */
                    KITTY_ClearOverlays(vdata, wdata);

                    for (ri = 0; at_ok && ri < at_n; ++ri) {
                        SDL_Rect clipped;
                        SDL_Rect fb = { 0, 0, surface->w, surface->h };
                        size_t rpx;
                        size_t packed_len = 0;
                        bool pack_ok = false;
                        int col0 = 0, row0 = 0, place_c = 0, place_r = 0;
                        int cell_X = 0, cell_Y = 0;
                        Uint32 oid;

                        if (!SDL_GetRectIntersection(&at_rects[ri], &fb, &clipped) ||
                            clipped.w <= 0 || clipped.h <= 0) {
                            continue;
                        }
                        rpx = (size_t)clipped.w * (size_t)clipped.h;
                        if (rpx == 0 || at_upload + rpx > max_af_px) {
                            at_ok = false;
                            break;
                        }

                        if (vdata->place_cells) {
                            int grid_c = 0, grid_r = 0;
                            int origin_c = 0, origin_r = 0;
                            KITTY_GetPlaceCells(vdata, &grid_c, &grid_r);
                            if (vdata->vp_cols > 0 && vdata->vp_rows > 0 &&
                                vdata->vp_col > 0 && vdata->vp_row > 0) {
                                origin_c = vdata->vp_col - 1;
                                origin_r = vdata->vp_row - 1;
                            }
                            if (grid_c <= 0 || grid_r <= 0 ||
                                !KITTY_FbRectToPlaceCells(surface->w, surface->h, &clipped,
                                                         grid_c, grid_r,
                                                         &col0, &row0, &place_c, &place_r)) {
                                at_ok = false;
                                break;
                            }
                            col0 += origin_c;
                            row0 += origin_r;
                        } else if (vdata->cell_w > 0 && vdata->cell_h > 0) {
                            if (!KITTY_FbPixelToCellCursor(clipped.x, clipped.y,
                                                          vdata->cell_w, vdata->cell_h,
                                                          &col0, &row0, &cell_X, &cell_Y)) {
                                at_ok = false;
                                break;
                            }
                            place_c = 0;
                            place_r = 0;
                        } else {
                            at_ok = false;
                            break;
                        }

                        packed = KITTY_EnsurePackScratch(wdata, rpx * (size_t)bpp);
                        if (!packed) {
                            at_ok = false;
                            break;
                        }
                        pack_ok = use_rgba
                                      ? KITTY_PackRGBARect(wdata->rgb_scratch, surface->w, surface->h,
                                                           &clipped, packed, rpx * (size_t)bpp, &packed_len)
                                      : KITTY_PackRGBRect(wdata->rgb_scratch, surface->w, surface->h,
                                                          &clipped, packed, rpx * (size_t)bpp, &packed_len);
                        oid = wdata->overlay_ids[placed_n];
                        if (!pack_ok ||
                            !KITTY_TransmitRGBRectPlace(vdata, oid, packed,
                                                       clipped.w, clipped.h,
                                                       col0 + 1, row0 + 1,
                                                       place_c, place_r,
                                                       cell_X, cell_Y, 10, kitty_f)) {
                            at_ok = false;
                            SDL_ClearError();
                        } else {
                            at_upload += rpx;
                            placed_n++;
                        }
                        packed = NULL;
                    }

                    if (at_ok && placed_n > 0) {
                        ok = true;
                        wire_mode = KITTY_WIRE_DIRTY_AT;
                        upload_px = at_upload;
                        wdata->overlay_count = placed_n;
                        wdata->rgb_valid = true;
                    } else if (placed_n > 0) {
                        /* Partial failure — clear what we placed and fall through. */
                        wdata->overlay_count = placed_n;
                        KITTY_ClearOverlays(vdata, wdata);
                    }
                }
            }
        }

        if (!ok) {
            const bool pingpong = vdata->cfg_cached
                                      ? vdata->cfg_pingpong
                                      : KITTY_SelectPingPong(
                                            SDL_getenv("SDL_KITTY_PINGPONG"),
                                            vdata->term_profile && vdata->term_profile->pingpong);
            Uint32 prev = 0;

            /* Full a=T transmits the entire rgb_scratch: ensure active toast/HUD
             * are composited now if skipped earlier for non-overlapping dirty rects. */
            if (vdata->bench && ((ov_active && !ov_applied) || (hud_active && !hud_applied))) {
                stage_t0 = SDL_GetTicksNS();
            }
            if (ov_active && !ov_applied && wdata->rgb_scratch) {
                ov_applied = KITTY_OverlayApply((KITTY_ToastOverlay *)vdata->overlay,
                                                wdata->rgb_scratch, surface->w, surface->h,
                                                bpp, ov_alpha);
            }
            if (hud_active && !hud_applied && wdata->rgb_scratch) {
                hud_applied = KITTY_HudApply((KITTY_PerfHud *)vdata->hud,
                                             wdata->rgb_scratch, surface->w, surface->h, bpp);
            }
            if (vdata->bench && stage_t0) {
                hud_ns += SDL_GetTicksNS() - stage_t0;
                stage_t0 = 0;
            }

            /* Full replace must not leave stale overlays on top of the new base. */
            KITTY_ClearOverlays(vdata, wdata);

            /* Parallel multi-band libdeflate a=f full-frame update on hosts with
             * compressed a=f (Rex/Kitty/Ghostty 1.4+): 2.0-3.4x faster than parallel
             * Apple zlib a=T, zero-copy contiguous bands, per-band adaptive bypass,
             * and edits live_image_id in-place (no a=T replace flicker even when
             * pingpong=true for a=T, while halving terminal GPU storage!). */
            {
                static int bop_cached = -1;
                if (bop_cached < 0) {
                    const char *env = SDL_getenv("SDL_KITTY_BAND_OVER_PINGPONG");
                    bop_cached = (env && env[0] == '0') ? 0 : 1;
                }
                if ((!pingpong || bop_cached != 0) && wdata->placed && wdata->live_image_id != 0 &&
                    vdata->cfg_cached && vdata->cfg_multi_band_full &&
                    vdata->cfg_dirty_bw && vdata->cfg_af_zlib &&
                    vdata->transmit_mode == KITTY_TRANSMIT_DIRECT_ZLIB) {
                    int place_cols = 0, place_rows = 0;
                    KITTY_GetPlaceCells(vdata, &place_cols, &place_rows);
                    if (vdata->place_homed &&
                        vdata->placed_cols == place_cols &&
                        vdata->placed_rows == place_rows) {
                        vdata->active_edit_frame = wdata->active_frame ? wdata->active_frame : 1u;
                        if (KITTY_TransmitFullFrameBands(vdata, wdata->live_image_id,
                                                         wdata->rgb_scratch, surface->w, surface->h,
                                                         kitty_f)) {
                            ok = true;
                            wire_mode = KITTY_WIRE_DIRTY_BW;
                            upload_px = (size_t)surface->w * (size_t)surface->h;
                            wdata->rgb_valid = true;
                        }
                    }
                }
            }

            if (!ok) {
                bool pp_batch = false;
                if (pingpong) {
                    wdata->image_index ^= 1;
                    image_id = wdata->image_ids[wdata->image_index];
                    prev = wdata->image_ids[wdata->image_index ^ 1];
                } else {
                    /* Same (i,p=1) replace: re-a=T the live id; no per-frame delete. */
                    image_id = wdata->live_image_id ? wdata->live_image_id : wdata->image_ids[0];
                }

                if (pingpong && wdata->placed && prev != 0 && prev != image_id &&
                    vdata->transmit_mode != KITTY_TRANSMIT_SHM) {
                    const char *mc_env = SDL_getenv("SDL_KITTY_ASYNC_MULTICHUNK");
                    if (!mc_env || mc_env[0] != '0') {
                        KITTY_BeginAsyncBatch(vdata);
                        pp_batch = true;
                    }
                }

                ok = KITTY_TransmitRGB(vdata, image_id, wdata->rgb_scratch, surface->w, surface->h, kitty_f);
                if (ok) {
                    if (pp_batch) {
                        char del_apc[48];
                        const int dn = SDL_snprintf(del_apc, sizeof(del_apc),
                                                    "\033_Ga=d,d=I,i=%u,q=2\033\\", (unsigned)prev);
                        if (dn > 0) {
                            KITTY_AppendRawAsyncApc(vdata, del_apc, (size_t)dn);
                        }
                        KITTY_CommitAsyncBatch(vdata);
                    } else if (pingpong && wdata->placed && prev != 0 && prev != image_id) {
                        KITTY_FlushAsyncWriter(vdata);
                        KITTY_DeleteImage(vdata->tty_fd, prev);
                    }
                    wdata->placed = true;
                    wdata->rgb_valid = true;
                    wdata->live_image_id = image_id;
                    wdata->active_frame = 1u;
                    wdata->frame2_created = false;
                    if (wire_mode != KITTY_WIRE_DIRTY_BW && wire_mode != KITTY_WIRE_DIRTY_AT) {
                        wire_mode = (convert_mode == KITTY_CONVERT_DIRTY) ? KITTY_WIRE_DIRTY_CPU : KITTY_WIRE_FULL;
                    }
                } else if (pp_batch) {
                    KITTY_CommitAsyncBatch(vdata);
                }
            }
        }

        /* Restore clean game pixels in rgb_scratch (LIFO: HUD then overlay). */
        if (vdata->bench && (hud_applied || ov_applied)) {
            stage_t0 = SDL_GetTicksNS();
        }
        if (hud_applied) {
            KITTY_HudRestore((KITTY_PerfHud *)vdata->hud,
                             wdata->rgb_scratch, surface->w, surface->h, bpp);
        }
        if (ov_applied) {
            KITTY_OverlayRestore((KITTY_ToastOverlay *)vdata->overlay,
                                 wdata->rgb_scratch, surface->w, surface->h, bpp);
        }
        if (vdata->bench && stage_t0) {
            hud_ns += SDL_GetTicksNS() - stage_t0;
            stage_t0 = 0;
        }
        if (ok && scroll_compose_ok && wdata->prev_rgb_scratch && wdata->rgb_scratch) {
            /* Only snapshot prev_rgb_scratch when the next large frame will actually probe
             * for scrolling (skip memcpy on 25/30 frames while backed off). */
            const bool need_snapshot =
                (wdata->scroll_miss_streak < 4) ||
                ((wdata->scroll_miss_streak % 30) == 29);
            if (need_snapshot) {
                const size_t stride = (size_t)surface->w * (size_t)bpp;
                if (prev_rgb_was_valid && convert_mode == KITTY_CONVERT_DIRTY &&
                    dirty.x >= 0 && dirty.y >= 0 && dirty.w > 0 && dirty.h > 0 &&
                    dirty.x + dirty.w <= surface->w && dirty.y + dirty.h <= surface->h) {
                    static int snap_band_cached = -1;
                    if (snap_band_cached < 0) {
                        const char *env = SDL_getenv("SDL_KITTY_SNAP_BAND");
                        snap_band_cached = (env && env[0] == '0') ? 0 : 1;
                    }
                    /* Contiguous vertical-band memcpy is ~2.5x faster than strided row
                     * memcpy when dirty spans >= half the framebuffer width, and exact
                     * because pixels outside dirty are already identical in prev_rgb_scratch. */
                    if ((dirty.x == 0 && dirty.w == surface->w) ||
                        (snap_band_cached != 0 && dirty.w * 2 >= surface->w)) {
                        const size_t off = (size_t)dirty.y * stride;
                        SDL_memcpy(wdata->prev_rgb_scratch + off, wdata->rgb_scratch + off,
                                   (size_t)dirty.h * stride);
                    } else {
                        const size_t row_bytes = (size_t)dirty.w * (size_t)bpp;
                        const size_t x_off = (size_t)dirty.x * (size_t)bpp;
                        int sy;
                        for (sy = dirty.y; sy < dirty.y + dirty.h; ++sy) {
                            const size_t off = (size_t)sy * stride + x_off;
                            SDL_memcpy(wdata->prev_rgb_scratch + off, wdata->rgb_scratch + off, row_bytes);
                        }
                    }
                } else {
                    SDL_memcpy(wdata->prev_rgb_scratch, wdata->rgb_scratch,
                               (size_t)surface->h * stride);
                }
                wdata->prev_rgb_valid = true;
            } else {
                wdata->prev_rgb_valid = false;
            }
        }
        if (ok && wire_mode != KITTY_WIRE_UPLOAD_SKIP) {
            if (vdata->hud) {
                KITTY_HudMarkDrawn((KITTY_PerfHud *)vdata->hud, hud_active);
            }
            if (vdata->overlay) {
                KITTY_OverlayMarkDrawn((KITTY_ToastOverlay *)vdata->overlay, ov_alpha);
            }
        }
        if (vdata->hud) {
            const Uint64 present_t1 = SDL_GetTicksNS();
            const double tx_ms = (vdata->last_ms_tx > 0.0)
                                     ? vdata->last_ms_tx
                                     : ((double)(present_t1 - present_t0) / 1000000.0);
            const float fb_area = (float)surface->w * (float)surface->h;
            float dirty_pct = (fb_area > 0.0f) ? ((float)upload_px * 100.0f / fb_area) : 100.0f;
            const char *tag = "DIRECT";
            if (dirty_pct > 100.0f) dirty_pct = 100.0f;
            if (wire_mode == KITTY_WIRE_DIRTY_BW) {
                tag = scroll_compose_hit ? (scroll_inplace_hit ? "A=C 1F" : "A=C +F")
                                         : (vdata->cfg_af_zlib ? "A=F +Z" : "A=F");
            } else if (wire_mode == KITTY_WIRE_DIRTY_AT) {
                tag = "A=T";
            } else if (wire_mode == KITTY_WIRE_UPLOAD_SKIP) {
                tag = "SKIP";
                dirty_pct = 0.0f;
            } else if (vdata->transmit_mode == KITTY_TRANSMIT_SHM && !vdata->shm_failed) {
                tag = "SHM";
            } else if (vdata->transmit_mode == KITTY_TRANSMIT_DIRECT_ZLIB) {
                tag = "ZLIB";
            }
            KITTY_HudRecordFrame((KITTY_PerfHud *)vdata->hud, present_t1, tx_ms,
                                 ok ? vdata->last_wire_bytes : 0u,
                                 dirty_pct, tag, vdata->cfg_async_drop,
                                 vdata->async_dropped_frames);
        }

        /* Record fingerprint after successful upload without re-hashing. */
        if (ok && wire_mode != KITTY_WIRE_UPLOAD_SKIP) {
            if (upload_skip_enabled && have_pre_hash) {
                wdata->last_upload_hash = pre_hash;
                wdata->last_upload_hash_valid = true;
            } else {
                wdata->last_upload_hash_valid = false;
            }
        }

    kitty_present_log:
        if (vdata->bench) {
            const Uint64 t1 = SDL_GetTicksNS();
            const float fb_area = (float)surface->w * (float)surface->h;
            float dpct = (fb_area > 0.0f) ? ((float)upload_px * 100.0f / fb_area) : 100.0f;
            Uint8 bmode = KITTY_BMODE_FULL_DIRECT;
            if (dpct > 100.0f) dpct = 100.0f;
            if (wire_mode == KITTY_WIRE_UPLOAD_SKIP) {
                bmode = KITTY_BMODE_UPLOAD_SKIP;
                dpct = 0.0f;
            } else if (wire_mode == KITTY_WIRE_DIRTY_BW) {
                bmode = (vdata->last_af_rects > 1) ? KITTY_BMODE_AF_MULTI : KITTY_BMODE_AF_SINGLE;
            } else if (wire_mode == KITTY_WIRE_DIRTY_AT) {
                bmode = KITTY_BMODE_DIRTY_AT;
            } else if (vdata->transmit_mode == KITTY_TRANSMIT_SHM && !vdata->shm_failed) {
                bmode = KITTY_BMODE_FULL_SHM;
            } else if (vdata->transmit_mode == KITTY_TRANSMIT_DIRECT_ZLIB) {
                bmode = KITTY_BMODE_FULL_ZLIB;
            }
            KITTY_BenchRecord(vdata, surface->w, surface->h, t1,
                              (double)(t1 - present_t0) / 1000.0,
                              (double)diff_conv_ns / 1000.0,
                              (double)hud_ns / 1000.0,
                              vdata->last_ms_compress * 1000.0,
                              vdata->last_ms_submit * 1000.0,
                              ok ? vdata->last_wire_bytes : 0u,
                              ok ? vdata->last_raw_bytes : 0u,
                              dpct, bmode, vdata->last_af_rects);
        }
    }

#ifdef SDL_KITTY_RUNTIME_DEBUG
    if (KITTY_DebugEnabled()) {
        static int frames;
        const float cov = KITTY_CoverageRatio(surface->w, surface->h, &dirty);
        /* Log startup, failures, full presents, high-coverage sparse, skips, or every 60th. */
        const bool log_it = frames < 8 || !ok || wire_mode == KITTY_WIRE_FULL ||
                            wire_mode == KITTY_WIRE_UPLOAD_SKIP ||
                            (wire_mode == KITTY_WIRE_DIRTY_BW && cov >= 0.5f) ||
                            (frames % 60) == 0;
        if (log_it) {
            const char *mode_str = "full";
            if (wire_mode == KITTY_WIRE_DIRTY_BW) {
                mode_str = "dirty_bw";
            } else if (wire_mode == KITTY_WIRE_DIRTY_AT) {
                mode_str = (vdata->term_profile && vdata->term_profile->dirty_union_at &&
                            !(vdata->term_profile->dirty_at_overlays))
                               ? "dirty_union"
                               : "dirty_at";
            } else if (wire_mode == KITTY_WIRE_DIRTY_CPU) {
                mode_str = "dirty_cpu";
            } else if (wire_mode == KITTY_WIRE_DIFF_SKIP) {
                mode_str = "diff_skip";
            } else if (wire_mode == KITTY_WIRE_UPLOAD_SKIP) {
                mode_str = "upload_skip";
            }
            KITTY_DebugLog(
                "kitty: present #%d %dx%d place=%d mode=%s rects=%d union=%dx%d coverage=%.2f "
                "convert_px=%zu upload_px=%zu wire=%zu raw=%zu ms_tx=%.2f ms_ack=%.2f "
                "live=%u pingpong=%d -> %s%s",
                frames, surface->w, surface->h,
                vdata->place_cells ? 1 : 0,
                mode_str,
                numrects, dirty.w, dirty.h, (double)cov,
                convert_px, upload_px,
                ok ? vdata->last_wire_bytes : (size_t)0,
                ok ? vdata->last_raw_bytes : (size_t)0,
                ok ? vdata->last_ms_tx : 0.0,
                ok ? vdata->last_ms_ack : -1.0,
                (unsigned)wdata->live_image_id,
                KITTY_SelectPingPong(SDL_getenv("SDL_KITTY_PINGPONG"),
                                     vdata->term_profile && vdata->term_profile->pingpong)
                    ? 1
                    : 0,
                ok ? "ok" : "FAIL ",
                ok ? "" : SDL_GetError());
            if (ok && (frames % 60) == 0 && vdata->wire_presents > 0) {
                const double avg_tx = vdata->total_ms_tx / (double)vdata->wire_presents;
                const double avg_ack =
                    vdata->ack_presents
                        ? (vdata->total_ms_ack / (double)vdata->ack_presents)
                        : -1.0;
                KITTY_DebugLog(
                    "kitty: perf_summary presents=%u wire_total=%llu avg_wire=%llu "
                    "avg_ms_tx=%.2f avg_ms_ack=%.2f ack_n=%u skips=%u",
                    (unsigned)vdata->wire_presents,
                    (unsigned long long)vdata->total_wire_bytes,
                    (unsigned long long)(vdata->total_wire_bytes / vdata->wire_presents),
                    avg_tx, avg_ack, (unsigned)vdata->ack_presents,
                    (unsigned)vdata->skip_presents);
            }
        }
        frames++;
    }
#else
    (void)upload_px;
#endif /* SDL_KITTY_RUNTIME_DEBUG */
    return ok;
}

/*
 * Tear down the window framebuffer: free RGB scratch/back buffers and clear
 * the KITTY_SURFACE property (releases the SDL_Surface). Does not delete
 * Kitty image ids on the tty (caller/quit path handles graphics teardown).
 */
void SDL_KITTY_DestroyWindowFramebuffer(SDL_VideoDevice *_this, SDL_Window *window)
{
    SDL_WindowData *wdata = window ? (SDL_WindowData *)window->internal : NULL;
    (void)_this;
    if (wdata) {
        wdata->fb_surface = NULL;
        KITTY_FreeRGBScratch(wdata);
    }
    SDL_ClearProperty(SDL_GetWindowProperties(window), KITTY_SURFACE);
}

#endif // SDL_VIDEO_DRIVER_KITTY
