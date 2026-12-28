#include "rc/compiler/rcif_lowering.hpp"

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rc {

namespace {

namespace rcif = format::rcif;

// ---------------------------------------------------------------------------
// Small type helpers
// ---------------------------------------------------------------------------

bool is_unsigned_capable(TypeKind kind) {
    return kind == TypeKind::Char || kind == TypeKind::Short ||
           kind == TypeKind::Int || kind == TypeKind::Long;
}

bool is_supported_scalar_type(const TypePtr& type) {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Bool:
    case TypeKind::Float:
    case TypeKind::Double:
        return !type->is_unsigned;
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
        return true;
    default:
        return false;
    }
}

bool is_supported_return_type(const TypePtr& type) {
    if (!type) return false;
    if (type->kind == TypeKind::Void) {
        return !type->is_unsigned && !type->is_const;
    }
    return is_supported_scalar_type(type);
}

bool is_numeric_scalar(const TypePtr& type) {
    if (!is_supported_scalar_type(type)) return false;
    return type->kind != TypeKind::Bool;
}

bool is_integral_scalar(const TypePtr& type) {
    if (!is_supported_scalar_type(type)) return false;
    switch (type->kind) {
    case TypeKind::Bool:
    case TypeKind::Float:
    case TypeKind::Double:
        return false;
    default:
        return true;
    }
}

std::string describe_type(const TypePtr& type) {
    if (!type) return "<missing type>";
    std::string text;
    if (type->is_const) text += "const ";
    if (type->is_unsigned) text += "unsigned ";
    switch (type->kind) {
    case TypeKind::Void: text += "void"; break;
    case TypeKind::Bool: text += "bool"; break;
    case TypeKind::Char: text += "char"; break;
    case TypeKind::Short: text += "short"; break;
    case TypeKind::Int: text += "int"; break;
    case TypeKind::Long: text += "long"; break;
    case TypeKind::Float: text += "float"; break;
    case TypeKind::Double: text += "double"; break;
    case TypeKind::Pointer:
        text += "pointer to " + describe_type(type->element);
        break;
    case TypeKind::Reference:
        text += type->is_rvalue ? "rvalue reference to " : "reference to ";
        text += describe_type(type->element);
        break;
    case TypeKind::Array:
        text += "array of " + describe_type(type->element);
        break;
    case TypeKind::Struct:
        text += "struct " + type->name;
        break;
    case TypeKind::Enum:
        text += "enum " + type->name;
        break;
    case TypeKind::Nominal:
        text += "nominal type " + type->name;
        break;
    case TypeKind::Named:
        text += "named type " + type->name;
        break;
    case TypeKind::Function:
        text += "function type";
        break;
    case TypeKind::Auto:
        text += "auto";
        break;
    case TypeKind::Null:
        text += "null";
        break;
    }
    return text;
}

// A deterministic signature key matching the checker's same_signature_type for
// the supported scalar block: scalar const qualification is not part of the
// signature, while pointer/reference const qualification is.
std::string signature_type_key(const TypePtr& type) {
    if (!type) return "<null>";
    switch (type->kind) {
    case TypeKind::Void: return "V";
    case TypeKind::Bool: return "B";
    case TypeKind::Char: return type->is_unsigned ? "Uc" : "Sc";
    case TypeKind::Short: return type->is_unsigned ? "Us" : "Ss";
    case TypeKind::Int: return type->is_unsigned ? "Ui" : "Si";
    case TypeKind::Long: return type->is_unsigned ? "Ul" : "Sl";
    case TypeKind::Float: return "F";
    case TypeKind::Double: return "D";
    case TypeKind::Pointer:
        return std::string("P") +
               ((type->element && type->element->is_const) ? "c" : "n") + "(" +
               signature_type_key(type->element) + ")";
    case TypeKind::Reference:
        return std::string("R") + (type->is_rvalue ? "r" : "l") +
               ((type->element && type->element->is_const) ? "c" : "n") + "(" +
               signature_type_key(type->element) + ")";
    case TypeKind::Array:
        return "A" + std::to_string(type->array_size) + "(" +
               signature_type_key(type->element) + ")";
    case TypeKind::Struct: return "Nstruct:" + type->name;
    case TypeKind::Enum: return "Nenum:" + type->name;
    case TypeKind::Nominal: return "Nnominal:" + type->name;
    case TypeKind::Named: return "Nnamed:" + type->name;
    case TypeKind::Function: {
        std::string key = "Fn(" + signature_type_key(type->element) + ";";
        for (const TypePtr& param : type->params) {
            key += signature_type_key(param);
            key.push_back(',');
        }
        key += ")";
        return key;
    }
    case TypeKind::Auto: return "Auto";
    case TypeKind::Null: return "Null";
    }
    return "?";
}

std::string function_key(const FunctionDecl& decl) {
    std::string key = decl.name;
    key.push_back('\x1f');
    for (const Param& param : decl.params) {
        key += signature_type_key(param.type);
        key.push_back('\x1e');
    }
    return key;
}

bool to_rcif_scalar_kind(TypeKind kind, rcif::TypeKind& out) {
    switch (kind) {
    case TypeKind::Bool: out = rcif::TypeKind::Bool; return true;
    case TypeKind::Char: out = rcif::TypeKind::Char; return true;
    case TypeKind::Short: out = rcif::TypeKind::Short; return true;
    case TypeKind::Int: out = rcif::TypeKind::Int; return true;
    case TypeKind::Long: out = rcif::TypeKind::Long; return true;
    case TypeKind::Float: out = rcif::TypeKind::Float; return true;
    case TypeKind::Double: out = rcif::TypeKind::Double; return true;
    default: return false;
    }
}

int64_t integer_rank(TypeKind kind) {
    switch (kind) {
    case TypeKind::Char:
    case TypeKind::Short: return 1;
    case TypeKind::Int: return 2;
    case TypeKind::Long: return 3;
    default: return 0;
    }
}

TypePtr promote_scalar(const TypePtr& type) {
    if (type && (type->kind == TypeKind::Char || type->kind == TypeKind::Short)) {
        return makeScalar(TypeKind::Int);
    }
    return type;
}

// Mirrors Checker::common_type for the supported scalar block. Returns nullptr
// for non-numeric inputs.
TypePtr common_scalar_type(const TypePtr& a, const TypePtr& b) {
    if (!is_numeric_scalar(a) || !is_numeric_scalar(b)) return nullptr;
    if (a->kind == TypeKind::Double || b->kind == TypeKind::Double) {
        return makeScalar(TypeKind::Double);
    }
    if (a->kind == TypeKind::Float || b->kind == TypeKind::Float) {
        return makeScalar(TypeKind::Float);
    }
    TypePtr left = promote_scalar(a);
    TypePtr right = promote_scalar(b);
    if (!left || !right) return nullptr;
    if (left->is_unsigned == right->is_unsigned) {
        return integer_rank(left->kind) >= integer_rank(right->kind) ? left : right;
    }
    TypePtr unsigned_type = left->is_unsigned ? left : right;
    TypePtr signed_type = left->is_unsigned ? right : left;
    if (integer_rank(unsigned_type->kind) >= integer_rank(signed_type->kind)) {
        return unsigned_type;
    }
    return signed_type;
}

// A scalar constant folded from a global initializer. `type` is the resolved
// type of the constant expression; integer-ish values keep their two's
// complement bit pattern normalized to that type's width (sign-extended for
// signed types, zero-extended for unsigned ones), while float/double values
// use `value`.
struct FoldedConstant {
    TypePtr type;
    bool is_float = false;
    std::uint64_t bits = 0;
    double value = 0.0;
};

int integer_width(const TypePtr& type) {
    if (!type) return 0;
    switch (type->kind) {
    case TypeKind::Bool: return 1;
    case TypeKind::Char: return 8;
    case TypeKind::Short: return 16;
    case TypeKind::Int: return 32;
    case TypeKind::Long: return 64;
    default: return 0;
    }
}

// Mirrors the runner's truncate_integer: keep the low `width` bits and sign
// extend for signed types. Bool keeps the canonical 0/1 representation.
std::uint64_t normalize_integer_bits(std::uint64_t bits, const TypePtr& type) {
    if (!type) return bits;
    if (type->kind == TypeKind::Bool) return bits != 0 ? 1 : 0;
    const int width = integer_width(type);
    if (width <= 0 || width >= 64) return bits;
    const std::uint64_t mask = (std::uint64_t{1} << width) - 1;
    std::uint64_t masked = bits & mask;
    if (!type->is_unsigned) {
        const std::uint64_t sign = std::uint64_t{1} << (width - 1);
        if ((masked & sign) != 0) masked |= ~mask;
    }
    return masked;
}

double integer_constant_as_double(const FoldedConstant& constant) {
    if (constant.type && constant.type->kind == TypeKind::Bool) {
        return constant.bits != 0 ? 1.0 : 0.0;
    }
    if (constant.type && constant.type->is_unsigned) {
        return static_cast<double>(constant.bits);
    }
    return static_cast<double>(static_cast<std::int64_t>(constant.bits));
}

// ---------------------------------------------------------------------------
// Lowerer
// ---------------------------------------------------------------------------

class Lowerer {
public:
    Lowerer(const Program& program, const HostTable& hosts, Diagnostics& diagnostics)
        : program_(program), diagnostics_(diagnostics) {
        for (const HostFunction& host : hosts) host_names_.insert(host.name);
    }

    bool run();

    const rcif::RcifFile& file() const {
        return file_;
    }

private:
    struct FunctionEntry {
        FunctionDeclPtr decl;
        std::string key;
        std::uint64_t func_id = 0;
        std::uint64_t symbol_id = 0;
        std::uint64_t name_ref = 0;
        TypePtr return_type;
        std::vector<TypePtr> param_types;
        std::uint64_t return_type_id = 0;
        std::vector<std::uint64_t> param_type_ids;
        std::uint64_t function_type_id = 0;
    };

    struct GlobalEntry {
        VariableDeclPtr decl;
        std::string name;
        std::uint64_t global_id = 0;
        std::uint64_t symbol_id = 0;
        std::uint64_t name_ref = 0;
        TypePtr type;
        std::uint64_t type_id = 0;
        rcif::GlobalInitKind init_kind = rcif::GlobalInitKind::Zero;
        std::uint64_t init_ref = 0;
    };

    struct LocalSlot {
        TypePtr type;
        std::uint64_t slot = 0;
    };

    // A breakable control-flow context. Loop contexts carry a continue target;
    // switch contexts do not, so continue skips them.
    enum class ControlKind { Loop, Switch };

    struct ControlContext {
        ControlKind kind = ControlKind::Loop;
        std::uint64_t break_target = 0;
        std::uint64_t continue_target = 0;
    };

    // ---- diagnostics -----------------------------------------------------
    bool fail(const SourceLocation& location, const std::string& message) {
        diagnostics_.error(kLowerUnsupportedCode, location, message);
        failed_ = true;
        return false;
    }

    // ---- top-level collection -------------------------------------------
    bool collect_functions();
    bool collect_globals();
    bool validate_signature(const FunctionDecl& decl);
    const GlobalEntry* find_global(const std::string& name) const;

    // ---- global constants -------------------------------------------------
    bool fold_global_initializer(const ExprPtr& expression,
                                 const std::string& global_name,
                                 FoldedConstant& out);
    bool emit_global_initializer_constant(const FoldedConstant& value,
                                          const TypePtr& target,
                                          const SourceLocation& location,
                                          std::uint64_t& constant_id);

    // ---- types -----------------------------------------------------------
    std::uint64_t add_type(const std::string& key, rcif::TypeRecord record);
    std::uint64_t intern_void_type();
    std::uint64_t intern_scalar_type(const TypePtr& type);
    std::uint64_t intern_signature_type(const TypePtr& type);
    std::uint64_t intern_pointer_type(std::uint64_t base_type_id);
    std::uint64_t intern_function_type(std::uint64_t return_type_id,
                                       const std::vector<std::uint64_t>& param_type_ids);
    std::uint64_t string_id(const std::string& value);

    // ---- constants -------------------------------------------------------
    std::uint64_t intern_i64_constant(const TypePtr& type, std::int64_t value);
    std::uint64_t intern_u64_constant(const TypePtr& type, std::uint64_t value);
    std::uint64_t intern_f64_constant(const TypePtr& type, double value);
    bool emit_zero_constant(const TypePtr& type, const SourceLocation& location);

    // ---- symbol/type tables ---------------------------------------------
    bool build_tables();
    bool populate_file();

    // ---- function lowering ----------------------------------------------
    bool lower_function(const FunctionEntry& entry);
    bool lower_statement(const StmtPtr& statement);
    bool lower_local(const VariableDeclPtr& var);
    bool lower_expression(const ExprPtr& expression);
    bool lower_unary(const ExprPtr& expression);
    bool lower_binary(const ExprPtr& expression);
    bool lower_assignment(const ExprPtr& expression);
    bool lower_call(const ExprPtr& expression);

    // ---- control-flow lowering ------------------------------------------
    bool lower_condition(const ExprPtr& expression, const char* context);
    bool lower_if(const StmtPtr& statement);
    bool lower_while(const StmtPtr& statement);
    bool lower_do_while(const StmtPtr& statement);
    bool lower_for(const StmtPtr& statement);
    bool lower_switch(const StmtPtr& statement);
    bool lower_break(const StmtPtr& statement);
    bool lower_continue(const StmtPtr& statement);
    bool emit_switch_case_test(const TypePtr& switch_type, std::uint64_t temp_slot,
                               const SwitchCase& entry);
    bool emit_bool_constant(bool value, const SourceLocation& location);

    bool convert_to(const TypePtr& from, const TypePtr& to,
                    const SourceLocation& location);
    bool same_value_type(const TypePtr& a, const TypePtr& b) const;

    // ---- IR helpers ------------------------------------------------------
    void emit(rcif::Opcode opcode, std::uint64_t type_ref,
              std::vector<rcif::Operand> operands = {}) {
        builder_->emit(opcode, type_ref, std::move(operands));
    }

    std::uint64_t allocate_block() {
        return next_block_id_++;
    }

    void begin_block(std::uint64_t block_id) {
        builder_->begin_block(block_id);
        current_block_id_ = block_id;
        terminated_ = false;
    }

    void emit_br(std::uint64_t target) {
        emit(rcif::Opcode::Br, 0, {rcif::Operand::block_id(target)});
        terminated_ = true;
    }

    void emit_cond_br(std::uint64_t true_target, std::uint64_t false_target) {
        emit(rcif::Opcode::CondBr, 0,
             {rcif::Operand::block_id(true_target),
              rcif::Operand::block_id(false_target)});
        terminated_ = true;
    }

    void emit_unreachable() {
        emit(rcif::Opcode::Unreachable, 0);
        terminated_ = true;
    }

    void push_scope() {
        scopes_.emplace_back();
    }

    void pop_scope() {
        scopes_.pop_back();
    }

    void declare_local(const std::string& name, LocalSlot slot) {
        if (scopes_.empty()) scopes_.emplace_back();
        scopes_.back()[name] = slot;
    }

    bool lookup_local(const std::string& name, LocalSlot& out) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto found = it->find(name);
            if (found != it->end()) {
                out = found->second;
                return true;
            }
        }
        return false;
    }

    const Program& program_;
    Diagnostics& diagnostics_;
    bool failed_ = false;

    std::unordered_set<std::string> host_names_;

    std::vector<FunctionEntry> entries_;
    std::unordered_map<std::string, std::size_t> entry_index_by_key_;
    std::vector<GlobalEntry> globals_;
    std::unordered_map<std::string, std::size_t> global_index_by_name_;
    rcif::GlobalTable global_table_;

    rcif::StringTable strings_;
    rcif::TypeTable types_;
    rcif::ConstPool constants_;
    rcif::SymbolTable symbols_;
    rcif::IrModule module_;
    std::unordered_map<std::string, std::uint64_t> type_ids_;
    std::unordered_map<std::string, std::uint64_t> constant_ids_;

    // Function-local lowering state.
    const FunctionEntry* current_entry_ = nullptr;
    rcif::FunctionBuilder* builder_ = nullptr;
    std::vector<std::unordered_map<std::string, LocalSlot>> scopes_;
    std::uint64_t local_count_ = 0;
    std::uint64_t next_block_id_ = 0;
    std::uint64_t current_block_id_ = 0;
    bool terminated_ = false;
    std::vector<ControlContext> controls_;

    rcif::RcifFile file_;
};

bool Lowerer::run() {
    if (!collect_functions()) return false;
    if (!collect_globals()) return false;
    if (!build_tables()) return false;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (!lower_function(entries_[i])) return false;
    }
    return populate_file();
}

bool Lowerer::collect_functions() {
    for (const TopDecl& top : program_.declarations) {
        if (top.kind == TopKind::Function) {
            if (!top.function) {
                return fail(top.location,
                            "top-level function declaration is incomplete and cannot be lowered");
            }
            // A build-time declaration without a body is not emitted. Calls
            // that only see such a declaration fail in lower_call().
            if (!top.function->has_body) continue;

            const std::string key = function_key(*top.function);
            if (entry_index_by_key_.find(key) != entry_index_by_key_.end()) {
                // Forward-declaration/definition duplicates: the first
                // body-bearing declaration wins.
                continue;
            }
            if (!validate_signature(*top.function)) return false;

            FunctionEntry entry;
            entry.decl = top.function;
            entry.key = key;
            entry.func_id = static_cast<std::uint64_t>(entries_.size()) + 1;
            entry.symbol_id = entry.func_id;
            entry_index_by_key_[key] = entries_.size();
            entries_.push_back(std::move(entry));
            continue;
        }
        if (top.kind == TopKind::Variable) {
            // Scalar globals are collected by collect_globals(); this pass is
            // for functions only.
            continue;
        }

        std::string what;
        SourceLocation location = top.location;
        switch (top.kind) {
        case TopKind::Variable:
            break;
        case TopKind::Struct:
            what = "top-level struct declaration";
            if (top.struct_decl) {
                what += " '" + top.struct_decl->name + "'";
                location = top.struct_decl->location;
            }
            break;
        case TopKind::Enum:
            what = "top-level enum declaration";
            if (top.enum_decl) {
                what += " '" + top.enum_decl->name + "'";
                location = top.enum_decl->location;
            }
            break;
        case TopKind::Type:
            what = "top-level type declaration";
            if (top.type_decl) {
                what += " '" + top.type_decl->name + "'";
                location = top.type_decl->location;
            }
            break;
        case TopKind::Function:
            break;
        }
        if (!what.empty()) {
            return fail(location,
                        what + " is not supported by the M0 RCIF lowering subset");
        }
    }
    return true;
}

bool Lowerer::collect_globals() {
    globals_.clear();
    global_index_by_name_.clear();
    for (const TopDecl& top : program_.declarations) {
        if (top.kind != TopKind::Variable) continue;
        if (!top.variable) {
            return fail(top.location,
                        "top-level variable declaration is incomplete and cannot be "
                        "lowered");
        }
        const VariableDecl& decl = *top.variable;

        if (!is_supported_scalar_type(decl.type)) {
            return fail(decl.location,
                        "global variable '" + decl.name + "' has type " +
                            describe_type(decl.type) +
                            ", which is not a supported scalar global type in the "
                            "M0 RCIF lowering pass");
        }
        if (global_index_by_name_.find(decl.name) != global_index_by_name_.end()) {
            // The checker rejects conflicting names; keep the lowerer safe and
            // deterministic if it is ever handed such a Program.
            return fail(decl.location,
                        "duplicate global variable '" + decl.name +
                            "' in the M0 RCIF lowering pass");
        }

        GlobalEntry entry;
        entry.decl = top.variable;
        entry.name = decl.name;
        entry.type = decl.type;
        entry.global_id = static_cast<std::uint64_t>(globals_.size()) + 1;
        // Function symbols keep ids 1..Nf (equal to function ids); globals
        // follow in declaration order, so the ids stay unique.
        entry.symbol_id = static_cast<std::uint64_t>(entries_.size()) + entry.global_id;
        global_index_by_name_[entry.name] = globals_.size();
        globals_.push_back(std::move(entry));
    }
    return true;
}

auto Lowerer::find_global(const std::string& name) const -> const GlobalEntry* {
    if (name.empty()) return nullptr;
    auto found = global_index_by_name_.find(name);
    if (found == global_index_by_name_.end()) return nullptr;
    return &globals_[found->second];
}

bool Lowerer::validate_signature(const FunctionDecl& decl) {
    if (!is_supported_return_type(decl.return_type)) {
        return fail(decl.location,
                    "return type " + describe_type(decl.return_type) +
                        " of function '" + decl.name + "' is not supported by the "
                        "M0 RCIF lowering subset");
    }
    for (std::size_t i = 0; i < decl.params.size(); ++i) {
        const Param& param = decl.params[i];
        if (!is_supported_scalar_type(param.type)) {
            return fail(param.location,
                        "parameter " + std::to_string(i + 1) + " ('" + param.name +
                            "') of function '" + decl.name + "' has type " +
                            describe_type(param.type) +
                            ", which is not a supported scalar type in the M0 RCIF "
                            "lowering pass");
        }
    }
    return true;
}

std::uint64_t Lowerer::add_type(const std::string& key, rcif::TypeRecord record) {
    record.type_id = static_cast<std::uint64_t>(types_.size()) + 1;
    const std::uint64_t id = record.type_id;
    types_.add(std::move(record));
    type_ids_.emplace(key, id);
    return id;
}

std::uint64_t Lowerer::intern_void_type() {
    const std::string key = "V";
    auto found = type_ids_.find(key);
    if (found != type_ids_.end()) return found->second;

    rcif::TypeRecord record;
    record.kind = rcif::TypeKind::Void;
    return add_type(key, std::move(record));
}

std::uint64_t Lowerer::intern_scalar_type(const TypePtr& type) {
    if (!type || !is_supported_scalar_type(type)) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           "internal lowering error: type " + describe_type(type) +
                               " is not a supported scalar");
        failed_ = true;
        return 0;
    }

    const std::string key = "S:" + std::to_string(static_cast<int>(type->kind)) +
                            (type->is_unsigned ? ":u" : ":s") +
                            (type->is_const ? ":c" : ":n");
    auto found = type_ids_.find(key);
    if (found != type_ids_.end()) return found->second;

    rcif::TypeRecord record;
    rcif::TypeKind kind = rcif::TypeKind::Void;
    if (!to_rcif_scalar_kind(type->kind, kind)) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           "internal lowering error: unsupported scalar kind");
        failed_ = true;
        return 0;
    }
    record.kind = kind;
    if (type->is_const) record.flags |= rcif::kTypeFlagConst;
    if (type->is_unsigned && is_unsigned_capable(type->kind)) {
        record.flags |= rcif::kTypeFlagUnsigned;
    }
    return add_type(key, std::move(record));
}

std::uint64_t Lowerer::intern_signature_type(const TypePtr& type) {
    if (type && type->kind == TypeKind::Void) return intern_void_type();
    return intern_scalar_type(type);
}

std::uint64_t Lowerer::intern_pointer_type(std::uint64_t base_type_id) {
    const std::string key = "P:" + std::to_string(base_type_id);
    auto found = type_ids_.find(key);
    if (found != type_ids_.end()) return found->second;

    rcif::TypeRecord record;
    record.kind = rcif::TypeKind::Pointer;
    record.base_type_id = base_type_id;
    return add_type(key, std::move(record));
}

std::uint64_t Lowerer::intern_function_type(
    std::uint64_t return_type_id, const std::vector<std::uint64_t>& param_type_ids) {
    std::string key = "F:" + std::to_string(return_type_id) + ":";
    for (std::uint64_t param_id : param_type_ids) {
        key += std::to_string(param_id);
        key.push_back(',');
    }
    auto found = type_ids_.find(key);
    if (found != type_ids_.end()) return found->second;

    rcif::TypeRecord record;
    record.kind = rcif::TypeKind::Function;

    rcif::TypeItem return_item;
    return_item.role = rcif::TypeItemRole::Return;
    return_item.type_id = return_type_id;
    record.items.push_back(return_item);

    for (std::uint64_t param_id : param_type_ids) {
        rcif::TypeItem param_item;
        param_item.role = rcif::TypeItemRole::Parameter;
        param_item.type_id = param_id;
        // D17 TypeItem flags and default metadata stay zero. Parameter names
        // are deliberately left empty (name_ref 0) in this pass.
        record.items.push_back(param_item);
    }

    return add_type(key, std::move(record));
}

std::uint64_t Lowerer::string_id(const std::string& value) {
    std::uint32_t index = 0;
    if (strings_.find(value, index)) return index;
    return strings_.add(value);
}

std::uint64_t Lowerer::intern_i64_constant(const TypePtr& type, std::int64_t value) {
    const std::uint64_t type_id = intern_scalar_type(type);
    const std::string key = "I:" + std::to_string(type_id) + ":" + std::to_string(value);
    auto found = constant_ids_.find(key);
    if (found != constant_ids_.end()) return found->second;

    const std::uint64_t id = static_cast<std::uint64_t>(constants_.size());
    constants_.add(rcif::Constant::make_i64(id, type_id, value));
    constant_ids_.emplace(key, id);
    return id;
}

std::uint64_t Lowerer::intern_u64_constant(const TypePtr& type, std::uint64_t value) {
    const std::uint64_t type_id = intern_scalar_type(type);
    const std::string key = "U:" + std::to_string(type_id) + ":" + std::to_string(value);
    auto found = constant_ids_.find(key);
    if (found != constant_ids_.end()) return found->second;

    const std::uint64_t id = static_cast<std::uint64_t>(constants_.size());
    constants_.add(rcif::Constant::make_u64(id, type_id, value));
    constant_ids_.emplace(key, id);
    return id;
}

std::uint64_t Lowerer::intern_f64_constant(const TypePtr& type, double value) {
    const std::uint64_t type_id = intern_scalar_type(type);
    std::uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "double is not 64-bit");
    std::memcpy(&bits, &value, sizeof(bits));
    const std::string key = "D:" + std::to_string(type_id) + ":" + std::to_string(bits);
    auto found = constant_ids_.find(key);
    if (found != constant_ids_.end()) return found->second;

    const std::uint64_t id = static_cast<std::uint64_t>(constants_.size());
    constants_.add(rcif::Constant::make_f64(id, type_id, value));
    constant_ids_.emplace(key, id);
    return id;
}

bool Lowerer::emit_zero_constant(const TypePtr& type, const SourceLocation& location) {
    if (!is_supported_scalar_type(type)) {
        return fail(location,
                    "zero initialization of type " + describe_type(type) +
                        " is not supported by the M0 RCIF lowering subset");
    }
    std::uint64_t constant_id = 0;
    if (type->kind == TypeKind::Float || type->kind == TypeKind::Double) {
        constant_id = intern_f64_constant(type, 0.0);
    } else if (is_unsigned_capable(type->kind) && type->is_unsigned) {
        constant_id = intern_u64_constant(type, 0);
    } else {
        constant_id = intern_i64_constant(type, 0);
    }
    if (failed_) return false;
    emit(rcif::Opcode::Const, intern_scalar_type(type),
         {rcif::Operand::const_id(constant_id)});
    return !failed_;
}

bool Lowerer::fold_global_initializer(const ExprPtr& expression,
                                      const std::string& global_name,
                                      FoldedConstant& out) {
    if (!expression) {
        return fail(SourceLocation{},
                    "global variable '" + global_name +
                        "' has a missing initializer expression");
    }

    switch (expression->kind) {
    case ExprKind::IntLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind == TypeKind::Bool ||
            expression->type->kind == TypeKind::Float ||
            expression->type->kind == TypeKind::Double) {
            return fail(expression->location,
                        "integer literal initializer of global '" + global_name +
                            "' has unsupported type " +
                            describe_type(expression->type));
        }
        out = FoldedConstant{};
        out.type = expression->type;
        out.bits = normalize_integer_bits(
            static_cast<std::uint64_t>(expression->int_value), expression->type);
        return true;
    }
    case ExprKind::CharLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind != TypeKind::Char) {
            return fail(expression->location,
                        "character literal initializer of global '" + global_name +
                            "' has unsupported type " +
                            describe_type(expression->type));
        }
        out = FoldedConstant{};
        out.type = expression->type;
        out.bits = normalize_integer_bits(
            static_cast<std::uint64_t>(expression->int_value), expression->type);
        return true;
    }
    case ExprKind::BoolLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind != TypeKind::Bool) {
            return fail(expression->location,
                        "boolean literal initializer of global '" + global_name +
                            "' has unsupported type " +
                            describe_type(expression->type));
        }
        out = FoldedConstant{};
        out.type = expression->type;
        out.bits = expression->bool_value ? 1 : 0;
        return true;
    }
    case ExprKind::FloatLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            (expression->type->kind != TypeKind::Float &&
             expression->type->kind != TypeKind::Double)) {
            return fail(expression->location,
                        "floating literal initializer of global '" + global_name +
                            "' has unsupported type " +
                            describe_type(expression->type));
        }
        out = FoldedConstant{};
        out.type = expression->type;
        out.is_float = true;
        out.value = expression->float_value;
        return true;
    }
    case ExprKind::Unary: {
        const std::string& op = expression->op;
        if (op != "+" && op != "-" && op != "!" && op != "~") {
            return fail(expression->location,
                        "unary operator '" + op + "' in the initializer of global '" +
                            global_name +
                            "' is not supported by the M0 RCIF lowering subset");
        }
        FoldedConstant operand;
        if (!fold_global_initializer(expression->lhs, global_name, operand)) {
            return false;
        }
        if (!is_supported_scalar_type(expression->type) ||
            !is_supported_scalar_type(operand.type)) {
            return fail(expression->location,
                        "unary operator '" + op + "' in the initializer of global '" +
                            global_name + "' has an unsupported type");
        }

        if (op == "!") {
            if (operand.type->kind != TypeKind::Bool ||
                operand.is_float || expression->type->kind != TypeKind::Bool) {
                return fail(expression->location,
                            "logical not in the initializer of global '" +
                                global_name + "' requires a bool operand");
            }
            out = FoldedConstant{};
            out.type = expression->type;
            out.bits = operand.bits == 0 ? 1 : 0;
            return true;
        }

        if (expression->type->kind == TypeKind::Float ||
            expression->type->kind == TypeKind::Double) {
            if (!operand.is_float) {
                return fail(expression->location,
                            "floating unary operator '" + op +
                                "' in the initializer of global '" + global_name +
                                "' has a non-floating operand");
            }
            out = FoldedConstant{};
            out.type = expression->type;
            out.is_float = true;
            out.value = op == "-" ? -operand.value : operand.value;
            return true;
        }

        if (operand.is_float) {
            return fail(expression->location,
                        "integer unary operator '" + op +
                            "' in the initializer of global '" + global_name +
                            "' has a floating operand");
        }
        out = FoldedConstant{};
        out.type = expression->type;
        std::uint64_t bits = normalize_integer_bits(operand.bits, expression->type);
        if (op == "-") {
            bits = normalize_integer_bits(0 - bits, expression->type);
        } else if (op == "~") {
            bits = normalize_integer_bits(~bits, expression->type);
        }
        out.bits = bits;
        return true;
    }
    default:
        return fail(expression->location,
                    "initializer of global '" + global_name +
                        "' is not in the supported compile-time constant subset of the "
                        "M0 RCIF lowering pass (scalar literals and unary +, -, !, ~)");
    }
}

bool Lowerer::emit_global_initializer_constant(const FoldedConstant& value,
                                               const TypePtr& target,
                                               const SourceLocation& location,
                                               std::uint64_t& constant_id) {
    if (!is_supported_scalar_type(value.type) ||
        !is_supported_scalar_type(target)) {
        return fail(location,
                    "global initializer conversion from " +
                        describe_type(value.type) + " to " + describe_type(target) +
                        " is not supported by the M0 RCIF lowering subset");
    }

    if (target->kind == TypeKind::Bool) {
        if (value.is_float || value.type->kind != TypeKind::Bool) {
            return fail(location,
                        "global initializer of type bool requires a bool constant in "
                        "the M0 RCIF lowering subset");
        }
        constant_id = intern_i64_constant(target, value.bits != 0 ? 1 : 0);
        return !failed_;
    }

    if (target->kind == TypeKind::Float || target->kind == TypeKind::Double) {
        const double converted = value.is_float
                                     ? value.value
                                     : integer_constant_as_double(value);
        constant_id = intern_f64_constant(target, converted);
        return !failed_;
    }

    // Integer target: the checker only allows implicit scalar conversions, so
    // a floating constant cannot reach this point.
    if (value.is_float) {
        return fail(location,
                    "floating constant cannot initialize integer global of type " +
                        describe_type(target) + " in the M0 RCIF lowering subset");
    }
    const std::uint64_t converted = normalize_integer_bits(value.bits, target);
    if (target->is_unsigned && is_unsigned_capable(target->kind)) {
        constant_id = intern_u64_constant(target, converted);
    } else {
        constant_id = intern_i64_constant(target,
                                          static_cast<std::int64_t>(converted));
    }
    return !failed_;
}

bool Lowerer::build_tables() {
    // Phase 1: scalar/void types used by signatures, in function order.
    for (FunctionEntry& entry : entries_) {
        entry.return_type = entry.decl->return_type;
        entry.return_type_id = intern_signature_type(entry.return_type);
        entry.param_types.clear();
        entry.param_type_ids.clear();
        for (const Param& param : entry.decl->params) {
            entry.param_types.push_back(param.type);
            entry.param_type_ids.push_back(intern_scalar_type(param.type));
        }
        if (failed_) return false;
    }

    // Phase 2: one Function type per defined function.
    for (FunctionEntry& entry : entries_) {
        entry.function_type_id =
            intern_function_type(entry.return_type_id, entry.param_type_ids);
    }
    if (failed_) return false;

    // Phase 3: global scalar types and initializer constants, in global
    // declaration order. Global initializer constants are interned before any
    // function-body constant.
    global_table_ = rcif::GlobalTable{};
    for (GlobalEntry& global : globals_) {
        global.type = global.decl->type;
        global.type_id = intern_scalar_type(global.type);
        if (failed_) return false;

        if (!global.decl->init) {
            global.init_kind = rcif::GlobalInitKind::Zero;
            global.init_ref = 0;
            continue;
        }
        FoldedConstant folded;
        if (!fold_global_initializer(global.decl->init, global.name, folded)) {
            return false;
        }
        std::uint64_t initializer = 0;
        if (!emit_global_initializer_constant(folded, global.type,
                                              global.decl->init->location,
                                              initializer)) {
            return false;
        }
        global.init_kind = rcif::GlobalInitKind::Const;
        global.init_ref = initializer;
    }

    // Function symbol names (deduplicated) and symbols.
    for (FunctionEntry& entry : entries_) {
        entry.name_ref = string_id(entry.decl->name);
        if (failed_) return false;
    }
    // Global names follow the function names in STRINGS.
    for (GlobalEntry& global : globals_) {
        global.name_ref = string_id(global.name);
        if (failed_) return false;
    }
    for (const FunctionEntry& entry : entries_) {
        rcif::Symbol symbol;
        symbol.symbol_id = entry.symbol_id;
        symbol.name_ref = entry.name_ref;
        symbol.kind = rcif::SymbolKind::Function;
        symbol.flags = 0;
        symbol.signature_ref = entry.function_type_id;
        symbol.definition_ref = entry.func_id;
        symbols_.add(symbol);
    }
    for (const GlobalEntry& global : globals_) {
        rcif::Symbol symbol;
        symbol.symbol_id = global.symbol_id;
        symbol.name_ref = global.name_ref;
        symbol.kind = rcif::SymbolKind::Global;
        symbol.flags = (global.type && global.type->is_const)
                           ? rcif::kSymbolFlagConst
                           : 0;
        symbol.signature_ref = global.type_id;
        symbol.definition_ref = global.global_id;
        symbols_.add(symbol);
    }

    for (const GlobalEntry& global : globals_) {
        rcif::Global record;
        record.global_id = global.global_id;
        record.symbol_id = global.symbol_id;
        record.type_id = global.type_id;
        record.init_kind = global.init_kind;
        record.init_ref = global.init_ref;
        record.flags = 0;
        global_table_.add(record);
    }
    return true;
}

bool Lowerer::populate_file() {
    try {
        file_ = rcif::RcifFile{};
        file_.header.flags = 0;
        file_.header.required_features = rcif::kFeatureCore;
        file_.header.optional_features = 0;
        file_.header.target_id = static_cast<std::uint16_t>(rcif::TargetId::Portable);
        file_.set_ir(module_);
        file_.set_strings(strings_);
        file_.set_constants(constants_);
        file_.set_types(types_);
        file_.set_symbols(symbols_);
        file_.set_imports(rcif::ImportTable{});
        file_.set_depends(rcif::DependTable{});
        file_.set_globals(global_table_);
    } catch (const rcif::Error& error) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           std::string("RCIF1 construction failed: ") + error.what());
        failed_ = true;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Function lowering
// ---------------------------------------------------------------------------

bool Lowerer::lower_function(const FunctionEntry& entry) {
    current_entry_ = &entry;
    scopes_.clear();
    scopes_.emplace_back();
    local_count_ = 0;
    controls_.clear();
    next_block_id_ = 0;
    current_block_id_ = 0;
    terminated_ = false;

    rcif::FunctionBuilder builder(entry.func_id, entry.symbol_id);
    builder.target(static_cast<std::uint16_t>(rcif::TargetId::Portable))
        .unit(0)
        .flags(0);
    builder.begin_block(current_block_id_);
    next_block_id_ = 1;
    builder_ = &builder;

    // Parameters become assignable local slots at entry.
    for (std::size_t i = 0; i < entry.decl->params.size(); ++i) {
        const Param& param = entry.decl->params[i];
        LocalSlot slot;
        slot.type = entry.param_types[i];
        slot.slot = static_cast<std::uint64_t>(i);
        declare_local(param.name, slot);
        ++local_count_;

        emit(rcif::Opcode::Arg, entry.param_type_ids[i],
             {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
        const std::uint64_t pointer_type_id =
            intern_pointer_type(intern_scalar_type(entry.param_types[i]));
        if (failed_) {
            builder_ = nullptr;
            return false;
        }
        emit(rcif::Opcode::AddrLocal, pointer_type_id,
             {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
        emit(rcif::Opcode::Store, 0);
    }

    for (const StmtPtr& statement : entry.decl->body) {
        if (terminated_) break;
        lower_statement(statement);
        if (failed_) {
            builder_ = nullptr;
            return false;
        }
    }

    const TypePtr& return_type = entry.decl->return_type;
    if (!terminated_) {
        if (return_type && return_type->kind == TypeKind::Void) {
            emit(rcif::Opcode::Ret, 0);
            terminated_ = true;
        } else if (entry.decl->name == "main") {
            if (!emit_zero_constant(return_type, entry.decl->location)) {
                builder_ = nullptr;
                return false;
            }
            emit(rcif::Opcode::Ret, entry.return_type_id);
            terminated_ = true;
        } else {
            builder_ = nullptr;
            return fail(entry.decl->location,
                        "non-void function '" + entry.decl->name +
                            "' can reach the end of its body without returning; this "
                            "fallthrough is not representable in the M0 RCIF lowering "
                            "subset");
        }
    }

    builder.locals(local_count_);
    builder_ = nullptr;
    module_.functions.push_back(builder.function());
    current_entry_ = nullptr;
    scopes_.clear();
    controls_.clear();
    return true;
}

bool Lowerer::lower_statement(const StmtPtr& statement) {
    if (!statement) return terminated_;

    switch (statement->kind) {
    case StmtKind::Block: {
        push_scope();
        for (const StmtPtr& child : statement->statements) {
            if (terminated_) break;
            lower_statement(child);
            if (failed_) {
                pop_scope();
                return false;
            }
        }
        pop_scope();
        return terminated_;
    }
    case StmtKind::VarDecl:
        if (!lower_local(statement->var)) return false;
        return terminated_;
    case StmtKind::Expr:
        if (!statement->expr) return terminated_;
        if (!lower_expression(statement->expr)) return false;
        if (!statement->expr->type) {
            return fail(statement->location,
                        "expression statement has no resolved type");
        }
        if (statement->expr->type->kind != TypeKind::Void) {
            emit(rcif::Opcode::Pop, 0);
        }
        return terminated_;
    case StmtKind::If:
        return lower_if(statement);
    case StmtKind::While:
        return lower_while(statement);
    case StmtKind::DoWhile:
        return lower_do_while(statement);
    case StmtKind::For:
        return lower_for(statement);
    case StmtKind::Switch:
        return lower_switch(statement);
    case StmtKind::Break:
        return lower_break(statement);
    case StmtKind::Continue:
        return lower_continue(statement);
    case StmtKind::Return: {
        const TypePtr& return_type = current_entry_->decl->return_type;
        if (return_type && return_type->kind == TypeKind::Void) {
            if (statement->expr) {
                return fail(statement->location,
                            "void function '" + current_entry_->decl->name +
                                "' cannot return a value in the M0 RCIF lowering pass");
            }
            emit(rcif::Opcode::Ret, 0);
            terminated_ = true;
            return true;
        }
        if (!statement->expr) {
            return fail(statement->location,
                        "non-void function '" + current_entry_->decl->name +
                            "' returns no value");
        }
        if (!lower_expression(statement->expr)) return false;
        if (!convert_to(statement->expr->type, return_type,
                        statement->expr->location)) {
            return false;
        }
        emit(rcif::Opcode::Ret, current_entry_->return_type_id);
        terminated_ = true;
        return true;
    }
    case StmtKind::Exit:
        return fail(statement->location,
                    "exit statements are not supported by the M0 RCIF lowering subset");
    case StmtKind::Empty:
        return terminated_;
    }
    return fail(statement->location,
                "unsupported statement kind in the M0 RCIF lowering subset");
}

// ---------------------------------------------------------------------------
// Control-flow lowering
// ---------------------------------------------------------------------------

bool Lowerer::emit_bool_constant(bool value, const SourceLocation& location) {
    (void)location;
    const TypePtr bool_type = makeScalar(TypeKind::Bool);
    const std::uint64_t type_id = intern_scalar_type(bool_type);
    const std::uint64_t constant_id =
        intern_i64_constant(bool_type, value ? 1 : 0);
    if (failed_) return false;
    emit(rcif::Opcode::Const, type_id, {rcif::Operand::const_id(constant_id)});
    return !failed_;
}

bool Lowerer::lower_condition(const ExprPtr& expression, const char* context) {
    if (!expression) {
        return fail(SourceLocation{},
                    std::string(context) + " condition is missing from the AST");
    }
    if (!lower_expression(expression)) return false;
    if (!expression->type || expression->type->kind != TypeKind::Bool) {
        return fail(expression->location,
                    std::string(context) + " condition has type " +
                        describe_type(expression->type) +
                        ", but RCIF1 control flow requires a bool condition");
    }
    return true;
}

bool Lowerer::lower_if(const StmtPtr& statement) {
    if (!lower_condition(statement->cond, "if")) return false;

    const std::uint64_t then_block = allocate_block();
    const std::uint64_t else_block =
        statement->else_branch ? allocate_block() : 0;
    const std::uint64_t join_block = allocate_block();

    emit_cond_br(then_block, statement->else_branch ? else_block : join_block);

    begin_block(then_block);
    lower_statement(statement->then_branch);
    if (failed_) return false;
    const bool then_falls_through = !terminated_;
    if (then_falls_through) emit_br(join_block);

    bool else_falls_through = false;
    if (statement->else_branch) {
        begin_block(else_block);
        lower_statement(statement->else_branch);
        if (failed_) return false;
        else_falls_through = !terminated_;
        if (else_falls_through) emit_br(join_block);
    }

    const bool join_reachable = !statement->else_branch ||
                                then_falls_through || else_falls_through;
    begin_block(join_block);
    if (!join_reachable) {
        // Both branches left the current path. The join is structurally
        // unreachable; give it its required terminator and report the path as
        // terminated so following statements in this statement list are
        // ignored.
        emit_unreachable();
        return true;
    }
    return false;
}

bool Lowerer::lower_while(const StmtPtr& statement) {
    if (!statement->cond) {
        return fail(statement->location,
                    "while statement is missing its condition");
    }
    const std::uint64_t cond_block = allocate_block();
    const std::uint64_t body_block = allocate_block();
    const std::uint64_t end_block = allocate_block();

    emit_br(cond_block);

    begin_block(cond_block);
    if (!lower_condition(statement->cond, "while")) return false;
    emit_cond_br(body_block, end_block);

    begin_block(body_block);
    controls_.push_back(ControlContext{ControlKind::Loop, end_block, cond_block});
    lower_statement(statement->body);
    controls_.pop_back();
    if (failed_) return false;
    if (!terminated_) emit_br(cond_block);

    begin_block(end_block);
    return false;
}

bool Lowerer::lower_do_while(const StmtPtr& statement) {
    if (!statement->cond) {
        return fail(statement->location,
                    "do-while statement is missing its condition");
    }
    const std::uint64_t body_block = allocate_block();
    const std::uint64_t cond_block = allocate_block();
    const std::uint64_t end_block = allocate_block();

    emit_br(body_block);

    begin_block(body_block);
    controls_.push_back(ControlContext{ControlKind::Loop, end_block, cond_block});
    lower_statement(statement->body);
    controls_.pop_back();
    if (failed_) return false;
    if (!terminated_) emit_br(cond_block);

    begin_block(cond_block);
    if (!lower_condition(statement->cond, "do-while")) return false;
    emit_cond_br(body_block, end_block);

    begin_block(end_block);
    return false;
}

bool Lowerer::lower_for(const StmtPtr& statement) {
    // The for-init local is visible through the condition, body and step.
    push_scope();
    if (statement->init) {
        lower_statement(statement->init);
        if (failed_) {
            pop_scope();
            return false;
        }
    }

    const std::uint64_t cond_block = allocate_block();
    const std::uint64_t body_block = allocate_block();
    const std::uint64_t step_block = allocate_block();
    const std::uint64_t end_block = allocate_block();

    emit_br(cond_block);

    begin_block(cond_block);
    if (statement->cond) {
        if (!lower_condition(statement->cond, "for")) {
            pop_scope();
            return false;
        }
    } else if (!emit_bool_constant(true, statement->location)) {
        pop_scope();
        return false;
    }
    emit_cond_br(body_block, end_block);

    begin_block(body_block);
    controls_.push_back(ControlContext{ControlKind::Loop, end_block, step_block});
    lower_statement(statement->body);
    controls_.pop_back();
    if (failed_) {
        pop_scope();
        return false;
    }
    if (!terminated_) emit_br(step_block);

    begin_block(step_block);
    if (statement->step) {
        if (!lower_expression(statement->step)) {
            pop_scope();
            return false;
        }
        if (!statement->step->type) {
            pop_scope();
            return fail(statement->step->location,
                        "for step expression has no resolved type");
        }
        if (statement->step->type->kind != TypeKind::Void) {
            emit(rcif::Opcode::Pop, 0);
        }
    }
    emit_br(cond_block);

    begin_block(end_block);
    pop_scope();
    return false;
}

bool Lowerer::lower_switch(const StmtPtr& statement) {
    if (!statement->cond) {
        return fail(statement->location,
                    "switch statement is missing its expression");
    }
    if (!lower_expression(statement->cond)) return false;
    const TypePtr switch_type = statement->cond->type;
    if (!is_integral_scalar(switch_type)) {
        return fail(statement->cond->location,
                    "switch expression type " + describe_type(switch_type) +
                        " is not a supported scalar integral type in the M0 RCIF "
                        "lowering pass");
    }

    // The switch expression is evaluated once into a hidden scalar temp local.
    const std::uint64_t temp_slot = local_count_;
    ++local_count_;
    const std::uint64_t temp_type_id = intern_scalar_type(switch_type);
    const std::uint64_t temp_pointer_type = intern_pointer_type(temp_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, temp_pointer_type,
         {rcif::Operand::immediate(temp_slot)});
    emit(rcif::Opcode::Store, 0);

    std::vector<std::uint64_t> case_blocks;
    case_blocks.reserve(statement->cases.size());
    for (std::size_t i = 0; i < statement->cases.size(); ++i) {
        case_blocks.push_back(allocate_block());
    }
    const std::uint64_t end_block = allocate_block();

    std::vector<std::size_t> nondefault_cases;
    std::size_t default_index = std::size_t(-1);
    for (std::size_t i = 0; i < statement->cases.size(); ++i) {
        if (statement->cases[i].is_default) {
            default_index = i;
        } else {
            nondefault_cases.push_back(i);
        }
    }
    const std::uint64_t fallback_block =
        default_index == std::size_t(-1) ? end_block
                                         : case_blocks[default_index];

    std::vector<std::uint64_t> dispatch_blocks;
    for (std::size_t i = 1; i < nondefault_cases.size(); ++i) {
        dispatch_blocks.push_back(allocate_block());
    }

    if (nondefault_cases.empty()) {
        emit_br(fallback_block);
    } else {
        for (std::size_t k = 0; k < nondefault_cases.size(); ++k) {
            if (k > 0) begin_block(dispatch_blocks[k - 1]);
            const std::size_t case_index = nondefault_cases[k];
            if (!emit_switch_case_test(switch_type, temp_slot,
                                       statement->cases[case_index])) {
                return false;
            }
            const std::uint64_t next_block =
                k + 1 < nondefault_cases.size() ? dispatch_blocks[k]
                                                : fallback_block;
            emit_cond_br(case_blocks[case_index], next_block);
        }
    }

    push_scope();
    controls_.push_back(
        ControlContext{ControlKind::Switch, end_block, 0});
    for (std::size_t i = 0; i < statement->cases.size(); ++i) {
        begin_block(case_blocks[i]);
        for (const StmtPtr& child : statement->cases[i].statements) {
            if (terminated_) break;
            lower_statement(child);
            if (failed_) {
                controls_.pop_back();
                pop_scope();
                return false;
            }
        }
        if (!terminated_) {
            if (i + 1 < statement->cases.size()) {
                emit_br(case_blocks[i + 1]);
            } else {
                emit_br(end_block);
            }
        }
    }
    begin_block(end_block);
    controls_.pop_back();
    pop_scope();
    return false;
}

bool Lowerer::emit_switch_case_test(const TypePtr& switch_type,
                                    std::uint64_t temp_slot,
                                    const SwitchCase& entry) {
    const TypePtr label_type =
        (entry.label && entry.label->type) ? entry.label->type : switch_type;
    if (!is_integral_scalar(label_type)) {
        return fail(entry.location,
                    "case label type " + describe_type(label_type) +
                        " is not a supported scalar integral type in the M0 RCIF "
                        "lowering pass");
    }
    const TypePtr compare_type = common_scalar_type(switch_type, label_type);
    if (!compare_type) {
        return fail(entry.location,
                    "switch comparison between " + describe_type(switch_type) +
                        " and " + describe_type(label_type) +
                        " is not supported by the M0 RCIF lowering subset");
    }

    const std::uint64_t temp_type_id = intern_scalar_type(switch_type);
    emit(rcif::Opcode::Local, temp_type_id,
         {rcif::Operand::immediate(temp_slot)});
    if (!convert_to(switch_type, compare_type, entry.location)) return false;

    std::uint64_t constant_id = 0;
    if (is_unsigned_capable(label_type->kind) && label_type->is_unsigned) {
        constant_id = intern_u64_constant(
            label_type, static_cast<std::uint64_t>(entry.constant_value));
    } else {
        constant_id = intern_i64_constant(label_type, entry.constant_value);
    }
    if (failed_) return false;
    emit(rcif::Opcode::Const, intern_scalar_type(label_type),
         {rcif::Operand::const_id(constant_id)});
    if (!convert_to(label_type, compare_type, entry.location)) return false;

    emit(rcif::Opcode::Eq, intern_scalar_type(makeScalar(TypeKind::Bool)));
    return !failed_;
}

bool Lowerer::lower_break(const StmtPtr& statement) {
    if (controls_.empty()) {
        return fail(statement->location,
                    "break is not inside a loop or switch");
    }
    emit_br(controls_.back().break_target);
    return true;
}

bool Lowerer::lower_continue(const StmtPtr& statement) {
    for (auto it = controls_.rbegin(); it != controls_.rend(); ++it) {
        if (it->kind == ControlKind::Loop) {
            emit_br(it->continue_target);
            return true;
        }
    }
    return fail(statement->location,
                "continue is not inside a loop");
}

bool Lowerer::lower_local(const VariableDeclPtr& var) {
    if (!var) {
        return fail(SourceLocation{}, "incomplete local variable declaration");
    }
    if (!is_supported_scalar_type(var->type)) {
        return fail(var->location,
                    "local variable '" + var->name + "' has type " +
                        describe_type(var->type) +
                        ", which is not a supported scalar type in the M0 RCIF "
                        "lowering pass");
    }
    if (var->init && var->init->kind == ExprKind::InitList) {
        return fail(var->init->location,
                    "initializer lists are not supported by the M0 RCIF lowering "
                    "subset");
    }

    const std::uint64_t slot = local_count_;
    ++local_count_;

    if (var->init) {
        if (!lower_expression(var->init)) return false;
        if (!convert_to(var->init->type, var->type, var->init->location)) return false;
    } else {
        if (!emit_zero_constant(var->type, var->location)) return false;
    }

    const std::uint64_t pointer_type_id =
        intern_pointer_type(intern_scalar_type(var->type));
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, pointer_type_id,
         {rcif::Operand::immediate(slot)});
    emit(rcif::Opcode::Store, 0);

    LocalSlot local;
    local.type = var->type;
    local.slot = slot;
    declare_local(var->name, local);
    return true;
}

bool Lowerer::lower_expression(const ExprPtr& expression) {
    if (!expression) {
        return fail(SourceLocation{}, "missing expression in the M0 RCIF lowering pass");
    }

    switch (expression->kind) {
    case ExprKind::IntLiteral: {
        if (!is_supported_scalar_type(expression->type)) {
            return fail(expression->location,
                        "integer literal has unsupported type " +
                            describe_type(expression->type));
        }
        if (expression->type->kind == TypeKind::Float ||
            expression->type->kind == TypeKind::Double) {
            return fail(expression->location,
                        "integer literal unexpectedly resolved to a floating type");
        }
        std::uint64_t constant_id = 0;
        if (is_unsigned_capable(expression->type->kind) &&
            expression->type->is_unsigned) {
            constant_id = intern_u64_constant(
                expression->type, static_cast<std::uint64_t>(expression->int_value));
        } else {
            constant_id = intern_i64_constant(expression->type, expression->int_value);
        }
        if (failed_) return false;
        emit(rcif::Opcode::Const, intern_scalar_type(expression->type),
             {rcif::Operand::const_id(constant_id)});
        return true;
    }
    case ExprKind::FloatLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            (expression->type->kind != TypeKind::Float &&
             expression->type->kind != TypeKind::Double)) {
            return fail(expression->location,
                        "floating literal has unsupported type " +
                            describe_type(expression->type));
        }
        const std::uint64_t constant_id =
            intern_f64_constant(expression->type, expression->float_value);
        if (failed_) return false;
        emit(rcif::Opcode::Const, intern_scalar_type(expression->type),
             {rcif::Operand::const_id(constant_id)});
        return true;
    }
    case ExprKind::BoolLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind != TypeKind::Bool) {
            return fail(expression->location, "boolean literal has an unsupported type");
        }
        const std::uint64_t constant_id =
            intern_i64_constant(expression->type, expression->bool_value ? 1 : 0);
        if (failed_) return false;
        emit(rcif::Opcode::Const, intern_scalar_type(expression->type),
             {rcif::Operand::const_id(constant_id)});
        return true;
    }
    case ExprKind::CharLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind != TypeKind::Char) {
            return fail(expression->location, "character literal has an unsupported type");
        }
        const std::uint64_t constant_id =
            intern_i64_constant(expression->type, expression->int_value);
        if (failed_) return false;
        emit(rcif::Opcode::Const, intern_scalar_type(expression->type),
             {rcif::Operand::const_id(constant_id)});
        return true;
    }
    case ExprKind::NullLiteral:
        return fail(expression->location,
                    "null literals are not supported by the M0 RCIF lowering subset");
    case ExprKind::Name: {
        LocalSlot slot;
        if (lookup_local(expression->name, slot)) {
            const std::uint64_t type_id = intern_scalar_type(slot.type);
            if (failed_) return false;
            emit(rcif::Opcode::Local, type_id,
                 {rcif::Operand::immediate(slot.slot)});
            return true;
        }
        if (expression->function_ref) {
            return fail(expression->location,
                        "function value '" + expression->name +
                            "' is not supported by the M0 RCIF lowering subset");
        }
        if (const GlobalEntry* global =
                find_global(expression->resolved_name)) {
            const std::uint64_t type_id = intern_scalar_type(global->type);
            if (failed_) return false;
            emit(rcif::Opcode::Global, type_id,
                 {rcif::Operand::symbol_id(global->symbol_id)});
            return true;
        }
        if (!expression->resolved_name.empty()) {
            return fail(expression->location,
                        "name '" + expression->name +
                            "' resolves outside the supported local and global "
                            "variable set");
        }
        return fail(expression->location,
                    "name '" + expression->name +
                        "' is not a local or global variable in the M0 RCIF "
                        "lowering pass");
    }
    case ExprKind::Unary:
        return lower_unary(expression);
    case ExprKind::Binary:
        return lower_binary(expression);
    case ExprKind::Assign:
        return lower_assignment(expression);
    case ExprKind::Call:
        return lower_call(expression);
    case ExprKind::Ternary:
        return fail(expression->location,
                    "ternary expressions are not supported by the M0 RCIF lowering "
                    "subset");
    case ExprKind::Index:
        return fail(expression->location,
                    "indexing expressions are not supported by the M0 RCIF lowering "
                    "subset");
    case ExprKind::Member:
        return fail(expression->location,
                    "member access is not supported by the M0 RCIF lowering subset");
    case ExprKind::Cast:
        return fail(expression->location,
                    "explicit cast expressions are not supported by the M0 RCIF "
                    "lowering subset");
    case ExprKind::Sizeof:
        return fail(expression->location,
                    "sizeof expressions are not supported by the M0 RCIF lowering "
                    "subset");
    case ExprKind::IncDec:
        return fail(expression->location,
                    "increment/decrement expressions are not supported by the M0 RCIF "
                    "lowering subset");
    case ExprKind::InitList:
        return fail(expression->location,
                    "initializer lists are not supported by the M0 RCIF lowering "
                    "subset");
    }
    return fail(expression->location,
                "unsupported expression kind in the M0 RCIF lowering subset");
}

bool Lowerer::lower_unary(const ExprPtr& expression) {
    const std::string& op = expression->op;

    if (op == "&" || op == "*") {
        return fail(expression->location,
                    "unary '" + op + "' (address-of/dereference) is not supported by "
                    "the M0 RCIF lowering subset");
    }
    if (op == "+") {
        const TypePtr& result_type = expression->type;
        if (!is_supported_scalar_type(result_type) ||
            !is_supported_scalar_type(expression->lhs ? expression->lhs->type : nullptr)) {
            return fail(expression->location,
                        "unary '+' operand or result type " + describe_type(result_type) +
                            " is not a supported scalar");
        }
        if (!lower_expression(expression->lhs)) return false;
        return convert_to(expression->lhs->type, result_type, expression->location);
    }
    if (op == "-") {
        if (expression->direct_negative_literal && expression->lhs &&
            expression->lhs->kind == ExprKind::IntLiteral &&
            expression->lhs->is_int64_min_magnitude) {
            if (!is_supported_scalar_type(expression->type)) {
                return fail(expression->location,
                            "negative integer literal has unsupported type " +
                                describe_type(expression->type));
            }
            std::uint64_t constant_id = 0;
            if (is_unsigned_capable(expression->type->kind) &&
                expression->type->is_unsigned) {
                constant_id = intern_u64_constant(
                    expression->type,
                    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::min()));
            } else {
                constant_id = intern_i64_constant(
                    expression->type, std::numeric_limits<std::int64_t>::min());
            }
            if (failed_) return false;
            emit(rcif::Opcode::Const, intern_scalar_type(expression->type),
                 {rcif::Operand::const_id(constant_id)});
            return true;
        }
        if (!is_supported_scalar_type(expression->type)) {
            return fail(expression->location,
                        "unary '-' result type " + describe_type(expression->type) +
                            " is not a supported scalar");
        }
        if (!lower_expression(expression->lhs)) return false;
        if (expression->direct_negative_literal && expression->lhs &&
            expression->lhs->kind == ExprKind::IntLiteral) {
            if (!is_supported_scalar_type(expression->lhs->type)) {
                return fail(expression->location,
                            "negative integer literal operand has unsupported type " +
                                describe_type(expression->lhs->type));
            }
            // Negate in the literal's own type before converting to the target
            // type. Converting the positive magnitude first would overflow
            // narrow targets such as `char c = -128;`.
            emit(rcif::Opcode::Neg, intern_scalar_type(expression->lhs->type));
            if (failed_) return false;
            return convert_to(expression->lhs->type, expression->type,
                              expression->location);
        }
        if (!convert_to(expression->lhs->type, expression->type,
                        expression->location)) {
            return false;
        }
        emit(rcif::Opcode::Neg, intern_scalar_type(expression->type));
        return !failed_;
    }
    if (op == "!") {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind != TypeKind::Bool) {
            return fail(expression->location,
                        "logical not has unsupported result type " +
                            describe_type(expression->type));
        }
        if (!lower_expression(expression->lhs)) return false;
        if (!convert_to(expression->lhs->type, expression->type,
                        expression->location)) {
            return false;
        }
        emit(rcif::Opcode::Lnot, intern_scalar_type(expression->type));
        return !failed_;
    }
    if (op == "~") {
        if (!is_supported_scalar_type(expression->type)) {
            return fail(expression->location,
                        "bitwise not has unsupported result type " +
                            describe_type(expression->type));
        }
        if (!lower_expression(expression->lhs)) return false;
        if (!convert_to(expression->lhs->type, expression->type,
                        expression->location)) {
            return false;
        }
        emit(rcif::Opcode::Not, intern_scalar_type(expression->type));
        return !failed_;
    }
    return fail(expression->location,
                "unary operator '" + op +
                    "' is not supported by the M0 RCIF lowering subset");
}

bool Lowerer::lower_binary(const ExprPtr& expression) {
    const std::string& op = expression->op;
    if (op == "&&" || op == "||") {
        return fail(expression->location,
                    "short-circuit logical operator '" + op +
                        "' is not supported by the M0 RCIF lowering subset");
    }

    rcif::Opcode opcode = rcif::Opcode::Nop;
    bool comparison = false;
    if (op == "+") opcode = rcif::Opcode::Add;
    else if (op == "-") opcode = rcif::Opcode::Sub;
    else if (op == "*") opcode = rcif::Opcode::Mul;
    else if (op == "/") opcode = rcif::Opcode::Div;
    else if (op == "%") opcode = rcif::Opcode::Mod;
    else if (op == "&") opcode = rcif::Opcode::And;
    else if (op == "|") opcode = rcif::Opcode::Or;
    else if (op == "^") opcode = rcif::Opcode::Xor;
    else if (op == "<<") opcode = rcif::Opcode::Shl;
    else if (op == ">>") opcode = rcif::Opcode::Shr;
    else if (op == "==") { opcode = rcif::Opcode::Eq; comparison = true; }
    else if (op == "!=") { opcode = rcif::Opcode::Ne; comparison = true; }
    else if (op == "<") { opcode = rcif::Opcode::Lt; comparison = true; }
    else if (op == "<=") { opcode = rcif::Opcode::Le; comparison = true; }
    else if (op == ">") { opcode = rcif::Opcode::Gt; comparison = true; }
    else if (op == ">=") { opcode = rcif::Opcode::Ge; comparison = true; }
    else {
        return fail(expression->location,
                    "binary operator '" + op +
                        "' is not supported by the M0 RCIF lowering subset");
    }

    const TypePtr& left_type = expression->lhs ? expression->lhs->type : nullptr;
    const TypePtr& right_type = expression->rhs ? expression->rhs->type : nullptr;

    TypePtr operand_type;
    if (comparison) {
        if (left_type && right_type && left_type->kind == TypeKind::Bool &&
            right_type->kind == TypeKind::Bool) {
            operand_type = makeScalar(TypeKind::Bool);
        } else {
            operand_type = common_scalar_type(left_type, right_type);
            if (!operand_type) {
                return fail(expression->location,
                            "comparison operand types " + describe_type(left_type) +
                                " and " + describe_type(right_type) +
                                " are not supported by the M0 RCIF lowering subset");
            }
        }
    } else {
        operand_type = expression->type;
        if (!is_numeric_scalar(operand_type)) {
            return fail(expression->location,
                        "binary '" + op + "' has unsupported operand/result type " +
                            describe_type(operand_type));
        }
    }

    if (!lower_expression(expression->lhs)) return false;
    if (!convert_to(left_type, operand_type, expression->location)) return false;
    if (!lower_expression(expression->rhs)) return false;
    if (!convert_to(right_type, operand_type, expression->location)) return false;

    if (!is_supported_scalar_type(expression->type)) {
        return fail(expression->location,
                    "binary '" + op + "' has unsupported result type " +
                        describe_type(expression->type));
    }
    if (comparison && expression->type->kind != TypeKind::Bool) {
        return fail(expression->location,
                    "comparison result is expected to be bool but is " +
                        describe_type(expression->type));
    }
    emit(opcode, intern_scalar_type(expression->type));
    return !failed_;
}

bool Lowerer::lower_assignment(const ExprPtr& expression) {
    if (expression->op != "=") {
        return fail(expression->location,
                    "compound assignment '" + expression->op +
                        "' is not supported by the M0 RCIF lowering subset");
    }
    if (!expression->lhs || expression->lhs->kind != ExprKind::Name) {
        return fail(expression->lhs ? expression->lhs->location : expression->location,
                    "only assignment to a local or global variable is supported by the "
                    "M0 RCIF lowering subset");
    }

    const std::string& target_name = expression->lhs->name;
    LocalSlot slot;
    if (lookup_local(target_name, slot)) {
        if (!is_supported_scalar_type(slot.type)) {
            return fail(expression->lhs->location,
                        "assignment target '" + target_name + "' has type " +
                            describe_type(slot.type) +
                            ", which is not a supported scalar");
        }
        if (slot.type->is_const) {
            return fail(expression->lhs->location,
                        "assignment to const local '" + target_name +
                            "' is not supported");
        }

        if (!lower_expression(expression->rhs)) return false;
        if (!convert_to(expression->rhs->type, slot.type,
                        expression->rhs->location)) {
            return false;
        }

        const std::uint64_t local_type_id = intern_scalar_type(slot.type);
        const std::uint64_t pointer_type_id = intern_pointer_type(local_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::AddrLocal, pointer_type_id,
             {rcif::Operand::immediate(slot.slot)});
        emit(rcif::Opcode::Store, 0);
        emit(rcif::Opcode::Local, local_type_id,
             {rcif::Operand::immediate(slot.slot)});
        return !failed_;
    }

    const GlobalEntry* global = find_global(expression->lhs->resolved_name);
    if (!global) {
        return fail(expression->lhs->location,
                    "assignment target '" + target_name +
                        "' is not a supported local or global variable");
    }
    if (!is_supported_scalar_type(global->type)) {
        return fail(expression->lhs->location,
                    "assignment target '" + target_name + "' has type " +
                        describe_type(global->type) +
                        ", which is not a supported scalar");
    }
    if (global->type->is_const) {
        return fail(expression->lhs->location,
                    "assignment to const global '" + target_name +
                        "' is not supported");
    }

    if (!lower_expression(expression->rhs)) return false;
    if (!convert_to(expression->rhs->type, global->type,
                    expression->rhs->location)) {
        return false;
    }

    const std::uint64_t global_type_id = intern_scalar_type(global->type);
    const std::uint64_t pointer_type_id = intern_pointer_type(global_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrGlobal, pointer_type_id,
         {rcif::Operand::symbol_id(global->symbol_id)});
    emit(rcif::Opcode::Store, 0);
    emit(rcif::Opcode::Global, global_type_id,
         {rcif::Operand::symbol_id(global->symbol_id)});
    return !failed_;
}

bool Lowerer::lower_call(const ExprPtr& expression) {
    if (expression->indirect_call) {
        return fail(expression->location,
                    "indirect calls through function values or pointers are not "
                    "supported by the M0 RCIF lowering subset");
    }
    if (!expression->lhs || expression->lhs->kind != ExprKind::Name) {
        return fail(expression->location,
                    "only direct calls to named functions are supported by the M0 "
                    "RCIF lowering subset");
    }

    const std::string& name = expression->lhs->name;
    if (!expression->callee || expression->callee->is_host) {
        if (host_names_.count(name) != 0) {
            return fail(expression->location,
                        "call to host function '" + name +
                            "' is not supported by the M0 RCIF lowering subset");
        }
        return fail(expression->location,
                    "call to '" + name +
                        "' does not resolve to a function defined in this Program");
    }

    const std::string key = function_key(*expression->callee);
    auto found = entry_index_by_key_.find(key);
    if (found == entry_index_by_key_.end()) {
        return fail(expression->location,
                    "call to '" + name +
                        "' does not resolve to a function defined in this Program");
    }
    const FunctionEntry& entry = entries_[found->second];
    const FunctionDecl& callee = *expression->callee;
    if (expression->args.size() > callee.params.size()) {
        return fail(expression->location,
                    "call to '" + name + "' has more arguments than parameters");
    }

    for (std::size_t i = 0; i < callee.params.size(); ++i) {
        const bool present =
            i < expression->args.size() && expression->args[i] != nullptr &&
            !(i < expression->arg_present.size() && expression->arg_present[i] == 0);
        if (present) {
            if (!lower_expression(expression->args[i])) return false;
            if (!convert_to(expression->args[i]->type, callee.params[i].type,
                            expression->args[i]->location)) {
                return false;
            }
            continue;
        }

        ExprPtr default_value = callee.params[i].default_value;
        if (!default_value && i < entry.decl->params.size()) {
            default_value = entry.decl->params[i].default_value;
        }
        if (!default_value) {
            return fail(expression->location,
                        "missing argument " + std::to_string(i + 1) + " of '" +
                            name + "' has no default expression to lower");
        }
        if (!lower_expression(default_value)) return false;
        if (!convert_to(default_value->type, callee.params[i].type,
                        default_value->location)) {
            return false;
        }
    }

    const std::uint64_t call_type_id =
        entry.decl->return_type && entry.decl->return_type->kind == TypeKind::Void
            ? 0
            : entry.return_type_id;
    emit(rcif::Opcode::Call, call_type_id,
         {rcif::Operand::symbol_id(entry.symbol_id)});
    return !failed_;
}

bool Lowerer::same_value_type(const TypePtr& a, const TypePtr& b) const {
    if (!a || !b) return false;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case TypeKind::Bool:
    case TypeKind::Void:
        return true;
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
    case TypeKind::Float:
    case TypeKind::Double:
        return a->is_unsigned == b->is_unsigned;
    default:
        return false;
    }
}

bool Lowerer::convert_to(const TypePtr& from, const TypePtr& to,
                         const SourceLocation& location) {
    if (!from || !to) {
        return fail(location,
                    "cannot lower a value with a missing type in the M0 RCIF "
                    "lowering pass");
    }
    if (!is_supported_scalar_type(from) || !is_supported_scalar_type(to)) {
        return fail(location,
                    "conversion from " + describe_type(from) + " to " +
                        describe_type(to) +
                        " is not supported by the M0 RCIF lowering subset");
    }
    if (same_value_type(from, to)) return true;

    const std::uint64_t target_type_id = intern_scalar_type(to);
    if (failed_) return false;
    emit(rcif::Opcode::Cast, target_type_id);
    return !failed_;
}

} // namespace

bool lower_to_rcif(const Program& program, const HostTable& hosts,
                   format::rcif::RcifFile& out, Diagnostics& diagnostics) {
    out = format::rcif::RcifFile{};

    try {
        Lowerer lowerer(program, hosts, diagnostics);
        if (!lowerer.run()) return false;
        out = lowerer.file();
        return true;
    } catch (const format::rcif::Error& error) {
        // A format-level rejection means this lowering could not produce a
        // valid RCIF1 image. Keep the API contract: false plus a stable
        // diagnostic, never a partial file.
        diagnostics.error(kLowerUnsupportedCode, SourceLocation{},
                          std::string("RCIF1 lowering failed: ") + error.what());
        out = format::rcif::RcifFile{};
        return false;
    }
}

} // namespace rc
