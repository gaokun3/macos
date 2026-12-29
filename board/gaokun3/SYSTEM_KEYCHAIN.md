# System Keychain development build

This opt-in D39 profile tests the Gaokun3 AppleKeyStore service on macOS
27.3 (26C62). It is independent of the Bluetooth transport and leaves
the daily kernel candidate and boot configuration alone.

## Build

Prepare a working stable build as described in [REPRODUCE.md](../../REPRODUCE.md).
Use a separate build workspace for this experiment. Run from the repository root.

```sh
python3 -B tests/test_system_keychain.py
python3 tools/build_kernel.py --system-keychain
```

The build fetches the revision in `[system_keychain]` from
`pins/sources.lock.toml` on demand. The default UniXNU submodule stays at
its original revision. The development package is validated by digest
before the build writes `.build/native/candidate-system-keychain`.
The package directory is `.build/native/packages/<digest>/`.
The normal `candidate` marker and deploy command still select the daily build.
Enabling `GK3_BT_TTY=1` alongside `--system-keychain` writes a separate
`candidate-bt-system-keychain` marker. See the [Bluetooth export example](BLUETOOTH.md#build-a-development-slot).

[AppleKeyStoreState #4](https://github.com/UniXNU/AppleKeyStoreState/pull/4)
includes the macOS system Keychain handle distinction, the configuration
query and descriptor handling. The static arm64e link needs definitions
for three optional callbacks. Board hooks delegate policy decisions to
the driver's platform defaults and discard call details. The build checks
the object target, retains the late initializer and requires all three
symbols in the resulting kernel.

## Validation boundaries

Use a disposable development Data volume with synthetic test items only.
The software implementation lacks hardware-backed protection. A second
boot entry sharing the daily Data volume would still share its keychains.
Keep the original boot entry and daily Data volume out of this test.

The build leaves service activation to the development environment.
Packaging does not enable the service, install a boot entry, or change
an account. On an isolated system configured for the
[Sheng probe](https://github.com/UniXNU/UniXNU-sheng/blob/d2e65cc112bf0b4d3e9637c8610b33b0e306f77d/package/KeyStoreProbe.cpp),
verify registration with `ioreg -r -c AppleKeyStore -d 1`.
Record the presence of the service separately from Keychain write, read,
restart and cleanup results. Test Bluetooth pairing persistence separately
on a transport-enabled build. This profile makes no claim about password
changes, FileVault, or hardware-backed storage.

## Downstream validation on 26C62

A Gaokun3 test image used the two replacement objects on an existing
Bluetooth kernel. Incremental linking and prelinking completed with 90
extensions, zero unresolved references and zero stubs. The full build
command above still needs independent validation.

With the software service enabled in that development image, the
registry reported one AppleKeyStore instance. A synthetic item in
`System.keychain` passed creation, readback and deletion. A separate
data protection Keychain probe lacked the required entitlement (-34018).
Pairing was retained across a reboot after a change to the Bluetooth
service configuration. These observations do not establish that this build alone
fixes pairing or data protection Keychain access.

Local account provisioning is separate. On this image, an administrator
password reset for a test user initially failed during creation of the
first unlock record. After applying the upstream local-account policy
to that user, password setting, directory authentication and desktop
login succeeded without a new kernel. No existing token was removed.
See the [UniXNU migration](https://github.com/UniXNU/UniXNU/commit/68ce043acc774480778e968da1fb05d04cf8dd6b)
and [Apple deployment guidance](https://support.apple.com/guide/deployment/use-secure-and-bootstrap-tokens-dep24dbdcf9e/web).
This build does not change account policy.
