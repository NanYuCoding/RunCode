#include "rc/aot/aot_x64.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rc::aot {
namespace {

namespace rcif = rc::format::rcif;

using U64 = std::uint64_t;

// Upper bound for a function's frame (local slots plus evaluation stack
// slots).  Stage 1 has no aggregate values, so legitimate programs stay far
// below this; the bound only keeps frame arithmetic and code generation sane
// on hand-built IR.
constexpr U64 kMaxSlots = U64{1} << 20;

enum class Cat {
    Void,
    Bool,
    Int,
    Float,
    Pointer,
    Function,
    Aggregate,
    Reference,
    Other
};

struct TypeInfo {
    Cat cat = Cat::Other;
    unsigned bits = 0;
    bool is_unsigned = false;
    bool method = false;
    U64 pointee = 0;
    std::string text;
};

struct FunctionSig {
    U64 return_type = 0;
    std::vector<U64> params;
};

struct FunctionPlan {
    U64 func_id = 0;
    U64 symbol_id = 0;
    bool hidden_init = false;
    bool is_main = false;
    FunctionSig sig;
    U64 local_count = 0;
    U64 max_stack = 0;
    std::string name;
};

struct GlobalPlan {
    const rcif::Global* record = nullptr;
    const rcif::Symbol* symbol = nullptr;
    TypeInfo type;
    U64 init_bits = 0;
    std::string name;
};

struct ImportInfo {
    U64 id = 0;
    U64 param_count = 0;
    U64 return_type = 0;
    U64 param_type = 0;
};

struct StackValue {
    U64 type_id = 0;
    U64 depth = 0;
    TypeInfo info;
};

const char* opcode_name(std::uint16_t opcode) {
    switch (opcode) {
    case 0x00: return "NOP";
    case 0x01: return "CONST";
    case 0x02: return "ARG";
    case 0x03: return "LOCAL";
    case 0x04: return "GLOBAL";
    case 0x05: return "LOAD";
    case 0x06: return "STORE";
    case 0x07: return "ADDR_LOCAL";
    case 0x08: return "ADDR_GLOBAL";
    case 0x09: return "ADDR_FIELD";
    case 0x0A: return "ADDR_ELEM";
    case 0x0B: return "FIELD";
    case 0x0C: return "ELEM";
    case 0x0D: return "ADD";
    case 0x0E: return "SUB";
    case 0x0F: return "MUL";
    case 0x10: return "DIV";
    case 0x11: return "MOD";
    case 0x12: return "NEG";
    case 0x13: return "AND";
    case 0x14: return "OR";
    case 0x15: return "XOR";
    case 0x16: return "NOT";
    case 0x17: return "SHL";
    case 0x18: return "SHR";
    case 0x19: return "EQ";
    case 0x1A: return "NE";
    case 0x1B: return "LT";
    case 0x1C: return "LE";
    case 0x1D: return "GT";
    case 0x1E: return "GE";
    case 0x1F: return "LAND";
    case 0x20: return "LOR";
    case 0x21: return "LNOT";
    case 0x22: return "CAST";
    case 0x23: return "BITCAST";
    case 0x24: return "CALL";
    case 0x25: return "CALL_INDIRECT";
    case 0x26: return "CALL_METHOD";
    case 0x27: return "CALL_NATIVE";
    case 0x28: return "RET";
    case 0x29: return "BR";
    case 0x2A: return "COND_BR";
    case 0x2B: return "SWITCH";
    case 0x2C: return "UNREACHABLE";
    case 0x2D: return "NEW";
    case 0x2E: return "DELETE";
    case 0x2F: return "CONSTRUCT";
    case 0x30: return "DESTRUCT";
    case 0x31: return "COPY";
    case 0x32: return "MOVE";
    case 0x33: return "MAKE_RECORD";
    case 0x34: return "EXTRACT";
    case 0x35: return "MAKE_ARRAY";
    case 0x36: return "THROW";
    case 0x37: return "TRY_BEGIN";
    case 0x38: return "TRY_END";
    case 0x39: return "CATCH";
    case 0x3A: return "CLEANUP";
    case 0x3B: return "TYPEID";
    case 0x3C: return "POP";
    case 0x3D: return "EXIT";
    case 0x3E: return "LOAD_FUNC";
    default: break;
    }
    return "UNKNOWN_D17_OPCODE";
}

std::string hex64(U64 value) {
    std::ostringstream text;
    text << std::hex << std::setfill('0') << std::setw(16) << value;
    return text.str();
}

bool is_stage1_value(const TypeInfo& info) {
    return info.cat == Cat::Bool || info.cat == Cat::Int ||
           info.cat == Cat::Float;
}

// Internal address storage may hold a scalar value (including float/double) or
// another internal address.  D17's scalar lowering materializes hidden
// pointer-typed locals for compound assignment and ++/-- (and reference locals
// use the same shape); the IR carries no local declaration table, so these
// pointer-typed slots are accepted as internal addresses, including pointers
// to scalar float/double.  Pointer types in signatures, globals, constants,
// casts, comparisons, function values and indirect calls remain rejected.
bool is_stage1_internal_value(const TypeInfo& info) {
    return is_stage1_value(info) || info.cat == Cat::Pointer;
}

// ---------------------------------------------------------------------------
// Compile-time float helpers (shared with the D37 VM/JIT slot convention)
// ---------------------------------------------------------------------------

double double_from_bits(U64 bits) {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

U64 bits_from_double(double value) {
    U64 bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// Canonical 8-byte slot bits of an F32 value: round to single precision and
// widen the rounded value back to double, exactly like the D37 VM's
// make_float_value() / the M0 interpreter's make_float().
U64 canonical_f32_bits(double value) {
    return bits_from_double(static_cast<double>(static_cast<float>(value)));
}

// Normalize integer bits to a width/signedness (mirrors D37 make_int_value).
U64 normalize_int_bits(const TypeInfo& type, U64 bits) {
    if (type.cat != Cat::Int) return bits;
    if (type.bits == 0 || type.bits >= 64) return bits;
    const U64 mask = (U64{1} << type.bits) - 1;
    U64 masked = bits & mask;
    if (!type.is_unsigned) {
        const U64 sign = U64{1} << (type.bits - 1);
        if ((masked & sign) != 0) masked |= ~mask;
    }
    return masked;
}

bool same_value_type(const TypeInfo& a, const TypeInfo& b) {
    if (a.cat != b.cat) return false;
    switch (a.cat) {
    case Cat::Void:
    case Cat::Bool:
        return true;
    case Cat::Int:
        return a.bits == b.bits && a.is_unsigned == b.is_unsigned;
    case Cat::Float:
        return a.bits == b.bits;
    case Cat::Pointer:
    case Cat::Reference:
        return a.pointee == b.pointee;
    case Cat::Function:
    case Cat::Aggregate:
        return true;
    default:
        return false;
    }
}

// Signed minimum of an integer width in its sign-extended 64-bit form.
U64 signed_width_minimum(unsigned bits) {
    if (bits >= 64) return U64{1} << 63;
    const U64 sign = U64{1} << (bits - 1);
    return sign | (~U64{0} << bits);
}

class Generator {
public:
    Generator(const rcif::RcifFile& file, Diagnostics& diagnostics)
        : file_(file), diagnostics_(diagnostics) {}

    bool run(std::string& out);

private:
    bool unsupported(const std::string& message) {
        return diagnostics_.error(kAotUnsupportedCode, SourceLocation{}, message);
    }

    bool malformed(const std::string& message) {
        return diagnostics_.error(kAotMalformedCode, SourceLocation{}, message);
    }

    // ---- decoded input and indexes ----
    bool decode_and_validate();
    bool build_indexes();
    bool prepare_imports();
    bool prepare_functions();
    bool prepare_globals();
    bool prepare_symbols();
    bool prepare_entry();
    bool compute_all_stacks();
    bool compute_stack(const rcif::Function& function, FunctionPlan& plan);
    bool emit_program(std::string& out);
    bool emit_function(const rcif::Function& function, const FunctionPlan& plan,
                       std::string& out);

    bool type_info(U64 type_id, TypeInfo& out);
    bool string_at(U64 index, std::string& out) const;
    const rcif::Constant* find_constant(U64 id) const;
    bool parse_function_type(U64 type_id, FunctionSig& out,
                             const std::string& context);
    bool stage1_value_type(U64 type_id, TypeInfo& out,
                           const std::string& context, const char* role);
    bool stage1_internal_value_type(U64 type_id, TypeInfo& out,
                                    const std::string& context,
                                    const char* role);
    bool same_internal_type(const TypeInfo& a, const TypeInfo& b);
    bool same_internal_type_id(U64 a, U64 b);
    bool constant_bits_for_scalar(const rcif::Constant& constant,
                                  const TypeInfo& target,
                                  const std::string& context,
                                  const std::string& subject, U64& out_bits);
    bool global_for_symbol(U64 symbol_id, U64& global_id,
                           std::string& context) const;
    std::string function_context(const FunctionPlan& plan, U64 block_id,
                                 std::size_t instruction_index,
                                 std::uint16_t opcode) const;
    std::string global_label(U64 global_id) const;
    std::string function_label(U64 func_id) const;

    const rcif::RcifFile& file_;
    Diagnostics& diagnostics_;

    rcif::StringTable strings_;
    rcif::IrModule ir_;
    rcif::ConstPool consts_;
    rcif::TypeTable types_;
    rcif::SymbolTable symbols_;
    rcif::ImportTable imports_;
    rcif::DependTable depends_;
    rcif::GlobalTable globals_;

    std::unordered_map<U64, const rcif::TypeRecord*> type_by_id_;
    std::unordered_map<U64, const rcif::Constant*> const_by_id_;
    std::unordered_map<U64, const rcif::Symbol*> symbol_by_id_;
    std::unordered_map<U64, const rcif::Global*> global_by_id_;
    std::unordered_map<U64, const rcif::Import*> import_by_id_;
    std::unordered_map<U64, const rcif::Function*> function_by_id_;
    std::unordered_map<U64, U64> global_of_symbol_;
    std::unordered_map<U64, U64> function_of_symbol_;
    std::unordered_map<U64, ImportInfo> import_infos_;
    std::unordered_map<U64, FunctionPlan> plans_;
    std::unordered_map<U64, GlobalPlan> global_plans_;
    std::unordered_map<U64, TypeInfo> type_cache_;
    std::unordered_set<U64> type_visiting_;

    U64 init_func_id_ = 0;
    U64 main_func_id_ = 0;
};

// ---------------------------------------------------------------------------
// Decoding and structural preparation
// ---------------------------------------------------------------------------

bool Generator::decode_and_validate() {
    strings_ = file_.strings();
    ir_ = file_.ir();
    consts_ = file_.constants();
    types_ = file_.types();
    symbols_ = file_.symbols();
    imports_ = file_.imports();
    depends_ = file_.depends();
    globals_ = file_.globals();

    if ((file_.header.required_features & ~rcif::kFeatureCore) != 0) {
        return unsupported(
            "RCIF1 requires feature bits 0x" + hex64(file_.header.required_features &
                                                   ~rcif::kFeatureCore) +
            " that AOT stage 2A does not implement");
    }
    if (file_.header.target_id !=
            static_cast<std::uint16_t>(rcif::TargetId::Portable) &&
        file_.header.target_id !=
            static_cast<std::uint16_t>(rcif::TargetId::WindowsX64)) {
        return unsupported("RCIF1 target id " +
                           std::to_string(file_.header.target_id) +
                           " is not Portable/WindowsX64; AOT stage 2A emits "
                           "Windows x64 only");
    }
    for (const rcif::Segment& segment : file_.segments) {
        if (segment.payload.empty()) continue;
        if (segment.id == rcif::SegmentId::Templates ||
            segment.id == rcif::SegmentId::Targets ||
            segment.id == rcif::SegmentId::Aliases) {
            return unsupported(std::string("RCIF1 segment ") +
                               rcif::segment_name(segment.id) +
                               " is not supported by AOT stage 2A");
        }
    }
    if (!depends_.depends.empty()) {
        return unsupported("RCIF1 DEPENDS tables are not supported by AOT stage 2A "
                           "(no cross-module linking)");
    }

    for (const rcif::TypeRecord& record : types_.types) {
        if ((record.flags &
             (rcif::kTypeFlagVirtual | rcif::kTypeFlagOverride |
              rcif::kTypeFlagFinal | rcif::kTypeFlagThreadLocal |
              rcif::kTypeFlagVtable)) != 0) {
            return unsupported("type id " + std::to_string(record.type_id) +
                               " carries virtual/override/final/thread-local/"
                               "vtable flags, which AOT stage 2A does not "
                               "support");
        }
    }

    rcif::validate_types(types_);
    rcif::validate_ir(ir_);
    rcif::validate_symbols(symbols_);
    rcif::validate_imports(imports_);
    rcif::validate_depends(depends_);
    rcif::validate_globals(globals_);
    return true;
}

bool Generator::build_indexes() {
    for (const rcif::TypeRecord& record : types_.types) {
        if (!type_by_id_.emplace(record.type_id, &record).second) {
            return malformed("duplicate D17 type id " +
                             std::to_string(record.type_id));
        }
    }
    for (const rcif::Constant& constant : consts_.constants) {
        if (!const_by_id_.emplace(constant.id, &constant).second) {
            return malformed("duplicate D17 constant id " +
                             std::to_string(constant.id));
        }
    }
    for (const rcif::Symbol& symbol : symbols_.symbols) {
        if (!symbol_by_id_.emplace(symbol.symbol_id, &symbol).second) {
            return malformed("duplicate D17 symbol id " +
                             std::to_string(symbol.symbol_id));
        }
    }
    for (const rcif::Import& import : imports_.imports) {
        if (!import_by_id_.emplace(import.import_id, &import).second) {
            return malformed("duplicate D17 import id " +
                             std::to_string(import.import_id));
        }
    }
    for (const rcif::Global& global : globals_.globals) {
        if (!global_by_id_.emplace(global.global_id, &global).second) {
            return malformed("duplicate D17 global id " +
                             std::to_string(global.global_id));
        }
    }
    for (const rcif::Function& function : ir_.functions) {
        if (!function_by_id_.emplace(function.func_id, &function).second) {
            return malformed("duplicate D17 function id " +
                             std::to_string(function.func_id));
        }
    }
    return true;
}

bool Generator::string_at(U64 index, std::string& out) const {
    if (index >= strings_.entries.size()) return false;
    out = strings_.entries[static_cast<std::size_t>(index)];
    return true;
}

const rcif::Constant* Generator::find_constant(U64 id) const {
    auto found = const_by_id_.find(id);
    return found == const_by_id_.end() ? nullptr : found->second;
}

bool Generator::prepare_imports() {
    for (const rcif::Import& import : imports_.imports) {
        if (import.kind != 0 || import.flags != 0) {
            return unsupported("RCIF1 import " +
                               std::to_string(import.import_id) +
                               " has kind " + std::to_string(import.kind) +
                               "/flags " + std::to_string(import.flags) +
                               "; only plain host::print imports are supported");
        }
        std::string name;
        std::string provider;
        if (!string_at(import.name_ref, name)) {
            return malformed("import " + std::to_string(import.import_id) +
                             " name_ref " + std::to_string(import.name_ref) +
                             " is outside STRINGS");
        }
        if (!string_at(import.provider_ref, provider)) {
            return malformed("import " + std::to_string(import.import_id) +
                             " provider_ref " +
                             std::to_string(import.provider_ref) +
                             " is outside STRINGS");
        }
        if (name != "print" || provider != "host") {
            return unsupported("host import '" + name + "' (provider '" +
                               provider +
                               "') is not supported by AOT stage 2A; the only "
                               "supported host import is host::print");
        }
        FunctionSig sig;
        if (!parse_function_type(
                import.signature_ref, sig,
                "host import 'host::print' (import " +
                    std::to_string(import.import_id) + ")")) {
            return false;
        }
        if (sig.params.size() != 1) {
            return unsupported("host::print must take exactly one parameter");
        }
        TypeInfo ret;
        TypeInfo param;
        if (!type_info(sig.return_type, ret) ||
            !type_info(sig.params[0], param)) {
            return false;
        }
        if (!(ret.cat == Cat::Int && ret.bits == 32 && !ret.is_unsigned) ||
            !(param.cat == Cat::Int && param.bits == 32 &&
              !param.is_unsigned)) {
            return unsupported("host::print must have the signature "
                               "int print(int); host print remains integer/"
                               "bool-only and floating-point print signatures "
                               "are rejected by AOT stage 2A");
        }
        ImportInfo info;
        info.id = import.import_id;
        info.param_count = 1;
        info.return_type = sig.return_type;
        info.param_type = sig.params[0];
        import_infos_.emplace(import.import_id, info);
    }
    return true;
}

bool Generator::stage1_value_type(U64 type_id, TypeInfo& out,
                                  const std::string& context,
                                  const char* role) {
    if (type_id == 0) {
        return malformed(context + ": " + role + " has no type id");
    }
    if (!type_info(type_id, out)) return false;
    if (is_stage1_value(out)) return true;
    if (out.cat == Cat::Pointer) {
        return unsupported(context + ": pointer " + std::string(role) +
                           " types are not supported in AOT stage 2A "
                           "(pointer values are stage 2B)");
    }
    if (out.cat == Cat::Reference) {
        return unsupported(context + ": reference " + std::string(role) +
                           " types are not supported in AOT stage 2A "
                           "(reference values are stage 2B)");
    }
    if (out.cat == Cat::Function) {
        return unsupported(context + ": function-value " + std::string(role) +
                           " types are not supported in AOT stage 2A "
                           "(function values are stage 2B)");
    }
    if (out.cat == Cat::Aggregate) {
        return unsupported(context + ": aggregate/array " + std::string(role) +
                           " types are not supported in AOT stage 2A "
                           "(aggregates are stage 2B)");
    }
    if (out.cat == Cat::Void) {
        return unsupported(context + ": void is not a value " + std::string(role) +
                           " type");
    }
    return unsupported(context + ": " + std::string(role) +
                       " type id " + std::to_string(type_id) +
                       " is not supported in AOT stage 2A");
}

bool Generator::stage1_internal_value_type(U64 type_id, TypeInfo& out,
                                           const std::string& context,
                                           const char* role) {
    if (type_id == 0) {
        return malformed(context + ": " + role + " has no type id");
    }
    if (!type_info(type_id, out)) return false;
    if (is_stage1_internal_value(out)) return true;
    if (out.cat == Cat::Reference) {
        return unsupported(context + ": reference " + std::string(role) +
                           " types are not supported in AOT stage 2A "
                           "(reference values are stage 2B)");
    }
    if (out.cat == Cat::Function) {
        return unsupported(context + ": function-value " + std::string(role) +
                           " types are not supported in AOT stage 2A "
                           "(function values are stage 2B)");
    }
    if (out.cat == Cat::Aggregate) {
        return unsupported(context + ": aggregate/array " + std::string(role) +
                           " types are not supported in AOT stage 2A "
                           "(aggregates are stage 2B)");
    }
    if (out.cat == Cat::Void) {
        return unsupported(context + ": void is not a value " + std::string(role) +
                           " type");
    }
    return unsupported(context + ": " + std::string(role) +
                       " type id " + std::to_string(type_id) +
                       " is not supported in AOT stage 2A");
}

bool Generator::same_internal_type(const TypeInfo& a, const TypeInfo& b) {
    if (a.cat == Cat::Pointer && b.cat == Cat::Pointer) {
        return same_internal_type_id(a.pointee, b.pointee);
    }
    if (a.cat == Cat::Reference && b.cat == Cat::Reference) {
        return same_internal_type_id(a.pointee, b.pointee);
    }
    return same_value_type(a, b);
}

bool Generator::same_internal_type_id(U64 a, U64 b) {
    if (a == b) return true;
    TypeInfo first;
    TypeInfo second;
    if (!type_info(a, first) || !type_info(b, second)) return false;
    return same_internal_type(first, second);
}

// Canonical AOT slot bits for a scalar constant under a stage-2A target type.
// The conversions mirror the D37 VM's PUSH_CONST/initial_global_value rules:
// F64 constants use the target float/double representation (F32 is rounded
// through single precision), an integer constant for a floating target is
// interpreted through the constant's declared bool/integer type (or as a
// signed 64-bit integer), and an F64 constant for a non-floating target is
// rounded to F32 first and then converted with the D37 scalar rules.
bool Generator::constant_bits_for_scalar(const rcif::Constant& constant,
                                         const TypeInfo& target,
                                         const std::string& context,
                                         const std::string& subject,
                                         U64& out_bits) {
    switch (constant.kind) {
    case rcif::ConstKind::Null:
        out_bits = 0;
        return true;
    case rcif::ConstKind::I64:
    case rcif::ConstKind::U64: {
        const U64 raw = constant.kind == rcif::ConstKind::I64
                            ? static_cast<U64>(constant.i64_value)
                            : constant.u64_value;
        if (target.cat == Cat::Bool) {
            out_bits = raw != 0 ? 1 : 0;
            return true;
        }
        if (target.cat == Cat::Int) {
            out_bits = normalize_int_bits(target, raw);
            return true;
        }
        if (target.cat == Cat::Float) {
            TypeInfo source;
            bool have_source = false;
            if (constant.type_ref != 0) {
                if (!type_info(constant.type_ref, source)) return false;
                have_source = source.cat == Cat::Bool || source.cat == Cat::Int;
            }
            double value = 0.0;
            if (have_source && source.cat == Cat::Bool) {
                value = raw != 0 ? 1.0 : 0.0;
            } else {
                const U64 normalized =
                    have_source ? normalize_int_bits(source, raw) : raw;
                value = static_cast<double>(
                    static_cast<std::int64_t>(normalized));
            }
            out_bits = target.bits == 32 ? canonical_f32_bits(value)
                                         : bits_from_double(value);
            return true;
        }
        return unsupported(context + ": " + subject +
                           " integer CONST cannot target " + target.text);
    }
    case rcif::ConstKind::F64: {
        const double value = constant.f64_value;
        if (target.cat == Cat::Float) {
            out_bits = target.bits == 32 ? canonical_f32_bits(value)
                                         : bits_from_double(value);
            return true;
        }
        // The D37 VM rounds an F64 constant to F32 before converting it to a
        // non-floating target.
        const U64 rounded = canonical_f32_bits(value);
        if (target.cat == Cat::Bool) {
            out_bits = double_from_bits(rounded) != 0.0 ? 1 : 0;
            return true;
        }
        if (target.cat == Cat::Int) {
            const double number = double_from_bits(rounded);
            if (!std::isfinite(number) ||
                number < -9223372036854775808.0 ||
                number >= 9223372036854775808.0) {
                return unsupported(context + ": " + subject +
                                   " floating-point CONST cannot be converted "
                                   "to " +
                                   target.text + " (out of range)");
            }
            out_bits = normalize_int_bits(
                target, static_cast<U64>(static_cast<std::int64_t>(number)));
            return true;
        }
        return unsupported(context + ": " + subject + " F64 CONST cannot target " +
                           target.text);
    }
    case rcif::ConstKind::String:
    case rcif::ConstKind::Bytes:
    case rcif::ConstKind::TypeRef:
        return unsupported(context + ": " + subject +
                           " uses a string/bytes/type-ref CONST, which AOT "
                           "stage 2A does not support");
    default:
        return malformed(context + ": " + subject +
                         " uses an unknown CONST kind " +
                         std::to_string(static_cast<unsigned>(constant.kind)));
    }
}

bool Generator::parse_function_type(U64 type_id, FunctionSig& out,
                                    const std::string& context) {
    if (type_id == 0) {
        return malformed(context + ": function type id is 0");
    }
    auto found = type_by_id_.find(type_id);
    if (found == type_by_id_.end()) {
        return malformed(context + ": function signature type id " +
                         std::to_string(type_id) + " is not in TYPES");
    }
    const rcif::TypeRecord& record = *found->second;
    if (record.kind == rcif::TypeKind::Method) {
        return unsupported(context +
                           ": method signatures are not supported in AOT "
                           "stage 2A");
    }
    if (record.kind != rcif::TypeKind::Function) {
        return malformed(context + ": type id " + std::to_string(type_id) +
                         " is not a Function type record");
    }
    bool have_return = false;
    for (const rcif::TypeItem& item : record.items) {
        if (item.role == rcif::TypeItemRole::Return) {
            if (have_return) {
                return malformed(context + ": Function type has multiple "
                                            "Return items");
            }
            have_return = true;
            if (item.type_id == 0) {
                out.return_type = 0;
                continue;
            }
            TypeInfo info;
            if (!type_info(item.type_id, info)) return false;
            if (info.cat == Cat::Void || is_stage1_value(info)) {
                out.return_type = item.type_id;
                continue;
            }
            if (info.cat == Cat::Pointer) {
                return unsupported(context + ": pointer return types are not "
                                              "supported in AOT stage 2A "
                                              "(pointer values are stage 2B)");
            }
            if (info.cat == Cat::Reference) {
                return unsupported(context + ": reference return types are not "
                                              "supported in AOT stage 2A "
                                              "(reference values are stage 2B)");
            }
            if (info.cat == Cat::Function) {
                return unsupported(context +
                                   ": function-value return types are not "
                                   "supported in AOT stage 2A (function "
                                   "values are stage 2B)");
            }
            if (info.cat == Cat::Aggregate) {
                return unsupported(context +
                                   ": aggregate/array return types are not "
                                   "supported in AOT stage 2A (aggregates "
                                   "are stage 2B)");
            }
            return unsupported(context + ": return type id " +
                               std::to_string(item.type_id) +
                               " is not supported in AOT stage 2A");
        }
        if (item.role == rcif::TypeItemRole::Parameter) {
            if (item.type_id == 0) {
                return malformed(context + ": Parameter item has no type");
            }
            TypeInfo info;
            if (!stage1_value_type(item.type_id, info, context,
                                   "parameter")) {
                return false;
            }
            out.params.push_back(item.type_id);
            continue;
        }
        return unsupported(context +
                           ": Function type contains a type item (role " +
                           std::to_string(
                               static_cast<unsigned>(item.role)) +
                           ") which AOT stage 2A does not support");
    }
    if (!have_return) {
        return malformed(context + ": Function type has no Return item");
    }
    return true;
}

bool Generator::prepare_functions() {
    std::unordered_set<U64> init_refs;
    for (const rcif::Global& global : globals_.globals) {
        if (global.init_kind == rcif::GlobalInitKind::Function) {
            init_refs.insert(global.init_ref);
        }
    }
    if (init_refs.size() > 1) {
        return unsupported("the program has " +
                           std::to_string(init_refs.size()) +
                           " distinct hidden global-init functions; AOT stage 2A "
                           "supports at most one");
    }
    if (!init_refs.empty()) init_func_id_ = *init_refs.begin();

    for (const rcif::Function& function : ir_.functions) {
        if (function.flags != 0) {
            return unsupported("function " +
                               std::to_string(function.func_id) +
                               " uses D17 function flags/template bodies, which "
                               "AOT stage 2A does not support");
        }
        if (!function.exceptions.empty()) {
            return unsupported("function " +
                               std::to_string(function.func_id) +
                               " has exception regions, which AOT stage 2A does "
                               "not support");
        }
        if (function.target_id !=
                static_cast<std::uint16_t>(rcif::TargetId::Portable) &&
            function.target_id !=
                static_cast<std::uint16_t>(rcif::TargetId::WindowsX64)) {
            return unsupported("function " +
                               std::to_string(function.func_id) +
                               " targets id " +
                               std::to_string(function.target_id) +
                               "; AOT stage 2A emits Windows x64 and supports "
                               "Portable/WindowsX64 functions only");
        }
        if (function.local_count > kMaxSlots) {
            return malformed("function " + std::to_string(function.func_id) +
                             " declares " +
                             std::to_string(function.local_count) +
                             " locals, beyond the AOT stage-2A limit");
        }

        FunctionPlan plan;
        plan.func_id = function.func_id;
        plan.symbol_id = function.symbol_id;
        plan.local_count = function.local_count;
        if (function.symbol_id == 0) {
            if (function.func_id != init_func_id_) {
                return unsupported(
                    "function " + std::to_string(function.func_id) +
                    " has symbol_id 0 but is not the hidden global-init "
                    "function referenced by GLOBALS");
            }
            plan.hidden_init = true;
            plan.name = "<hidden global-init>";
            plan.sig.return_type = 0;
        } else {
            auto symbol_found = symbol_by_id_.find(function.symbol_id);
            if (symbol_found == symbol_by_id_.end()) {
                return malformed("function " +
                                 std::to_string(function.func_id) +
                                 " names symbol id " +
                                 std::to_string(function.symbol_id) +
                                 " which is not in SYMBOLS");
            }
            const rcif::Symbol& symbol = *symbol_found->second;
            if (symbol.kind != rcif::SymbolKind::Function) {
                return malformed("function " +
                                 std::to_string(function.func_id) +
                                 " names symbol " +
                                 std::to_string(function.symbol_id) +
                                 " which is not a Function symbol");
            }
            if (symbol.definition_ref != function.func_id) {
                return malformed("function " +
                                 std::to_string(function.func_id) +
                                 " does not match symbol " +
                                 std::to_string(function.symbol_id) +
                                 " definition_ref " +
                                 std::to_string(symbol.definition_ref));
            }
            if ((symbol.flags &
                 (rcif::kSymbolFlagTemplateMember |
                  rcif::kSymbolFlagStaticLocal | rcif::kSymbolFlagOperator |
                  rcif::kSymbolFlagMethodConst)) != 0) {
                return unsupported("function symbol " +
                                   std::to_string(function.symbol_id) +
                                   " carries template/static/method flags that "
                                   "AOT stage 2A does not support");
            }
            if (!string_at(symbol.name_ref, plan.name)) {
                return malformed("function symbol " +
                                 std::to_string(function.symbol_id) +
                                 " name_ref " +
                                 std::to_string(symbol.name_ref) +
                                 " is outside STRINGS");
            }
            if (!parse_function_type(
                    symbol.signature_ref, plan.sig,
                    "function '" + plan.name + "' (func_id " +
                        std::to_string(function.func_id) + ")")) {
                return false;
            }
        }
        if (!plans_.emplace(function.func_id, plan).second) {
            return malformed("duplicate function id " +
                             std::to_string(function.func_id));
        }
    }

    if (init_func_id_ != 0) {
        auto found = plans_.find(init_func_id_);
        if (found == plans_.end()) {
            return malformed("GLOBALS references hidden global-init function id " +
                             std::to_string(init_func_id_) +
                             " which is not in IR");
        }
        if (!found->second.hidden_init) {
            return unsupported("the global-init function referenced by GLOBALS "
                               "(function id " +
                               std::to_string(init_func_id_) +
                               ") is not the hidden symbol-less init function");
        }
    }
    return true;
}

bool Generator::prepare_globals() {
    for (const rcif::Global& global : globals_.globals) {
        if (global.flags != 0) {
            return unsupported("global " + std::to_string(global.global_id) +
                               " has static-local/thread-local/init-guard flags "
                               "(0x" + hex64(global.flags) +
                               "), which AOT stage 2A does not support");
        }
        auto symbol_found = symbol_by_id_.find(global.symbol_id);
        if (symbol_found == symbol_by_id_.end()) {
            return malformed("global " + std::to_string(global.global_id) +
                             " names symbol id " +
                             std::to_string(global.symbol_id) +
                             " which is not in SYMBOLS");
        }
        const rcif::Symbol& symbol = *symbol_found->second;
        if (symbol.kind != rcif::SymbolKind::Global) {
            return malformed("global " + std::to_string(global.global_id) +
                             " names symbol " +
                             std::to_string(global.symbol_id) +
                             " which is not a Global symbol");
        }
        if (symbol.definition_ref != global.global_id) {
            return malformed("global " + std::to_string(global.global_id) +
                             " does not match symbol " +
                             std::to_string(global.symbol_id) +
                             " definition_ref " +
                             std::to_string(symbol.definition_ref));
        }
        if ((symbol.flags &
             (rcif::kSymbolFlagThreadLocal | rcif::kSymbolFlagStaticLocal |
              rcif::kSymbolFlagTemplateMember | rcif::kSymbolFlagOperator |
              rcif::kSymbolFlagMethodConst)) != 0) {
            return unsupported("global symbol " +
                               std::to_string(global.symbol_id) +
                               " carries thread-local/static/template/method "
                               "flags that AOT stage 2A does not support");
        }
        std::string name;
        if (!string_at(symbol.name_ref, name)) {
            return malformed("global symbol " +
                             std::to_string(global.symbol_id) + " name_ref " +
                             std::to_string(symbol.name_ref) +
                             " is outside STRINGS");
        }
        GlobalPlan plan;
        plan.record = &global;
        plan.symbol = &symbol;
        plan.name = name;
        if (!stage1_value_type(global.type_id, plan.type,
                               "global '" + name + "' (global_id " +
                                   std::to_string(global.global_id) + ")",
                               "global")) {
            return false;
        }
        switch (global.init_kind) {
        case rcif::GlobalInitKind::Zero:
            break;
        case rcif::GlobalInitKind::Const: {
            const rcif::Constant* constant = find_constant(global.init_ref);
            if (constant == nullptr) {
                return malformed("global '" + name + "' init_ref " +
                                 std::to_string(global.init_ref) +
                                 " is not in CONST");
            }
            U64 bits = 0;
            if (!constant_bits_for_scalar(
                    *constant, plan.type,
                    "global '" + name + "' (global_id " +
                        std::to_string(global.global_id) + ")",
                    "initializer", bits)) {
                return false;
            }
            if (constant->type_ref != 0) {
                TypeInfo const_type;
                if (!type_info(constant->type_ref, const_type)) return false;
                if (!same_value_type(const_type, plan.type)) {
                    return malformed("global '" + name +
                                     "' CONST type does not match the global's "
                                     "type");
                }
            }
            plan.init_bits = bits;
            break;
        }
        case rcif::GlobalInitKind::Function:
            if (init_func_id_ == 0 || global.init_ref != init_func_id_) {
                return malformed("global '" + name + "' init_kind Function "
                                 "init_ref " +
                                 std::to_string(global.init_ref) +
                                 " does not match the hidden global-init "
                                 "function");
            }
            {
                auto init_plan = plans_.find(init_func_id_);
                if (init_plan == plans_.end() || !init_plan->second.hidden_init) {
                    return unsupported("global '" + name +
                                       "' is initialized by a function that is "
                                       "not the hidden symbol-less init "
                                       "function");
                }
            }
            break;
        default:
            return malformed("global '" + name + "' has unknown init_kind " +
                             std::to_string(static_cast<unsigned>(
                                 global.init_kind)));
        }
        if (!global_of_symbol_.emplace(global.symbol_id, global.global_id)
                 .second) {
            return malformed("two Global records share symbol id " +
                             std::to_string(global.symbol_id));
        }
        if (!global_plans_.emplace(global.global_id, plan).second) {
            return malformed("duplicate global id " +
                             std::to_string(global.global_id));
        }
    }

    // Every Global symbol must resolve to its Global record.
    for (const rcif::Symbol& symbol : symbols_.symbols) {
        if (symbol.kind != rcif::SymbolKind::Global) continue;
        auto found = global_by_id_.find(symbol.definition_ref);
        if (found == global_by_id_.end()) {
            return malformed("Global symbol " +
                             std::to_string(symbol.symbol_id) +
                             " definition_ref " +
                             std::to_string(symbol.definition_ref) +
                             " is not in GLOBALS");
        }
        if (found->second->symbol_id != symbol.symbol_id) {
            return malformed("Global symbol " +
                             std::to_string(symbol.symbol_id) +
                             " does not match its GLOBALS record");
        }
    }
    return true;
}

bool Generator::prepare_symbols() {
    for (const rcif::Symbol& symbol : symbols_.symbols) {
        if (symbol.kind == rcif::SymbolKind::Global) continue;
        if (symbol.kind != rcif::SymbolKind::Function) {
            return unsupported("symbol " + std::to_string(symbol.symbol_id) +
                               " has kind " +
                               std::to_string(static_cast<unsigned>(symbol.kind)) +
                               ", which AOT stage 2A does not support");
        }
        if ((symbol.flags &
             (rcif::kSymbolFlagTemplateMember | rcif::kSymbolFlagStaticLocal |
              rcif::kSymbolFlagOperator | rcif::kSymbolFlagMethodConst)) != 0) {
            return unsupported("function symbol " +
                               std::to_string(symbol.symbol_id) +
                               " carries template/static/method flags that AOT "
                               "stage 2A does not support");
        }
        auto function = function_by_id_.find(symbol.definition_ref);
        if (function == function_by_id_.end()) {
            return malformed("Function symbol " +
                             std::to_string(symbol.symbol_id) +
                             " definition_ref " +
                             std::to_string(symbol.definition_ref) +
                             " is not an IR function id");
        }
        if (function->second->symbol_id != symbol.symbol_id) {
            return malformed("Function symbol " +
                             std::to_string(symbol.symbol_id) +
                             " does not match its IR function record");
        }
        if (plans_.at(function->first).hidden_init) {
            return malformed("Function symbol " +
                             std::to_string(symbol.symbol_id) +
                             " names the hidden global-init function");
        }
        std::string name;
        if (!string_at(symbol.name_ref, name)) {
            return malformed("function symbol " +
                             std::to_string(symbol.symbol_id) + " name_ref " +
                             std::to_string(symbol.name_ref) +
                             " is outside STRINGS");
        }
        if (!function_of_symbol_.emplace(symbol.symbol_id, function->first)
                 .second) {
            return unsupported("multiple target variants for function symbol " +
                               std::to_string(symbol.symbol_id) +
                               " are not supported by AOT stage 2A");
        }
    }
    return true;
}

bool Generator::prepare_entry() {
    std::vector<U64> candidates;
    for (const rcif::Symbol& symbol : symbols_.symbols) {
        if (symbol.kind != rcif::SymbolKind::Function) continue;
        std::string name;
        if (!string_at(symbol.name_ref, name)) continue;
        if (name != "main") continue;
        auto found = function_of_symbol_.find(symbol.symbol_id);
        if (found == function_of_symbol_.end()) continue;
        if (std::find(candidates.begin(), candidates.end(), found->second) ==
            candidates.end()) {
            candidates.push_back(found->second);
        }
    }
    if (candidates.empty()) {
        return unsupported("entry function 'main' is not defined; AOT stage 2A "
                           "requires a user main function");
    }
    if (candidates.size() > 1) {
        return unsupported("entry function 'main' is ambiguous (" +
                           std::to_string(candidates.size()) +
                           " definitions); AOT stage 2A needs exactly one");
    }
    main_func_id_ = candidates.front();
    FunctionPlan& plan = plans_.at(main_func_id_);
    plan.is_main = true;
    if (!plan.sig.params.empty()) {
        return unsupported("stage-2A AOT entry main() must take no parameters");
    }
    TypeInfo result;
    if (!type_info(plan.sig.return_type, result)) return false;
    if (result.cat != Cat::Int) {
        return unsupported("stage-2A AOT entry main() must return an integer "
                           "scalar type (got " +
                           result.text + ")");
    }
    return true;
}

bool Generator::type_info(U64 type_id, TypeInfo& out) {
    if (type_id == 0) {
        out = TypeInfo{};
        out.cat = Cat::Void;
        out.text = "void";
        return true;
    }
    auto cached = type_cache_.find(type_id);
    if (cached != type_cache_.end()) {
        out = cached->second;
        return true;
    }
    auto found = type_by_id_.find(type_id);
    if (found == type_by_id_.end()) {
        return malformed("type id " + std::to_string(type_id) +
                         " is not in the D17 TYPES table");
    }
    if (!type_visiting_.insert(type_id).second) {
        return malformed("type id " + std::to_string(type_id) +
                         " participates in a by-value type cycle");
    }
    const rcif::TypeRecord& record = *found->second;
    auto bad = [&](const std::string& message) -> bool {
        type_visiting_.erase(type_id);
        return malformed(message);
    };
    auto nested = [&](U64 child_id, TypeInfo& child) -> bool {
        if (!type_info(child_id, child)) {
            type_visiting_.erase(type_id);
            return false;
        }
        return true;
    };

    TypeInfo info;
    switch (record.kind) {
    case rcif::TypeKind::Void:
        info.cat = Cat::Void;
        info.text = "void";
        break;
    case rcif::TypeKind::Bool:
        info.cat = Cat::Bool;
        info.bits = 1;
        info.text = "bool";
        break;
    case rcif::TypeKind::Char:
        info.cat = Cat::Int;
        info.bits = 8;
        info.is_unsigned = (record.flags & rcif::kTypeFlagUnsigned) != 0;
        info.text = info.is_unsigned ? "unsigned char" : "signed char";
        break;
    case rcif::TypeKind::Short:
        info.cat = Cat::Int;
        info.bits = 16;
        info.is_unsigned = (record.flags & rcif::kTypeFlagUnsigned) != 0;
        info.text = info.is_unsigned ? "unsigned short" : "short";
        break;
    case rcif::TypeKind::Int:
        info.cat = Cat::Int;
        info.bits = 32;
        info.is_unsigned = (record.flags & rcif::kTypeFlagUnsigned) != 0;
        info.text = info.is_unsigned ? "unsigned int" : "int";
        break;
    case rcif::TypeKind::Long:
        info.cat = Cat::Int;
        info.bits = 64;
        info.is_unsigned = (record.flags & rcif::kTypeFlagUnsigned) != 0;
        info.text = info.is_unsigned ? "unsigned long" : "long";
        break;
    case rcif::TypeKind::Float:
        info.cat = Cat::Float;
        info.bits = 32;
        info.text = "float";
        break;
    case rcif::TypeKind::Double:
        info.cat = Cat::Float;
        info.bits = 64;
        info.text = "double";
        break;
    case rcif::TypeKind::Enum: {
        if (record.base_type_id == 0) {
            info.cat = Cat::Int;
            info.bits = 32;
            info.is_unsigned = false;
            info.text = "enum";
            break;
        }
        TypeInfo base;
        if (!nested(record.base_type_id, base)) return false;
        if (base.cat != Cat::Int) {
            return bad("enum type id " + std::to_string(type_id) +
                       " has a non-integer base type (" + base.text + ")");
        }
        info.cat = Cat::Int;
        info.bits = base.bits;
        info.is_unsigned = base.is_unsigned;
        info.text = "enum";
        break;
    }
    case rcif::TypeKind::Nominal: {
        if (record.base_type_id == 0) {
            return bad("nominal type id " + std::to_string(type_id) +
                       " has no underlying type");
        }
        TypeInfo base;
        if (!nested(record.base_type_id, base)) return false;
        info = base;
        if (info.cat == Cat::Other) {
            return bad("nominal type id " + std::to_string(type_id) +
                       " has an unsupported underlying type");
        }
        info.text = "nominal(" + base.text + ")";
        break;
    }
    case rcif::TypeKind::Pointer: {
        if (record.base_type_id == 0) {
            return bad("pointer type id " + std::to_string(type_id) +
                       " has no pointee type");
        }
        TypeInfo base;
        if (!nested(record.base_type_id, base)) return false;
        info.cat = Cat::Pointer;
        info.pointee = record.base_type_id;
        info.text = "pointer";
        break;
    }
    case rcif::TypeKind::Reference:
    case rcif::TypeKind::RvalueReference: {
        if (record.base_type_id == 0) {
            return bad("reference type id " + std::to_string(type_id) +
                       " has no target type");
        }
        TypeInfo base;
        if (!nested(record.base_type_id, base)) return false;
        info.cat = Cat::Reference;
        info.pointee = record.base_type_id;
        info.text = "reference";
        break;
    }
    case rcif::TypeKind::Function:
        info.cat = Cat::Function;
        info.text = "function";
        break;
    case rcif::TypeKind::Method:
        info.cat = Cat::Function;
        info.method = true;
        info.text = "method";
        break;
    case rcif::TypeKind::Struct:
        info.cat = Cat::Aggregate;
        info.text = "struct";
        break;
    case rcif::TypeKind::Class:
        info.cat = Cat::Aggregate;
        info.text = "class";
        break;
    case rcif::TypeKind::Array: {
        if (record.base_type_id == 0) {
            return bad("array type id " + std::to_string(type_id) +
                       " has no element type");
        }
        TypeInfo element;
        if (!nested(record.base_type_id, element)) return false;
        info.cat = Cat::Aggregate;
        info.text = "array";
        break;
    }
    case rcif::TypeKind::TypeParam:
        info.cat = Cat::Other;
        info.text = "type parameter";
        break;
    case rcif::TypeKind::Group:
        info.cat = Cat::Other;
        info.text = "type group";
        break;
    case rcif::TypeKind::Pack:
        info.cat = Cat::Other;
        info.text = "type pack";
        break;
    default:
        info.cat = Cat::Other;
        info.text = "unknown type kind";
        break;
    }
    type_visiting_.erase(type_id);
    if (info.cat == Cat::Other && info.text == "unknown type kind") {
        return unsupported("type id " + std::to_string(type_id) +
                           " has an unsupported type kind");
    }
    type_cache_.emplace(type_id, info);
    out = info;
    return true;
}

// ---------------------------------------------------------------------------
// Stack-effect validation and frame analysis
// ---------------------------------------------------------------------------

std::string Generator::function_context(const FunctionPlan& plan, U64 block_id,
                                        std::size_t instruction_index,
                                        std::uint16_t opcode) const {
    std::ostringstream text;
    text << "function '" << plan.name << "' (func_id " << plan.func_id
         << ") block " << block_id << " instruction " << instruction_index
         << " (" << opcode_name(opcode) << ")";
    return text.str();
}

bool Generator::compute_stack(const rcif::Function& function,
                              FunctionPlan& plan) {
    if (function.blocks.empty()) {
        return malformed("function '" + plan.name + "' (func_id " +
                         std::to_string(plan.func_id) + ") has no blocks");
    }
    U64 max_depth = 0;
    std::unordered_set<U64> block_ids;
    for (const rcif::Block& block : function.blocks) {
        if (!block_ids.insert(block.block_id).second) {
            return malformed("function '" + plan.name + "' has duplicate block "
                             "id " + std::to_string(block.block_id));
        }
        if (block.instructions.empty()) {
            return malformed("function '" + plan.name + "' block " +
                             std::to_string(block.block_id) + " is empty");
        }
        U64 depth = 0;
        for (std::size_t index = 0; index < block.instructions.size();
             ++index) {
            const rcif::Instruction& instruction = block.instructions[index];
            const std::string context = function_context(
                plan, block.block_id, index, instruction.opcode);
            const bool is_terminator =
                rcif::is_terminator_opcode(instruction.opcode);
            if (instruction.flags != 0) {
                return unsupported(context +
                                   ": D17 instruction flags (0x" +
                                   hex64(instruction.flags) +
                                   ") indicate checked/other semantics that "
                                   "AOT stage 2A does not implement");
            }
            if (is_terminator && index + 1 != block.instructions.size()) {
                return malformed(context +
                                 ": block terminator is not the last "
                                 "instruction");
            }
            auto need = [&](U64 count) -> bool {
                if (depth < count) {
                    return malformed(context +
                                     ": evaluation stack underflow");
                }
                return true;
            };
            switch (static_cast<rcif::Opcode>(instruction.opcode)) {
            case rcif::Opcode::Nop:
                break;
            case rcif::Opcode::Const:
            case rcif::Opcode::Arg:
            case rcif::Opcode::Local:
            case rcif::Opcode::Global:
            case rcif::Opcode::AddrLocal:
            case rcif::Opcode::AddrGlobal:
                ++depth;
                break;
            case rcif::Opcode::Load:
                if (!need(1)) return false;
                break;
            case rcif::Opcode::Store:
                if (!need(2)) return false;
                depth -= 2;
                break;
            case rcif::Opcode::Add:
            case rcif::Opcode::Sub:
            case rcif::Opcode::Mul:
            case rcif::Opcode::Div:
            case rcif::Opcode::Mod:
            case rcif::Opcode::And:
            case rcif::Opcode::Or:
            case rcif::Opcode::Xor:
            case rcif::Opcode::Shl:
            case rcif::Opcode::Shr:
            case rcif::Opcode::Eq:
            case rcif::Opcode::Ne:
            case rcif::Opcode::Lt:
            case rcif::Opcode::Le:
            case rcif::Opcode::Gt:
            case rcif::Opcode::Ge:
                if (!need(2)) return false;
                --depth;
                break;
            case rcif::Opcode::Neg:
            case rcif::Opcode::Not:
            case rcif::Opcode::Lnot:
            case rcif::Opcode::Cast:
                if (!need(1)) return false;
                break;
            case rcif::Opcode::Call: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::SymbolId) {
                    return malformed(context +
                                     ": CALL expects one SymbolId operand");
                }
                auto callee =
                    function_of_symbol_.find(instruction.operands[0].value);
                if (callee == function_of_symbol_.end()) {
                    return malformed(context + ": CALL symbol " +
                                     std::to_string(
                                         instruction.operands[0].value) +
                                     " does not name a defined function");
                }
                const U64 argc =
                    plans_.at(callee->second).sig.params.size();
                if (!need(argc)) return false;
                depth -= argc;
                if (instruction.type_ref != 0) ++depth;
                break;
            }
            case rcif::Opcode::CallNative: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::ImportId) {
                    return malformed(context +
                                     ": CALL_NATIVE expects one ImportId "
                                     "operand");
                }
                auto import =
                    import_infos_.find(instruction.operands[0].value);
                if (import == import_infos_.end()) {
                    return malformed(context + ": CALL_NATIVE import " +
                                     std::to_string(
                                         instruction.operands[0].value) +
                                     " is not a supported import");
                }
                const U64 argc = import->second.param_count;
                if (!need(argc)) return false;
                depth -= argc;
                if (instruction.type_ref != 0) ++depth;
                break;
            }
            case rcif::Opcode::Ret:
                if (instruction.type_ref != 0) {
                    if (!need(1)) return false;
                    --depth;
                }
                break;
            case rcif::Opcode::Br:
                break;
            case rcif::Opcode::CondBr:
                if (!need(1)) return false;
                --depth;
                break;
            case rcif::Opcode::Pop:
            case rcif::Opcode::Exit:
                if (!need(1)) return false;
                --depth;
                break;
            case rcif::Opcode::Unreachable:
                break;
            default:
                return unsupported(context + ": D17 opcode " +
                                   opcode_name(instruction.opcode) +
                                   " is not supported by AOT stage 2A");
            }
            if (depth > max_depth) max_depth = depth;
            if (depth > kMaxSlots) {
                return malformed(context +
                                 ": evaluation stack depth exceeds the AOT "
                                 "stage-2A limit");
            }
            if (is_terminator && depth != 0) {
                return malformed(context +
                                 ": block terminator leaves " +
                                 std::to_string(depth) +
                                 " value(s) on the evaluation stack");
            }
        }
        if (!rcif::is_terminator_opcode(block.instructions.back().opcode)) {
            return malformed("function '" + plan.name + "' block " +
                             std::to_string(block.block_id) +
                             " does not end with a terminator");
        }
    }
    plan.max_stack = max_depth;
    if (plan.local_count > kMaxSlots ||
        plan.max_stack > kMaxSlots - plan.local_count) {
        return malformed("function '" + plan.name +
                         "' frame exceeds the AOT stage-2A slot limit");
    }
    return true;
}

bool Generator::compute_all_stacks() {
    for (const rcif::Function& function : ir_.functions) {
        auto plan = plans_.find(function.func_id);
        if (plan == plans_.end()) {
            return malformed("function " + std::to_string(function.func_id) +
                             " has no prepared plan");
        }
        if (!compute_stack(function, plan->second)) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Assembly emission
// ---------------------------------------------------------------------------

std::string Generator::global_label(U64 global_id) const {
    return ".Lrc_g_" + std::to_string(global_id);
}

std::string Generator::function_label(U64 func_id) const {
    return ".Lrc_fn_" + std::to_string(func_id);
}

bool Generator::global_for_symbol(U64 symbol_id, U64& global_id,
                                  std::string& context) const {
    auto found = global_of_symbol_.find(symbol_id);
    if (found == global_of_symbol_.end()) {
        context = "symbol id " + std::to_string(symbol_id) +
                  " is not a Global symbol";
        return false;
    }
    global_id = found->second;
    return true;
}

bool Generator::emit_function(const rcif::Function& function,
                              const FunctionPlan& plan, std::string& out) {
    const U64 slots = plan.local_count + plan.max_stack;
    if (slots > kMaxSlots) {
        return malformed("function '" + plan.name +
                         "' frame is too large for AOT stage 2A");
    }
    const U64 slot_bytes = slots * 8;
    const U64 aligned_bytes = (slot_bytes + 15) & ~U64{15};
    const U64 frame_bytes = aligned_bytes + 32; // Windows x64 shadow space

    std::ostringstream body;
    auto line = [&](const std::string& text) {
        body << "    " << text << "\n";
    };
    auto label = [&](const std::string& text) { body << text << ":\n"; };

    const std::string fn_label = function_label(plan.func_id);
    std::unordered_set<U64> block_ids;
    for (const rcif::Block& block : function.blocks) {
        block_ids.insert(block.block_id);
    }

    auto local_disp = [&](U64 slot) -> U64 { return 8 * (slot + 1); };
    auto stack_disp = [&](U64 depth) -> U64 {
        return 8 * (plan.local_count + depth + 1);
    };
    auto emit_normalize = [&](const TypeInfo& info) {
        if (info.cat == Cat::Bool) {
            line("test rax, rax");
            line("setne al");
            line("movzx eax, al");
        } else if (info.cat == Cat::Int) {
            if (info.bits == 8) {
                line(info.is_unsigned ? "movzx eax, al" : "movsx rax, al");
            } else if (info.bits == 16) {
                line(info.is_unsigned ? "movzx eax, ax" : "movsx rax, ax");
            } else if (info.bits == 32) {
                line(info.is_unsigned ? "mov eax, eax" : "movsxd rax, eax");
            }
        }
    };
    auto emit_load_mem = [&](const std::string& mem, const TypeInfo& info) {
        if (info.cat == Cat::Bool) {
            line("movzx eax, byte ptr " + mem);
            line("test rax, rax");
            line("setne al");
            line("movzx eax, al");
        } else if (info.cat == Cat::Int) {
            switch (info.bits) {
            case 8:
                line(info.is_unsigned ? "movzx eax, byte ptr " + mem
                                      : "movsx rax, byte ptr " + mem);
                break;
            case 16:
                line(info.is_unsigned ? "movzx eax, word ptr " + mem
                                      : "movsx rax, word ptr " + mem);
                break;
            case 32:
                line(info.is_unsigned ? "mov eax, dword ptr " + mem
                                      : "movsxd rax, dword ptr " + mem);
                break;
            case 64:
                line("mov rax, qword ptr " + mem);
                break;
            default:
                break;
            }
        } else if (info.cat == Cat::Float) {
            // Canonical float/double slot form: the 8-byte IEEE-754 double
            // bit pattern (F32 values are already rounded to single and
            // widened).
            line("mov rax, qword ptr " + mem);
        } else {
            line("mov rax, qword ptr " + mem);
        }
    };
    auto emit_store_mem = [&](const std::string& mem, const TypeInfo& info) {
        if (info.cat == Cat::Bool) {
            line("mov byte ptr " + mem + ", al");
        } else if (info.cat == Cat::Int) {
            switch (info.bits) {
            case 8:
                line("mov byte ptr " + mem + ", al");
                break;
            case 16:
                line("mov word ptr " + mem + ", ax");
                break;
            case 32:
                line("mov dword ptr " + mem + ", eax");
                break;
            default:
                line("mov qword ptr " + mem + ", rax");
                break;
            }
        } else if (info.cat == Cat::Float) {
            // Store the canonical 8-byte double bit pattern (see load above).
            line("mov qword ptr " + mem + ", rax");
        } else {
            line("mov qword ptr " + mem + ", rax");
        }
    };

    label(fn_label);
    line("push rbp");
    line("mov rbp, rsp");
    line("sub rsp, " + std::to_string(frame_bytes));

    std::vector<StackValue> stack;
    U64 trap_counter = 0;
    const U64 fn_number = plan.func_id;

    for (const rcif::Block& block : function.blocks) {
        if (!stack.empty()) {
            return malformed("function '" + plan.name +
                             "' evaluation stack crosses a block boundary");
        }
        label(fn_label + "_b" + std::to_string(block.block_id));
        for (std::size_t index = 0; index < block.instructions.size();
             ++index) {
            const rcif::Instruction& instruction = block.instructions[index];
            const std::string context = function_context(
                plan, block.block_id, index, instruction.opcode);
            auto push_result = [&](U64 type_id, const TypeInfo& info) -> bool {
                const U64 depth = stack.size();
                line("mov qword ptr [rbp - " +
                     std::to_string(stack_disp(depth)) + "], rax");
                stack.push_back(StackValue{type_id, depth, info});
                return true;
            };
            auto pop_value = [&](StackValue& out) -> bool {
                if (stack.empty()) {
                    return malformed(context +
                                     ": evaluation stack underflow");
                }
                out = stack.back();
                stack.pop_back();
                return true;
            };
            switch (static_cast<rcif::Opcode>(instruction.opcode)) {
            case rcif::Opcode::Nop: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": NOP has operands");
                }
                if (instruction.type_ref != 0) {
                    return malformed(context + ": NOP has a type");
                }
                break;
            }
            case rcif::Opcode::Const: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::ConstId) {
                    return malformed(context + ": CONST expects one ConstId "
                                              "operand");
                }
                const rcif::Constant* constant =
                    find_constant(instruction.operands[0].value);
                if (constant == nullptr) {
                    return malformed(context + ": constant id " +
                                     std::to_string(
                                         instruction.operands[0].value) +
                                     " is not in CONST");
                }
                if (instruction.type_ref != 0 && constant->type_ref != 0 &&
                    instruction.type_ref != constant->type_ref) {
                    return malformed(context + ": CONST type_ref " +
                                     std::to_string(instruction.type_ref) +
                                     " disagrees with the constant's type_ref " +
                                     std::to_string(constant->type_ref));
                }
                const U64 type_id = instruction.type_ref != 0
                                        ? instruction.type_ref
                                        : constant->type_ref;
                if (type_id == 0) {
                    return malformed(context + ": CONST has no value type");
                }
                TypeInfo info;
                if (!type_info(type_id, info)) return false;
                if (!is_stage1_value(info)) {
                    if (info.cat == Cat::Pointer ||
                        info.cat == Cat::Function) {
                        return unsupported(
                            context +
                            ": pointer/function CONST values are not "
                            "supported in AOT stage 2A (pointer/function "
                            "values are stage 2B)");
                    }
                    return unsupported(context + ": CONST type " + info.text +
                                       " is not supported in AOT stage 2A");
                }
                U64 bits = 0;
                if (!constant_bits_for_scalar(
                        *constant, info, context,
                        "constant id " +
                            std::to_string(instruction.operands[0].value),
                        bits)) {
                    return false;
                }
                line("movabs rax, 0x" + hex64(bits));
                emit_normalize(info);
                if (!push_result(type_id, info)) return false;
                break;
            }
            case rcif::Opcode::Arg: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::Immediate) {
                    return malformed(context +
                                     ": ARG expects one Immediate operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": ARG has no type");
                }
                const U64 arg_index = instruction.operands[0].value;
                if (arg_index >= plan.sig.params.size()) {
                    return malformed(context + ": ARG index " +
                                     std::to_string(arg_index) +
                                     " is outside the " +
                                     std::to_string(plan.sig.params.size()) +
                                     " parameter slots of the function");
                }
                TypeInfo info;
                if (!stage1_value_type(instruction.type_ref, info, context,
                                       "argument")) {
                    return false;
                }
                TypeInfo param;
                if (!type_info(plan.sig.params[arg_index], param)) {
                    return false;
                }
                if (!same_value_type(info, param)) {
                    return malformed(context +
                                     ": ARG type does not match the declared "
                                     "parameter type");
                }
                line("mov rax, qword ptr [rbp + " +
                     std::to_string(16 + 8 * arg_index) + "]");
                emit_normalize(info);
                if (!push_result(instruction.type_ref, info)) return false;
                break;
            }
            case rcif::Opcode::Local: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::Immediate) {
                    return malformed(context +
                                     ": LOCAL expects one Immediate operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": LOCAL has no type");
                }
                const U64 slot = instruction.operands[0].value;
                if (slot >= plan.local_count) {
                    return malformed(context + ": local slot " +
                                     std::to_string(slot) +
                                     " is outside local_count " +
                                     std::to_string(plan.local_count));
                }
                TypeInfo info;
                if (!stage1_internal_value_type(instruction.type_ref, info,
                                                context, "local")) {
                    return false;
                }
                emit_load_mem("[rbp - " + std::to_string(local_disp(slot)) +
                                  "]",
                              info);
                if (!push_result(instruction.type_ref, info)) return false;
                break;
            }
            case rcif::Opcode::Global: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::SymbolId) {
                    return malformed(context +
                                     ": GLOBAL expects one SymbolId operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": GLOBAL has no type");
                }
                U64 global_id = 0;
                std::string why;
                if (!global_for_symbol(instruction.operands[0].value, global_id,
                                       why)) {
                    return malformed(context + ": " + why);
                }
                const GlobalPlan& global = global_plans_.at(global_id);
                TypeInfo info;
                if (!stage1_value_type(instruction.type_ref, info, context,
                                       "global")) {
                    return false;
                }
                if (!same_value_type(info, global.type)) {
                    return malformed(context +
                                     ": GLOBAL type does not match the "
                                     "declared global type");
                }
                line("lea r10, [rip + " + global_label(global_id) + "]");
                emit_load_mem("[r10]", info);
                if (!push_result(instruction.type_ref, info)) return false;
                break;
            }
            case rcif::Opcode::Load: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": LOAD has operands");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": LOAD has no result type");
                }
                StackValue address;
                if (!pop_value(address)) return false;
                TypeInfo address_info;
                if (!type_info(address.type_id, address_info)) return false;
                if (address_info.cat != Cat::Pointer) {
                    return unsupported(context + ": LOAD of a " +
                                       address_info.text +
                                       " value is not supported in AOT stage 2A");
                }
                TypeInfo pointee;
                if (!type_info(address_info.pointee, pointee)) return false;
                if (!is_stage1_internal_value(pointee)) {
                    return unsupported(context + ": LOAD of " + pointee.text +
                                       " through a pointer is not supported in "
                                       "AOT stage 2A");
                }
                TypeInfo result;
                if (!stage1_internal_value_type(instruction.type_ref, result,
                                                context, "load result")) {
                    return false;
                }
                if (!same_internal_type(pointee, result)) {
                    return malformed(context +
                                     ": LOAD result type does not match the "
                                     "address's pointee type");
                }
                line("mov r10, qword ptr [rbp - " +
                     std::to_string(stack_disp(address.depth)) + "]");
                emit_load_mem("[r10]", result);
                if (!push_result(instruction.type_ref, result)) return false;
                break;
            }
            case rcif::Opcode::Store: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": STORE has operands");
                }
                StackValue address;
                if (!pop_value(address)) return false;
                TypeInfo address_info;
                if (!type_info(address.type_id, address_info)) return false;
                if (address_info.cat != Cat::Pointer) {
                    return unsupported(context + ": STORE through a " +
                                       address_info.text +
                                       " value is not supported in AOT stage 2A");
                }
                TypeInfo pointee;
                if (!type_info(address_info.pointee, pointee)) return false;
                StackValue value;
                if (!pop_value(value)) return false;
                TypeInfo value_info;
                if (!type_info(value.type_id, value_info)) return false;
                if (!is_stage1_internal_value(value_info)) {
                    return unsupported(context + ": STORE of a " +
                                       value_info.text +
                                       " value is not supported in AOT stage 2A");
                }
                if (!is_stage1_internal_value(pointee) ||
                    !same_internal_type(pointee, value_info)) {
                    return malformed(context +
                                     ": STORE value type does not match the "
                                     "address's pointee type");
                }
                line("mov r10, qword ptr [rbp - " +
                     std::to_string(stack_disp(address.depth)) + "]");
                line("mov rax, qword ptr [rbp - " +
                     std::to_string(stack_disp(value.depth)) + "]");
                emit_normalize(pointee);
                emit_store_mem("[r10]", pointee);
                break;
            }
            case rcif::Opcode::AddrLocal: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::Immediate) {
                    return malformed(context + ": ADDR_LOCAL expects one "
                                              "Immediate operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": ADDR_LOCAL has no pointer "
                                              "type");
                }
                const U64 slot = instruction.operands[0].value;
                if (slot >= plan.local_count) {
                    return malformed(context + ": local slot " +
                                     std::to_string(slot) +
                                     " is outside local_count " +
                                     std::to_string(plan.local_count));
                }
                TypeInfo pointer;
                if (!type_info(instruction.type_ref, pointer)) return false;
                if (pointer.cat != Cat::Pointer) {
                    return malformed(context + ": ADDR_LOCAL type " +
                                     pointer.text + " is not a pointer type");
                }
                TypeInfo pointee;
                if (!type_info(pointer.pointee, pointee)) return false;
                if (!is_stage1_internal_value(pointee)) {
                    return unsupported(context + ": address of " + pointee.text +
                                       " is not supported in AOT stage 2A");
                }
                line("lea rax, [rbp - " + std::to_string(local_disp(slot)) +
                     "]");
                if (!push_result(instruction.type_ref, pointer)) return false;
                break;
            }
            case rcif::Opcode::AddrGlobal: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::SymbolId) {
                    return malformed(context + ": ADDR_GLOBAL expects one "
                                              "SymbolId operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": ADDR_GLOBAL has no pointer "
                                              "type");
                }
                U64 global_id = 0;
                std::string why;
                if (!global_for_symbol(instruction.operands[0].value, global_id,
                                       why)) {
                    return malformed(context + ": " + why);
                }
                TypeInfo pointer;
                if (!type_info(instruction.type_ref, pointer)) return false;
                if (pointer.cat != Cat::Pointer) {
                    return malformed(context + ": ADDR_GLOBAL type " +
                                     pointer.text + " is not a pointer type");
                }
                TypeInfo pointee;
                if (!type_info(pointer.pointee, pointee)) return false;
                const GlobalPlan& global = global_plans_.at(global_id);
                if (!is_stage1_value(pointee) ||
                    !same_value_type(pointee, global.type)) {
                    return unsupported(context + ": address of global '" +
                                       global.name +
                                       "' is not supported in AOT stage 2A");
                }
                line("lea rax, [rip + " + global_label(global_id) + "]");
                if (!push_result(instruction.type_ref, pointer)) return false;
                break;
            }
            case rcif::Opcode::Add:
            case rcif::Opcode::Sub:
            case rcif::Opcode::Mul:
            case rcif::Opcode::Div:
            case rcif::Opcode::Mod:
            case rcif::Opcode::And:
            case rcif::Opcode::Or:
            case rcif::Opcode::Xor:
            case rcif::Opcode::Shl:
            case rcif::Opcode::Shr:
            case rcif::Opcode::Eq:
            case rcif::Opcode::Ne:
            case rcif::Opcode::Lt:
            case rcif::Opcode::Le:
            case rcif::Opcode::Gt:
            case rcif::Opcode::Ge: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": binary instruction has "
                                              "operands");
                }
                StackValue rhs;
                if (!pop_value(rhs)) return false;
                StackValue lhs;
                if (!pop_value(lhs)) return false;
                TypeInfo lhs_info;
                TypeInfo rhs_info;
                if (!type_info(lhs.type_id, lhs_info) ||
                    !type_info(rhs.type_id, rhs_info)) {
                    return false;
                }
                const rcif::Opcode op =
                    static_cast<rcif::Opcode>(instruction.opcode);
                const bool comparison =
                    op == rcif::Opcode::Eq || op == rcif::Opcode::Ne ||
                    op == rcif::Opcode::Lt || op == rcif::Opcode::Le ||
                    op == rcif::Opcode::Gt || op == rcif::Opcode::Ge;
                U64 result_type_id = instruction.type_ref;
                TypeInfo result_info;
                bool signed_operation = false;
                if (comparison) {
                    if (result_type_id == 0) {
                        return malformed(context +
                                         ": comparison has no result type");
                    }
                    if (!type_info(result_type_id, result_info)) return false;
                    if (result_info.cat != Cat::Bool) {
                        return malformed(context +
                                         ": comparison result type is not "
                                         "bool");
                    }
                    if (!is_stage1_value(lhs_info) ||
                        !is_stage1_value(rhs_info)) {
                        if (lhs_info.cat == Cat::Pointer ||
                            rhs_info.cat == Cat::Pointer) {
                            return unsupported(context +
                                               ": pointer comparison is not "
                                               "supported in AOT stage 2A "
                                               "(pointer values are stage 2B)");
                        }
                        return unsupported(context + ": comparison of " +
                                           lhs_info.text + " and " +
                                           rhs_info.text +
                                           " is not supported in AOT stage 2A");
                    }
                    if (!same_value_type(lhs_info, rhs_info)) {
                        return malformed(context +
                                         ": comparison operands have different "
                                         "types");
                    }
                    signed_operation =
                        lhs_info.cat == Cat::Int && !lhs_info.is_unsigned;
                } else {
                    const bool integer_operands =
                        lhs_info.cat == Cat::Int && rhs_info.cat == Cat::Int;
                    const bool float_operands =
                        lhs_info.cat == Cat::Float &&
                        rhs_info.cat == Cat::Float;
                    if (!integer_operands && !float_operands) {
                        return unsupported(context +
                                           ": non-integer " +
                                           lhs_info.text +
                                           " operand in arithmetic/bitwise "
                                           "instruction is not supported in "
                                           "AOT stage 2A");
                    }
                    if (!same_value_type(lhs_info, rhs_info)) {
                        return malformed(context +
                                         ": binary operands have different "
                                         "types");
                    }
                    if (float_operands) {
                        // D17 floating arithmetic is ADD/SUB/MUL/DIV only
                        // (the lowering rejects floating MOD and bitwise
                        // operators).
                        if (op != rcif::Opcode::Add &&
                            op != rcif::Opcode::Sub &&
                            op != rcif::Opcode::Mul &&
                            op != rcif::Opcode::Div) {
                            return unsupported(
                                context + ": floating-point " +
                                lhs_info.text + " operand is not supported by "
                                "the " + opcode_name(instruction.opcode) +
                                " instruction in AOT stage 2A");
                        }
                    }
                    if (result_type_id == 0 ||
                        !type_info(result_type_id, result_info)) {
                        return false;
                    }
                    if (!same_value_type(lhs_info, result_info)) {
                        return malformed(context +
                                         ": binary result type does not match "
                                         "its operand type");
                    }
                    signed_operation = !lhs_info.is_unsigned;
                }

                line("mov rax, qword ptr [rbp - " +
                     std::to_string(stack_disp(lhs.depth)) + "]");
                line("mov rcx, qword ptr [rbp - " +
                     std::to_string(stack_disp(rhs.depth)) + "]");
                if (comparison) {
                    if (lhs_info.cat == Cat::Float) {
                        // IEEE-754 comparisons on the canonical double slot
                        // form.  ucomisd sets ZF=PF=CF=1 for unordered (NaN):
                        // EQ/NE combine the parity flag, and LT/LE/GT/GE use
                        // seta/setae with the operands ordered so unordered
                        // yields false.
                        line("movq xmm0, rax");
                        line("movq xmm1, rcx");
                        if (op == rcif::Opcode::Eq) {
                            line("ucomisd xmm0, xmm1");
                            line("sete al");
                            line("setnp dl");
                            line("and al, dl");
                        } else if (op == rcif::Opcode::Ne) {
                            line("ucomisd xmm0, xmm1");
                            line("setne al");
                            line("setp dl");
                            line("or al, dl");
                        } else if (op == rcif::Opcode::Lt) {
                            line("ucomisd xmm1, xmm0");
                            line("seta al");
                        } else if (op == rcif::Opcode::Le) {
                            line("ucomisd xmm1, xmm0");
                            line("setae al");
                        } else if (op == rcif::Opcode::Gt) {
                            line("ucomisd xmm0, xmm1");
                            line("seta al");
                        } else {
                            line("ucomisd xmm0, xmm1");
                            line("setae al");
                        }
                        line("movzx eax, al");
                        if (!push_result(result_type_id, result_info)) {
                            return false;
                        }
                        break;
                    }
                    const char* condition = "e";
                    if (op == rcif::Opcode::Ne) condition = "ne";
                    else if (op == rcif::Opcode::Lt) {
                        condition = signed_operation ? "l" : "b";
                    } else if (op == rcif::Opcode::Le) {
                        condition = signed_operation ? "le" : "be";
                    } else if (op == rcif::Opcode::Gt) {
                        condition = signed_operation ? "g" : "a";
                    } else if (op == rcif::Opcode::Ge) {
                        condition = signed_operation ? "ge" : "ae";
                    }
                    line("cmp rax, rcx");
                    line(std::string("set") + condition + " al");
                    line("movzx eax, al");
                    if (!push_result(result_type_id, result_info)) {
                        return false;
                    }
                    break;
                }

                if (lhs_info.cat == Cat::Float) {
                    // D37 semantics: both operands already hold the canonical
                    // double representation of the (rounded) float/double
                    // value; compute in double precision like the VM/JIT and
                    // re-round an F32 result through single precision.
                    line("movq xmm0, rax");
                    line("movq xmm1, rcx");
                    if (op == rcif::Opcode::Add) {
                        line("addsd xmm0, xmm1");
                    } else if (op == rcif::Opcode::Sub) {
                        line("subsd xmm0, xmm1");
                    } else if (op == rcif::Opcode::Mul) {
                        line("mulsd xmm0, xmm1");
                    } else {
                        line("divsd xmm0, xmm1");
                    }
                    if (result_info.bits == 32) {
                        line("cvtsd2ss xmm0, xmm0");
                        line("cvtss2sd xmm0, xmm0");
                    }
                    line("movq rax, xmm0");
                    if (!push_result(result_type_id, result_info)) {
                        return false;
                    }
                    break;
                }

                if (op == rcif::Opcode::Add) {
                    line("add rax, rcx");
                } else if (op == rcif::Opcode::Sub) {
                    line("sub rax, rcx");
                } else if (op == rcif::Opcode::Mul) {
                    line("imul rax, rcx");
                } else if (op == rcif::Opcode::And) {
                    line("and rax, rcx");
                } else if (op == rcif::Opcode::Or) {
                    line("or rax, rcx");
                } else if (op == rcif::Opcode::Xor) {
                    line("xor rax, rcx");
                } else if (op == rcif::Opcode::Shl ||
                           op == rcif::Opcode::Shr) {
                    line("cmp rcx, " + std::to_string(lhs_info.bits));
                    line("jae .Lrc_trap");
                    if (op == rcif::Opcode::Shl) {
                        line("shl rax, cl");
                    } else {
                        line(signed_operation ? "sar rax, cl" : "shr rax, cl");
                    }
                } else if (op == rcif::Opcode::Div ||
                           op == rcif::Opcode::Mod) {
                    line("test rcx, rcx");
                    line("jz .Lrc_trap");
                    if (signed_operation) {
                        const std::string ok_label =
                            ".Lrc_div_ok_" + std::to_string(fn_number) + "_" +
                            std::to_string(trap_counter++);
                        line("cmp rcx, -1");
                        line("jne " + ok_label);
                        line("movabs r11, 0x" +
                             hex64(signed_width_minimum(lhs_info.bits)));
                        line("cmp rax, r11");
                        line("je .Lrc_trap");
                        label(ok_label);
                        line("cqo");
                        line("idiv rcx");
                    } else {
                        line("xor edx, edx");
                        line("div rcx");
                    }
                    if (op == rcif::Opcode::Mod) {
                        line("mov rax, rdx");
                    }
                } else {
                    return malformed(context + ": internal binary opcode "
                                              "mismatch");
                }
                emit_normalize(result_info);
                if (!push_result(result_type_id, result_info)) return false;
                break;
            }
            case rcif::Opcode::Neg:
            case rcif::Opcode::Not:
            case rcif::Opcode::Lnot: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": unary instruction has "
                                              "operands");
                }
                StackValue operand;
                if (!pop_value(operand)) return false;
                TypeInfo operand_info;
                if (!type_info(operand.type_id, operand_info)) return false;
                if (instruction.type_ref == 0) {
                    return malformed(context + ": unary instruction has no "
                                              "result type");
                }
                TypeInfo result_info;
                if (!type_info(instruction.type_ref, result_info)) return false;
                const rcif::Opcode op =
                    static_cast<rcif::Opcode>(instruction.opcode);
                if (op == rcif::Opcode::Lnot) {
                    if (operand_info.cat != Cat::Bool ||
                        result_info.cat != Cat::Bool) {
                        return malformed(context +
                                         ": LNOT requires bool operand and "
                                         "result types");
                    }
                } else if (op == rcif::Opcode::Neg) {
                    const bool integer_operands =
                        operand_info.cat == Cat::Int &&
                        result_info.cat == Cat::Int;
                    const bool float_operands =
                        operand_info.cat == Cat::Float &&
                        result_info.cat == Cat::Float;
                    if ((!integer_operands && !float_operands) ||
                        !same_value_type(operand_info, result_info)) {
                        return unsupported(context +
                                           ": NEG on " + operand_info.text +
                                           " is not supported in AOT stage "
                                           "2A");
                    }
                } else {
                    if (operand_info.cat != Cat::Int ||
                        result_info.cat != Cat::Int ||
                        !same_value_type(operand_info, result_info)) {
                        return unsupported(context + ": " + opcode_name(
                                                                instruction.opcode) +
                                           " on " + operand_info.text +
                                           " is not supported in AOT stage 2A");
                    }
                }
                line("mov rax, qword ptr [rbp - " +
                     std::to_string(stack_disp(operand.depth)) + "]");
                if (op == rcif::Opcode::Neg) {
                    if (operand_info.cat == Cat::Float) {
                        // IEEE negation flips the sign bit (NaN and signed
                        // zeros included), then an F32 result is re-rounded
                        // through single precision like the D37 VM.
                        line("movabs rdx, 0x8000000000000000");
                        line("xor rax, rdx");
                        if (result_info.bits == 32) {
                            line("movq xmm0, rax");
                            line("cvtsd2ss xmm0, xmm0");
                            line("cvtss2sd xmm0, xmm0");
                            line("movq rax, xmm0");
                        }
                    } else {
                        line("neg rax");
                    }
                } else if (op == rcif::Opcode::Not) {
                    line("not rax");
                } else {
                    line("xor eax, 1");
                }
                emit_normalize(result_info);
                if (!push_result(instruction.type_ref, result_info)) {
                    return false;
                }
                break;
            }
            case rcif::Opcode::Cast: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": CAST has operands");
                }
                StackValue source;
                if (!pop_value(source)) return false;
                if (instruction.type_ref == 0) {
                    return malformed(context + ": CAST has no target type");
                }
                TypeInfo source_info;
                TypeInfo target_info;
                if (!type_info(source.type_id, source_info) ||
                    !type_info(instruction.type_ref, target_info)) {
                    return false;
                }
                if (source_info.cat == Cat::Pointer ||
                    target_info.cat == Cat::Pointer) {
                    return unsupported(context +
                                       ": pointer CAST is not supported in AOT "
                                       "stage 2A (pointer values are stage "
                                       "2B)");
                }
                if (source_info.cat == Cat::Function ||
                    target_info.cat == Cat::Function) {
                    return unsupported(context +
                                       ": function-value CAST is not supported "
                                       "in AOT stage 2A (function values are "
                                       "stage 2B)");
                }
                if (!is_stage1_value(source_info) ||
                    !is_stage1_value(target_info)) {
                    return unsupported(context + ": CAST from " +
                                       source_info.text + " to " +
                                       target_info.text +
                                       " is not supported in AOT stage 2A");
                }
                line("mov rax, qword ptr [rbp - " +
                     std::to_string(stack_disp(source.depth)) + "]");
                const bool source_float = source_info.cat == Cat::Float;
                const bool target_float = target_info.cat == Cat::Float;
                if (target_info.cat == Cat::Bool) {
                    if (source_float) {
                        // double != 0.0 with the sign bit cleared, so -0.0 is
                        // false and NaN is true like the D37 VM.
                        line("movabs rdx, 0x7fffffffffffffff");
                        line("and rax, rdx");
                    }
                    line("test rax, rax");
                    line("setne al");
                    line("movzx eax, al");
                } else if (target_info.cat == Cat::Int) {
                    if (source_float) {
                        // The D37 VM rejects NaN, infinities and values
                        // outside [-2^63, 2^63) with E_RUNTIME_FLOAT_TO_INT;
                        // the native program traps instead of producing the
                        // undefined cvttsd2si result for those inputs.
                        line("movq xmm0, rax");
                        line("movabs rdx, 0x43e0000000000000"); // 2^63
                        line("movq xmm1, rdx");
                        line("ucomisd xmm1, xmm0");
                        line("jbe .Lrc_trap"); // 2^63 <= value, or NaN
                        line("movabs rdx, 0xc3e0000000000000"); // -2^63
                        line("movq xmm1, rdx");
                        line("ucomisd xmm0, xmm1");
                        line("jb .Lrc_trap"); // value < -2^63, or NaN
                        line("cvttsd2si rax, xmm0");
                    }
                    emit_normalize(target_info);
                } else if (target_float) {
                    if (source_float) {
                        if (target_info.bits == 32) {
                            line("movq xmm0, rax");
                            line("cvtsd2ss xmm0, xmm0");
                            line("cvtss2sd xmm0, xmm0");
                            line("movq rax, xmm0");
                        }
                        // float -> double: the canonical 8-byte slot is
                        // already the widened double bit pattern.
                    } else {
                        // The D37 VM converts the stored integer bit pattern
                        // as a signed 64-bit integer (even for unsigned source
                        // types).
                        line("cvtsi2sd xmm0, rax");
                        if (target_info.bits == 32) {
                            line("cvtsd2ss xmm0, xmm0");
                            line("cvtss2sd xmm0, xmm0");
                        }
                        line("movq rax, xmm0");
                    }
                }
                if (!push_result(instruction.type_ref, target_info)) {
                    return false;
                }
                break;
            }
            case rcif::Opcode::Call: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::SymbolId) {
                    return malformed(context +
                                     ": CALL expects one SymbolId operand");
                }
                const U64 symbol_id = instruction.operands[0].value;
                auto function = function_of_symbol_.find(symbol_id);
                if (function == function_of_symbol_.end()) {
                    return malformed(context + ": CALL symbol " +
                                     std::to_string(symbol_id) +
                                     " does not name a defined function");
                }
                const FunctionPlan& callee = plans_.at(function->second);
                const U64 argc = callee.sig.params.size();
                if (stack.size() < argc) {
                    return malformed(context + ": CALL needs " +
                                     std::to_string(argc) +
                                     " argument(s), stack has " +
                                     std::to_string(stack.size()));
                }
                const U64 base = stack.size() - argc;
                for (U64 i = 0; i < argc; ++i) {
                    const StackValue& argument = stack[base + i];
                    TypeInfo arg_info;
                    TypeInfo param_info;
                    if (!type_info(argument.type_id, arg_info) ||
                        !type_info(callee.sig.params[i], param_info)) {
                        return false;
                    }
                    if (!same_value_type(arg_info, param_info)) {
                        return malformed(context + ": argument " +
                                         std::to_string(i + 1) +
                                         " type does not match the callee's "
                                         "parameter type");
                    }
                }
                TypeInfo callee_return;
                if (!type_info(callee.sig.return_type, callee_return)) {
                    return false;
                }
                if (instruction.type_ref != 0) {
                    TypeInfo result_info;
                    if (!type_info(instruction.type_ref, result_info)) {
                        return false;
                    }
                    if (!is_stage1_value(result_info) ||
                        !is_stage1_value(callee_return) ||
                        !same_value_type(result_info, callee_return)) {
                        return malformed(context +
                                         ": CALL result type does not match "
                                         "the callee's return type");
                    }
                } else if (callee_return.cat != Cat::Void) {
                    return malformed(context +
                                     ": CALL to a non-void function has no "
                                     "result type");
                }

                if (argc % 2 != 0) line("sub rsp, 8");
                for (U64 i = argc; i-- > 0;) {
                    line("mov rax, qword ptr [rbp - " +
                         std::to_string(stack_disp(base + i)) + "]");
                    line("push rax");
                }
                line("call " + function_label(callee.func_id));
                const U64 cleanup = 8 * argc + (argc % 2 != 0 ? 8 : 0);
                if (cleanup != 0) {
                    line("add rsp, " + std::to_string(cleanup));
                }
                stack.resize(static_cast<std::size_t>(base));
                if (instruction.type_ref != 0) {
                    TypeInfo result_info;
                    if (!type_info(instruction.type_ref, result_info)) {
                        return false;
                    }
                    emit_normalize(result_info);
                    if (!push_result(instruction.type_ref, result_info)) {
                        return false;
                    }
                }
                break;
            }
            case rcif::Opcode::CallNative: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::ImportId) {
                    return malformed(context + ": CALL_NATIVE expects one "
                                              "ImportId operand");
                }
                auto import =
                    import_infos_.find(instruction.operands[0].value);
                if (import == import_infos_.end()) {
                    return malformed(context + ": CALL_NATIVE import " +
                                     std::to_string(
                                         instruction.operands[0].value) +
                                     " is not a supported import");
                }
                const ImportInfo& info = import->second;
                const U64 argc = info.param_count;
                if (stack.size() < argc) {
                    return malformed(context + ": CALL_NATIVE needs " +
                                     std::to_string(argc) +
                                     " argument(s), stack has " +
                                     std::to_string(stack.size()));
                }
                const U64 base = stack.size() - argc;
                for (U64 i = 0; i < argc; ++i) {
                    TypeInfo arg_info;
                    TypeInfo param_info;
                    if (!type_info(stack[base + i].type_id, arg_info) ||
                        !type_info(info.param_type, param_info)) {
                        return false;
                    }
                    if (!same_value_type(arg_info, param_info)) {
                        return malformed(context +
                                         ": host::print argument type does "
                                         "not match int");
                    }
                }
                TypeInfo return_info;
                if (!type_info(info.return_type, return_info)) return false;
                if (instruction.type_ref == 0) {
                    return malformed(context +
                                     ": CALL_NATIVE print has no result type");
                }
                {
                    TypeInfo result_info;
                    if (!type_info(instruction.type_ref, result_info) ||
                        !is_stage1_value(result_info) ||
                        !same_value_type(result_info, return_info)) {
                        return malformed(context +
                                         ": CALL_NATIVE result type does not "
                                         "match int");
                    }
                }
                // print's single int argument: printf("%d\n", value).
                line("mov rax, qword ptr [rbp - " +
                     std::to_string(stack_disp(base)) + "]");
                line("mov edx, eax");
                line("lea rcx, [rip + .Lrc_print_fmt]");
                line("xor eax, eax");
                line("call printf");
                stack.resize(static_cast<std::size_t>(base));
                line("xor eax, eax");
                {
                    TypeInfo result_info;
                    if (!type_info(instruction.type_ref, result_info)) {
                        return false;
                    }
                    if (!push_result(instruction.type_ref, result_info)) {
                        return false;
                    }
                }
                break;
            }
            case rcif::Opcode::Ret: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": RET has operands");
                }
                TypeInfo declared;
                if (!type_info(plan.sig.return_type, declared)) return false;
                if (instruction.type_ref != 0) {
                    if (plan.hidden_init) {
                        return malformed(context +
                                         ": the hidden global-init function "
                                         "must return void");
                    }
                    TypeInfo result_info;
                    if (!stage1_value_type(instruction.type_ref, result_info,
                                           context, "return")) {
                        return false;
                    }
                    if (declared.cat == Cat::Void ||
                        !same_value_type(result_info, declared)) {
                        return malformed(context +
                                         ": RET type does not match the "
                                         "function's declared return type");
                    }
                    StackValue value;
                    if (!pop_value(value)) return false;
                    line("mov rax, qword ptr [rbp - " +
                         std::to_string(stack_disp(value.depth)) + "]");
                    emit_normalize(result_info);
                } else if (declared.cat != Cat::Void) {
                    return malformed(context +
                                     ": void RET in a non-void function");
                }
                line("leave");
                line("ret");
                break;
            }
            case rcif::Opcode::Br: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::BlockId) {
                    return malformed(context +
                                     ": BR expects one BlockId operand");
                }
                if (instruction.type_ref != 0) {
                    return malformed(context + ": BR has a type");
                }
                if (block_ids.find(instruction.operands[0].value) ==
                    block_ids.end()) {
                    return malformed(context + ": branch target block " +
                                     std::to_string(
                                         instruction.operands[0].value) +
                                     " does not exist");
                }
                line("jmp " + fn_label + "_b" +
                     std::to_string(instruction.operands[0].value));
                break;
            }
            case rcif::Opcode::CondBr: {
                if (instruction.operands.size() != 2 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::BlockId ||
                    instruction.operands[1].kind !=
                        rcif::OperandKind::BlockId) {
                    return malformed(context + ": COND_BR expects two BlockId "
                                              "operands");
                }
                if (instruction.type_ref != 0) {
                    return malformed(context + ": COND_BR has a type");
                }
                for (const rcif::Operand& operand : instruction.operands) {
                    if (block_ids.find(operand.value) == block_ids.end()) {
                        return malformed(context + ": branch target block " +
                                         std::to_string(operand.value) +
                                         " does not exist");
                    }
                }
                StackValue condition;
                if (!pop_value(condition)) return false;
                TypeInfo condition_info;
                if (!type_info(condition.type_id, condition_info)) return false;
                if (condition_info.cat != Cat::Bool) {
                    return malformed(context +
                                     ": COND_BR condition is not bool");
                }
                line("mov rax, qword ptr [rbp - " +
                     std::to_string(stack_disp(condition.depth)) + "]");
                line("test rax, rax");
                line("jnz " + fn_label + "_b" +
                     std::to_string(instruction.operands[0].value));
                line("jmp " + fn_label + "_b" +
                     std::to_string(instruction.operands[1].value));
                break;
            }
            case rcif::Opcode::Pop: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": POP has operands");
                }
                StackValue value;
                if (!pop_value(value)) return false;
                TypeInfo info;
                if (!type_info(value.type_id, info)) return false;
                if (!is_stage1_internal_value(info)) {
                    return unsupported(context + ": POP of a " + info.text +
                                       " value is not supported in AOT stage 2A");
                }
                break;
            }
            case rcif::Opcode::Exit: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": EXIT has operands");
                }
                StackValue code;
                if (!pop_value(code)) return false;
                TypeInfo info;
                if (!type_info(code.type_id, info)) return false;
                if (info.cat != Cat::Int) {
                    return malformed(context +
                                     ": EXIT requires an integer code");
                }
                line("mov rax, qword ptr [rbp - " +
                     std::to_string(stack_disp(code.depth)) + "]");
                line("mov ecx, eax");
                line("and ecx, 0xff");
                line("call exit");
                break;
            }
            case rcif::Opcode::Unreachable: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": UNREACHABLE has operands");
                }
                if (instruction.type_ref != 0) {
                    return malformed(context + ": UNREACHABLE has a type");
                }
                line("call abort");
                line("ud2");
                break;
            }
            case rcif::Opcode::AddrField:
            case rcif::Opcode::AddrElem:
            case rcif::Opcode::Field:
            case rcif::Opcode::Elem:
            case rcif::Opcode::Bitcast:
            case rcif::Opcode::CallIndirect:
            case rcif::Opcode::CallMethod:
            case rcif::Opcode::Land:
            case rcif::Opcode::Lor:
            case rcif::Opcode::LoadFunc:
            case rcif::Opcode::Switch:
            case rcif::Opcode::Throw:
            case rcif::Opcode::TryBegin:
            case rcif::Opcode::TryEnd:
            case rcif::Opcode::Catch:
            case rcif::Opcode::Cleanup:
            case rcif::Opcode::TypeId:
            case rcif::Opcode::New:
            case rcif::Opcode::Delete:
            case rcif::Opcode::Construct:
            case rcif::Opcode::Destruct:
            case rcif::Opcode::Copy:
            case rcif::Opcode::Move:
            case rcif::Opcode::MakeRecord:
            case rcif::Opcode::Extract:
            case rcif::Opcode::MakeArray:
                return unsupported(context + ": D17 opcode " +
                                   opcode_name(instruction.opcode) +
                                   " is not supported by AOT stage 2A");
            default:
                return unsupported(context + ": unknown D17 opcode 0x" +
                                   hex64(instruction.opcode) +
                                   " is not supported by AOT stage 2A");
            }
        }
        if (!stack.empty()) {
            return malformed("function '" + plan.name + "' block " +
                             std::to_string(block.block_id) +
                             " leaves values on the evaluation stack");
        }
    }

    out += body.str();
    return true;
}

bool Generator::emit_program(std::string& out) {
    std::ostringstream text;
    text << ".intel_syntax noprefix\n";
    text << ".section .rodata\n";
    text << ".Lrc_print_fmt:\n";
    text << "    .asciz \"%d\\n\"\n";

    bool have_bss = false;
    bool have_data = false;
    for (const rcif::Global& global : globals_.globals) {
        if (global.init_kind == rcif::GlobalInitKind::Const) {
            have_data = true;
        } else {
            have_bss = true;
        }
    }
    if (have_bss) {
        text << ".section .bss\n";
        for (const rcif::Global& global : globals_.globals) {
            if (global.init_kind == rcif::GlobalInitKind::Const) continue;
            text << ".balign 8\n";
            text << global_label(global.global_id) << ":\n";
            text << "    .zero 8\n";
        }
    }
    if (have_data) {
        text << ".section .data\n";
        for (const rcif::Global& global : globals_.globals) {
            if (global.init_kind != rcif::GlobalInitKind::Const) continue;
            const GlobalPlan& plan = global_plans_.at(global.global_id);
            text << ".balign 8\n";
            text << global_label(global.global_id) << ":\n";
            text << "    .quad 0x" << hex64(plan.init_bits) << "\n";
        }
    }

    text << ".text\n";
    text << ".globl main\n";
    text << "main:\n";
    text << "    push rbp\n";
    text << "    mov rbp, rsp\n";
    text << "    sub rsp, 32\n";
    if (init_func_id_ != 0) {
        text << "    call " << function_label(init_func_id_) << "\n";
    }
    text << "    call " << function_label(main_func_id_) << "\n";
    text << "    and eax, 0xff\n";
    text << "    leave\n";
    text << "    ret\n";

    std::string function_text;
    for (const rcif::Function& function : ir_.functions) {
        auto plan = plans_.find(function.func_id);
        if (plan == plans_.end()) {
            return malformed("function " + std::to_string(function.func_id) +
                             " has no prepared plan");
        }
        function_text += ".p2align 4\n";
        if (!emit_function(function, plan->second, function_text)) {
            return false;
        }
    }
    text << function_text;
    text << ".Lrc_trap:\n";
    text << "    call abort\n";
    text << "    ud2\n";

    out = text.str();
    return true;
}

bool Generator::run(std::string& out) {
    out.clear();
    try {
        if (!decode_and_validate()) return false;
        if (!build_indexes()) return false;
        if (!prepare_imports()) return false;
        if (!prepare_functions()) return false;
        if (!prepare_globals()) return false;
        if (!prepare_symbols()) return false;
        if (!prepare_entry()) return false;
        if (!compute_all_stacks()) return false;
        std::string assembly;
        if (!emit_program(assembly)) return false;
        out = std::move(assembly);
        return true;
    } catch (const rcif::Error& error) {
        return malformed(std::string("malformed RCIF1 input: ") + error.what());
    } catch (const std::exception& error) {
        return malformed(std::string("RCIF1 processing failed: ") +
                         error.what());
    }
}

} // namespace

bool emit_aot_x64_assembly(const format::rcif::RcifFile& file,
                           std::string& out_assembly,
                           Diagnostics& diagnostics) {
    out_assembly.clear();
    Generator generator(file, diagnostics);
    std::string assembly;
    if (!generator.run(assembly)) {
        out_assembly.clear();
        return false;
    }
    out_assembly = std::move(assembly);
    return true;
}

} // namespace rc::aot
