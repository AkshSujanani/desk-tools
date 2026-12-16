-- Command-line entry point.

local hypr = require("hypr_orient.hypr")
local state = require("hypr_orient.state")

local M = {}

local EXIT = { ok = 0, failed = 1, usage = 2, no_hyprland = 3, no_monitor = 4 }
M.EXIT = EXIT

local HELP = [[
hypr-orient - switch Hyprland monitors between Landscape and Landscape Flipped

Usage:
  hypr-orient                      Interactive TUI (opens Ghostty if no terminal)
  hypr-orient --list               List monitors, orientations and saved settings
  hypr-orient --normal [MONITOR]   Landscape, 0 degrees
  hypr-orient --flipped [MONITOR]  Landscape Flipped, rotated 180 degrees
  hypr-orient --help               Show this help

Options for --normal / --flipped:
  --save                           Also save it, so it is restored at login

Maintenance:
  hypr-orient --restore            Re-apply saved orientations (run by Hyprland)
  hypr-orient --forget MONITOR     Remove a saved orientation
  hypr-orient --version            Print the version

MONITOR is an output name from --list (e.g. eDP-1). Without it, the focused
monitor is used. Changes made without --save last until logout or
`hyprctl reload`.

TUI keys: Left/Right monitor, Up/Down orientation, 1 Landscape,
2 Landscape Flipped, Enter apply, S apply and save, R refresh, Q/Esc quit.

Recovery: `hypr-orient --normal` (or `hyprctl reload` for unsaved changes).

Exit codes: 0 ok, 1 failure, 2 usage error or no terminal,
3 Hyprland not reachable, 4 monitor not found or not usable.
]]

M.VERSION = "1.0.0"

local function out(s) io.stdout:write(s, "\n") end
local function err(s) io.stderr:write("hypr-orient: ", s, "\n") end

local function hypr_unreachable(msg)
    return msg:find("not running or not reachable", 1, true) ~= nil
end

local function load_monitors()
    local list, e = hypr.monitors()
    if not list then
        err(e)
        return nil, hypr_unreachable(e) and EXIT.no_hyprland or EXIT.failed
    end
    return list
end

local function cmd_list()
    local list, code = load_monitors()
    if not list then return code end
    local saved = state.load() or { monitors = {} }
    local rows = { { "MONITOR", "ORIENTATION", "MODE", "SCALE", "POSITION", "SAVED" } }
    local seen = {}
    for _, m in ipairs(list) do
        seen[m.name] = true
        local orient = hypr.transform_name(m.transform)
        if m.disabled then orient = "(disabled)" elseif m.mirrored then orient = "(mirroring)" end
        local s = saved.monitors[m.name]
        rows[#rows + 1] = {
            m.name .. (m.focused and "*" or ""), orient, hypr.mode_string(m) .. "Hz",
            tostring(m.scale), string.format("%d,%d", m.x, m.y),
            s and hypr.transform_name(s.transform) or "-",
        }
    end
    for name, s in pairs(saved.monitors) do
        if not seen[name] then
            rows[#rows + 1] = { name, "(disconnected)", "-", "-", "-", hypr.transform_name(s.transform) }
        end
    end
    local widths = {}
    for _, r in ipairs(rows) do
        for i, c in ipairs(r) do widths[i] = math.max(widths[i] or 0, utf8.len(c) or #c) end
    end
    for _, r in ipairs(rows) do
        local cells = {}
        for i, c in ipairs(r) do
            cells[i] = i < #r and (c .. string.rep(" ", widths[i] - (utf8.len(c) or #c))) or c
        end
        out(table.concat(cells, "  "))
    end
    out("* focused monitor")
    return EXIT.ok
end

local function cmd_set(transform, name, save)
    local list, code = load_monitors()
    if not list then return code end
    local m
    if name then
        m = hypr.find(list, name)
        if not m then
            local names = {}
            for _, x in ipairs(list) do names[#names + 1] = x.name end
            err("monitor '" .. name .. "' not found. Connected: " .. (#names > 0 and table.concat(names, ", ") or "none"))
            return EXIT.no_monitor
        end
    else
        m = hypr.default_monitor(list)
        if not m then err("no enabled monitor found") return EXIT.no_monitor end
    end
    if m.disabled or m.mirrored then
        err("monitor '" .. m.name .. "' is " .. (m.disabled and "disabled" or "mirroring another output"))
        return EXIT.no_monitor
    end
    if m.transform == transform then
        out(m.name .. " is already " .. hypr.transform_name(transform))
    else
        local ok, e = hypr.apply({ [m.name] = transform })
        if not ok then
            err(e)
            return hypr_unreachable(e) and EXIT.no_hyprland or EXIT.failed
        end
        out(m.name .. ": " .. hypr.transform_name(m.transform) .. " -> " .. hypr.transform_name(transform))
    end
    if save then
        local ok, e = state.remember(m, transform)
        if not ok then err("applied, but could not save: " .. e) return EXIT.failed end
        out("Saved to " .. state.path())
    end
    return EXIT.ok
end

local function cmd_restore()
    local saved, e = state.load()
    if not saved then err(e) return EXIT.failed end
    if next(saved.monitors) == nil then return EXIT.ok end
    local list, code = load_monitors()
    if not list then return code end
    local changes, n = {}, 0
    for _, m in ipairs(hypr.usable(list)) do
        local s = saved.monitors[m.name]
        if s and s.transform ~= m.transform then
            changes[m.name] = s.transform
            n = n + 1
        end
    end
    if n == 0 then return EXIT.ok end
    local ok, aerr = hypr.apply(changes)
    if not ok then err("restore failed: " .. aerr) return EXIT.failed end
    for name, t in pairs(changes) do out("Restored " .. name .. " to " .. hypr.transform_name(t)) end
    return EXIT.ok
end

local function cmd_forget(name)
    local removed, e = state.forget(name)
    if removed == nil then err(e) return EXIT.failed end
    if not removed then err("no saved orientation for '" .. name .. "'") return EXIT.no_monitor end
    out("Forgot saved orientation for " .. name .. " (current orientation unchanged)")
    return EXIT.ok
end

-- Interactive mode. If there is no terminal (e.g. started from a launcher
-- without one), reopen inside Ghostty instead of failing.
local function cmd_tui(self_path)
    local term = require("hypr_orient.term")
    local ok, why = term.available()
    if ok then return require("hypr_orient.ui").run() end

    if os.getenv("HYPR_ORIENT_SPAWNED") == "1" then
        err("no usable terminal even after opening Ghostty: " .. why)
        return EXIT.usage
    end
    local has_ghostty = os.execute("command -v ghostty >/dev/null 2>&1") == true
    if has_ghostty and (os.getenv("WAYLAND_DISPLAY") or "") ~= "" then
        local cmd = "HYPR_ORIENT_SPAWNED=1 setsid -f ghostty --title=hypr-orient -e "
            .. hypr.shell_quote(self_path) .. " >/dev/null 2>&1 </dev/null"
        if os.execute(cmd) == true then return EXIT.ok end
    end
    err("an interactive terminal is required (" .. why .. ").")
    err("run it from a terminal, use `ghostty -e hypr-orient`, or use --list/--normal/--flipped.")
    os.execute("command -v notify-send >/dev/null 2>&1 && notify-send 'hypr-orient' "
        .. hypr.shell_quote("Could not open a terminal: " .. why) .. " >/dev/null 2>&1")
    return EXIT.usage
end

function M.main(argv, self_path)
    argv = argv or {}
    local action, monitor, save = nil, nil, false
    local i = 1
    while i <= #argv do
        local a = argv[i]
        if a == "-h" or a == "--help" then
            action = action or "help"
        elseif a == "--version" then
            action = action or "version"
        elseif a == "--list" or a == "-l" then
            action = action or "list"
        elseif a == "--normal" or a == "--flipped" then
            if action and action ~= a then err("choose only one of --normal / --flipped") return EXIT.usage end
            action = a
        elseif a == "--restore" then
            action = action or "restore"
        elseif a == "--forget" then
            action = "forget"
        elseif a == "--save" then
            save = true
        elseif a:sub(1, 1) == "-" then
            err("unknown option '" .. a .. "' (see --help)")
            return EXIT.usage
        else
            if monitor then err("only one monitor name may be given") return EXIT.usage end
            monitor = a
        end
        i = i + 1
    end

    if action == "help" then io.stdout:write(HELP) return EXIT.ok end
    if action == "version" then out("hypr-orient " .. M.VERSION) return EXIT.ok end
    if save and action ~= "--normal" and action ~= "--flipped" then
        err("--save only works with --normal or --flipped")
        return EXIT.usage
    end
    if monitor and action ~= "--normal" and action ~= "--flipped" and action ~= "forget" then
        err("unexpected argument '" .. monitor .. "' (see --help)")
        return EXIT.usage
    end
    if action == "list" then return cmd_list() end
    if action == "--normal" then return cmd_set(hypr.NORMAL, monitor, save) end
    if action == "--flipped" then return cmd_set(hypr.FLIPPED, monitor, save) end
    if action == "restore" then return cmd_restore() end
    if action == "forget" then
        if not monitor then err("--forget needs a monitor name") return EXIT.usage end
        return cmd_forget(monitor)
    end
    return cmd_tui(self_path or "hypr-orient")
end

return M
