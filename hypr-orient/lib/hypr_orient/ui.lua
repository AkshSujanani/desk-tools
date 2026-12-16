-- Interactive TUI: monitor/orientation selection, apply with a keep-or-revert
-- countdown, and optional persistent save.

local hypr = require("hypr_orient.hypr")
local state = require("hypr_orient.state")
local term = require("hypr_orient.term")

local M = {}

local KEEP_SECONDS = 15

local C = {
    reset = "\27[0m", bold = "\27[1m", dim = "\27[2m", rev = "\27[7m",
    green = "\27[32m", red = "\27[31m", yellow = "\27[33m", cyan = "\27[36m",
}

local ui = {
    monitors = {},  -- usable monitors
    mi = 1,         -- selected monitor index
    oi = 1,         -- selected orientation index (into hypr.ORIENTATIONS)
    saved = { monitors = {} },
    status = nil,   -- { kind = "ok"|"err"|"info", text = "..." }
    banner = nil,   -- countdown banner text
}

local function orientation_index(transform)
    for i, o in ipairs(hypr.ORIENTATIONS) do
        if o.transform == transform then return i end
    end
    return nil
end

local function set_status(kind, text) ui.status = { kind = kind, text = text } end

local function selected() return ui.monitors[ui.mi] end

local function refresh(keep_name)
    local list, err = hypr.monitors()
    if not list then
        ui.monitors = {}
        set_status("err", err)
        return false
    end
    ui.monitors = hypr.usable(list)
    local s, serr = state.load()
    ui.saved = s or { monitors = {} }
    if not s then set_status("err", serr) end
    if #ui.monitors == 0 then
        set_status("err", "No enabled monitors found")
        return false
    end
    ui.mi = 1
    local want = keep_name
    if not want then
        local d = hypr.default_monitor(list)
        want = d and d.name
    end
    for i, m in ipairs(ui.monitors) do
        if m.name == want then ui.mi = i end
    end
    ui.oi = orientation_index(selected().transform) or 1
    return true
end

local function clip(s, cols)
    -- Clip visible text (ignores escape codes) to the terminal width.
    local out, visible, i = {}, 0, 1
    while i <= #s do
        local esc = s:match("^\27%[[%d;?]*%a", i)
        if esc then
            out[#out + 1] = esc
            i = i + #esc
        else
            local ch = s:match("^[%z\1-\127\194-\244][\128-\191]*", i) or s:sub(i, i)
            if visible >= cols then break end
            out[#out + 1] = ch
            visible = visible + 1
            i = i + #ch
        end
    end
    return table.concat(out)
end

local function render()
    local _, cols = term.size()
    local lines = {}
    local function add(s) lines[#lines + 1] = s or "" end

    add(" " .. C.bold .. "hypr-orient" .. C.reset .. C.dim .. "  Hyprland display orientation" .. C.reset)
    add("")
    local m = selected()
    if m then
        local saved = ui.saved.monitors[m.name]
        add(string.format(" Monitor  %s◀%s %s%s%s %s▶%s  %s(%d/%d)%s",
            C.dim, C.reset, C.bold .. C.cyan, m.name, C.reset, C.dim, C.reset,
            C.dim, ui.mi, #ui.monitors, C.reset))
        if m.description ~= "" then add("          " .. C.dim .. m.description .. C.reset) end
        add(string.format("          %s  scale %s  at %d,%d",
            hypr.mode_string(m) .. "Hz", tostring(m.scale), m.x, m.y))
        add("          Current: " .. C.bold .. hypr.transform_name(m.transform) .. C.reset
            .. "   Saved: " .. (saved and hypr.transform_name(saved.transform) or C.dim .. "not saved" .. C.reset))
        add("")
        add(" Orientation")
        for i, o in ipairs(hypr.ORIENTATIONS) do
            local mark = (o.transform == m.transform) and C.green .. " ●" .. C.reset or "  "
            local text = string.format(" %d  %-18s %5s ", i, o.name, o.degrees)
            if i == ui.oi then
                add("   " .. C.rev .. "❯" .. text .. C.reset .. mark)
            else
                add("    " .. text .. mark)
            end
        end
    else
        add(" " .. C.red .. "No monitors available." .. C.reset .. " Press R to retry.")
    end
    add("")
    if ui.banner then
        add(" " .. C.yellow .. C.bold .. ui.banner .. C.reset)
    elseif ui.status then
        local color = ui.status.kind == "ok" and C.green or ui.status.kind == "err" and C.red or C.cyan
        add(" " .. color .. ui.status.text .. C.reset)
    else
        add("")
    end
    add("")
    add(C.dim .. " ←→ monitor  ↑↓ orientation  1/2 pick  Enter apply  S save  R refresh  Q quit" .. C.reset)

    local buf = { "\27[H" }
    -- Output post-processing (onlcr) stays enabled, so "\n" becomes CR LF.
    for _, l in ipairs(lines) do buf[#buf + 1] = clip(l, cols - 1) .. C.reset .. "\27[K\n" end
    buf[#buf + 1] = "\27[J"
    term.write(table.concat(buf))
    term.flush()
end

-- After applying, ask the user to keep the change; revert on timeout.
local function confirm_keep(name, previous)
    for remaining = KEEP_SECONDS, 1, -1 do
        ui.banner = string.format("Keep this orientation?  Y/Enter = keep   N/Esc = revert   (reverting in %ds)", remaining)
        render()
        local keys = term.read_keys_timeout(1)
        if #keys > 0 then
            local k = keys[1]
            ui.banner = nil
            if k == "y" or k == "enter" then return true end
            break
        end
    end
    ui.banner = nil
    local ok, err = hypr.apply({ [name] = previous })
    if ok then
        set_status("info", "Reverted " .. name .. " to " .. hypr.transform_name(previous))
    else
        set_status("err", "Revert failed: " .. err .. "  — run: hypr-orient --normal " .. name)
    end
    return false
end

local function do_apply(save)
    local m = selected()
    if not m then set_status("err", "No monitor selected") return end
    local target = hypr.ORIENTATIONS[ui.oi].transform
    local name, previous = m.name, m.transform

    if target ~= previous then
        set_status("info", "Applying " .. hypr.transform_name(target) .. " to " .. name .. "…")
        render()
        local ok, err = hypr.apply({ [name] = target })
        if not ok then
            set_status("err", "Could not apply: " .. err)
            refresh(name)
            return
        end
        refresh(name)
        if not confirm_keep(name, previous) then
            refresh(name)
            return
        end
    end

    if save then
        local cur = selected()
        local ok, err = state.remember(cur, target)
        if ok then
            set_status("ok", string.format("%s set to %s and saved (restored at login)", name, hypr.transform_name(target)))
        else
            set_status("err", "Applied, but saving failed: " .. err)
        end
        refresh(name)
    elseif target ~= previous then
        set_status("ok", string.format("%s set to %s (not saved; press S to keep it after logout)", name, hypr.transform_name(target)))
    else
        set_status("info", name .. " is already " .. hypr.transform_name(target))
    end
end

local function handle(key)
    local n = #ui.monitors
    if key == "q" or key == "escape" or key == "interrupt" then return false end
    if key == "left" and n > 0 then
        ui.mi = (ui.mi - 2) % n + 1
        ui.oi = orientation_index(selected().transform) or 1
        ui.status = nil
    elseif key == "right" and n > 0 then
        ui.mi = ui.mi % n + 1
        ui.oi = orientation_index(selected().transform) or 1
        ui.status = nil
    elseif key == "up" then
        ui.oi = (ui.oi - 2) % #hypr.ORIENTATIONS + 1
    elseif key == "down" then
        ui.oi = ui.oi % #hypr.ORIENTATIONS + 1
    elseif key == "1" or key == "2" then
        ui.oi = tonumber(key)
    elseif key == "enter" then
        do_apply(false)
    elseif key == "s" then
        do_apply(true)
    elseif key == "r" then
        local m = selected()
        if refresh(m and m.name) then set_status("info", "Monitors refreshed (" .. #ui.monitors .. " found)") end
    end
    return true
end

--- Run the TUI. Returns an exit code.
function M.run()
    local ok, err = term.enter()
    if not ok then
        io.stderr:write("hypr-orient: cannot start the interactive interface: " .. err .. "\n")
        return 2
    end
    local code = 0
    local success, perr = xpcall(function()
        refresh(nil)
        while true do
            render()
            local keys = term.read_keys()
            if keys == nil then break end -- terminal closed
            local keep_going = true
            for _, k in ipairs(keys) do
                if not handle(k) then keep_going = false break end
            end
            if not keep_going then break end
        end
    end, debug.traceback)
    term.leave()
    if not success then
        io.stderr:write("hypr-orient: internal error:\n" .. tostring(perr) .. "\n")
        code = 1
    end
    return code
end

return M
