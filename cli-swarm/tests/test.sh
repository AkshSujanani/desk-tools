#!/usr/bin/env bash
# Runs the real binary against fake agents in a throwaway project.
set -u
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
mux() { env -u TMUX tmux -L "cli-swarm-test-$$" -f /dev/null "$@"; }
trap 'mux kill-server 2>/dev/null; rm -rf "$tmp"' EXIT
mkdir -p "$tmp/bin" "$tmp/project"
for a in claude codex agy; do ln -s "$here/fake-agent.py" "$tmp/bin/$a"; done
export PATH="$tmp/bin:$(dirname "$here"):$PATH" XDG_STATE_HOME="$tmp/state" XDG_CONFIG_HOME="$tmp/config"
export CODEX_HOME="$tmp/codex" FAKE_AGY_LOG="$tmp/agy.txt" LC_ALL=C.UTF-8
export GIT_CONFIG_GLOBAL=/dev/null GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
unset CLI_SWARM_AGY CLI_SWARM_WORKER CLI_SWARM_ORCHESTRATOR
cd "$tmp/project" || exit 1
touch "$FAKE_AGY_LOG"

fails=0
check() { # description, command...
    local what=$1; shift
    if "$@" >"$tmp/out" 2>&1; then echo "ok    $what"; else echo "FAIL  $what"; sed 's/^/      /' "$tmp/out"; fails=$((fails + 1)); fi
}
has() { grep -qF -- "$2" <<<"$1" || { echo "missing: $2"; echo "$1"; return 1; }; }
hasnt() { ! grep -qF -- "$2" <<<"$1" || { echo "unexpected: $2"; return 1; }; }
until_state() { # id, state
    for _ in $(seq 100); do cli-swarm status | grep -qE "^$1 +[a-z]+ +$2 " && return 0; sleep 0.1; done
    cli-swarm status; cli-swarm show "$1"; return 1
}

check "refuses outside a repository" eval '! cli-swarm status && has "$(cli-swarm status 2>&1)" "git init"'
git init -q -b main .
echo first > loose.txt
check "works in a repository without commits" eval 'cli-swarm delegate claude "SH: cat loose.txt > seen.txt" && until_state t1 done && cli-swarm accept t1 && grep -q first seen.txt'
printf 'one\ntwo\nthree\nfour\nfive\n' > a.txt; git add -A; git commit -qm start
echo dirty > dirty.txt

echo '--- engine'
check "worker sees uncommitted files" eval 'cli-swarm delegate codex -t Copy "SH: cp dirty.txt copy.txt" && until_state t2 done && has "$(cli-swarm show t2)" copy.txt'
check "project is untouched before accept" test ! -e copy.txt
check "accept applies, uncommitted" eval 'cli-swarm accept t2 && grep -q dirty copy.txt && [ "$(git rev-list --count HEAD)" = 1 ]'
check "worktree is removed" eval '[ "$(git worktree list | wc -l)" = 1 ]'
check "a closed task can't be accepted again" eval '! cli-swarm accept t2'

cli-swarm delegate claude "SH: sed -i s/one/ONE-claude/ a.txt" >/dev/null; cli-swarm delegate codex "SH: sed -i s/one/ONE-codex/ a.txt" >/dev/null
check "two workers finish" eval 'until_state t3 done && until_state t4 done'
check "merges around my own newer edits" eval 'sed -i s/five/FIVE/ a.txt && cli-swarm accept t3 && grep -q ONE-claude a.txt && grep -q FIVE a.txt'
check "conflict leaves the project alone" eval '! cli-swarm accept t4 && until_state t4 conflict && ! grep -q "<<<" a.txt && grep -q ONE-claude a.txt'
check "conflicting task can't be accepted" eval '! cli-swarm accept t4'
check "resumed worker resolves it" eval 'cli-swarm send t4 "SH: printf \"BOTH\ntwo\nthree\nfour\nFIVE\n\" > a.txt" && until_state t4 done && has "$(cli-swarm show t4)" "resumed codex" && cli-swarm accept t4 && grep -q BOTH a.txt'

check "stop kills the whole process group" eval 'cli-swarm delegate claude "SH: sleep 61.5" && until_state t5 running && sleep 0.5 && pgrep -fx "sleep 61.5" && cli-swarm stop t5 && until_state t5 stopped && ! pgrep -fx "sleep 61.5"'
check "reject discards" eval 'cli-swarm reject t5 && ! cli-swarm diff t5'
check "failure carries the reason" eval 'cli-swarm delegate claude BOOM && until_state t6 failed && has "$(cli-swarm show t6)" "quota exhausted"'
check "--on starts from another task" eval 'cli-swarm delegate claude "SH: echo x > base.txt" && until_state t7 done && cli-swarm delegate codex --on t7 "SH: cp base.txt derived.txt" && until_state t8 done && has "$(cli-swarm show t8)" derived.txt && hasnt "$(cli-swarm diff t8)" "b/base.txt"'
check "a dead supervisor is noticed" eval 'cli-swarm delegate claude "SH: sleep 62.5" && until_state t9 running && kill -9 -- -$(grep -o "\"pid\":[0-9]*" "$XDG_STATE_HOME"/cli-swarm/*/tasks/t9/task.json | cut -d: -f2) && until_state t9 failed'
check "a starting worker never looks dead" eval '(while [ ! -e $tmp/enough ]; do cli-swarm status; done >$tmp/polled) & for _ in 1 2 3 4 5 6 7 8; do cli-swarm delegate codex "SH: true"; done; until_state t17 done; touch $tmp/enough; wait; ! grep -E "^t1[0-7] .*failed" $tmp/polled'
check "same worker queues" eval 'cli-swarm delegate codex "SH: sleep 1" && cli-swarm delegate codex "SH: true" && until_state t18 running && until_state t19 queued && until_state t19 done'
check "workers can't delegate" eval '! CLI_SWARM_WORKER=t1 cli-swarm status'
check "bad IDs are refused" eval '! cli-swarm show ../../x && ! cli-swarm diff t999'

mkdir -p "$CODEX_HOME/sessions/2026/01/01"
cat >"$CODEX_HOME/sessions/2026/01/01/limits.jsonl" <<'EOF'
{"payload":{"type":"token_count","rate_limits":{"primary":{"used_percent":99,"window_minutes":300}}}}
{"payload":{"type":"token_count","rate_limits":{"primary":{"used_percent":23,"window_minutes":300},"secondary":{"used_percent":40,"window_minutes":10080}}}}
{"payload":{"type":"token_count","rate_limits":{"limit_id":"other","primary":{"used_percent":50,"window_minutes":300}}}}
{"partial"
EOF
echo '--- interface'
if ! command -v tmux >/dev/null; then echo "skip  tmux is not installed"; else
    screen() { mux capture-pane -p; }
    see() { for _ in $(seq 60); do screen | grep -qF -- "$1" && return 0; sleep 0.1; done; echo "never saw: $1"; screen; return 1; }
    keys() { mux send-keys "$@"; sleep 0.15; }
    mux new-session -d -x 140 -y 44 "cli-swarm 2>$tmp/ui.err"
    check "opens with all panels" eval 'see "[1]─Status" && see "[2]─Tasks" && see "[3]─Files" && see "[4]─agy" && see "project → main"'
    check "shows Claude remaining" see "week 25%"
    check "shows Codex remaining" see "5h 77% week 60%"
    check "second instance is refused" eval 'mux new-window -d -n two "cli-swarm 2>$tmp/two.err"; sleep 0.5; grep -q "already open" $tmp/two.err'
    keys -l 'hello there'; keys Enter
    check "chat reaches agy with its role" eval 'see "Noted: hello there" && grep -q "You are the orchestrator" "$FAKE_AGY_LOG"'
    keys -l 'SH: cli-swarm delegate claude -t "From agy" "SH: echo made > made.txt"'; keys Enter
    check "agy can delegate" eval 'see "From agy" && until_state t20 done'
    check "agy is woken when it finishes" eval 'see "I saw it finish." && grep -qF "[cli-swarm] t20 [claude] done" "$FAKE_AGY_LOG"'
    check "role is sent only once" eval '[ "$(grep -c "You are the orchestrator" "$FAKE_AGY_LOG")" = 1 ]'
    mux set-buffer $'line one\nline two'; mux paste-buffer -p -r; sleep 0.2
    check "a pasted newline doesn't send" eval 'see "line two" && ! grep -q "line one" "$FAKE_AGY_LOG"'
    keys C-c; keys -l 'SH: sleep 2; echo SLOW'; keys Enter; keys -l 'second thought'; keys Enter
    check "a message sent mid-turn is shown as queued" see "second thought  (queued)"
    check "and is delivered after the turn" eval 'see "Noted: second thought" && ! screen | grep -q queued'
    keys Escape; keys 2; keys G
    check "log tab" see '$ Bash echo made > made.txt'
    keys ]
    check "diff tab" eval 'see "+made" && see "A made.txt +1 -0"'
    keys ]; check "report tab" see "claude finished"
    keys a; check "accept asks first" eval 'see "y: yes" && test ! -e made.txt'
    keys y; check "accept from the interface" eval 'see "t20 accepted" && grep -q made made.txt'
    keys n; keys c; see "New task for claude" >/dev/null; keys -l 'SH: sleep 63.5'; keys Enter
    check "start a task by hand" eval 'until_state t21 running && see "63.5"'
    keys q; check "quit warns about running workers" see "keep running"
    keys y; sleep 0.5
    check "worker outlives the interface" until_state t21 running
    mux new-session -d -x 140 -y 44 "cli-swarm 2>>$tmp/ui.err" 2>/dev/null
    check "chat history survives" see "Noted: second thought"
    keys Escape; keys 2; keys G; keys s; keys y
    check "stop from the interface" until_state t21 stopped
    for size in "60 20" "39 13" "81 14" "200 60" "140 44"; do mux resize-window -x ${size% *} -y ${size#* }; sleep 0.2; done
    check "survives resizing" see "[2]─Tasks"
    keys o x
    check "select Codex" see "[4]─codex"
    keys i; keys -l 'DELEGATE LOCAL'; keys Enter
    check "Codex owns local task and resumes for its report" eval 'until_state t22 done && see "resumed codex finished" && has "$(cli-swarm diff t22)" "+local"'
    check "resume local worker" eval 'cli-swarm send t22 hello && until_state t22 done && has "$(cli-swarm show t22)" "resumed codex"'
    keys Escape o c +
    check "separate Claude chat" eval 'see "[4]─claude" && hasnt "$(screen)" "resumed codex finished"'
    keys + i hello Enter; check "Claude chat" see "claude finished"
    keys Escape o l
    check "select local" see "[4]─local"
    keys i hello Enter; check "local chat" see "codex finished"
    keys Escape q; sleep 0.5
    mux new-session -d -x 140 -y 44 "cli-swarm 2>>$tmp/ui.err"
    check "project remembers local orchestrator" see "[4]─local"
    keys Escape o a
    check "restore agy chat" see "Noted: second thought"
    keys n l; check "manual local option" see "New task for local"
    keys Escape
    keys q; sleep 0.4
    mux new-session -d -x 140 -y 44 "cli-swarm -o codex . 2>>$tmp/ui.err"
    check "command line overrides project choice" see "[4]─codex"
    keys Escape q; sleep 0.4
    check "no errors on stderr" eval '! test -s $tmp/ui.err'
fi

echo
[ $fails = 0 ] && echo "All tests passed." || { echo "$fails failed."; exit 1; }
