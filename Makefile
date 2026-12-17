PYTHON ?= python3
HOST ?= 192.168.26.128

# No SSH, installation or reboot in the default build.
.NOTPARALLEL:
.PHONY: native package metadata preflight install-d31 update-d31 verify logs
native:
	$(PYTHON) -B tools/device.py
	$(PYTHON) -B tools/device_package.py

package:
	$(PYTHON) -B tools/device_package.py

metadata:
	$(PYTHON) -B tools/d30.py

preflight:
	$(PYTHON) -B tools/device_install.py "$(HOST)" preflight

install-d31:
	$(PYTHON) -B tools/device_install.py "$(HOST)" install

update-d31:
	$(PYTHON) -B tools/device_install.py "$(HOST)" update

verify:
	$(PYTHON) -B tools/device_install.py "$(HOST)" verify

logs:
	$(PYTHON) -B tools/device_install.py "$(HOST)" logs
