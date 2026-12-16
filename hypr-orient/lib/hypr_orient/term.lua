-- Terminal handling without external Lua libraries.
--
-- The UI talks to the controlling terminal through /dev/tty, not stdin and
-- stdout. That works however the program was started (Ghostty, a keybinding
-- that runs `ghostty -e`, a .desktop entry, or with stdout redirected), and the
-- question "is there a usable terminal?" becomes "can /dev/tty be opened?".
--
-- Lua has no non-blocking or timed reads, so keys are read by `dd` from
-- /dev/tty in a raw mode with an inter-byte timeout (VMIN=1, VTIME=1). One read
-- returns a whole escape sequence such as "\27[A", and a lone Escape returns
-- after 0.1 s instead of blocking. Signals (isig) are disabled in raw mode, so
-- Ctrl-C and Ctrl-Z arrive as keys and the program can always restore the
-- terminal itself.

local M = {}

local tty_out = nil
local saved_stty = nil
local active = false

local function sh(cmd)
    local ok = os.execute(cmd)
    return ok == true
end

local function capture(cmd)
    local p = io.popen(cmd, "r")
    if not p then return nil end
    local out = p:read("a")
    p:close()
    return out
end

--- Can we talk to a terminal? Returns true, or false and a reason.
function M.available()
    local f, err = io.open("/dev/tty", "r+")
    if not f then return false, "no controlling terminal (" .. tostring(err) .. ")" end
    f:close()
    local probe = capture("stty -g < /dev/tty 2>/dev/null")
    if not probe or probe:gsub("%s+", "") == "" then
        return false, "/dev/tty is not a usable terminal"
    end
    return true
end

function M.write(s)
    tty_out:write(s)
end

function M.flush()
    tty_out:flush()
end

function M.size()
    local out = capture("stty size < /dev/tty 2>/dev/null") or ""
    local rows, cols = out:match("(%d+)%s+(%d+)")
    rows, cols = tonumber(rows) or 0, tonumber(cols) or 0
    -- Some terminals/ptys report 0x0 until resized; fall back to 80x24.
    if rows < 5 then rows = 24 end
    if cols < 20 then cols = 80 end
    return rows, cols
end

--- Enter raw mode and the alternate screen. Returns true or nil, error.
function M.enter()
    local ok, why = M.available()
    if not ok then return nil, why end
    local state = capture("stty -g < /dev/tty 2>/dev/null") or ""
    state = state:gsub("%s+$", "")
    if not state:match("^[%w:=%-]+$") then return nil, "could not save terminal settings" end
    saved_stty = state
    tty_out = assert(io.open("/dev/tty", "w"))
    tty_out:setvbuf("full")
    if not sh("stty -icanon -echo -isig -ixon -iexten min 1 time 1 < /dev/tty 2>/dev/null") then
        M.leave()
        return nil, "could not switch the terminal to raw mode"
    end
    active = true
    -- alternate screen, hide cursor, clear
    M.write("\27[?1049h\27[?25l\27[H\27[2J")
    M.flush()
    return true
end

--- Restore the terminal. Safe to call more than once.
function M.leave()
    if tty_out then
        if active then
            tty_out:write("\27[0m\27[?25h\27[?1049l")
        end
        tty_out:flush()
    end
    if saved_stty then
        sh("stty " .. saved_stty .. " < /dev/tty 2>/dev/null")
    end
    if tty_out then tty_out:close() end
    tty_out, saved_stty, active = nil, nil, false
end

-- Translate raw bytes into a list of key names.
local SEQ = {
    ["\27[A"] = "up", ["\27[B"] = "down", ["\27[C"] = "right", ["\27[D"] = "left",
    ["\27OA"] = "up", ["\27OB"] = "down", ["\27OC"] = "right", ["\27OD"] = "left",
}

function M.parse_keys(bytes)
    local keys, i = {}, 1
    while i <= #bytes do
        local c = bytes:sub(i, i)
        if c == "\27" then
            local seq3 = bytes:sub(i, i + 2)
            if SEQ[seq3] then
                keys[#keys + 1] = SEQ[seq3]
                i = i + 3
            elseif bytes:sub(i + 1, i + 1) == "[" or bytes:sub(i + 1, i + 1) == "O" then
                -- other CSI/SS3 sequence (e.g. F-keys, Home): skip it
                local j = bytes:find("[@-~]", i + 2) or #bytes
                keys[#keys + 1] = "unknown"
                i = j + 1
            else
                keys[#keys + 1] = "escape"
                i = i + 1
            end
        elseif c == "\r" or c == "\n" then
            keys[#keys + 1] = "enter"; i = i + 1
        elseif c == "\3" then
            keys[#keys + 1] = "interrupt"; i = i + 1
        else
            keys[#keys + 1] = c:lower(); i = i + 1
        end
    end
    return keys
end

--- Block until at least one key arrives. Returns a list of keys, or nil if
--- the terminal went away (hangup), so callers never spin on empty reads.
function M.read_keys()
    local bytes = capture("dd bs=32 count=1 2>/dev/null < /dev/tty") or ""
    if bytes == "" then return nil end
    return M.parse_keys(bytes)
end

--- Wait up to `seconds` (whole seconds, <= 25) for a key.
--- Returns the list of keys, or an empty list on timeout.
function M.read_keys_timeout(seconds)
    local tenths = math.max(1, math.min(255, math.floor(seconds * 10)))
    sh("stty min 0 time " .. tenths .. " < /dev/tty 2>/dev/null")
    local bytes = capture("dd bs=32 count=1 2>/dev/null < /dev/tty") or ""
    sh("stty min 1 time 1 < /dev/tty 2>/dev/null")
    if bytes == "" then return {} end
    return M.parse_keys(bytes)
end

return M
