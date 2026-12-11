// SPDX-License-Identifier: MIT
// FlashFilter compositor hook: the compositor-independent core both plugins
// (KWin effect, Hyprland plugin) are thin wrappers around.
//
// It owns the connection to the flashfilter process and, per output, a pair of
// dmabufs shared with it: `in` (the composited frame, copied out of the
// compositor's framebuffer) and `out` (the filtered result, copied back in).
// Everything GPU-side is raw EGL/GL resolved through eglGetProcAddress, so the
// only thing a plugin has to provide is "the framebuffer that is about to be
// presented, with the GL context current" — no compositor renderer types leak
// in here, which keeps the per-compositor code (and its ABI exposure) small.
//
// Threading: everything runs on the compositor's render thread. `processFrame`
// blocks that thread for one round trip to flashfilter (bounded by a timeout),
// which is the point: the filtered frame is what gets presented *this* frame.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace ff {

struct OutputInfo {
    std::string name;      // connector, e.g. "DP-1"
    int width = 0;         // framebuffer size in device pixels
    int height = 0;
    uint32_t refreshMhz = 0;
};

enum class FrameResult {
    Passthrough, // the framebuffer was left untouched
    Filtered,    // the framebuffer now holds the filtered frame
};

class HookClient {
public:
    explicit HookClient(std::string compositorName);
    ~HookClient();
    HookClient(const HookClient &) = delete;
    HookClient &operator=(const HookClient &) = delete;

    // The compositor's EGLDisplay (an `EGLDisplay`, typed void* to keep EGL
    // headers out of plugin code). Needed before `tryConnect` can succeed: it
    // names the GPU flashfilter must run on.
    void setEglDisplay(void *display);

    // Try to (re)connect if disconnected. Cheap and rate-limited; call it from
    // a timer. Returns true once a connection is open (handshake may still be
    // pending — wait for `active()`).
    bool tryConnect();

    // The socket, for the compositor's event loop (-1 while disconnected). When
    // readable, call `dispatch()`.
    int fd() const { return m_fd; }

    // Drain pending messages (CONFIG/STATE) without blocking.
    void dispatch();

    // Connected, handshake done, and the user has the filter on: the plugin
    // should be intercepting frames.
    bool active() const;

    // Fired on the render thread whenever `active()` flips, so the plugin can
    // (un)block direct scanout and schedule a full repaint.
    std::function<void(bool)> onActiveChanged;

    // The core of it. Requires: an EGL context current on the compositor's
    // display, and `targetFbo` holding the fully composited frame for
    // `output`. Copies it to flashfilter, waits for the filtered frame and
    // copies that back into `targetFbo`. Restores the GL framebuffer bindings
    // and scissor state it touches. `wantsRepaint` is set when flashfilter asks
    // for another frame even without new damage.
    FrameResult processFrame(const OutputInfo &output, unsigned targetFbo,
                             uint64_t presentTimeNs, bool *wantsRepaint);

    // Drop an output's buffers (output unplugged / disabled).
    void removeOutput(const std::string &name);

    // Free all GL/EGL objects. Call with the compositor's context current,
    // before it is destroyed (plugin unload).
    void releaseGpuResources();

    struct Impl;

private:
    void disconnect(const char *why);
    void setActive(bool active);
    bool handleMessage(const uint8_t *buf, size_t len, int *fds, int nfds,
                       uint64_t waitSeq, bool *gotDone, uint32_t *doneStatus,
                       uint32_t *doneFlags);

    std::string m_compositor;
    int m_fd = -1;
    bool m_configured = false;
    bool m_serverActive = false;
    bool m_lastReportedActive = false;
    uint64_t m_lastConnectAttemptNs = 0;
    uint64_t m_seq = 0;
    int m_consecutiveTimeouts = 0;
    std::unique_ptr<Impl> m_impl;
};

// Stable 64-bit id for a connector name (FNV-1a), shared with the server.
uint64_t outputId(const std::string &name);

// CLOCK_MONOTONIC now, in ns.
uint64_t monotonicNs();

} // namespace ff
