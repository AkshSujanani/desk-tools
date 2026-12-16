-- Minimal JSON decoder, enough for `hyprctl -j` output.
-- Supports objects, arrays, strings (with escapes and \u sequences),
-- numbers, true, false and null (decoded as the sentinel json.null).

local M = {}

M.null = setmetatable({}, { __tostring = function() return "null" end })

local escapes = {
    ['"'] = '"', ["\\"] = "\\", ["/"] = "/",
    b = "\b", f = "\f", n = "\n", r = "\r", t = "\t",
}

local function fail(str, pos, msg)
    local line = 1
    for _ in str:sub(1, pos):gmatch("\n") do line = line + 1 end
    error(string.format("JSON parse error at line %d (byte %d): %s", line, pos, msg), 0)
end

local function skip_ws(str, pos)
    return str:find("[^ \t\r\n]", pos) or (#str + 1)
end

local parse_value

local function parse_string(str, pos)
    -- pos points at the opening quote
    local out, i = {}, pos + 1
    while true do
        local c = str:sub(i, i)
        if c == "" then fail(str, i, "unterminated string") end
        if c == '"' then return table.concat(out), i + 1 end
        if c == "\\" then
            local e = str:sub(i + 1, i + 1)
            if e == "u" then
                local hex = str:sub(i + 2, i + 5)
                if not hex:match("^%x%x%x%x$") then fail(str, i, "bad \\u escape") end
                local cp = tonumber(hex, 16)
                local nexti = i + 6
                -- UTF-16 surrogate pair
                if cp >= 0xD800 and cp <= 0xDBFF and str:sub(nexti, nexti + 1) == "\\u" then
                    local lo = tonumber(str:sub(nexti + 2, nexti + 5), 16)
                    if lo and lo >= 0xDC00 and lo <= 0xDFFF then
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00)
                        nexti = nexti + 6
                    end
                end
                out[#out + 1] = utf8.char(cp)
                i = nexti
            elseif escapes[e] then
                out[#out + 1] = escapes[e]
                i = i + 2
            else
                fail(str, i, "bad escape")
            end
        else
            local j = str:find('["\\]', i) or (#str + 1)
            out[#out + 1] = str:sub(i, j - 1)
            i = j
        end
    end
end

local function parse_number(str, pos)
    local num = str:match("^-?%d+%.?%d*[eE]?[-+]?%d*", pos)
    if not num or num == "" or num == "-" then fail(str, pos, "bad number") end
    local value = tonumber(num)
    if value == nil then fail(str, pos, "bad number") end
    return value, pos + #num
end

local function parse_array(str, pos)
    local arr, n = {}, 0
    pos = skip_ws(str, pos + 1)
    if str:sub(pos, pos) == "]" then return arr, pos + 1 end
    while true do
        local value
        value, pos = parse_value(str, pos)
        n = n + 1
        arr[n] = value
        pos = skip_ws(str, pos)
        local c = str:sub(pos, pos)
        if c == "]" then return arr, pos + 1 end
        if c ~= "," then fail(str, pos, "expected ',' or ']'") end
        pos = skip_ws(str, pos + 1)
    end
end

local function parse_object(str, pos)
    local obj = {}
    pos = skip_ws(str, pos + 1)
    if str:sub(pos, pos) == "}" then return obj, pos + 1 end
    while true do
        if str:sub(pos, pos) ~= '"' then fail(str, pos, "expected string key") end
        local key
        key, pos = parse_string(str, pos)
        pos = skip_ws(str, pos)
        if str:sub(pos, pos) ~= ":" then fail(str, pos, "expected ':'") end
        local value
        value, pos = parse_value(str, skip_ws(str, pos + 1))
        obj[key] = value
        pos = skip_ws(str, pos)
        local c = str:sub(pos, pos)
        if c == "}" then return obj, pos + 1 end
        if c ~= "," then fail(str, pos, "expected ',' or '}'") end
        pos = skip_ws(str, pos + 1)
    end
end

parse_value = function(str, pos)
    pos = skip_ws(str, pos)
    local c = str:sub(pos, pos)
    if c == "{" then return parse_object(str, pos) end
    if c == "[" then return parse_array(str, pos) end
    if c == '"' then return parse_string(str, pos) end
    if c == "-" or c:match("%d") then return parse_number(str, pos) end
    if str:sub(pos, pos + 3) == "true" then return true, pos + 4 end
    if str:sub(pos, pos + 4) == "false" then return false, pos + 5 end
    if str:sub(pos, pos + 3) == "null" then return M.null, pos + 4 end
    fail(str, pos, "unexpected character '" .. c .. "'")
end

--- Decode a JSON document. Returns value, or nil and an error message.
function M.decode(str)
    if type(str) ~= "string" then return nil, "JSON input is not a string" end
    local ok, value, pos = pcall(parse_value, str, 1)
    if not ok then return nil, value end
    pos = skip_ws(str, pos)
    if pos <= #str then return nil, "trailing data after JSON document" end
    return value
end

return M
