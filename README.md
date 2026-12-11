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

## Installing

Both plugins have to be built for the exact compositor version you're running,
so there are no prebuilt downloads. The guides walk through it:

- [KDE Plasma (KWin effect)](docs/install-kde-plasma.md)
- [Hyprland (plugin, via hyprpm)](docs/install-hyprland.md)

## Be aware

A few things come with how the plugins work and won't change.

Every Plasma or Hyprland update needs a rebuild. Neither compositor has a
stable plugin interface, so a plugin built for one version won't load in the
next. Until you rebuild, your screen isn't filtered (on Plasma, FlashFilter
falls back to its overlay).

If FlashFilter isn't running, you see your normal, unfiltered desktop. A
filter that stops working shouldn't lock you out of your computer. If it
crashes or stops responding while filtering, the plugin shows a desktop
notification saying your screen is no longer filtered, and another one once
it's filtering again. FlashFilter restarts itself after a crash. If it's only
slow, the desktop keeps running and shows the last filtered frame until it
catches up; after 2 seconds without an answer the plugin gives up and
reconnects.

Fullscreen games and videos lose direct scanout while filtering is on, since
direct scanout would send them to the monitor without passing through the
filter. That can cost a little performance and battery. Hyprland's
`render:direct_scanout` setting goes back to what you had when filtering
stops.

Every frame makes a round trip to the FlashFilter app before it's shown, so
there is always a little added latency.

Known problems and planned improvements, like HDR screens not being filtered
yet, are tracked in the
[issues](https://github.com/Idrith-Tech/flashfilter-compositor-plugins/issues).

## Debugging

The plugins log to the compositor's output or journal with a
`[flashfilter-hook]` prefix. Set `FF_HOOK_DUMP_DIR` in the compositor's
environment to dump every 60th frame (`FF_HOOK_DUMP_EVERY` changes that) as
a pair of PPMs, what the compositor drew (`-in`) and what was shown (`-out`).
They currently come out upside down
([#7](https://github.com/Idrith-Tech/flashfilter-compositor-plugins/issues/7)).

## Protocol changes

The messages are fixed-size, host-endian structs defined in
`common/ff_hook_proto.h`, with file descriptors passed alongside as
`SCM_RIGHTS`. The app rejects a plugin that announces a protocol version it
doesn't know, so bump `FF_HOOK_PROTOCOL_VERSION` whenever a struct changes.

## License

MIT, see [LICENSE](LICENSE).
