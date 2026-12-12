# The drivers as DKMS modules for Armbian's own kernel (current or edge, rockchip64), with
# the overlays, udev rule and blacklist, as a package. On the board, with git, dkms,
# device-tree-compiler and the headers:
#
#   sudo make install     # builds the package and installs it; reboot after, for the overlays
#   sudo make uninstall
#   make deb              # out/orangepi5pro-vendor-drivers_<version>_all.deb
#   sudo make install RGA_DEBUG_FS=1   # keeps RGA's debugfs, which can reset a core mid-job
#
# A commit builds the same package everywhere: versions and times are git's.

NAME := orangepi5pro-vendor-drivers
PACKAGES := rk-vcodec rga3 rknpu
ifndef VERSION
VERSION := $(shell tools/version.sh)
endif
# dpkg-deb's file times; xz's output depends on its threads.
ifndef SOURCE_DATE_EPOCH
SOURCE_DATE_EPOCH := $(shell git -c safe.directory='$(CURDIR)' log -1 --format=%ct 2> /dev/null)
endif
ifneq ($(SOURCE_DATE_EPOCH),)
export SOURCE_DATE_EPOCH
endif
export DPKG_DEB_THREADS_MAX := 1
OUT ?= out
src := $(abspath $(OUT))/src
root := $(abspath $(OUT))/deb
deb := $(abspath $(OUT))/$(NAME)_$(VERSION)_all.deb
dtbos := $(patsubst dkms/overlays/%.dts,$(OUT)/dtbo/%.dtbo,$(wildcard dkms/overlays/*.dts))
overlays := $(notdir $(basename $(dtbos)))
# Overlays earlier versions installed: dpkg deletes their .dtbo, the maintainer scripts
# their name in user_overlays.
retired := rk3588s-orangepi-5-pro-npu
# dkms/'s placeholders, and the user_overlays function in the maintainer scripts.
fill = sed -e 's/@VERSION@/$(VERSION)/' -e 's/@PACKAGES@/$(PACKAGES)/' \
	-e 's/@OVERLAYS@/$(overlays)/' -e 's/@RETIRED@/$(retired)/' \
	-e '/^@USER_OVERLAYS@$$/{r dkms/debian/user-overlays.sh' -e 'd' -e '}'

.PHONY: all src deb install uninstall

all: src $(dtbos)

# Each package's sources: the driver without its KUnit tests, and opi5_version.c, which
# stamps the module with the version. Modes are set, as a Windows bind mount has none.
src:
	rm -rf $(src)
	mkdir -p $(src)
	cp -R $(addprefix drivers/,$(PACKAGES)) $(src)
	rm -f $(src)/*/*_kunit.c
	$(foreach p,$(PACKAGES),\
		cp dkms/opi5_version.c $(src)/$(p)/ && \
		echo '#define OPI5_VERSION "$(VERSION)"' > $(src)/$(p)/opi5_version.h &&) true
ifeq ($(RGA_DEBUG_FS),1)
	echo 'RGA_DEBUG_FS := 1' > $(src)/rga3/debugfs.mk
endif
	find $(src) -type f -exec chmod 644 {} +

$(OUT)/dtbo/%.dtbo: dkms/overlays/%.dts FORCE
	@mkdir -p $(@D)
	cpp -nostdinc -undef -P -x assembler-with-cpp $< -o $(@:.dtbo=.dts)
	dtc -q -@ -I dts -O dtb -o $@ $(@:.dtbo=.dts)

FORCE:

deb: src $(dtbos)
	rm -rf $(root)
	$(foreach p,$(PACKAGES),\
		install -d $(root)/usr/src/$(p)-$(VERSION) && \
		cp -R $(src)/$(p)/. $(root)/usr/src/$(p)-$(VERSION)/ && \
		$(fill) -e 's/@PACKAGE@/$(p)/' -e 's/@MODULE@/$(subst -,_,$(p))/' dkms/dkms.conf.in > $(root)/usr/src/$(p)-$(VERSION)/dkms.conf &&) true
	install -D -m 644 dkms/60-rockchip-vendor.rules $(root)/usr/lib/udev/rules.d/60-rockchip-vendor.rules
	install -D -m 644 dkms/modprobe.conf $(root)/usr/lib/modprobe.d/$(NAME).conf
	install -d $(root)/usr/lib/$(NAME)
	$(fill) dkms/check.in > $(root)/usr/lib/$(NAME)/check
	chmod 755 $(root)/usr/lib/$(NAME)/check
	install -D -m 755 dkms/kernel-hook $(root)/etc/kernel/postinst.d/zz-$(NAME)
	install -D -m 755 dkms/kernel-hook $(root)/etc/kernel/header_postinst.d/zz-$(NAME)
	install -D -m 644 dkms/$(NAME).service $(root)/usr/lib/systemd/system/$(NAME).service
	install -d $(root)/boot/overlay-user $(root)/DEBIAN
	install -m 644 $(dtbos) $(root)/boot/overlay-user/
	$(foreach f,control preinst postinst prerm,\
		$(fill) dkms/debian/$(f) > $(root)/DEBIAN/$(f) &&) true
	chmod 755 $(root)/DEBIAN/preinst $(root)/DEBIAN/postinst $(root)/DEBIAN/prerm
	chmod -R u=rwX,go=rX $(root)
	dpkg-deb --root-owner-group -Zxz --build $(root) $(deb)
	rm -rf $(root)

install: deb
	apt-get install -y --reinstall $(deb)

uninstall:
	apt-get remove -y $(NAME)
