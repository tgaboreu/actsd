# ---------------------------------------------------------------
# actsd Makefile
# V.22bis Software Modem / NIST ACTS Time Service Daemon
#
# Copyright (C) 2026 Gabor Temesi <info@tgabor.eu>
# SPDX-License-Identifier: GPL-3.0-or-later
# ---------------------------------------------------------------

#
# Build dependencies:
#   spandsp  : apt install libspandsp-dev   / dnf install spandsp-devel
#   Sofia-SIP: apt install libsofia-sip-ua-dev / dnf install sofia-sip-devel
#
# Usage:
#   make
#   make install          Install binary + sample config
#   make install-service  Install binary + config + systemd unit
#   make clean
#   make uninstall
#

# ---------------------------------------------------------------
# SIP stack — Sofia-SIP (pkg-config sofia-sip-ua)
# ---------------------------------------------------------------
PKG_CONFIG   ?= pkg-config
SOFIA_CFLAGS != $(PKG_CONFIG) --cflags sofia-sip-ua 2>/dev/null || true
SOFIA_LIBS   != $(PKG_CONFIG) --libs   sofia-sip-ua 2>/dev/null || echo "-lsofia-sip-ua"

# Without pkg-config: the headers are in a versioned directory,
# e.g. /usr/include/sofia-sip-1.12 (Debian) or sofia-sip-1.13
SOFIA_SEARCH ?= /usr/include /usr/local/include
ifeq ($(strip $(SOFIA_CFLAGS)),)
SOFIA_CFLAGS := $(addprefix -I,$(lastword $(sort $(wildcard $(addsuffix /sofia-sip-1.*,$(SOFIA_SEARCH))))))
endif

# ---------------------------------------------------------------
# spandsp — prefer pkg-config, fall back to -lspandsp
# ---------------------------------------------------------------
SPANDSP_CFLAGS != $(PKG_CONFIG) --cflags spandsp 2>/dev/null || true
SPANDSP_LIBS   != $(PKG_CONFIG) --libs   spandsp 2>/dev/null || echo "-lspandsp"

# ---------------------------------------------------------------
# Install paths
# ---------------------------------------------------------------
PREFIX      = /usr/local
BINDIR      = $(PREFIX)/sbin
UNITDIR     = /etc/systemd/system
CONFDIR     = /etc/actsd
LOGDIR      = /var/log/actsd
LOGROTDIR   = /etc/logrotate.d

# ---------------------------------------------------------------
# Unprivileged service identity
# Created automatically by 'make install'
# ---------------------------------------------------------------
ACTSD_USER  = actsd
ACTSD_GROUP = actsd

# ---------------------------------------------------------------
# Build target
# ---------------------------------------------------------------
TARGET = actsd

# ---------------------------------------------------------------
# Compiler
# ---------------------------------------------------------------
CC = gcc

# ---------------------------------------------------------------
# Security hardening flags
#
#   -fstack-protector-strong
#       Emit stack canaries for functions that have local buffers
#       or take the address of a local variable.  Detects stack
#       smashing at runtime before a corrupted return address is
#       used.
#
#   -D_FORTIFY_SOURCE=2
#       Enables glibc compile-time and runtime bounds checking on
#       memcpy, strcpy, sprintf, etc.  Requires -O1 or higher.
#       Redundant calls become no-ops; unsafe calls abort().
#
#   -fPIE
#       Compile as position-independent code so the final binary
#       can be linked as a PIE.  Required for ASLR on Linux.
#
#   -Wformat=2
#       Stricter format string checking — warns on non-literal
#       format strings and on format/argument type mismatches.
#
#   -Wformat-security
#       Subset of -Wformat=2: warns specifically on format strings
#       that could be a security risk (e.g. printf(user_string)).
# ---------------------------------------------------------------
HARDENING_CFLAGS = \
    -fstack-protector-strong \
    -D_FORTIFY_SOURCE=2 \
    -fPIE \
    -Wformat=2 \
    -Wformat-security

# ---------------------------------------------------------------
# Security hardening linker flags
#
#   -pie
#       Link as a Position-Independent Executable.  Combined with
#       -fPIE, allows the kernel to load the binary at a random
#       base address (ASLR).
#
#   -Wl,-z,relro
#       Mark ELF sections that should be read-only after dynamic
#       linking as read-only (RELRO).  Makes GOT entries and other
#       metadata harder to overwrite.
#
#   -Wl,-z,now
#       Resolve all dynamic symbols at load time rather than
#       lazily.  Combined with RELRO, the entire GOT is made
#       read-only after startup (full RELRO).
# ---------------------------------------------------------------
HARDENING_LDFLAGS = \
    -pie \
    -Wl,-z,relro \
    -Wl,-z,now

# ---------------------------------------------------------------
# Combined CFLAGS and LDFLAGS
# ---------------------------------------------------------------
CFLAGS  = -Wall -Wextra -O2 -g \
           $(SOFIA_CFLAGS) \
           $(SPANDSP_CFLAGS) \
           $(HARDENING_CFLAGS)

LDFLAGS  = $(SOFIA_LIBS) \
            $(SPANDSP_LIBS) \
            -lpthread -lm \
            $(HARDENING_LDFLAGS)

# ---------------------------------------------------------------
# Phony targets
# ---------------------------------------------------------------
.PHONY: all check clean install install-service uninstall check-deps \
        create-user hardening-check

# ---------------------------------------------------------------
# Default target
# ---------------------------------------------------------------
all: check-deps $(TARGET)

# ---------------------------------------------------------------
# Compile
# ---------------------------------------------------------------
$(TARGET): actsd.c sip.c sip.h sdnotify.h
	$(CC) $(CFLAGS) -o $@ actsd.c sip.c $(LDFLAGS)
	@echo ""
	@echo "Build successful: $(TARGET)"
	@echo "Install with:     make install"
	@echo "Install service:  make install-service"

# ---------------------------------------------------------------
# Dependency checks
# ---------------------------------------------------------------
check-deps:
	@echo "Checking dependencies..."
	@echo '#include <sofia-sip/nua.h>' | $(CC) $(SOFIA_CFLAGS) -E -x c - >/dev/null 2>&1 || { \
		echo "ERROR: Sofia-SIP headers not found."; \
		echo "  Debian/Ubuntu : apt install libsofia-sip-ua-dev"; \
		echo "  Fedora        : dnf install sofia-sip-devel"; \
		echo "  Arch          : pacman -S sofia-sip"; \
		exit 1; }
	@echo '#include <spandsp.h>' | $(CC) $(SPANDSP_CFLAGS) -E -x c - >/dev/null 2>&1 || { \
		echo "ERROR: spandsp headers not found (libspandsp-dev / spandsp-devel)."; \
		exit 1; }
	@echo "Dependencies OK"

# ---------------------------------------------------------------
# Hardening verification
#
# Run after build to confirm all mitigations are present in the
# compiled binary.  Requires checksec (apt install checksec).
# ---------------------------------------------------------------
hardening-check: $(TARGET)
	@echo "Checking binary hardening..."
	@if command -v checksec >/dev/null 2>&1; then \
		checksec --file=$(TARGET); \
	else \
		echo "checksec not found — checking manually with readelf..."; \
		echo ""; \
		echo "PIE:"; \
		readelf -h $(TARGET) | grep "Type:"; \
		echo ""; \
		echo "Stack canary:"; \
		readelf -s $(TARGET) 2>/dev/null | grep -q __stack_chk_fail \
		    && echo "  FOUND: __stack_chk_fail" \
		    || echo "  NOT FOUND"; \
		echo ""; \
		echo "RELRO:"; \
		readelf -l $(TARGET) | grep -i gnu_relro \
		    && echo "  FOUND" \
		    || echo "  NOT FOUND"; \
		echo ""; \
		echo "FORTIFY_SOURCE:"; \
		readelf -s $(TARGET) 2>/dev/null | grep -q _chk \
		    && echo "  FOUND: _chk symbols present" \
		    || echo "  NOT FOUND (may be optimised out if no eligible calls)"; \
		echo ""; \
		echo "Install checksec for a full report:"; \
		echo "  apt install checksec"; \
	fi

# ---------------------------------------------------------------
# Create dedicated system user and group
#
# The actsd user:
#   - Is a system account (UID < 1000, no aging)
#   - Has no login shell (/usr/sbin/nologin)
#   - Has no home directory
#   - Belongs only to its own group
#
# The systemd unit runs as this user, so any exploitable bug in
# actsd cannot affect files or processes outside its permissions.
# ---------------------------------------------------------------
create-user:
	@echo "Creating system user/group..."
	@if ! getent group $(ACTSD_GROUP) > /dev/null 2>&1; then \
		groupadd --system $(ACTSD_GROUP); \
		echo "  Created group : $(ACTSD_GROUP)"; \
	else \
		echo "  Group exists  : $(ACTSD_GROUP)"; \
	fi
	@if ! getent passwd $(ACTSD_USER) > /dev/null 2>&1; then \
		useradd \
		    --system \
		    --gid $(ACTSD_GROUP) \
		    --no-create-home \
		    --home-dir /nonexistent \
		    --shell /usr/sbin/nologin \
		    --comment "ACTS Time Service Daemon" \
		    $(ACTSD_USER); \
		echo "  Created user  : $(ACTSD_USER)"; \
	else \
		echo "  User exists   : $(ACTSD_USER)"; \
	fi

# ---------------------------------------------------------------
# Install binary, config, logs, logrotate
# ---------------------------------------------------------------
install: $(TARGET) create-user
	@echo ""
	@echo "Installing actsd..."

	@echo "  Installing binary..."
	install -D -m 755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)

	@echo "  Creating log directory..."
	install -d -m 750 -o $(ACTSD_USER) -g $(ACTSD_GROUP) \
	    $(DESTDIR)$(LOGDIR)
	@# log files left by a run as another user (e.g. root) would stop the service
	chown -R $(ACTSD_USER):$(ACTSD_GROUP) $(DESTDIR)$(LOGDIR)

	@echo "  Creating config directory..."
	install -d -m 755 $(DESTDIR)$(CONFDIR)

	@echo "  Installing configuration..."
	@if [ ! -f $(DESTDIR)$(CONFDIR)/actsd.conf ]; then \
		install -m 640 -o root -g $(ACTSD_GROUP) \
		    contrib/actsd.conf.sample \
		    $(DESTDIR)$(CONFDIR)/actsd.conf; \
		echo "  Created : $(DESTDIR)$(CONFDIR)/actsd.conf"; \
		echo "  *** Edit $(DESTDIR)$(CONFDIR)/actsd.conf before starting actsd ***"; \
	else \
		install -m 640 -o root -g $(ACTSD_GROUP) \
		    contrib/actsd.conf.sample \
		    $(DESTDIR)$(CONFDIR)/actsd.conf.sample; \
		echo "  Skipped : $(DESTDIR)$(CONFDIR)/actsd.conf (already exists)"; \
		echo "  Sample  : $(DESTDIR)$(CONFDIR)/actsd.conf.sample"; \
	fi

	@echo "  Installing logrotate configuration..."
	install -D -m 644 contrib/actsd.logrotate \
	    $(DESTDIR)$(LOGROTDIR)/actsd

	@echo ""
	@echo "Installation complete."
	@echo ""
	@echo "  Binary    : $(DESTDIR)$(BINDIR)/$(TARGET)"
	@echo "  Config    : $(DESTDIR)$(CONFDIR)/actsd.conf"
	@echo "  Logs      : $(DESTDIR)$(LOGDIR)/"
	@echo "  Logrotate : $(DESTDIR)$(LOGROTDIR)/actsd"
	@echo "  User      : $(ACTSD_USER):$(ACTSD_GROUP)"
	@echo ""
	@echo "Next steps:"
	@echo "  1. Edit   : $(DESTDIR)$(CONFDIR)/actsd.conf"
	@echo "  2. Install service and start:"
	@echo "             make install-service"
	@echo "  OR"
	@echo "  2. Run standalone:"
	@echo "             actsd --help"

# ---------------------------------------------------------------
# Install systemd service unit
# ---------------------------------------------------------------
install-service: install
	@echo ""
	@echo "Installing systemd unit..."
	install -D -m 644 contrib/actsd.service \
	    $(DESTDIR)$(UNITDIR)/actsd.service
	@echo "  Installed : $(DESTDIR)$(UNITDIR)/actsd.service"
	systemctl daemon-reload
	@echo ""
	@echo "Service installed."
	@echo ""
	@echo "Enable and start:"
	@echo "  systemctl enable --now actsd"
	@echo ""
	@echo "Check status:"
	@echo "  systemctl status actsd"
	@echo ""
	@echo "Follow logs:"
	@echo "  journalctl -fu actsd"
	@echo "  tail -f $(LOGDIR)/connections"
	@echo "  tail -f $(LOGDIR)/messages"

# ---------------------------------------------------------------
# Uninstall
#
# Removes binary, unit, and logrotate.
# Preserves config and logs intentionally — call records and
# configuration are considered operator data.
# Preserves user/group — remove manually if desired.
# ---------------------------------------------------------------
uninstall:
	@echo "Removing actsd..."
	-systemctl stop    actsd 2>/dev/null
	-systemctl disable actsd 2>/dev/null
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)
	rm -f $(DESTDIR)$(UNITDIR)/actsd.service
	rm -f $(DESTDIR)$(LOGROTDIR)/actsd
	-systemctl daemon-reload 2>/dev/null
	@echo ""
	@echo "Uninstall complete."
	@echo ""
	@echo "The following are preserved and must be removed manually:"
	@echo ""
	@echo "  Configuration:"
	@echo "    rm -rf $(DESTDIR)$(CONFDIR)"
	@echo ""
	@echo "  Logs:"
	@echo "    rm -rf $(DESTDIR)$(LOGDIR)"
	@echo ""
	@echo "  Service user/group:"
	@echo "    userdel  $(ACTSD_USER)"
	@echo "    groupdel $(ACTSD_GROUP)"

# ---------------------------------------------------------------
# Tests: an end-to-end call between actsd and actsc on loopback.
# Needs an actsc/actsd binary (ACTSC = path) and write access
# to /var/log/actsd and /var/log/actsc; see tests/call_test.sh.
# ---------------------------------------------------------------
ACTSC ?= ../actsc/actsc

check: $(TARGET)
	tests/call_test.sh ./$(TARGET) $(ACTSC)
	tests/boot_test.sh ./$(TARGET)

# ---------------------------------------------------------------
# Clean build artefacts
# ---------------------------------------------------------------
clean:
	rm -f $(TARGET)
	@echo "Cleaned"
