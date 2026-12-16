#!/bin/sh
# Install hypr-orient for the current user (no sudo).
#
#   ~/.local/bin/hypr-orient                     launcher
#   ~/.local/share/hypr-orient/lib/              Lua modules
#   ~/.local/share/applications/hypr-orient.desktop
#   ~/.config/hypr/hypr-orient.lua               Hyprland hook (restore + keybind)
#   ~/.config/hypr/hyprland.lua                  one guarded `require` block appended
#                                                (backed up first; added once)
set -eu

SRC=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
BIN_DIR="$HOME/.local/bin"
DATA_DIR="${XDG_DATA_HOME:-$HOME/.local/share}"
LIB_DIR="$DATA_DIR/hypr-orient/lib"
APP_DIR="$DATA_DIR/applications"
HYPR_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/hypr"
HYPR_MAIN="$HYPR_DIR/hyprland.lua"
HOOK="$HYPR_DIR/hypr-orient.lua"
MARKER="-- >>> hypr-orient >>>"
STAMP=$(date +%Y%m%d-%H%M%S)

say() { printf '%s\n' "$*"; }
die() { printf 'install: %s\n' "$*" >&2; exit 1; }

command -v lua >/dev/null 2>&1 || die "lua is not installed"
lua -e 'assert(utf8 and math.type, "Lua 5.3+ required")' || die "Lua 5.3 or newer is required"
for f in bin/hypr-orient config/hypr-orient.lua lib/hypr_orient/cli.lua; do
    [ -f "$SRC/$f" ] || die "missing $SRC/$f"
done
command -v luac >/dev/null 2>&1 && for f in "$SRC"/bin/hypr-orient "$SRC"/lib/hypr_orient/*.lua "$SRC"/config/hypr-orient.lua; do
    luac -p "$f" || die "syntax error in $f"
done

backup() { # copy a file aside before modifying it; never overwrite a backup
    if [ -e "$1" ]; then
        b="$1.bak-hypr-orient-$STAMP"
        n=1
        while [ -e "$b" ]; do b="$1.bak-hypr-orient-$STAMP-$n"; n=$((n + 1)); done
        cp -p -- "$1" "$b"
        say "  backup: $b"
    fi
}

say "Installing program"
mkdir -p "$BIN_DIR" "$LIB_DIR/hypr_orient" "$APP_DIR"
cp -- "$SRC"/lib/hypr_orient/*.lua "$LIB_DIR/hypr_orient/"
install -m 0755 "$SRC/bin/hypr-orient" "$BIN_DIR/hypr-orient"
say "  $BIN_DIR/hypr-orient"
say "  $LIB_DIR/hypr_orient/"

say "Installing desktop entry"
cat > "$APP_DIR/hypr-orient.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=hypr-orient
GenericName=Display Orientation
Comment=Switch Hyprland monitors between landscape and flipped landscape
Exec=ghostty --title=hypr-orient -e $BIN_DIR/hypr-orient
TryExec=$BIN_DIR/hypr-orient
Icon=preferences-desktop-display
Terminal=false
Categories=Settings;HardwareSettings;
Keywords=rotate;rotation;orientation;flip;display;monitor;screen;
EOF
command -v desktop-file-validate >/dev/null 2>&1 && desktop-file-validate "$APP_DIR/hypr-orient.desktop"
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$APP_DIR" >/dev/null 2>&1 || true
say "  $APP_DIR/hypr-orient.desktop"

if [ ! -d "$HYPR_DIR" ] || [ ! -f "$HYPR_MAIN" ]; then
    say "No $HYPR_MAIN found: skipping Hyprland integration (CLI and TUI still work)."
    exit 0
fi

say "Installing Hyprland hook"
# Keybinding: only if SUPER+SHIFT+O is not already bound to something else.
BIND_IN_USE=no
if command -v hyprctl >/dev/null 2>&1 && hyprctl -j binds >/dev/null 2>&1; then
    if hyprctl -j binds | lua -e '
        local s = io.read("a")
        for obj in s:gmatch("%b{}") do
            local mm = tonumber(obj:match("\"modmask\"%s*:%s*(%d+)"))
            local key = obj:match("\"key\"%s*:%s*\"([^\"]*)\"")
            -- Lua configs store the command as an ID in "arg", so our own bind
            -- is recognised by its description instead.
            local desc = obj:match("\"description\"%s*:%s*\"([^\"]*)\"") or ""
            if mm == 65 and key and key:upper() == "O" and not desc:find("hypr%-orient") then os.exit(0) end
        end
        os.exit(1)'; then
        BIND_IN_USE=yes
    fi
fi
# A bind from an earlier hypr-orient install (enabled line in the installed
# hook) is ours, even if it predates the description tag.
if [ "$BIND_IN_USE" = yes ] && [ -f "$HOOK" ] && grep -q '^hl\.bind("SUPER + SHIFT + O"' "$HOOK"; then
    BIND_IN_USE=no
fi
if [ -f "$HOOK" ] && ! cmp -s "$SRC/config/hypr-orient.lua" "$HOOK"; then backup "$HOOK"; fi
if [ "$BIND_IN_USE" = yes ]; then
    say "  SUPER+SHIFT+O is already in use: keybinding NOT added"
    sed 's/^hl\.bind("SUPER + SHIFT + O"/-- (disabled: key already in use) &/' "$SRC/config/hypr-orient.lua" > "$HOOK"
    luac -p "$HOOK" 2>/dev/null || die "generated hook failed a syntax check: $HOOK"
else
    cp -- "$SRC/config/hypr-orient.lua" "$HOOK"
    say "  keybinding: SUPER+SHIFT+O"
fi
say "  $HOOK"

if grep -qF -- "$MARKER" "$HYPR_MAIN"; then
    say "  $HYPR_MAIN already loads hypr-orient (unchanged)"
else
    backup "$HYPR_MAIN"
    cat >> "$HYPR_MAIN" <<'EOF'

-- >>> hypr-orient >>>
-- Restores orientations saved by hypr-orient and binds SUPER+SHIFT+O.
-- Remove this block (or run hypr-orient's uninstall.sh) to disable.
do
    local ok, err = pcall(require, "hypr-orient")
    if not ok then print("hypr-orient: " .. tostring(err)) end
end
-- <<< hypr-orient <<<
EOF
    say "  appended loader block to $HYPR_MAIN"
fi

say ""
say "Done. Reload Hyprland to activate the hook and keybinding:  hyprctl reload"
