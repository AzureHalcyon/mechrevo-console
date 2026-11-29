# SPDX-License-Identifier: GPL-2.0-only
# mechrevo-console — Linux replacement for the MECHREVO 电竞控制台
#
#   src/     userspace C (root service, CLI, session helper, GTK4 panel, fnkey)
#   kernel/  DKMS module exposing /dev/uniwill-ec + hwmon fan/temp sensors
#   data/    system integration: systemd units, D-Bus policy, polkit action,
#            desktop entries, modules-load.d, hicolor icons
#   docs/    architecture, EC register map, install and troubleshooting notes
#
# Everything is built into build/; `make install` (as root) copies the
# binaries and the data/ files into their FHS locations.
#
# Useful overrides: PREFIX=/usr  BUILD=/tmp/out  DESTDIR=/tmp/stage

CC       ?= cc
CFLAGS   ?= -O2 -g
CFLAGS   += -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
            -Wshadow -Wformat=2 -Wstrict-prototypes $(WERROR)
FFMPEG   ?= ffmpeg

PREFIX   ?= /usr/local
BINDIR   ?= $(PREFIX)/bin
SBINDIR  ?= $(PREFIX)/sbin
BUILD    ?= build

# System integration targets (all honour DESTDIR for staged installs)
SYSTEMD_SYSTEM_DIR ?= /etc/systemd/system
SYSTEMD_USER_DIR   ?= /usr/lib/systemd/user
DBUS_SYSTEM_DIR    ?= /etc/dbus-1/system.d
POLKIT_ACTION_DIR  ?= /usr/share/polkit-1/actions
APPLICATIONS_DIR   ?= /usr/share/applications
AUTOSTART_DIR      ?= /etc/xdg/autostart
MODULES_LOAD_DIR   ?= /etc/modules-load.d
UDEV_DIR           ?= /etc/udev/rules.d
ICON_DIR           ?= /usr/share/icons/hicolor

# DKMS module
DKMS_NAME    := uniwill-ec
DKMS_VERSION := 1.1
DKMS_SRC     ?= /usr/src/$(DKMS_NAME)-$(DKMS_VERSION)

PKGS_POLKIT := polkit-gobject-1
PKGS_PANEL  := gtk4 gio-2.0 x11 xrandr
PKGS_SESS   := gio-2.0 x11 xrandr
PKGS_FNKEY  := gio-2.0 x11 xi xrandr

BINARIES := mechrevo-ectl mechrevo-ctl mechrevo-session mechrevo-panel mechrevo-fnkey
OUT      := $(addprefix $(BUILD)/,$(BINARIES))

PANEL_SRC := src/panel.c src/page_perf.c src/page_general.c src/page_light.c \
             src/page_battery.c src/page_display.c src/page_info.c \
             src/session.c src/gpu.c src/sysmon.c src/tray.c src/tphid.c
PANEL_HDR := src/ui.h src/session.h src/gpu.h src/sysmon.h src/tray.h src/tphid.h

ICON_SIZES := 24x24 48x48 256x256

all: $(OUT)

$(BUILD):
	mkdir -p $@

$(BUILD)/mechrevo-ectl: src/ectl.c src/ec.c src/ec.h src/kblight.c src/kblight.h | $(BUILD)
	$(CC) $(CFLAGS) $(shell pkg-config --cflags $(PKGS_POLKIT)) -o $@ \
		src/ectl.c src/ec.c src/kblight.c -lsystemd -ludev \
		$(shell pkg-config --libs $(PKGS_POLKIT))

$(BUILD)/mechrevo-ctl: src/ctl.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ src/ctl.c -lsystemd

$(BUILD)/mechrevo-panel: $(PANEL_SRC) $(PANEL_HDR) | $(BUILD)
	$(CC) $(CFLAGS) $(shell pkg-config --cflags $(PKGS_PANEL)) -o $@ \
		$(PANEL_SRC) $(shell pkg-config --libs $(PKGS_PANEL)) \
		-lsystemd -lXtst -lm -ldl

$(BUILD)/mechrevo-fnkey: src/fnkey.c src/session.c src/session.h src/tphid.c src/tphid.h | $(BUILD)
	$(CC) $(CFLAGS) $(shell pkg-config --cflags $(PKGS_FNKEY)) -o $@ \
		src/fnkey.c src/session.c src/tphid.c $(shell pkg-config --libs $(PKGS_FNKEY)) \
		-lsystemd -lXtst -lm

$(BUILD)/mechrevo-session: src/mechrevo-session.c src/session.c src/session.h src/tphid.c src/tphid.h | $(BUILD)
	$(CC) $(CFLAGS) $(shell pkg-config --cflags $(PKGS_SESS)) -o $@ \
		src/mechrevo-session.c src/session.c src/tphid.c $(shell pkg-config --libs $(PKGS_SESS)) \
		-lsystemd -lXtst -lm

# Rebuild from scratch with warnings as errors.
check:
	$(MAKE) clean
	$(MAKE) WERROR=-Werror all
	@echo "check: clean build with -Werror passed"

install: all
	install -D -m 0755 $(BUILD)/mechrevo-ectl $(DESTDIR)$(SBINDIR)/mechrevo-ectl
	install -D -m 0755 $(BUILD)/mechrevo-ctl $(DESTDIR)$(BINDIR)/mechrevo-ctl
	install -D -m 0755 $(BUILD)/mechrevo-session $(DESTDIR)$(BINDIR)/mechrevo-session
	install -D -m 0755 $(BUILD)/mechrevo-panel $(DESTDIR)$(BINDIR)/mechrevo-panel
	install -D -m 0755 $(BUILD)/mechrevo-fnkey $(DESTDIR)$(BINDIR)/mechrevo-fnkey
	install -D -m 0644 data/systemd/system/mechrevo-ectl.service \
		$(DESTDIR)$(SYSTEMD_SYSTEM_DIR)/mechrevo-ectl.service
	install -D -m 0644 data/systemd/user/mechrevo-fnkey.service \
		$(DESTDIR)$(SYSTEMD_USER_DIR)/mechrevo-fnkey.service
	install -D -m 0644 data/dbus/io.github.azurehalcyon.Mechrevo.conf \
		$(DESTDIR)$(DBUS_SYSTEM_DIR)/io.github.azurehalcyon.Mechrevo.conf
	install -D -m 0644 data/polkit/io.github.azurehalcyon.Mechrevo.policy \
		$(DESTDIR)$(POLKIT_ACTION_DIR)/io.github.azurehalcyon.Mechrevo.policy
	install -D -m 0644 data/applications/mechrevo-panel.desktop \
		$(DESTDIR)$(APPLICATIONS_DIR)/mechrevo-panel.desktop
	install -D -m 0644 data/autostart/mechrevo-panel.desktop \
		$(DESTDIR)$(AUTOSTART_DIR)/mechrevo-panel.desktop
	install -D -m 0644 data/modules-load/uniwill-ec.conf \
		$(DESTDIR)$(MODULES_LOAD_DIR)/uniwill-ec.conf
	install -D -m 0644 data/udev/60-mechrevo-touchpad.rules \
		$(DESTDIR)$(UDEV_DIR)/60-mechrevo-touchpad.rules
	for size in $(ICON_SIZES); do \
		for png in data/icons/hicolor/$$size/apps/*.png; do \
			install -D -m 0644 $$png $(DESTDIR)$(ICON_DIR)/$$size/apps/$$(basename $$png); \
		done; \
	done
	@if [ -z "$(DESTDIR)" ]; then \
		command -v gtk-update-icon-cache >/dev/null && \
			gtk-update-icon-cache -f -t $(ICON_DIR) >/dev/null || true; \
		command -v update-desktop-database >/dev/null && \
			update-desktop-database -q $(APPLICATIONS_DIR) || true; \
		command -v systemctl >/dev/null && systemctl daemon-reload || true; \
		command -v udevadm >/dev/null && udevadm control --reload && \
			udevadm trigger --subsystem-match=hidraw || true; \
		command -v depmod >/dev/null && depmod -a || true; \
		echo "Installed. Next: install the kernel module (make dkms-install),"; \
		echo "then: systemctl enable --now mechrevo-ectl, and restart your session"; \
		echo "so mechrevo-fnkey (user unit) and the autostart entry are picked up."; \
	fi

uninstall:
	rm -f $(DESTDIR)$(SBINDIR)/mechrevo-ectl
	rm -f $(DESTDIR)$(BINDIR)/mechrevo-ctl $(DESTDIR)$(BINDIR)/mechrevo-session
	rm -f $(DESTDIR)$(BINDIR)/mechrevo-panel $(DESTDIR)$(BINDIR)/mechrevo-fnkey
	rm -f $(DESTDIR)$(SYSTEMD_SYSTEM_DIR)/mechrevo-ectl.service
	rm -f $(DESTDIR)$(SYSTEMD_USER_DIR)/mechrevo-fnkey.service
	rm -f $(DESTDIR)$(DBUS_SYSTEM_DIR)/io.github.azurehalcyon.Mechrevo.conf
	rm -f $(DESTDIR)$(POLKIT_ACTION_DIR)/io.github.azurehalcyon.Mechrevo.policy
	rm -f $(DESTDIR)$(APPLICATIONS_DIR)/mechrevo-panel.desktop
	rm -f $(DESTDIR)$(AUTOSTART_DIR)/mechrevo-panel.desktop
	rm -f $(DESTDIR)$(ICON_DIR)/*/apps/mechrevo*.png
	@if [ -z "$(DESTDIR)" ]; then \
		gtk-update-icon-cache -f -t $(ICON_DIR) >/dev/null 2>&1 || true; \
		update-desktop-database -q $(APPLICATIONS_DIR) 2>/dev/null || true; \
		systemctl daemon-reload 2>/dev/null || true; \
	fi

# Re-render the committed PNGs from the SVG sources (needs ffmpeg + librsvg).
icons:
	$(FFMPEG) -y -loglevel error -i data/icons/src/mechrevo.svg -vf scale=256:256 -frames:v 1 data/icons/hicolor/256x256/apps/mechrevo.png
	$(FFMPEG) -y -loglevel error -i data/icons/src/mechrevo.svg -vf scale=48:48 -frames:v 1 data/icons/hicolor/48x48/apps/mechrevo.png
	$(FFMPEG) -y -loglevel error -i data/icons/src/mechrevo-24.svg -vf scale=24:24 -frames:v 1 data/icons/hicolor/24x24/apps/mechrevo.png
	for mode in office balanced turbo; do \
		$(FFMPEG) -y -loglevel error -i data/icons/src/mechrevo-mode-$$mode.svg \
			-vf scale=24:24 -frames:v 1 data/icons/hicolor/24x24/apps/mechrevo-mode-$$mode.png; \
	done

# kernel/uniwill_ec.c -> /usr/src/uniwill-ec-1.1 + dkms build/install (root).
dkms-install:
	install -D -m 0644 kernel/uniwill_ec.c $(DKMS_SRC)/uniwill_ec.c
	install -D -m 0644 kernel/Makefile $(DKMS_SRC)/Makefile
	install -D -m 0644 kernel/dkms.conf $(DKMS_SRC)/dkms.conf
	dkms remove -m $(DKMS_NAME) -v $(DKMS_VERSION) --all 2>/dev/null || true
	dkms add -m $(DKMS_NAME) -v $(DKMS_VERSION)
	dkms build -m $(DKMS_NAME) -v $(DKMS_VERSION)
	dkms install -m $(DKMS_NAME) -v $(DKMS_VERSION) --force
	depmod -a
	@echo "Module installed. Load it with: modprobe uniwill_ec"

dkms-uninstall:
	dkms remove -m $(DKMS_NAME) -v $(DKMS_VERSION) --all 2>/dev/null || true
	rm -rf $(DKMS_SRC)

clean:
	rm -rf $(BUILD)
	$(MAKE) -C kernel clean 2>/dev/null || true

help:
	@echo "all            build the five binaries into $(BUILD)/"
	@echo "check          clean rebuild with -Werror"
	@echo "install        install binaries + data/ (root; honours DESTDIR/PREFIX)"
	@echo "uninstall      remove installed files"
	@echo "icons          regenerate hicolor PNGs from data/icons/src/*.svg"
	@echo "dkms-install   install/rebuild the uniwill-ec DKMS module (root)"
	@echo "dkms-uninstall remove the DKMS module and /usr/src copy"
	@echo "clean          remove build output and in-tree kernel objects"

.PHONY: all check install uninstall icons dkms-install dkms-uninstall clean help
