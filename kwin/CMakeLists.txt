# SPDX-License-Identifier: MIT
# FlashFilter KWin effect: hands every composited frame to the flashfilter
# process and presents the filtered result. Built against the installed KWin;
# KWin's effect API has no stable ABI, so the plugin must be rebuilt for every
# KWin release (the package depends on the exact kwin version).
cmake_minimum_required(VERSION 3.20)
project(flashfilter-kwin LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(QT_MAJOR_VERSION 6)

find_package(ECM 6.0 REQUIRED NO_MODULE)
list(APPEND CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(KDEInstallDirs)
include(KDECMakeSettings)
include(KDECompilerSettings NO_POLICY_SCOPE)

# KWin's exported target links these but its config does not find them all.
find_package(Qt6 REQUIRED COMPONENTS Core Gui DBus Quick Widgets)
find_package(KF6 REQUIRED COMPONENTS CoreAddons)
find_package(KWin REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(HOOKDEPS REQUIRED IMPORTED_TARGET egl gbm libdrm)

kcoreaddons_add_plugin(flashfilter
    SOURCES
        flashfiltereffect.cpp
        main.cpp
        ../common/ff_hook.cpp
    INSTALL_NAMESPACE "kwin/effects/plugins"
)
target_include_directories(flashfilter PRIVATE ../common)
target_link_libraries(flashfilter PRIVATE KWin::kwin Qt6::DBus PkgConfig::HOOKDEPS)
target_compile_options(flashfilter PRIVATE -Wall -Wextra)
