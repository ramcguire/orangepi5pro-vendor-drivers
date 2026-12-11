# The drivers as DKMS modules for Armbian's own kernel (current or edge, rockchip64), with
# the overlays, udev rule and blacklist, as a package. On the board, with git, dkms,
# device-tree-compiler and the headers:
#
#   sudo make install     # builds the package and installs it; reboot after, for the overlays
#   sudo make uninstall
#   make deb              # out/orangepi5pro-vendor-drivers_<version>_all.deb
#   sudo make install RGA_DEBUG_FS=1   # keeps RGA's debugfs, which can reset a core mid-job
#
# The sources come from drivers/ (tools/dkms.sh src, into $(OUT)/src/); overlays/
# is generated from dt/ and committed (mise run overlays).

NAME := orangepi5pro-vendor-drivers
PACKAGES := rk-vcodec rga3 rknpu
ifndef VERSION
VERSION := $(shell tools/dkms.sh version)
endif
OUT ?= out
root := $(abspath $(OUT))/deb
deb := $(abspath $(OUT))/$(NAME)_$(VERSION)_all.deb
dtbos := $(patsubst overlays/%.dts,$(OUT)/dtbo/%.dtbo,$(wildcard overlays/*.dts))
overlays := $(notdir $(basename $(dtbos)))
# Overlays earlier versions installed: dpkg deletes their .dtbo, the maintainer scripts
# their name in user_overlays.
retired := rk3588s-orangepi-5-pro-npu
# dkms/'s placeholders, and the user_overlays function in the maintainer scripts. control
# adds epoch 1: versions before 1.0.0 were 6.18.x.y.
fill = sed -e 's/@VERSION@/$(VERSION)/' -e 's/@PACKAGES@/$(PACKAGES)/' \
	-e 's/@OVERLAYS@/$(overlays)/' -e 's/@RETIRED@/$(retired)/' \
	-e '/^@USER_OVERLAYS@$$/{r dkms/debian/user-overlays.sh' -e 'd' -e '}'

.PHONY: all src deb install uninstall

all: src $(dtbos)

src:
	VERSION=$(VERSION) RGA_DEBUG_FS=$(RGA_DEBUG_FS) tools/dkms.sh src $(abspath $(OUT))/src

$(OUT)/dtbo/%.dtbo: overlays/%.dts
	@mkdir -p $(@D)
	dtc -q -@ -I dts -O dtb -o $@ $<

deb: src $(dtbos)
	rm -rf $(root)
	$(foreach p,$(PACKAGES),\
		install -d $(root)/usr/src/$(p)-$(VERSION) && \
		cp -R $(OUT)/src/$(p)/. $(root)/usr/src/$(p)-$(VERSION)/ && \
		$(fill) -e 's/@PACKAGE@/$(p)/' -e 's/@MODULE@/$(subst -,_,$(p))/' dkms/dkms.conf.in > $(root)/usr/src/$(p)-$(VERSION)/dkms.conf &&) true
	install -D -m 644 udev/60-rockchip-vendor.rules $(root)/usr/lib/udev/rules.d/60-rockchip-vendor.rules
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
	dpkg-deb --root-owner-group -Zxz --build $(root) $(deb)
	rm -rf $(root)

install: deb
	apt-get install -y --reinstall $(deb)

uninstall:
	apt-get remove -y $(NAME)
