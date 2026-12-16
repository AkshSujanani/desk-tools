-- hypr-orient Hyprland integration (installed by hypr-orient's install.sh).
--
-- Loaded from hyprland.lua with:  pcall(require, "hypr-orient")
--
-- * Restores orientations saved with `hypr-orient` (state file:
--   ~/.config/hypr/hypr-orient-state.lua) when Hyprland starts, when the config
--   is reloaded, and when a monitor is connected. It runs `hypr-orient --restore`,
--   which only changes `transform` and re-states each monitor's live mode,
--   refresh rate, position and scale. No static monitor rules are written, so it
--   cannot conflict with modules/monitors.lua or DMS's dms/outputs.lua.
-- * Binds SUPER + SHIFT + O to open the TUI in Ghostty.
--
-- To disable, remove the hypr-orient lines from hyprland.lua (or run uninstall.sh).

local bin = (os.getenv("HOME") or "") .. "/.local/bin/hypr-orient"

local function sh_quote(s)
    return "'" .. s:gsub("'", "'\\''") .. "'"
end

-- Small delay so monitor rules from the config have been applied first.
-- Keep a reference to the timer so it is not garbage-collected before firing.
local pending = nil
local function restore_later()
    if pending then pending:set_enabled(false) end
    pending = hl.timer(function()
        pending = nil
        hl.exec_cmd(sh_quote(bin) .. " --restore")
    end, { timeout = 750, type = "oneshot" })
end

hl.on("hyprland.start", restore_later)
hl.on("config.reloaded", restore_later)
hl.on("monitor.added", restore_later)

-- Keep this call on one line: install.sh comments it out if the key is taken.
local tui_cmd = "ghostty --title=hypr-orient -e " .. sh_quote(bin)
hl.bind("SUPER + SHIFT + O", hl.dsp.exec_cmd(tui_cmd), { description = "hypr-orient: display orientation TUI" })
