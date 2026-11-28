# OPD2407 Linux port — top-level helpers
#
# KDIR points at a Linux 7.3.4 source tree.
KDIR ?= ../linux-7.3.4
JOBS ?= 12

.PHONY: help kernel modules dtb boot check clean-output

help:
	@echo "make kernel   KDIR=/path/to/linux-7.3.4   build Image + DTB"
	@echo "make modules  KDIR=/path/to/linux-7.3.4   build out-of-tree drivers"
	@echo "make dtb                                   regenerate DTB only"
	@echo "make boot     BASE=... IMAGE=... DTB=...   pack OPDL boot image"
	@echo "make check                                 verify output checksums"

kernel:
	JOBS=$(JOBS) ./scripts/build-kernel.sh "$(KDIR)"

modules:
	JOBS=$(JOBS) ./scripts/build-modules.sh "$(KDIR)"

dtb:
	cd kernel/dts && python3 patch-dts.py

boot:
	./scripts/pack-boot.sh --base "$(BASE)" --image "$(IMAGE)" --dtb "$(DTB)" --out "$(OUT)"

check:
	cd output && sha256sum -c SHA256SUMS

clean-output:
	rm -rf output/kernel output/modules/*/*.ko
