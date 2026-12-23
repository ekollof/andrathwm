# AndrathWM version
VERSION = 0.1

# Customize below to fit your system

# paths
PREFIX = /usr
MANPREFIX = ${PREFIX}/share/man

# Xinerama, comment if you don't want it
XINERAMALIBS  =
XINERAMAFLAGS = -DXINERAMA

# RandR (modern multi-monitor support), comment if you don't want it
RANDRLIBS  =
RANDRFLAGS = -DXRANDR

# XScreenSaver extension (idle detection), comment if you don't want it
# xidle uses xcb-screensaver directly; no Xss link needed for awm itself
XSSLIBS  =
XSSFLAGS = -DXSS

# StatusNotifier/AppIndicator support (D-Bus based system tray), comment if you don't want it
SNIINC = $(shell pkg-config --cflags dbus-1 cairo gtk+-3.0 librsvg-2.0)
SNILIBS = $(shell pkg-config --libs dbus-1 cairo gtk+-3.0 librsvg-2.0)
SNIFLAGS = -DSTATUSNOTIFIER

# XCB utility libraries
XCBLIBS  = $(shell pkg-config --libs xcb-icccm xcb-randr xcb-keysyms xcb-xinerama xcb-cursor xcb-renderutil) -lxkbcommon
XCBINC   = $(shell pkg-config --cflags xcb-icccm xcb-randr xcb-keysyms xcb-xinerama xcb-cursor xcb-renderutil)

# Built-in XRender compositor, comment if you don't want it
# All compositor I/O goes through XCB — no Xlib compositor libs needed
COMPOSITORLIBS  = -lGL -lEGL -lxcb -lxcb-render -lxcb-present -lxcb-composite -lxcb-damage -lxcb-xfixes -lxcb-shape -lxcb-render-util
COMPOSITORFLAGS = -DCOMPOSITOR

# PangoCairo (replaces Xft/freetype for text rendering)
PANGOLIBS = $(shell pkg-config --libs pangocairo)
PANGOINC  = $(shell pkg-config --cflags pangocairo)
MANPREFIX = ${PREFIX}/man

# includes and libs
INCS = -I. -Isrc -Ithird_party ${PANGOINC} ${SNIINC} ${XCBINC}
LIBS = ${XINERAMALIBS} ${RANDRLIBS} ${XSSLIBS} ${PANGOLIBS} ${SNILIBS} ${BACKEND_COMPOSITORLIBS} ${XCBLIBS}

# Backend selection: X11 is the only fully-implemented backend.
# Set BACKEND=wayland on the command line to compile a wayland stub build.
BACKEND ?= X11

ifeq ($(BACKEND),X11)
BACKEND_XINERAMAFLAGS = ${XINERAMAFLAGS}
BACKEND_RANDRFLAGS    = ${RANDRFLAGS}
BACKEND_XSSFLAGS      = ${XSSFLAGS}
BACKEND_SNIFLAGS      = ${SNIFLAGS}
BACKEND_COMPOSITORFLAGS = ${COMPOSITORFLAGS}
BACKEND_COMPOSITORLIBS  = ${COMPOSITORLIBS}
else
BACKEND_XINERAMAFLAGS =
BACKEND_RANDRFLAGS    =
BACKEND_XSSFLAGS      =
BACKEND_SNIFLAGS      =
# Non-X11 builds still define COMPOSITOR: the compositor API is provided
# by compositor_none.c (all no-ops) instead of the X11 EGL/XRender files,
# keeping every call site identical across backends. No compositor libs.
BACKEND_COMPOSITORFLAGS = -DCOMPOSITOR
BACKEND_COMPOSITORLIBS  =
endif

# flags
CPPFLAGS = -D_DEFAULT_SOURCE -D_BSD_SOURCE -D_XOPEN_SOURCE=700L -DVERSION=\"${VERSION}\" -DBACKEND_${BACKEND} ${BACKEND_XINERAMAFLAGS} ${BACKEND_RANDRFLAGS} ${BACKEND_XSSFLAGS} ${BACKEND_SNIFLAGS} ${BACKEND_COMPOSITORFLAGS}
# FreeBSD: Ensure BSD extensions (CMSG_*, etc.) remain visible with _XOPEN_SOURCE
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),FreeBSD)
CPPFLAGS += -D__BSD_VISIBLE
endif
# Uncomment to enable debug logging (icon rendering, etc.):
#CPPFLAGS += -DAWM_DEBUG
#CFLAGS   = -g -std=c99 -pedantic -Wall -O0 ${INCS} ${CPPFLAGS}
# -Wno-c2y-extensions: GLib headers use __COUNTER__ in G_LIKELY/G_UNLIKELY
# (optimised builds); clang -std=c11 -pedantic -Werror otherwise errors in
# system headers. -Wno-unknown-warning-option first: older clang without
# -Wc2y-extensions must not error on the unknown flag.
CFLAGS   = -g3 -std=c11 -pedantic -Werror -Wall -Wno-deprecated-declarations -Wno-unknown-warning-option -Wno-c2y-extensions -Os ${INCS} ${CPPFLAGS}
LDFLAGS  = ${LIBS}

# Solaris
#CFLAGS = -fast ${INCS} -DVERSION=\"${VERSION}\"
#LDFLAGS = ${LIBS}

# compiler and linker
CC = clang
