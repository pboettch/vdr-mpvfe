# SPDX-License-Identifier: GPL-2.0-or-later
#
# Makefile for the mpvfe VDR plugin, after VDR's plugin template
# (uses the installed vdr.pc, e.g. from the vdr-dev package):
#   make            builds libvdr-mpvfe.so
#   make install    installs it into VDR's plugin directory
# Objects go to build/ (BUILDDIR=...). Shares the OSD encoders with the
# client (../src/core).

PLUGIN = mpvfe

# The version lives in ../VERSION (also read by CMake); builds from git
# name the commit too in the version VDR logs and shows.
VERSION = $(shell cat ../VERSION)
GITVERSION = $(shell git describe --tags --always --dirty 2>/dev/null)
FULLVERSION = $(VERSION)$(if $(filter-out v$(VERSION),$(GITVERSION)), ($(GITVERSION)))

PKG_CONFIG ?= pkg-config
PKGCFG = $(if $(VDRDIR),$(shell $(PKG_CONFIG) --variable=$(1) $(VDRDIR)/vdr.pc),$(shell PKG_CONFIG_PATH="$$PKG_CONFIG_PATH:../../.." $(PKG_CONFIG) --variable=$(1) vdr))
LIBDIR = $(call PKGCFG,libdir)
PLGCFG = $(call PKGCFG,plgcfg)

export CFLAGS   = $(call PKGCFG,cflags)
export CXXFLAGS = $(call PKGCFG,cxxflags)

APIVERSION = $(call PKGCFG,apiversion)

# Without pkg-config or vdr.pc every value above is empty, and the plugin
# was built anyway and installed as /libvdr-mpvfe.so. (isolated package
# builds without pkg-config: sbuild, debspawn).
ifeq ($(filter clean,$(MAKECMDGOALS)),)
ifeq ($(APIVERSION),)
$(error VDR's pkg-config data not found: install pkg-config and vdr-dev, or set VDRDIR to the VDR source directory)
endif
endif

-include $(PLGCFG)

SOFILE = libvdr-$(PLUGIN).so
BUILDDIR ?= build

CORE = ../src/core
INCLUDES += -I$(CORE)
DEFINES += -DPLUGIN_NAME_I18N='"$(PLUGIN)"' -DMPVFE_VERSION='"$(FULLVERSION)"' -DMPVFE_RELEASE='"$(VERSION)"'
CXXFLAGS += -std=gnu++17 -Wall -Wextra -Wno-unused-parameter
# A shared object; VDR's Make.config usually has -fPIC, but not always.
CXXFLAGS += -fPIC

SRCS = mpvfe.cpp device.cpp server.cpp osd.cpp clock.cpp
CORE_SRCS = $(CORE)/rle.cpp $(CORE)/osd_command.cpp $(CORE)/quantize.cpp
OBJS = $(SRCS:%.cpp=$(BUILDDIR)/%.o) $(CORE_SRCS:$(CORE)/%.cpp=$(BUILDDIR)/core/%.o)

all: $(SOFILE)

$(BUILDDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	@echo CXX $@
	$(Q)$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $(DEFINES) $(INCLUDES) -o $@ $<

$(BUILDDIR)/core/%.o: $(CORE)/%.cpp
	@mkdir -p $(dir $@)
	@echo CXX $@
	$(Q)$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $(DEFINES) $(INCLUDES) -o $@ $<

-include $(OBJS:.o=.d)

$(SOFILE): $(OBJS)
	@echo LD $@
	$(Q)$(CXX) $(CXXFLAGS) $(LDFLAGS) -shared $(OBJS) -o $@

install-lib: $(SOFILE)
	install -D $(SOFILE) $(DESTDIR)$(LIBDIR)/libvdr-$(PLUGIN).so.$(APIVERSION)

install: install-lib

clean:
	@-rm -rf $(BUILDDIR) $(SOFILE)

.PHONY: all install install-lib clean
