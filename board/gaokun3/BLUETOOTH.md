# Experimental WCN6855 Bluetooth

The Gaokun3 port targets SC8280XP QUP0 SE2 at `0x00988000`, GPIO121–124
and BT_EN on GPIO133. It leaves WLAN_EN alone. The default build omits
the resident driver. Keep a known-good boot slot when testing this code.

## Build a development slot

1. Follow the [normal kernel preparation](../../REPRODUCE.md) for 26C62.
   Run `GK3_BT_TTY=1 make kernel` for D39. This links the H4/IBS worker
   and the BSD serial transport. Review [NOTICE](../../NOTICE) before
   distributing any combined build.

   Each validated build writes a kernel SHA-256 under `.build/native/`.
   Select one profile per build. Leave `GK3_BT_TTY` unset unless shown.

   | Profile | Build command | Marker |
   | --- | --- | --- |
   | Daily | `make kernel` | `candidate` |
   | System Keychain | `python3 tools/build_kernel.py --system-keychain` | `candidate-system-keychain` |
   | Bluetooth | `GK3_BT_TTY=1 make kernel` | `candidate-bt` |
   | Bluetooth and System Keychain | `GK3_BT_TTY=1 python3 tools/build_kernel.py --system-keychain` | `candidate-bt-system-keychain` |

   The combined profile requires 26C62. Follow the
   [System Keychain test precautions](SYSTEM_KEYCHAIN.md) and use a
   disposable Data volume. Adding `--assertions` to `tools/build_kernel.py`
   appends `-assertions` to the selected marker.

   Default ESP export reads only `candidate`. To export a development
   build, pass the digest explicitly and use a separate, empty directory.
   For example, with your usual EFI inputs set in the shell, run

   ```sh
   python3 tools/esp_export.py --efi-dir "$EFI_DIR" --tcblaunch "$TCBLAUNCH" \
       --package "$(cat .build/native/candidate-bt-system-keychain)" \
       --output ./esp-bt-system-keychain
   ```

   If an earlier Bluetooth build overwrote `candidate`, rebuild daily D39
   with `GK3_BT_TTY` unset before using the default export.

2. Use a private copy of the generated D39 payload. Supply your own
   `wcnhpbtfw21.tlv` and `wcnhpnv21g.bin` under one directory. From the
   repository root, run the following command with three local paths.

   ```sh
   python3 tools/gaokun_bt_adt.py "$BASE_ADT" "$QCA_DIR" "$NEW_ADT"
   ```

   The tool creates a new file exclusively. It checks both input digests
   and stages the UART configuration in memory. The kernel checks both
   resulting properties again before accessing UART2. Keep this ADT private.
   Use it as the matching `.macho.adt` for the development kernel.
   Leave the release package and its manifest intact.
3. Add these literal arguments to the development entry only. Keep the
   complete line below 1024 bytes including space for the NUL terminator.
   Omit `gaokun-bt-survey` when running the resident transport.

   ```text
   gaokun-bt-power=1 gaokun-bt-bootstrap=1 gaokun-bt-live=1 gaokun-bt-core=1 bt-transport-override=1
   ```

4. Build the XPC bootstrap adapter separately on a macOS development host.

   ```sh
   xcrun clang -arch arm64 -O2 -fblocks -Wall -Wextra -Werror \
       board/gaokun3/bluetooth/BlueTool.c -o "$BUILD_DIR/BlueTool"
   ```

   A compatible H4 client and a development environment that can host
   the `com.apple.BlueTool` service are required. The source tree does
   not install jobs or ship a signed adapted system daemon; the 26C62
   daemon adapter is in `bluetooth/bluetoothd/` and must be built,
   signed and trusted separately (see below). The adapter's
   `--check` mode checks root privileges, boot flags and device presence.
   It does not start the radio. Publishing device nodes alone will not
   enable the Bluetooth switch in System Settings.

## Native bluetoothd adaptation

`board/gaokun3/bluetooth/bluetoothd/` holds the source-only macOS 27.3
(26C62) adapter for Apple's `bluetoothd` and its capability library:

| File | Role |
| --- | --- |
| `native_macos26c62.py` | Patcher for the locked 26C62 arm64e `bluetoothd`: selects the physical controller paths at the two board decision sites, adds the H4 pre-stop handling and installs the capability publisher that loads `/usr/lib/QcaBTType0.dylib`. The platform key store is deliberately left to the stock daemon. |
| `Type0.c` | The `QcaBTType0.dylib` capability library (controller type 0, BLE 4.1-5.1 event mask and advertisement limits). |
| `native_ios27.py`, `inspect-ios.py` | Image-inspection helpers from the same QcaBluetooth pin used by the patcher. |
| `build.py` | Applies the patches and builds `QcaBTType0.dylib` for arm64e macOS 27.0 from a locally supplied original binary. |

The original Apple binary is not included. Use a local copy of the
26C62 arm64e slice (SHA-256
`12deca4cf838c0cedbdfc6f0955cd8bc5e79f7d164f38f79d6d9b21c1e7fecd4`):

```sh
lipo -thin arm64e /path/to/local/bluetoothd -output "$BUILD_DIR/bluetoothd.arm64e"
python3 board/gaokun3/bluetooth/bluetoothd/build.py \
    "$BUILD_DIR/bluetoothd.arm64e" --output "$BUILD_DIR/bluetoothd-adapter"
```

The command writes `bluetoothd.patched`, `QcaBTType0.dylib`,
`qbt_macos27_layout.h` and `report.json`. On macOS it uses the installed
Xcode SDK. On Linux it needs Zig's macOS headers, clang, LLVM and
`ld64.lld`, plus Apple ld (`APPLE_LD`, default
`/opt/unixnu-linux/CommandLineTools/usr/bin/ld`). A run against the
locked input produces the patched daemon SHA-256
`4ff1c0908f5065125c8ee537f5eaeba77d15227ad6449b867bf5b99100ff4636`
and library SHA-256
`acf3e813849da14830635b698be9a82163e32172cb677ef31876fe9662e3d88e`.

This branch does not sign, trust or start either product. Those are
deployment steps for a developer image: inspect/re-sign the patched
daemon on macOS with its existing identifier and entitlements preserved
(`codesign --force --sign - --pagesize 4096 --preserve-metadata=identifier,entitlements,flags --timestamp=none`),
ad-hoc sign `QcaBTType0.dylib`, and add both CDHashes to the trust cache
used by the booted kernel. The patched daemon loads the library from
`/usr/lib/QcaBTType0.dylib`; mounting the files at their system paths
and providing a service environment (for example a third-party
`/Library/LaunchDaemons` job and the owner sbin/lib overlay) remain
outside this firmware-only change.

## Pairing persistence on 26C62

For the Gaokun3 development job, launch `/usr/sbin/bluetoothd` through
the existing read-only mount. Use that absolute path as the first
argument and as `Program` if present. Check a copy of the job offline.

```sh
python3 tools/check_gaokun_bt_job.py /path/to/development-job.plist
```

This checks the configured path only. After boot, verify that the
running process uses the same path and that the mount supplies the
intended binary. The checker never installs or restarts a job.

On one downstream BT58 build, launching the same executable from
`/private/var/ngpu/sbin/bluetoothd` produced a successful pairing event,
three failed Keychain additions (100001) and an empty paired list.
Each failure coincided with sandbox denials reading the backing
directory and executable. The system path, followed by a Bluetooth
Off/On cycle and fresh pairing, showed no such denials or write failures.
The list survived a full reboot. A manual reconnect enabled encryption
without another pairing request. The software AppleKeyStore was active
in both runs. Its necessity was not tested.

To repeat the check, use one test accessory and record counts only.
Confirm that the paired list grows, reboot the same build, and check
the list before reconnecting. Reconnect from the saved list and check
for a new pairing prompt. A successful connection alone does not prove
that the link key was saved.

## Controller lifetime

The control owner opens `/dev/gkbtctl` and arms one worker. Both this
node and `/dev/cu.BLTH` are root-only. The worker checks the UART, clock
and pin state, boots at 115200 baud, sends FC48 with flow control, and
rechecks the chip identity at 3 Mbaud before sending the RAM patch and
NVM. The transfer updates the baud field in tag 17 without assigning a
Bluetooth address. A reset and local HCI queries must succeed before the
transport goes online.

Each serial open gets a new generation. Only IBS control traffic is
accepted between clients. Incomplete H4 frames and late command replies
fail the session. On `deepsleep`, the adapter waits for exclusive access
via the TTY open check, resets HCI, checks Scan Enable and reads the local
version. A busy TTY returns `EBUSY`. A later `boot` or `init` checks the
parked controller again. This is logical standby. The chip and UART
remain powered. Service termination requests final shutdown. Reboot
before attempting another cold start.

## Power-on timeout

Each `btpower` sleep waits up to 30 seconds. A timeout or interruption
returns the wait error. At that point a slow worker and a stuck one
look identical. The TTY keeps an accepted request pending until the
worker reports completion. Competing requests receive `EBUSY`.
Reading `kern.qbt_power_on` requests startup, so avoid polling it.

- A late `qbt_transport_power_result` publishes the outcome, clears the
  pending flag and wakes waiters. This cannot revive a finished owner.
  On startup error BlueTool closes the control descriptor, requests
  cancellation and marks its cycle finished.
- Without a completion, the request remains pending. Check the worker
  and TTY power logs for a later result. If none arrives, capture the
  failure and reboot. There is no watchdog to revoke the worker.
  Keep the pending flag intact to avoid duplicate power-on. A serial
  open also cannot start another worker.

## Verification

Run `python3 -B tests/check_rework.py --bluetooth` with Clang and the
address and undefined behavior sanitizers. The tests use synthetic
firmware, simulated FIFO and TTY traffic, and a mock owner lifecycle.
No hardware or Apple SDK is required for this command.

On hardware, verify the 3 Mbaud reset marker, controller readiness,
repeated Off/On transitions and final shutdown separately. During a
downstream test, forcing a daemon restart shortly after Off led to
repeated exits and a controller error. Reboot for a clean test.
Automatic reconnection, headset audio and suspend/resume remain open.
The polling worker retains its clock vote during standby.
