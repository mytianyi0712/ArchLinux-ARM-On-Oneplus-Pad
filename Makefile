# OPD2407 Linux port — top-level helpers
#
# KDIR points at a Linux 7.3.4 source tree.
KDIR ?= ../linux-7.3.4
JOBS ?= 12
# Release tag used to name output/dtb/opd2407-<RELEASE>.dtb (scripts/release.txt).
RELEASE ?= $(shell cat scripts/release.txt 2>/dev/null || echo r221)
# Frozen candidate manifest (release/$(RELEASE).json) and staging directory.
MANIFEST ?= release/$(RELEASE).json
STAGING ?=
# A pristine 7.3.4 tree for `make check-patches TREE=...` (clean-tree replay).
TREE ?=

.PHONY: help kernel modules initramfs dtb boot sums check check-release freeze-release check-package check-package-selftest check-patches check-units check-rootfs selftest clean-output

help:
	@echo "make kernel   KDIR=/path/to/linux-7.3.4 [RELEASE=r221]   build Image + DTB + initramfs"
	@echo "make modules  KDIR=/path/to/linux-7.3.4                 build out-of-tree drivers"
	@echo "make initramfs                                          rebuild build/arch-initramfs.cpio"
	@echo "make dtb                                                regenerate DTB only"
	@echo "make boot     BASE=... IMAGE=... DTB=... OUT=...        pack OPDL boot image"
	@echo "make sums                                               refresh SHA256SUMS for built artifacts"
	@echo "make check                                              source checks (may have no artifacts)"
	@echo "make check-release                                      require every manifest artifact to verify"
	@echo "make check-release STAGING=/path/to/dir                 verify a frozen candidate staging (check-release.py)"
	@echo "make freeze-release STAGING=/path/to/empty-dir          copy manifest artifacts from output/ into a staging"
	@echo "make check-package                                      validate modules-7.3.4-$(RELEASE).tar clean release tree"
	@echo "make check-package-selftest                             run package gate plus stale Wi-Fi PMIF injection tests"
	@echo "make check-patches [TREE=/path/to/clean-7.3.4]          validate patch series"
	@echo "make check-rootfs                                       install overlay into build/rootfs-check (needs sudo) and run the ownership/permission gate"
	@echo "make clean-output                                       remove built kernel/modules"

kernel:
	JOBS=$(JOBS) OPD_RELEASE=$(RELEASE) ./scripts/build-kernel.sh "$(KDIR)"

modules:
	JOBS=$(JOBS) ./scripts/build-modules.sh "$(KDIR)"

initramfs:
	@mkdir -p build
	./scripts/build-initramfs.sh --out build/arch-initramfs.cpio
	@echo "initramfs -> build/arch-initramfs.cpio (embedded by make kernel)"

dtb:
	cd kernel/dts && python3 patch-dts.py
	python3 scripts/check-dts.py
	@test -d output/dtb || mkdir -p output/dtb
	@cp kernel/dts/opd2407-frontrear.dtb output/dtb/opd2407-$(RELEASE).dtb
	@echo "DTB -> output/dtb/opd2407-$(RELEASE).dtb"

boot:
	./scripts/pack-boot.sh --base "$(BASE)" --image "$(IMAGE)" --dtb "$(DTB)" --out "$(OUT)"

# Recompute manifest entries for this build's published artifacts.
sums:
	./scripts/update-sums.sh "dtb/opd2407-$(RELEASE).dtb" modules/thermal/lvts_thermal.ko

# Strict verification: every entry in SHA256SUMS must match its file, and the
# published artifacts the build scripts generate (the release DTB and the LVTS
# module) must be listed.  It never rewrites the manifest, so a tampered or
# stale artifact fails instead of being blessed.  build-kernel.sh and
# pack-boot.sh already call update-sums.sh on success.
# check-patches runs first: a broken series means the shipped sources cannot
# reproduce these binaries.
check: check-patches
	./scripts/check-sums.sh --strict
	./scripts/check-units.py -q
	./scripts/update-sums.sh --verify \
	    "kernel/Image" "dtb/opd2407-$(RELEASE).dtb" modules/thermal/lvts_thermal.ko

check-release: check-patches
	@if [ -n "$(STAGING)" ]; then \
	    ./scripts/check-release.py --manifest "$(MANIFEST)" --staging "$(STAGING)"; \
	else \
	    $(MAKE) check-package; \
	    ./scripts/check-sums.sh --release; \
	    ./scripts/update-sums.sh --verify \
	        "kernel/Image" "dtb/opd2407-$(RELEASE).dtb" modules/thermal/lvts_thermal.ko; \
	fi

freeze-release:
	@test -n "$(STAGING)" || { echo "usage: make freeze-release STAGING=/path/to/empty-dir [MANIFEST=release/$(RELEASE).json]" >&2; exit 2; }
	./scripts/freeze-release.py --manifest "$(MANIFEST)" --staging "$(STAGING)"

check-package:
	./scripts/check-modules-package.py \
	    --package "output/modules/install/modules-7.3.4-$(RELEASE).tar" \
	    --release "7.3.4-$(RELEASE)" --work-dir build

check-package-selftest: check-package
	./scripts/check-modules-package.py \
	    --package "output/modules/install/modules-7.3.4-$(RELEASE).tar" \
	    --release "7.3.4-$(RELEASE)" --work-dir build --self-test

check-patches:
	./scripts/check-patches.sh $(if $(TREE),--tree "$(TREE)")

check-units:
	./scripts/check-units.py

check-rootfs:
	rm -rf build/rootfs-check
	mkdir -p build/rootfs-check
	sudo ./scripts/install-rootfs.sh --root build/rootfs-check --no-enable
	./scripts/check-rootfs-perms.py --root build/rootfs-check --overlay rootfs/overlay

# PAM 模块的解析自测：不碰设备，任何主机都能跑
selftest:
	$(MAKE) -C rootfs/src/pam_face selftest

clean-output:
	rm -rf output/kernel output/modules/*/*.ko build