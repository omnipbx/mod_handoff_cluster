include $(top_srcdir)/build/modmake.rulesam
MODNAME=mod_handoff_cluster

# Standalone cluster core (Deterministic High Availability Cluster, libdhac).
# The library is looked up at HANDOFF_LIBDHAC (a source-tree copy by default);
# override on the make command line, e.g.:
#   make HANDOFF_LIBDHAC=/usr        # installed libdhac-dev / libdhac1
# NOTE: no pkg-config and no ifeq here -- automake rejects '--libs' inside
# _LIBADD and GNU-make ifeq/endif inside Makefile.am. No -Wl,-rpath either:
# the package build must resolve libdhac.so.1 via the loader paths
# (the module package Depends on libdhac1).
HANDOFF_LIBDHAC = /home/error/tmp/libdhac

mod_LTLIBRARIES = mod_handoff_cluster.la
# Migration 5b-2: the cluster core now lives in libdhac; the removed files
# (hc_pulse/hc_crypto/hc_waterfill/hc_membership/hc_handshake/hc_roles/
# hc_markers) are no longer compiled. hc_pulse.h stays as a type header.
mod_handoff_cluster_la_SOURCES = mod_handoff_cluster.c \
	mod_handoff_cluster.h \
	hc_config.c \
	hc_dhac.c hc_dhac.h \
	hc_api.c \
	hc_maint.c \
	hc_quarantine.c \
	hc_events.c \
	hc_transport.c \
	hc_takeover.c \
	hc_state_action.c \
	hc_pulse.h

# -std=gnu99: zstr/strdup and designated initializers; FreeSWITCH's -Werror
# may flag pedantic/format-truncation on newer gcc, relax those two only.
mod_handoff_cluster_la_CFLAGS  = $(AM_CFLAGS) -std=gnu99 -D_GNU_SOURCE \
	-Wno-error=pedantic -Wno-error=format-truncation -I. \
	-I$(HANDOFF_LIBDHAC)/include
mod_handoff_cluster_la_LIBADD  = $(switch_builddir)/libfreeswitch.la \
	-L$(HANDOFF_LIBDHAC) -ldhac
mod_handoff_cluster_la_LDFLAGS = -avoid-version -module -no-undefined -shared

EXTRA_DIST = conf/handoff_cluster.conf.xml build.sh

confdir=$(sysconfdir)/freeswitch/autoload_configs

install-data-local:
	$(INSTALL) -d $(DESTDIR)$(confdir)
	$(INSTALL) -m 644 $(srcdir)/conf/handoff_cluster.conf.xml $(DESTDIR)$(confdir)
