#include "CifaBytecode.h"
#include "../unit_test/test_process.h"

extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <variant>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using Result = std::variant<std::int64_t, double, std::string>;

struct Workload {
    std::string name, cifa, lua;
    Result expected;
};

using Digits = std::vector<std::int64_t>;
static Digits multiply(const Digits& a) {
    Digits result;
    std::int64_t carry = 0;
    for (auto digit : a) {
        auto value = carry + digit * 239;
        result.push_back(value % 10000);
        carry = value / 10000;
    }
    while (carry) { result.push_back(carry % 10000); carry /= 10000; }
    return result;
}
static Digits divide(const Digits& a) {
    Digits result(a.size());
    std::int64_t remainder = 0;
    for (size_t i = a.size(); i-- > 0;) {
        auto value = remainder * 10000 + a[i];
        result[i] = value / 239;
        remainder = value % 239;
    }
    while (result.size() > 1 && result.back() == 0) result.pop_back();
    return result;
}
static std::string expected(int mode, int rounds) {
    if (mode >= 3) {
        const std::int64_t first = mode == 6 ? 19 : 9007199254740993LL;
        if (mode == 3 || mode == 7) return std::to_string(((first + 128) % 1000003) * rounds);
        auto output = std::to_string(((first % 1000003) + ((first + 127) % 1000003)) * rounds);
        for (int i = 0; i < 128; ++i) output += ":" + std::to_string(first + i);
        return output;
    }
    Digits a;
    for (int i = 0; i < 128; ++i) a.push_back((i * 73 + 19) % 10000);
    auto result = mode == 0 ? multiply(a) : mode == 1 ? divide(a) : divide(multiply(a));
    if (mode == 2 && result != a) throw std::runtime_error("Oracle roundtrip failed");
    auto output = std::to_string((result.front() + result.back()) * rounds);
    for (auto digit : result) output += ":" + std::to_string(digit);
    return output;
}
static std::string read(const std::string& path) {
    std::ifstream input(path);
    if (!input) throw std::runtime_error("Cannot read " + path + "; run from repository root");
    return {std::istreambuf_iterator<char>(input), {}};
}

std::vector<Workload> workloads(int rounds) {
    const std::string pi =
        "3.14159265358979323846264338327950288419716939937510"
        "58209749445923078164062862089986280348253421170679"
        "82148086513282306647093844609550582231725359408128"
        "48111745028410270193852110555964462294895493038196"
        "44288109756659334461284756482337867831652712019091"
        "45648566923460348610454326648213393607260249141273"
        "72458700660631558817488152092096282925409171536436"
        "78925903600113305305488204665213841469519415116094"
        "33057270365759591953092186117381932611793105118548"
        "07446237996274956735188575272489122793818301194912";
    std::vector<Workload> cases;
    for (bool dynamic : {false, true}) {
        auto script = read(dynamic ? "cifa/calc-pi-dynamic.c" : "cifa/calc-pi.c");
        // Exclude just the console output, keeping all arithmetic and formatting.
        for (auto pos = script.find("println("); pos != std::string::npos; pos = script.find("println("))
            script.erase(pos, script.find('\n', pos) - pos);
        cases.push_back({dynamic ? "pi_dynamic" : "pi", script, read("benchmarks/pi/comparison.lua"), pi});
    }
    cases.push_back({"calls",
        "add(a,b) { return a+b; } int total=0; for(int i=0;i<20000;i++) { total += add(i,1); } return total;",
        "local function add(a,b) return a+b end local total=0 for i=0,19999 do total=total+add(i,1) end return total",
        200010000LL});
    const std::string base(128, 'x');
    cases.push_back({"strings",
        "echo(value) { return value+\"::tail\"; } base=\"" + base +
        "\"; int total=0; for(int i=0;i<10000;i++) { total+=size(format(\"{0}:{1}\",echo(base),i)); } return total;",
        "local function echo(value) return value..'::tail' end local base='" + base +
        "' local fmt=string.format local total=0 for i=0,9999 do total=total+#fmt('%s:%d',echo(base),i) end return total",
        1388890LL});
    auto loop = [&](std::string name, std::string body, std::string lua_body, std::int64_t result) {
        cases.push_back({name, "int loop(){ int value=0; for(int i=0;i<1000000;i++) { " + body +
            " } return value; } return loop();", "local function loop() local value=0 for i=0,999999 do " + lua_body +
            " end return value end return loop()", result});
    };
    cases.push_back({"empty",
        "int loop(){ for(int i=0;i<1000000;i++){} return 1000000; } return loop();",
        "local function loop() for i=0,999999 do end return 1000000 end return loop()", 1000000LL});
    loop("increment", "value++;", "value=value+1", 1000000);
    loop("add", "value=value+1;", "value=value+1", 1000000);
    loop("addloop", "value=value+i;", "value=value+i", 499999500000LL);
    cases.push_back({"incrementf",
        "double loop(){ double value=0; for(double i=0;i<1000000;i++) { value++; } return value; } return loop();",
        "local function loop() local value=0.0 for i=0.0,999999.0 do value=value+1.0 end return value end return loop()",
        1000000.0});
    cases.push_back({"intcompare",
        "int loop(){ int left=1; int right=2; int total=0; for(int i=0;i<1000000;i++) { if(left<right) total++; } return total; } return loop();",
        "local function loop() local left,right,total=1,2,0 for i=0,999999 do if left<right then total=total+1 end end return total end return loop()",
        1000000LL});
    cases.push_back({"intcompare_dynamic",
        "int loop(left,right){ int total=0; for(int i=0;i<1000000;i++) { if(left<right) total++; } return total; } return loop(1,2);",
        "local function loop(left,right) local total=0 for i=0,999999 do if left<right then total=total+1 end end return total end return loop(1,2)",
        1000000LL});
    std::string values;
    for (int i = 1; i <= 64; ++i) values += (i == 1 ? "" : ",") + std::to_string(i);
    cases.push_back({"arrayloop",
        "int loop(){ vector<int> values={" + values +
        "}; vector<int> result={}; for(int i=0;i<64;i++){ result.push_back(values[i]+i); } return result[63]; } return loop();",
        "local function loop() local values={" + values +
        "} local result=table.create and table.create(64) or {} "
        "for i=1,64 do result[i]=values[i]+(i-1) end return result[64] end return loop()", 127LL});
    // Exercise calls which cannot be inlined and a loop whose branch and
    // accumulator depend on data from the previous iteration.
    cases.push_back({"recursion",
        "fib(n){ if(n<2) return n; return fib(n-1)+fib(n-2); } return fib(22);",
        "local function fib(n) if n<2 then return n end return fib(n-1)+fib(n-2) end return fib(22)", 17711LL});
    std::int64_t state = 23;
    for (int i = 0; i < 100000; ++i) {
        state = (state * 73 + i) % 1000003;
        if (state < 500000) state += 19;
    }
    cases.push_back({"branch",
        "int loop(){ int state=23; for(int i=0;i<100000;i++){ state=(state*73+i)%1000003;"
        " if(state<500000) state+=19; } return state; } return loop();",
        "local function loop() local state=23 for i=0,99999 do state=(state*73+i)%1000003 "
        "if state<500000 then state=state+19 end end return state end return loop()", state});
    // A dense inner product. Mutate one element on each pass so the answer
    // depends on all of the indexed reads and writes, even after warmup.
    std::int64_t dot = 0;
    for (int i = 0; i < 1024; ++i) {
        const auto x = (17 * i + 11) % 251, y = (13 * i + 23) % 257;
        dot += x * (200 * y + std::max(0, 200 - i));
    }
    cases.push_back({"dot",
        "int dot(){ vector<int> a={}; vector<int> b={}; a.reserve(1024); b.reserve(1024);"
        " for(int i=0;i<1024;i++){ a.push_back((17*i+11)%251); b.push_back((13*i+23)%257); }"
        " int s=0; for(int n=0;n<200;n++){ b[n]=b[n]+1; for(int i=0;i<1024;i++) s+=a[i]*b[i]; }"
        " return s; } return dot();",
        "local function dot() local create=table.create local a=create and create(1024) or {}"
        " local b=create and create(1024) or {} for i=0,1023 do a[i+1]=(17*i+11)%251 b[i+1]=(13*i+23)%257 end"
        " local s=0 for n=1,200 do b[n]=b[n]+1 for i=1,1024 do s=s+a[i]*b[i] end end"
        " return s end return dot()", dot});
    const char* names[] = {"multiply", "divide", "roundtrip", "scalar", "copy", "append-large", "append-small", "scalar-no-scope"};
    for (int mode = 0; mode < 8; ++mode) {
        const std::string entry = mode < 3 ? "benchmark" : mode == 3 ? "scalar_benchmark" : mode == 7
            ? "scalar_no_scope_benchmark" : mode == 4 ? "copy_benchmark" : "append_benchmark";
        const auto args = "(" + std::to_string(mode) + "," + std::to_string(rounds) + ")";
        cases.push_back({names[mode], read(mode < 3 ? "benchmarks/big_mult_div/workload.c" : "benchmarks/big_mult_div/storage.c")
            + "\nreturn " + entry + args + ";", read("benchmarks/big_mult_div/workload.lua") + "\nreturn benchmark" + args,
            expected(mode, rounds)});
    }
    return cases;
}

void verify(const Result& actual, const Result& reference, const char* engine) {
    if (actual == reference) return;
    if (auto* str = std::get_if<std::string>(&actual))
        throw std::runtime_error(std::format("{} result mismatch ({} bytes) {:.80}", engine, str->size(), *str));
    throw std::runtime_error(std::format("{} result mismatch (wrong value or type)", engine));
}

double median(std::vector<double>& values) {
    std::sort(values.begin(), values.end());
    return (values[(values.size() - 1) / 2] + values[values.size() / 2]) / 2;
}

bool measure(const Workload& w, int samples) {
    cifa::CifaBytecode vm;
    if (!vm.compile_script(w.cifa)) throw std::runtime_error(vm.get_errors_str() + vm.get_translation_error());
    std::unique_ptr<lua_State, decltype(&lua_close)> state(luaL_newstate(), &lua_close);
    auto* L = state.get();
    if (!L) throw std::bad_alloc();
    luaL_openlibs(L);
    if (luaL_loadbuffer(L, w.lua.data(), w.lua.size(), w.name.c_str()))
        throw std::runtime_error(lua_tostring(L, -1));
    const int chunk = luaL_ref(L, LUA_REGISTRYINDEX);
    auto cifa_time = [&]() {
        const auto start = Clock::now();
        auto v = vm.run();
        const auto elapsed = Clock::now() - start;
        if (vm.has_runtime_error()) throw std::runtime_error(vm.get_runtime_error());
        if (v.isType<std::int64_t>()) verify(v.toInt64(), w.expected, "Cifa");
        else if (v.isType<double>()) verify(v.toDouble(), w.expected, "Cifa");
        else if (v.isType<std::string>()) verify(v.toString(), w.expected, "Cifa");
        else throw std::runtime_error("Unexpected Cifa result type");
        return elapsed;
    };
    auto lua_time = [&]() {
        lua_rawgeti(L, LUA_REGISTRYINDEX, chunk);
        const auto start = Clock::now();
        const int status = lua_pcall(L, 0, 1, 0);
        const auto elapsed = Clock::now() - start;
        if (status) throw std::runtime_error(lua_tostring(L, -1));
        if (lua_isinteger(L, -1)) verify(std::int64_t(lua_tointeger(L, -1)), w.expected, "Lua");
        else if (lua_type(L, -1) == LUA_TNUMBER) verify(double(lua_tonumber(L, -1)), w.expected, "Lua");
        else if (lua_type(L, -1) == LUA_TSTRING) {
            size_t len;
            const char* str = lua_tolstring(L, -1, &len);
            verify(std::string(str, len), w.expected, "Lua");
        } else throw std::runtime_error("Unexpected Lua result type");
        lua_pop(L, 1);
        return elapsed;
    };
    // Use the same calibration rule on each engine. Very short calls can
    // take a single timer tick after loop reduction. Average many verified
    // calls per sample and keep validation outside each measured interval.
    auto calibrate = [](const auto& run) {
        run();
        const auto elapsed = run() + run();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / 2;
        return ns >= 50000 ? 1 : static_cast<int>(std::min<std::int64_t>(4096, 500000 / std::max<std::int64_t>(ns, 1)));
    };
    auto sample = [](const auto& run, int batch) {
        Clock::duration elapsed{};
        for (int i = 0; i < batch; ++i) elapsed += run();
        return std::chrono::duration<double, std::milli>(elapsed).count() / batch;
    };
    std::vector<double> cifa, lua;
    const int lua_batch = calibrate(lua_time);
    const int cifa_batch = calibrate(cifa_time);
    for (int i = 0; i < samples; ++i) {
        if (i % 2 == 0) cifa.push_back(sample(cifa_time, cifa_batch));
        lua.push_back(sample(lua_time, lua_batch));
        if (i % 2 != 0) cifa.push_back(sample(cifa_time, cifa_batch));
    }
    const double c = median(cifa), l = median(lua);
    if (c <= 0 || l <= 0) throw std::runtime_error("Timer resolution is insufficient for this workload");
    const bool pass = c <= 0.90 * l;
    std::cout << std::left << std::setw(20) << w.name << std::fixed << std::setprecision(6)
        << " cifa_ms=" << c << " lua_ms=" << l << " saved=" << std::setprecision(4)
        << 100 * (1 - c / l) << "% " << (pass ? "PASS" : "MISS")
        << " batch=" << cifa_batch << "/" << lua_batch << std::endl;
    return pass;
}
} // namespace

int main(int argc, char** argv) try {
    configure_test_process();
    const int samples = argc > 1 ? std::stoi(argv[1]) : 15;
    const std::string_view selected = argc > 2 ? argv[2] : "all";
    int rounds = 1000;
    bool require_target = false;
    for (int i = 3; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--require-target") require_target = true;
        else if (arg == "--rounds" && i + 1 < argc) rounds = std::stoi(argv[++i]);
        else throw std::runtime_error("Usage: cifa_benchmark [samples] [all|workload] [--rounds N] [--require-target]");
    }
    if (samples < 1 || rounds < 1) throw std::runtime_error("Samples and rounds must be positive");
    std::cout << LUA_RELEASE << " samples=" << samples << " rounds=" << rounds << " target=10%\n";
    int passed = 0, total = 0, errors = 0;
    for (const auto& w : workloads(rounds)) {
        if (selected != "all" && selected != w.name) continue;
        ++total;
        try { passed += measure(w, samples); }
        catch (const std::exception& e) { ++errors; std::cerr << w.name << " ERROR " << e.what() << '\n'; }
    }
    if (!total) throw std::runtime_error("Unknown workload");
    std::cout << "target_met=" << passed << "/" << total << " errors=" << errors << '\n';
    return errors || (require_target && passed != total) ? 1 : 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
