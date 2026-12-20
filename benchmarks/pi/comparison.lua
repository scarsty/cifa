-- Same base-10000 arithmetic and two-array division as both Cifa scripts.
-- Use native Lua operators, numeric for loops and 1-based array indices.
local create = table.create  -- Lua 5.5 can reserve storage like vector.reserve.
local function big_is_zero(a)
    return #a == 0 or (#a == 1 and a[1] == 0)
end

local function big_add(a, b)
    local len_a, len_b = #a, #b
    local len = len_a
    if len_b > len then len = len_b end
    local res, carry = create and create(len + 1) or {}, 0
    for i = 1, len do
        local x, y = 0, 0
        if i <= len_a then x = a[i] end
        if i <= len_b then y = b[i] end
        local sum = x + y + carry
        res[i] = sum % 10000
        carry = sum // 10000
    end
    while carry > 0 do
        res[#res + 1] = carry % 10000
        carry = carry // 10000
    end
    return res
end

local function big_sub(a, b)
    local res, borrow = create and create(#a) or {}, 0
    local len_b = #b
    for i = 1, #a do
        local y = 0
        if i <= len_b then y = b[i] end
        local diff = a[i] - y - borrow
        if diff < 0 then
            diff = diff + 10000
            borrow = 1
        else
            borrow = 0
        end
        res[i] = diff
    end
    while #res > 1 and res[#res] == 0 do res[#res] = nil end
    return res
end

local function big_mul_int(a, factor)
    local res, carry = create and create(#a + 1) or {}, 0
    for i = 1, #a do
        local val = carry + a[i] * factor
        res[i] = val % 10000
        carry = val // 10000
    end
    while carry > 0 do
        res[#res + 1] = carry % 10000
        carry = carry // 10000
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
        local q = cur // divisor
        rem = cur % divisor
        tmp[len - i + 1] = q
    end
    local start = 1
    while start < len and tmp[start] == 0 do start = start + 1 end
    for i = len, start, -1 do res[len - i + 1] = tmp[i] end
    return res
end

local function calc_arctan(x, base, iters)
    local term = big_div_int(base, x)
    local sum, x_sq = term, x * x
    for k = 1, iters - 1 do
        term = big_div_int(term, x_sq)
        if big_is_zero(term) then break end
        local term_div = big_div_int(term, 2 * k + 1)
        if k % 2 == 1 then
            sum = big_sub(sum, term_div)
        else
            sum = big_add(sum, term_div)
        end
    end
    return sum
end

local function format_pi(a, digits)
    if #a == 0 then return "0.0000" end
    local str, printed = tostring(a[#a]) .. ".", 0
    for i = #a - 1, 1, -1 do
        if printed >= digits then break end
        local v = a[i]
        if v < 10 then str = str .. "000" .. v
        elseif v < 100 then str = str .. "00" .. v
        elseif v < 1000 then str = str .. "0" .. v
        else str = str .. v end
        printed = printed + 4
    end
    return str
end

local digits = 500
local blocks = digits // 4 + 3
local base = create and create(blocks + 1) or {}
for i = 1, blocks do base[i] = 0 end
base[blocks + 1] = 1
local a = calc_arctan(5, base, 360)
local b = calc_arctan(239, base, 360)
return format_pi(big_sub(big_mul_int(a, 16), big_mul_int(b, 4)), digits)
