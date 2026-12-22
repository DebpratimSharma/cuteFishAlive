CC      ?= gcc
CXX     ?= g++
SCANNER ?= wayland-scanner
PREFIX  ?= $(HOME)/.local

BUILD_DIR := build
GEN_DIR   := $(BUILD_DIR)/generated

CFLAGS   ?= -O2 -Wall -Wextra -Wpedantic -std=c11
CXXFLAGS ?= -O2 -Wall -Wextra -std=c++20

WAYLAND_PROTOCOLS_DIR := $(shell pkg-config --variable=pkgdatadir wayland-protocols)

PROTO_XDG_SHELL      := $(WAYLAND_PROTOCOLS_DIR)/stable/xdg-shell/xdg-shell.xml
PROTO_XDG_DECOR      := $(WAYLAND_PROTOCOLS_DIR)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
PROTO_XDG_OUTPUT     := $(WAYLAND_PROTOCOLS_DIR)/unstable/xdg-output/xdg-output-unstable-v1.xml
PROTO_VIEWPORTER     := $(WAYLAND_PROTOCOLS_DIR)/stable/viewporter/viewporter.xml
PROTO_FRAC_SCALE     := $(WAYLAND_PROTOCOLS_DIR)/staging/fractional-scale/fractional-scale-v1.xml
PROTO_CF_HINTS       := protocols/cutefish-window-hints-v1.xml

PROTO_NAMES := \
	xdg-shell \
	xdg-decoration-unstable-v1 \
	xdg-output-unstable-v1 \
	viewporter \
	fractional-scale-v1 \
	cutefish-window-hints-v1

PROTO_HEADERS := $(addprefix $(GEN_DIR)/,$(addsuffix -client-protocol.h,$(PROTO_NAMES)))
PROTO_SRCS    := $(addprefix $(GEN_DIR)/,$(addsuffix -protocol.c,$(PROTO_NAMES)))
PROTO_OBJS    := $(addprefix $(GEN_DIR)/,$(addsuffix -protocol.o,$(PROTO_NAMES)))

DAEMON_BIN := $(BUILD_DIR)/cutefish-cornersd
APP_BIN    := $(BUILD_DIR)/cutefish-corners
PATCH_SO   := $(BUILD_DIR)/libcutefish-corners-overview.so
CHECK_BIN  := $(BUILD_DIR)/cutefish-corners-check

DAEMON_OBJS := \
	$(BUILD_DIR)/config.o \
	$(BUILD_DIR)/squircle.o \
	$(BUILD_DIR)/daemon_main.o \
	$(PROTO_OBJS)

DAEMON_LDFLAGS := -lwayland-client -lm

APP_INCLUDES := -I/usr/include/cutefish-toolkit -I/usr/include/cutefish-toolkit-base
APP_LDFLAGS  := -lcutefish-toolkit -lcutefish-toolkit-base -lm

.PHONY: all clean install uninstall

all: $(DAEMON_BIN) $(APP_BIN) $(PATCH_SO) $(CHECK_BIN)

$(BUILD_DIR) $(GEN_DIR):
	@mkdir -p $@

define GEN_PROTO
$(GEN_DIR)/$(1)-client-protocol.h: $(2) | $(GEN_DIR)
	$(SCANNER) client-header $$< $$@

$(GEN_DIR)/$(1)-protocol.c: $(2) | $(GEN_DIR)
	$(SCANNER) private-code $$< $$@
endef

$(eval $(call GEN_PROTO,xdg-shell,$(PROTO_XDG_SHELL)))
$(eval $(call GEN_PROTO,xdg-decoration-unstable-v1,$(PROTO_XDG_DECOR)))
$(eval $(call GEN_PROTO,xdg-output-unstable-v1,$(PROTO_XDG_OUTPUT)))
$(eval $(call GEN_PROTO,viewporter,$(PROTO_VIEWPORTER)))
$(eval $(call GEN_PROTO,fractional-scale-v1,$(PROTO_FRAC_SCALE)))
$(eval $(call GEN_PROTO,cutefish-window-hints-v1,$(PROTO_CF_HINTS)))

$(GEN_DIR)/%-protocol.o: $(GEN_DIR)/%-protocol.c | $(GEN_DIR)
	$(CC) $(CFLAGS) -Wno-pedantic -c $< -o $@

$(BUILD_DIR)/config.o: src/daemon/config.c src/daemon/config.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/squircle.o: src/daemon/squircle.c src/daemon/squircle.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/daemon_main.o: src/daemon/main.c src/daemon/config.h src/daemon/squircle.h $(PROTO_HEADERS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -I$(GEN_DIR) -Isrc/daemon -c $< -o $@

$(DAEMON_BIN): $(DAEMON_OBJS)
	$(CC) $(DAEMON_OBJS) -o $@ $(DAEMON_LDFLAGS)
	strip --strip-unneeded $@

$(APP_BIN): src/app/main.cpp $(BUILD_DIR)/config.o src/daemon/config.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(APP_INCLUDES) -Isrc/daemon src/app/main.cpp $(BUILD_DIR)/config.o -o $@ $(APP_LDFLAGS)
	strip --strip-unneeded $@

$(PATCH_SO): src/patch/overview_patch.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -fPIC -shared $< -o $@
	strip --strip-unneeded $@

$(CHECK_BIN): src/patch/overview_patch.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -DCF_SCAN_TEST_ONLY $< -o $@
	strip --strip-unneeded $@

install: all
	install -Dm755 $(DAEMON_BIN) $(PREFIX)/bin/cutefish-cornersd
	install -Dm755 $(APP_BIN) $(PREFIX)/bin/cutefish-corners
	install -Dm755 src/patch/cutefish-corners-patch $(PREFIX)/bin/cutefish-corners-patch
	install -Dm755 $(CHECK_BIN) $(PREFIX)/lib/cutefish-corners/cutefish-corners-check
	install -Dm644 $(PATCH_SO) $(PREFIX)/lib/cutefish-corners/libcutefish-corners-overview.so
	install -Dm644 data/cutefish-corners.desktop $(PREFIX)/share/applications/cutefish-corners.desktop
	mkdir -p $(HOME)/.config/autostart
	sed 's|@EXEC@|$(PREFIX)/bin/cutefish-cornersd|g' data/cutefish-cornersd.desktop > $(HOME)/.config/autostart/cutefish-cornersd.desktop

uninstall:
	rm -f $(PREFIX)/bin/cutefish-cornersd
	rm -f $(PREFIX)/bin/cutefish-corners
	rm -f $(PREFIX)/bin/cutefish-corners-patch
	rm -rf $(PREFIX)/lib/cutefish-corners
	rm -f $(PREFIX)/share/applications/cutefish-corners.desktop
	rm -f $(HOME)/.config/autostart/cutefish-cornersd.desktop

clean:
	rm -rf $(BUILD_DIR)
