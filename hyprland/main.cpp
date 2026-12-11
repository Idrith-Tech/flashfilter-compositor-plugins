// SPDX-License-Identifier: MIT
// FlashFilter Hyprland plugin.
//
// At RENDER_LAST_MOMENT of every normal monitor render it appends one custom
// pass element. Pass elements draw in order into the monitor's offload
// framebuffer, so ours runs after everything else (windows, layers, cursor,
// overlays) and before Hyprland's final copy/colour-management to the output
// buffer. It hands that framebuffer to the shared hook core, which round-trips
// it through flashfilter and writes the filtered frame back.
//
// While the filter is on, the plugin also forces full-damage frames (the filter
// needs the whole frame, and may change any of it) and turns direct scanout off
// (a directly scanned-out fullscreen window would never reach the pass).
//
// Hyprland's plugin ABI is per-release: build against the exact headers of the
// running Hyprland (hyprpm does this).

#define WLR_USE_UNSTABLE

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/gl/GLFramebuffer.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/PassElement.hpp>
#include <hyprland/src/state/MonitorState.hpp>

#include <wayland-server-core.h>

#include <cstdio>
#include <memory>
#include <optional>
#include <set>
#include <string>

#include "ff_hook.hpp"

namespace {

constexpr int kReconnectIntervalMs = 1000;

struct PluginState {
    HANDLE handle = nullptr;
    std::unique_ptr<ff::HookClient> client;
    std::vector<CHyprSignalListener> listeners;
    wl_event_source *timer = nullptr;
    wl_event_source *fdSource = nullptr;
    int watchedFd = -1;
    // Monitors whose last frame asked for a follow-up repaint.
    std::set<std::string> repaint;
    // render:direct_scanout as the user configured it, restored when the
    // filter turns off. nullopt while we have not overridden it.
    std::optional<std::string> savedDirectScanout;
};

PluginState *g_state = nullptr;

void syncFdSource();

int onSocketReadable(int, uint32_t, void *)
{
    if (g_state && g_state->client) {
        g_state->client->dispatch();
        syncFdSource();
    }
    return 0;
}

// Keep an event-loop source on whichever socket the core currently has, so
// CONFIG and STATE (the filter being toggled) are handled while idle.
void syncFdSource()
{
    const int fd = g_state->client->fd();
    if (fd == g_state->watchedFd) {
        return;
    }
    if (g_state->fdSource) {
        wl_event_source_remove(g_state->fdSource);
        g_state->fdSource = nullptr;
    }
    g_state->watchedFd = fd;
    if (fd >= 0) {
        g_state->fdSource = wl_event_loop_add_fd(g_pCompositor->m_wlEventLoop, fd, WL_EVENT_READABLE, onSocketReadable, nullptr);
    }
}

int onTimer(void *)
{
    g_state->client->tryConnect();
    syncFdSource();
    wl_event_source_timer_update(g_state->timer, kReconnectIntervalMs);
    return 0;
}

std::string currentDirectScanout()
{
    // `getoption` prints e.g. "int: 0\nset: false"; keep just the value.
    const std::string out = HyprlandAPI::invokeHyprctlCommand("getoption", "render:direct_scanout");
    const auto colon = out.find("int:");
    if (colon == std::string::npos) {
        return "0";
    }
    const auto start = out.find_first_not_of(' ', colon + 4);
    const auto end = out.find_first_of("\n ", start);
    return out.substr(start, end - start);
}

// Runs from an idle callback, never mid-render: changing a keyword can trigger
// config reload work Hyprland does not expect inside a frame.
void applyActive(bool active)
{
    if (active && !g_state->savedDirectScanout) {
        g_state->savedDirectScanout = currentDirectScanout();
        HyprlandAPI::invokeHyprctlCommand("keyword", "render:direct_scanout 0");
    } else if (!active && g_state->savedDirectScanout) {
        HyprlandAPI::invokeHyprctlCommand("keyword", "render:direct_scanout " + *g_state->savedDirectScanout);
        g_state->savedDirectScanout.reset();
    }
    // Repaint every monitor: entering needs full frames to start filtering,
    // leaving replaces the last filtered frame with the unfiltered desktop.
    for (const auto &mon : State::monitorState()->monitors()) {
        if (mon) {
            g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame();
        }
    }
}

// Tell the user their screen stopped (or started again) being filtered. Runs
// from an idle callback, like applyActive.
void showNotice(ff::Notice notice)
{
    std::fprintf(stderr, "[flashfilter-hook] notification: filtering %s\n",
                 notice == ff::Notice::Stopped ? "stopped" : "resumed");
    if (notice == ff::Notice::Stopped) {
        HyprlandAPI::addNotification(g_state->handle,
                                     "FlashFilter stopped filtering your screen. It quit unexpectedly or stopped "
                                     "responding; your screen is shown unfiltered until it is back.",
                                     CHyprColor{1.0, 0.2, 0.2, 1.0}, 15000);
    } else {
        HyprlandAPI::addNotification(g_state->handle, "FlashFilter is filtering your screen again.",
                                     CHyprColor{0.2, 0.8, 0.3, 1.0}, 5000);
    }
}

class CFlashFilterPassElement : public IPassElement {
  public:
    std::vector<UP<IPassElement>> draw(Render::CRenderContext &ctx) override
    {
        auto *client = g_state ? g_state->client.get() : nullptr;
        const auto monitor = ctx.m_data.pMonitor.lock();
        const auto fb = ctx.m_data.currentFB;
        if (!client || !client->active() || !monitor || !fb) {
            return {};
        }
        auto *glfb = dynamic_cast<Render::GL::CGLFramebuffer *>(fb.get());
        if (!glfb) {
            return {};
        }

        ff::OutputInfo info;
        info.name = monitor->m_name;
        info.width = int(fb->m_size.x);
        info.height = int(fb->m_size.y);
        info.refreshMhz = uint32_t(monitor->m_refreshRate * 1000.F);

        bool repaint = false;
        client->processFrame(info, glfb->getFBID(), ff::monotonicNs(), &repaint);
        if (repaint) {
            g_state->repaint.insert(info.name);
        }
        syncFdSource();
        return {};
    }

    bool needsLiveBlur(Render::CRenderContext &) override { return false; }
    bool needsPrecomputeBlur(Render::CRenderContext &) override { return false; }
    const char *passName() override { return "CFlashFilterPassElement"; }
    ePassElementType type() override { return EK_CUSTOM; }
    // Never culled, and it needs the whole frame drawn underneath it.
    bool undiscardable(Render::CRenderContext &) override { return true; }
    bool requiresFullDamage(Render::CRenderContext &) override { return true; }
    bool disableSimplification(Render::CRenderContext &) override { return true; }
};

} // namespace

APICALL EXPORT std::string PLUGIN_API_VERSION()
{
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle)
{
    const std::string hash = __hyprland_api_get_hash();
    const std::string clientHash = __hyprland_api_get_client_hash();
    if (hash != clientHash) {
        HyprlandAPI::addNotification(handle, "[flashfilter] built for a different Hyprland version; rebuild it (hyprpm update)",
                                     CHyprColor{1.0, 0.2, 0.2, 1.0}, 8000);
        throw std::runtime_error("[flashfilter] version mismatch");
    }

    g_state = new PluginState();
    g_state->handle = handle;
    g_state->client = std::make_unique<ff::HookClient>("hyprland");
    g_state->client->setEglDisplay(Render::GL::g_pHyprOpenGL->m_eglDisplay);
    g_state->client->onActiveChanged = [](bool active) {
        // May fire inside a frame (a STATE message read while waiting for
        // DONE): defer the side effects to the next idle point.
        wl_event_loop_add_idle(
            g_pCompositor->m_wlEventLoop,
            [](void *data) {
                if (g_state) {
                    applyActive(data != nullptr);
                }
            },
            active ? reinterpret_cast<void *>(1) : nullptr);
    };
    g_state->client->onNotice = [](ff::Notice notice) {
        wl_event_loop_add_idle(
            g_pCompositor->m_wlEventLoop,
            [](void *data) {
                if (g_state) {
                    showNotice(data != nullptr ? ff::Notice::Stopped : ff::Notice::Resumed);
                }
            },
            notice == ff::Notice::Stopped ? reinterpret_cast<void *>(1) : nullptr);
    };

    auto &events = Event::bus()->m_events;

    // Before beginRender computes damage: make this a full frame.
    g_state->listeners.push_back(events.render.pre.listen([](PHLMONITOR monitor) {
        if (g_state->client->active() && monitor) {
            monitor->m_forceFullFrames = std::max(monitor->m_forceFullFrames, 1);
        }
    }));

    g_state->listeners.push_back(events.render.stage.listen([](const Event::SRenderStageEvent &ev) {
        if (!g_state->client->active() || !ev.monitor) {
            return;
        }
        if (ev.stage == RENDER_LAST_MOMENT && ev.context) {
            auto &ctx = ev.context->get();
            // Only the frame that goes to the screen: not screencopy or other
            // render-to-buffer passes of the same monitor.
            if (ctx.m_mode == Render::RENDER_MODE_NORMAL) {
                ctx.m_pass.add(makeUnique<CFlashFilterPassElement>());
            }
        } else if (ev.stage == RENDER_POST) {
            if (g_state->repaint.erase(ev.monitor->m_name)) {
                ev.monitor->scheduleFrame();
            }
        }
    }));

    g_state->listeners.push_back(events.monitor.removed.listen([](PHLMONITOR monitor) {
        if (monitor) {
            g_state->client->removeOutput(monitor->m_name);
        }
    }));

    g_state->timer = wl_event_loop_add_timer(g_pCompositor->m_wlEventLoop, onTimer, nullptr);
    onTimer(nullptr);

    return {"flashfilter", "Filters photosensitivity triggers out of the screen (requires the FlashFilter app)", "FlashFilter", "0.1"};
}

APICALL EXPORT void PLUGIN_EXIT()
{
    if (!g_state) {
        return;
    }
    g_state->listeners.clear();
    if (g_state->timer) {
        wl_event_source_remove(g_state->timer);
    }
    if (g_state->fdSource) {
        wl_event_source_remove(g_state->fdSource);
    }
    if (g_state->savedDirectScanout) {
        HyprlandAPI::invokeHyprctlCommand("keyword", "render:direct_scanout " + *g_state->savedDirectScanout);
    }
    Render::GL::g_pHyprOpenGL->makeEGLCurrent();
    g_state->client->releaseGpuResources();
    delete g_state;
    g_state = nullptr;
}
