# desk-tools

Personal Linux desktop, power-management, and terminal developer tools by [Aksh Sujanani](https://github.com/AkshSujanani).

> **Opinionated applications made by me for me**
>
> Everything in this repository was built for my own Linux and Hyprland workflow, hardware, and preferences. Rather than aiming to be generic cross-platform utilities, these tools encode deliberate personal choices—such as Linux-only kernel/`/proc`/`sysfs` interfaces, Hyprland Lua configuration (`hyprland.lua`) paired with Ghostty, direct hardware ownership without D-Bus/polkit, and specific coding-agent CLIs. Each subproject is documented clearly if you want to explore, borrow ideas, or adapt it to your own setup.

---

## Projects at a Glance

| Project | Purpose | Tech Stack | Directory & Docs |
|---|---|---|---|
| [`cli-swarm`](./cli-swarm/) | Multi-agent `ncursesw` TUI & CLI task runner coordinating coding agents in isolated Git worktrees | C++20, `ncursesw`, Git (`2.40+`) | [`./cli-swarm/`](./cli-swarm/) · [`README.md`](./cli-swarm/README.md) |
| [`hypr-orient`](./hypr-orient/) | Pure-Lua CLI & `/dev/tty` TUI for switching Hyprland displays between `0°` and `180°` with 15s auto-revert and restore hook | Lua (`5.3+`), `hyprctl`, `stty`/`dd` | [`./hypr-orient/`](./hypr-orient/) · [`README.md`](./hypr-orient/README.md) |
| [`powertune`](./powertune/) | Pure-C Linux power, performance, and memory tuner (`powertune` CLI/daemon, `powertune-tui`, systemd service) | C11 (`gnu11`), `ncurses`, Netlink, systemd | [`./powertune/`](./powertune/) · [`README.md`](./powertune/README.md) |

---

## 1. `cli-swarm`

- **Directory:** [`./cli-swarm/`](./cli-swarm/)
- **Full Documentation:** [`./cli-swarm/README.md`](./cli-swarm/README.md)

### Purpose

A lazygit-style five-panel `ncursesw` terminal UI and CLI task runner for coordinating coding agents on a Git repository. Pick **agy** (Antigravity CLI), **Claude Code** (`claude`), **Codex** (`codex`), or a local **llama.cpp** server (`llama-server` via Codex CLI) as an orchestrator; it splits work, runs workers (`claude`, `codex`, `local`—`agy` is orchestrator-only) in isolated Git worktrees seeded from your current working tree (including uncommitted changes), streams live logs/diffs/quotas, and applies accepted merges uncommitted back into your working directory.

### Concrete Use Cases

- **Orchestrated multi-agent development:** Chat with an orchestrator in panel `[4]` to break tasks into file-scoped subtasks, delegate them to `claude`, `codex`, or `local` workers, inspect diffs live, and merge clean changes into your working tree.
- **Cross-agent review & staged follow-ups (`--on`):** Chain a follow-up or review task directly from another task's unaccepted worktree snapshot (`cli-swarm delegate codex --on t1 ...`).
- **Hybrid local + cloud workflows:** Run a local `llama-server` (`local`) as a zero-quota orchestrator or worker alongside cloud agents.
- **Manual TUI delegation & shell scripting:** Brief workers directly from the TUI (`n`) or automate from the shell via `delegate`, `send`, `status`, `show`, `diff`, `accept`, `reject`, `stop`, and `doctor`.

### Tech Stack & Quick Start

- **Tech stack & dependencies:** Zero third-party C++ libraries (includes a custom JSON parser [`src/json.hpp`](./cli-swarm/src/json.hpp), custom `ncursesw` Markdown/wrapping engine [`src/text.cpp`](./cli-swarm/src/text.cpp), double-fork detached supervisors, and an embedded stdio JSON-RPC MCP server [`src/mcp.cpp`](./cli-swarm/src/mcp.cpp) for `codex`/`local`). Requires Linux, a C++20 compiler (`g++` default), `ncursesw` development headers, GNU Make (optional `pkg-config`), Git `2.40+` (`git merge-tree --write-tree --merge-base=...` and `git worktree`), and the agent CLIs you use (`agy`, `claude`, `codex`, `llama-server`). Tests ([`tests/test.sh`](./cli-swarm/tests/test.sh)) use `bash`, `python3`, `pgrep`, and optional `tmux`.

```sh
cd cli-swarm
make
make install            # installs to ~/.local/bin/cli-swarm (PREFIX=~/.local)
make test               # runs 55 mock-agent checks (21 engine + 34 tmux UI; tmux skipped if absent)
```

Run inside any Git repository:

```sh
cli-swarm doctor        # verifies agy, claude, and codex setup
cli-swarm               # launches TUI (or -o agy|claude|codex|local)
```

### Key Opinionated Assumptions & Constraints

- **Linux-only POSIX + `/proc` design:** Relies on `/proc/self/exe`, `pipe2`, `flock`, `setsid`, `ncursesw`, and a hardcoded fallback lookup at `/usr/lib/chatgpt/resources/codex` when `codex` is not on `PATH`.
- **Built around `agy` + `claude` + `codex` + `llama.cpp`:** Defaults to `agy` as orchestrator (`stream-json`) while dispatching workers to `claude`, `codex`, or `local`.
- **Never commits or pushes on your behalf:** Workers are instructed not to commit or push; `accept` runs a three-way `git merge-tree` and applies changes uncommitted to your working tree (on conflict, your tree stays untouched and conflict markers go to the worker's worktree).
- **Git repo required; `.gitignore`d files omitted:** Works on empty `git init` repositories (zero commits), while intentionally excluding `.gitignore`d directories such as `build/` or `node_modules` from worker worktrees.
- **Stripped unattended worker environments & strict prompts:** Runs workers with `--strict-mcp-config` (`claude`) or `--ignore-user-config` (`codex`, importing only top-level `model` and `model_reasoning_effort` from `$CODEX_HOME/config.toml`), while orchestrator prompts prohibit direct editing, Markdown tables, and speculative quota-burning runs.

---

## 2. `hypr-orient`

- **Directory:** [`./hypr-orient/`](./hypr-orient/)
- **Full Documentation:** [`./hypr-orient/README.md`](./hypr-orient/README.md)

### Purpose

A pure-Lua CLI and interactive `/dev/tty` TUI for switching Hyprland monitors between **Landscape** (`0°`, Wayland transform `0`) and **Landscape Flipped** (`180°`, Wayland transform `2`, non-mirrored), using `hyprctl -j monitors all` and `hyprctl eval` (`hl.monitor({ ... })`) with zero external Lua libraries, Python, or Node.js.

### Concrete Use Cases

- **Inverted or upside-down displays:** Flip a laptop screen (tent/stand mode) or VESA-mounted external display by `180°` while preserving mode, refresh rate, scale, and multi-monitor coordinates.
- **Safe interactive preview:** Change orientation from the TUI with a **15-second automatic revert countdown** (`Y`/`Enter` to keep; `N`, `Esc`, any other key, or timeout reverts) so an unreadable display never stays stuck.
- **Non-conflicting login, reload & hot-plug persistence:** Re-apply saved orientations via a 750 ms debounced `hyprland.lua` hook (`--restore`) on `hyprland.start`, `config.reloaded`, and `monitor.added` without generating conflicting static `monitor` rules.
- **Keybind & headless recovery:** Trigger the TUI via `SUPER + SHIFT + O` or recover immediately over a terminal/SSH with `hypr-orient --normal`.

### Tech Stack & Quick Start

- **Tech stack & dependencies:** Pure Lua `5.3+` (verified on Lua `5.5.0`) with a built-in JSON decoder ([`lib/hypr_orient/json.lua`](./hypr-orient/lib/hypr_orient/json.lua)), POSIX utilities (`stty`, `dd`, `readlink -f`, `mkdir`, `/dev/tty`), and Hyprland with Lua configuration (`hyprland.lua` / `hl.*`). Optional tools include [Ghostty](https://ghostty.org/) (desktop entry, keybind, and Wayland no-TTY fallback), `luac` (optional syntax check in [`install.sh`](./hypr-orient/install.sh), required if rewriting a conflicting keybind), `notify-send`, `desktop-file-validate`, and `update-desktop-database`.

```sh
cd hypr-orient
./install.sh            # user-local install into ~/.local and ~/.config/hypr (no sudo)
hyprctl reload          # activates hook and SUPER + SHIFT + O keybind (if unbound)
```

Run directly from the checkout or run the offline test suite (requires `XDG_CONFIG_HOME` under `/tmp/`):

```sh
./bin/hypr-orient --list
XDG_CONFIG_HOME=$(mktemp -d) lua tests/test_offline.lua
```

Uninstall cleanly with `./uninstall.sh` (or `./uninstall.sh --purge` to also delete saved state) followed by `hyprctl reload`.

### Key Opinionated Assumptions & Constraints

- **Assumes Hyprland Lua config (`hyprland.lua`):** Integrates via `hl.*` globals and `hyprctl eval` rather than `hyprland.conf` / `hyprctl keyword`, built specifically not to conflict with monitor setups such as `modules/monitors.lua` or `dms/outputs.lua`.
- **Hardcoded Ghostty, `~/.local/bin`, and `SUPER + SHIFT + O`:** [`config/hypr-orient.lua`](./hypr-orient/config/hypr-orient.lua), the `.desktop` entry generated by [`install.sh`](./hypr-orient/install.sh), and the no-TTY fallback in [`lib/hypr_orient/cli.lua`](./hypr-orient/lib/hypr_orient/cli.lua) hardcode `ghostty --title=hypr-orient -e` and `~/.local/bin/hypr-orient`.
- **Only `0°` and `180°` transforms; no accelerometer daemon:** Portrait (`90°`/`270°`) and mirrored transforms (`4`–`7`) are excluded from selection, and orientation changes do **not** use `iio-sensor-proxy`.
- **Minimal `hl.monitor()` rule re-emission:** [`lib/hypr_orient/hypr.lua`](./hypr-orient/lib/hypr_orient/hypr.lua) preserves `output`, `mode`, `position`, `scale`, `transform`, `cm`, `bitdepth = 10`, boolean `vrr = 1`, and non-default SDR parameters across all usable monitors; un-emitted rule fields (such as custom ICC profiles, `reserved_area`, or numeric/inactive VRR modes) reset whenever `hypr.apply()` runs.

---

## 3. `powertune`

- **Directory:** [`./powertune/`](./powertune/)
- **Full Documentation:** [`./powertune/README.md`](./powertune/README.md)

### Purpose

A pure-C Linux power, performance, and memory tuner comprising a CLI and event-driven `AF_NETLINK` daemon (`powertune`), an interactive ncurses UI (`powertune-tui`), and a hardened systemd service ([`powertune.service.in`](./powertune/powertune.service.in)). It reads and writes `/sys` and `/proc` directly with zero D-Bus/polkit/Python stack, records original settings in an `flock`-locked, `boot_id`-validated `/run/powertune.state` file, and restores everything cleanly in two passes.

### Concrete Use Cases

- **Automatic laptop battery optimization:** Run `powertune daemon` under systemd to react to AC/battery and hardware hotplug kernel uevents (`NETLINK_KOBJECT_UEVENT`) without busy polling.
- **Drop-in `power-profiles-daemon` / `tlp` replacement:** Switch across 4 built-in presets (`1` Power saver, `2` Balanced, `3` Performance, `4` Ultra performance) from `powertune-tui`, a keybind, or status bar using optional minimal `sudoers` rules ([`powertune.sudoers.in`](./powertune/powertune.sudoers.in), restricted to `preset 1`–`4` and `restore`).
- **On-demand AC performance boost:** Uncap Intel `i915`/`xe` or `amdgpu` clocks, raise Intel RAPL PL1/PL2 limits, pin the `performance` governor, set transparent huge pages (`always`), and trim page caches (`powertune trim`).
- **Safe experimentation & rootless telemetry:** Audit hardware and conflicting services (`powertune audit`), simulate changes with `--dry-run` (supports `--json`), toggle any of the 19 options individually (`powertune set`), revert with `powertune restore`, or script `status --json` / `presets --json` / `top --json` without root.

### Tech Stack & Quick Start

- **Tech stack & dependencies:** Pure C (`-std=gnu11`), `ncurses`, Linux `sysfs`/`procfs`/`NETLINK_KOBJECT_UEVENT`, and optional CLI integrations (`iw` or `nmcli` for Wi-Fi power save, `ethtool` for Ethernet WoL/EEE, `sudo` for interactive re-exec). Building requires `gcc` or `clang`, `make`, `sed`, and `ncurses` dev headers (`pkg-config` `ncursesw` or `-lncurses`); optional `visudo` for `make install-sudoers`, plus `bash`, `python3`, and ASan/UBSan compiler support for `make test` (all tests run rootless using `--root` / `POWERTUNE_ROOT`).

```sh
cd powertune
make                    # builds powertune, powertune-tui, and powertune.service
make test               # runs rootless unit, ASan/UBSan, and CLI integration tests
sudo make install       # installs binaries to /usr/local/bin and unit to /etc/systemd/system/
```

Optional password-less preset switching and systemd setup:

```sh
sudo make install-sudoers                   # uses SUDO_GROUP=sudo (pass SUDO_GROUP=wheel on Arch/Fedora)
sudo systemctl daemon-reload
sudo systemctl enable --now powertune.service
```

Uninstall with `sudo make uninstall`.

### Key Opinionated Assumptions & Constraints

- **Exclusive `sysfs`/`procfs` ownership:** Avoids D-Bus, polkit, and Python, and flags `tlp`, `power-profiles-daemon`, `tuned`, and `laptop-mode-tools` as conflicts in `powertune audit` rather than coexisting with them.
- **Safety-first defaults & exclusions:** Screen dimming defaults to `40%` with `dim_only=true` (preferring `type=raw` backlights); USB autosuspend skips HID devices, USB audio, and hubs hosting them; `cstates` is excluded from all presets; `Power saver` leaves RAPL untouched; `powertune trim` refuses to drop caches on healthy systems (`MemAvailable >= 25%`, low PSI) unless `--force` is given.
- **Hardware & workload biases:** Targets Intel (`intel_pstate`, `i915`/`xe`, RAPL), AMD (`amd_pstate_epp`/`amd-pstate-epp`/`amd-pstate`, `amdgpu`), ARM64 / Apple Silicon (`scmi-cpufreq` / passive `cpufreq`, `USB_PD`), and dual-battery ThinkPad layouts; sets THP `always` on `vm_mem` `perf`/`ultra` for large-memory workloads (local LLMs, VMs) and high swappiness (`120`–`150`) when ZRAM-only swap is detected.
- **Debian/systemd defaults & two-tier UI:** [`Makefile`](./powertune/Makefile) defaults to `PREFIX=/usr/local` and `SUDO_GROUP=sudo`, [`powertune.service.in`](./powertune/powertune.service.in) locks capabilities (`CAP_SYS_ADMIN`, `CAP_NET_ADMIN`, `CAP_DAC_OVERRIDE`), `preset`/`restore` auto-`sudo` on TTYs, and `powertune-tui` exposes a simple 4-preset view for non-root users vs. the full 19-option grid for root.

---

## Repository Layout

```text
desk-tools/
├── README.md        # Repository overview (this file)
├── cli-swarm/       # Multi-agent TUI & CLI task runner (C++20, ncursesw, Git worktrees)
├── hypr-orient/     # Hyprland 0°/180° display orientation CLI, TUI & Lua hook (Lua 5.3+)
└── powertune/       # Linux power, performance & memory tuner + daemon + TUI (C11, ncurses)
```

## Running Tests Across All Projects

Each subproject provides a self-contained test suite that runs locally without external API calls, Hyprland display changes, or root privileges:

```sh
# 1. cli-swarm (mock agents; tmux UI checks skipped if tmux is not installed)
make -C cli-swarm test

# 2. hypr-orient (requires XDG_CONFIG_HOME under /tmp/)
(cd hypr-orient && XDG_CONFIG_HOME=$(mktemp -d) lua tests/test_offline.lua)

# 3. powertune (rootless mock sysfs/procfs/run trees + ASan/UBSan + CLI tests)
make -C powertune test
```
