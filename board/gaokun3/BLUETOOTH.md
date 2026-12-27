# Experimental WCN6855 Bluetooth

The Gaokun3 port targets SC8280XP QUP0 SE2 at `0x00988000`, GPIO121–124
and BT_EN on GPIO133. It leaves WLAN_EN alone. The default build omits
the resident driver. Keep a known-good boot slot when testing this code.

## Build a development slot

1. Follow the [normal kernel preparation](../../REPRODUCE.md) for 26C62.
   Run `GK3_BT_TTY=1 make kernel` for D39. This links the H4/IBS worker
   and the BSD serial transport. Review [NOTICE](../../NOTICE) before
   distributing any combined build.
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
   not install jobs or supply an adapted system daemon. The adapter's
   `--check` mode checks root privileges, boot flags and device presence.
   It does not start the radio. Publishing device nodes alone will not
   enable the Bluetooth switch in System Settings.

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

## Verification

Run `python3 -B tests/check_rework.py --bluetooth` with Clang and the
address and undefined behavior sanitizers. The tests use synthetic
firmware, simulated FIFO and TTY traffic, and a mock owner lifecycle.
No hardware or Apple SDK is required for this command.

On hardware, verify the 3 Mbaud reset marker, controller readiness,
repeated Off/On transitions and final shutdown separately. Check pairing
persistence across reboot, headset reconnect and audio independently.
Those remain open. A polling worker keeps its clock vote during standby.
Power consumption and suspend/resume have not been characterized.
