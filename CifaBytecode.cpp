#include "CifaBytecode.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <memory_resource>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace cifa {

// Seven-bit opcode, eight-bit destination A, and either k/B/C or
// a 17-bit Bx. Keep the two arithmetic ranges in the same order.
enum Op : unsigned {
    MOVE, LOADI, LOADK, LOADNIL, GETGLOBAL, SETGLOBAL,
    GETTABLE, GETI, GETFIELD, SETTABLE, SETI, SETFIELD, NEWTABLE,
    ADDI, ADDK, SUBK, MULK, MODK, DIVK, IDIVK,
    ADD, SUB, MUL, MOD, DIV, IDIV, BAND, BOR, BXOR, SHL, SHR,
    UNM, BNOT, NOT, LEN, CONCAT, JMP,
    EQ, LT, LE, EQI, LTI, LEI, TEST, CALL, RETURN0, RETURN1, FORLOOP, FORPREP,
    EXTRAARG, TOINT, TOFLOAT, GETINDEX, APPEND, RESERVE, POPBACK, LOADARRAY, CALLGLOBAL1,
    DIVREM, FLOORDIV, CALLSCRIPT, LTK, LEK, MULADD, GETVALUE, COPY
};
static_assert(IDIV - ADD == IDIVK - ADDK && COPY < 128);

constexpr unsigned POS_A = 7;
constexpr unsigned POS_k = 15;
constexpr unsigned POS_B = 16;
constexpr unsigned POS_C = 24;
constexpr unsigned POS_Bx = POS_k;
constexpr unsigned POS_Ax = POS_A;
constexpr int OFFSET_sJ = (1 << 24) - 1;

// FORPREP carries a hint in C. The body remains executable for inputs
// which don't meet the runtime guards (e.g. aliased or sparse arrays).
enum LoopKind : unsigned { Generic, Empty, Reduce, ConditionalReduce, CopyRange, AppendRange, ArraySum, InnerProduct };

static std::uint32_t abc(unsigned op, unsigned a, unsigned b, unsigned c, unsigned k = 0)
{
    return op | (a << POS_A) | (k << POS_k) | (b << POS_B) | (c << POS_C);
}
static std::uint32_t abx(unsigned op, unsigned a, unsigned bx)
{
    return op | (a << POS_A) | (bx << POS_Bx);
}
static std::uint32_t asj(unsigned op, int jump)
{
    return op | (static_cast<unsigned>(jump + OFFSET_sJ) << POS_Ax);
}
static std::uint32_t ax(unsigned op, unsigned value) { return op | (value << POS_Ax); }

static unsigned opcode(std::uint32_t i) { return i & 0x7f; }
static unsigned arg_a(std::uint32_t i) { return (i >> POS_A) & 0xff; }
static unsigned arg_b(std::uint32_t i) { return (i >> POS_B) & 0xff; }
static unsigned arg_c(std::uint32_t i) { return (i >> POS_C) & 0xff; }
static int arg_sb(std::uint32_t i) { return static_cast<int>(arg_b(i)) - 127; }
static unsigned arg_bx(std::uint32_t i) { return (i >> POS_Bx) & 0x1ffff; }
static unsigned arg_ax(std::uint32_t i) { return i >> POS_Ax; }
static bool arg_k(std::uint32_t i) { return ((i >> POS_k) & 1) != 0; }
static int arg_sj(std::uint32_t i) { return static_cast<int>(arg_ax(i)) - OFFSET_sJ; }
static int arg_sc(std::uint32_t i) { return static_cast<int>(arg_c(i)) - 127; }

static LoopKind classify_loop(const std::uint32_t* body, unsigned length, unsigned index, unsigned first_temp)
{
    const auto update = [](std::uint32_t ins) {
        return !arg_k(ins) && (opcode(ins) == ADDI || opcode(ins) == ADD || opcode(ins) == SUB) && arg_a(ins) == arg_b(ins);
    };
    if (length == 0) return Empty;
    if (length == 1 && update(body[0])) return Reduce;
    if (length == 3 && (opcode(body[0]) == LT || opcode(body[0]) == LE || opcode(body[0]) == EQ)
        && body[1] == asj(JMP, 1) && update(body[2])) return ConditionalReduce;
    if (length == 2 && opcode(body[0]) == GETINDEX && opcode(body[1]) == APPEND
        && arg_a(body[0]) >= first_temp && arg_a(body[0]) == arg_c(body[1])) return CopyRange;
    if (length == 2 && opcode(body[0]) == APPEND && opcode(body[1]) == ADDI && update(body[1])
        && arg_c(body[0]) == arg_a(body[1])) return AppendRange;
    // Intermediate reads and products must be dead outside the body.
    // A write to an existing local is observable even after the loop.
    const auto load = [&](std::uint32_t ins) {
        return opcode(ins) == GETINDEX && arg_c(ins) == index
            && arg_b(ins) < first_temp && arg_a(ins) >= first_temp;
    };
    const auto accumulate = [&](std::uint32_t ins, unsigned term) {
        return update(ins) && opcode(ins) != ADDI && arg_a(ins) < first_temp && arg_c(ins) == term;
    };
    if (length == 2 && load(body[0]) && accumulate(body[1], arg_a(body[0]))) return ArraySum;
    if (length == 4 && load(body[0]) && load(body[1]) && opcode(body[2]) == MUL
        && arg_b(body[2]) == arg_a(body[0]) && arg_c(body[2]) == arg_a(body[1])
        && arg_a(body[2]) >= first_temp && accumulate(body[3], arg_a(body[2]))) return InnerProduct;
    return Generic;
}

static std::int64_t truncate_integer(double n)
{
    return n >= -0x1p63 && n < 0x1p63 ? static_cast<std::int64_t>(n) : std::numeric_limits<std::int64_t>::min();
}

// Constant strings are interned in the program arena. Computed strings
// have the same representation and live for a single execution.
struct VmString {
    std::size_t length;
};

static char* string_data(VmString* value) { return reinterpret_cast<char*>(value + 1); }
static const char* string_data(const VmString* value) { return reinterpret_cast<const char*>(value + 1); }
static std::string_view string_view(const VmString* value) { return {string_data(value), value->length}; }
static std::string string_copy(const VmString* value) { return std::string(string_view(value)); }
static VmString* init_string(void* memory, std::string_view text)
{
    auto* value = new (memory) VmString{text.size()};
    if (!text.empty()) std::memcpy(string_data(value), text.data(), text.size());
    string_data(value)[text.size()] = '\0';
    return value;
}
struct Constant {
    enum Kind { Integer, Number, String, Boolean } kind;
    std::int64_t integer = 0;
    double number = 0;
    bool boolean = false;
    std::string string;
};

static std::string script_function_key(const std::string& name, std::size_t arity)
{
    return name + '\x1f' + std::to_string(arity);
}

struct Proto {
    std::string debug_name;
    unsigned maxstack = 2;
    std::vector<std::string> parameter_types;
    std::string return_type;
    std::vector<std::uint32_t> code;
    std::vector<std::pair<std::size_t, std::string>> call_frames;
    std::vector<std::pair<std::size_t, std::string>> call_errors;
    std::vector<std::pair<std::size_t, std::string>> value_errors;
    std::vector<std::size_t> create_table_reads;
    std::vector<Constant> constants;
    std::vector<Proto> children;
};

class CifaBytecode::FunctionCompiler {
public:
    FunctionCompiler(const CifaBytecode& owner, Proto& proto,
        const std::unordered_map<std::string, FunctionOverloads>& functions,
        const std::unordered_map<std::string, unsigned>& script_ids, bool root = false)
        : owner_(owner), proto_(proto), functions_(functions), root_(root), script_ids_(script_ids) {}
    bool compile_body(const CalUnit& body, const std::vector<Function2::Argument>& args, std::string& error)
    {
        for (const auto& arg : args) declare_local(arg.name, arg.type_name);
        if (!emit_block(body, error)) return false;
        for (const auto& [name, jump] : goto_jumps_) {
            const auto label = labels_.find(name);
            if (label == labels_.end()) {
                error = "undefined goto label: " + name;
                return false;
            }
            patch_jump(jump, label->second);
        }
        proto_.code.push_back(abc(RETURN0, 0, 0, 0));
        proto_.maxstack = std::max(proto_.maxstack, next_register_ + 1);
        if (proto_.maxstack > 255)
        {
            error = "bytecode register limit exceeded: " + std::to_string(proto_.maxstack);
            return false;
        }
        if (proto_.constants.size() + array_constants_.size() > (1u << 17)) {
            error = "bytecode constant limit exceeded";
            return false;
        }
        // Store array templates last, keeping the short constant indices
        // available for arithmetic, field names and single-argument calls.
        if (!array_constants_.empty()) {
            const auto start = static_cast<unsigned>(proto_.constants.size());
            for (auto& ins : proto_.code)
                if (opcode(ins) == LOADARRAY) ins = abx(LOADARRAY, arg_a(ins), start + arg_bx(ins));
            proto_.constants.insert(proto_.constants.end(), std::make_move_iterator(array_constants_.begin()),
                std::make_move_iterator(array_constants_.end()));
        }
        return true;
    }

private:
    const CifaBytecode& owner_;
    Proto& proto_;
    std::vector<Constant> array_constants_;
    const std::unordered_map<std::string, FunctionOverloads>& functions_;
    bool root_ = false;
    const std::unordered_map<std::string, unsigned>& script_ids_;
    enum class NumericKind { Unknown, Integer, Float };
    struct Local {
        unsigned reg;
        std::string type;
        std::string element;
        bool check_initialized = false;
    };
    struct Scope {
        std::unordered_map<std::string, Local> names;
        unsigned register_end = 0;
    };
    std::vector<Scope> scopes_{1};
    std::vector<std::vector<unsigned>> loop_breaks_;
    std::vector<std::vector<unsigned>> loop_continues_;
    std::unordered_map<std::string, unsigned> labels_;
    std::vector<std::pair<std::string, unsigned>> goto_jumps_;
    std::unordered_set<std::string> root_globals_;
    unsigned next_register_ = 0;
    unsigned block_depth_ = 0;

    const Local* binding(const std::string& name) const
    {
        for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope)
            if (auto it = scope->names.find(name); it != scope->names.end()) return &it->second;
        return nullptr;
    }

    std::optional<unsigned> find_local(const std::string& name) const
    {
        if (const auto* entry = binding(name)) return entry->reg;
        return std::nullopt;
    }

    static std::string element_type(const std::string& type)
    {
        constexpr std::string_view prefix = "vector<";
        if (type.starts_with(prefix) && type.ends_with('>'))
            return type.substr(prefix.size(), type.size() - prefix.size() - 1);
        return {};
    }

    void bind_local(const std::string& name, unsigned reg, const std::string& type, bool check = false)
    {
        auto& scope = scopes_.back();
        scope.register_end = std::max(scope.register_end, reg + 1);
        scope.names.insert_or_assign(name, Local{reg, type, element_type(type), check});
    }

    unsigned declare_local(const std::string& name, const std::string& type = {}, bool check = false)
    {
        if (const auto it = scopes_.back().names.find(name); it != scopes_.back().names.end()) return it->second.reg;
        const unsigned reg = next_register_++;
        bind_local(name, reg, type, check);
        return reg;
    }

    unsigned local(const std::string& name)
    {
        if (const auto existing = find_local(name)) return *existing;
        return declare_local(name);
    }

    std::string declared_type(const std::string& name) const
    {
        const auto* entry = binding(name);
        return entry ? entry->type : std::string{};
    }

    bool is_string_local(const std::string& name) const { return declared_type(name) == "string"; }

    std::string array_element_type(const std::string& name) const
    {
        const auto* entry = binding(name);
        return entry ? entry->element : std::string{};
    }

    std::string struct_field_type(const std::string& object, const std::string& field) const
    {
        if (const auto* fields = struct_definition(declared_type(object)))
            for (const auto& member : *fields)
                if (member.name == field) return member.type_name;
        return {};
    }

    const std::vector<StructField>* struct_definition(const std::string& name) const
    {
        const auto& structs = owner_.compilation_struct_defs;
        const auto found = structs.find(name);
        return found == structs.end() ? nullptr : &found->second;
    }

    void emit_uninitialized_check(const CalUnit& node, unsigned value)
    {
        const auto* entry = binding(node.str);
        if (!entry || !entry->check_initialized) return;
        const unsigned checked = next_register_++;
        proto_.code.push_back(abc(NOT, checked, value, 0));
        proto_.value_errors.emplace_back(proto_.code.size() - 1,
            "variable '" + node.str + "' has not been initialized\n" + owner_.compiled_source_frame(node));
    }

    static NumericKind type_kind(const std::string& type_name)
    {
        if (type_name == "int") return NumericKind::Integer;
        if (type_name == "double" || type_name == "float") return NumericKind::Float;
        return NumericKind::Unknown;
    }

    NumericKind expression_kind(const CalUnit& node) const
    {
        if (node.type == CalUnitType::Constant) {
            Constant value{};
            if (!number(node.str, value)) return NumericKind::Unknown;
            return value.kind == Constant::Integer ? NumericKind::Integer : NumericKind::Float;
        }
        if (node.type == CalUnitType::Parameter) {
            if (node.v.empty()) return type_kind(declared_type(node.str));
            if (node.v.size() == 1 && node.v[0].str == "[]") return type_kind(array_element_type(node.str));
            return NumericKind::Unknown;
        }
        if (node.type == CalUnitType::Cast && node.v.size() == 1)
            return type_kind(node.type_name);
        if (node.type == CalUnitType::Operator && node.str == "()" && node.v.size() == 1)
            return expression_kind(node.v[0]);
        if (node.type == CalUnitType::Operator && node.v.size() == 1) {
            if (node.str == "~") return NumericKind::Integer;
            if (node.str == "+" || node.str == "-") return expression_kind(node.v[0]);
        }
        if (node.type == CalUnitType::Operator && node.v.size() == 2) {
            const NumericKind left = expression_kind(node.v[0]);
            const NumericKind right = expression_kind(node.v[1]);
            if (left == NumericKind::Float || right == NumericKind::Float) return NumericKind::Float;
            if (left == NumericKind::Integer && right == NumericKind::Integer
                && (node.str == "+" || node.str == "-" || node.str == "*" || node.str == "%" || node.str == "/" || node.str == "//"
                    || node.str == "&" || node.str == "|" || node.str == "^" || node.str == "<<" || node.str == ">>"))
                return NumericKind::Integer;
        }
        if (node.type == CalUnitType::Function && node.str == "size") return NumericKind::Integer;
        return NumericKind::Unknown;
    }

    unsigned constant(const Constant& value)
    {
        for (unsigned i = 0; i < proto_.constants.size(); ++i) {
            const auto& old = proto_.constants[i];
            if (old.kind != value.kind) continue;
            if (value.kind == Constant::Integer && old.integer == value.integer) return i;
            if (value.kind == Constant::Number && old.number == value.number) return i;
            if (value.kind == Constant::String && old.string == value.string) return i;
            if (value.kind == Constant::Boolean && old.boolean == value.boolean) return i;
        }
        proto_.constants.push_back(value);
        return static_cast<unsigned>(proto_.constants.size() - 1);
    }

    static bool number(const std::string& text, Constant& result)
    {
        Object value;
        if (!Cifa::parse_number_literal(text, value)) return false;
        if (value.isInteger()) {
            result.kind = Constant::Integer;
            result.integer = value.toInt64();
        } else {
            result.kind = Constant::Number;
            result.number = value.toDouble();
        }
        return true;
    }

    unsigned emit_constant(const Constant& value)
    {
        const unsigned reg = next_register_++;
        if (value.kind == Constant::Integer && value.integer > -(1 << 16) && value.integer <= (1 << 16))
            proto_.code.push_back(abx(LOADI, reg, static_cast<unsigned>(value.integer + 65535)));
        else proto_.code.push_back(abx(LOADK, reg, constant(value)));
        return reg;
    }

    unsigned emit_global_get(const std::string& name)
    {
        const unsigned result = next_register_++;
        const unsigned key = constant(Constant{Constant::String, 0, 0, false, name});
        proto_.code.push_back(abx(GETGLOBAL, result, key));
        return result;
    }

    void emit_global_set(const std::string& name, unsigned value)
    {
        const unsigned key = constant(Constant{Constant::String, 0, 0, false, name});
        proto_.code.push_back(abx(SETGLOBAL, value, key));
    }

    void emit_field(unsigned op, unsigned table, unsigned key, unsigned value)
    {
        if (key < 256) {
            proto_.code.push_back(op == GETFIELD ? abc(GETFIELD, value, table, key) : abc(SETFIELD, table, key, value));
        } else {
            const auto reg = next_register_++;
            proto_.code.push_back(abx(LOADK, reg, key));
            proto_.code.push_back(op == GETFIELD ? abc(GETTABLE, value, table, reg) : abc(SETTABLE, table, reg, value));
        }
    }

    unsigned emit_name(const std::string& name, std::string& error)
    {
        if (const auto slot = find_local(name)) return *slot;
        return emit_global_get(name);
    }

    unsigned emit_index(const CalUnit& node, std::string& error)
    {
        if (node.v.empty() || node.v[0].str != "[]") {
            error = "unsupported index shape";
            return 0;
        }
        auto emit_step = [&](unsigned table, const CalUnit& subscript) -> unsigned {
            if (subscript.type == CalUnitType::Constant) {
                Constant constant_index{};
                if (number(subscript.str, constant_index) && constant_index.kind == Constant::Integer
                    && constant_index.integer >= 0 && constant_index.integer < 256) {
                    const unsigned result = next_register_++;
                    proto_.code.push_back(abc(GETI, result, table, static_cast<unsigned>(constant_index.integer)));
                    return result;
                }
            }
            const unsigned source_index = emit_expression(subscript, error);
            if (subscript.type == CalUnitType::String
                || subscript.type == CalUnitType::Parameter && is_string_local(subscript.str)) {
                const unsigned result = next_register_++;
                proto_.code.push_back(abc(GETTABLE, result, table, source_index));
                return result;
            }
            const unsigned result = next_register_++;
            proto_.code.push_back(abc(GETINDEX, result, table, source_index));
            return result;
        };
        unsigned result = emit_name(node.str, error);
        for (const CalUnit& accessor : node.v) {
            if (accessor.str != "[]" || accessor.v.size() != 1) {
                error = "unsupported index shape";
                return 0;
            }
            result = emit_step(result, accessor.v[0]);
        }
        return result;
    }

    unsigned emit_condition(const CalUnit& node, std::string& error)
    {
        if (node.type == CalUnitType::Operator && node.str == "&&" && node.v.size() == 2) {
            const auto first = emit_condition(node.v[0], error);
            const auto second = emit_condition(node.v[1], error);
            const auto success_exit = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            const auto false_exit = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            patch_jump(first, false_exit);
            patch_jump(second, false_exit);
            patch_jump(success_exit, static_cast<unsigned>(proto_.code.size()));
            return false_exit;
        }
        if (node.type == CalUnitType::Operator && node.str == "||" && node.v.size() == 2) {
            const auto first = emit_condition(node.v[0], error);
            const auto success_exit = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            const auto second_start = static_cast<unsigned>(proto_.code.size());
            patch_jump(first, second_start);
            const auto second = emit_condition(node.v[1], error);
            patch_jump(success_exit, static_cast<unsigned>(proto_.code.size()));
            return second;
        }
        if (node.type == CalUnitType::Operator && node.v.size() == 2 && node.str != "." && node.str != "::") {
            auto left = emit_expression(node.v[0], error);
            unsigned op = 0;
            bool invert = false;
            if (node.str == "==") op = EQ;
            else if (node.str == "!=") { op = EQ; invert = true; }
            else if (node.str == "<") op = LT;
            else if (node.str == "<=") op = LE;
            else if (node.str == ">" || node.str == ">=") {
                op = node.str == ">" ? LT : LE;
            }
            else { error = "unsupported condition: " + node.str; return 0; }
            Constant right_constant{};
            const bool literal = node.str != ">" && node.str != ">=" && node.v[1].type == CalUnitType::Constant
                && number(node.v[1].str, right_constant);
            if (literal && right_constant.kind == Constant::Integer && right_constant.integer >= -127 && right_constant.integer <= 128) {
                const unsigned immediate_op = op == EQ ? EQI : op == LT ? LTI : LEI;
                proto_.code.push_back(abc(immediate_op, left, static_cast<unsigned>(right_constant.integer + 127), 0, invert));
            } else if (literal && op != EQ && constant(right_constant) < 256) {
                proto_.code.push_back(abc(op == LT ? LTK : LEK, left, constant(right_constant), 0, invert));
            } else {
                if (can_update_local(node.v[1])) {
                    const auto snapshot = next_register_++;
                    proto_.code.push_back(abc(MOVE, snapshot, left, 0));
                    left = snapshot;
                }
                auto right = emit_expression(node.v[1], error);
                if (node.str == ">" || node.str == ">=") std::swap(left, right);
                proto_.code.push_back(abc(op, left, right, 0, invert));
            }
            const auto jump = proto_.code.size();
            proto_.code.push_back(asj(JMP, 0));
            return static_cast<unsigned>(jump);
        }
        const auto value = emit_expression(node, error);
        proto_.code.push_back(abc(TEST, value, 0, 0, 1));
        const auto jump = proto_.code.size();
        proto_.code.push_back(asj(JMP, 0));
        return static_cast<unsigned>(jump);
    }

    void patch_jump(unsigned jump, unsigned target)
    {
        proto_.code[jump] = asj(JMP, static_cast<int>(target) - static_cast<int>(jump) - 1);
    }

    static bool can_update_local(const CalUnit& node)
    {
        if (node.type == CalUnitType::Operator && (node.str == "++" || node.str == "--"
            || node.str == "()++" || node.str == "()--" || node.str == "=")) return true;
        return std::any_of(node.v.begin(), node.v.end(), can_update_local);
    }

    // Substitute a pure leaf expression only when all arguments are used once
    // in their original order. Typed boundaries, side effects and other calls
    // keep their normal frame and its diagnostics.
    std::optional<CalUnit> inline_expression(const Function2& function, const std::vector<const CalUnit*>& args) const
    {
        if (!function.return_type.empty()) return {};
        const CalUnit* result = nullptr;
        for (const auto& item : function.body.v) {
            if (item.type == CalUnitType::None || item.type == CalUnitType::Split) continue;
            if (result || item.type != CalUnitType::Key || item.str != "return" || item.v.size() != 1) return {};
            result = &item.v[0];
        }
        if (!result || result->type != CalUnitType::Operator) return {};
        std::size_t next = 0;
        const auto substitute = [&](CalUnit& expr, const auto& self) -> bool {
            if (expr.type == CalUnitType::Constant || expr.type == CalUnitType::String) return true;
            if (expr.type == CalUnitType::Parameter && expr.v.empty() && next < args.size()) {
                const auto& param = function.arguments[next];
                if (expr.str != param.name || !param.type_name.empty()) return false;
                const auto& arg = *args[next++];
                if (!arg.v.empty() || (arg.type != CalUnitType::Parameter
                    && arg.type != CalUnitType::Constant && arg.type != CalUnitType::String)) return false;
                expr = arg;
                return true;
            }
            return expr.type == CalUnitType::Operator && expr.v.size() == 2
                && (expr.str == "+" || expr.str == "-" || expr.str == "*")
                && self(expr.v[0], self) && self(expr.v[1], self);
        };
        CalUnit expr = *result;
        if (substitute(expr, substitute) && next == args.size()) return expr;
        return {};
    }

    // A final single-destination instruction can write a local directly.
    // Never redirect a call window or a value with multiple control-flow definitions.
    void assign_register(unsigned target, unsigned source, unsigned first_temp, bool by_value = false)
    {
        if (target == source) return;
        if (by_value) {
            proto_.code.push_back(abc(COPY, target, source, 0));
            return;
        }
        if (source >= first_temp && !proto_.code.empty()) {
            auto& last = proto_.code.back();
            if (((last >> POS_A) & 255) == source) {
                switch (last & 127) {
                case GETI: case GETINDEX: case GETVALUE: case COPY: case LEN: case TOINT: case TOFLOAT:
                case ADDI: case ADDK: case SUBK: case MULK: case MODK: case DIVK: case IDIVK:
                case ADD: case SUB: case MUL: case MOD: case DIV: case IDIV:
                    last = (last & ~(255u << POS_A)) | (target << POS_A);
                    return;
                }
            }
        }
        proto_.code.push_back(abc(MOVE, target, source, 0));
    }

    // A freshly constructed container or a function result can be moved.
    // A value read from an existing variable, field, or element may still
    // be live in the caller and needs a copy when it escapes.
    bool borrowed(const CalUnit& node) const
    {
        if (node.type == CalUnitType::Parameter) return expression_kind(node) == NumericKind::Unknown;
        if (node.type != CalUnitType::Operator || node.v.empty()) return false;
        if (node.str == "." || node.str == "::") return node.v.back().type == CalUnitType::Parameter;
        if (node.str == "()" || node.str == ",") return borrowed(node.v.back());
        return node.str == "?";
    }

    unsigned emit_owned_value(const CalUnit& node, std::string& error, const std::string& type = {})
    {
        if (node.type == CalUnitType::Union && node.str == "{}")
            return emit_array(node, error, element_type(type));
        const auto source = emit_expression(node, error);
        if (!borrowed(node)) return source;
        if (node.type == CalUnitType::Parameter && !node.v.empty() && !proto_.code.empty()
            && opcode(proto_.code.back()) == GETINDEX && arg_a(proto_.code.back()) == source) {
            // A scalar element needs no separate COPY instruction.
            proto_.code.back() = (proto_.code.back() & ~127u) | GETVALUE;
            return source;
        }
        const auto result = next_register_++;
        proto_.code.push_back(abc(COPY, result, source, 0));
        return result;
    }

    unsigned convert_register(unsigned source, unsigned first_temp, const CalUnit& expr, const std::string& type)
    {
        const auto target = type_kind(type);
        if (type == "bool") {
            const auto result = next_register_++;
            proto_.code.push_back(abc(NOT, result, source, 0));
            proto_.code.push_back(abc(NOT, result, result, 0));
            return result;
        }
        if (target == NumericKind::Unknown || target == expression_kind(expr)) return source;
        if (target == NumericKind::Integer && source >= first_temp && !proto_.code.empty()) {
            // Arithmetic producing an integer already satisfies the target
            // type. Only the dynamic fallback needs the conversion.
            auto& last = proto_.code.back();
            const auto op = opcode(last);
            if (arg_a(last) == source && (op == ADD || op == SUB || op == MUL || op == MOD
                || op == ADDK || op == SUBK || op == MULK || op == MODK)) {
                last |= 1u << POS_k;
                return source;
            }
        }
        const auto result = next_register_++;
        proto_.code.push_back(abc(target == NumericKind::Integer ? TOINT : TOFLOAT, result, source, 0));
        return result;
    }

    unsigned emit_array(const CalUnit& node, std::string& error, const std::string& element)
    {
        std::vector<const CalUnit*> elements;
        const auto collect = [&](const CalUnit& item, const auto& self) -> void {
            if (item.type == CalUnitType::Operator && item.str == "," && item.v.size() == 2) {
                self(item.v[0], self);
                self(item.v[1], self);
            } else if (item.type != CalUnitType::None && item.type != CalUnitType::Split && item.str != ";") {
                elements.push_back(&item);
            }
        };
        for (const CalUnit& item : node.v) collect(item, collect);
        const unsigned table = next_register_++;
        // Contiguous literal constants can initialize a fresh, mutable
        // array in one copy. No table object is shared between executions.
        if (!elements.empty()) {
            const auto first = array_constants_.size();
            for (const auto* item : elements) {
                Constant value{};
                if (item->type != CalUnitType::Constant || !number(item->str, value)) break;
                if (element == "int" && value.kind == Constant::Number) {
                    value.integer = truncate_integer(value.number);
                    value.kind = Constant::Integer;
                } else if (type_kind(element) == NumericKind::Float && value.kind == Constant::Integer) {
                    value.number = static_cast<double>(value.integer);
                    value.kind = Constant::Number;
                } else if (element == "bool") {
                    value.boolean = value.kind == Constant::Integer ? value.integer != 0 : value.number != 0;
                    value.kind = Constant::Boolean;
                }
                array_constants_.push_back(std::move(value));
            }
            if (array_constants_.size() == first + elements.size()) {
                proto_.code.push_back(abx(LOADARRAY, table, static_cast<unsigned>(first)));
                proto_.code.push_back(ax(EXTRAARG, static_cast<unsigned>(elements.size())));
                return table;
            }
            array_constants_.resize(first);
        }
        proto_.code.push_back(abx(NEWTABLE, table, static_cast<unsigned>(elements.size())));
        for (std::size_t index = 0; index < elements.size(); ++index) {
            const auto start = next_register_;
            auto value = emit_owned_value(*elements[index], error, element);
            value = convert_register(value, start, *elements[index], element);
            if (index < 256) proto_.code.push_back(abc(SETI, table, static_cast<unsigned>(index), value));
            else proto_.code.push_back(abc(APPEND, next_register_++, table, value));
            proto_.maxstack = std::max(proto_.maxstack, next_register_ + 1);
            next_register_ = start;
        }
        return table;
    }

    unsigned emit_expression(const CalUnit& node, std::string& error, bool prefer_general_arithmetic = false,
        bool allow_uninitialized = false)
    {
        if (node.type == CalUnitType::Union && node.str == "{}") return emit_array(node, error, {});
        if (node.type == CalUnitType::Constant) {
            Constant value{};
            if (!number(node.str, value)) { error = "unsupported numeric literal: " + node.str; return 0; }
            return emit_constant(value);
        }
        if (node.type == CalUnitType::String) {
            Constant value{}; value.kind = Constant::String; value.string = node.str;
            return emit_constant(value);
        }
        if (node.type == CalUnitType::Key && (node.str == "true" || node.str == "false")) {
            Constant value{}; value.kind = Constant::Boolean; value.boolean = node.str == "true";
            return emit_constant(value);
        }
        if (node.type == CalUnitType::Cast && node.v.size() == 1) {
            unsigned source = emit_expression(node.v[0], error, true);
            if (type_kind(node.type_name) != NumericKind::Unknown) {
                const unsigned result = next_register_++;
                proto_.code.push_back(abc(node.type_name == "int" ? TOINT : TOFLOAT, result, source, 0));
                return result;
            }
            if (node.type_name == "bool") {
                const unsigned negated = next_register_++;
                const unsigned result = next_register_++;
                proto_.code.push_back(abc(NOT, negated, source, 0));
                proto_.code.push_back(abc(NOT, result, negated, 0));
                return result;
            }
            return source;
        }
        if (node.type == CalUnitType::Parameter) {
            if (!node.v.empty() && node.v[0].str == "[]") {
                return emit_index(node, error);
            }
            const unsigned value = emit_name(node.str, error);
            if (!allow_uninitialized) emit_uninitialized_check(node, value);
            return value;
        }
        if (node.type == CalUnitType::Operator && node.str == "()" && node.v.size() == 1)
            return emit_expression(node.v[0], error);
        if (node.type == CalUnitType::Operator && node.str == "::" && node.v.size() == 2
            && node.v[1].type == CalUnitType::Parameter) {
            const unsigned table = emit_expression(node.v[0], error);
            const unsigned result = next_register_++;
            const unsigned key = constant(Constant{Constant::String, 0, 0, false, node.v[1].str});
            emit_field(GETFIELD, table, key, result);
            return result;
        }
        if (node.type == CalUnitType::Operator && node.str == "." && node.v.size() == 2
            && node.v[1].type == CalUnitType::Parameter) {
            const unsigned table = emit_expression(node.v[0], error);
            const unsigned result = next_register_++;
            const unsigned key = constant(Constant{Constant::String, 0, 0, false, node.v[1].str});
            emit_field(GETFIELD, table, key, result);
            return result;
        }
        if (node.type == CalUnitType::Operator && node.str == "," && node.v.size() == 2) {
            emit_expression(node.v[0], error);
            return emit_expression(node.v[1], error);
        }
        if (node.type == CalUnitType::Operator && node.str == "?" && node.v.size() == 2
            && node.v[1].v.size() == 2) {
            const unsigned result = next_register_++;
            const unsigned false_jump = emit_condition(node.v[0], error);
            const unsigned true_value = emit_expression(node.v[1].v[0], error);
            if (true_value != result) proto_.code.push_back(abc(MOVE, result, true_value, 0));
            const unsigned end_jump = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            patch_jump(false_jump, static_cast<unsigned>(proto_.code.size()));
            const unsigned false_value = emit_expression(node.v[1].v[1], error);
            if (false_value != result) proto_.code.push_back(abc(MOVE, result, false_value, 0));
            patch_jump(end_jump, static_cast<unsigned>(proto_.code.size()));
            return result;
        }
        if (node.type == CalUnitType::Operator && node.str == "&&" && node.v.size() == 2) {
            const unsigned result = next_register_++;
            const unsigned false_jump = emit_condition(node, error);
            proto_.code.push_back(abx(LOADI, result, (1 << 16)));
            const unsigned end_jump = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            patch_jump(false_jump, static_cast<unsigned>(proto_.code.size()));
            proto_.code.push_back(abx(LOADI, result, (1 << 16) - 1));
            patch_jump(end_jump, static_cast<unsigned>(proto_.code.size()));
            return result;
        }
        if (node.type == CalUnitType::Operator && node.str == "||" && node.v.size() == 2) {
            const unsigned result = next_register_++;
            const unsigned left = emit_expression(node.v[0], error);
            proto_.code.push_back(abc(TEST, left, 0, 0, 1));
            const unsigned rhs_jump = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            proto_.code.push_back(abx(LOADI, result, (1 << 16)));
            const unsigned left_end_jump = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            patch_jump(rhs_jump, static_cast<unsigned>(proto_.code.size()));
            const unsigned right = emit_expression(node.v[1], error);
            proto_.code.push_back(abc(TEST, right, 0, 0, 1));
            const unsigned false_jump = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            proto_.code.push_back(abx(LOADI, result, (1 << 16)));
            const unsigned right_end_jump = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            patch_jump(false_jump, static_cast<unsigned>(proto_.code.size()));
            proto_.code.push_back(abx(LOADI, result, (1 << 16) - 1));
            const unsigned end = static_cast<unsigned>(proto_.code.size());
            patch_jump(left_end_jump, end);
            patch_jump(right_end_jump, end);
            return result;
        }
        if (node.type == CalUnitType::Operator && node.v.size() == 1
            && (node.str == "+" || node.str == "-" || node.str == "~" || node.str == "!")) {
            const unsigned value = emit_expression(node.v[0], error);
            if (node.str == "+") return value;
            const unsigned result = next_register_++;
            const unsigned operation = node.str == "-" ? UNM : node.str == "~" ? BNOT : NOT;
            proto_.code.push_back(abc(operation, result, value, 0));
            return result;
        }
        if (node.type == CalUnitType::Operator && node.v.size() == 2
            && (node.str == "==" || node.str == "!=" || node.str == "<" || node.str == "<="
                || node.str == ">" || node.str == ">=")) {
            const unsigned result = next_register_++;
            const unsigned false_jump = emit_condition(node, error);
            proto_.code.push_back(abx(LOADI, result, 1u << 16));
            const unsigned end_jump = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            patch_jump(false_jump, static_cast<unsigned>(proto_.code.size()));
            proto_.code.push_back(abx(LOADI, result, (1u << 16) - 1));
            patch_jump(end_jump, static_cast<unsigned>(proto_.code.size()));
            return result;
        }
        if (node.type == CalUnitType::Operator && (node.str == "++" || node.str == "--" || node.str == "()++" || node.str == "()--") && node.v.size() == 1
            && node.v[0].type == CalUnitType::Parameter) {
            const auto target = emit_name(node.v[0].str, error);
            const bool postfix = node.str == "()++" || node.str == "()--";
            const unsigned result = postfix ? next_register_++ : target;
            if (postfix) proto_.code.push_back(abc(MOVE, result, target, 0));
            const auto encoded_delta = (node.str == "++" || node.str == "()++") ? 128u : 126u;
            proto_.code.push_back(abc(ADDI, target, target, encoded_delta));
            if (root_ && !find_local(node.v[0].str)) emit_global_set(node.v[0].str, target);
            return result;
        }
        if (node.type == CalUnitType::Operator && node.v.size() == 2 && node.str != "." && node.str != "::") {
            static const std::unordered_map<std::string, unsigned> operations = {
                {"+", ADD}, {"-", SUB}, {"*", MUL}, {"%", MOD}, {"//", IDIV},
                {"&", BAND}, {"|", BOR}, {"^", BXOR}, {"<<", SHL}, {">>", SHR}
            };
            unsigned operation = 0;
            if (node.str == "/") {
                operation = expression_kind(node.v[0]) == NumericKind::Integer
                    && expression_kind(node.v[1]) == NumericKind::Integer ? IDIV : DIV;
            } else if (const auto it = operations.find(node.str); it != operations.end()) {
                operation = it->second;
            } else {
                error = "unsupported operator: " + node.str;
                if (node.str == "." && node.v.size() == 2) {
                    error += " left=" + std::to_string(static_cast<int>(node.v[0].type))
                        + ":" + node.v[0].str + " right=" + std::to_string(static_cast<int>(node.v[1].type))
                        + ":" + node.v[1].str;
                }
                return 0;
            }
            auto left = emit_expression(node.v[0], error);
            // Preserve the value before evaluating a right operand such as x++.
            if (can_update_local(node.v[1])) {
                const auto snapshot = next_register_++;
                proto_.code.push_back(abc(MOVE, snapshot, left, 0));
                left = snapshot;
            }
            const auto contains_string = [&](const CalUnit& item, const auto& self) -> bool {
                if (item.type == CalUnitType::Parameter) return item.v.empty() && is_string_local(item.str);
                if (item.type == CalUnitType::String) return true;
                if (item.type == CalUnitType::Function) return item.str == "to_string";
                if (item.type == CalUnitType::Operator && item.str == "." && item.v.size() == 2
                    && item.v[1].type == CalUnitType::Function) return self(item.v[0], self);
                for (const auto& child : item.v) if (self(child, self)) return true;
                return false;
            };
            if (node.str == "+" && (contains_string(node.v[0], contains_string) || contains_string(node.v[1], contains_string))) {
                const auto right = emit_expression(node.v[1], error);
                const auto first = next_register_++;
                const auto second = next_register_++;
                proto_.code.push_back(abc(MOVE, first, left, 0));
                proto_.code.push_back(abc(MOVE, second, right, 0));
                proto_.code.push_back(abc(CONCAT, first, 2, 0));
                return first;
            }
            Constant right_constant{};
            const bool right_is_constant = node.v[1].type == CalUnitType::Constant
                && number(node.v[1].str, right_constant);
            const bool has_right_constant = !prefer_general_arithmetic && right_is_constant
                && constant(right_constant) < 256
                && (operation == ADD || operation == SUB || operation == MUL || operation == MOD
                    || operation == DIV || operation == IDIV);
            const unsigned right = has_right_constant ? 0 : emit_expression(node.v[1], error);
            const auto result = next_register_++;
            if (has_right_constant && (operation == ADD || operation == SUB) && right_constant.kind == Constant::Integer
                && right_constant.integer >= -127 && right_constant.integer <= 127) {
                auto delta = operation == ADD ? right_constant.integer : -right_constant.integer;
                proto_.code.push_back(abc(ADDI, result, left, static_cast<unsigned>(delta + 127)));
            } else if (has_right_constant) {
                const unsigned constant_index = constant(right_constant);
                const unsigned constant_operation = operation == ADD ? ADDK
                    : operation == SUB ? SUBK : operation == MUL ? MULK : operation == MOD ? MODK
                    : operation == DIV ? DIVK : operation == IDIV ? IDIVK : operation;
                proto_.code.push_back(abc(constant_operation, result, left, constant_index));
            } else {
                proto_.code.push_back(abc(operation, result, left, right));
            }
            return result;
        }
        if (node.type == CalUnitType::Operator && node.str == "." && node.v.size() == 2
            && node.v[1].type == CalUnitType::Function) {
            const auto receiver = emit_expression(node.v[0], error);
            const auto method = node.v[1].str;
            std::vector<const CalUnit*> arguments;
            std::function<void(const CalUnit&)> flatten = [&](const CalUnit& item) {
                if (item.type == CalUnitType::Operator && item.str == ",") for (const auto& child : item.v) flatten(child);
                else if (item.type != CalUnitType::None) arguments.push_back(&item);
            };
            for (const auto& child : node.v[1].v) flatten(child);
            if (method == "push_back") {
                if (arguments.size() != 1) { error = "push_back expects one argument"; return 0; }
                const auto start = next_register_;
                auto value = emit_expression(*arguments[0], error);
                if (node.v[0].type == CalUnitType::Parameter && node.v[0].v.empty())
                    value = convert_register(value, start, *arguments[0], array_element_type(node.v[0].str));
                const auto result = next_register_++;
                proto_.code.push_back(abc(APPEND, result, receiver, value));
                return result;
            }
            if (method == "reserve" && arguments.size() == 1) {
                const auto capacity = emit_expression(*arguments[0], error);
                const auto result = next_register_++;
                proto_.code.push_back(abc(RESERVE, result, receiver, capacity));
                return result;
            }
            if (method == "pop_back" && arguments.empty()) {
                const auto result = next_register_++;
                proto_.code.push_back(abc(POPBACK, result, receiver, 0));
                return result;
            }
            const std::string& function_name = method;
            const unsigned function = next_register_;
            next_register_ += static_cast<unsigned>(arguments.size() + 2);
            const unsigned table_key = constant(Constant{Constant::String, 0, 0, false, "table"});
            proto_.code.push_back(abx(GETGLOBAL, function, table_key));
            const unsigned method_key = constant(Constant{Constant::String, 0, 0, false, function_name});
            emit_field(GETFIELD, function, method_key, function);
            proto_.code.push_back(abc(MOVE, function + 1, receiver, 0));
            for (std::size_t index = 0; index < arguments.size(); ++index) {
                const auto first_temp = next_register_;
                auto value = emit_expression(*arguments[index], error);
                if (method == "insert" && index == 1 && node.v[0].type == CalUnitType::Parameter)
                    value = convert_register(value, first_temp, *arguments[index], array_element_type(node.v[0].str));
                assign_register(function + 2 + static_cast<unsigned>(index), value, first_temp, borrowed(*arguments[index]));
            }
            proto_.code.push_back(abc(CALL, function, static_cast<unsigned>(arguments.size() + 2), 2));
            const unsigned result = next_register_++;
            proto_.code.push_back(abc(MOVE, result, function, 0));
            return result;
        }
        if (node.type == CalUnitType::Function) {
            std::vector<const CalUnit*> arguments;
            std::function<void(const CalUnit&)> flatten = [&](const CalUnit& item) {
                if (item.type == CalUnitType::Operator && item.str == ",") for (const auto& child : item.v) flatten(child);
                else if (item.type != CalUnitType::None) arguments.push_back(&item);
            };
            for (const auto& child : node.v) flatten(child);
            const unsigned function_reg = next_register_;
            const auto& function_name = node.str;
            const bool is_script_function = functions_.contains(function_name);
            if (is_script_function) {
                const auto& overloads = functions_.at(function_name);
                if (const auto it = overloads.find(arguments.size()); it != overloads.end())
                    if (auto expr = inline_expression(it->second, arguments)) return emit_expression(*expr, error);
            }
            const std::string closure_name = is_script_function
                ? script_function_key(function_name, arguments.size()) : function_name;
            next_register_ += static_cast<unsigned>(arguments.size() + 1);
            if (!is_script_function && arguments.size() == 1) {
                const auto key = constant(Constant{Constant::String, 0, 0, false, function_name});
                if (key < 256) {
                    auto input = emit_expression(*arguments.front(), error, false, function_name == "type");
                    proto_.code.push_back(abc(CALLGLOBAL1, function_reg, input, key));
                    proto_.call_frames.emplace_back(proto_.code.size() - 1, owner_.compiled_source_frame(*arguments.front()));
                    return function_reg;
                }
            }
            if (!is_script_function) {
                const unsigned name = constant(Constant{Constant::String, 0, 0, false, function_name});
                proto_.code.push_back(abx(GETGLOBAL, function_reg, name));
            }
            // Commit each value before evaluating the next argument. A later
            // increment or nested call must not change an earlier argument.
            for (std::size_t argument_index = 0; argument_index < arguments.size(); ++argument_index) {
                const unsigned first_temp = next_register_;
                const auto reg = emit_expression(*arguments[argument_index], error, false, function_name == "type");
                const auto target = function_reg + 1 + static_cast<unsigned>(argument_index);
                assign_register(target, reg, first_temp, is_script_function && borrowed(*arguments[argument_index]));
            }
            const auto callee = script_ids_.find(closure_name);
            if (callee != script_ids_.end()) proto_.code.push_back(abx(CALLSCRIPT, function_reg, callee->second));
            else proto_.code.push_back(abc(CALL, function_reg, static_cast<unsigned>(arguments.size() + 1), 2));
            proto_.call_frames.emplace_back(proto_.code.size() - 1,
                owner_.compiled_source_frame(is_script_function || arguments.empty() ? node : *arguments.front()));
            if (is_script_function) {
                if (!functions_.at(function_name).contains(arguments.size())) {
                    std::vector<std::size_t> arities;
                    arities.reserve(functions_.at(function_name).size());
                    for (const auto& [arity, function] : functions_.at(function_name)) arities.push_back(arity);
                    std::sort(arities.begin(), arities.end());
                    std::string available;
                    for (std::size_t index = 0; index < arities.size(); ++index) {
                        if (index != 0) available += ", ";
                        available += std::to_string(arities[index]);
                    }
                    proto_.call_errors.emplace_back(proto_.code.size() - 1,
                        "function '" + function_name + "' has no overload for " + std::to_string(arguments.size())
                        + " arguments; available: " + available);
                }
            }
            return function_reg;
        }
        error = "unsupported expression node: " + node.str;
        return 0;
    }

    bool emit_statement(const CalUnit& node, std::string& error)
    {
        // An enclosing statement can still need temporaries such as a loop
        // bound or switch selector. Retain those and the innermost scope's
        // named values, reclaiming only the completed statement's scratch.
        const auto start = next_register_;
        if (!emit_statement_body(node, error)) return false;
        proto_.maxstack = std::max(proto_.maxstack, next_register_ + 1);
        next_register_ = std::max(start, scopes_.back().register_end);
        return true;
    }

    bool emit_statement_body(const CalUnit& node, std::string& error)
    {
        if (node.type == CalUnitType::None || node.type == CalUnitType::Split || node.str == ";") return true;
        if (node.type == CalUnitType::Label || (node.type == CalUnitType::Key && node.v.empty())) {
            labels_[node.str] = static_cast<unsigned>(proto_.code.size());
            return true;
        }
        if (node.type == CalUnitType::Union && (node.str.empty() || node.str == "{}")) return emit_block(node, error);
        if (node.type == CalUnitType::Operator && node.str == "," && node.v.size() == 2)
            return emit_statement(node.v[0], error) && emit_statement(node.v[1], error);
        if (node.type == CalUnitType::Operator && (node.str == "()++" || node.str == "()--")
            && node.v.size() == 1 && node.v[0].type == CalUnitType::Parameter && node.v[0].v.empty()) {
            if (const auto target = find_local(node.v[0].str)) {
                proto_.code.push_back(abc(ADDI, *target, *target, node.str == "()++" ? 128 : 126));
                return true;
            }
        }
        if (node.type == CalUnitType::Parameter && node.v.empty()) {
            const NumericKind kind = node.with_type ? type_kind(node.type_name) : NumericKind::Unknown;
            const bool check = kind != NumericKind::Unknown;
            const auto target = node.with_type ? declare_local(node.str, node.type_name, check) : local(node.str);
            if (check) proto_.code.push_back(abc(LOADNIL, target, kind == NumericKind::Integer ? 1 : 2, 0));
            else proto_.code.push_back(abx(NEWTABLE, target, 0));
            if (node.with_type && struct_definition(node.type_name)) {
                const unsigned key = constant(Constant{Constant::String, 0, 0, false, "__cifa_struct_type"});
                const unsigned type = emit_constant(Constant{Constant::String, 0, 0, false, node.type_name});
                emit_field(SETFIELD, target, key, type);
            }
            return true;
        }
        if (node.type == CalUnitType::Parameter && node.with_type && !node.v.empty() && node.v[0].str == "[]") {
            const unsigned target = declare_local(node.str, "vector<" + node.type_name + ">");
            proto_.code.push_back(abc(NEWTABLE, target, 0, 0));
            unsigned table = target;
            for (std::size_t depth = 1; depth < node.v.size(); ++depth) {
                const unsigned child = next_register_++;
                proto_.code.push_back(abc(NEWTABLE, child, 0, 0));
                proto_.code.push_back(abc(SETI, table, 0, child));
                table = child;
            }
            return true;
        }
        if (node.type == CalUnitType::Operator && node.str == "=" && node.v.size() == 2) {
            const bool field_assignment = node.v[0].type == CalUnitType::Operator && node.v[0].str == "."
                && node.v[0].v.size() == 2 && node.v[0].v[0].type == CalUnitType::Parameter
                && node.v[0].v[1].type == CalUnitType::Parameter;
            if (node.v[0].type != CalUnitType::Parameter && !field_assignment) { error = "unsupported assignment target"; return false; }
            if (field_assignment) {
                const auto start = next_register_;
                const auto value = emit_owned_value(node.v[1], error);
                const auto type = struct_field_type(node.v[0].v[0].str, node.v[0].v[1].str);
                const auto source = convert_register(value, start, node.v[1], type);
                const unsigned table = emit_name(node.v[0].v[0].str, error);
                const unsigned key = constant(Constant{Constant::String, 0, 0, false, node.v[0].v[1].str});
                emit_field(SETFIELD, table, key, source);
                return error.empty();
            }
            std::string target_type = node.v[0].with_type ? node.v[0].type_name : declared_type(node.v[0].str);
            if (target_type == "auto") {
                target_type = expression_kind(node.v[1]) == NumericKind::Float ? "double"
                    : expression_kind(node.v[1]) == NumericKind::Integer ? "int"
                    : node.v[1].type == CalUnitType::String ? "string"
                    : node.v[1].str == "true" || node.v[1].str == "false" ? "bool" : "";
            }
            if (!node.v[0].v.empty() && node.v[0].v[0].str == "[]" && root_
                && !find_local(node.v[0].str) && !root_globals_.contains(node.v[0].str)
                && !owner_.registered_globals().contains(node.v[0].str)) {
                const unsigned table = next_register_++;
                proto_.code.push_back(abc(NEWTABLE, table, 0, 0));
                emit_global_set(node.v[0].str, table);
                root_globals_.insert(node.v[0].str);
            }
            const unsigned first_temp = next_register_;
            const bool indexed = !node.v[0].v.empty() && node.v[0].v[0].str == "[]";
            const auto value_type = indexed ? array_element_type(node.v[0].str) : target_type;
            unsigned source = emit_owned_value(node.v[1], error, value_type);
            if (node.v[0].with_type && node.v[0].type_name == "auto") {
                const unsigned checked = next_register_++;
                proto_.code.push_back(abc(NOT, checked, source, 0));
                proto_.value_errors.emplace_back(proto_.code.size() - 1,
                    "cannot infer type for auto variable from NoValue");
            }
            source = convert_register(source, first_temp, node.v[1], value_type);
            if (indexed) {
                const auto table = emit_name(node.v[0].str, error);
                unsigned target = table;
                for (std::size_t accessor_index = 0; accessor_index + 1 < node.v[0].v.size(); ++accessor_index) {
                    const CalUnit& accessor = node.v[0].v[accessor_index];
                    if (accessor.str != "[]" || accessor.v.size() != 1) { error = "unsupported index shape"; return false; }
                    const unsigned subscript = emit_expression(accessor.v[0], error);
                    const unsigned next_table = next_register_++;
                    proto_.code.push_back(abc(GETTABLE, next_table, target, subscript));
                    proto_.create_table_reads.push_back(proto_.code.size() - 1);
                    target = next_table;
                }
                const CalUnit& last_accessor = node.v[0].v.back();
                if (last_accessor.str != "[]" || last_accessor.v.size() != 1) { error = "unsupported index shape"; return false; }
                Constant constant_index{};
                if (last_accessor.v[0].type == CalUnitType::Constant && number(last_accessor.v[0].str, constant_index)
                    && constant_index.kind == Constant::Integer && constant_index.integer >= 0 && constant_index.integer < 256) {
                    proto_.code.push_back(abc(SETI, target, static_cast<unsigned>(constant_index.integer), source));
                } else {
                    const unsigned source_index = emit_expression(last_accessor.v[0], error);
                    proto_.code.push_back(abc(SETTABLE, target, source_index, source));
                }
            } else if (root_ && !node.v[0].with_type && !find_local(node.v[0].str)) {
                emit_global_set(node.v[0].str, source);
                root_globals_.insert(node.v[0].str);
            }
            else {
                if (source >= first_temp && (node.v[0].with_type
                    ? !scopes_.back().names.contains(node.v[0].str) : !find_local(node.v[0].str))) {
                    bind_local(node.v[0].str, source, target_type);
                    return error.empty();
                }
                const auto target = node.v[0].with_type ? declare_local(node.v[0].str, target_type) : local(node.v[0].str);
                assign_register(target, source, first_temp);
            }
            return error.empty();
        }
        if (node.type == CalUnitType::Operator && node.v.size() == 2
            && (node.str == "+=" || node.str == "-=" || node.str == "*=" || node.str == "/=" || node.str == "%="
                || node.str == "&=" || node.str == "|=" || node.str == "^=" || node.str == "<<=" || node.str == ">>=")) {
            const bool field_assignment = node.v[0].type == CalUnitType::Operator && node.v[0].str == "."
                && node.v[0].v.size() == 2 && node.v[0].v[0].type == CalUnitType::Parameter
                && node.v[0].v[1].type == CalUnitType::Parameter;
            if ((node.v[0].type != CalUnitType::Parameter || !node.v[0].v.empty()) && !field_assignment) {
                error = "unsupported compound assignment";
                return false;
            }
            if (field_assignment) {
                const unsigned table = emit_name(node.v[0].v[0].str, error);
                const unsigned key = constant(Constant{Constant::String, 0, 0, false, node.v[0].v[1].str});
                const unsigned left = next_register_++;
                emit_field(GETFIELD, table, key, left);
                const unsigned right = emit_expression(node.v[1], error);
                const unsigned op = node.str == "+=" ? ADD : node.str == "-=" ? SUB
                    : node.str == "*=" ? MUL : node.str == "/=" ? DIV : node.str == "%=" ? MOD
                    : node.str == "&=" ? BAND : node.str == "|=" ? BOR : node.str == "^=" ? BXOR
                    : node.str == "<<=" ? SHL : SHR;
                const bool to_int = struct_field_type(node.v[0].v[0].str, node.v[0].v[1].str) == "int"
                    && expression_kind(node.v[1]) != NumericKind::Integer;
                proto_.code.push_back(abc(op, left, left, right, to_int));
                emit_field(SETFIELD, table, key, left);
                return error.empty();
            }
            const bool is_global = !find_local(node.v[0].str).has_value();
            const auto left = emit_name(node.v[0].str, error);
            const auto contains_string = [&](const CalUnit& item, const auto& self) -> bool {
                if (item.type == CalUnitType::Parameter) return item.v.empty() && is_string_local(item.str);
                if (item.type == CalUnitType::String) return true;
                if (item.type == CalUnitType::Function) return item.str == "to_string";
                for (const auto& child : item.v) if (self(child, self)) return true;
                return false;
            };
            if (node.str == "+=" && contains_string(node.v[1], contains_string)) {
                std::vector<const CalUnit*> pieces;
                const auto flatten = [&](const CalUnit& item, const auto& self) -> void {
                    if (item.type == CalUnitType::Operator && item.str == "+" && item.v.size() == 2) {
                        self(item.v[0], self);
                        self(item.v[1], self);
                    } else pieces.push_back(&item);
                };
                flatten(node.v[1], flatten);
                const auto first = next_register_;
                next_register_ += static_cast<unsigned>(pieces.size() + 1);
                proto_.code.push_back(abc(MOVE, first, left, 0));
                for (std::size_t index = 0; index < pieces.size(); ++index) {
                    const unsigned value = emit_expression(*pieces[index], error);
                    const unsigned target = first + 1 + static_cast<unsigned>(index);
                    if (value != target) proto_.code.push_back(abc(MOVE, target, value, 0));
                }
                proto_.code.push_back(abc(CONCAT, first, static_cast<unsigned>(pieces.size() + 1), 0));
                if (left != first) proto_.code.push_back(abc(MOVE, left, first, 0));
                if (is_global) emit_global_set(node.v[0].str, left);
                return error.empty();
            }
            Constant delta{};
            if ((node.str == "+=" || node.str == "-=") && node.v[1].type == CalUnitType::Constant
                && number(node.v[1].str, delta) && delta.kind == Constant::Integer
                && delta.integer >= -127 && delta.integer <= 127) {
                const auto amount = node.str == "+=" ? delta.integer : -delta.integer;
                proto_.code.push_back(abc(ADDI, left, left, static_cast<unsigned>(amount + 127)));
                if (is_global) emit_global_set(node.v[0].str, left);
                return error.empty();
            }
            const auto right = emit_expression(node.v[1], error);
            const unsigned op = node.str == "+=" ? ADD : node.str == "-=" ? SUB
                : node.str == "*=" ? MUL : node.str == "/=" ? DIV : node.str == "%=" ? MOD
                : node.str == "&=" ? BAND : node.str == "|=" ? BOR : node.str == "^=" ? BXOR
                : node.str == "<<=" ? SHL : SHR;
            const bool to_int = declared_type(node.v[0].str) == "int" && expression_kind(node.v[1]) != NumericKind::Integer;
            proto_.code.push_back(abc(op, left, left, right, to_int));
            if (is_global) emit_global_set(node.v[0].str, left);
            return error.empty();
        }
        if (node.type == CalUnitType::Key && node.str == "return") {
            if (node.v.empty() || node.v[0].type == CalUnitType::None || node.v[0].str == ";") { proto_.code.push_back(abc(RETURN0, 0, 0, 0)); return true; }
            const bool escapes = !root_ && (node.v[0].type != CalUnitType::Parameter || !find_local(node.v[0].str));
            const auto value = escapes ? emit_owned_value(node.v[0], error) : emit_expression(node.v[0], error);
            proto_.code.push_back(abc(RETURN1, value, 0, 0));
            return error.empty();
        }
        if (node.type == CalUnitType::Key && node.str == "break") {
            if (loop_breaks_.empty()) { error = "break outside loop"; return false; }
            loop_breaks_.back().push_back(static_cast<unsigned>(proto_.code.size()));
            proto_.code.push_back(asj(JMP, 0));
            return true;
        }
        if (node.type == CalUnitType::Key && node.str == "continue") {
            if (loop_continues_.empty()) { error = "continue outside loop"; return false; }
            loop_continues_.back().push_back(static_cast<unsigned>(proto_.code.size()));
            proto_.code.push_back(asj(JMP, 0));
            return true;
        }
        if ((node.type == CalUnitType::Goto)
            || (node.type == CalUnitType::Key && node.str == "goto" && node.v.size() == 1
                && node.v[0].type == CalUnitType::Parameter)) {
            const unsigned jump = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));
            goto_jumps_.emplace_back(node.type == CalUnitType::Goto ? node.str : node.v[0].str, jump);
            return true;
        }
        if (node.type == CalUnitType::Key && node.str == "if" && node.v.size() >= 2) {
            const auto false_jump = emit_condition(node.v[0], error);
            if (!emit_block(node.v[1], error)) return false;
            if (node.v.size() >= 3) {
                const auto end_jump = proto_.code.size(); proto_.code.push_back(asj(JMP, 0));
                patch_jump(false_jump, static_cast<unsigned>(proto_.code.size()));
                if (!emit_block(node.v[2], error)) return false;
                patch_jump(static_cast<unsigned>(end_jump), static_cast<unsigned>(proto_.code.size()));
            } else patch_jump(false_jump, static_cast<unsigned>(proto_.code.size()));
            return error.empty();
        }
        if (node.type == CalUnitType::Key && node.str == "switch" && node.v.size() == 2
            && node.v[1].type == CalUnitType::Union) {
            const unsigned condition = emit_expression(node.v[0], error);
            std::vector<std::pair<const CalUnit*, unsigned>> match_jumps;
            unsigned previous_false_jump = std::numeric_limits<unsigned>::max();
            for (const CalUnit& item : node.v[1].v) {
                if (item.type == CalUnitType::Key && item.str == "case" && !item.v.empty()) {
                    if (previous_false_jump != std::numeric_limits<unsigned>::max())
                        patch_jump(previous_false_jump, static_cast<unsigned>(proto_.code.size()));
                    const unsigned case_value = emit_expression(item.v[0], error);
                    proto_.code.push_back(abc(EQ, condition, case_value, 0));
                    previous_false_jump = static_cast<unsigned>(proto_.code.size());
                    proto_.code.push_back(asj(JMP, 0));
                    const unsigned match_jump = static_cast<unsigned>(proto_.code.size());
                    proto_.code.push_back(asj(JMP, 0));
                    match_jumps.emplace_back(&item, match_jump);
                }
            }
            const unsigned default_jump = static_cast<unsigned>(proto_.code.size());
            proto_.code.push_back(asj(JMP, 0));

            loop_breaks_.emplace_back();
            std::unordered_map<const CalUnit*, unsigned> body_labels;
            const CalUnit* default_case = nullptr;
            for (const CalUnit& item : node.v[1].v) {
                if (item.type == CalUnitType::Key && (item.str == "case" || item.str == "default")) {
                    body_labels.emplace(&item, static_cast<unsigned>(proto_.code.size()));
                    if (item.str == "default") default_case = &item;
                    continue;
                }
                if (!emit_statement(item, error)) return false;
            }
            const unsigned switch_end = static_cast<unsigned>(proto_.code.size());
            for (const auto& [case_node, jump] : match_jumps)
                patch_jump(jump, body_labels.at(case_node));
            patch_jump(default_jump, default_case ? body_labels.at(default_case) : switch_end);
            if (previous_false_jump != std::numeric_limits<unsigned>::max())
                patch_jump(previous_false_jump, default_case ? body_labels.at(default_case) : switch_end);
            for (const unsigned jump : loop_breaks_.back()) patch_jump(jump, switch_end);
            loop_breaks_.pop_back();
            return error.empty();
        }
        if (node.type == CalUnitType::Key && node.str == "do" && node.v.size() == 2
            && !node.v[1].v.empty()) {
            const unsigned body_start = static_cast<unsigned>(proto_.code.size());
            loop_breaks_.emplace_back();
            loop_continues_.emplace_back();
            if (!emit_block(node.v[0], error)) return false;
            const unsigned condition_start = static_cast<unsigned>(proto_.code.size());
            for (const unsigned jump : loop_continues_.back()) patch_jump(jump, condition_start);
            loop_continues_.pop_back();
            const unsigned false_exit = emit_condition(node.v[1].v[0], error);
            proto_.code.push_back(asj(JMP, static_cast<int>(body_start) - static_cast<int>(proto_.code.size()) - 1));
            const unsigned loop_end = static_cast<unsigned>(proto_.code.size());
            patch_jump(false_exit, loop_end);
            for (const unsigned jump : loop_breaks_.back()) patch_jump(jump, loop_end);
            loop_breaks_.pop_back();
            return error.empty();
        }
        if (node.type == CalUnitType::Key && (node.str == "while" || node.str == "for")) {
            const CalUnit* clauses = nullptr; const CalUnit* body = nullptr;
            if (node.str == "while") { clauses = &node.v[0]; body = &node.v[1]; }
            else {
                clauses = &node.v[0];
                body = &node.v[1];
                const CalUnit* range_clause = clauses->type == CalUnitType::Operator && clauses->str == ":" ? clauses : nullptr;
                if (range_clause && range_clause->v.size() == 2
                    && range_clause->v[0].type == CalUnitType::Parameter) {
                    const CalUnit& variable = range_clause->v[0];
                    const unsigned table = emit_expression(range_clause->v[1], error);
                    const unsigned index = next_register_++;
                    const unsigned length = next_register_++;
                    proto_.code.push_back(abx(LOADI, index, (1u << 16) - 1));
                    proto_.code.push_back(abc(LEN, length, table, 0));
                    const unsigned loop_start = static_cast<unsigned>(proto_.code.size());
                    proto_.code.push_back(abc(LT, index, length, 0));
                    const unsigned exit_jump = static_cast<unsigned>(proto_.code.size());
                    proto_.code.push_back(asj(JMP, 0));
                    const unsigned value = next_register_++;
                    proto_.code.push_back(abc(GETINDEX, value, table, index));
                    scopes_.emplace_back();
                    bind_local(variable.str, value, variable.type_name);
                    loop_breaks_.emplace_back();
                    loop_continues_.emplace_back();
                    if (!emit_block(*body, error)) return false;
                    const unsigned continue_target = static_cast<unsigned>(proto_.code.size());
                    for (const unsigned jump : loop_continues_.back()) patch_jump(jump, continue_target);
                    loop_continues_.pop_back();
                    proto_.code.push_back(abc(ADDI, index, index, 128));
                    proto_.code.push_back(asj(JMP, static_cast<int>(loop_start) - static_cast<int>(proto_.code.size()) - 1));
                    const unsigned loop_end = static_cast<unsigned>(proto_.code.size());
                    patch_jump(exit_jump, loop_end);
                    for (const unsigned jump : loop_breaks_.back()) patch_jump(jump, loop_end);
                    loop_breaks_.pop_back();
                    scopes_.pop_back();
                    return error.empty();
                }
                if (clauses->v.size() == 3) {
                    const auto& init = clauses->v[0];
                    const auto& condition = clauses->v[1];
                    const auto& advance = clauses->v[2];
                    const bool assignment = init.type == CalUnitType::Operator && init.str == "=" && init.v.size() == 2
                        && init.v[0].type == CalUnitType::Parameter && init.v[0].v.empty();
                    if (assignment && !init.v[0].with_type) local(init.v[0].str);
                    if (!emit_statement(init, error)) return false;
                    // A counted loop uses the visible index and live bound. Mutating
                    // either in the body must affect the next comparison.
                    if (assignment && condition.type == CalUnitType::Operator && condition.v.size() == 2
                        && condition.v[0].type == CalUnitType::Parameter && condition.v[0].v.empty()
                        && condition.v[0].str == init.v[0].str && advance.v.size() == 1
                        && advance.type == CalUnitType::Operator && advance.v[0].type == CalUnitType::Parameter
                        && advance.v[0].v.empty() && advance.v[0].str == init.v[0].str) {
                        const auto& limit = condition.v[1];
                        const bool ascending = condition.str == "<" && (advance.str == "++" || advance.str == "()++");
                        const bool descending = condition.str == ">=" && (advance.str == "--" || advance.str == "()--");
                        if ((ascending || descending) && (limit.type == CalUnitType::Constant
                            || (limit.type == CalUnitType::Parameter && limit.v.empty() && find_local(limit.str)))) {
                            const auto index = *find_local(init.v[0].str);
                            const auto bound = emit_expression(limit, error);
                            const auto prep = static_cast<unsigned>(proto_.code.size());
                            proto_.code.push_back(abc(FORPREP, index, bound, 0, descending));
                            const auto exit_jump = static_cast<unsigned>(proto_.code.size());
                            proto_.code.push_back(asj(JMP, 0));
                            const auto body_start = static_cast<unsigned>(proto_.code.size());
                            const auto first_temp = next_register_;
                            loop_breaks_.emplace_back();
                            loop_continues_.emplace_back();
                            if (!emit_block(*body, error)) return false;
                            const auto step = static_cast<unsigned>(proto_.code.size());
                            const auto kind = classify_loop(proto_.code.data() + body_start, step - body_start, index, first_temp);
                            proto_.code[prep] = abc(FORPREP, index, bound, kind, descending);
                            for (auto jump : loop_continues_.back()) patch_jump(jump, step);
                            loop_continues_.pop_back();
                            proto_.code.push_back(abc(FORLOOP, index, bound, 0, descending));
                            proto_.code.push_back(asj(JMP, static_cast<int>(body_start) - static_cast<int>(step) - 2));
                            const auto end = static_cast<unsigned>(proto_.code.size());
                            patch_jump(exit_jump, end);
                            for (auto jump : loop_breaks_.back()) patch_jump(jump, end);
                            loop_breaks_.pop_back();
                            return error.empty();
                        }
                    }
                }
            }
            const auto loop_start = static_cast<unsigned>(proto_.code.size());
            const auto false_jump = emit_condition(node.str == "while" ? *clauses : clauses->v[1], error);
            loop_breaks_.emplace_back();
            loop_continues_.emplace_back();
            if (!emit_block(*body, error)) return false;
            const unsigned continue_target = static_cast<unsigned>(proto_.code.size());
            if (node.str == "for" && clauses->v.size() == 3 && !emit_statement(clauses->v[2], error)) return false;
            for (const unsigned jump : loop_continues_.back()) patch_jump(jump, continue_target);
            loop_continues_.pop_back();
            proto_.code.push_back(asj(JMP, static_cast<int>(loop_start) - static_cast<int>(proto_.code.size()) - 1));
            const auto loop_end = static_cast<unsigned>(proto_.code.size());
            patch_jump(false_jump, loop_end);
            for (const auto jump : loop_breaks_.back()) patch_jump(jump, loop_end);
            loop_breaks_.pop_back();
            return error.empty();
        }
        if (node.can_cal()) {
            emit_expression(node, error);
            return error.empty();
        }
        error = "unsupported statement type=" + std::to_string(static_cast<int>(node.type)) + " str=" + node.str;
        return false;
    }

    bool emit_block(const CalUnit& node, std::string& error)
    {
        if (node.type == CalUnitType::Union && (node.str.empty() || node.str == "{}")) {
            const bool nested_block = block_depth_++ != 0;
            if (nested_block) scopes_.emplace_back();
            for (const auto& child : node.v) {
                if (child.type == CalUnitType::Split || child.str == ";") continue;
                if (!emit_statement(child, error)) return false;
            }
            if (nested_block) scopes_.pop_back();
            --block_depth_;
            return true;
        }
        return emit_statement(node, error);
    }
};

// A diagnostic snapshot of the compiler's bytecode, before runtime linking
// and instruction fusion. The format is private and uses host byte order.
class ChunkWriter {
    std::vector<std::uint8_t> data_;
    template<class T> void raw(const T& value)
    {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
        data_.insert(data_.end(), bytes, bytes + sizeof(T));
    }
    void size(std::size_t n) { raw(static_cast<std::uint32_t>(n)); }
    void string(const std::string& value)
    {
        size(value.size());
        data_.insert(data_.end(), value.begin(), value.end());
    }
    void proto(const Proto& p)
    {
        string(p.debug_name);
        size(p.maxstack);
        string(p.return_type);
        size(p.parameter_types.size());
        for (const auto& type : p.parameter_types) string(type);
        size(p.code.size());
        for (const auto ins : p.code) raw(ins);
        size(p.constants.size());
        for (const auto& c : p.constants) {
            raw(static_cast<std::uint8_t>(c.kind));
            switch (c.kind) {
            case Constant::Integer: raw(c.integer); break;
            case Constant::Number: raw(c.number); break;
            case Constant::String: string(c.string); break;
            case Constant::Boolean: raw(static_cast<std::uint8_t>(c.boolean)); break;
            }
        }
        size(p.children.size());
        for (const auto& child : p.children) proto(child);
    }
public:
    std::vector<std::uint8_t> write(const Proto& root)
    {
        data_.insert(data_.end(), {0x1b, 'C', 'i', 'f', 'a', 1});
        proto(root);
        return std::move(data_);
    }
};

std::shared_ptr<Proto> CifaBytecode::compile_program(std::vector<std::uint8_t>& chunk, std::string& error) const
{
    const auto& root = compilation_root;
    const auto& current_functions = compilation_functions;
    std::unordered_map<std::string, FunctionOverloads> functions = functions2;
    for (const auto& [name, overloads] : current_functions)
        for (const auto& [arity, function] : overloads) functions[name][arity] = function;
    auto proto = std::make_shared<Proto>();
    // Script functions are top-level and overload resolution is by arity.
    // Number them before compiling any body so mutual recursion is direct.
    std::vector<std::pair<std::string, std::size_t>> function_names;
    std::unordered_map<std::string, unsigned> script_ids;
    for (const auto& [name, overloads] : functions) {
        for (const auto& [arity, function] : overloads) {
            script_ids.emplace(script_function_key(name, arity), static_cast<unsigned>(function_names.size()));
            function_names.emplace_back(name, arity);
        }
    }
    for (const auto& [name, arity] : function_names) {
        const auto& function = functions.at(name).at(arity);
        Proto& child = proto->children.emplace_back();
        child.debug_name = name;
        child.return_type = function.return_type;
        for (const auto& argument : function.arguments) child.parameter_types.push_back(argument.type_name);
        FunctionCompiler child_compiler(*this, child, functions, script_ids);
        if (!child_compiler.compile_body(function.body, function.arguments, error)) return {};
    }
    FunctionCompiler root_compiler(*this, *proto, functions, script_ids, true);
    if (!root_compiler.compile_body(root, {}, error)) return {};
    chunk = ChunkWriter().write(*proto);
    return proto;
}

struct Table;
struct Closure;
struct RuntimeProto;
struct NoValueInfo;

// A register holds a tagged value or, during a script call, a return address.
enum ValueTag : unsigned char {
    TagNil, TagFalse, TagTrue, TagInteger, TagFloat,
    TagString, TagTable, TagHostFunction, TagNoValue
};
union Value {
    std::int64_t i;
    double n;
    bool b;
    const VmString* str;
    Table* table;
    Closure* closure;
    const NoValueInfo* no_value;
};
struct TValue { Value value_; unsigned char tt_; };

// The caller's result slot holds the return address while the callee is
// running. Frame links contain no pointers into the relocatable stack.
struct ReturnAddress { RuntimeProto* caller; const std::uint32_t* pc; };
union StackValue { TValue val; ReturnAddress link; };
using StkId = StackValue*;
static_assert(sizeof(StackValue) == sizeof(TValue));

enum class Conversion : std::uint8_t { None, Integer, Float, Boolean };
static Conversion conversion_for(std::string_view type)
{
    if (type == "int") return Conversion::Integer;
    if (type == "double" || type == "float") return Conversion::Float;
    if (type == "bool") return Conversion::Boolean;
    return Conversion::None;
}
// The interpreter reads only frozen program data. Host bindings remain
// replaceable between executions.
struct RuntimeProto {
    std::string debug_name;
    std::vector<Conversion> parameter_types;
    Conversion return_type = Conversion::None;
    std::vector<std::string> call_frames;
    std::vector<std::string> call_errors;
    std::vector<std::string> value_errors;
    std::vector<bool> create_table_reads;
    std::vector<TValue*> globals;
    unsigned char maxstacksize = 2;
    std::vector<TValue> k;
    std::vector<std::uint32_t> code;
    std::vector<RuntimeProto> children;
};

static TValue make_nil() { return {}; }
static TValue make_integer(std::int64_t value) { TValue result; result.value_.i = value; result.tt_ = TagInteger; return result; }
static TValue make_number(double value) { TValue result; result.value_.n = value; result.tt_ = TagFloat; return result; }
static TValue make_boolean(bool value) { TValue result; result.value_.b = value; result.tt_ = value ? TagTrue : TagFalse; return result; }
static TValue make_string_value(const VmString* value) { TValue result; result.value_.str = value; result.tt_ = TagString; return result; }
static TValue make_table_value(Table* value) { TValue result; result.value_.table = value; result.tt_ = TagTable; return result; }
static bool ttisnil(const TValue& value) { return value.tt_ == TagNil; }
static bool ttisnovalue(const TValue& value) { return value.tt_ == TagNoValue; }
static bool ttisinteger(const TValue& value) { return value.tt_ == TagInteger; }
static bool ttisfloat(const TValue& value) { return value.tt_ == TagFloat; }
static bool ttisnumber(const TValue& value) { return ttisinteger(value) || ttisfloat(value); }
static bool ttisstring(const TValue& value) { return value.tt_ == TagString; }
static bool ttistable(const TValue& value) { return value.tt_ == TagTable; }
static bool ttiscclosure(const TValue& value) { return value.tt_ == TagHostFunction; }
static void setobj(TValue& destination, const TValue& source) { destination.value_ = source.value_; destination.tt_ = source.tt_; }

static_assert(sizeof(TValue) == 16);

// Arrays use Cifa's zero-based indices. Their size, including holes from
// indexed writes, is independent of reserve(). Maps keep ObjectMap key order.
// Key text is owned by the frozen program or by this execution's arena.
struct Table {
    using Fields = std::map<std::string_view, TValue, std::less<>>;
    std::vector<TValue> array;
    std::unique_ptr<Fields> fields;
    bool nested = false;

    std::size_t size() const { return fields ? fields->size() : array.size(); }

    void reset()
    {
        if (array.capacity() > 65536 / sizeof(TValue)) std::vector<TValue>().swap(array);
        else array.clear();
        fields.reset();
        nested = false;
    }
};
using CFunction = int (*)(class BytecodeVm&, StkId);
struct Closure {
    CFunction f;
    CifaBytecode* owner = nullptr;
    const Cifa::func_type* function = nullptr;
    const std::string* name = nullptr;
};
struct NoValueInfo { RuntimeProto* source; const std::string* call_frame; };
class BytecodeVm {
public:
    ~BytecodeVm()
    {
#if defined(CIFA_LUA_OPCODE_PROFILE)
        for (unsigned op = 0; op < opcode_counts_.size(); ++op) {
            if (opcode_counts_[op] != 0)
                std::fprintf(stderr, "cifa_opcode_profile op=%u count=%llu\n", op,
                    static_cast<unsigned long long>(opcode_counts_[op]));
        }
#endif
        delete[] stack_;
    }
    TValue run(RuntimeProto& proto, CifaBytecode& owner)
    {
        if (owner.execution_contexts.empty()) owner.clear_runtime_error();
        error_.clear();
        exit_requested_ = false;
        tables_used_ = 0;
        scratch_.release();
        bind_globals(owner);
        grow_stack(proto.maxstacksize + 1);
        stack_[0].link = {};
        const TValue result = execute(proto);
        sync_globals(owner);
        if (tables_.size() > tables_used_) tables_.resize(tables_used_);
        return result;
    }
    const std::string& error() const { return error_; }
private:
    friend class CifaBytecode;
    friend struct Program;
    // These are needed for diagnostics only while crossing into a host call.
    StkId host_base_ = nullptr;
    StkId host_top_ = nullptr;
    ReturnAddress host_site_{};
    std::string error_;
    bool exit_requested_ = false;
    StackValue* stack_ = nullptr;
    std::size_t stack_size_ = 0;
    std::pmr::monotonic_buffer_resource constants_;
    std::unordered_map<std::string_view, const VmString*> strings_;
    alignas(TValue) std::array<std::byte, 1024> scratch_buffer_;
    std::pmr::monotonic_buffer_resource scratch_{scratch_buffer_.data(), scratch_buffer_.size()};
    std::string text_buffer_;
    // Pointers stored in registers must survive allocation of another table.
    std::deque<Table> tables_;
    std::size_t tables_used_ = 0;
    std::unordered_map<std::string, TValue> globals_;
    Table* table_library_ = nullptr;
    Closure* builtin_floor_ = nullptr;
    Closure* builtin_size_ = nullptr;
#if defined(CIFA_LUA_OPCODE_PROFILE)
    std::array<std::uint64_t, 128> opcode_counts_{};
#endif

    void grow_stack(std::size_t needed)
    {
        if (needed <= stack_size_) return;
        const auto size = std::max({needed, stack_size_ * 2, std::size_t{64}});
        auto* grown = new StackValue[size]{};
        if (stack_) std::memcpy(grown, stack_, stack_size_ * sizeof(StackValue));
        delete[] stack_;
        stack_ = grown;
        stack_size_ = size;
    }
    const VmString* intern(std::string_view text)
    {
        if (auto it = strings_.find(text); it != strings_.end()) return it->second;
        auto* memory = constants_.allocate(sizeof(VmString) + text.size() + 1, alignof(VmString));
        auto* string = init_string(memory, text);
        strings_.emplace(string_view(string), string);
        return string;
    }
    TValue string_value(std::string_view text)
    {
        void* memory = scratch_.allocate(sizeof(VmString) + text.size() + 1, alignof(VmString));
        return make_string_value(init_string(memory, text));
    }
    TValue value_from_object(const Object& value)
    {
        if (value.isType<std::int64_t>()) return make_integer(value.to<std::int64_t>());
        if (value.isType<double>()) return make_number(value.to<double>());
        if (value.isType<bool>()) return make_boolean(value.to<bool>());
        if (value.isType<std::string>()) return string_value(value.ref<std::string>());
        if (value.isType<ObjectVector>()) {
            const auto& values = value.ref<ObjectVector>();
            TValue table = new_table(values.size());
            for (const auto& item : values) {
                const auto element = value_from_object(item);
                table.value_.table->nested |= ttistable(element);
                table.value_.table->array.push_back(element);
            }
            return table;
        }
        if (value.isType<ObjectMap>()) {
            TValue table = new_table(0, true);
            for (const auto& [key, item] : value.ref<ObjectMap>())
                set_table(table, string_value(key), value_from_object(item));
            return table;
        }
        return make_nil();
    }
    Object object_from_value(const TValue& value)
    {
        if (ttisinteger(value)) return Object(value.value_.i);
        if (ttisfloat(value)) return Object(value.value_.n);
        if (value.tt_ == TagTrue || value.tt_ == TagFalse) return Object(value.value_.b);
        if (ttisstring(value)) return Object(string_copy(value.value_.str));
        if (ttistable(value)) {
            const Table& table = *value.value_.table;
            if (table.fields) {
                ObjectMap result;
                for (const auto& [key, item] : *table.fields)
                    result.emplace(key, object_from_value(item));
                return Object(std::move(result));
            }
            ObjectVector result;
            result.reserve(table.array.size());
            for (const auto& item : table.array) result.push_back(object_from_value(item));
            return Object(std::move(result));
        }
        return Object();
    }
    TValue table_library()
    {
        TValue library = new_table(0, true);
        set_table(library, string_value("contains"), make_cclosure(&BytecodeVm::builtin_table_contains));
        set_table(library, string_value("clear"), make_cclosure(&BytecodeVm::builtin_table_clear));
        set_table(library, string_value("erase"), make_cclosure(&BytecodeVm::builtin_table_erase));
        set_table(library, string_value("insert"), make_cclosure(&BytecodeVm::builtin_table_insert));
        set_table(library, string_value("remove"), make_cclosure(&BytecodeVm::builtin_table_remove));
        set_table(library, string_value("resize"), make_cclosure(&BytecodeVm::builtin_table_resize));
        set_table(library, string_value("reserve"), make_cclosure(&BytecodeVm::builtin_table_reserve));
        set_table(library, string_value("keys"), make_cclosure(&BytecodeVm::builtin_table_keys));
        table_library_ = library.value_.table;
        return library;
    }
    // The compiler knows every global key, even when its value is dynamic.
    // Resolve names once and refresh only these bindings on each public run.
    void bind_globals(CifaBytecode& owner)
    {
        table_library_ = nullptr;
        builtin_floor_ = nullptr;
        builtin_size_ = nullptr;
        for (auto& [name, slot] : globals_) {
            if (auto f = owner.registered_functions().find(name); f != owner.registered_functions().end()) {
                slot = make_cclosure(&BytecodeVm::invoke_host, &owner, &f->second, &name);
                if (f->second.target_type() == owner.builtin_floor_)
                {
                    builtin_floor_ = slot.value_.closure;
                }
                if (f->second.target_type() == owner.builtin_size_)
                {
                    builtin_size_ = slot.value_.closure;
                }
            }
            else if (auto g = owner.registered_globals().find(name); g != owner.registered_globals().end())
                slot = value_from_object(g->second);
            else if (name == "table") slot = table_library();
            else slot = make_nil();
        }
    }
    void sync_globals(Cifa& owner)
    {
        for (const auto& [name, slot] : globals_) {
            if (ttisnil(slot) || ttiscclosure(slot)) continue;
            if (ttistable(slot) && slot.value_.table == table_library_) continue;
            owner.update_registered_global(name, object_from_value(slot));
        }
    }
    void import_globals(const CifaBytecode& owner)
    {
        if (builtin_floor_ && owner.registered_functions().at("floor").target_type() != owner.builtin_floor_)
        {
            builtin_floor_ = nullptr;
        }
        if (builtin_size_ && owner.registered_functions().at("size").target_type() != owner.builtin_size_)
        {
            builtin_size_ = nullptr;
        }
        for (auto& [name, slot] : globals_) {
            if (const auto it = owner.registered_globals().find(name); it != owner.registered_globals().end())
                slot = value_from_object(it->second);
        }
    }
    TValue new_table(std::size_t capacity = 0, bool map = false)
    {
        if (tables_used_ == tables_.size()) tables_.emplace_back();
        else tables_[tables_used_].reset();
        auto& table = tables_[tables_used_++];
        if (capacity) table.array.reserve(capacity);
        if (map) table.fields = std::make_unique<Table::Fields>();
        return make_table_value(&table);
    }
    TValue copy_table(const Table& source)
    {
        auto result = new_table(source.array.size(), source.fields != nullptr);
        auto& copy = *result.value_.table;
        if (source.fields) {
            for (const auto& [key, item] : *source.fields)
                copy.fields->emplace(key, ttistable(item) ? copy_table(*item.value_.table) : item);
        } else {
            copy.array = source.array;
            if (source.nested) {
                copy.nested = true;
                for (auto& item : copy.array)
                    if (ttistable(item)) item = copy_table(*item.value_.table);
            }
        }
        return result;
    }
    TValue make_cclosure(CFunction f, CifaBytecode* owner = nullptr,
        const Cifa::func_type* function = nullptr, const std::string* name = nullptr)
    {
        auto* memory = scratch_.allocate(sizeof(Closure), alignof(Closure));
        TValue value{};
        value.tt_ = TagHostFunction;
        value.value_.closure = new (memory) Closure{f, owner, function, name};
        return value;
    }
    static bool equalobj(const TValue& left, const TValue& right)
    {
        if (left.tt_ == right.tt_) {
            switch (left.tt_) {
            case TagNil: return true; case TagFalse: case TagTrue: return left.value_.b == right.value_.b;
            case TagInteger: return left.value_.i == right.value_.i; case TagFloat: return left.value_.n == right.value_.n;
            case TagString: return left.value_.str == right.value_.str || string_view(left.value_.str) == string_view(right.value_.str);
            case TagTable: return left.value_.table == right.value_.table;
            case TagHostFunction: return left.value_.closure == right.value_.closure; default: return false;
            }
        }
        return ttisnumber(left) && ttisnumber(right) && number(left) == number(right);
    }
    static double number(const TValue& value)
    {
        if (ttisinteger(value)) return static_cast<double>(value.value_.i);
        if (ttisfloat(value)) return value.value_.n;
        return value.tt_ == TagTrue ? 1.0 : 0.0;
    }
    static std::int64_t integer(const TValue& value)
    {
        if (ttisinteger(value)) return value.value_.i;
        if (ttisfloat(value)) return truncate_integer(value.value_.n);
        return value.tt_ == TagTrue ? 1 : 0;
    }
    static bool l_isfalse(const TValue& value) { return ttisnil(value) || value.tt_ == TagFalse; }
    // Cifa treats numeric zero as false.
    static bool cifa_test_false(const TValue& value) { return l_isfalse(value) || (ttisinteger(value) && value.value_.i == 0) || (ttisfloat(value) && value.value_.n == 0.0); }
    std::string tostring(const TValue& value)
    {
        if (ttisstring(value)) return string_copy(value.value_.str);
        if (ttisinteger(value)) return std::to_string(value.value_.i);
        if (ttisfloat(value)) return std::format("{}", value.value_.n);
        if (value.tt_ == TagTrue) return "true";
        if (value.tt_ == TagFalse) return "false";
        return "nil";
    }
    static std::size_t array_index(const TValue& key)
    {
        return static_cast<std::size_t>(std::max(0, static_cast<int>(integer(key))));
    }
    static TValue* getslot(Table& table, const TValue& key)
    {
        if (ttisstring(key)) {
            if (!table.fields) return nullptr;
            const auto it = table.fields->find(string_view(key.value_.str));
            return it == table.fields->end() ? nullptr : &it->second;
        }
        const auto index = array_index(key);
        return index < table.array.size() ? &table.array[index] : nullptr;
    }
    TValue get_table(const TValue& receiver, const TValue& key)
    {
        if (!ttistable(receiver)) { set_error("attempt to index a non-table value"); return make_nil(); }
        if (auto* slot = getslot(*receiver.value_.table, key)) return *slot;
        return make_nil();
    }
    void set_table(const TValue& receiver, const TValue& key, const TValue& value)
    {
        if (!ttistable(receiver)) { set_error("attempt to index a non-table value"); return; }
        Table& table = *receiver.value_.table;
        if (ttisstring(key)) {
            if (!table.fields) {
                table.array.clear();
                table.fields = std::make_unique<Table::Fields>();
            }
            table.fields->insert_or_assign(string_view(key.value_.str), value);
            return;
        }
        const auto index = array_index(key);
        table.fields.reset();
        if (index >= table.array.size()) table.array.resize(index + 1);
        table.nested |= ttistable(value);
        setobj(table.array[index], value);
    }
    void set_error(std::string message) { if (error_.empty()) error_ = std::move(message); }
    void append_script_call_stack()
    {
        if (error_.find("Call Stack (most recent call first):") == std::string::npos)
            error_ += "\nCall Stack (most recent call first):";
        auto* base = host_base_;
        auto* proto = host_site_.caller;
        while (proto) {
            if (!proto->debug_name.empty()) error_ += "\n  at func " + proto->debug_name + "()";
            const auto link = base[-1].link;
            proto = link.caller;
            if (proto) base -= arg_a(link.pc[-1]) + 1;
        }
    }
    bool require_value(const TValue& value)
    {
        if (ttisnil(value)) {
            set_error("value has not been initialized");
            return false;
        }
        if (!ttisnovalue(value)) return true;
        const auto* info = value.value_.no_value;
        const auto* source = info == nullptr ? nullptr : info->source;
        const std::string& name = source == nullptr || source->debug_name.empty() ? std::string("<unknown>") : source->debug_name;
        set_error("function '" + name + "' has no return value");
        if (info != nullptr && info->call_frame && !info->call_frame->empty()) error_ += "\nNo return value originated at:\n" + *info->call_frame + "\n";
        return false;
    }
    bool require_value(const TValue& value, const RuntimeProto& proto, std::size_t pc)
    {
        if (pc < proto.value_errors.size() && !proto.value_errors[pc].empty()) {
            const std::string& message = proto.value_errors[pc];
            if (message.rfind("cannot convert value to '", 0) == 0
                && !ttisinteger(value) && !ttisfloat(value)
                && value.tt_ != TagTrue && value.tt_ != TagFalse) {
                set_error(message);
                return false;
            }
            if (message.rfind("variable '", 0) == 0 && ttisnil(value)) {
                set_error(message);
                return false;
            }
            if (ttisnovalue(value)) {
                set_error(message);
                return false;
            }
        }
        return require_value(value);
    }
    static const std::string* call_frame(ReturnAddress site)
    {
        if (!site.caller) return nullptr;
        return &site.caller->call_frames[site.pc - site.caller->code.data() - 1];
    }
    std::string current_call_frame() const
    {
        const auto* frame = call_frame(host_site_);
        return frame ? *frame : std::string{};
    }
    TValue make_novalue(RuntimeProto* source, ReturnAddress link)
    {
        auto* memory = scratch_.allocate(sizeof(NoValueInfo), alignof(NoValueInfo));
        TValue value{};
        value.tt_ = TagNoValue;
        value.value_.no_value = new (memory) NoValueInfo{source, call_frame(link)};
        return value;
    }
    static void convert_declared_value(TValue& value, Conversion type)
    {
        if (ttisnovalue(value) || ttisnil(value)) return;
        if (type == Conversion::Integer && (ttisfloat(value) || value.tt_ == TagTrue || value.tt_ == TagFalse))
            value = make_integer(integer(value));
        else if (type == Conversion::Float && ttisinteger(value)) value = make_number(static_cast<double>(value.value_.i));
        else if (type == Conversion::Boolean) value = make_boolean(!cifa_test_false(value));
    }
    bool length(TValue& dst, const TValue& value)
    {
        if (ttistable(value)) dst = make_integer(value.value_.table->size());
        else if (ttisstring(value)) dst = make_integer(value.value_.str->length);
        else {
            if (!require_value(value)) return false;
            set_error("function 'size' requires a string, array, or map");
            return false;
        }
        return true;
    }
    static int builtin_type(BytecodeVm& vm, StkId func)
    {
        const TValue& value = (func + 1)->val;
        if (ttisinteger(value) || (ttisnil(value) && value.value_.i == 1)) func->val = vm.string_value("int");
        else if (ttisfloat(value) || (ttisnil(value) && value.value_.i == 2)) func->val = vm.string_value("double");
        else if (value.tt_ == TagTrue || value.tt_ == TagFalse) func->val = vm.string_value("bool");
        else if (ttisstring(value)) func->val = vm.string_value("string");
        else if (ttistable(value)) {
            const TValue* type = vm.getslot(*value.value_.table, vm.string_value("__cifa_struct_type"));
            func->val = type && ttisstring(*type) ? vm.string_value(string_copy(type->value_.str))
                : vm.string_value(value.value_.table->fields ? "map" : "array");
        }
        else if (ttisnovalue(value)) func->val = vm.string_value("NoValue");
        else func->val = vm.string_value("null");
        return 1;
    }
    static int builtin_table_contains(BytecodeVm& vm, StkId func)
    {
        const TValue& receiver = func[1].val;
        if (!ttistable(receiver)) { vm.set_error("contains() requires an array or map"); return 0; }
        if (vm.host_top_ - func < 3) { func->val = make_boolean(false); return 1; }
        const TValue& needle = func[2].val;
        const Table& table = *receiver.value_.table;
        const bool found = table.fields
            ? ttisstring(needle) && table.fields->contains(string_view(needle.value_.str))
            : std::any_of(table.array.begin(), table.array.end(), [&](const auto& item) { return equalobj(item, needle); });
        func->val = make_boolean(found);
        return 1;
    }
    static int builtin_table_clear(BytecodeVm& vm, StkId func)
    {
        const TValue& receiver = func[1].val;
        if (!ttistable(receiver)) { vm.set_error("clear() requires an array or map"); return 0; }
        Table& table = *receiver.value_.table;
        if (table.fields) table.fields->clear();
        else table.array.clear();
        func->val = make_integer(0);
        return 1;
    }
    static int builtin_table_erase(BytecodeVm& vm, StkId func)
    {
        const TValue& receiver = func[1].val;
        if (!ttistable(receiver)) { vm.set_error("erase() requires an array or map"); return 0; }
        Table& table = *receiver.value_.table;
        if (vm.host_top_ - func >= 3) {
            const TValue& key = func[2].val;
            if (table.fields) {
                if (ttisstring(key)) table.fields->erase(string_view(key.value_.str));
            } else if (ttisinteger(key) && static_cast<std::uint64_t>(key.value_.i) < table.array.size()) {
                table.array.erase(table.array.begin() + key.value_.i);
            }
        }
        func->val = make_integer(table.size());
        return 1;
    }
    static int builtin_table_insert(BytecodeVm& vm, StkId func)
    {
        const TValue& receiver = func[1].val;
        if (!ttistable(receiver) || receiver.value_.table->fields) { vm.set_error("insert() requires an array"); return 0; }
        auto& array = receiver.value_.table->array;
        if (vm.host_top_ - func >= 4) {
            const auto index = std::min(array_index(func[2].val), array.size());
            receiver.value_.table->nested |= ttistable(func[3].val);
            array.insert(array.begin() + index, func[3].val);
        }
        func->val = make_integer(array.size());
        return 1;
    }
    static int builtin_table_remove(BytecodeVm& vm, StkId func)
    {
        const TValue& receiver = func[1].val;
        if (!ttistable(receiver) || receiver.value_.table->fields) { vm.set_error("remove() requires an array"); return 0; }
        auto& array = receiver.value_.table->array;
        if (vm.host_top_ - func < 3) { func->val = make_nil(); return 1; }
        const TValue& position = func[2].val;
        if (!ttisinteger(position) || position.value_.i <= 0 || static_cast<std::size_t>(position.value_.i) > array.size()) {
            func->val = make_nil();
            return 1;
        }
        const auto at = array.begin() + (position.value_.i - 1);
        func->val = *at;
        array.erase(at);
        return 1;
    }
    static int builtin_table_resize(BytecodeVm& vm, StkId func)
    {
        const TValue& receiver = func[1].val;
        if (!ttistable(receiver) || receiver.value_.table->fields) { vm.set_error("resize() requires an array"); return 0; }
        auto& array = receiver.value_.table->array;
        if (vm.host_top_ - func >= 3) array.resize(array_index(func[2].val));
        func->val = make_integer(array.size());
        return 1;
    }
    static int builtin_table_reserve(BytecodeVm& vm, StkId func)
    {
        const TValue& receiver = func[1].val;
        if (!ttistable(receiver) || receiver.value_.table->fields) { vm.set_error("reserve() requires an array"); return 0; }
        auto& array = receiver.value_.table->array;
        if (vm.host_top_ - func >= 3) array.reserve(array_index(func[2].val));
        func->val = make_integer(array.size());
        return 1;
    }
    static int builtin_table_keys(BytecodeVm& vm, StkId func)
    {
        const TValue& receiver = func[1].val;
        if (!ttistable(receiver) || !receiver.value_.table->fields) { vm.set_error("keys() requires a map"); return 0; }
        const auto& fields = *receiver.value_.table->fields;
        TValue result = vm.new_table(fields.size());
        for (const auto& [key, item] : fields) result.value_.table->array.push_back(vm.string_value(key));
        func->val = result;
        return 1;
    }
    // The simple, unadorned format fields can be written straight from VM
    // registers. Leave format specifications and other types to Cifa::format.
    bool simple_format(StkId func, std::ptrdiff_t count)
    {
        if (count < 1 || !ttisstring(func[1].val)) return false;
        for (std::ptrdiff_t i = 2; i <= count; ++i)
            if (ttisnil(func[i].val) || ttisnovalue(func[i].val)) return false;
        const auto fmt = string_view(func[1].val.value_.str);
        text_buffer_.clear();
        std::size_t automatic = 0;
        for (std::size_t pos = 0; pos < fmt.size();) {
            const char ch = fmt[pos++];
            if ((ch == '{' || ch == '}') && pos < fmt.size() && fmt[pos] == ch) {
                text_buffer_ += ch;
                ++pos;
                continue;
            }
            if (ch != '{') { text_buffer_ += ch; continue; }
            std::size_t index;
            if (pos < fmt.size() && fmt[pos] == '}') index = automatic++;
            else {
                const auto field = std::from_chars(fmt.data() + pos, fmt.data() + fmt.size(), index);
                if (field.ec != std::errc{}) return false;
                pos = field.ptr - fmt.data();
            }
            if (pos == fmt.size() || fmt[pos++] != '}') return false;
            if (index >= static_cast<std::size_t>(count - 1)) continue;
            const TValue& arg = func[index + 2].val;
            if (ttisstring(arg)) text_buffer_ += string_view(arg.value_.str);
            else if (ttisinteger(arg)) {
                char number[24];
                auto end = std::to_chars(number, number + sizeof(number), arg.value_.i).ptr;
                text_buffer_.append(number, end);
            } else if (arg.tt_ == TagTrue || arg.tt_ == TagFalse)
                text_buffer_ += arg.tt_ == TagTrue ? "true" : "false";
            else return false;
        }
        func->val = string_value(text_buffer_);
        return true;
    }
    static int invoke_host(BytecodeVm& vm, StkId func)
    {
        const auto* handle = func->val.value_.closure;
        if (!handle || !handle->function) {
            vm.set_error("bytecode VM host function handle is invalid");
            return 0;
        }
        const std::ptrdiff_t count = vm.host_top_ - func - 1;
        const auto& type = handle->function->target_type();
        if (count == 1 && type == handle->owner->builtin_type_)
        {
            return builtin_type(vm, func);
        }
        if (count == 1 && type == handle->owner->builtin_to_string_ && !ttisnovalue(func[1].val)
            && !ttisnil(func[1].val) && !ttistable(func[1].val))
        {
            func->val = vm.string_value(vm.tostring(func[1].val));
            return 1;
        }
        if (type == handle->owner->builtin_format_ && vm.simple_format(func, count))
        {
            return 1;
        }
        ObjectVector arguments;
        arguments.reserve(static_cast<std::size_t>(std::max<std::ptrdiff_t>(count, 0)));
        for (std::ptrdiff_t index = 0; index < count; ++index) {
            const TValue& argument = (func + 1 + index)->val;
            if (!vm.require_value(argument)) {
                const std::string frame = vm.current_call_frame();
                if (!frame.empty() && vm.error_.find(frame) == std::string::npos)
                    vm.error_ += "\nCall Stack (most recent call first):\n  at " + frame;
                else vm.error_ += "\nCall Stack (most recent call first):\n";
                return 0;
            }
            arguments.push_back(vm.object_from_value(argument));
        }
        static const std::unordered_set<std::string> numeric_functions = {
            "abs", "sqrt", "cbrt", "exp", "exp2", "log", "log10", "log2", "sin", "cos", "tan",
            "asin", "acos", "atan", "sinh", "cosh", "tanh", "ceil", "floor", "round", "trunc",
            "pow", "hypot", "atan2", "fmod", "remainder", "copysign", "fdim", "fmax", "fmin"
        };
        if (numeric_functions.contains(*handle->name)) {
            for (const Object& argument : arguments) {
                if (!argument.isNumber()) {
                    vm.set_error("type conversion failed");
                    vm.append_script_call_stack();
                    return 0;
                }
            }
        }
        vm.sync_globals(*handle->owner);
        Object result = (*handle->function)(arguments);
        if (handle->owner->Cifa::has_runtime_error())
        {
            vm.set_error(handle->owner->Cifa::get_runtime_error());
            vm.append_script_call_stack();
            return 0;
        }
        vm.import_globals(*handle->owner);
        if (handle->owner->is_exit_requested()) vm.exit_requested_ = true;
        func->val = vm.value_from_object(result);
        return 1;
    }
    static std::int64_t wrap_add(std::int64_t x, std::int64_t y)
    {
        return static_cast<std::int64_t>(static_cast<std::uint64_t>(x) + y);
    }
    static std::int64_t wrap_sub(std::int64_t x, std::int64_t y)
    {
        return static_cast<std::int64_t>(static_cast<std::uint64_t>(x) - y);
    }
    static std::int64_t wrap_mul(std::int64_t x, std::int64_t y)
    {
        return static_cast<std::int64_t>(static_cast<std::uint64_t>(x) * y);
    }
    bool integer_division(TValue& dst, std::int64_t x, std::int64_t y, bool remainder)
    {
        if (!y) {
            set_error(remainder ? "integer modulo by zero" : "integer division by zero");
            return false;
        }
        if (x == std::numeric_limits<std::int64_t>::min() && y == -1) {
            if (!remainder) { set_error("integer division overflow"); return false; }
            dst = make_integer(0);
        } else dst = make_integer(remainder ? x % y : x / y);
        return true;
    }
    bool arithmetic_slow(TValue& dst, const TValue& left, const TValue& right, unsigned op)
    {
        if (!require_value(left) || !require_value(right)) return false;
        if (op == ADD && (ttisstring(left) || ttisstring(right))) {
            dst = string_value(tostring(left) + tostring(right));
            return true;
        }
        if (op == IDIV || (!ttisfloat(left) && !ttisfloat(right))) {
            const auto x = integer(left), y = integer(right);
            if (op == ADD) dst = make_integer(wrap_add(x, y));
            else if (op == SUB) dst = make_integer(wrap_sub(x, y));
            else if (op == MUL) dst = make_integer(wrap_mul(x, y));
            else return integer_division(dst, x, y, op == MOD);
        } else {
            const double x = number(left), y = number(right);
            if (op == ADD) dst = make_number(x + y);
            else if (op == SUB) dst = make_number(x - y);
            else if (op == MUL) dst = make_number(x * y);
            else if (op == MOD) { set_error("operator % requires integer operands"); return false; }
            else dst = make_number(x / y);
        }
        return true;
    }
    // The preceding operation has already committed its result. Consume
    // a dependent addition only for integer inputs, preserving both writes
    // even when one of the registers is also used in a later instruction.
    static void try_add(StkId base, const std::uint32_t*& pc)
    {
        const auto ins = *pc;
        const auto& x = base[arg_b(ins)].val;
        const auto& y = base[arg_c(ins)].val;
        if (ttisinteger(x) && ttisinteger(y)) {
            base[arg_a(ins)].val = make_integer(wrap_add(x.value_.i, y.value_.i));
            ++pc;
        }
    }
    // Execute only entire, side-effect-free reductions and contiguous array
    // operations. All guards precede writes, so a miss resumes at the first
    // ordinary body instruction without replaying any effects.
    static bool run_bulk_loop(StkId base, std::uint32_t prep, const std::uint32_t* body)
    {
        const unsigned i = arg_a(prep), limit = arg_b(prep);
        if (i == limit) return false;
        auto& index = base[i].val;
        const auto& bound = base[limit].val;
        const bool down = arg_k(prep);
        if (!ttisinteger(index) || !ttisinteger(bound)) {
            // +/-1 is exact on this interval. Fractional bounds, nonintegral
            // induction variables and non-finite inputs use the ordinary loop.
            constexpr double exact = 9007199254740991.0;
            const auto integral = [](const TValue& value) {
                return ttisnumber(value) && std::abs(number(value)) <= exact
                    && std::trunc(number(value)) == number(value);
            };
            if (!integral(index) || !integral(bound)) return false;
        }
        const auto first = integer(index), last = integer(bound);
        if (down && last == std::numeric_limits<std::int64_t>::min()) return false;
        const auto stop = down ? last - 1 : last;
        const std::uint64_t count = down ? static_cast<std::uint64_t>(first) - stop
                                         : static_cast<std::uint64_t>(stop) - first;
        const auto kind = arg_c(prep);
        if (kind == Reduce || kind == ConditionalReduce) {
            const auto update = body[kind == ConditionalReduce ? 2 : 0];
            const unsigned dst = arg_a(update);
            auto& sum = base[dst].val;
            if (dst == i || dst == limit || !ttisnumber(sum)) return false;
            bool take = true;
            if (kind == ConditionalReduce) {
                const unsigned a = arg_a(*body), b = arg_b(*body);
                if (a == i || b == i || a == dst || b == dst) return false;
                const auto& x = base[a].val;
                const auto& y = base[b].val;
                if (!ttisinteger(x) || !ttisinteger(y)) return false;
                const bool test = opcode(*body) == LT ? x.value_.i < y.value_.i
                    : opcode(*body) == LE ? x.value_.i <= y.value_.i : x.value_.i == y.value_.i;
                take = test != arg_k(*body);
            }
            if (take) {
                const bool immediate = opcode(update) == ADDI;
                const bool induction = !immediate && arg_c(update) == i;
                if (!immediate && arg_c(update) == dst) return false;
                const auto term = immediate ? make_integer(arg_sc(update)) : base[arg_c(update)].val;
                if (!ttisnumber(term)) return false;
                if (ttisinteger(sum) && ttisinteger(term)) {
                    // Cifa integer arithmetic wraps. Halve the even factor
                    // before multiplying, including across signed wraparound.
                    std::uint64_t delta = count * term.value_.i;
                    if (induction) {
                        const auto triangle = (count & 1) ? count * ((count - 1) / 2) : (count / 2) * (count - 1);
                        delta += down ? -triangle : triangle;
                    }
                    sum.value_.i = static_cast<std::int64_t>(sum.value_.i + (opcode(update) == SUB ? -delta : delta));
                } else {
                    if (induction) return false;
                    // Preserve each rounding step of a floating-point sum.
                    double value = number(sum);
                    const double delta = opcode(update) == SUB ? -number(term) : number(term);
                    for (std::uint64_t n = 0; n < count; ++n) value += delta;
                    sum = make_number(value);
                }
            }
        } else if (kind == ArraySum || kind == InnerProduct) {
            const auto low = down ? last : first;
            if (!ttisinteger(index) || low < 0) return false;
            const auto range = [&](std::uint32_t ins) -> const TValue* {
                const auto& src = base[arg_b(ins)].val;
                if (!ttistable(src) || src.value_.table->fields) return nullptr;
                const auto& array = src.value_.table->array;
                if (static_cast<std::uint64_t>(low) + count > array.size()) return nullptr;
                return array.data() + low;
            };
            const auto* x = range(body[0]);
            const auto* y = kind == InnerProduct ? range(body[1]) : nullptr;
            if (!x || (kind == InnerProduct && !y)) return false;
            const auto update = body[kind == InnerProduct ? 3 : 1];
            const auto dst = arg_a(update);
            auto& sum = base[dst].val;
            if (dst == i || dst == limit || !ttisinteger(sum)) return false;
            // Integer reductions are associative modulo 2^64. Speculate into
            // a private accumulator so even a late type miss can start over.
            std::uint64_t delta = 0;
            if (y) {
                for (std::uint64_t n = 0; n < count; ++n) {
                    if (!ttisinteger(x[n]) || !ttisinteger(y[n])) return false;
                    delta += static_cast<std::uint64_t>(x[n].value_.i) * y[n].value_.i;
                }
            } else {
                for (std::uint64_t n = 0; n < count; ++n) {
                    if (!ttisinteger(x[n])) return false;
                    delta += x[n].value_.i;
                }
            }
            sum.value_.i = static_cast<std::int64_t>(sum.value_.i + (opcode(update) == SUB ? -delta : delta));
        } else if (kind == CopyRange || kind == AppendRange) {
            const auto push = body[kind == CopyRange ? 1 : 0];
            const auto& receiver = base[arg_b(push)].val;
            if (!ttistable(receiver)) return false;
            auto& dst = *receiver.value_.table;
            if (dst.fields || count > dst.array.capacity() - dst.array.size()) return false;
            if (kind == CopyRange) {
                const auto& source = base[arg_b(*body)].val;
                if (arg_c(*body) != i || !ttisinteger(index) || !ttistable(source)) return false;
                const auto& src = *source.value_.table;
                const auto low = down ? last : first;
                if (&src == &dst || src.fields || src.nested || low < 0 || static_cast<std::uint64_t>(low) + count > src.array.size())
                    return false;
                const auto begin = src.array.begin() + low;
                const auto end = begin + count;
                if (down) dst.array.insert(dst.array.end(), std::make_reverse_iterator(end), std::make_reverse_iterator(begin));
                else dst.array.insert(dst.array.end(), begin, end);
                setobj(base[arg_a(*body)].val, dst.array.back());
            } else {
                const unsigned input = arg_c(push);
                auto& current = base[input].val;
                if (input == i || input == limit || !ttisinteger(current)) return false;
                auto value = current.value_.i;
                const auto start = dst.array.size();
                dst.array.resize(start + count);
                auto* out = dst.array.data() + start;
                for (std::uint64_t n = 0; n < count; ++n) {
                    out[n] = make_integer(value);
                    value = wrap_add(value, arg_sc(body[1]));
                }
                current = make_integer(value);
            }
            base[arg_a(push)].val = make_integer(dst.array.size());
        } else if (kind != Empty) return false;
        index = ttisinteger(index) ? make_integer(stop) : make_number(static_cast<double>(stop));
        return true;
    }

    TValue execute(RuntimeProto& root)
    {
        auto* proto = &root;
        const auto* pc = proto->code.data();
        auto* base = stack_ + 1;
        const auto* k = proto->k.data();
        for (;;) {
            // Only compiler-produced code reaches this loop. Each body ends
            // with RETURN0 and every jump is patched before freezing it.
            assert(pc >= proto->code.data() && pc < proto->code.data() + proto->code.size());
            const std::uint32_t instruction = *pc++;
            const unsigned op = opcode(instruction);
#if defined(CIFA_LUA_OPCODE_PROFILE)
            ++opcode_counts_[op];
#endif
            switch (op) {
            case MOVE: setobj(base[arg_a(instruction)].val, base[arg_b(instruction)].val); break;
            case COPY: {
                const auto& value = base[arg_b(instruction)].val;
                base[arg_a(instruction)].val = ttistable(value) ? copy_table(*value.value_.table) : value;
                break;
            }
            case LOADI: base[arg_a(instruction)].val = make_integer(static_cast<int>(arg_bx(instruction)) - 65535); break;
            case LOADK: setobj(base[arg_a(instruction)].val, k[arg_bx(instruction)]); break;
            case LOADNIL: {
                auto& dst = base[arg_a(instruction)].val;
                dst = make_nil();
                dst.value_.i = arg_b(instruction); // type() may inspect an uninitialized declaration.
                break;
            }
            case GETGLOBAL: setobj(base[arg_a(instruction)].val, *proto->globals[arg_bx(instruction)]); break;
            case SETGLOBAL: setobj(*proto->globals[arg_bx(instruction)], base[arg_a(instruction)].val); break;
            case GETVALUE:
            case GETINDEX: {
                const auto& array = base[arg_b(instruction)].val;
                const auto& index = base[arg_c(instruction)].val;
                auto& result = base[arg_a(instruction)].val;
                if (ttistable(array) && ttisinteger(index)
                    && static_cast<std::uint64_t>(index.value_.i) < array.value_.table->array.size()) {
                    setobj(result, array.value_.table->array[index.value_.i]);
                } else {
                    if (!require_value(index)) return make_nil();
                    result = get_table(array, index);
                    if (!error_.empty()) return make_nil();
                }
                if (op == GETVALUE && ttistable(result)) result = copy_table(*result.value_.table);
                if (arg_k(instruction)) try_add(base, pc);
                break;
            }
            case GETTABLE: {
                const auto& receiver = base[arg_b(instruction)].val;
                const auto& key = base[arg_c(instruction)].val;
                auto value = get_table(receiver, key);
                if (!error_.empty()) return make_nil();
                if (ttisnil(value) && proto->create_table_reads[pc - proto->code.data() - 1]) {
                    value = new_table();
                    set_table(receiver, key, value);
                }
                base[arg_a(instruction)].val = value;
                break;
            }
            case GETI:
            case GETFIELD: {
                const auto& receiver = base[arg_b(instruction)].val;
                const auto key = op == GETI ? make_integer(arg_c(instruction)) : k[arg_c(instruction)];
                base[arg_a(instruction)].val = get_table(receiver, key);
                if (!error_.empty()) return make_nil();
                break;
            }
            case SETTABLE:
                set_table(base[arg_a(instruction)].val, base[arg_b(instruction)].val, base[arg_c(instruction)].val);
                if (!error_.empty()) return make_nil();
                break;
            case SETI:
            case SETFIELD:
                set_table(base[arg_a(instruction)].val, op == SETI ? make_integer(arg_b(instruction)) : k[arg_b(instruction)],
                    base[arg_c(instruction)].val);
                if (!error_.empty()) return make_nil();
                break;
            case LOADARRAY: {
                const auto size = arg_ax(*pc++);
                const auto value = new_table(size);
                const auto* first = k + arg_bx(instruction);
                value.value_.table->array.assign(first, first + size);
                base[arg_a(instruction)].val = value;
                break;
            }
            case NEWTABLE: {
                base[arg_a(instruction)].val = new_table(arg_bx(instruction));
                break;
            }
            case APPEND: {
                const auto& receiver = base[arg_b(instruction)].val;
                if (!ttistable(receiver) || receiver.value_.table->fields) {
                    set_error("push_back() requires an array");
                    return make_nil();
                }
                auto& array = receiver.value_.table->array;
                const auto& item = base[arg_c(instruction)].val;
                if (ttistable(item)) {
                    const auto copy = copy_table(*item.value_.table);
                    receiver.value_.table->nested = true;
                    array.push_back(copy);
                } else array.push_back(item);
                base[arg_a(instruction)].val = make_integer(array.size());
                break;
            }
            case RESERVE:
            case POPBACK: {
                const auto& receiver = base[arg_b(instruction)].val;
                if (!ttistable(receiver) || receiver.value_.table->fields) {
                    set_error(op == RESERVE ? "reserve() requires an array" : "pop_back() requires an array");
                    return make_nil();
                }
                auto& array = receiver.value_.table->array;
                if (op == RESERVE) array.reserve(array_index(base[arg_c(instruction)].val));
                else if (!array.empty()) array.pop_back();
                base[arg_a(instruction)].val = make_integer(array.size());
                break;
            }
            case LEN: {
                const auto& value = base[arg_b(instruction)].val;
                if (!length(base[arg_a(instruction)].val, value)) return make_nil();
                break;
            }
            case CONCAT: {
                const unsigned a = arg_a(instruction);
                text_buffer_.clear();
                for (unsigned index = 0; index < arg_b(instruction); ++index) {
                    const auto& part = base[a + index].val;
                    if (ttisstring(part)) text_buffer_ += string_view(part.value_.str);
                    else text_buffer_ += tostring(part);
                }
                base[a].val = string_value(text_buffer_);
                break;
            }
            case UNM: {
                const TValue& value = base[arg_b(instruction)].val;
                if (!require_value(value)) return make_nil();
                base[arg_a(instruction)].val = ttisfloat(value) ? make_number(-value.value_.n) : make_integer(wrap_sub(0, integer(value)));
                break;
            }
            case BNOT: base[arg_a(instruction)].val = make_integer(~integer(base[arg_b(instruction)].val)); break;
            case NOT:
                if (!require_value(base[arg_b(instruction)].val, *proto, static_cast<std::size_t>(pc - proto->code.data() - 1))) return make_nil();
                base[arg_a(instruction)].val = make_boolean(cifa_test_false(base[arg_b(instruction)].val)); break;
            case ADDI: {
                const auto& value = base[arg_b(instruction)].val;
                auto& result = base[arg_a(instruction)].val;
                if (ttisinteger(value)) result = make_integer(wrap_add(value.value_.i, arg_sc(instruction)));
                else if (ttisfloat(value)) result = make_number(value.value_.n + arg_sc(instruction));
                else {
                    if (!require_value(value)) return make_nil();
                    result = make_integer(wrap_add(integer(value), arg_sc(instruction)));
                }
                break;
            }
            case TOINT: case TOFLOAT: {
                const auto& value = base[arg_b(instruction)].val;
                if (!ttisnumber(value) && value.tt_ != TagTrue && value.tt_ != TagFalse) {
                    set_error(op == TOINT ? "cannot convert value to 'int'" : "cannot convert value to 'double'");
                    return make_nil();
                }
                base[arg_a(instruction)].val = op == TOINT ? make_integer(integer(value)) : make_number(number(value));
                break;
            }
            case MULADD: {
                const auto& left = base[arg_b(instruction)].val;
                const auto& right = arg_k(instruction) ? k[arg_c(instruction)] : base[arg_c(instruction)].val;
                auto& result = base[arg_a(instruction)].val;
                if (ttisinteger(left) && ttisinteger(right)) {
                    result = make_integer(wrap_mul(left.value_.i, right.value_.i));
                    try_add(base, pc);
                } else if (!arithmetic_slow(result, left, right, MUL)) return make_nil();
                break;
            }
            case DIVREM:
            case FLOORDIV: {
                const auto& left = base[arg_b(instruction)].val;
                const auto& right = op == FLOORDIV && arg_k(instruction) ? k[arg_c(instruction)] : base[arg_c(instruction)].val;
                auto& result = base[arg_a(instruction)].val;
                if (ttisinteger(left) && ttisinteger(right)) {
                    const auto x = left.value_.i, y = right.value_.i;
                    if (!integer_division(result, x, y, false)) return make_nil();
                    if (op == DIVREM) {
                        base[arg_a(*pc)].val = make_integer(x % y);
                        ++pc;
                    }
                } else if (op == FLOORDIV && ttisnumber(left) && ttisnumber(right)) {
                    const double quotient = number(left) / number(right);
                    result = make_number(quotient);
                    const auto& function = *proto->globals[arg_c(*pc)];
                    if (ttiscclosure(function) && function.value_.closure == builtin_floor_) {
                        const double rounded = std::floor(quotient);
                        base[arg_a(*pc)].val = make_number(rounded);
                        base[arg_a(pc[1])].val = make_integer(integer(make_number(rounded)));
                        pc += 2;
                    }
                } else if (!arithmetic_slow(result, left, right, op == DIVREM && arg_k(instruction) ? IDIV : DIV))
                    return make_nil();
                break;
            }
            case ADD: case ADDK:
            case SUB: case SUBK:
            case MUL: case MULK:
            case MOD: case MODK:
            case DIV: case DIVK:
            case IDIV: case IDIVK: {
                const auto& left = base[arg_b(instruction)].val;
                const auto& right = op <= IDIVK ? k[arg_c(instruction)] : base[arg_c(instruction)].val;
                auto& result = base[arg_a(instruction)].val;
                const auto arithmetic = op <= IDIVK ? op + (ADD - ADDK) : op;
                if (ttisinteger(left) && ttisinteger(right)) {
                    const auto x = left.value_.i, y = right.value_.i;
                    switch (arithmetic) {
                    case ADD: result = make_integer(wrap_add(x, y)); break;
                    case SUB: result = make_integer(wrap_sub(x, y)); break;
                    case MUL: result = make_integer(wrap_mul(x, y)); break;
                    default:
                        if (!integer_division(result, x, y, arithmetic == MOD)) return make_nil();
                        break;
                    }
                } else {
                    if (!arithmetic_slow(result, left, right, arithmetic)) return make_nil();
                    if (arg_k(instruction)) {
                        if (!ttisnumber(result)) { set_error("cannot convert value to 'int'"); return make_nil(); }
                        result = make_integer(integer(result));
                    }
                }
                break;
            }
            case BAND: base[arg_a(instruction)].val = make_integer(integer(base[arg_b(instruction)].val) & integer(base[arg_c(instruction)].val)); break;
            case BOR: base[arg_a(instruction)].val = make_integer(integer(base[arg_b(instruction)].val) | integer(base[arg_c(instruction)].val)); break;
            case BXOR: base[arg_a(instruction)].val = make_integer(integer(base[arg_b(instruction)].val) ^ integer(base[arg_c(instruction)].val)); break;
            case SHL:
            case SHR: {
                const auto& x = base[arg_b(instruction)].val;
                const auto& y = base[arg_c(instruction)].val;
                if (!require_value(x) || !require_value(y)) return make_nil();
                if (ttisfloat(x) || ttisfloat(y)) {
                    set_error(op == SHL ? "operator << requires integer operands" : "operator >> requires integer operands");
                    return make_nil();
                }
                const auto amount = integer(y);
                if (amount < 0 || amount >= 64) {
                    set_error(op == SHL ? "left shift count is out of range" : "right shift count is out of range");
                    return make_nil();
                }
                const auto value = integer(x);
                base[arg_a(instruction)].val = make_integer(op == SHL
                    ? static_cast<std::int64_t>(static_cast<std::uint64_t>(value) << amount) : value >> amount);
                break;
            }
            case JMP: pc += arg_sj(instruction); break;
            case FORPREP:
            case FORLOOP: {
                auto& index = base[arg_a(instruction)].val;
                const auto& bound = base[arg_b(instruction)].val;
                const bool descending = arg_k(instruction);
                if (op == FORLOOP) {
                    if (ttisinteger(index)) index.value_.i = static_cast<std::int64_t>(
                        static_cast<std::uint64_t>(index.value_.i) + (descending ? -1 : 1));
                    else if (ttisfloat(index)) index.value_.n += descending ? -1.0 : 1.0;
                    else { set_error("numeric loop requires a number"); return make_nil(); }
                }
                bool enter;
                if (ttisinteger(index) && ttisinteger(bound))
                    enter = descending ? index.value_.i >= bound.value_.i : index.value_.i < bound.value_.i;
                else {
                    if (!require_value(index) || !require_value(bound)) return make_nil();
                    enter = descending ? number(index) >= number(bound) : number(index) < number(bound);
                }
                if (op == FORPREP && enter && arg_c(instruction) != Generic
                    && run_bulk_loop(base, instruction, pc + 1)) enter = false;
                pc += (enter == (op == FORLOOP)) ? arg_sj(*pc) + 1 : 1;
                break;
            }
            case EQ: if (equalobj(base[arg_a(instruction)].val, base[arg_b(instruction)].val) != arg_k(instruction)) ++pc; else pc += arg_sj(*pc) + 1; break;
            case EQI: {
                const auto& v = base[arg_a(instruction)].val;
                const bool test = ttisfloat(v) ? v.value_.n == arg_sb(instruction) : integer(v) == arg_sb(instruction);
                pc += test != arg_k(instruction) ? 1 : arg_sj(*pc) + 1;
                break;
            }
            case LT: case LE: case LTK: case LEK: {
                const auto& x = base[arg_a(instruction)].val;
                const auto& y = op == LTK || op == LEK ? k[arg_b(instruction)] : base[arg_b(instruction)].val;
                const bool strict = op == LT || op == LTK;
                bool test;
                if (ttisinteger(x) && ttisinteger(y))
                    test = strict ? x.value_.i < y.value_.i : x.value_.i <= y.value_.i;
                else if (ttisstring(x) && ttisstring(y))
                    test = strict ? string_view(x.value_.str) < string_view(y.value_.str)
                                  : string_view(x.value_.str) <= string_view(y.value_.str);
                else test = strict ? number(x) < number(y) : number(x) <= number(y);
                test = test != arg_k(instruction);
                if (arg_c(instruction) == 1) {
                    auto& dst = base[arg_a(pc[1])].val;
                    if (ttisinteger(dst)) {
                        // A data-dependent predicate needn't become a branch.
                        const int delta = -static_cast<int>(test) & arg_sc(pc[1]);
                        dst.value_.i = wrap_add(dst.value_.i, delta);
                        pc += 2;
                        break;
                    }
                } else if (arg_c(instruction) == 2 && test) {
                    const auto read = pc[1];
                    const auto& array = base[arg_b(read)].val;
                    if (ttistable(array) && ttisinteger(x)
                        && static_cast<std::uint64_t>(x.value_.i) < array.value_.table->array.size()) {
                        const auto& item = array.value_.table->array[x.value_.i];
                        auto& dst = base[arg_a(read)].val;
                        if (opcode(read) == GETVALUE && ttistable(item)) dst = copy_table(*item.value_.table);
                        else setobj(dst, item);
                        pc += 2;
                        break;
                    }
                }
                pc += test ? 1 : arg_sj(*pc) + 1;
                break;
            }
            case LTI: if ((number(base[arg_a(instruction)].val) < arg_sb(instruction)) != arg_k(instruction)) ++pc; else pc += arg_sj(*pc) + 1; break;
            case LEI: if ((number(base[arg_a(instruction)].val) <= arg_sb(instruction)) != arg_k(instruction)) ++pc; else pc += arg_sj(*pc) + 1; break;
            case TEST:
                if (!require_value(base[arg_a(instruction)].val)) return make_nil();
                if ((!cifa_test_false(base[arg_a(instruction)].val)) != !arg_k(instruction)) ++pc; else pc += arg_sj(*pc) + 1; break;
            case CALLSCRIPT: {
                auto* callee = &root.children[arg_bx(instruction)];
                const auto start = static_cast<std::size_t>(base - stack_) + arg_a(instruction) + 1;
                const auto needed = start + callee->maxstacksize;
                if (needed > stack_size_) grow_stack(needed);
                base = stack_ + start;
                base[-1].link = {proto, pc};
                proto = callee;
                k = callee->k.data();
                pc = callee->code.data();
                for (std::size_t i = 0; i < callee->parameter_types.size(); ++i)
                    convert_declared_value(base[i].val, callee->parameter_types[i]);
                break;
            }
            case CALLGLOBAL1:
            case CALL: {
                const unsigned a = arg_a(instruction);
                unsigned b = arg_b(instruction);
                if (op == CALLGLOBAL1) {
                    const auto& function = *proto->globals[arg_c(instruction)];
                    const auto& input = base[b].val;
                    if (ttiscclosure(function) && function.value_.closure == builtin_floor_ && ttisnumber(input)) {
                        base[a].val = make_number(std::floor(number(input)));
                        break;
                    }
                    if (ttiscclosure(function) && function.value_.closure == builtin_size_) {
                        if (!length(base[a].val, input)) return make_nil();
                        break;
                    }
                    setobj(base[a + 1].val, input);
                    setobj(base[a].val, function);
                    b = 2;
                }
                const auto& message = proto->call_errors[pc - proto->code.data() - 1];
                if (!message.empty()) { set_error(message); return make_nil(); }
                auto* func = base + a;
                if (!ttiscclosure(func->val)) { set_error("attempt to call a non-function value"); return make_nil(); }
                host_base_ = base;
                host_top_ = func + b;
                host_site_ = {proto, pc};
                if (func->val.value_.closure->f(*this, func) != 1) {
                    set_error("host function failed");
                    return make_nil();
                }
                if (exit_requested_ || !error_.empty()) return make_nil();
                break;
            }
            case RETURN0: case RETURN1: {
                const auto link = base[-1].link;
                auto result = op == RETURN0 ? make_novalue(proto, link) : base[arg_a(instruction)].val;
                if (proto->return_type != Conversion::None) convert_declared_value(result, proto->return_type);
                if (!link.caller) return result;
                base[-1].val = result;
                pc = link.pc;
                proto = link.caller;
                k = proto->k.data();
                base -= arg_a(pc[-1]) + 1;
                break;
            }
            default: set_error("bytecode VM encountered an unsupported opcode"); return make_nil();
            }
        }
    }
};

struct Program {
    RuntimeProto root;
    BytecodeVm vm;

    // Retain the original instruction addresses for jump targets, source
    // locations and fallback (including a user replacement for floor).
    static void fuse_arithmetic(RuntimeProto& p)
    {
        for (std::size_t n = 0; n + 1 < p.code.size(); ++n) {
            auto& ins = p.code[n];
            const auto next = p.code[n + 1];
            const auto op = opcode(ins);
            if ((op == LT || op == LE || op == LTK || op == LEK) && next == asj(JMP, 1)
                && n + 2 < p.code.size()) {
                const auto action = p.code[n + 2];
                if (opcode(action) == ADDI && arg_a(action) == arg_b(action))
                    ins |= 1u << POS_C; // if (comparison) x += immediate
                else if ((opcode(action) == GETINDEX || opcode(action) == GETVALUE) && arg_a(ins) == arg_c(action))
                    ins |= 2u << POS_C; // if (i < limit) x = array[i]
            } else if (opcode(next) == ADD && (arg_a(ins) == arg_b(next) || arg_a(ins) == arg_c(next))
                && !arg_k(ins)) {
                if (op == GETINDEX) ins |= 1u << POS_k;
                else if (op == MUL || op == MULK)
                    ins = abc(MULADD, arg_a(ins), arg_b(ins), arg_c(ins), op == MULK);
            } else if ((op == DIV || op == IDIV) && !arg_k(ins) && opcode(next) == MOD
                && arg_b(ins) == arg_b(next) && arg_c(ins) == arg_c(next)
                && arg_a(ins) != arg_b(ins) && arg_a(ins) != arg_c(ins)) {
                ins = abc(DIVREM, arg_a(ins), arg_b(ins), arg_c(ins), op == IDIV);
            } else if ((op == DIV || op == DIVK) && !arg_k(ins) && opcode(next) == CALLGLOBAL1
                && arg_b(next) == arg_a(ins) && n + 2 < p.code.size() && opcode(p.code[n + 2]) == TOINT
                && arg_b(p.code[n + 2]) == arg_a(next)) {
                ins = abc(FLOORDIV, arg_a(ins), arg_b(ins), arg_c(ins), op == DIVK);
            }
        }
    }

    void freeze(Proto& source, RuntimeProto& target)
    {
        target.debug_name = std::move(source.debug_name);
        for (const auto& type : source.parameter_types) target.parameter_types.push_back(conversion_for(type));
        while (!target.parameter_types.empty() && target.parameter_types.back() == Conversion::None)
            target.parameter_types.pop_back();
        target.return_type = conversion_for(source.return_type);
        target.maxstacksize = static_cast<unsigned char>(source.maxstack);
        target.code = std::move(source.code);
        const auto set_messages = [&](auto& entries, auto& messages) {
            messages.resize(target.code.size());
            for (auto& [pc, message] : entries) messages.at(pc) = std::move(message);
        };
        set_messages(source.call_frames, target.call_frames);
        set_messages(source.call_errors, target.call_errors);
        set_messages(source.value_errors, target.value_errors);
        target.create_table_reads.resize(target.code.size());
        for (const auto pc : source.create_table_reads) target.create_table_reads.at(pc) = true;

        target.globals.resize(source.constants.size());
        for (const auto ins : target.code) {
            const auto op = opcode(ins);
            if (op != GETGLOBAL && op != SETGLOBAL && op != CALLGLOBAL1) continue;
            const unsigned index = op == CALLGLOBAL1 ? arg_c(ins) : arg_bx(ins);
            target.globals[index] = &vm.globals_[source.constants[index].string];
        }
        target.k.reserve(source.constants.size());
        for (const auto& constant : source.constants) {
            switch (constant.kind) {
            case Constant::Integer: target.k.push_back(make_integer(constant.integer)); break;
            case Constant::Number: target.k.push_back(make_number(constant.number)); break;
            case Constant::String: target.k.push_back(make_string_value(vm.intern(constant.string))); break;
            case Constant::Boolean: target.k.push_back(make_boolean(constant.boolean)); break;
            }
        }
        fuse_arithmetic(target);
        target.children.resize(source.children.size());
        for (std::size_t i = 0; i < source.children.size(); ++i) freeze(source.children[i], target.children[i]);
    }

    void initialize(Proto& source) { freeze(source, root); }
};

CifaBytecode::CifaBytecode() : builtin_floor_(registered_functions().at("floor").target_type()),
                               builtin_format_(registered_functions().at("format").target_type()),
                               builtin_size_(registered_functions().at("size").target_type()),
                               builtin_type_(registered_functions().at("type").target_type()),
                               builtin_to_string_(registered_functions().at("to_string").target_type())
{
}

bool CifaBytecode::compile_script(std::string script)
{
    program_.reset();
    translation_error_.clear();
    runtime_error_.clear();
    chunk_.clear();
    return compile_script_internal(std::move(script)) && emit_chunk();
}

bool CifaBytecode::compile_file(const std::string& filename)
{
    program_.reset();
    translation_error_.clear();
    runtime_error_.clear();
    chunk_.clear();
    return compile_file_internal(filename) && emit_chunk();
}

bool CifaBytecode::emit_chunk()
{
    auto proto = compile_program(chunk_, translation_error_);
    if (!proto) return false;
    auto program = std::make_shared<Program>();
    program->initialize(*proto);
    program_ = std::move(program);
    persist_compiled_script_functions();
    persist_compiled_struct_definitions();
    return true;
}

Object CifaBytecode::run(const std::string& entry_label)
{
    runtime_error_.clear();
    if (!entry_label.empty())
    {
        runtime_error_ = "named bytecode entry points are not supported by the bytecode backend";
        return Object("", "Error");
    }
    if (!valid())
    {
        runtime_error_ = translation_error_.empty() ? "CifaBytecode has not been compiled" : translation_error_;
        return Object("", "Error");
    }
    return execute_chunk();
}

Object CifaBytecode::run_script(std::string script)
{
    return compile_script(std::move(script)) ? run() : Object("", "Error");
}

Object CifaBytecode::run_file(const std::string& filename)
{
    return compile_file(filename) ? run() : Object("", "Error");
}

Object CifaBytecode::execute_chunk()
{
    const auto program = program_;
    if (!program || program->root.code.empty()) return Object("", "Error");
    const TValue result = program->vm.run(program->root, *this);
    runtime_error_ = program->vm.error();
    if (runtime_error_.empty() && ttisnovalue(result)) {
        const auto* info = result.value_.no_value;
        const std::string name = info == nullptr || info->source == nullptr || info->source->debug_name.empty()
            ? "<unknown>" : info->source->debug_name;
        return Object::no_value(name, !info || !info->call_frame ? std::string{} : *info->call_frame);
    }
    return runtime_error_.empty() ? program->vm.object_from_value(result) : Object("", "Error");
}

} // namespace cifa
