# Installing the KWin effect (KDE Plasma)

This is the FlashFilter plugin for KDE Plasma 6. You also need the FlashFilter
app installed and signed in; the effect does nothing without it.

KWin has no stable plugin ABI, so the effect has to be built against the exact
KWin version you're running. That's why there's no prebuilt download, and why
you'll need to rebuild it after Plasma updates (see below).

## Build dependencies

Package names drift between releases, so treat these as a starting point:

```bash
# Ubuntu / Debian
sudo apt install git build-essential cmake ninja-build pkg-config extra-cmake-modules \
    kwin-dev qt6-base-dev qt6-declarative-dev libkf6coreaddons-dev \
    libegl-dev libgbm-dev libdrm-dev
# Fedora
sudo dnf install git gcc-c++ cmake ninja-build extra-cmake-modules kwin-devel \
    qt6-qtbase-devel qt6-qtdeclarative-devel kf6-kcoreaddons-devel \
    mesa-libEGL-devel mesa-libgbm-devel libdrm-devel
# Arch
sudo pacman -S --needed git base-devel cmake ninja extra-cmake-modules kwin \
    qt6-base qt6-declarative kcoreaddons mesa libdrm
```

## Build and install

```bash
git clone https://github.com/Idrith-Tech/flashfilter-compositor-plugins.git
cd flashfilter-compositor-plugins
cmake -S kwin -B build-kwin -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build-kwin
sudo cmake --install build-kwin
qdbus6 org.kde.KWin /Effects org.kde.kwin.Effects.loadEffect flashfilter
```

The last line loads the effect straight away; logging out and back in does the
same. It's enabled by default. You'll find it in System Settings, under
Desktop Effects, in the Accessibility group, if you ever want to turn it off.

Once it's loaded and the FlashFilter app is running, the app picks the effect
up on its own. You can check `~/.config/flashfilter/shell.log`: it should say
`--linux-mode auto picked Hook`.

## After a Plasma update

An effect built for the old KWin won't load in the new one, and until you
rebuild it FlashFilter falls back to its overlay mode. From the
`flashfilter-compositor-plugins` folder:

```bash
git pull
cmake --build build-kwin
sudo cmake --install build-kwin
```

Then log out and back in.

## Uninstalling

From the same folder:

```bash
sudo xargs rm < build-kwin/install_manifest.txt
```

`install_manifest.txt` is the list of files the install step copied, so this
removes exactly those.

## Packaging

If you package the effect for a distro, pin the dependency to the exact `kwin`
version you built against, so a KWin upgrade pulls in a rebuilt effect instead
of leaving a broken one behind.
