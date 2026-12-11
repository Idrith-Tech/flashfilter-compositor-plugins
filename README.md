# FlashFilter compositor plugins

A KWin effect and a Hyprland plugin for [FlashFilter](https://flashfilter.app),
which dims flashing and flickering content before it reaches your screen.

The plugins don't do any filtering themselves. Each frame the compositor
finishes gets passed to the FlashFilter app running on the same machine, and
whatever comes back is what gets shown. So you need the app installed and
signed in as well. Its Linux install guide (you'll need to be signed in to
read it) is at <https://flashfilter.app/guide/install/linux/>.

You don't strictly need a plugin. On KDE, FlashFilter can run as an overlay
instead, and on other desktops it can run as its own compositor. But the
overlay lags slightly behind the screen, and compositor mode means
starting your desktop inside FlashFilter, so if you're on Plasma or Hyprland
the plugin is the better option.

## How it works

The plugin and the app talk over a unix socket in `$XDG_RUNTIME_DIR`. Frames
are shared as dmabufs, so pixels stay on the GPU and the per-frame messages
are tiny. Nothing goes over the network.

```mermaid
sequenceDiagram
    participant P as Compositor (with plugin)
    participant F as flashfilter
    P->>F: HELLO (render node, pixel format)
    F-->>P: CONFIG (filter on or off, DRM modifiers it can import)
    P->>F: OUTPUT (an in/out buffer pair, once per output)
    loop every frame
        P->>F: FRAME (composited frame copied into in)
        F-->>P: DONE (filtered frame is in out)
        Note over P: copies out back and presents it
    end
    F-->>P: STATE (filter switched on or off)
```

`common/` has the code both plugins share (socket handling, buffer
allocation, the copies in and out) and `ff_hook_proto.h`, which defines the
messages above. `kwin/` and `hyprland/` are thin wrappers around it.

## KDE Plasma

KWin has no stable plugin ABI, so the effect has to be built against the
exact KWin version you're running. That also means rebuilding it after every
Plasma update.

Build dependencies, roughly (names drift between releases):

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

Then:

```bash
cmake -S kwin -B build-kwin -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build-kwin
sudo cmake --install build-kwin
qdbus6 org.kde.KWin /Effects org.kde.kwin.Effects.loadEffect flashfilter
```

The last line loads it without logging out. It's on by default and shows up
under System Settings → Desktop Effects → Accessibility. To remove it, run
`sudo xargs rm < build-kwin/install_manifest.txt`.

If you package this for a distro, pin the dependency to the exact `kwin`
version you built against.

## Hyprland

Hyprland's plugin ABI changes with every release too. hyprpm deals with that
for you by rebuilding on `hyprpm update`:

```bash
hyprpm update
hyprpm add https://github.com/Idrith-Tech/flashfilter-compositor-plugins
hyprpm enable flashfilter
```

To have it load at login on Hyprland 0.57 or later, put this in
`~/.config/hypr/hyprland.lua`:

```lua
hl.on("hyprland.start", function ()
  hl.exec_cmd("hyprpm reload -n")
end)
```

On older versions it's `exec-once = hyprpm reload -n` in `hyprland.conf`. If
you've enabled Hyprland's permission checks, hyprpm also needs
`hl.permission("/usr/(bin|local/bin)/hyprpm", "plugin", "allow")`.

You can also build it yourself with `make -C hyprland` and load
`hyprland/flashfilter.so` with `hyprctl plugin load`, as long as you have
Hyprland's headers installed.

## Things worth knowing

The plugins filter the final image for each output, cursor included, since
the KWin effect sits last in the effect chain and the Hyprland pass runs last.
To make sure nothing skips the filter, direct scanout is off while filtering
is on. That matters mostly for fullscreen games, which would otherwise go
straight to the display. Hyprland's `render:direct_scanout` setting is put
back the way you had it when filtering stops.

KWin's screen recordings and screenshots are not filtered, since the effect
only touches what goes to the monitor. Nobody has checked Hyprland's
screencopy yet.

If FlashFilter isn't running, crashes or you aren't signed in, you see your
normal, unfiltered desktop. That's deliberate: a filter that stops working
shouldn't lock you out of your computer. When the app is running but slow,
each frame waits up to 100 ms (`FF_HOOK_TIMEOUT_MS`), and a frame that times
out shows the previous filtered frame instead of an unfiltered one. Three
timeouts in a row and the plugin assumes the app is gone, disconnects, and
tries again every second. If you'd rather the screen go dark when that
happens, `HookClient::processFrame` is where you'd change it.

## Debugging

The plugins log to the compositor's output or journal with a
`[flashfilter-hook]` prefix. Set `FF_HOOK_DUMP_DIR` in the compositor's
environment to dump every 60th frame (`FF_HOOK_DUMP_EVERY` changes that) as
a pair of PPMs, what the compositor drew (`-in`) and what was shown (`-out`).
They currently come out upside down.

## Protocol changes

The messages are fixed-size, host-endian structs defined in
`common/ff_hook_proto.h`, with file descriptors passed alongside as
`SCM_RIGHTS`. The app rejects a plugin that announces a protocol version it
doesn't know, so bump `FF_HOOK_PROTOCOL_VERSION` whenever a struct changes.

## Known gaps

- The app waits for its GPU work on the CPU before replying. Handing back a
  sync_file would let the compositor's GPU do the waiting; the protocol
  already has a flag for it (`FF_DONE_HAS_RELEASE_FENCE`).
- HDR and other floating-point framebuffers can't go through
  `glBlitFramebuffer` to 8-bit, so those outputs are logged and passed
  through unfiltered for now.
- The filter only runs when something on screen changes. If the screen goes
  still in the middle of a flash, the last filtered frame stays up until the
  next change.
- Everything is allocated on the compositor's main GPU, so KWin setups that
  render some monitors on a second GPU aren't handled.

## License

MIT, see [LICENSE](LICENSE).
