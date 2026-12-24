// SPDX-License-Identifier: MIT
// FlashFilter compositor hook: the compositor-independent core both plugins
// (KWin effect, Hyprland plugin) are thin wrappers around.
//
// It owns the connection to the flashfilter process and, per output, a pair of
// dmabufs shared with it: `in` (the composited frame, copied out of the
// compositor's framebuffer) and `out` (the filtered result, copied back in).
// Everything GPU-side is raw EGL/GL resolved through eglGetProcAddress, so the
// only thing a plugin has to provide is "the framebuffer that is about to be
// presented, with the GL context current". No compositor renderer types leak
// in here, which keeps the per-compositor code (and its ABI exposure) small.
//
// Threading: everything runs on the compositor's render thread. `processFrame`
// normally blocks that thread for one round trip to flashfilter, which is the
// point: the filtered frame is what gets presented *this* frame. If flashfilter
// is late, the frame waits once (bounded by a short timeout) and the following
// frames show the last filtered frame without waiting, until it catches up or
// is declared gone. So a slow filter never stalls the desktop repeatedly.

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

// Things the user should be told about, via the compositor's notifications.
enum class Notice {
    Stopped, // was filtering, and flashfilter crashed, quit or stopped responding
    Resumed, // filtering again after a Stopped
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
    // pending; wait for `active()`).
    bool tryConnect();

    // The socket, for the compositor's event loop (-1 while disconnected). When
    // readable, call `dispatch()`.
    int fd() const { return m_fd; }

    // Handle pending CONFIG/STATE messages without blocking.
    void dispatch();

    // Connected, handshake done, and the user has the filter on: the plugin
    // should be intercepting frames.
    bool active() const;

    // Fired on the render thread whenever `active()` flips, so the plugin can
    // (un)block direct scanout and schedule a full repaint. Also fired with `true`
    // again when flashfilter's settings change, for the repaint alone.
    std::function<void(bool)> onActiveChanged;

    // Fired when filtering stops unexpectedly and when it comes back. Not
    // fired when the user turns the filter off, or for a clean quit (the app
    // turns the filter off before it exits). May fire mid-frame: defer
    // anything heavy to the compositor's idle loop.
    std::function<void(Notice)> onNotice;

    // The user asked for screen recordings and screenshots to show the
    // original screen rather than the filtered one.
    bool leaveCaptures() const { return m_leaveCaptures; }

    // The core of it. Requires: an EGL context current on the compositor's
    // display, and `targetFbo` holding the fully composited frame for
    // `output`. Copies it to flashfilter, waits for the filtered frame and
    // copies that back into `targetFbo`. Restores the GL framebuffer bindings
    // and scissor state it touches. `wantsRepaint` is set when flashfilter asks
    // for another frame even without new damage.
    FrameResult processFrame(const OutputInfo &output, unsigned targetFbo,
                             uint64_t presentTimeNs, bool *wantsRepaint);

    // For a screen recording or screenshot of `output`: copy the output's
    // latest filtered frame into `targetFbo` (scaled if the sizes differ)
    // instead of filtering the same frame twice. Passthrough when there is no
    // filtered frame to copy. Same GL requirements as `processFrame`.
    FrameResult copyFilteredTo(const OutputInfo &output, unsigned targetFbo);

    // Output unplugged or disabled.
    void removeOutput(const std::string &name);

    // Free all GL/EGL objects. Call with the compositor's context current,
    // before it is destroyed (plugin unload).
    void releaseGpuResources();

    struct Impl;

private:
    void disconnect(const char *why);
    void setActive(bool active);
    void reportFailure(const std::string &name);
    void notice(Notice n);
    // `waitSeq` is the frame processFrame is blocking on (0 for none). A DONE
    // for it fills the out-params; a DONE for a frame that was late finishes
    // that frame instead.
    bool handleMessage(const uint8_t *buf, size_t len, int *fds, int nfds,
                       uint64_t waitSeq, bool *gotDone, uint32_t *doneStatus,
                       uint32_t *doneFlags);

    std::string m_compositor;
    int m_fd = -1;
    bool m_configured = false;
    bool m_serverActive = false;
    bool m_wantsFailures = false;
    bool m_lastReportedActive = false;
    uint64_t m_lastConnectAttemptNs = 0;
    uint64_t m_seq = 0;
    bool m_leaveCaptures = false;
    bool m_loggedCapture = false; // logged the first filtered capture
    // A Stopped notice went out and no Resumed yet.
    bool m_stoppedNoticed = false;
    std::unique_ptr<Impl> m_impl;
};

// Stable 64-bit id for a connector name (FNV-1a), shared with the server.
uint64_t outputId(const std::string &name);

uint64_t monotonicNs();

} // namespace ff
