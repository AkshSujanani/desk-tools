-- Offline tests: no display changes, no Hyprland required.
-- Run: XDG_CONFIG_HOME=$(mktemp -d) lua tests/test_offline.lua
package.path = "lib/?.lua;" .. package.path

local json = require("hypr_orient.json")
local hypr = require("hypr_orient.hypr")
local state = require("hypr_orient.state")
local term = require("hypr_orient.term")

local passed, failed = 0, 0
local function check(name, cond, detail)
    if cond then
        passed = passed + 1
        print("PASS  " .. name)
    else
        failed = failed + 1
        print("FAIL  " .. name .. (detail and ("  -- " .. tostring(detail)) or ""))
    end
end

-- JSON
local doc = json.decode('[{"name":"eDP-1","x":0,"scale":1.25,"ok":true,"none":null,'
    .. '"s":"a\\"b\\u00e9\\ud83d\\ude00","arr":[1,-2.5e1,[]],"o":{}}]')
check("json decodes array/object", type(doc) == "table" and doc[1].name == "eDP-1")
check("json numbers", doc[1].x == 0 and doc[1].scale == 1.25 and doc[1].arr[2] == -25)
check("json escapes + surrogates", doc[1].s == 'a"bé😀', doc[1].s)
check("json null sentinel", doc[1].none == json.null)
check("json rejects garbage", json.decode("[1,") == nil)
check("json rejects trailing data", json.decode("{} x") == nil)

-- Rule generation from a monitor like this laptop's eDP-1
local edp = {
    name = "eDP-1", description = "", width = 1920, height = 1080, refresh = 120.035,
    x = 0, y = 0, scale = 1, transform = 0, focused = true, disabled = false,
    mirrored = false, vrr = false, format = "XRGB8888", cm = "srgb",
    sdrbrightness = 1, sdrsaturation = 1, sdr_min_luminance = 0.2, sdr_max_luminance = 80,
}
local ext = {
    name = "HDMI-A-1", description = "Ext", width = 2560, height = 1440, refresh = 59.951,
    x = 1920, y = 0, scale = 1.5, transform = 0, focused = false, disabled = false,
    mirrored = false, vrr = true, format = "XRGB2101010", cm = "srgb",
    sdrbrightness = 1.2, sdrsaturation = 1, sdr_min_luminance = 0.2, sdr_max_luminance = 80,
}
local off = { name = "DP-2", disabled = true, mirrored = false }
local rule = hypr.rule_lua(edp, 2)
check("rule keeps mode/position/scale", rule ==
    'hl.monitor({ output = "eDP-1", mode = "1920x1080@120.035", position = "0x0", scale = 1, transform = 2, cm = "srgb" })', rule)
local rule2 = hypr.rule_lua(ext, 0)
check("rule keeps 10-bit, vrr, sdr", rule2:find('bitdepth = 10', 1, true) and rule2:find('vrr = 1', 1, true)
    and rule2:find('sdrbrightness = 1.2', 1, true) and rule2:find('scale = 1.5', 1, true), rule2)
check("rule code compiles", load(rule, "rule", "t", { hl = { monitor = function() end } }) ~= nil)

local code = hypr.build_apply_code({ edp, ext, off }, { ["HDMI-A-1"] = 2 })
check("apply code restates every enabled monitor", select(2, code:gsub("hl%.monitor", "")) == 2, code)
check("apply code changes only target", code:find('output = "eDP%-1"[^)]-transform = 0') ~= nil
    and code:find('output = "HDMI%-A%-1"[^)]-transform = 2') ~= nil, code)
check("disabled monitor not touched", not code:find("DP-2", 1, true))
local evil = { name = 'x"); os.exit() --', width = 1, height = 1, refresh = 60, x = 0, y = 0,
    scale = 1, transform = 0, format = "", disabled = false, mirrored = false }
local sandbox_calls = 0
local fn = load(hypr.rule_lua(evil, 2), "evil", "t",
    { hl = { monitor = function(t) sandbox_calls = sandbox_calls + 1 assert(t.output == evil.name) end } })
check("names are safely quoted in generated Lua", fn and pcall(fn) and sandbox_calls == 1)
check("shell quoting", hypr.shell_quote("a'b") == [['a'\''b']])
check("default monitor = focused", hypr.default_monitor({ ext, edp }).name == "eDP-1")

-- Key parsing
local keys = term.parse_keys("\27[A\27[B\27OC\27[D\r12sSrq\27\3\27[15~")
local want = { "up", "down", "right", "left", "enter", "1", "2", "s", "s", "r", "q", "escape", "interrupt", "unknown" }
check("key parsing", table.concat(keys, ",") == table.concat(want, ","), table.concat(keys, ","))

-- State persistence (uses XDG_CONFIG_HOME so the real config is untouched)
local cfg = os.getenv("XDG_CONFIG_HOME")
check("tests use a temporary config dir", cfg and cfg:find("^/tmp/") ~= nil, cfg)
if cfg and cfg:find("^/tmp/") then
    local s0 = state.load()
    check("missing state is empty", s0 and next(s0.monitors) == nil)
    check("remember", state.remember(edp, 2) == true)
    check("remember external", state.remember(ext, 0) == true)
    local s1 = state.load()
    check("state round-trip", s1.monitors["eDP-1"].transform == 2 and s1.monitors["HDMI-A-1"].transform == 0)
    local f = io.open(state.path() .. ".bak")
    check("previous state backed up", f ~= nil)
    if f then f:close() end
    check("forget", state.forget("HDMI-A-1") == true and state.load().monitors["HDMI-A-1"] == nil)
    check("forget missing", state.forget("NOPE") == false)
    local w = io.open(state.path(), "w")
    w:write('os.execute("touch /tmp/hypr-orient-pwned") return {}')
    w:close()
    local s2, e2 = state.load()
    check("state file is data-only (no code execution)", s2 == nil and e2 ~= nil
        and io.open("/tmp/hypr-orient-pwned") == nil, e2)
    os.remove(state.path())
end

print(string.format("\n%d passed, %d failed", passed, failed))
os.exit(failed == 0 and 0 or 1)
