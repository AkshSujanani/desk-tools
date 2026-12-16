#!/bin/sh
# Remove hypr-orient. Keeps the saved-state file unless --purge is given.
# Does not change the current orientation; run `hypr-orient --normal` first
# if a monitor is flipped and you want it back to landscape.
set -eu

DATA_DIR="${XDG_DATA_HOME:-$HOME/.local/share}"
HYPR_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/hypr"
HYPR_MAIN="$HYPR_DIR/hyprland.lua"
STAMP=$(date +%Y%m%d-%H%M%S)
PURGE=no
[ "${1:-}" = "--purge" ] && PURGE=yes

if [ -f "$HYPR_MAIN" ] && grep -qF -- "-- >>> hypr-orient >>>" "$HYPR_MAIN"; then
    BAK="$HYPR_MAIN.bak-hypr-orient-uninstall-$STAMP"
    n=1
    while [ -e "$BAK" ]; do BAK="$HYPR_MAIN.bak-hypr-orient-uninstall-$STAMP-$n"; n=$((n + 1)); done
    cp -p -- "$HYPR_MAIN" "$BAK"
    # Delete the marked block and the blank line the installer put before it.
    lua - "$HYPR_MAIN" <<'EOF'
local path = arg[1]
local f = assert(io.open(path)) local s = f:read("a") f:close()
local out, n = s:gsub("\n?%-%- >>> hypr%-orient >>>.-%-%- <<< hypr%-orient <<<\n?", "\n", 1)
if n == 1 then
    out = out:gsub("\n\n+$", "\n")
    local w = assert(io.open(path .. ".tmp", "w")) w:write(out) w:close()
    assert(os.rename(path .. ".tmp", path))
end
EOF
    echo "Removed loader block from $HYPR_MAIN (backup: $BAK)"
fi

rm -f -- "$HYPR_DIR/hypr-orient.lua" \
         "$HOME/.local/bin/hypr-orient" \
         "$DATA_DIR/applications/hypr-orient.desktop"
rm -rf -- "$DATA_DIR/hypr-orient"
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$DATA_DIR/applications" >/dev/null 2>&1 || true
echo "Removed program, modules, desktop entry and Hyprland hook."

if [ "$PURGE" = yes ]; then
    rm -f -- "$HYPR_DIR/hypr-orient-state.lua" "$HYPR_DIR/hypr-orient-state.lua.bak"
    echo "Removed saved orientations."
else
    echo "Kept saved orientations: $HYPR_DIR/hypr-orient-state.lua (use --purge to remove)"
fi
echo "Run 'hyprctl reload' to unload the keybinding."
