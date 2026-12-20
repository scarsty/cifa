local floor = math.floor
local create = table.create

local function big_mul_int(a, factor)
    local res, carry = create and create(#a + 1) or {}, 0
    for i = 1, #a do
        local val = carry + a[i] * factor
        res[i] = val % 10000
        carry = floor(val / 10000)
    end
    while carry > 0 do
        res[#res + 1] = carry % 10000
        carry = floor(carry / 10000)
    end
    return res
end

local function big_div_int(a, divisor)
    local len = #a
    local res, rem = create and create(len) or {}, 0
    if len == 0 then res[1] = 0 return res end
    local tmp = create and create(len) or {}
    for i = len, 1, -1 do
        local cur = rem * 10000 + a[i]
        local q = floor(cur / divisor)
        rem = cur % divisor
        tmp[len - i + 1] = q
    end
    local start = 1
    while start < len and tmp[start] == 0 do start = start + 1 end
    for i = len, start, -1 do res[len - i + 1] = tmp[i] end
    return res
end

local function storage_benchmark(mode, rounds)
    local first = 9007199254740993
    if mode == 6 then first = 19 end
    local checksum = 0
    if mode == 3 or mode == 7 then
        for n = 1, rounds do
            local value = first
            for i = 1, 128 do value = value + 1 end
            checksum = checksum + value % 1000003
        end
        return tostring(checksum)
    end
    local source = create and create(128) or {}
    if mode == 4 then
        for i = 1, 128 do source[i] = first + i - 1 end
    end
    local result = {}
    for n = 1, rounds do
        result = create and create(128) or {}
        if mode == 4 then
            for i = 1, 128 do result[i] = source[i] end
        else
            local value = first
            for i = 1, 128 do
                result[i] = value
                value = value + 1
            end
        end
        checksum = checksum + result[1] % 1000003 + result[128] % 1000003
    end
    local output = tostring(checksum)
    for i = 1, 128 do output = output .. ":" .. result[i] end
    return output
end

local function benchmark(mode, rounds)
    if mode >= 3 then return storage_benchmark(mode, rounds) end
    local a = create and create(128) or {}
    for i = 0, 127 do a[i + 1] = (i * 73 + 19) % 10000 end
    local result, checksum = {}, 0
    for n = 1, rounds do
        if mode == 0 then result = big_mul_int(a, 239)
        elseif mode == 1 then result = big_div_int(a, 239)
        else result = big_div_int(big_mul_int(a, 239), 239) end
        checksum = checksum + result[1] + result[#result]
    end
    local output = tostring(checksum)
    for i = 1, #result do output = output .. ":" .. result[i] end
    return output
end
