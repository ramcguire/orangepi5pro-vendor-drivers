# The drivers as DKMS modules for Armbian's own kernel (current or edge, rockchip64), with
# the overlays, udev rule and blacklist, as a package. On the board, with git, dkms,
# device-tree-compiler and the headers:
#
#   sudo make install     # builds the package and installs it; reboot after, for the overlays
#   sudo make uninstall
#   make deb              # out/orangepi5pro-vendor-drivers_<version>_all.deb
#
# Optional, Arm's GPU driver (kbase) in panthor's place, from the drivers/mali submodule:
#
#   sudo make install-gpu # then reboot; make uninstall-gpu and reboot to undo
#   make deb-gpu          # out/orangepi5pro-vendor-drivers-gpu_<version>_all.deb
#
# A commit builds the same package everywhere: versions and times are git's.

NAME := orangepi5pro-vendor-drivers
PACKAGES := rk-vcodec rga3 rknpu
GPU := valhall-kbase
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
# Not in out/: under WSL, /mnt/c keeps no modes. Made on first use.
root = $(eval root := $(shell mktemp -d))$(root)
deb := $(abspath $(OUT))/$(NAME)_$(VERSION)_all.deb
gpu_src := $(abspath $(OUT))/src-gpu
gpu_deb := $(abspath $(OUT))/$(NAME)-gpu_$(VERSION)_all.deb
kbase := drivers/gpu/arm/valhall
dtbos := $(patsubst dkms/overlays/%.dts,$(OUT)/dtbo/%.dtbo,$(wildcard dkms/overlays/*.dts))
overlays := $(notdir $(basename $(dtbos)))
# dkms/'s placeholders, and the user_overlays function in the maintainer scripts.
fill = sed -e 's/@VERSION@/$(VERSION)/' -e 's/@PACKAGES@/$(PACKAGES)/' \
	-e 's/@OVERLAYS@/$(overlays)/' \
	-e '/^@USER_OVERLAYS@$$/{r dkms/debian/user-overlays.sh' -e 'd' -e '}'

.PHONY: all src deb install uninstall src-gpu deb-gpu install-gpu uninstall-gpu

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
	find $(src) -type f -exec chmod 644 {} +

$(OUT)/dtbo/%.dtbo: dkms/overlays/%.dts FORCE
	@mkdir -p $(@D)
	cpp -nostdinc -undef -P -x assembler-with-cpp $< -o $(@:.dtbo=.dts)
	dtc -q -@ -I dts -O dtb -o $@ $(@:.dtbo=.dts)

FORCE:

deb: src $(dtbos)
	$(foreach p,$(PACKAGES),\
		install -d $(root)/usr/src/$(p)-$(VERSION) && \
		cp -R $(src)/$(p)/. $(root)/usr/src/$(p)-$(VERSION)/ && \
		$(fill) -e 's/@PACKAGE@/$(p)/' -e 's/@MODULE@/$(subst -,_,$(p))/' dkms/dkms.conf.in > $(root)/usr/src/$(p)-$(VERSION)/dkms.conf &&) true
	find $(root)/usr/src -type f -exec chmod 644 {} +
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

# kbase from the submodule, stamped with opi5_version like the others; its Kbuild ends at
# top level, so the object can be appended.
src-gpu:
	@test -f drivers/mali/Makefile || { echo "drivers/mali is empty: git submodule update --init" >&2; exit 1; }
	rm -rf $(gpu_src)
	mkdir -p $(gpu_src)
	cp -R $(addprefix drivers/mali/,LICENSE Makefile drivers include) $(gpu_src)/
	cp dkms/opi5_version.c $(gpu_src)/$(kbase)/
	echo '#define OPI5_VERSION "$(VERSION)"' > $(gpu_src)/$(kbase)/opi5_version.h
	echo 'valhall_kbase-y += opi5_version.o' >> $(gpu_src)/$(kbase)/Kbuild
	find $(gpu_src) -type f -exec chmod 644 {} +

deb-gpu: src-gpu
	install -d $(root)/usr/src/$(GPU)-$(VERSION) $(root)/DEBIAN
	cp -R $(gpu_src)/. $(root)/usr/src/$(GPU)-$(VERSION)/
	$(fill) -e 's/@PACKAGE@/$(GPU)/' dkms/gpu/dkms.conf.in > $(root)/usr/src/$(GPU)-$(VERSION)/dkms.conf
	find $(root)/usr/src -type f -exec chmod 644 {} +
	install -D -m 644 dkms/gpu/60-rockchip-vendor-gpu.rules $(root)/usr/lib/udev/rules.d/60-rockchip-vendor-gpu.rules
	install -D -m 644 dkms/gpu/modprobe.conf $(root)/usr/lib/modprobe.d/$(NAME)-gpu.conf
	install -D -m 644 dkms/gpu/mali.icd $(root)/usr/share/$(NAME)-gpu/OpenCL/vendors/mali.icd
	$(foreach f,control postinst prerm,\
		$(fill) -e 's/@PACKAGE@/$(GPU)/' dkms/gpu/debian/$(f) > $(root)/DEBIAN/$(f) &&) true
	chmod 755 $(root)/DEBIAN/postinst $(root)/DEBIAN/prerm
	chmod -R u=rwX,go=rX $(root)
	dpkg-deb --root-owner-group -Zxz --build $(root) $(gpu_deb)
	rm -rf $(root)

install-gpu: deb-gpu
	apt-get install -y --reinstall $(gpu_deb)

uninstall-gpu:
	apt-get remove -y $(NAME)-gpu
