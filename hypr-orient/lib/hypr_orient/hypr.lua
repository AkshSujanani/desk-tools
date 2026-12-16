-- Monitor control through documented Hyprland interfaces:
--   * `hyprctl -j monitors all`  - read monitors and their live configuration
--   * `hyprctl eval '<lua>'`     - apply hl.monitor() rules at runtime
-- (https://wiki.hypr.land/configuring/core/advanced-configuration/using-hyprctl/
--  https://wiki.hypr.land/configuring/core/monitors/)
--
-- hl.monitor() replaces a monitor's whole rule and every omitted field falls
-- back to its default (mode "preferred", scale "auto", position "auto"). Also,
-- pinning one monitor to an explicit position makes Hyprland re-place monitors
-- that use "auto" positions. So an orientation change re-states every enabled
-- monitor with its live mode, refresh rate, position and scale, changing only
-- the target's transform. Monitors therefore keep their current layout.

local json = require("hypr_orient.json")

local M = {}

-- wl_output transform values used by Hyprland. 180 degree rotation is 2;
-- 4-7 are mirrored ("flipped") variants and are deliberately not used.
M.NORMAL, M.FLIPPED = 0, 2

M.ORIENTATIONS = {
    { transform = 0, name = "Landscape",         degrees = "0°" },
    { transform = 2, name = "Landscape Flipped", degrees = "180°" },
}

local TRANSFORM_NAMES = {
    [0] = "Landscape (0°)", [1] = "Portrait (90°)", [2] = "Landscape Flipped (180°)",
    [3] = "Portrait (270°)", [4] = "Mirrored", [5] = "Mirrored 90°",
    [6] = "Mirrored 180°", [7] = "Mirrored 270°",
}

function M.transform_name(t)
    return TRANSFORM_NAMES[t] or ("transform " .. tostring(t))
end

--- Quote one argument for /bin/sh.
function M.shell_quote(s)
    s = tostring(s)
    return "'" .. s:gsub("'", "'\\''") .. "'"
end

--- Run a command given as an argv list. Returns output, success, exit code.
function M.run(argv)
    local parts = {}
    for i, a in ipairs(argv) do parts[i] = M.shell_quote(a) end
    local p, err = io.popen(table.concat(parts, " ") .. " 2>&1", "r")
    if not p then return err or "failed to start command", false, -1 end
    local out = p:read("a") or ""
    local ok, _, code = p:close()
    return out, ok == true, code or (ok and 0 or 1)
end

local function hyprctl_error(out, code)
    out = (out or ""):gsub("%s+$", "")
    if out:find("not set", 1, true) or out:find("Couldn't connect", 1, true)
        or out:find("No such file", 1, true) or code == 127 then
        return "Hyprland is not running or not reachable (" .. (out ~= "" and out or "hyprctl failed") .. ")"
    end
    return out ~= "" and out or ("hyprctl exited with code " .. tostring(code))
end

local function is_null(v) return v == nil or v == json.null end

--- Return all monitors (active and inactive) as plain tables, or nil, error.
function M.monitors()
    local out, ok, code = M.run({ "hyprctl", "-j", "monitors", "all" })
    if not ok then return nil, hyprctl_error(out, code) end
    local data, err = json.decode(out)
    if not data then return nil, "Could not parse hyprctl output: " .. err end
    if type(data) ~= "table" then return nil, "Unexpected hyprctl output" end
    local list = {}
    for _, m in ipairs(data) do
        if type(m) == "table" and type(m.name) == "string" then
            local mirror = m.mirrorOf
            list[#list + 1] = {
                id = tonumber(m.id) or #list,
                name = m.name,
                description = type(m.description) == "string" and m.description or "",
                width = tonumber(m.width) or 0,
                height = tonumber(m.height) or 0,
                refresh = tonumber(m.refreshRate) or 0,
                x = tonumber(m.x) or 0,
                y = tonumber(m.y) or 0,
                scale = tonumber(m.scale) or 1,
                transform = tonumber(m.transform) or 0,
                focused = m.focused == true,
                disabled = m.disabled == true,
                mirrored = not is_null(mirror) and tostring(mirror) ~= "none",
                vrr = m.vrr == true,
                format = type(m.currentFormat) == "string" and m.currentFormat or "",
                cm = type(m.colorManagementPreset) == "string" and m.colorManagementPreset or nil,
                sdrbrightness = tonumber(m.sdrBrightness),
                sdrsaturation = tonumber(m.sdrSaturation),
                sdr_min_luminance = tonumber(m.sdrMinLuminance),
                sdr_max_luminance = tonumber(m.sdrMaxLuminance),
            }
        end
    end
    table.sort(list, function(a, b) return a.id < b.id end)
    return list
end

--- Monitors that can be rotated: enabled and not mirroring another output.
function M.usable(list)
    local out = {}
    for _, m in ipairs(list) do
        if not m.disabled and not m.mirrored then out[#out + 1] = m end
    end
    return out
end

local function fmt_num(n, decimals)
    local s = string.format("%." .. decimals .. "f", n)
    s = s:gsub("0+$", ""):gsub("%.$", "")
    return s
end

function M.mode_string(m)
    return string.format("%dx%d@%s", m.width, m.height, fmt_num(m.refresh, 3))
end

local function lua_value(v)
    if type(v) == "string" then return string.format("%q", v) end
    if math.type(v) == "integer" then return tostring(v) end
    return fmt_num(v, 6)
end

--- Build a Lua hl.monitor() call that re-states monitor `m` exactly,
--- with `transform` as its new transform.
function M.rule_lua(m, transform)
    local fields = {
        { "output", m.name },
        { "mode", M.mode_string(m) },
        { "position", string.format("%dx%d", m.x, m.y) },
        { "scale", m.scale },
        { "transform", math.tointeger(transform) or 0 },
    }
    -- Keep colour settings that hyprctl reports; omitted fields would reset.
    if m.cm and m.cm ~= "" then fields[#fields + 1] = { "cm", m.cm } end
    if m.format:find("2101010", 1, true) or m.format:find("101010", 1, true) then
        fields[#fields + 1] = { "bitdepth", 10 }
    end
    if m.vrr then fields[#fields + 1] = { "vrr", 1 } end
    local defaults = { sdrbrightness = 1, sdrsaturation = 1, sdr_min_luminance = 0.2, sdr_max_luminance = 80 }
    for _, key in ipairs({ "sdrbrightness", "sdrsaturation", "sdr_min_luminance", "sdr_max_luminance" }) do
        local v = m[key]
        if v and math.abs(v - defaults[key]) > 1e-6 then
            if key == "sdr_max_luminance" then v = math.floor(v + 0.5) end
            fields[#fields + 1] = { key, v }
        end
    end
    local parts = {}
    for _, f in ipairs(fields) do parts[#parts + 1] = f[1] .. " = " .. lua_value(f[2]) end
    return "hl.monitor({ " .. table.concat(parts, ", ") .. " })"
end

--- Lua code applying `changes` (name -> transform), re-stating every usable monitor.
function M.build_apply_code(list, changes)
    local calls = {}
    for _, m in ipairs(M.usable(list)) do
        local t = changes[m.name]
        if t == nil then t = m.transform end
        calls[#calls + 1] = M.rule_lua(m, t)
    end
    return table.concat(calls, " ")
end

--- Find a monitor by exact name.
function M.find(list, name)
    for _, m in ipairs(list) do
        if m.name == name then return m end
    end
    return nil
end

--- The monitor to use when none is named: focused one, else the first usable.
function M.default_monitor(list)
    local usable = M.usable(list)
    for _, m in ipairs(usable) do
        if m.focused then return m end
    end
    return usable[1]
end

local function eval(code)
    local out, ok, code_ = M.run({ "hyprctl", "eval", code })
    out = (out or ""):gsub("%s+$", "")
    if not ok or out:sub(1, 6) == "error:" then
        return nil, hyprctl_error(out, code_)
    end
    return true
end

--- Apply transforms. `changes` maps monitor name -> transform (0 or 2).
--- Verifies the result and that mode, scale and position were preserved.
--- Returns true, or nil and an error message.
function M.apply(changes)
    local list, err = M.monitors()
    if not list then return nil, err end
    local before = {}
    for name, t in pairs(changes) do
        if t ~= M.NORMAL and t ~= M.FLIPPED then
            return nil, "Unsupported transform " .. tostring(t)
        end
        local m = M.find(list, name)
        if not m then return nil, "Monitor '" .. name .. "' is not connected" end
        if m.disabled then return nil, "Monitor '" .. name .. "' is disabled" end
        if m.mirrored then return nil, "Monitor '" .. name .. "' mirrors another output; rotate the source instead" end
        before[name] = m
    end
    local ok, eerr = eval(M.build_apply_code(list, changes))
    if not ok then return nil, "Hyprland rejected the change: " .. eerr end

    -- Verify the new live state.
    local after_list, aerr = M.monitors()
    if not after_list then return nil, "Change sent, but re-reading monitors failed: " .. aerr end
    local problems = {}
    for name, t in pairs(changes) do
        local a, b = M.find(after_list, name), before[name]
        if not a then
            problems[#problems + 1] = name .. " disappeared after the change"
        else
            if a.transform ~= t then
                problems[#problems + 1] = string.format("%s reports transform %d, expected %d", name, a.transform, t)
            end
            if a.width ~= b.width or a.height ~= b.height or math.abs(a.refresh - b.refresh) > 0.05 then
                problems[#problems + 1] = name .. " mode changed: " .. M.mode_string(b) .. " -> " .. M.mode_string(a)
            end
            if math.abs(a.scale - b.scale) > 1e-6 then
                problems[#problems + 1] = string.format("%s scale changed: %s -> %s", name, b.scale, a.scale)
            end
        end
    end
    for _, b in ipairs(M.usable(list)) do
        local a = M.find(after_list, b.name)
        if a and (a.x ~= b.x or a.y ~= b.y) then
            problems[#problems + 1] = string.format("%s moved from %d,%d to %d,%d", b.name, b.x, b.y, a.x, a.y)
        end
    end
    if #problems > 0 then return nil, table.concat(problems, "; ") end
    return true
end

return M
