#!/bin/bash
# Run once per boot profile. This script never writes boot arguments or starts sleep.
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d /tmp/nmw4.XXXXXX)
trap 'rm -f "$work/nmwave4" "$work/nmw4reset" "$work/status.plist"; rmdir "$work"' EXIT
clang++ -std=c++20 -fobjc-arc -framework Foundation -framework Metal \
    tests/nm_a690_wave4.mm -o "$work/nmwave4"
snapshot() {
    ioreg -a -r -c AGXAccelerator -l > "$work/status.plist"
}
number() {
    plutil -extract "0.$1" raw -o - "$work/status.plist"
}
check() {
    local value
    value=$(number "$1")
    if [[ "$value" != "$2" ]]; then
        echo "Expected $1=$2, got $value" >&2
        exit 1
    fi
}
snapshot
check GaokunGpuPowerPhase 0
case "$1" in
    reset)
        check GaokunGpuResetMode 2
        check GaokunPreemptActive 0
        check GaokunGpuResetCount 0
        "$work/nmwave4" --blit
        cp "$work/nmwave4" "$work/nmw4reset"
        "$work/nmw4reset" --reset
        snapshot
        check GaokunGpuResetCount 1
        check GaokunGpuResetLastReason 4
        check GaokunGpuPowerPhase 0
        "$work/nmwave4" --blit
        snapshot
        check GaokunGpuResetCount 1
        ;;
    preempt)
        check GaokunPreemptActive 1
        before=$(number GaokunPreemptSwitches)
        echo "Keep dragging a window while the workload runs."
        "$work/nmwave4" --stress
        sleep 1
        snapshot
        check GaokunPreemptActive 1
        after=$(number GaokunPreemptSwitches)
        [[ $((after - before)) -ge 2 ]] || { echo "No round trip observed" >&2; exit 1; }
        echo "$((after - before)) switches observed"
        ;;
    power)
        check GaokunGpuSleepMode 2
        down=$(number GaokunGpuSuspends)
        [[ "$down" -gt 0 ]]
        check GaokunGpuResumes "$down"
        "$work/nmwave4" --blit
        ;;
    baseline)
        check GaokunPreemptActive 0
        check GaokunGpuResetMode 0
        check GaokunGpuSleepMode 0
        "$work/nmwave4"
        ;;
    *) echo "Usage bash tests/nm_a690_wave4_kernel.sh baseline|reset|preempt|power" >&2; exit 2 ;;
esac
echo "PASS $1"
