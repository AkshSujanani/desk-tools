# hypr-orient

A lightweight Lua CLI and interactive TUI for switching Hyprland monitors between **Landscape** (`0°`, Wayland transform `0`) and **Landscape Flipped** (`180°`, Wayland transform `2` — rotated 180°, not mirrored).

Built with zero external Lua libraries, Python, or Node.js. It interacts directly with Hyprland's JSON and Lua interfaces (`hyprctl -j monitors all` and `hyprctl eval`) and manages raw terminal I/O over `/dev/tty` using `stty` and `dd`.

---

## Use Cases

- **Inverted or upside-down displays:** Flip a laptop screen (e.g., tent/stand mode) or external monitor mounted upside-down on a VESA arm by 180° without altering resolution, refresh rate, scale, or multi-monitor coordinates.
- **Safe interactive testing:** Preview orientation changes from a TUI with a **15-second automatic revert countdown** so an unreadable screen never stays stuck.
- **Non-conflicting login & hot-plug persistence:** Re-apply saved orientations after Hyprland startup, config reloads (`hyprctl reload`), or monitor reconnects without writing static `monitor` rules that conflict with existing monitor configs.
- **Keybind & recovery scripting:** Toggle or reset monitors from a terminal, application launcher, Hyprland keybinding, or headless/SSH recovery command (`hypr-orient --normal`).

---

## Key Features

- **Preserves active display layout & color settings:** Re-states every enabled, non-mirroring monitor via `hl.monitor({ ... })` with its live mode, refresh rate, position, scale, color management preset (`cm`), 10-bit depth (`bitdepth = 10`), active VRR (`vrr = 1`), and non-default SDR parameters, changing only the target output's `transform`, then re-reads `hyprctl` to verify the target's transform/mode/scale and all usable monitors' positions did not drift.
- **Interactive TUI with safety revert:** Runs in an alternate screen over `/dev/tty` (even when stdout is redirected or launched via `ghostty -e`), with a 15-second `Keep this orientation?` prompt that automatically reverts unless confirmed with `Y` or `Enter`.
- **Sandboxed, atomic state persistence:** Saves per-connector transforms as a data-only Lua table loaded inside an empty environment (`{}`), writes atomically via a `.tmp` file, and keeps a `.bak` backup.
- **Debounced Hyprland hook:** Listens to `hyprland.start`, `config.reloaded`, and `monitor.added` with a 750 ms oneshot timer so Hyprland's own monitor rules settle before `--restore` runs.
- **Clean install & conflict-aware keybind:** Installs user-locally (no `sudo`), backs up modified files, skips adding `SUPER + SHIFT + O` if already bound, and supports running directly from the source tree.

---

## Requirements & Dependencies

### Runtime

- **Lua 5.3+** (enforced by [`install.sh`](install.sh) via `utf8` and `math.type`; uses bitwise shifts and 4-argument sandboxed `load`; verified on Lua 5.5.0)
- **Hyprland with Lua configuration (`hyprland.lua`)**:
  - Runtime uses `hyprctl -j monitors all` and `hyprctl eval` with `hl.monitor({ ... })`
  - Hook uses `hl.on(...)`, `hl.timer(...)`, `hl.exec_cmd(...)`, `hl.bind(...)`, and `hl.dsp.exec_cmd(...)`
- **POSIX/core utilities:** `stty`, `dd`, `readlink` (`readlink -f`), `mkdir`, `/dev/tty`

### Optional / Integration Tools

- **[Ghostty](https://ghostty.org/):** Assumed by the desktop entry, the default `SUPER + SHIFT + O` Hyprland binding, and automatic GUI fallback when launching `hypr-orient` without a controlling terminal under Wayland (uses `setsid`)
- **`luac`:** Optional syntax check in [`install.sh`](install.sh) (note: required if `install.sh` rewrites the hook to disable a conflicting `SUPER + SHIFT + O` binding)
- **`notify-send`:** Optional desktop notification if launching the TUI fails without a terminal
- **`desktop-file-validate` / `update-desktop-database`:** Optional desktop entry validation/cache refresh during install/uninstall

> **Note on sensors:** `hypr-orient` does **not** use `iio-sensor-proxy` or hardware accelerometers. Orientation changes are triggered manually via the TUI/CLI or restored from saved state.

---

## Installation & Uninstallation

### User-Local Install (Recommended)

```sh
cd hypr-orient
./install.sh          # installs into ~/.local and ~/.config/hypr (no sudo)
hyprctl reload        # activates the hook and keybinding
```

What [`install.sh`](install.sh) installs:

| Path | Purpose |
|---|---|
| `~/.local/bin/hypr-orient` | Executable Lua launcher |
| `${XDG_DATA_HOME:-$HOME/.local/share}/hypr-orient/lib/hypr_orient/*.lua` | Lua modules |
| `${XDG_DATA_HOME:-$HOME/.local/share}/applications/hypr-orient.desktop` | Desktop entry (`Exec=ghostty --title=hypr-orient -e ...`) |
| `${XDG_CONFIG_HOME:-$HOME/.config}/hypr/hypr-orient.lua` | Hyprland hook (auto-restore + `SUPER + SHIFT + O` keybind) |
| `${XDG_CONFIG_HOME:-$HOME/.config}/hypr/hyprland.lua` | Appends a guarded `-- >>> hypr-orient >>>` `pcall(require, "hypr-orient")` block once |

Installer notes:
- Ensure `~/.local/bin` is in your `PATH`.
- Existing `hyprland.lua` and modified `hypr-orient.lua` files are backed up with a `.bak-hypr-orient-YYYYMMDD-HHMMSS` suffix before editing.
- If `hyprland.lua` does not exist, Hyprland hook integration is skipped cleanly (CLI and in-terminal TUI still work).
- Before adding the `SUPER + SHIFT + O` keybinding, `install.sh` queries `hyprctl -j binds` for an existing binding with `modmask == 65` (`SUPER + SHIFT`) and key `O`; if another binding already uses it, the `hl.bind(...)` line is commented out in the installed hook.

### Running Directly from the Source Tree

You can run [`bin/hypr-orient`](bin/hypr-orient) without installing, or symlink it into `PATH`:

```sh
./bin/hypr-orient --list
```

`bin/hypr-orient` resolves symlinks with `readlink -f` and adds `<script_dir>/../lib` ahead of `${XDG_DATA_HOME:-$HOME/.local/share}/hypr-orient/lib` in `package.path`, so a checkout always uses its local `lib/` modules.

### Uninstall

If a display is currently flipped, reset it before uninstalling:

```sh
hypr-orient --normal
./uninstall.sh          # removes program, desktop entry, hook, and loader block; keeps saved state
./uninstall.sh --purge  # also deletes hypr-orient-state.lua and hypr-orient-state.lua.bak
hyprctl reload          # unloads the keybinding from Hyprland
```

[`uninstall.sh`](uninstall.sh) backs up `hyprland.lua` (`.bak-hypr-orient-uninstall-YYYYMMDD-HHMMSS`) before stripping the `-- >>> hypr-orient >>>` block.

---

## Usage

### CLI

```sh
hypr-orient                             # Open interactive TUI (spawns Ghostty if no TTY under Wayland)
hypr-orient --list                      # Alias: -l — list monitors, live state, and saved orientations
hypr-orient --normal [MONITOR] [--save]   # Set MONITOR to Landscape (0°); optionally save for restore
hypr-orient --flipped [MONITOR] [--save]  # Set MONITOR to Landscape Flipped (180°); optionally save
hypr-orient --restore                   # Re-apply saved orientations whose live transform differs (used by hook)
hypr-orient --forget MONITOR            # Remove MONITOR from saved state without changing live orientation
hypr-orient --version                   # Print version (1.0.0)
hypr-orient --help                      # Alias: -h — show usage summary
```

If `MONITOR` is omitted from `--normal` or `--flipped`, `hypr-orient` targets the focused usable (enabled, non-mirroring) monitor, or the first usable monitor if none is focused. `--save` is valid only with `--normal` or `--flipped`.

#### `--list` / `-l` Output

Displays a table with columns `MONITOR`, `ORIENTATION`, `MODE`, `SCALE`, `POSITION`, and `SAVED`:
- `*` next to a monitor name indicates the focused output.
- Disabled or mirroring outputs show `(disabled)` or `(mirroring)` and cannot be rotated directly.
- Disconnected outputs that still have a saved orientation appear as `(disconnected)` with their `SAVED` transform intact.

#### Exit Codes

| Code | Meaning |
|---|---|
| `0` | Success (or Ghostty spawned cleanly in no-TTY mode) |
| `1` | Runtime failure (`hyprctl` error, post-apply invariant mismatch, unreadable state, or internal error) |
| `2` | CLI usage error or no usable terminal available |
| `3` | Hyprland is not running or not reachable |
| `4` | Target monitor not found, disabled, mirroring, no usable monitor exists, or `--forget` target not saved |

### Interactive TUI

Launch with `hypr-orient`, via the desktop entry, or with `SUPER + SHIFT + O`:

| Key | Action |
|---|---|
| `←` / `→` | Cycle through enabled, non-mirroring monitors |
| `↑` / `↓` | Toggle orientation selection |
| `1` / `2` | Select `1 Landscape (0°)` or `2 Landscape Flipped (180°)` |
| `Enter` | Apply selected orientation (temporary until logout or `hyprctl reload`) |
| `S` | Apply (with confirmation if changed) and save persistently |
| `R` | Refresh monitor list and saved state from Hyprland |
| `Q` / `Esc` / `Ctrl-C` | Quit cleanly and restore terminal state |

When a change is applied in the TUI, a 15-second confirmation banner appears:
- Press `Y` or `Enter` to keep the new orientation (and save if `S` was used).
- Press `N`, `Esc`, any other key, or wait 15 seconds to revert automatically.
- If the selected orientation already matches the monitor's current transform, `S` saves it immediately without showing the countdown.

### Recovery

- **Upside-down screen after temporary change:** Wait 15 seconds in the TUI, run `hypr-orient --normal [MONITOR]` (works without a TTY), or run `hyprctl reload` (if unsaved).
- **Garbled terminal after an abrupt kill:** Run `stty sane` or `reset`. (Normal quits, closed terminals, and Lua errors restore `stty -g` and exit the alternate screen automatically via `xpcall`.)

---

## Configuration & Persistence

### Hyprland Hook ([`config/hypr-orient.lua`](config/hypr-orient.lua))

Installed to `${XDG_CONFIG_HOME:-$HOME/.config}/hypr/hypr-orient.lua` and loaded from `hyprland.lua` via `pcall(require, "hypr-orient")`:
- Registers handlers on `hyprland.start`, `config.reloaded`, and `monitor.added` that debounce via a **750 ms** oneshot `hl.timer` before running `~/.local/bin/hypr-orient --restore`.
- Binds `SUPER + SHIFT + O` to `ghostty --title=hypr-orient -e ~/.local/bin/hypr-orient` (unless the key is already bound).

### Saved State (`hypr-orient-state.lua`)

Stored at `${XDG_CONFIG_HOME:-$HOME/.config}/hypr/hypr-orient-state.lua` (created on first `--save` or `S`):

```lua
-- Generated by hypr-orient. Saved display orientations.
-- transform: 0 = Landscape, 2 = Landscape Flipped (180 degrees).
-- Edit with `hypr-orient` or delete this file to forget all saved orientations.
return {
    version = 1,
    monitors = {
        ["eDP-1"] = { transform = 2, description = "..." },
    },
}
```

- **Sandboxed loading:** [`state.lua`](lib/hypr_orient/state.lua) evaluates the file with `load(text, "@" .. path, "t", {})` (text-only chunk, empty environment), rejecting code execution and ignoring transforms other than `0` or `2`.
- **Connector-keyed:** Entries are keyed by Hyprland connector name (e.g., `eDP-1`, `HDMI-A-1`). Moving an external monitor to a different port requires saving under the new port name.
- **Not a Hyprland config:** Hyprland never loads `hypr-orient-state.lua` directly; `--restore` queries live monitors and applies only differences.

---

## How It Works & Project Layout

### Technical Details

1. **Why every usable monitor is re-stated:** Hyprland's `hl.monitor({...})` replaces a monitor's full rule, resetting omitted options (e.g., `mode`, `scale`, `position`) to defaults (`preferred`/`auto`), and giving one monitor an explicit position causes Hyprland to re-place monitors configured with `auto`. [`hypr.lua`](lib/hypr_orient/hypr.lua) therefore snapshots all active non-mirroring monitors from `hyprctl -j monitors all` and emits an `hl.monitor` call for each one, preserving mode, refresh rate, coordinates, scale, color preset, 10-bit format, VRR, and non-default SDR values.
2. **Post-apply verification:** Immediately after `hyprctl eval`, `hypr.apply` re-queries `hyprctl -j monitors all` and raises an error if any target monitor's `transform`, resolution, refresh rate (`> 0.05 Hz`), or `scale` (`> 1e-6`) changed unexpectedly, or if any usable monitor's `x,y` coordinates moved.
3. **Monitor rule fields not preserved by `rule_lua`:** [`hypr.lua`](lib/hypr_orient/hypr.lua) only parses and re-emits `output`, `mode`, `position`, `scale`, `transform`, `cm`, 10-bit `bitdepth`, boolean `vrr = 1` (when active), and non-default SDR parameters (`sdrbrightness`, `sdrsaturation`, `sdr_min_luminance`, `sdr_max_luminance`). Other rule fields — such as custom ICC profiles, `reserved_area`, or specific numeric/inactive VRR modes — are not read or re-emitted by `hypr.lua` and reset to Hyprland defaults whenever `hypr.apply` invokes `hl.monitor()`. After `hyprctl reload`, config-defined values for those un-emitted fields stay intact only if `--restore` is a no-op (i.e., every saved transform already matches the reloaded monitor's live transform); if any differ, `--restore` invokes `hypr.apply` and replaces the full `hl.monitor()` rule.
4. **Mirrored outputs:** Monitors with `mirrorOf` set (other than `"none"`) cannot be rotated independently; rotate the source monitor instead.
5. **Raw TTY I/O without C bindings:** [`term.lua`](lib/hypr_orient/term.lua) reads/writes `/dev/tty` directly, captures `stty -g`, enables raw mode with `-isig` (so `Ctrl-C` is handled cleanly as `\3`) and `min 1 time 1` (so a lone `Esc` resolves in 0.1 s instead of hanging on CSI/SS3 arrow parsing), and reads key bytes via `dd bs=32 count=1`.

### Project Structure

```text
hypr-orient/
├── README.md                    # Documentation
├── install.sh                   # User-local installer & Hyprland hook setup
├── uninstall.sh                 # Clean uninstaller (--purge removes saved state)
├── bin/
│   └── hypr-orient              # CLI/TUI entry script (symlink-aware module lookup)
├── config/
│   └── hypr-orient.lua          # Hyprland hook (auto-restore timer + SUPER+SHIFT+O bind)
├── lib/
│   └── hypr_orient/
│       ├── cli.lua              # Argument parsing, --list/--normal/--flipped/--restore/--forget
│       ├── hypr.lua             # hyprctl -j / hyprctl eval integration & invariant verification
│       ├── json.lua             # Minimal self-contained JSON decoder (with UTF-16 surrogates)
│       ├── state.lua            # Sandboxed state persistence with atomic writes & .bak backups
│       ├── term.lua             # /dev/tty raw mode, stty/dd key input, ANSI/CSI/SS3 key parser
│       └── ui.lua               # Interactive TUI renderer & 15s keep-or-revert countdown
└── tests/
    └── test_offline.lua         # Offline unit/integration suite (no Hyprland needed)
```

Links: [`bin/hypr-orient`](bin/hypr-orient) · [`install.sh`](install.sh) · [`uninstall.sh`](uninstall.sh) · [`config/hypr-orient.lua`](config/hypr-orient.lua) · [`cli.lua`](lib/hypr_orient/cli.lua) · [`hypr.lua`](lib/hypr_orient/hypr.lua) · [`json.lua`](lib/hypr_orient/json.lua) · [`state.lua`](lib/hypr_orient/state.lua) · [`term.lua`](lib/hypr_orient/term.lua) · [`ui.lua`](lib/hypr_orient/ui.lua) · [`test_offline.lua`](tests/test_offline.lua)

---

## Opinionated Design Choices & Personal Assumptions

`hypr-orient` is an opinionated personal tool tailored to the author's desktop setup:

- **Hyprland Lua configuration (`hyprland.lua`):** Assumes Hyprland's Lua config interface (`hl.*` globals and `hyprctl eval`) rather than `hyprland.conf` / `hyprctl keyword`. Specifically designed not to overwrite or fight existing monitor configs such as `modules/monitors.lua` or DMS's `dms/outputs.lua`.
- **Ghostty as the terminal launcher:** `ghostty --title=hypr-orient -e ...` is hardcoded in [`config/hypr-orient.lua`](config/hypr-orient.lua), the `.desktop` file generated by [`install.sh`](install.sh), and the no-TTY fallback in [`cli.lua`](lib/hypr_orient/cli.lua). Users on another terminal emulator can still run `hypr-orient` from inside their terminal or customize those launch lines.
- **Only `0°` and `180°` transforms:** Portrait (`90°`/`270°`, transforms `1`/`3`) and mirrored transforms (`4`–`7`) are intentionally excluded from selection (though monitors currently in those modes can still be switched back to Landscape or Landscape Flipped).
- **Fixed `~/.local/bin` path and `SUPER + SHIFT + O` default bind:** [`install.sh`](install.sh), [`uninstall.sh`](uninstall.sh), and [`config/hypr-orient.lua`](config/hypr-orient.lua) hardcode `~/.local/bin/hypr-orient` rather than respecting an alternate bin directory, and default to `SUPER + SHIFT + O` when unbound.
- **No external Lua rocks or C extensions:** Accepts spawning `stty`/`dd` subprocesses in [`term.lua`](lib/hypr_orient/term.lua) to keep the codebase dependency-free pure Lua.

---

## Tests

[`tests/test_offline.lua`](tests/test_offline.lua) runs offline without Hyprland or display modifications. It explicitly requires `XDG_CONFIG_HOME` to point under `/tmp/` so your real Hyprland configuration is never touched:

```sh
cd hypr-orient
XDG_CONFIG_HOME=$(mktemp -d) lua tests/test_offline.lua
```

The suite covers:
- JSON decoding (objects, arrays, numbers/exponents, escapes, UTF-16 surrogates, `null` sentinel, malformed/trailing input rejection)
- `hl.monitor()` rule generation (mode, position, scale, transform, color preset, 10-bit depth, VRR, SDR brightness, Lua quoting safety, skipping disabled outputs, focused default monitor selection, shell quoting)
- Terminal CSI/SS3/control key parsing (`up`, `down`, `left`, `right`, `enter`, `escape`, `interrupt`, F-key skipping)
- Sandboxed state persistence (`remember`, `forget`, `.bak` backup creation, empty missing state, code-execution rejection)

Verified in this workspace on Lua 5.5.0: **25 passed, 0 failed**.
