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
#include "SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_KITTY

#ifndef SDL_kittyvideo_h_
#define SDL_kittyvideo_h_

/*
 * Shared types for the kitty SDL video driver: per-device tty/APC state
 * (SDL_VideoData) and per-window image/scratch buffers (SDL_WindowData).
 */

#include "../SDL_sysvideo.h"

#include <signal.h>

#define KITTYVID_DRIVER_NAME "kitty"

/* Carry incomplete CSI/APC across read() calls in KITTY_PumpEvents. */
#define KITTY_TTY_PENDING_MAX 4096

/*
 * How full-frame RGB is sent over the Kitty graphics protocol: POSIX SHM,
 * zlib-compressed direct APC, or raw direct APC.
 */
typedef enum KITTY_TransmitMode
{
    KITTY_TRANSMIT_SHM = 0,
    KITTY_TRANSMIT_DIRECT_ZLIB,
    KITTY_TRANSMIT_DIRECT
} KITTY_TransmitMode;

struct KITTY_TerminalProfile; /* SDL_kittyprofile.h */

#define KITTY_KEY_HOLD_MAX 64

typedef struct KITTY_KeyHold
{
    SDL_Scancode sc;
    Uint64 earliest_up_ms;
    bool want_up;
    bool down;
} KITTY_KeyHold;

/*
 * Driver-private state for one kitty SDL_VideoDevice: tty fds, terminal
 * profile, cell/pixel geometry, mouse mode, transmit path, and pending CSI.
 */
typedef struct SDL_VideoData
{
    /* Rex (and some hosts) deliver keyboard on stdin while APC/CSI go out
     * on stdout. Keep separate fds; tty_fd aliases tty_out for write helpers. */
    int tty_in;
    int tty_out;
    int tty_fd;
    const struct KITTY_TerminalProfile *term_profile;
    bool terminal_owned;
    bool keyboard_enabled;
    /* True when CSI ? u answered after CSI > 11 u (Kitty keyboard protocol
     * active). WezTerm stays false unless enable_kitty_keyboard=true. */
    bool kitty_keyboard_ok;
    bool mouse_enabled;
    bool mouse_sgr_pixels; /* true: DECSET 1016 (pixel coords); false: 1006 (cells) */
    bool place_cells;      /* true: Kitty c/r stretch to grid; scale mouse into FB */
    bool use_alt_screen;   /* false: TUI card mode — no smcup/clear (SDL_KITTY_ALTSCREEN=0) */
    /* When true (SDL_KITTY_LEAVE_IMAGES=1), skip a=d,d=A on DestroyWindow /
     * RestoreTerminal so the last place stays on the tty after quit. */
    bool leave_images;
    /* When true (SDL_KITTY_CARD_CHROME=1), draw ASCII box around VIEWPORT. */
    bool card_chrome;
    /* Optional cell viewport for card mode (docs/tui-card.md). 1-based origin;
     * vp_cols/vp_rows > 0 enables. Place uses this c×r; CUP to (vp_row,vp_col).
     * *_req are the env values; ClampViewport copies them then fits the grid so
     * a stub 80×24 ioctl cannot permanently shrink a taller card across WINCH. */
    /* SDL_KITTY_PLACE_ASPECT=1: with place_cells and no VIEWPORT, place the FB
     * in the largest centred cell box with its aspect (letterbox), refit on
     * every size change, instead of stretching it over the whole pane. */
    bool place_aspect;
    int vp_col_req;
    int vp_row_req;
    int vp_cols_req;
    int vp_rows_req;
    int vp_col;
    int vp_row;
    int vp_cols;
    int vp_rows;
    bool shm_failed;
    Uint32 shm_seq; /* unique POSIX SHM object names (avoid reuse races) */
    bool frame_edit_ok; /* a=f root-frame edit probe; gates dirty BW default */
    KITTY_TransmitMode transmit_mode;
    int cell_w;
    int cell_h;
    int cols;
    int rows;
    int pixel_w;
    int pixel_h;
    /* 1016 coordinate space (often cols*cell_w on Rex); 0 = treat as FB pixels. */
    int mouse_coord_w;
    int mouse_coord_h;
    int mouse_raw_x; /* last 1016/1006 report, 0-based */
    int mouse_raw_y;
    int placed_cols; /* last c/r sent with stretch place; 0 = none */
    int placed_rows;
    bool place_homed; /* CSI home already sent for current place; skip on replace */
    SDL_Window *focus_window;
    bool focus_announced; /* SetKeyboardFocus once from first PumpEvents (deferred from CreateWindow) */
    volatile sig_atomic_t got_winch;
    /* SDL_KITTY_RESIZE_SETTLE_MS: handle a resize only once no SIGWINCH has
     * arrived for this long, so dragging a divider refits once, not at every
     * step. 0 (default) handles each at the next pump. */
    Uint32 resize_settle_ms;
    bool winch_pending;
    Uint64 winch_at_ms;
    unsigned char tty_pending[KITTY_TTY_PENDING_MAX];
    size_t tty_pending_len;
    bool esc_pending;
    Uint64 esc_pending_ms;
    Uint64 ctrl_c_ms;
    /* Deferred key-up tracking for MAME-style poll-after-drain apps. */
    KITTY_KeyHold key_holds[KITTY_KEY_HOLD_MAX];
    int key_hold_n;
    /* Perf counters (SDL_KITTY_DEBUG present lines + kitty_perf_summary.py). */
    size_t last_wire_bytes; /* APC bytes written on last successful upload */
    size_t last_raw_bytes;  /* payload before b64 (zlib size or raw RGB) */
    double last_ms_tx;      /* client compress+encode+write wall time */
    double last_ms_ack;     /* host round-trip wait (-1 if not measured) */
    double last_ms_compress; /* per-present zlib/libdeflate wall time (bench) */
    double last_ms_submit;   /* per-present async submit/backpressure wait (bench) */
    int last_af_rects;       /* per-present a=f rect count (bench) */
    Uint64 total_wire_bytes;
    double total_ms_tx;
    double total_ms_ack;
    Uint32 wire_presents;
    Uint32 ack_presents; /* presents where ms_ack was measured */
    Uint32 skip_presents;
    void *bench; /* optional per-frame stage profiler (SDL_KITTY_BENCH_JSON) */
    /* Persistent grow-only transmit buffers + reusable z_stream (zero per-frame malloc). */
    Uint8 *tx_z_buf;
    size_t tx_z_cap;
    char *tx_b64_buf;
    size_t tx_b64_cap;
    void *tx_zstream; /* z_stream*, lazily initialized with deflateInit */
    void *tx_ld_comp; /* struct libdeflate_compressor*, if SDL_KITTY_HAVE_LIBDEFLATE */
    int tx_ld_level;
    void *tx_pz_ctx;  /* parallel zlib slice streams/buffers, lazily initialized */
    void *tx_mr_ctx;  /* parallel multi-rect a=f pack+zlib+b64 worker pool */
    void *tx_async;   /* depth-1 pipelined async PTY writer thread */
    void *tx_shm_pool; /* background pre-allocated POSIX SHM slot pool */
    Uint64 async_dropped_frames; /* full frames dropped under SSH/PTY backpressure */
    void *overlay;    /* KITTY_ToastOverlay* from SDL_KITTY_OVERLAY, if configured */
    void *hud;        /* KITTY_PerfHud* (F12 live perf HUD + REC badge) */
    void *capture;    /* KITTY_Capture* (F10 PNG screenshot + Shift+F10 video) */
    char *clipboard_text; /* local cache synced via OSC 52 */
    /* Cached hot-path present/transmit policy resolved once at VideoInit. */
    bool cfg_cached;
    bool cfg_async_drop; /* drop stale queued full frames when PTY writer is busy */
    bool cfg_dirty_enabled;
    bool cfg_fb_diff;
    int cfg_fb_diff_tile;
    float cfg_fb_diff_cover;
    bool cfg_upload_skip;
    float cfg_af_max_coverage;
    size_t cfg_af_max_pixels;
    bool cfg_dirty_bw;
    int cfg_coalesce_gap;
    bool cfg_dirty_union_at;
    bool cfg_dirty_at;
    bool cfg_pingpong;
    bool cfg_af_zlib;
    bool cfg_multi_band_full; /* parallel libdeflate a=f bands for full-frame updates */
    int cfg_zlib_level; /* 0 = auto (3 parallel full-frame, 1 serial/a=f); 1..9 override */
    bool cfg_perf_ack;
    bool cfg_scroll_compose;
    Uint32 active_edit_frame; /* 1-based target frame for a=f edits (1 or 2) */
    size_t cfg_max_direct_bytes;
    size_t cfg_apc_chunk_bytes;
} SDL_VideoData;

/* Stacked a=T dirty overlays (dirty_at_overlays experiment). Ids 100+. */
#define KITTY_OVERLAY_MAX 16
#define KITTY_OVERLAY_ID_BASE 100u

/*
 * Driver-private state for one SDL_Window: Kitty image ids, retained RGB
 * scratch/back buffers for dirty present, and optional overlay stack.
 */
typedef struct SDL_WindowData
{
    SDL_Window *sdl_window;
    Uint32 image_ids[2];
    int image_index;
    bool placed;
    /* Retained RGB24/RGBA32 scratch (updated in-place by fused convert+tile-diff). */
    Uint8 *rgb_scratch;
    Uint8 *prev_rgb_scratch; /* previous pristine frame for a=c scroll-compose */
    int rgb_w;
    int rgb_h;
    int scratch_bpp; /* 3 (f=24) or 4 (f=32) */
    bool rgb_valid;
    bool prev_rgb_valid;
    /* Image id of the last successful full place (Step 1b a=f target). */
    Uint32 live_image_id;
    Uint32 active_frame; /* 1 or 2 for a=c ping-pong scrolling */
    bool frame2_created;
    int scroll_miss_streak; /* adaptive backoff when content isn't integer-scrolling */
    /* Active dirty_at overlay image ids from the previous present. */
    Uint32 overlay_ids[KITTY_OVERLAY_MAX];
    int overlay_count;
    /* Exp 6: FNV of last successfully uploaded scratch (full buffer). */
    Uint64 last_upload_hash;
    bool last_upload_hash_valid;
    /* Persistent grow-only scratch for packed dirty-rect uploads. */
    Uint8 *pack_scratch;
    size_t pack_scratch_cap;
    /* Persistent grow-only scratch for batched 1F in-place a=c scroll APCs. */
    char *scroll_apc_scratch;
    size_t scroll_apc_scratch_cap;
    /* Cached window framebuffer surface (avoids per-frame property RWLock + hash). */
    SDL_Surface *fb_surface;
} SDL_WindowData;

#endif // SDL_kittyvideo_h_

#endif // SDL_VIDEO_DRIVER_KITTY
