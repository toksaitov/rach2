# mk/gnu-desktops.mk: the desktops layer of the GNU system
# (vendor/gnu/desktops/Readme.md), one Debian closure of the desktops' package
# lists, and the apps layer (vendor/gnu/apps/Readme.md), programs that their
# vendors publish, each fetched and checked by a recipe of
# vendor/gnu/apps/packages/. Like the rest of the GNU layer both build on a
# Linux host and are not part of `all`; the apps are for x86-64 only.
# GNU_APPS lists the packages of the apps layer the roots get, or is `all`
# for every recipe, and is empty by default. `make gnu-apps` stages the
# packages it names, each behind a stamp of its own, as mk/gnu-agents.mk
# stages the agents' with the same script, fetch_agents.sh -l apps.
# `make gnu-desktops` makes the closure, debian/desktops, of
# desktops/common.list, each desktop's packages.list in sorted order, and the
# Debian list apps/NAME.list of each app GNU_APPS selects that has one.
# desktops.lists records the names of those lists, rewritten only when the
# set changes, so that adding or removing a desktop or an app makes the
# closure again, and no other step. mk/gnu-image.mk installs the closure and
# the apps named here. A root with every app, as the zoom suite's, needs
# their lists too: when GNU_APPS selects fewer than all, GNU_DESKTOPS_ALL_STAMP
# makes the closure with every app's list as debian/desktops-all, and is
# empty otherwise, when debian/desktops is that closure.
GNU_APPS_ALL = $(sort $(patsubst vendor/gnu/apps/packages/%.sh,%,$(wildcard vendor/gnu/apps/packages/*.sh)))
GNU_APPS_ON = $(if $(filter all,$(GNU_APPS)),$(GNU_APPS_ALL),$(sort $(GNU_APPS)))
GNU_APPS_LIST = $(GNU_OUT)/apps.list
GNU_APPS_STAMPS = $(patsubst %,$(GNU_OUT)/apps/%.stamp,$(filter $(GNU_APPS_ALL),$(GNU_APPS_ON)))
GNU_APPS_ALL_STAMPS = $(patsubst %,$(GNU_OUT)/apps/%.stamp,$(GNU_APPS_ALL))
GNU_APPS_STAMP = $(GNU_APPS_LIST) $(GNU_APPS_STAMPS)
# The sources of every package's stamp, besides the package's own recipe.
GNU_APPS_PACKAGE_SOURCES = vendor/gnu/agents/fetch_agents.sh vendor/gnu/arch.sh
# What a root built in the tooling machine depends on for the apps.
GNU_APPS_SOURCES = $(if $(GNU_APPS_ON),$(GNU_APPS_PACKAGE_SOURCES) \
                       $(patsubst %,vendor/gnu/apps/packages/%.sh,$(filter $(GNU_APPS_ALL),$(GNU_APPS_ON))))
GNU_STEP_STAMPS += $(wildcard $(GNU_OUT)/apps/*.stamp)

# $(call GNU_APPS_DEBIAN,NAMES): the Debian lists of the apps NAMES, paths
# relative to vendor/gnu, of those that have one.
GNU_APPS_DEBIAN = $(patsubst vendor/gnu/%,%,$(wildcard $(patsubst %,vendor/gnu/apps/%.list,$(1))))
GNU_DESKTOPS_COMMON = desktops/common.list $(sort $(patsubst vendor/gnu/%,%,$(wildcard vendor/gnu/desktops/*/packages.list)))
GNU_DESKTOPS_LISTS = $(strip $(GNU_DESKTOPS_COMMON) $(call GNU_APPS_DEBIAN,$(GNU_APPS_ON)))
GNU_DESKTOPS_ALL_LISTS = $(strip $(GNU_DESKTOPS_COMMON) $(call GNU_APPS_DEBIAN,$(GNU_APPS_ALL)))
GNU_DESKTOPS_NAMES = $(GNU_OUT)/desktops.lists
GNU_DESKTOPS_ALL_NAMES = $(GNU_OUT)/desktops-all.lists
GNU_DESKTOPS_STAMP = $(GNU_OUT)/desktops.stamp
GNU_DESKTOPS_ALL_STAMP = $(if $(filter-out $(GNU_APPS_ON),$(GNU_APPS_ALL)),$(GNU_OUT)/desktops-all.stamp)
GNU_STEP_STAMPS += $(GNU_DESKTOPS_STAMP) $(GNU_OUT)/desktops-all.stamp
# This file is an input too, since the step's packages left unfollowed are
# here.
GNU_DESKTOPS_TOOLS = vendor/gnu/debian/fetch_debs.sh vendor/gnu/debian/fetch_asset.sh \
                     vendor/gnu/debian/resolve_debs.py vendor/gnu/fetch.sh vendor/gnu/sources-extra.txt \
                     mk/gnu-desktops.mk
GNU_DESKTOPS_SOURCES = $(GNU_DESKTOPS_TOOLS) $(addprefix vendor/gnu/,$(GNU_DESKTOPS_LISTS)) $(GNU_DESKTOPS_NAMES)
GNU_DESKTOPS_ALL_SOURCES = $(GNU_DESKTOPS_TOOLS) $(addprefix vendor/gnu/,$(GNU_DESKTOPS_ALL_LISTS)) \
                           $(GNU_DESKTOPS_ALL_NAMES)

.PHONY: gnu-apps gnu-apps-check gnu-desktops gnu-desktops-check
gnu-apps: $(GNU_APPS_STAMP)
gnu-desktops: $(GNU_DESKTOPS_STAMP)

# The lists below write a temporary named by the shell's process ID, as
# mk/gnu.mk says, and replace the file only when it changes; the phony
# prerequisite runs the comparison at every make.
$(GNU_APPS_LIST): gnu-apps-check
	@for p in $(GNU_APPS_ON); do \
	    [ -f vendor/gnu/apps/packages/$$p.sh ] || { echo "gnu: apps: GNU_APPS names $$p, which has no recipe in vendor/gnu/apps/packages" >&2; exit 1; }; \
	done
	@if [ -n "$(GNU_APPS_ON)" ] && [ "$(ARCH)" != x86_64 ]; then \
	    echo "gnu: apps: the packages are for x86-64 only; build with ARCH=x86_64 or without GNU_APPS" >&2; exit 1; \
	fi
	@mkdir -p $(GNU_OUT)
	@t=$@.$$$$; echo "$(GNU_APPS_ON)" >$$t && \
	    if cmp -s $$t $@; then rm -f $$t; else mv $$t $@; fi

$(GNU_DESKTOPS_NAMES) $(GNU_DESKTOPS_ALL_NAMES): gnu-desktops-check
	@mkdir -p $(GNU_OUT)
	@t=$@.$$$$; printf '%s\n' $(if $(filter $(GNU_DESKTOPS_ALL_NAMES),$@),$(GNU_DESKTOPS_ALL_LISTS),$(GNU_DESKTOPS_LISTS)) >$$t && \
	    if cmp -s $$t $@; then rm -f $$t; else mv $$t $@; fi

$(GNU_OUT)/apps/%.stamp: vendor/gnu/apps/packages/%.sh $(GNU_APPS_PACKAGE_SOURCES) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@
	@$(STEP) -r $(GNU_OUT) -n gnu-apps-$* -t $@ $(STEP_INPUTS) -o apps/$* \
	    -- sh -c 'RACH2_ARCH=$(ARCH) RACH2_GNU_OUT="$$ETUDE_STEP_ROOT" ./vendor/gnu/agents/fetch_agents.sh -l apps $*'
# Steam's stage takes the launcher that checks the data partition.
$(GNU_OUT)/apps/steam.stamp: vendor/gnu/apps/steam/rach2-steam

# The packages both closures leave out, since the root has what each gives:
# the C library's and the kernel's headers, which a -dev package may ask for,
# from the toolchain's sysroot; sed, bwrap, cpp and Perl, which the portal's
# and Xfce's packages ask for, as ports; libmagic with its database, which
# Ristretto asks for, as the port of file; and the terminfo database, Foot's
# entries among them, as the port of ncurses; and the headers, link libraries
# and pkg-config files of zlib, PCRE2, util-linux's libmount, libblkid and
# libuuid, and pkgconf itself, which GLib's -dev packages ask for, as the
# ports of each. dictionaries-common is only the helpers of Debian's
# maintainer scripts, which the image's build does not run; Hunspell reads its
# dictionaries without them. gtk2-engines-murrine draws Greybird's GTK 2
# part, and the root has no GTK 2 program.
GNU_DESKTOPS_UNFOLLOWED = libc6-dev linux-libc-dev sed bubblewrap cpp perl \
                          libmagic1t64 ncurses-term dictionaries-common gtk2-engines-murrine \
                          zlib1g-dev libpcre2-dev libmount-dev libblkid-dev uuid-dev \
                          pkgconf pkgconf-bin

# $(call GNU_DESKTOPS_STEP,LAYER,LISTS): the closure step of LAYER over LISTS,
# from the desktop closure's snapshot, as the video layer's.
GNU_DESKTOPS_STEP = $(GNU_ASSET_STEP) -n gnu-$(1) -t $@ $(STEP_INPUTS) \
    -o debian/$(1) -o work/debian/$(1)/files -o work/debian/$(1)/closure.txt \
    -- sh -c 'RACH2_ARCH=$(ARCH) RACH2_GNU_OUT="$$ETUDE_STEP_ROOT" \
        GNU_DEBIAN_LISTS="$(2)" GNU_DEBIAN_UNFOLLOWED="$(GNU_DESKTOPS_UNFOLLOWED)" \
        ./vendor/gnu/debian/fetch_debs.sh $(1)'

$(GNU_DESKTOPS_STAMP): $(GNU_DESKTOPS_SOURCES) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@
	@$(call GNU_DESKTOPS_STEP,desktops,$(GNU_DESKTOPS_LISTS))

$(GNU_OUT)/desktops-all.stamp: $(GNU_DESKTOPS_ALL_SOURCES) | $(SHA256TOOL) $(ETUDE)
	@rm -f $@
	@$(call GNU_DESKTOPS_STEP,desktops-all,$(GNU_DESKTOPS_ALL_LISTS))

# A layer built in this copy is removed before any of these stamps is built,
# as mk/gnu-image.mk does for the stamps it names.
ifneq ($(GNU_IN_COPY),)
$(GNU_APPS_ALL_STAMPS): gnu-in-copy
endif
