# powertune

A lightweight, pure-C Linux power, performance, and memory tuner with a command-line interface (`powertune`), an interactive ncurses interface (`powertune-tui`), and an event-driven systemd daemon.

It reads and writes Linux `sysfs`/`procfs` knobs directly with no heavy runtime daemon stack (no D-Bus, polkit, or Python), records every original setting in an atomic, `flock`-locked state file (`/run/powertune.state`), and cleanly restores the system on `powertune restore` or daemon exit.

---

## Use Cases

- **Automatic laptop battery optimization**: Run `powertune daemon` under systemd to react instantly to AC/battery and hardware hotplug kernel uevents (`AF_NETLINK`) without busy polling.
- **Drop-in `power-profiles-daemon` / `tlp` replacement**: Switch between four opinionated modes (`Power saver`, `Balanced`, `Performance`, `Ultra performance`) from a terminal, desktop bar, keybind, or `powertune-tui`.
- **On-demand AC performance boost**: Uncap GPU clocks, raise Intel RAPL PL1/PL2 power limits, lock the `performance` governor, enable transparent huge pages (`always`), and optionally trim page caches for heavy compiling, gaming, or local LLM workloads.
- **Safe experimentation & inspection**: Audit hardware support and conflicting services (`powertune audit`), preview exact sysfs/procfs writes (`--dry-run`), toggle individual subsystems (`powertune set`), and revert everything (`powertune restore`).
- **Scriptable telemetry**: Query battery wattage/time-remaining, CPU driver/governor/EPP, GPU clocks, PCIe ASPM, ZRAM/RAM usage, and top CPU/RAM processes in human-readable or `--json` form without root.

---

## Key Features

- **19 independent tuning options** across 5 categorical levels (`off`, `balanced`, `max`, `perf`, `ultra`) and **4 built-in presets** (`saver`, `balanced`, `performance`, `ultra`).
- **Non-destructive v2 state tracking** (`/run/powertune.state`):
  - Captures original values before mutating any knob, escaping `\t`, `\n`, `\r`, and `\\`.
  - Uses `flock` on `/run/powertune.lock` and atomic `mkstemp` + `rename` writes so concurrent invocations do not corrupt state.
  - Validates `/proc/sys/kernel/random/boot_id` on load so stale state from a previous boot is ignored.
  - Restores in two passes (`restore_all()`) so interdependent knobs (such as EPP locked while the `performance` governor is active) revert cleanly, and drops hot-unplugged `ENOENT`/`ENODEV` devices without failing.
- **Multi-hardware & Linux setup awareness**:
  - **Intel**: `intel_pstate` active/passive, `energy_perf_bias` (EPB) fallback, `i915` (`gt_*_freq_mhz`) and `xe` (`device/tile*/gt*/freq0/*`) GPU frequency scaling, Intel RAPL package power limits (`intel-rapl:N`, `intel-rapl-mmio:N`), HWP dynamic boost, and generic `type=raw` sysfs backlights (e.g., `intel_backlight`).
  - **AMD**: `amd_pstate_epp` / `amd-pstate-epp` (active EPP), passive `amd-pstate` / `acpi-cpufreq` (`schedutil`/`ondemand`/`conservative` instead of pinning `powersave`), `cpufreq/boost` and per-policy `boost`, and `amdgpu` DPM (`power_dpm_force_performance_level`, `power_dpm_state`).
  - **ARM64 / Apple Silicon**: Generic passive `cpufreq` fallback (`schedutil`/`ondemand`/`conservative`, e.g., `scmi-cpufreq` or `cppc_cpufreq`), USB-C PD (`USB`, `USB_PD`, `USB_C`, `USB_PD_DRP`) AC detection, and graceful `[N/A]` handling when x86-specific knobs (`nmi_watchdog`, `platform_profile`, RAPL) are absent.
  - **Dual-battery laptops & desktops**: Aggregates energy/charge (`energy_now` or `charge_now * voltage_now`) and power draw across multiple system batteries while ignoring peripheral batteries (`scope=Device`, such as wireless mice), and operates cleanly on batteryless desktops.
  - **ZRAM-aware VM tuning**: Inspects `/proc/swaps` and `/sys/block/zram*` to distinguish ZRAM-only swap from disk swap.
- **Hardened systemd service & optional `sudoers` rule**: Includes `ExecStopPost` restoration, strict capability bounding, and a minimal `NOPASSWD` sudoers template restricted to `preset 1`–`4` and `restore`.
- **Rootless mock-tree testing**: Supports `--root <dir>` and `POWERTUNE_ROOT=<dir>` across all `/sys`, `/proc`, and `/run` accesses.

---

## Requirements & Dependencies

### Build Dependencies

- C11 compiler (`gcc` or `clang`, configurable via `CC`, default `gcc`)
- `make` and `sed`
- `ncurses` development headers (`pkg-config` `ncursesw` is used when available, falling back to `-lncurses`; e.g., `libncurses-dev` on Debian/Ubuntu or `ncurses-devel` on Fedora)
- Optional: `visudo` (required by `make install-sudoers`)
- Optional for tests (`make test`): `bash`, `python3` (used by [`tests/test_cli.sh`](tests/test_cli.sh) to validate JSON output), and ASan/UBSan support in `CC` (auto-detected; skipped if unsupported)

### Runtime Dependencies

- Linux kernel with `sysfs` (`/sys`), `procfs` (`/proc`), and `netlink` (`NETLINK_KOBJECT_UEVENT` for the daemon)
- `libc` (plus `ncurses` shared library for `powertune-tui`)
- Optional CLI tools invoked when present:
  - `iw` or `nmcli` — Wi-Fi power saving beyond `iwlwifi`/`iwlmvm` sysfs module parameters
  - `ethtool` — Ethernet Wake-on-LAN (`wol d`) and Energy Efficient Ethernet (`--set-eee ... eee on`)
  - `sudo` — automatic interactive elevation for `powertune preset`, `powertune restore`, and `powertune-tui`'s simple view

---

## Build & Installation

From the `powertune/` directory:

```sh
make                # builds powertune, powertune-tui, and powertune.service
make test           # runs unit, ASan/UBSan, and CLI integration tests (no root required)
sudo make install   # installs binaries to $(PREFIX)/bin and unit to /etc/systemd/system/
```

Configurable [`Makefile`](Makefile) variables:

| Variable | Default | Purpose |
|---|---|---|
| `CC` | `gcc` | C compiler |
| `CFLAGS` | `-O2 -Wall -Wextra -std=gnu11` | Compiler flags |
| `PREFIX` | `/usr/local` | Install prefix (`$(DESTDIR)$(PREFIX)/bin/...`, substituted into service/sudoers files) |
| `SUDO_GROUP` | `sudo` | Group granted password-less mode switching by `install-sudoers` (use `wheel` on Arch/Fedora) |
| `DESTDIR` | *(empty)* | Staging directory for packaging |

Optional password-less mode switching (whitelists **only** `powertune preset 1`–`4` and `powertune restore` via [`powertune.sudoers.in`](powertune.sudoers.in) and validates with `visudo -cf`):

```sh
sudo make install-sudoers                   # Debian/Ubuntu ('sudo' group)
sudo make install-sudoers SUDO_GROUP=wheel  # Arch/Fedora ('wheel' group)
```

Uninstall and cleanup:

```sh
sudo make uninstall # removes installed binaries, systemd unit, and /etc/sudoers.d/powertune
make clean          # removes powertune, powertune-tui, and powertune.sudoers
make -C tests clean # removes test binaries (test_core, test_core_san, powertune_cli)
```

---

## Presets & Options

### Levels

Options support categorical levels rather than a single linear scale:

| Level | `set` argument | Meaning |
|---|---|---|
| `off` | `off`, `0`, `false` | Untouched (restores recorded original values) |
| `balanced` | `balanced`, `bal`, `1`, `on`, `true` | Moderate power saving |
| `max` | `max`, `2`, `saver` | Maximum power saving |
| `perf` | `perf`, `performance`, `3` | Tuned for speed (turbo on, performance EPP/profile, uncapped GPU boost/max) |
| `ultra` | `ultra`, `4` | Pushed to hardware limits (`performance` governor, no runtime PM, raised RAPL/clock floor) |

Not every option supports every level (`brightness`, `writeback`, and `eth_pm` have no `perf`/`ultra` levels; `cpu_floor` and `cstates` have no `balanced`/`max` levels).

### Built-in Presets

| `#` | Key | Name | Aliases | What it sets |
|---|---|---|---|---|
| `1` | `saver` | **Power saver** | `max`, `max saver`, `max-saver`, `powersave`, `power-saver`, `battery`, `low` | Sets the 16 original power-saving options (`cpu_gov` through `eth_pm`) to `max`, including turbo off, quiet firmware profile, and screen dimmed. Leaves `rapl`, `cpu_floor`, and `cstates` untouched (`off`). |
| `2` | `balanced` | **Balanced** | `bal` | Sets `cpu_gov`, `epp`, `gpu_pm`, `pcie_aspm`, `pci_pm`, `sata_alpm`, `vm_mem`, `writeback`, `nmi`, `audio`, `usb`, `wifi`, and `eth_pm` to `balanced`. Leaves `turbo`, `platform`, `brightness`, `rapl`, `cpu_floor`, and `cstates` untouched. |
| `3` | `performance` | **Performance** | `perf` | Sets `epp`, `turbo`, `platform`, `gpu_pm`, and `cpu_floor` to `perf`; leaves all other options at their original values. Intended for AC power or heavy work (compiling, LLMs). |
| `4` | `ultra` | **Ultra performance** | `ultra-performance`, `ultra performance`, `extreme` | Sets all 15 options that have an `ultra` level (`cpu_gov`, `epp`, `turbo`, `platform`, `gpu_pm`, `pcie_aspm`, `pci_pm`, `sata_alpm`, `vm_mem`, `nmi`, `audio`, `usb`, `wifi`, `rapl`, `cpu_floor`) to `ultra`. Excludes `cstates`. Hot, loud, and AC-only. |

Unambiguous prefixes of length ≥ 3 (e.g., `sav`, `perfor`, `ult`) are also accepted by `preset_find()`.

### Managed Options (19 Total)

Run `powertune audit` to inspect hardware availability and supported levels on your machine.

#### Power-saving levels (`balanced` / `max`)

| Key | Balanced (`1`) | Max (`2`) | Sysfs / Procfs / Tool Details |
|---|---|---|---|
| `cpu_gov` | `powersave` (active EPP) or `schedutil`/`ondemand`/`conservative` | same | Scans `cpufreq/policy*` (fallback `cpu*/cpufreq`). Active EPP drivers (`intel_pstate`, `amd_pstate_epp`, `amd-pstate-epp` with `energy_performance_preference`) get `powersave`; passive/AMD/ARM64 drivers avoid pinning min clock. |
| `epp` | `balance_power` (fallback `power`) / EPB `8` | `power` (fallback `balance_power`) / EPB `15` | Checks `energy_performance_available_preferences`; falls back to `cpu*/power/energy_perf_bias`. |
| `turbo` | `no_turbo=1` / `boost=0` | same | Sets `intel_pstate/no_turbo`, `cpufreq/boost`, and `cpufreq/policy*/boost`. |
| `platform` | `quiet` -> `cool` -> `low-power` -> `balanced` | `low-power` -> `cool` -> `quiet` | Uses `/sys/firmware/acpi/platform_profile` (or `/sys/class/platform-profile/*/profile`), choosing the first match in `_choices`/`choices`. |
| `gpu_pm` | `power/control=auto` + mid clock cap | `power/control=auto` + low clock cap | **i915**: boost=`RP1` (≥`RPn`), max=`(RP1+RP0)/2` (`balanced`) or `RP1` (`max`). **xe**: `max_freq`=`rpn+(rp0-rpn)/2` (`balanced`) or `rpn+(rp0-rpn)/4` (`max`). **amdgpu**: `power_dpm_force_performance_level`=`auto`/`low`, `power_dpm_state`=`battery`. |
| `pcie_aspm` | `powersave` | `powersupersave` | Sets `/sys/module/pcie_aspm/parameters/policy` when unlocked by firmware/kernel. |
| `pci_pm` | `power/control=auto` | same | Covers `/sys/bus/pci/devices/*` (excluding display `0x03*`, audio `0x0401*`/`0x0403*`, and Ethernet `0x0200*` owned by dedicated options), `/sys/class/nvme/*/device`, and `/sys/bus/i2c/devices/*`. |
| `sata_alpm` | `med_power_with_dipm` (fallback `medium_power`) | `min_power_with_partial` (fallback `min_power`) | Sets `/sys/class/scsi_host/host*/link_power_management_policy`. |
| `brightness` | dims to `--brightness`% (default `40%`) | same | Prefers `type=raw` backlights; respects `dim_only` (`--brighten` allows raising). |
| `vm_mem` | ZRAM-only: `swappiness=120`, `page-cluster=0`; otherwise: `swappiness=10`, `vfs_cache_pressure=50` (+ `page-cluster=0` if ZRAM present) | ZRAM-only: `swappiness=150`, `page-cluster=0`; otherwise: `swappiness=10`, `vfs_cache_pressure=50` (+ `page-cluster=0` if ZRAM present); also sets THP from `[always]` to `madvise` | Auto-detects ZRAM vs. disk swap via `/proc/swaps` and `/sys/block/zram*`. |
| `writeback` | `dirty_writeback=1500`, `dirty_expire=3000`, `laptop_mode=5` | `dirty_writeback=6000`, `dirty_expire=6000`, `laptop_mode=5` | Reduces periodic storage flush wakeups under `/proc/sys/vm/`. |
| `nmi` | `nmi_watchdog=0` | same | Disables `/proc/sys/kernel/nmi_watchdog` where present. |
| `audio` | `power_save=1`, `power_save_controller=Y`, PCI audio `auto` | same | Covers `snd_hda_intel`, `snd_ac97_codec`, and PCI `0x0401*`/`0x0403*` controllers. |
| `usb` | `power/control=auto` | same | Skips root hubs (`usb*`), HID (`03`), USB audio (`01`), and hubs (`09`) hosting HID/audio descendants. |
| `wifi` | `iwlwifi/power_save=1`, `iwlmvm/power_scheme=3`, `iw`/`nmcli` power save on | same | Uses `iw dev <iface> set power_save on`, falling back to `nmcli` (`802-11-wireless.powersave=3`) when `iw` is absent. |
| `eth_pm` | `power/wakeup=disabled`, `power/control=auto`, WoL `d`, EEE `on` | same | Excludes `lo` and wireless NICs; uses `ethtool` when available for WoL and EEE. |
| `rapl` | PL1 = 80% of original (floor 5 W) | PL1 = 60% of original (floor 5 W) | Top-level Intel RAPL package zones (`intel-rapl:N`, `intel-rapl-mmio:N`) under `/sys/class/powercap/`. |

#### Performance levels (`perf` / `ultra`)

| Key | Perf (`3`) | Ultra (`4`) |
|---|---|---|
| `cpu_gov` | `performance` governor | same (holds every core at top clock) |
| `epp` | `performance` (fallback `balance_performance`) / EPB `0` | same |
| `turbo` | `no_turbo=0` / `boost=1` (forced on) | same |
| `platform` | `performance` (fallback `balanced-performance`) | same |
| `gpu_pm` | **i915**: max & boost=`RP0`; **xe**: `max_freq`=`rp0_freq`; **amdgpu**: DPM `auto` + state `performance` | **i915**: also `gt_min_freq_mhz`=`RP1` & `power/control=on`; **xe**: also `min_freq`=`rpe_freq` (or midpoint) & `power/control=on`; **amdgpu**: DPM `high` + state `performance` + `power/control=on` |
| `pcie_aspm` | `performance` | same |
| `pci_pm` | `power/control=on` | same |
| `sata_alpm` | `max_performance` | same |
| `vm_mem` | THP `always` (if supported); `swappiness=10` if disk swap present | same |
| `nmi` | `nmi_watchdog=0` | same |
| `audio` | `power_save=0`, `power_save_controller=N`, PCI audio `on` | same |
| `usb` | `power/control=on` on all USB devices (no HID/audio exclusions) | same |
| `wifi` | `iwlwifi/power_save=0`, `iwlmvm/power_scheme=1`, `iw`/`nmcli` power save off | same |
| `rapl` | PL1 raised up to original PL2 (capped by `max_power_uw`) | PL2 raised to `max_power_uw`, PL1 raised up to new PL2 |
| `cpu_floor` | `intel_pstate/hwp_dynamic_boost=1` | also raises `cpufreq/policy*/scaling_min_freq` to `base_frequency` |
| `cstates` | disables `cpuidle` states with `latency > 200` us | disables `cpuidle` states with `latency > 20` us (not in any preset) |

`brightness`, `writeback`, and `eth_pm` do not support `perf` or `ultra`.

---

## CLI Usage

```sh
powertune                               # status + presets (no root)
sudo powertune                          # status + presets + full 19-option audit
powertune status [--json]               # battery, CPU, GPU, ASPM, ZRAM/RAM (+ top 5 procs in text mode)
powertune presets [--json]              # list the 4 presets and mark active preset
powertune top [--count N] [--json]      # top processes by CPU% and RAM (default N=15, range 1-1000)
powertune audit [--json]                # option status, supported levels, and conflicting daemons
powertune preset <name|1..4>            # apply preset (auto-runs sudo interactively if needed)
powertune restore                       # restore every modified setting (auto-runs sudo if needed)
sudo powertune apply [--battery]        # apply --preset (default: saver) only if on battery (or --battery)
sudo powertune set <opt|all> <level>    # set one option (or 'all' supporting that level)
sudo powertune trim [--force] [--json]  # pressure-aware page cache drop & memory compaction
sudo powertune daemon [options]         # event-driven AC/battery & hotplug daemon
```

### Options & Environment

| Flag / Env | Description |
|---|---|
| `--root <dir>` / `POWERTUNE_ROOT=<dir>` | Prefix all `/sys`, `/proc`, and `/run` paths (and tool lookups in `<root>/{usr/sbin,sbin,usr/bin,bin}`) for rootless testing. |
| `--dry-run` | Simulate `apply`, `preset`, `set`, `restore`, or `trim` without root or writing sysfs/state (supports `--json`). |
| `--json` | Machine-readable JSON output for `status`, `presets`, `top`, `audit`, `trim`, and `--dry-run`. |
| `--preset <name\|1..4>` | Battery preset used by `apply` and `daemon` (default: `saver`). |
| `--ac-preset <name\|1..4>` | `daemon` only: preset to apply on AC power (default: restore original settings). |
| `--brightness <1-100>` | Screen brightness target percentage (default: `40`; persisted in `/run/powertune.state` across commands unless overridden). |
| `--brighten` | Allow `brightness` option to raise an already dimmer screen (disables `dim_only`). |
| `--battery` | `apply` only: apply even while on AC power. |
| `--force` | `trim` only: drop page caches and compact memory even when RAM is healthy. |
| `--count <1-1000>` | `top` only: number of processes per table (default: `15`). |
| `--interval <0-86400>` | `daemon` only: fallback poll interval in seconds (`0` = netlink uevent-only mode, default: `60`). |
| `--once` | `daemon` only: run one evaluation pass and exit. |
| `-h`, `--help` | Show CLI usage help. |
| `POWERTUNE_NO_SUDO` | When set, disables automatic `execvp("sudo", ...)` re-exec for `preset` and `restore`. |

`set` accepts canonical option keys (case-insensitive, `-` treated as `_`), aliases (`gov`/`governor`/`cpu`, `boost`, `aspm`, `pci`/`nvme`, `sata`/`alpm`, `gpu`, `dim`/`screen`/`backlight`, `swappiness`/`vm`/`zram`, `dirty`, `watchdog`, `eth`/`ethernet`), or a unique case-insensitive substring of an option's display name.

Exit codes: `0` on success, `1` on runtime/apply/restore/trim/daemon error, `2` on invalid CLI arguments.

---

## Interactive TUI (`powertune-tui`)

```sh
powertune-tui            # simple view: pick Power saver / Balanced / Performance / Ultra
sudo powertune-tui       # full view: live telemetry + presets + all 19 low-level options
powertune-tui --simple   # force simple view even when running as root
```

`powertune-tui` refreshes telemetry once per second and handles terminal resize (`KEY_RESIZE`) and clean `SIGINT`/`SIGTERM`/`SIGHUP` shutdown. Setting `POWERTUNE_ROOT=<dir>` enables the full view without root for testing.

### Simple View (default for non-root users)

Applies modes by invoking `powertune preset <1-4>` or `powertune restore` via `sudo -n` (silently if `install-sudoers` was run, or temporarily suspending curses to prompt for your `sudo` password):

- **Select**: `Up`/`Down` or `j`/`k`
- **Apply**: `Enter`, `Space`, `1`–`4`, or left-click a preset
- **Restore originals**: `r` / `R`
- **Refresh**: `f` / `F`
- **Quit**: `q` / `Q`

### Full View (`sudo powertune-tui`)

- **Navigate options**: `Up`/`Down`, `j`/`k`, `PgUp`/`PgDn`, `Home`/`End`, or mouse wheel
- **Cycle option level**: `Space`, `Enter`, or left-click an option (`[   ]` -> `[BAL]` -> `[MAX]` -> `[PRF]` -> `[ULT]` -> `[   ]`, skipping levels an option does not support; `[N/A]` for unsupported hardware, `[PRT]` for partial)
- **Step level / adjust brightness**: `+`/`=` and `-`/`_` adjust `--brightness` in `5%` steps when focused on *Dim screen* (brightening automatically if `+` is pressed while active), or step other options cleanly across all supported levels (`OFF` <-> `BAL` <-> `MAX` <-> `PERF` <-> `ULTRA`)
- **Presets & actions**: `1`–`4` or left-click a preset button to apply, `r`/`R` to restore all settings, `f`/`F`/`Ctrl-L` for immediate refresh, `Esc` (or any key) to dismiss hover popups, `q`/`Q` to quit
- **Mouse hover**: Hovering over options or presets displays descriptions in the info box / floating popup (requires a terminal supporting xterm mouse motion mode `1003`)

---

## Event-Driven Daemon & systemd Service

`powertune daemon` uses `poll()` over a `NETLINK_KOBJECT_UEVENT` socket and a signal pipe (`SIGINT`/`SIGTERM` restore all changes and exit; `SIGHUP` re-evaluates power state and re-applies) with a configurable fallback interval (`--interval 60`, or `0` for uevent-only mode; falls back to `60s` if netlink is unavailable):

- Switches to `--preset` (default `saver`) on battery; on AC applies `--ac-preset` if configured, otherwise restores original settings.
- Re-applies active options (`core_reapply_active()`) when `usb`, `net`, `drm`, `pci`, or `cpu` hotplug uevents arrive while a profile is active.

Enable with systemd:

```sh
sudo make install
sudo systemctl daemon-reload
sudo systemctl enable --now powertune.service
```

Configure flags in `/etc/default/powertune` (read via `EnvironmentFile=-/etc/default/powertune`):

```sh
POWERTUNE_OPTS="--preset balanced --brightness 50 --interval 60"
# Or manage both battery and AC profiles (e.g., replacing power-profiles-daemon):
POWERTUNE_OPTS="--preset balanced --ac-preset performance"
```

### Replacing `power-profiles-daemon`

`powertune audit` actively warns if `tlp`, `power-profiles-daemon`, `tuned`, or `laptop-mode-tools` appear active under `/run` (including dangling `/run/systemd/units/invocation:*.service` symlinks), because concurrent daemons overwrite the same EPP and firmware-profile knobs and invalidate powertune's recorded originals.

To switch from `power-profiles-daemon` to `powertune`:

```sh
sudo powertune restore
sudo systemctl disable --now power-profiles-daemon
sudo systemctl mask power-profiles-daemon
sudo make install install-sudoers
echo 'POWERTUNE_OPTS="--preset balanced --ac-preset performance"' | sudo tee /etc/default/powertune
sudo systemctl enable --now powertune.service
```

Trigger mode switches from a window manager keybind or status bar using the sudoers-whitelisted commands:

```sh
sudo -n powertune preset 3    # 1=Power saver, 2=Balanced, 3=Performance, 4=Ultra
sudo -n powertune restore
```

---

## Opinionated Design Choices & Personal Assumptions

These tools are written by AkshSujanani primarily for personal Linux systems, and several behaviors in the codebase reflect opinionated choices rather than generic abstractions:

- **Direct sysfs/procfs ownership with zero daemon stack**: Everything is self-contained C manipulating `/sys` and `/proc` directly (avoiding D-Bus, polkit, or Python). It assumes exclusive control over power knobs and treats `tlp`, `power-profiles-daemon`, `tuned`, and `laptop-mode-tools` as conflicts rather than cooperating with them.
- **Safety-first exclusions & defaults**:
  - Screen dimming defaults to `40%` and `dim_only=true` (never brightens unless `--brighten` or `+` in the TUI is used) and prefers `type=raw` backlights over `acpi_video0`.
  - USB autosuspend skips HID devices, USB audio devices, and hubs hosting either, avoiding input/audio wake stutter.
  - `cstates` (deep idle state disabling) is intentionally omitted from all presets so users don't accidentally hurt idle battery life or thermal/turbo headroom.
  - `Power saver` leaves RAPL limits untouched (even though `rapl` supports `balanced`/`max` via `set` or TUI), while `Performance` avoids touching runtime PM, governor, or RAPL to stay practical for daily AC use.
  - `powertune trim` refuses to drop page caches on healthy systems (`MemAvailable >= 25%` of `MemTotal`, PSI `some avg10 < 5.0`, and PSI `full avg10 < 1.0`) unless `--force` is given.
- **Workload & hardware bias**:
  - `vm_mem` `perf`/`ultra` sets transparent huge pages to `always` explicitly for large in-memory workloads (such as local LLMs and VMs), while saver levels prioritize ZRAM compression (`swappiness` `120`–`150`, `page-cluster=0`) when ZRAM-only swap is detected.
  - Hardware tuning targets modern Intel (`intel_pstate`, `i915`/`xe`, RAPL), AMD (`amd_pstate_epp`/`amd-pstate-epp`, `amd-pstate`, `amdgpu`), and Apple Silicon / ARM64 (`scmi-cpufreq`, `USB_PD`) machines, plus multi-battery ThinkPad layouts.
- **Debian/systemd/sudoers defaults**: `Makefile` defaults to `PREFIX=/usr/local` and `SUDO_GROUP=sudo`, and [`powertune.service.in`](powertune.service.in) hardens the service with `CapabilityBoundingSet=CAP_SYS_ADMIN CAP_NET_ADMIN CAP_DAC_OVERRIDE` and `RestrictAddressFamilies=AF_NETLINK AF_UNIX`.
- **Two-tier privilege ergonomics**: `powertune preset` and `powertune restore` automatically re-exec via `sudo` on interactive TTYs, and `powertune-tui` drops to a simple 4-button preset picker for normal users while reserving the 19-option grid for root.

---

## Project Layout

```text
powertune/
├── Makefile                # Build, install, install-sudoers, uninstall, test, clean targets
├── core.h                  # Option/preset enums, SysInfo/DryRunItem/TrimResult/AuditConflict APIs
├── core.c                  # 19 option handlers, presets, v2 flock state tracking, telemetry, trim, audit
├── powertune.c             # CLI subcommands, JSON output, dry-run formatting, uevent daemon
├── tui.c                   # ncurses TUI (simple sudo mode picker + full 19-option interactive view)
├── powertune.service.in    # Hardened systemd unit template (@PREFIX@)
├── powertune.sudoers.in    # NOPASSWD sudoers template for preset 1..4 and restore (@PREFIX@, @SUDO_GROUP@)
└── tests/
    ├── Makefile            # Builds & runs test_core, test_core_san (ASan/UBSan), and powertune_cli
    ├── test_core.c         # Rootless unit tests across 5 mock hardware profiles + concurrency stress
    └── test_cli.sh         # Rootless CLI integration tests using --root and POWERTUNE_ROOT
```

Quick file links: [`Makefile`](Makefile) · [`core.h`](core.h) · [`core.c`](core.c) · [`powertune.c`](powertune.c) · [`tui.c`](tui.c) · [`powertune.service.in`](powertune.service.in) · [`powertune.sudoers.in`](powertune.sudoers.in) · [`tests/Makefile`](tests/Makefile) · [`tests/test_core.c`](tests/test_core.c) · [`tests/test_cli.sh`](tests/test_cli.sh)

---

## Testing

All tests are **completely rootless**: they populate isolated temporary mock `/sys`, `/proc`, `/run`, and fake tool directories (`/usr/sbin/{iw,nmcli,ethtool}`) using `core_set_root()`, `POWERTUNE_ROOT`, and `--root`.

Run the full suite from `powertune/`:

```sh
make test
```

Or run directly from `powertune/tests/` (which builds with `-Werror` enabled by default):

```sh
make -C tests test
```

What the suite covers:

- [`tests/test_core.c`](tests/test_core.c) (`test_core` and ASan/UBSan-instrumented `test_core_san`):
  - `POWERTUNE_ROOT` environment fallback
  - Mock hardware profiles: Intel hybrid laptop (`i915`, ZRAM, HID/audio/hub USB exclusions, PCI ownership exclusions, raw vs. firmware backlight), AMD laptop (`charge_now`/negative `current_now`, `amd-pstate`, EPB fallback, `amdgpu`, disk swap), dual-battery ThinkPad (`BAT0`+`BAT1` aggregation ignoring `scope=Device`), ARM64 / Apple Silicon (`USB_PD`, `scmi-cpufreq`, `nmcli` Wi-Fi fallback, graceful `[N/A]` skipping), and batteryless desktop/mini-PC (`eth_pm` + `ethtool`)
  - State v2 `\t`/`\n`/`\\` round-trip escaping and `boot_id` mismatch invalidation
  - Partial write/restore error retention, `iw` tool failure handling, and hot-unplugged `ENOENT` cleanup
  - `core_reapply_active()` on hotplugged USB/NIC devices
  - `core_trim_memory()` threshold skipping, low-RAM/high-PSI trimming, and `--force`
  - `core_detect_conflicts()` detection of active services and dangling systemd `invocation:*` symlinks
  - `performance` and `ultra` presets, RAPL PL1/PL2 scaling, `cpu_floor`, `cstates`, and `--dry-run`
  - 6-process `fork()` concurrency stress verifying `flock` locking and state integrity
- [`tests/test_cli.sh`](tests/test_cli.sh) (`powertune_cli`):
  - 12 end-to-end CLI integration tests covering `--root` + `--dry-run`, `POWERTUNE_ROOT` `status --json`, `audit` conflict detection, `preset balanced`/`performance`/`4`, `set` level validation (`off`/`on`/`ultra`/`perf`/`all`), `restore`, `presets` (`--json` + bare command), and non-zero error exit codes.
