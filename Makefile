# macos-gaokun3 — reproducible build entrypoints
PYTHON ?= python3

.PHONY: help fetch ath11k-fetch mesa slbounce plugin kernel package deploy verify logs clean local-rotate local-nm-rotate

help:
	@echo "Targets:"
	@echo "  make fetch        - Clone/checkout pinned public upstreams into .build/{upstream,src}/"
	@echo "  make ath11k-fetch - Prepare the pinned ath11k Wi-Fi source cache in .build/wifi/"
	@echo "  make slbounce     - Build open-source Gaokun3SlBounce.efi (requires LLVM clang + lld-link)"
	@echo "  make mesa         - Build pinned Mesa compiler archives (requires full Xcode + Rust; run once before plugin/kernel)"
	@echo "  make plugin       - Build arm64e NativeMetal A690 GPU plugin (M8b default; M9: tools/build_plugin.py --ws-gmem --ws-capture-fix --work-dir <new>)"
	@echo "  make kernel       - Build ath11k Wi-Fi core, XNU kernel (26C62), and boot package"
	@echo "  make package      - Validate and package the current candidate kernel only"
	@echo "  make deploy       - Deploy built candidate to tablet p5 (set IP=<tablet-ip>)"
	@echo "  make verify       - Verify installed p5 checksums (set IP=<tablet-ip>)"
	@echo "  make logs         - Pull and decode GK3LOG.BIN from tablet (set IP=<tablet-ip>)"
	@echo "  make clean        - Remove .build/ artifacts (keeps .build/upstream/)"

fetch:
	$(PYTHON) tools/fetch.py

ath11k-fetch:
	PYTHONPATH=tools/_lib $(PYTHON) -B tools/_lib/wifi/ath11k.py --fetch

mesa:
	$(PYTHON) -B tools/_lib/bootstrap_mesa.py

slbounce:
	$(MAKE) -C efi/slbounce

plugin:
	$(PYTHON) tools/build_plugin.py

kernel:
	$(PYTHON) tools/build_kernel.py

package:
	$(PYTHON) tools/build_kernel.py --package-only

deploy:
	@test -n "$(IP)" || (echo "Usage: make deploy IP=<tablet-ip>"; exit 1)
	$(PYTHON) tools/deploy.py --ip $(IP) update

verify:
	@test -n "$(IP)" || (echo "Usage: make verify IP=<tablet-ip>"; exit 1)
	$(PYTHON) tools/deploy.py --ip $(IP) verify

logs:
	@test -n "$(IP)" || (echo "Usage: make logs IP=<tablet-ip>"; exit 1)
	$(PYTHON) tools/deploy.py --ip $(IP) logs

# Rotation shader artifacts consumed by `make kernel` (nm_kernel.py).
local-rotate:
	$(PYTHON) -B tools/_lib/rotate_gpu.py

local-nm-rotate: local-rotate
	$(PYTHON) -B tools/_lib/nm_air_a690.py --rotate --queue

clean:
	rm -rf .build/efi .build/native .build/nm_a690_plugin .build/pm4_a690 .build/build .build/reports
