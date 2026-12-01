# SPDX-License-Identifier: MIT
CFLAGS ?= -O2 -g
WARN = -std=c11 -Wall -Wextra -Werror
EGL_HEADERS ?= /usr/include
CROSS_CC ?= aarch64-linux-gnu-gcc

.PHONY: all cross test
all: out/angle-probe out/angle-window-probe
cross: out/angle-probe-aarch64 out/angle-window-probe-aarch64

out/angle-probe: probe.c
	mkdir -p out
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $< -ldl

out/angle-probe-aarch64: probe.c
	mkdir -p out/api-headers
	ln -sfn "$(EGL_HEADERS)/EGL" out/api-headers/EGL
	ln -sfn "$(EGL_HEADERS)/GLES2" out/api-headers/GLES2
	ln -sfn "$(EGL_HEADERS)/KHR" out/api-headers/KHR
	$(CROSS_CC) $(CPPFLAGS) -Iout/api-headers $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $< -ldl

out/angle-window-probe: window_probe.c
	mkdir -p out
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $< -lX11 -ldl

out/angle-window-probe-aarch64: window_probe.c
	mkdir -p out/api-headers
	ln -sfn "$(EGL_HEADERS)/EGL" out/api-headers/EGL
	ln -sfn "$(EGL_HEADERS)/GLES2" out/api-headers/GLES2
	ln -sfn "$(EGL_HEADERS)/KHR" out/api-headers/KHR
	$(CROSS_CC) $(CPPFLAGS) -Iout/api-headers $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $< -lX11 -ldl

test: out/angle-probe out/angle-window-probe
	CC="$(CC)" python3 test_probe.py
	python3 test_window_probe.py
