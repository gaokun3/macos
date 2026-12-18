PYTHON ?= python3
HOST ?= 192.168.6.188

# No SSH, installation or reboot in the default build.
.NOTPARALLEL:
.PHONY: native package metadata preflight update restore-desktop restore-d334 restore-d34 restore-d341 restore-d342 restore-d343 restore-d361 restore-d363 restore-d37 verify logs
native:
	$(PYTHON) -B tools/device.py
	$(PYTHON) -B tools/device_package.py

package:
	$(PYTHON) -B tools/device_package.py

metadata:
	$(PYTHON) -B tools/d30.py

preflight:
	$(PYTHON) -B tools/device_install.py "$(HOST)" preflight

export BOOT_ARGS
update:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update --boot-args "$$BOOT_ARGS"

restore-d37:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update --restore-d37

restore-d363:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update --restore-d363

restore-d361:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update --restore-d361

restore-d343:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update --restore-d343

restore-d342:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update --restore-d342

restore-d341:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update --restore-d341

restore-d34:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update --restore-d34

restore-d334:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update --restore-d334

restore-desktop:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update --restore-desktop

verify:
	$(PYTHON) -B tools/device_install.py "$(HOST)" verify

logs:
	$(PYTHON) -B tools/device_install.py "$(HOST)" logs


PROFILES := local-digitizer local-spi local-display-irq local-triple local-usb-survey local-usb-ordered local-usb-budget local-usb-report
.PHONY: $(PROFILES) local-rotate
$(PROFILES):
	$(PYTHON) -B tools/device.py --variant $(@:local-%=%)

local-rotate:
	$(PYTHON) -B tools/rotate_gpu.py

.PHONY: check-candidates
check-candidates:
	$(PYTHON) -B tools/check_candidates.py
