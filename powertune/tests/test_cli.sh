#!/usr/bin/env bash
set -euo pipefail

BIN="${POWERTUNE_BIN:-../powertune}"
if [ ! -x "$BIN" ]; then
    echo "FAIL: $BIN not found or not executable" >&2
    exit 1
fi

ROOT="$(mktemp -d /tmp/powertune-cli-test.XXXXXX)"
cleanup() {
    rm -rf "$ROOT"
}
trap cleanup EXIT

export PATH="/usr/bin:/bin:/usr/sbin:/sbin"

mkfile() {
    local rel="$1"
    local val="$2"
    mkdir -p "$ROOT$(dirname "$rel")"
    printf '%s\n' "$val" > "$ROOT$rel"
}

mkscript() {
    local rel="$1"
    mkdir -p "$ROOT$(dirname "$rel")"
    cat > "$ROOT$rel"
    chmod 0755 "$ROOT$rel"
}

# Build minimal realistic mock sysfs/procfs
mkfile /proc/sys/kernel/random/boot_id "11111111-2222-3333-4444-555555555555"
mkfile /proc/meminfo $'MemTotal:       16000000 kB\nMemAvailable:   12000000 kB\nSwapTotal:       4194300 kB\nSwapFree:        4194300 kB'
mkfile /proc/swaps $'Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n/dev/zram0                              partition\t4194300\t\t0\t\t-2'
mkfile /proc/pressure/memory $'some avg10=0.00 avg60=0.00 avg300=0.00 total=0\nfull avg10=0.00 avg60=0.00 avg300=0.00 total=0'
mkfile /proc/sys/vm/swappiness "60"
mkfile /proc/sys/vm/page-cluster "3"
mkfile /proc/sys/vm/dirty_writeback_centisecs "500"
mkfile /proc/sys/vm/dirty_expire_centisecs "3000"
mkfile /proc/sys/vm/laptop_mode "0"
mkfile /proc/sys/kernel/nmi_watchdog "1"

mkfile /sys/class/power_supply/AC/type "Mains"
mkfile /sys/class/power_supply/AC/online "0"
mkfile /sys/class/power_supply/BAT0/type "Battery"
mkfile /sys/class/power_supply/BAT0/status "Discharging"
mkfile /sys/class/power_supply/BAT0/capacity "75"
mkfile /sys/class/power_supply/BAT0/energy_now "30000000"
mkfile /sys/class/power_supply/BAT0/energy_full "40000000"
mkfile /sys/class/power_supply/BAT0/power_now "10000000"

mkfile /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq "1800000"
mkfile /sys/devices/system/cpu/cpufreq/policy0/scaling_driver "intel_pstate"
mkfile /sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors "performance powersave"
mkfile /sys/devices/system/cpu/cpufreq/policy0/scaling_governor "performance"
mkfile /sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference "balance_performance"
mkfile /sys/devices/system/cpu/cpufreq/policy0/energy_performance_available_preferences "performance balance_performance balance_power power"
mkfile /sys/devices/system/cpu/intel_pstate/no_turbo "0"

mkfile /sys/module/pcie_aspm/parameters/policy "[default] performance powersave powersupersave"
mkfile /sys/class/backlight/intel_backlight/type "raw"
mkfile /sys/class/backlight/intel_backlight/max_brightness "1000"
mkfile /sys/class/backlight/intel_backlight/brightness "800"

mkdir -p "$ROOT/sys/class/net/wlan0/wireless"
mkdir -p "$ROOT/tmp"
printf 'off\n' > "$ROOT/tmp/iw_wlan0"
mkscript /usr/sbin/iw <<'EOF'
#!/bin/sh
# Handles: iw dev <iface> get power_save | iw dev <iface> set power_save <on|off>
ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
STATE="$ROOT_DIR/tmp/iw_$2"
if [ -f "$ROOT_DIR/tmp/iw_fail" ]; then
    exit 1
fi
if [ "$3" = "get" ] && [ "$4" = "power_save" ]; then
    val=$(cat "$STATE" 2>/dev/null || echo off)
    echo "Power save: $val"
    exit 0
elif [ "$3" = "set" ] && [ "$4" = "power_save" ]; then
    printf '%s\n' "$5" > "$STATE"
    exit 0
fi
exit 1
EOF

mkfile /run/tlp/lock "1234"

echo "=== CLI test 1: --root + --dry-run ==="
"$BIN" --root "$ROOT" --dry-run preset balanced >/dev/null
[ "$(cat "$ROOT/sys/devices/system/cpu/cpufreq/policy0/scaling_governor")" = "performance" ]
[ ! -e "$ROOT/run/powertune.state" ]

echo "=== CLI test 2: POWERTUNE_ROOT status --json ==="
JSON_OUT="$(POWERTUNE_ROOT="$ROOT" "$BIN" status --json)"
printf '%s\n' "$JSON_OUT" | grep -q '"governor"'
printf '%s\n' "$JSON_OUT" | grep -q '"performance"'
if command -v python3 >/dev/null 2>&1; then
    printf '%s\n' "$JSON_OUT" | python3 -c 'import json,sys; d=json.load(sys.stdin); assert isinstance(d, dict)'
fi

echo "=== CLI test 3: audit detects conflict ==="
AUDIT_OUT="$("$BIN" --root "$ROOT" audit 2>&1 || true)"
printf '%s\n' "$AUDIT_OUT" | grep -qi "tlp"

echo "=== CLI test 4: preset balanced ==="
"$BIN" --root "$ROOT" preset balanced >/dev/null
[ "$(cat "$ROOT/sys/devices/system/cpu/cpufreq/policy0/scaling_governor")" = "powersave" ]
[ "$(cat "$ROOT/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference")" = "balance_power" ]
[ "$(cat "$ROOT/proc/sys/vm/swappiness")" = "120" ]
[ "$(cat "$ROOT/tmp/iw_wlan0")" = "on" ]
[ -f "$ROOT/run/powertune.state" ]

echo "=== CLI test 5: set wifi off then set wifi on ==="
"$BIN" --root "$ROOT" set wifi off >/dev/null
[ "$(cat "$ROOT/tmp/iw_wlan0")" = "off" ]
"$BIN" --root "$ROOT" set wifi on >/dev/null
[ "$(cat "$ROOT/tmp/iw_wlan0")" = "on" ]

echo "=== CLI test 6: restore ==="
"$BIN" --root "$ROOT" restore >/dev/null
[ "$(cat "$ROOT/sys/devices/system/cpu/cpufreq/policy0/scaling_governor")" = "performance" ]
[ "$(cat "$ROOT/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference")" = "balance_performance" ]
[ "$(cat "$ROOT/proc/sys/vm/swappiness")" = "60" ]
[ "$(cat "$ROOT/tmp/iw_wlan0")" = "off" ]
[ ! -e "$ROOT/run/powertune.state" ]

echo "=== CLI test 7: invalid --brightness abc ==="
if "$BIN" --root "$ROOT" --brightness abc preset max >/dev/null 2>&1; then
    echo "FAIL: invalid --brightness abc should have exited non-zero" >&2
    exit 1
fi

echo "=== CLI test 8: apply failure exit code ==="
touch "$ROOT/tmp/iw_fail"
if "$BIN" --root "$ROOT" set wifi on >/dev/null 2>&1; then
    echo "FAIL: failing wifi apply should have exited non-zero" >&2
    exit 1
fi
rm -f "$ROOT/tmp/iw_fail"
"$BIN" --root "$ROOT" restore >/dev/null

echo "=== CLI test 9: presets list and bare command ==="
PRESETS_OUT="$("$BIN" --root "$ROOT" presets)"
for name in "Power saver" "Balanced" "Performance" "Ultra performance"; do
    printf '%s\n' "$PRESETS_OUT" | grep -q "$name"
done
"$BIN" --root "$ROOT" presets --json | python3 -c 'import json,sys; d=json.load(sys.stdin); assert len(d["presets"]) == 4'
BARE_OUT="$("$BIN" --root "$ROOT")"
printf '%s\n' "$BARE_OUT" | grep -q "Ultra performance"
printf '%s\n' "$BARE_OUT" | grep -q "Options audit"
printf '%s\n' "$BARE_OUT" | grep -q "cstates"

echo "=== CLI test 10: preset performance and ultra ==="
mkfile /sys/firmware/acpi/platform_profile_choices "quiet balanced performance"
mkfile /sys/firmware/acpi/platform_profile "quiet"
"$BIN" --root "$ROOT" preset performance >/dev/null
[ "$(cat "$ROOT/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference")" = "performance" ]
[ "$(cat "$ROOT/sys/firmware/acpi/platform_profile")" = "performance" ]
"$BIN" --root "$ROOT" preset 4 >/dev/null
[ "$(cat "$ROOT/sys/module/pcie_aspm/parameters/policy")" = "performance" ]
[ "$(cat "$ROOT/tmp/iw_wlan0")" = "off" ]
"$BIN" --root "$ROOT" presets | grep -q '^  \* 4'
"$BIN" --root "$ROOT" restore >/dev/null
[ "$(cat "$ROOT/sys/firmware/acpi/platform_profile")" = "quiet" ]
[ "$(cat "$ROOT/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference")" = "balance_performance" ]

echo "=== CLI test 11: set levels ==="
"$BIN" --root "$ROOT" set epp ultra >/dev/null
[ "$(cat "$ROOT/sys/devices/system/cpu/cpufreq/policy0/energy_performance_preference")" = "performance" ]
"$BIN" --root "$ROOT" audit | grep -E '^  epp ' | grep -q ultra
if "$BIN" --root "$ROOT" set brightness perf >/dev/null 2>&1; then
    echo "FAIL: brightness has no perf level and should be rejected" >&2
    exit 1
fi
"$BIN" --root "$ROOT" set all perf >/dev/null
"$BIN" --root "$ROOT" restore >/dev/null

echo "=== CLI test 12: unknown preset ==="
if "$BIN" --root "$ROOT" preset bogus >/dev/null 2>&1; then
    echo "FAIL: unknown preset should fail" >&2
    exit 1
fi

echo "ALL CLI INTEGRATION TESTS PASSED"
