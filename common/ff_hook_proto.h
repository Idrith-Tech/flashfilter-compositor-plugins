// SPDX-License-Identifier: MIT
/*
 * FlashFilter compositor hook: wire protocol.
 *
 * The compositor plugin (KWin effect / Hyprland plugin) is the *client*; the
 * flashfilter process (`--linux-mode hook`) is the *server*, listening on a
 * SOCK_SEQPACKET unix socket at $XDG_RUNTIME_DIR/FF_HOOK_SOCKET_NAME. One
 * datagram is one message; file descriptors ride along as SCM_RIGHTS.
 *
 * Every message starts with ff_msg_header. All structs are fixed-size, naturally
 * aligned and padded to 8 bytes so the flashfilter side (Rust) can mirror them
 * with #[repr(C)]. Both ends live on the same machine, so integers are
 * host-endian.
 *
 * Session:
 *   C->S HELLO   (render node + the pixel format the compositor will hand over)
 *   S->C CONFIG  (whether the filter is on, and the DRM modifiers it can import)
 *   C->S OUTPUT  (per output, on first frame or resize: two dmabufs, in + out)
 *   C->S FRAME   (the composited frame is in `in`; optional acquire fence fd)
 *   S->C DONE    (the filtered frame is in `out`, or PASSTHROUGH)
 *   S->C STATE   (filter toggled on/off at any time; sent again while on, it asks
 *                 for a repaint because the settings changed)
 *   C->S OUTPUT_REMOVE
 *
 * Buffers are shared once per output and reused every frame, so the per-frame
 * traffic is one small message (plus a fence fd) each way.
 *
 * Bump FF_HOOK_PROTOCOL_VERSION on any layout change; the server refuses a
 * HELLO whose version it does not speak.
 */
#ifndef FF_HOOK_PROTO_H
#define FF_HOOK_PROTO_H

#include <stdint.h>

#define FF_HOOK_PROTOCOL_VERSION 1u
#define FF_HOOK_SOCKET_NAME "flashfilter-hook-0"
#define FF_HOOK_MAX_MODIFIERS 64u
#define FF_HOOK_NAME_LEN 32u

enum ff_msg_type {
    FF_MSG_HELLO = 1,
    FF_MSG_CONFIG = 2,
    FF_MSG_OUTPUT = 3,
    FF_MSG_OUTPUT_REMOVE = 4,
    FF_MSG_FRAME = 5,
    FF_MSG_DONE = 6,
    FF_MSG_STATE = 7,
    FF_MSG_OUTPUT_FAILED = 8,
};

/* FRAME.flags */
#define FF_FRAME_HAS_ACQUIRE_FENCE 1u /* fd[0] is a sync_file; signals when `in` is written */

/* DONE.status */
#define FF_DONE_FILTERED 0u    /* `out` holds the filtered frame: present it */
#define FF_DONE_PASSTHROUGH 1u /* filter produced nothing (e.g. unlicensed): present the original */

/* DONE.flags */
#define FF_DONE_HAS_RELEASE_FENCE 1u /* fd[0] is a sync_file; signals when `out` is written */
#define FF_DONE_REPAINT 2u           /* render another frame even without new damage */

/* CONFIG.flags and STATE.flags. These were padding before, always sent as 0,
 * so each bit is chosen so that 0 means the old behaviour or the default. */
#define FF_STATE_LEAVE_CAPTURES 1u /* leave screen recordings/screenshots unfiltered */
#define FF_CONFIG_WANTS_FAILURES 2u /* CONFIG only: the server understands OUTPUT_FAILED */

struct ff_msg_header {
    uint32_t type; /* enum ff_msg_type */
    uint32_t size; /* sizeof the whole message, header included */
};

struct ff_msg_hello {
    struct ff_msg_header hdr;
    uint32_t version;      /* FF_HOOK_PROTOCOL_VERSION */
    uint32_t render_major; /* the compositor's render node, so the server opens */
    uint32_t render_minor; /* its Vulkan device on the same GPU */
    uint32_t fourcc;       /* DRM_FORMAT_* of both buffers */
    char compositor[FF_HOOK_NAME_LEN]; /* "kwin" / "hyprland", NUL-terminated */
};

struct ff_msg_config {
    struct ff_msg_header hdr;
    uint32_t version;
    uint32_t active; /* filter enabled: intercept frames */
    uint32_t n_modifiers;
    uint32_t flags; /* FF_STATE_* */
    uint64_t modifiers[FF_HOOK_MAX_MODIFIERS]; /* importable for HELLO.fourcc */
};

/* fds: [in, out], both single-plane dmabufs. */
struct ff_msg_output {
    struct ff_msg_header hdr;
    uint64_t output_id; /* stable per connector (FNV-1a of `name`) */
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz; /* 0 if unknown */
    uint32_t fourcc;
    uint64_t modifier;
    uint32_t in_offset;
    uint32_t in_stride;
    uint32_t out_offset;
    uint32_t out_stride;
    char name[FF_HOOK_NAME_LEN]; /* connector name, e.g. "DP-1" */
};

struct ff_msg_output_remove {
    struct ff_msg_header hdr;
    uint64_t output_id;
};

/* This output can't be filtered, and is shown as it is. An OUTPUT for it takes that back. */
struct ff_msg_output_failed {
    struct ff_msg_header hdr;
    uint64_t output_id;
    char name[FF_HOOK_NAME_LEN];
};

struct ff_msg_frame {
    struct ff_msg_header hdr;
    uint64_t output_id;
    uint64_t seq;
    uint64_t time_ns; /* CLOCK_MONOTONIC: when this frame is expected on screen */
    uint32_t flags;   /* FF_FRAME_* */
    uint32_t _pad;
};

struct ff_msg_done {
    struct ff_msg_header hdr;
    uint64_t output_id;
    uint64_t seq; /* echoes FRAME.seq; a stale DONE (after a timeout) is dropped */
    uint32_t status; /* FF_DONE_FILTERED / FF_DONE_PASSTHROUGH */
    uint32_t flags;  /* FF_DONE_* */
};

struct ff_msg_state {
    struct ff_msg_header hdr;
    uint32_t active;
    uint32_t flags; /* FF_STATE_* */
};

#ifdef __cplusplus
static_assert(sizeof(ff_msg_hello) == 56, "ff_msg_hello layout");
static_assert(sizeof(ff_msg_config) == 24 + 8 * FF_HOOK_MAX_MODIFIERS, "ff_msg_config layout");
static_assert(sizeof(ff_msg_output) == 88, "ff_msg_output layout");
static_assert(sizeof(ff_msg_output_remove) == 16, "ff_msg_output_remove layout");
static_assert(sizeof(ff_msg_output_failed) == 48, "ff_msg_output_failed layout");
static_assert(sizeof(ff_msg_frame) == 40, "ff_msg_frame layout");
static_assert(sizeof(ff_msg_done) == 32, "ff_msg_done layout");
static_assert(sizeof(ff_msg_state) == 16, "ff_msg_state layout");
#endif

#endif /* FF_HOOK_PROTO_H */
