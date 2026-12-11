# Installing the Hyprland plugin

This is the FlashFilter plugin for Hyprland. You also need the FlashFilter app
installed and signed in; the plugin does nothing without it.

Hyprland's plugin ABI changes with every release, so the plugin has to be
built for the exact version you're running. hyprpm, Hyprland's plugin manager,
handles that for you, so it's the easiest route.

## With hyprpm

hyprpm builds Hyprland's headers itself the first time, which needs `git`,
`cmake`, `meson`, `cpio`, `pkg-config` and a C++ compiler. Then:

```bash
hyprpm update
hyprpm add https://github.com/Idrith-Tech/flashfilter-compositor-plugins
hyprpm enable flashfilter
```

To load it every time you log in on Hyprland 0.57 or later, add this to
`~/.config/hypr/hyprland.lua`:

```lua
hl.on("hyprland.start", function ()
  hl.exec_cmd("hyprpm reload -n")
end)
```

Older versions use `hyprland.conf` instead, where the line is:

```
exec-once = hyprpm reload -n
```

If you've turned on Hyprland's permission checks, hyprpm needs to be allowed to
load plugins:

```lua
hl.permission("/usr/(bin|local/bin)/hyprpm", "plugin", "allow")
```

With the FlashFilter app running, check `~/.config/flashfilter/shell.log`: it
should say `--linux-mode auto picked Hook`.

## After a Hyprland update

Run `hyprpm update`. It rebuilds the headers and the plugin for the new
version. If you skip it, the old plugin refuses to load and your screen isn't
filtered until you do.

## Building by hand

If you'd rather not use hyprpm, you need Hyprland's development headers
installed (on Arch they come with the `hyprland` package), plus `make`,
`pkg-config` and a C++ compiler:

```bash
git clone https://github.com/Idrith-Tech/flashfilter-compositor-plugins.git
cd flashfilter-compositor-plugins
make -C hyprland
hyprctl plugin load "$PWD/hyprland/flashfilter.so"
```

To load it at login, run that `hyprctl plugin load` command from your config
the same way as the hyprpm line above, with the full path to the `.so`. After
each Hyprland update, `git pull` and run `make -C hyprland` again.

## Uninstalling

```bash
hyprpm remove https://github.com/Idrith-Tech/flashfilter-compositor-plugins
```

Then take the `hyprpm reload` line back out of your config. If you built it by
hand, remove your `hyprctl plugin load` line and delete the folder.
