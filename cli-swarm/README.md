# cli-swarm

A lazygit-style terminal interface and CLI task runner for coordinating a small team of coding agents on a Git repository. Pick **agy** (Antigravity CLI), **Claude Code**, **Codex**, or a local **llama.cpp** server as your orchestrator; it splits work, briefs workers in isolated git worktrees, inspects diffs, and reports back while you watch live or step in directly.

```text
╭─[1]─Status · quota left──────╮╭─[0]─t2 Log - Diff - Report - Brief──────────╮
│my-project → main             ││17:29:33 $ git status --short                │
│agy    ● orchestrating        ││17:29:40 $ edit mul.py, test_mul.py          │
│claude ● t1 5h 88% week 25%   ││17:29:43 codex                               │
│codex  ● t2 5h 77% week 60%   ││Created mul.py with a documented mul(a, b)…  │
│local  ○ idle                 │╰─────────────────────────────────────────────╯
╭─[2]─Tasks──────────────2 of 2╮╭─[4]─agy ⠋ working───────────────────────────╮
│● t1  claude Add         0:14 ││› Write add and mul in parallel              │
│● t2  codex  Multiply    0:08 ││  $ cli-swarm delegate codex -t "Multiply"…  │
╭─[3]─Files of t2────────1 of 2╮│─────────────────────────────────────────────│
│A mul.py +3 -0                ││› Message agy                                │
│A test_mul.py +22 -0          │╰─────────────────────────────────────────────╯
```

---

## Use Cases

- **Orchestrated multi-agent development**: Chat with an orchestrator in panel `[4]` to break larger tasks into file-scoped subtasks, dispatch them to `claude`, `codex`, or `local` workers, review their diffs, and accept changes into your working tree.
- **Cross-agent code review and staged follow-ups (`--on`)**: Have one agent implement a change and delegate a review or follow-up task to another agent starting from the first task's unaccepted worktree snapshot (`cli-swarm delegate codex --on t1 ...`).
- **Hybrid local + cloud workflows**: Run `local` (`llama-server` via the Codex CLI) as a cost-free orchestrator or worker alongside cloud agents, keeping tasks local unless cloud workers are explicitly requested.
- **Direct manual delegation and shell scripting**: Bypass the orchestrator from the TUI (`n`) or drive `cli-swarm` from any shell inside a repository (`delegate`, `send`, `status`, `show`, `diff`, `accept`, `reject`, `stop`).

---

## Key Features

- **Five-panel ncursesw TUI** with panel zoom (`+`), responsive single-panel narrow layout (`< 80` columns), Markdown rendering, horizontal/vertical scrolling, mouse support, and bracketed paste handling.
- **Git worktree isolation** seeded from your exact working tree—including uncommitted edits—while excluding `.gitignore`d files, even in freshly initialized repositories with no commits.
- **Conflict-safe uncommitted merges**: `accept` runs a three-way `git merge-tree` against your current working tree and applies the result uncommitted; on conflict, your project stays untouched and conflict markers go to the worker's worktree for resolution.
- **Detached task supervisors**: Workers run in their own process groups and keep running after you quit the TUI; reopening `cli-swarm` restores task state, logs, diffs, and per-orchestrator chat history.
- **Per-agent concurrency queueing**: Configurable `parallel` slot limits per worker backend (default `1`), queueing extra tasks in `queued` state until a slot frees up.
- **Live quota visibility**: Shows remaining 5-hour and weekly quota percentages for Claude (from stream `rate_limit_event`s) and Codex (from `$CODEX_HOME/sessions` logs).

---

## Requirements & Dependencies

### Build-Time

- **C++20 compiler** (`g++` by default; `CXX` is overridable in [`Makefile`](Makefile))
- **Wide-character ncurses development headers/library** (`ncursesw`, e.g. `libncurses-dev` on Debian/Ubuntu)
- **`pkg-config`** (optional; [`Makefile`](Makefile) falls back to `-lncursesw` if `pkg-config` is unavailable)
- **GNU Make**

### Runtime

- **Linux** (uses `/proc/self/exe`, `pipe2`, `flock`, `setsid`, `poll`)
- **Git 2.40+** (requires `git merge-tree --write-tree --merge-base=...` and `git worktree`)
- **Agent CLIs** for the backends you intend to use:
  - `agy` (for the `agy` orchestrator)
  - `claude` (Claude Code CLI, logged in)
  - `codex` (OpenAI Codex CLI, logged in; if `codex` is not on `PATH`, `cli-swarm` also checks `/usr/lib/chatgpt/resources/codex`)
  - [`llama-server`](https://github.com/ggml-org/llama.cpp/blob/master/tools/server/README.md) (for `local`, paired with the Codex CLI as the tool/sandbox/session runner)
- **Test-only dependencies**: `bash`, `python3`, `pgrep`, and `tmux` (optional; interface tests are skipped if `tmux` is not installed)

---

## Build & Installation

```sh
make
make install            # installs to ~/.local/bin/cli-swarm (PREFIX=~/.local)
```

Supported [`Makefile`](Makefile) targets and variables:

| Target / Variable | Description |
|---|---|
| `make` / `make all` | Compile sources in `src/` with `-std=c++20` into `./cli-swarm` (objects in `build/`) |
| `make install` | Install binary (`0755`) to `$(DESTDIR)$(PREFIX)/bin/cli-swarm` (default `PREFIX=$(HOME)/.local`) |
| `make uninstall` | Remove `$(DESTDIR)$(PREFIX)/bin/cli-swarm` |
| `make test` | Build `cli-swarm` and run [`tests/test.sh`](tests/test.sh) |
| `make clean` | Remove `build/` and `cli-swarm` |
| `CXX`, `CXXFLAGS`, `LDFLAGS`, `PREFIX`, `DESTDIR` | Overridable Make variables (e.g. `make install PREFIX=/usr/local`) |

After installing, run `doctor` inside any Git repository to verify that `agy`, `claude`, and `codex` are installed and authenticated:

```sh
cli-swarm doctor
```

---

## Usage

### Launching the TUI

```sh
cli-swarm [DIR]                      # open project in DIR (default: current directory)
cli-swarm -o NAME [DIR]              # override saved orchestrator for this run
cli-swarm --orchestrator NAME [DIR]  # long form of -o (agy | claude | codex | local)
```

- `DIR` may be any directory inside a Git repository; `cli-swarm` resolves the repository root with `git rev-parse --show-toplevel`.
- Only one TUI instance may be open per repository at a time (enforced via `ui.lock` in the project state directory).
- The TUI requires an interactive terminal (`isatty(0) && isatty(1)`) and refuses to launch nested inside an orchestrator or worker environment (`CLI_SWARM_AGY` or `CLI_SWARM_WORKER`).

### TUI Keybindings & Mouse Controls

The interface starts focused on `[4]` Chat in typing mode. Press `Esc` to leave typing mode and use global or panel navigation keys.

#### Global & Navigation (when not typing)

| Key | Action |
|---|---|
| `i` | Jump to `[4]` Chat and enter typing mode |
| `o` | Open orchestrator selection menu (`a` agy, `c` Claude, `x` Codex, `l` Local) |
| `n` | Brief a worker manually (`c` Claude, `x` Codex, `l` Local) without the orchestrator |
| `1` `2` `3` `4` `0` | Focus panel: `[1]` Status, `[2]` Tasks, `[3]` Files, `[4]` Chat, `[0]` Main view |
| `Tab` / `l` / `Right` | Cycle to next panel |
| `Shift+Tab` / `h` / `Left` | Cycle to previous panel |
| `+` / `=` / `_` | Toggle zoom on the focused panel |
| `Esc` | Unzoom, or return from `[0]` Main view to the active side panel |
| `Enter` | Focus `[0]` Main view (from side panels) or enter typing mode (from `[4]` Chat) |
| `PgUp` / `PgDn`, `J` / `K` | Scroll `[0]` Main view (half page / 3 lines); `PgUp`/`PgDn` scrolls Chat when Chat is focused |
| `?` | Open keybindings help modal |
| `q` / `Ctrl+C` | Quit (prompts for confirmation if the orchestrator or any worker is active) |

#### Tasks, Files & Main View (`[2]` Tasks, `[3]` Files, `[0]` Main)

| Key | Action |
|---|---|
| `j` / `Down`, `k` / `Up` | Move selection in Tasks/Files, or scroll 1 line in Main/Chat |
| `g` / `<` / `Home`, `G` / `>` / `End` | Jump to top or bottom |
| `[` / `]` | Switch Main view tab (`Log` - `Diff` - `Report` - `Brief`) for the selected task |
| `H` / `L` | Scroll `[0]` Main view horizontally by 8 columns |
| `a` | Accept a `done` task into the project working tree (asks confirmation) |
| `d` | Reject a non-active, non-closed task and discard its worktree (asks confirmation) |
| `m` | Send a follow-up message to an idle, non-closed task with an existing session |
| `s` | Stop an active (`queued` or `running`) worker (asks confirmation) |

#### Chat Panel (`[4]`)

| Key | Action |
|---|---|
| `Enter` | In typing mode: send message (queues automatically with `(queued)` indicator if busy) |
| `Ctrl+J` | In typing mode: insert a newline |
| `Esc` | Exit typing mode |
| `Tab` / `Shift+Tab` | Exit typing mode straight to `[2]` Tasks / `[3]` Files |
| `Up` / `Down`, `PgUp` / `PgDn` | Scroll chat history while typing |
| `Left` / `Right`, `Home`/`Ctrl+A`, `End`/`Ctrl+E`, `Ctrl+U`, `Ctrl+W`, `Backspace`, `Delete` | Line-editing controls in chat and modal inputs |
| `Ctrl+C` | Clear non-empty input, or trigger quit when input is empty |
| `x` | Outside typing mode: interrupt the running orchestrator (`SIGINT`, then `SIGKILL`) |
| `R` | Outside typing mode: start a fresh orchestrator conversation (tasks are kept) |

#### Mouse & Paste

- **Left click**: Focus panel, select task/file row, or enter chat typing mode.
- **Scroll wheel**: Scroll Main/Chat by 3 lines, or move task/file selection by 1. Hold `Shift` in your terminal to highlight/copy text.
- **Bracketed paste**: Pasted newlines insert literal newlines instead of submitting, pasted tabs expand to 4 spaces, and pasted characters do not trigger shortcuts.

---

### Orchestrators vs. Workers

| Role | Supported Backends | Notes |
|---|---|---|
| **Orchestrator** | `agy`, `claude`, `codex`, `local` | Leads the chat in `[4]`, splits tasks, delegates, and reviews results. |
| **Worker** | `claude`, `codex`, `local` | Executes delegated tasks in private git worktrees. (`agy` is orchestrator-only.) |

- **Saved per-project choice**: Switching orchestrators via `o` persists the selection in `<state-dir>/orchestrator` for that repository. New projects use `orchestrator` from `config.json` (default `agy`).
- **Separate conversations**: Each orchestrator keeps its own `conversation` ID and `chat.jsonl`.
- **Task attribution**: Completed/failed/stopped tasks notify only the orchestrator that created them (`t.by == lead.name()`). If you switch orchestrators while a task is running, its report waits until the original orchestrator is active again (while still visible immediately in `[2]` Tasks and `[0]` Main). Manually created tasks (`by: "you"`) never wake an orchestrator.

---

### Local Inference with `llama.cpp`

`local` pairs the Codex CLI (for tool execution, `workspace-write` sandboxing, and session resume) with a local [`llama-server`](https://github.com/ggml-org/llama.cpp/blob/master/tools/server/README.md) speaking the OpenAI Responses API (`wire_api="responses"`):

```sh
llama-server -m /path/to/model.gguf --alias local --jinja --port 8080
```

- Start `cli-swarm -o local` to use `local` as the orchestrator, press `Esc`, `n`, `l` to brief a local worker manually, or run `cli-swarm delegate local "Review the project tests"`.
- When `local` is selected as the orchestrator, its system prompt instructs it to keep delegated tasks local unless you explicitly request cloud workers.
- A cloud orchestrator (`agy`, `claude`, `codex`) can also delegate tasks to `local` and receive its reports and diffs.
- Note: `cli-swarm doctor` only checks `agy`, `claude`, and `codex`; it does not probe `local.base_url`.

---

### CLI Subcommands

All subcommands operate on the Git repository containing the current working directory (except `--help` / `-h` / `help`, which prints usage anywhere):

```text
cli-swarm [--orchestrator agy|claude|codex|local] [DIR]
cli-swarm delegate claude|codex|local [-t TITLE] [-m MODEL] [--on ID] [BRIEF]
cli-swarm send ID [MESSAGE]
cli-swarm status
cli-swarm show ID
cli-swarm diff ID
cli-swarm accept ID
cli-swarm reject ID
cli-swarm stop ID
cli-swarm doctor
```

Notes verified from [`src/main.cpp`](src/main.cpp):

- `-o` / `--orchestrator` applies only when launching the TUI, not before subcommands.
- In `delegate`, `-t` is shorthand for `--title` (capped at 70 characters on one line; defaults to the first line of `BRIEF`) and `-m` is shorthand for `--model` (overrides config/default model for that task).
- `--on ID` seeds the new task's worktree from the snapshot commit of an existing non-active, non-closed task `ID` instead of your live working directory.
- `BRIEF` (in `delegate`) and `MESSAGE` (in `send`) are read from `stdin` when omitted and `stdin` is not a TTY.
- Environment guards:
  - `CLI_SWARM_WORKER=<id>` is set inside worker processes and blocks all `cli-swarm` invocations (`workers can't use cli-swarm`).
  - `CLI_SWARM_ORCHESTRATOR` and `CLI_SWARM_AGY` record task attribution (`by`) when orchestrators invoke CLI commands and prevent launching a nested TUI.

---

## How It Works & Architecture

### Worktree Isolation, Snapshots, and Merging

1. **Seeding (`delegate`)**: `Swarm::snapshot()` copies the repository's current Git index to a temporary `GIT_INDEX_FILE`, runs `git add -A` + `git write-tree` + `git commit-tree` (with `HEAD` as parent if commits exist, or as a root commit in an empty repo), and creates a detached worktree at `<state-dir>/worktrees/t<N>`. Your working tree and Git index are never modified by snapshotting.
2. **Live inspection (`diff` / `show`)**: Calling `diff` snapshots the worker's worktree on demand (and updates `refs/cli-swarm/t<N>` so Git won't prune intermediate commits). In the TUI, active task diffs refresh at most every 2 seconds, capped at 20,000 lines in the UI (`cli-swarm diff ID` prints the full patch).
3. **Merging (`accept`)**: Requires state `done` (and serializes with `accept.lock`). Runs:
   ```sh
   git merge-tree --write-tree --name-only --no-messages --merge-base=<base> <current-snapshot> <worker-commit>
   ```
   - **Clean merge**: Applies the diff from `<current-snapshot>` to the merged tree onto your working directory via `git apply --whitespace=nowarn -` (uncommitted), marks the task `accepted`, and removes the worktree.
   - **Conflict (`exit 1`)**: Leaves your project untouched, resets the worker's worktree to `<current-snapshot>` with conflict markers (`git read-tree --reset -u`), updates task state to `conflict` and `base` to `<current-snapshot>`, and prints the conflicting paths so you can `send` instructions to resolve them and `accept` again.
4. **Discarding / Stopping (`reject` / `stop`)**: `stop` sends `SIGTERM` to the supervisor's process group (`-pid`), waits up to 3 seconds, then sends `SIGKILL`, keeping the worktree and session ID so you can `send` to resume or `reject` to delete the worktree and `refs/cli-swarm/t<N>`.

### Detached Supervisors, Concurrency & Crash Recovery

- **Double-fork supervisor**: `Swarm::launch()` double-forks into a new session (`setsid()`), acquires an exclusive `flock` on `<task-dir>/alive.lock` on FD 3 before reporting its PID over a pipe, redirects stdin/stdout to `/dev/null` and stderr to `stderr.log`, and `exec`s `cli-swarm _run <id>`.
- **Slot locking**: Each supervisor waits (`usleep(300000)`) for a free `slot-<agent>-<i>.lock` up to `max(1, parallel)` before transitioning the task from `queued` to `running`.
- **Vanished-process detection**: `Swarm::get()` tests `alive.lock` with non-blocking `flock`; if an active task's lock is gone (crash, `SIGKILL`, reboot), it automatically marks the task `failed` (`"The worker process died unexpectedly."`).

### Orchestrator Transports & Built-in MCP Server

- **`agy`**: Spawns one persistent `agy --input-format stream-json --output-format stream-json` process (plus `--model` and `--conversation` when set) and streams JSON lines over stdin/stdout. If resuming fails with `"not found"`, it clears the saved conversation ID and retries in a new conversation.
- **`claude`**: Runs `claude -p --output-format stream-json --verbose` per turn with `--resume <session>`, closing stdin after sending the prompt.
- **`codex` and `local`**: Runs `codex exec --json` (or `codex exec ... resume <session> -`) per turn with a built-in stdio JSON-RPC MCP server injected via `-c mcp_servers.swarm.*` (`cli-swarm _mcp codex|local`). Because Codex executes inside a `workspace-write` sandbox, it is instructed to use the `swarm` MCP tool (`delegate`, `send`, `status`, `show`, `diff`, `accept`, `reject`, `stop`) instead of running `cli-swarm` in the shell. (Note: the MCP `delegate` schema takes `worker`, `message`, and optional `title`/`on`, without a per-task `model` parameter.)

### Quota Tracking

- **Claude**: Reads `rate_limit_event` (`rate_limit_info.unifiedWindows`) from Claude stream-json output and saves it to `<state-dir>/quota.json`.
- **Codex**: Every 10 seconds, scans the 8 most recently modified `.jsonl` files under `$CODEX_HOME/sessions` (default `~/.codex/sessions`), inspects up to the last 512 KiB of each for `token_count` events matching `limit_id == "codex"`, and reads `primary` (300-minute `5h` window) and `secondary` (10080-minute `week` window) `used_percent` values.
- **Display**: Converts utilization to remaining `%` (`round((1 - u) * 100)`), omits expired windows (`resets_at <= now`), and highlights `< 30%` remaining in yellow and `< 10%` remaining in red.

### State Directory Layout

State is stored outside your repository under `$XDG_STATE_HOME/cli-swarm/<repo-name>-<fnv1a32-hash>/` (default `~/.local/state/cli-swarm/<repo-name>-<hash>/`):

- `orchestrator` — saved per-project orchestrator name
- `conversation`, `chat.jsonl`, `agy.log` — `agy` orchestrator state (for `claude`/`codex`/`local`, stored under `<state-dir>/<name>/`)
- `quota.json` — latest Claude rate-limit snapshot
- `ui.lock`, `state.lock`, `accept.lock`, `slot-<agent>-<n>.lock` — concurrency locks
- `tasks/t<N>/` — `task.json`, `brief.md`, `prompt.md`, `log.jsonl`, `events.jsonl`, `stderr.log`, `alive.lock`
- `worktrees/t<N>/` — detached git worktree while the task is open

### Project Layout

| Path | Role |
|---|---|
| [`Makefile`](Makefile) | Build, install/uninstall, clean, and test targets |
| [`.gitignore`](.gitignore) | Ignores `build/` and `cli-swarm` |
| [`src/main.cpp`](src/main.cpp) | CLI argument parsing, `doctor`, subcommands, internal `_mcp`/`_run` dispatch, TUI entry |
| [`src/core.hpp`](src/core.hpp), [`src/core.cpp`](src/core.cpp) | Task records, state persistence, worktree snapshotting, `delegate`/`send`/`accept`/`reject`/`stop` |
| [`src/orchestrator.hpp`](src/orchestrator.hpp), [`src/orchestrator.cpp`](src/orchestrator.cpp) | Orchestrator chat loop, system prompt, persistent `agy` & resumable CLI handling |
| [`src/worker.hpp`](src/worker.hpp), [`src/worker.cpp`](src/worker.cpp) | Agent command construction, stream-json event parsers, slot locking, detached `_run` supervisor |
| [`src/mcp.cpp`](src/mcp.cpp) | Stdio JSON-RPC MCP server (`_mcp`) exposing the `swarm` tool to Codex/local orchestrators |
| [`src/quota.hpp`](src/quota.hpp), [`src/quota.cpp`](src/quota.cpp) | `$CODEX_HOME/sessions` rate-limit tail scanner |
| [`src/ui.hpp`](src/ui.hpp), [`src/ui.cpp`](src/ui.cpp) | Five-panel `ncursesw` TUI, poll loop, modals, mouse & bracketed paste handling |
| [`src/text.hpp`](src/text.hpp), [`src/text.cpp`](src/text.cpp) | UTF-8/wide-char cell wrapping, Markdown formatter, single/multi-line `Editor` |
| [`src/util.hpp`](src/util.hpp), [`src/util.cpp`](src/util.cpp) | Atomic file writes, ANSI cleaning, subprocess runner (`run`/`exec_child`), `which`, `FileLock` |
| [`src/json.hpp`](src/json.hpp) | Self-contained JSON parser/serializer |
| [`tests/test.sh`](tests/test.sh) | End-to-end engine and `tmux`-driven TUI integration test suite |
| [`tests/fake-agent.py`](tests/fake-agent.py) | Mock `claude`, `codex`, and `agy` executables for zero-quota testing |

---

## Permissions & Sandboxing

Workers run unattended (`--permission-prompts none` / `approval_policy="never"`):

- **`codex` and `local`**: Launched with `codex exec --json --ignore-user-config -s workspace-write -C <worktree> -c approval_policy="never" -c sandbox_workspace_write.network_access=<true|false>`. Ignoring user config keeps Codex desktop/browser plugins out of unattended runs; network access in the sandbox is disabled by default unless `"network": true` is set.
- **`claude`**: Launched with `claude -p --permission-mode auto --permission-prompts none --strict-mcp-config`. Commands or tools that would require interactive prompting are denied, and your personal Claude MCP servers are excluded, **but this is not an OS-level filesystem or network sandbox**.
- **`agy` (orchestrator only)**: Launched with your normal `agy` configuration and tool approval settings. If your `agy` config auto-approves tools, it executes shell commands without prompting.

---

## Configuration

Optional JSON file at `$XDG_CONFIG_HOME/cli-swarm/config.json` (default `~/.config/cli-swarm/config.json`). Every field is optional:

```json
{
  "orchestrator": "agy",
  "local": {
    "base_url": "http://127.0.0.1:8080/v1",
    "model": "local",
    "parallel": 1,
    "network": false
  },
  "agy": {
    "bin": "agy",
    "model": "..."
  },
  "claude": {
    "bin": "claude",
    "model": "opus",
    "parallel": 2
  },
  "codex": {
    "bin": "/path/to/codex",
    "model": "...",
    "parallel": 1,
    "network": true
  }
}
```

| Key | Applies to | Default | Behavior |
|---|---|---|---|
| `orchestrator` | Global | `"agy"` | Default orchestrator for repositories without a saved choice (`agy`, `claude`, `codex`, `local`) |
| `<agent>.bin` | `agy`, `claude`, `codex`, `local` | `<agent>` | Executable name or path (`local` falls back to `codex.bin` -> `codex`; `codex` falls back to `/usr/lib/chatgpt/resources/codex`) |
| `<agent>.model` | `agy`, `claude`, `codex`, `local` | unset (`"local"` for `local`) | Model flag (`--model` / `-m`). For `codex`, if unset here and not passed via `-m`, top-level `model` and `model_reasoning_effort` are read from `$CODEX_HOME/config.toml` |
| `<agent>.parallel` | `claude`, `codex`, `local` | `1` | Max concurrent worker tasks per backend (minimum `1`); additional tasks queue |
| `<agent>.network` | `codex`, `local` | `false` | Sets `sandbox_workspace_write.network_access` |
| `local.base_url` | `local` | `"http://127.0.0.1:8080/v1"` | OpenAI Responses API endpoint (`llama-server`); must not be empty if specified |

---

## Opinionated Design & Personal-Workflow Assumptions

This tool is built for AkshSujanani's personal workflow and carries several intentional assumptions:

- **Linux-only POSIX + `/proc` implementation**: Relies on `/proc/self/exe`, `pipe2`, `flock`, `setsid`, `ncursesw`, and a hardcoded fallback path (`/usr/lib/chatgpt/resources/codex`) for the Linux ChatGPT desktop package.
- **Built around `agy` + Claude Code + Codex + `llama.cpp`**: Assumes `agy` is the default primary orchestrator (`stream-json` protocol), while coding execution happens in `claude`, `codex`, or `local`.
- **Never commits or pushes on your behalf**: Workers are explicitly instructed not to commit or push, and `accept` always leaves merged changes uncommitted in your working tree so you control commits.
- **Git repository required; `.gitignore`d artifacts excluded**: Expects `git init` upfront (commits optional) and intentionally leaves out ignored directories such as `node_modules` or `build/` from worker worktrees.
- **Opinionated orchestrator prompt**: Instructs orchestrators not to edit code directly, to ask before non-trivial splits, to inspect diffs rather than trusting worker reports, to avoid duplicate/speculative runs that burn paid quotas, and to keep replies concise without Markdown tables.
- **Stripped unattended worker environments**: Excludes user MCP servers/plugins (`--strict-mcp-config` / `--ignore-user-config`) from worker sessions, while selectively importing top-level `model` and `model_reasoning_effort` from `$CODEX_HOME/config.toml` for `codex`.
- **Two-tier orchestration integration**: Uses `cli-swarm` shell commands (with the binary's directory prepended to `PATH`) for `agy` and `claude`, versus an embedded stdio MCP server (`_mcp`) for sandboxed `codex` and `local` orchestrators.
- **Zero third-party C++ libraries**: Uses a custom ~200-line JSON parser ([`src/json.hpp`](src/json.hpp)), custom `ncursesw` Markdown/wrapping engine ([`src/text.cpp`](src/text.cpp)), and CLI subprocesses (`git` + agent CLIs).

---

## Tests

Run the integration test suite with:

```sh
make test
```

[`tests/test.sh`](tests/test.sh) runs the compiled `cli-swarm` binary inside a temporary directory with a mock `PATH` populated by [`tests/fake-agent.py`](tests/fake-agent.py) (which emulates `claude`, `codex`, and `agy` JSON streams and `SH: <cmd>` execution without consuming real quota):

- **Startup & engine checks** (21 checks): repository validation, empty-repo support, uncommitted-file seeding, isolation before `accept`, uncommitted `accept`, worktree cleanup, closed-task rejection, concurrent workers, three-way merge around newer local edits, conflict detection & worker-side resolution, process-group `stop`, `reject`, failure propagation, `--on` chaining, dead supervisor detection, race-free startup locking, per-worker queueing, `CLI_SWARM_WORKER` guard, and path-traversal/bad-ID rejection.
- **Interface checks** (34 checks, driven via an isolated `tmux` server; skipped if `tmux` is not installed): five-panel layout, Claude/Codex remaining quota display, single-instance lock, role prompt injection (once per conversation), delegation & wakeup notifications, bracketed paste handling, mid-turn message queueing, `Log`/`Diff`/`Report` tabs, modal accept/stop/new-task/quit workflows, detached worker survival across TUI exit/reopen, chat history persistence, terminal resizing, switching across `agy`/`codex`/`claude`/`local` orchestrators, `-o` CLI override, and clean stderr.

Running `make test` runs all 55 checks without hitting external APIs or spending quota.
