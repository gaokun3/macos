PYTHON ?= python3

.PHONY: check build metadata platform
check:
	$(PYTHON) -B tools/check.py

build:
	$(PYTHON) -B tools/stack.py macos

metadata:
	$(PYTHON) -B tools/d30.py

platform:
	$(PYTHON) -B tools/stack.py prepare
	$(PYTHON) -B tools/platform_a690.py

# Local development kernel and synthetic VMs. Never mount a target volume.
.PHONY: kernel kernel-check kernel-check-tcg board-adt
kernel:
	$(PYTHON) -B tools/rebuild.py kernel

board-adt:
	$(PYTHON) -B tools/rebuild.py adt

kernel-check:
	$(PYTHON) -B tools/rebuild.py inspect
	$(PYTHON) -B tools/rebuild.py loader
	$(PYTHON) -B tools/rebuild.py hvf-loader
	$(PYTHON) -B tools/bootcheck.py --cpus 2 --seconds 42 --hvf --no-text
	$(PYTHON) -B tools/bootcheck.py --cpus 7 --seconds 50 --hvf --no-text
	$(PYTHON) -B tools/rebuild.py report

# Independently exercise the backed-up EL2 loader in emulation.
kernel-check-tcg:
	$(PYTHON) -B tools/rebuild.py inspect
	$(PYTHON) -B tools/rebuild.py loader
	$(PYTHON) -B tools/bootcheck.py --cpus 2 --seconds 42 --no-text
	$(PYTHON) -B tools/bootcheck.py --cpus 7 --seconds 50 --no-text

# Requires a built base kernel and the HVF loader from kernel-check.
# Keep the board build and the VM-only transport out of the same make job.
.NOTPARALLEL:
.PHONY: storage-kernel storage-check storage-system
storage-kernel:
	$(PYTHON) -B tools/storage.py

storage-check:
	$(PYTHON) -B tools/storage_report.py host
	$(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 2 --seconds 16 --storage app
	$(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 20 --storage app
	$(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 2 --seconds 16 --storage bad-gpt
	$(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 2 --seconds 16 --storage bad-type
	$(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 2 --seconds 16 --storage bad-nx
	$(PYTHON) -B tools/storage_report.py

# Separately requested OS image. Keep failures visible even after writing the report.
storage-system:
	@rc=0; $(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 25 --storage system || rc=$$?; \
	$(PYTHON) -B tools/storage_report.py system || exit 1; exit $$rc

.PHONY: verified-kernel verified-check
verified-kernel:
	$(PYTHON) -B tools/volume_policy.py
	$(PYTHON) -B tools/storage.py verified

# Compare against the same disk as storage-system, including its failure log.
verified-check:
	$(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 2 --seconds 19 --storage bad-policy
	$(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 2 --seconds 19 --storage bad-block
	@rc=0; $(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 90 --storage verified || rc=$$?; \
	$(PYTHON) -B tools/storage_report.py verified || exit 1; exit $$rc

# Each test below uses the identical OS + SystemOS disk. The 39-bit result is
# a control and may fail at PID 1. Preserve it for the width comparison.
.PHONY: cache-kernel cache-control va47-kernel va47-check
cache-kernel:
	$(PYTHON) -B tools/volume_policy.py cache
	$(PYTHON) -B tools/storage.py cache

cache-control:
	$(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 24 --storage verified --inspect-init
	@rc=0; $(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 16 --storage cache --inspect-init || rc=$$?; \
	$(PYTHON) -B tools/storage_report.py cache || exit 1; exit $$rc

va47-kernel:
	$(PYTHON) -B tools/storage.py cache-va
	$(PYTHON) -B tools/va_check.py

va47-check:
	@rc=0; $(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 90 --storage cache --inspect-init --va47 || rc=$$?; \
	$(PYTHON) -B tools/storage_report.py va47 || exit 1; exit $$rc

.PHONY: data-seed data-kernel data-control public-kernel public-check
data-seed:
	/bin/bash tools/seed-local.sh
	$(PYTHON) -B tools/vm_data.py

data-kernel:
	$(PYTHON) -B tools/storage.py data

data-control:
	$(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 24 --storage cache --va47 --inspect-init --data

public-kernel:
	$(PYTHON) -B tools/storage.py public

public-check:
	@rc=0; $(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 90 --storage cache --va47 --inspect-init --data --public-state || rc=$$?; \
	$(PYTHON) -B tools/data_report.py || exit 1; exit $$rc

.PHONY: display-check
display-check:
	@rc=0; for renderer in "" "--cpu-bundle"; do \
	$(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 90 --storage cache --va47 --inspect-init --data --public-state --larger-vm $$renderer || rc=$$?; \
	done; $(PYTHON) -B tools/display_report.py || exit 1; exit $$rc

# Build and run exactly one VM variant at a time. The two controls are
# expected to stop before presentation and are kept as diagnostic samples.
METAL_VM = $(PYTHON) -B tools/bootcheck.py --hvf --no-text --cpus 7 --storage cache --va47 --inspect-init --data --public-state --larger-vm --cpu-bundle --metal-service
.PHONY: metal-service metal-clock metal-render metal-scale scale-check metal-audit
metal-service:
	$(PYTHON) -B tools/storage.py metal
	$(METAL_VM) --seconds 13

metal-clock:
	$(PYTHON) -B tools/storage.py metal-clock
	$(METAL_VM) --clock-interface --seconds 21

metal-render:
	$(PYTHON) -B tools/storage.py metal-render
	$(METAL_VM) --clock-interface --renderer-jit --seconds 21

scale-check:
	clang++ -std=c++17 -Wall -Werror -O2 -fsanitize=address,undefined -Iboard/gaokun3/display -I.build/src/UniXNU/drivers/GopFramebuffer tests/scale.cpp -o .build/gaokun3/test-scale
	.build/gaokun3/test-scale

metal-scale: scale-check
	$(PYTHON) -B tools/storage.py metal-scale
	$(METAL_VM) --clock-interface --renderer-jit --d30-refresh --scale-panel --memory-test --seconds 100

metal-audit:
	$(PYTHON) -B tools/d30_audit.py
	$(PYTHON) -B tools/metal_report.py

# Renderer diagnosis, independent of the full DMA-traced stability run.
CLOCK_VM = $(METAL_VM) --clock-interface --renderer-jit --d30-refresh
.PHONY: metal-sizing metal-observe metal-login
metal-sizing:
	$(CLOCK_VM) --seconds 65 --native-size
metal-observe:
	$(CLOCK_VM) --seconds 100 --scale-panel --memory-test --display-only
metal-login:
	$(CLOCK_VM) --seconds 120 --scale-panel --memory-test --display-only
