# FlashFilter compositor plugins

Compositor plugins that let [FlashFilter](https://flashfilter.app) filter
photosensitivity triggers (flashes, flicker) out of your screen from inside
your Wayland compositor:

| Compositor | Plugin |
|---|---|
| KDE Plasma 6 (KWin) | `kwin/`: a KWin effect |
| Hyprland | `hyprland/`: a Hyprland plugin |

The plugins don't filter anything by themselves. They hand each finished frame
to the FlashFilter app running on the same machine and show the filtered result
in its place. **You need the FlashFilter app installed and signed in**; see the
[Linux install guide](https://flashfilter.app/guide/install/linux/).

Compared with FlashFilter's other Linux modes, a plugin doesn't replace your
compositor (unlike compositor mode) and adds no capture delay (unlike KDE's
overlay mode).

## How it works

```
compositor ── composites frame ──▶ plugin: copy framebuffer → `in` buffer ──FRAME──▶ flashfilter
                                                                                       │ filter
compositor ◀── presents ◀── plugin: copy `out` buffer → framebuffer ◀──DONE────────────┘
```

Frames are shared as GPU buffers (dmabufs) over a unix socket in
`$XDG_RUNTIME_DIR`. Nothing leaves your machine: the plugins only talk to the
local `flashfilter` process.

| Path | What |
|---|---|
| `common/ff_hook_proto.h` | Wire protocol shared with the FlashFilter app |
| `common/ff_hook.{hpp,cpp}` | Compositor-independent core: socket, GBM allocation, EGL import, copy-in / round trip / copy-out |
| `kwin/` | KWin effect (KWin 6.x) |
| `hyprland/` | Hyprland plugin |

## KDE Plasma (KWin)

KWin's effect API has **no stable ABI**: build against the exact KWin you run,
and rebuild after every Plasma update.

Install the build dependencies (package names may differ between releases):

```bash
# Ubuntu / Debian
sudo apt install build-essential cmake ninja-build pkg-config extra-cmake-modules \
    kwin-dev qt6-base-dev qt6-declarative-dev libkf6coreaddons-dev \
    libegl-dev libgbm-dev libdrm-dev
# Fedora
sudo dnf install gcc-c++ cmake ninja-build extra-cmake-modules kwin-devel \
    qt6-qtbase-devel qt6-qtdeclarative-devel kf6-kcoreaddons-devel \
    mesa-libEGL-devel mesa-libgbm-devel libdrm-devel
# Arch
sudo pacman -S --needed base-devel cmake ninja extra-cmake-modules kwin \
    qt6-base qt6-declarative kcoreaddons mesa libdrm
```

Build and install:

```bash
cmake -S kwin -B build-kwin -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build-kwin
sudo cmake --install build-kwin
```

Then log out and back in, or load it now:

```bash
qdbus6 org.kde.KWin /Effects org.kde.kwin.Effects.loadEffect flashfilter
```

The effect is enabled by default (System Settings → Desktop Effects →
Accessibility → FlashFilter). To uninstall:
`sudo xargs rm < build-kwin/install_manifest.txt`.

Distribution packagers: depend on the exact `kwin` version the effect was
built against.

## Hyprland

The plugin ABI changes with every Hyprland release, so the plugin must be
built for the Hyprland you run.

With hyprpm, which rebuilds it on `hyprpm update`:

```bash
hyprpm add https://github.com/Idrith-Tech/flashfilter-compositor-plugins
hyprpm enable flashfilter
```

Or by hand (needs a C++ compiler, `make`, `pkg-config` and Hyprland's
headers):

```bash
make -C hyprland
hyprctl plugin load "$PWD/hyprland/flashfilter.so"
```

To load a hand-built plugin at login on Hyprland 0.57 and newer, add to
`~/.config/hypr/hyprland.lua`:

```lua
hl.on("hyprland.start", function ()
  hl.exec_cmd("hyprctl plugin load /path/to/flashfilter.so")
end)
```

If you have turned on Hyprland's permission checks, the program that loads
plugins needs an allow rule, e.g.
`hl.permission("/usr/(bin|local/bin)/hyprctl", "plugin", "allow")`. Older
Hyprland versions use `plugin = /path/to/flashfilter.so` in
`~/.config/hypr/hyprland.conf`.

## Behaviour

- **What gets filtered.** The final frame of each output, including the cursor
  and every effect: the KWin effect is outermost in the chain, and the
  Hyprland pass element runs last.
- **Full composition is forced while the filter is on.** KWin: an active effect
  blocks direct scanout and overlay planes. Hyprland: the plugin sets
  `render:direct_scanout 0` and restores your value when the filter turns off.
  Either would otherwise let a fullscreen game bypass the filter. Every frame
  is also fully repainted, because the filter needs the whole frame.
- **Filter off.** The app tells the plugin, which stops intercepting. KWin's
  effect goes inactive and direct scanout comes back, so with the filter off
  nothing runs per frame.
- **Screen recordings.** KWin's screencast and screenshot views are not
  filtered: only the output's own scene is. Hyprland screencopy has not been
  checked.
- **Connection.** The plugins connect on their own, retrying every second, and
  reconnect if the app restarts.

### Failure policy

Each frame waits up to `FF_HOOK_TIMEOUT_MS` (default 100 ms) for the app.

| Situation | What is shown |
|---|---|
| FlashFilter not running, quits or crashes | the unfiltered desktop (immediately, no stall) |
| a frame times out | the last filtered frame (never the unfiltered one) |
| 3 timeouts in a row | treated as gone: disconnect, unfiltered until it reconnects |
| not signed in / not licensed | unfiltered |

"Fail open" keeps your desktop usable if FlashFilter stops. A stricter
fail-closed option, such as dimming the screen, would go in
`HookClient::processFrame`.

## Debugging

These variables are read by the compositor process, so set them in the
compositor's environment:

| Variable | |
|---|---|
| `FF_HOOK_TIMEOUT_MS` | per-frame wait before giving up on a frame |
| `FF_HOOK_DUMP_DIR` | write every Nth frame as PPM: `<output>-<seq>-in.ppm` (composited) and `-out.ppm` (what is presented). The dumps are currently stored upside down |
| `FF_HOOK_DUMP_EVERY` | N for the above (default 60) |

Plugin logs go to the compositor's stderr / journal, prefixed `[flashfilter-hook]`.

## Protocol

`common/ff_hook_proto.h` is the wire protocol, documented in the header: a
`SOCK_SEQPACKET` unix socket at `$XDG_RUNTIME_DIR/flashfilter-hook-0`,
fixed-size host-endian messages, file descriptors passed as `SCM_RIGHTS`. The
app refuses a plugin whose `FF_HOOK_PROTOCOL_VERSION` it doesn't speak, so
bump it on any layout change.

## Known gaps

- **Release fence.** The app waits for its GPU work on the CPU before replying.
  Returning a sync_file instead would let the compositor's GPU wait; the
  protocol (`FF_DONE_HAS_RELEASE_FENCE`) and the plugin side already support
  it.
- **Floating-point framebuffers.** The copy is `glBlitFramebuffer`, which can't
  convert a float (HDR / colour-managed) framebuffer to 8-bit; such outputs are
  logged and passed through unfiltered. The fix is a shader copy.
- **Repaint on idle.** The filter only runs when the compositor has damage. If
  the filter is mid-transition when the screen goes static, that frame stays up
  until the next change. `FF_DONE_REPAINT` exists for the app to request more
  frames.
- **One GPU.** Buffers are allocated on the compositor's main render node. KWin
  setups that render some outputs on a secondary GPU are not handled.

## License

MIT; see [LICENSE](LICENSE).
