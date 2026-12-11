# SPDX-License-Identifier: MIT
# FlashFilter Hyprland plugin. Build against the running Hyprland's headers
# (`hyprpm add` runs this via hyprpm.toml); the plugin ABI changes every release.

CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++2c -fPIC -Wall -Wextra -Wno-unused-parameter -I../common
DEPS = hyprland pixman-1 libdrm egl gbm wayland-server

flashfilter.so: main.cpp ../common/ff_hook.cpp ../common/ff_hook.hpp ../common/ff_hook_proto.h
	$(CXX) -shared $(CXXFLAGS) $$(pkg-config --cflags $(DEPS)) main.cpp ../common/ff_hook.cpp \
		-o $@ $$(pkg-config --libs egl gbm libdrm)

clean:
	$(RM) flashfilter.so

.PHONY: clean
