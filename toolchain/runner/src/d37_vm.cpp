#include "rc/runner/d37_vm.hpp"

#include "rc/format/isa.hpp"
#include "rc/format/rcif.hpp"

#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rc {

namespace rcif = format::rcif;
namespace fmt = format;

namespace {

// ---------------------------------------------------------------------------
// Runtime values
// ---------------------------------------------------------------------------

// The semantic kind of an 8-byte D37 slot.  D37 scalar instructions do not all
// carry an explicit type id (ADD, EQ, ... only have a signedness flag), so the
// VM tracks the type of every operand from the operands that do carry one
// (LOAD_LOCAL, PUSH_CONST, CONVERT, RET, ...).
enum class SemKind : std::uint8_t {
    Unknown,
    Void,
    Bool,
    Int,
    Float,
    Double,
    Address,
    Function,
    Aggregate,
    Unsupported,
};

struct SemType {
    SemKind kind = SemKind::Unknown;
    std::uint8_t width = 0;      // integer width in bits (8/16/32/64)
    bool is_unsigned = false;    // applies to SemKind::Int
};

struct Value {
    // Integer: two's-complement/zero-extended bit pattern.  Bool: 0 or 1.
    // Float/double: the IEEE-754 double bit pattern (F32 values are already
    // rounded and stored in the same double form as the M0 interpreter).
    // Address: the VM's encoded local/global address.
    std::uint64_t bits = 0;
    SemType type;
};

bool is_integer_sem(const SemType& type) noexcept {
    return type.kind == SemKind::Int;
}

bool is_floating_sem(const SemType& type) noexcept {
    return type.kind == SemKind::Float || type.kind == SemKind::Double;
}

bool is_numeric_sem(const SemType& type) noexcept {
    return is_integer_sem(type) || is_floating_sem(type);
}

bool is_scalar_sem(const SemType& type) noexcept {
    return type.kind == SemKind::Bool || is_integer_sem(type) ||
           is_floating_sem(type);
}

bool is_non_scalar_kind(const SemType& type) noexcept {
    return type.kind == SemKind::Address || type.kind == SemKind::Function ||
           type.kind == SemKind::Aggregate;
}

const char* sem_kind_name(SemKind kind) noexcept {
    switch (kind) {
    case SemKind::Unknown: return "unknown";
    case SemKind::Void: return "void";
    case SemKind::Bool: return "bool";
    case SemKind::Int: return "integer";
    case SemKind::Float: return "float";
    case SemKind::Double: return "double";
    case SemKind::Address: return "pointer/reference";
    case SemKind::Function: return "function";
    case SemKind::Aggregate: return "aggregate";
    case SemKind::Unsupported: return "unsupported";
    }
    return "unknown";
}

SemType bool_type() noexcept {
    SemType type;
    type.kind = SemKind::Bool;
    type.width = 1;
    return type;
}

SemType int_type(std::uint8_t width, bool is_unsigned) noexcept {
    SemType type;
    type.kind = SemKind::Int;
    type.width = width;
    type.is_unsigned = is_unsigned;
    return type;
}

SemType float_type(bool is_double) noexcept {
    SemType type;
    type.kind = is_double ? SemKind::Double : SemKind::Float;
    type.width = is_double ? 64 : 32;
    return type;
}

SemType address_type() noexcept {
    SemType type;
    type.kind = SemKind::Address;
    type.width = 64;
    return type;
}

std::uint64_t double_bits(double value) noexcept {
    std::uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "double must be 64-bit");
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

double bits_double(std::uint64_t bits) noexcept {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::uint64_t normalize_int_bits(const SemType& type, std::uint64_t bits) noexcept {
    if (type.kind != SemKind::Int) return bits;
    if (type.width == 0 || type.width >= 64) return bits;
    const std::uint64_t mask = (std::uint64_t{1} << type.width) - 1;
    std::uint64_t masked = bits & mask;
    if (!type.is_unsigned) {
        const std::uint64_t sign = std::uint64_t{1} << (type.width - 1);
        if ((masked & sign) != 0) masked |= ~mask;
    }
    return masked;
}

Value make_int_value(const SemType& type, std::uint64_t bits) noexcept {
    Value value;
    value.bits = normalize_int_bits(type, bits);
    value.type = type;
    return value;
}

Value make_bool_value(bool truth) noexcept {
    Value value;
    value.bits = truth ? 1u : 0u;
    value.type = bool_type();
    return value;
}

Value make_float_value(const SemType& type, double number) noexcept {
    if (type.kind == SemKind::Float) {
        number = static_cast<double>(static_cast<float>(number));
    }
    Value value;
    value.bits = double_bits(number);
    value.type = type;
    return value;
}

Value zero_value(const SemType& type) noexcept {
    Value value;
    value.bits = 0;
    value.type = type;
    return value;
}

// Rebuilds a scalar value from the raw bits of a local/global slot or of an
// indirect load.  The type id on the instruction is authoritative for the
// interpretation of the slot.
Value value_from_bits(const SemType& type, std::uint64_t bits) noexcept {
    switch (type.kind) {
    case SemKind::Bool:
        return make_bool_value(bits != 0);
    case SemKind::Int:
        return make_int_value(type, bits);
    case SemKind::Float:
    case SemKind::Double:
        return make_float_value(type, bits_double(bits));
    default: {
        Value value;
        value.bits = bits;
        value.type = type;
        return value;
    }
    }
}

// ---------------------------------------------------------------------------
// Errors and control-flow signals
// ---------------------------------------------------------------------------

constexpr const char* kErrUnsupported = "E_D37_VM_UNSUPPORTED";
constexpr const char* kErrBadState = "E_D37_VM_BAD_STATE";
constexpr const char* kErrBadType = "E_D37_VM_BAD_TYPE";
constexpr const char* kErrStackUnderflow = "E_D37_VM_STACK_UNDERFLOW";
constexpr const char* kErrStackOverflow = "E_D37_VM_STACK_OVERFLOW";
constexpr const char* kErrBadJump = "E_D37_VM_BAD_JUMP";
constexpr const char* kErrBadLocal = "E_D37_VM_BAD_LOCAL";
constexpr const char* kErrBadGlobal = "E_D37_VM_BAD_GLOBAL";
constexpr const char* kErrBadConstant = "E_D37_VM_BAD_CONSTANT";
constexpr const char* kErrBadFunction = "E_D37_VM_BAD_FUNCTION";
constexpr const char* kErrBadImport = "E_D37_VM_BAD_IMPORT";
constexpr const char* kErrCallArity = "E_D37_VM_CALL_ARITY";
constexpr const char* kErrBadAddress = "E_D37_VM_BAD_ADDRESS";
constexpr const char* kErrHostUnbound = "E_D37_VM_HOST_UNBOUND";
constexpr const char* kErrHostArgs = "E_D37_VM_HOST_ARGS";
constexpr const char* kErrModuleInit = "E_D37_VM_MODULE_INIT";
constexpr const char* kErrNoEntry = "E_D37_VM_NO_ENTRY";
constexpr const char* kErrEntryAmbiguous = "E_D37_VM_ENTRY_AMBIGUOUS";
constexpr const char* kErrEntryArguments = "E_D37_VM_ENTRY_ARGUMENTS";
constexpr const char* kErrGlobalInit = "E_D37_VM_GLOBAL_INIT";
constexpr const char* kErrBadReturn = "E_D37_VM_BAD_RETURN";

constexpr const char* kErrStepLimit = "E_RUNTIME_STEP_LIMIT";
constexpr const char* kErrRecursion = "E_RUNTIME_RECURSION";
constexpr const char* kErrDivZero = "E_RUNTIME_DIV_ZERO";
constexpr const char* kErrOverflow = "E_RUNTIME_OVERFLOW";
constexpr const char* kErrShift = "E_RUNTIME_SHIFT";
constexpr const char* kErrRuntimeType = "E_RUNTIME_TYPE";
constexpr const char* kErrCompare = "E_RUNTIME_COMPARE";
constexpr const char* kErrConvert = "E_RUNTIME_CONVERT";
constexpr const char* kErrFloatToInt = "E_RUNTIME_FLOAT_TO_INT";
constexpr const char* kErrMainReturn = "E_RUNTIME_MAIN_RETURN";

struct Failure {
    std::string code;
    std::string message;
};

// Thrown by EXIT.  run() turns it into a successful ExecutionResult.
struct ExitSignal {
    int code = 0;
};

// ---------------------------------------------------------------------------
// VM addresses
//
// A stage-1 address is an opaque 8-byte value owned by the VM.  The top byte
// is a tag, the next 32 bits identify the owning frame (local) or module
// (global), and the low 24 bits are the slot/global index.  Dereferencing
// always re-validates the tag, the owner and the index; a zero value is the
// null address and is never dereferenceable.
// ---------------------------------------------------------------------------

constexpr std::uint64_t kAddressTagShift = 56;
constexpr std::uint64_t kAddressOwnerShift = 24;
constexpr std::uint64_t kAddressIndexMask = (std::uint64_t{1} << 24) - 1;
constexpr std::uint64_t kAddressOwnerMask = (std::uint64_t{1} << 32) - 1;
constexpr std::uint8_t kAddressTagLocal = 0xA1;
constexpr std::uint8_t kAddressTagGlobal = 0xA2;
constexpr std::uint32_t kMaxAddressIndex = (1u << 24) - 1;

std::uint64_t encode_address(std::uint8_t tag, std::uint64_t owner,
                             std::uint64_t index) noexcept {
    return (static_cast<std::uint64_t>(tag) << kAddressTagShift) |
           ((owner & kAddressOwnerMask) << kAddressOwnerShift) |
           (index & kAddressIndexMask);
}

Value make_address_value(std::uint64_t bits) noexcept {
    Value value;
    value.bits = bits;
    value.type = address_type();
    return value;
}

struct AddressTarget {
    bool is_local = false;
    std::uint32_t owner = 0; // frame id (low 32 bits) or module index
    std::uint32_t index = 0;
};

// ---------------------------------------------------------------------------
// Type helpers
// ---------------------------------------------------------------------------

// The M0 interpreter's common-type rule for the supported scalar block.
SemType promote_integral(const SemType& type) noexcept {
    if (type.kind == SemKind::Int && (type.width == 8 || type.width == 16)) {
        return int_type(32, false);
    }
    return type;
}

SemType common_numeric(const SemType& left, const SemType& right) noexcept {
    if (!is_numeric_sem(left) || !is_numeric_sem(right)) return SemType{};
    if (left.kind == SemKind::Double || right.kind == SemKind::Double) {
        return float_type(true);
    }
    if (left.kind == SemKind::Float || right.kind == SemKind::Float) {
        return float_type(false);
    }
    if (!is_integer_sem(left) || !is_integer_sem(right)) return SemType{};
    const SemType a = promote_integral(left);
    const SemType b = promote_integral(right);
    if (a.is_unsigned == b.is_unsigned) {
        return a.width >= b.width ? a : b;
    }
    const SemType unsigned_type = a.is_unsigned ? a : b;
    const SemType signed_type = a.is_unsigned ? b : a;
    return unsigned_type.width >= signed_type.width ? unsigned_type : signed_type;
}

std::int64_t signed_minimum(const SemType& type) noexcept {
    if (type.width == 0 || type.width >= 64) {
        return std::numeric_limits<std::int64_t>::min();
    }
    return -(std::int64_t{1} << (type.width - 1));
}

// Mirrors the M0 interpreter's conversion rules for the scalar block.
Value convert_scalar(const Value& value, const SemType& target) {
    switch (target.kind) {
    case SemKind::Bool: {
        switch (value.type.kind) {
        case SemKind::Bool:
        case SemKind::Int:
            return make_bool_value(value.bits != 0);
        case SemKind::Float:
        case SemKind::Double:
            return make_bool_value(bits_double(value.bits) != 0.0);
        default:
            throw Failure{kErrConvert, std::string("cannot convert ") +
                                             sem_kind_name(value.type.kind) +
                                             " to bool"};
        }
    }
    case SemKind::Int: {
        switch (value.type.kind) {
        case SemKind::Bool:
            return make_int_value(target, value.bits != 0 ? 1u : 0u);
        case SemKind::Int:
            return make_int_value(target, value.bits);
        case SemKind::Float:
        case SemKind::Double: {
            const double number = bits_double(value.bits);
            if (!std::isfinite(number) ||
                number < static_cast<double>(std::numeric_limits<std::int64_t>::min()) ||
                number >= 9223372036854775808.0) {
                throw Failure{kErrFloatToInt,
                              "float-to-integer conversion is out of range"};
            }
            return make_int_value(target,
                                  static_cast<std::uint64_t>(static_cast<std::int64_t>(number)));
        }
        default:
            throw Failure{kErrConvert, std::string("cannot convert ") +
                                             sem_kind_name(value.type.kind) +
                                             " to " + sem_kind_name(target.kind)};
        }
    }
    case SemKind::Float:
    case SemKind::Double: {
        switch (value.type.kind) {
        case SemKind::Bool:
            return make_float_value(target, value.bits != 0 ? 1.0 : 0.0);
        case SemKind::Int:
            // This deliberately follows the M0 interpreter: the stored
            // integer bit pattern is interpreted as a signed 64-bit value.
            return make_float_value(
                target, static_cast<double>(static_cast<std::int64_t>(value.bits)));
        case SemKind::Float:
        case SemKind::Double:
            return make_float_value(target, bits_double(value.bits));
        default:
            throw Failure{kErrConvert, std::string("cannot convert ") +
                                             sem_kind_name(value.type.kind) +
                                             " to " + sem_kind_name(target.kind)};
        }
    }
    default:
        throw Failure{kErrConvert, std::string("unsupported conversion target ") +
                                         sem_kind_name(target.kind)};
    }
}

struct Entry {
    std::uint32_t module_index = 0;
    std::uint32_t function_index = 0;
};

} // namespace

// ---------------------------------------------------------------------------
// D37VM::Impl
// ---------------------------------------------------------------------------

struct Frame {
    std::uint32_t module_index = 0;
    std::uint32_t function_index = 0;
    std::uint32_t pc = 0;
    std::uint64_t frame_id = 0;
    std::size_t stack_base = 0;
    std::uint32_t max_stack = 0;
    std::vector<Value> locals;
};

struct D37VM::Impl {
    Impl(const backend::LoadedProgram& program, std::function<void(int64_t)> print)
        : program_(&program), print_(std::move(print)) {}

    const backend::LoadedProgram* program_;
    std::function<void(int64_t)> print_;

    std::vector<std::vector<Value>> globals_;
    std::vector<Frame> frames_;
    std::vector<Value> stack_;
    std::vector<std::unordered_map<std::uint32_t, SemType>> type_cache_;

    std::size_t steps_ = 0;
    std::uint64_t next_frame_id_ = 1;
    std::size_t total_locals_ = 0;

    // Defensive limits for malformed/hostile loaded programs.  Real stage-1
    // scalar functions stay far below these values.
    static constexpr std::size_t kMaxFrameLocals = 1u << 20;
    static constexpr std::size_t kMaxTotalLocals = 1u << 21;
    static constexpr std::size_t kMaxValueStackSlots = 1u << 22;

    [[noreturn]] void fail(const std::string& code,
                           const std::string& message) const {
        throw Failure{code, message};
    }

    // ---- module/function lookup ----

    const backend::LoadedModule& module(std::uint32_t module_index) const {
        if (module_index >= program_->modules.size()) {
            fail(kErrBadState, "module index " + std::to_string(module_index) +
                                   " is outside the loaded program");
        }
        return program_->modules[module_index];
    }

    const backend::LoadedFunction& function(std::uint32_t module_index,
                                            std::uint32_t function_index) const {
        const backend::LoadedModule& mod = module(module_index);
        if (function_index >= mod.functions.size()) {
            fail(kErrBadFunction,
                 "function index " + std::to_string(function_index) +
                     " is outside module " + std::to_string(module_index));
        }
        return mod.functions[function_index];
    }

    // ---- types ----

    SemType resolve_type(std::uint32_t module_index, std::uint32_t type_id,
                         std::unordered_set<std::uint32_t>& visiting) {
        if (type_id == 0) return SemType{};
        auto& cache = type_cache_[module_index];
        auto found = cache.find(type_id);
        if (found != cache.end()) return found->second;
        if (!visiting.insert(type_id).second) {
            // A cycle through nominal/scalar aliases has no value semantics.
            return SemType{};
        }

        const rcif::TypeRecord* record =
            module(module_index).types.find(type_id);
        SemType result;
        if (record != nullptr) {
            switch (record->kind) {
            case rcif::TypeKind::Void:
                result.kind = SemKind::Void;
                break;
            case rcif::TypeKind::Bool:
                result = bool_type();
                break;
            case rcif::TypeKind::Char:
                result = int_type(8, (record->flags & rcif::kTypeFlagUnsigned) != 0);
                break;
            case rcif::TypeKind::Short:
                result = int_type(16, (record->flags & rcif::kTypeFlagUnsigned) != 0);
                break;
            case rcif::TypeKind::Int:
                result = int_type(32, (record->flags & rcif::kTypeFlagUnsigned) != 0);
                break;
            case rcif::TypeKind::Long:
                result = int_type(64, (record->flags & rcif::kTypeFlagUnsigned) != 0);
                break;
            case rcif::TypeKind::Float:
                result = float_type(false);
                break;
            case rcif::TypeKind::Double:
                result = float_type(true);
                break;
            case rcif::TypeKind::Enum: {
                SemType base;
                if (record->base_type_id != 0 &&
                    record->base_type_id <= 0xFFFFFFFFull) {
                    base = resolve_type(module_index,
                                        static_cast<std::uint32_t>(record->base_type_id),
                                        visiting);
                }
                // The D17 lowering represents an enum as a signed int.  An
                // explicit underlying integer record is honoured when present.
                result = is_integer_sem(base) ? base : int_type(32, false);
                break;
            }
            case rcif::TypeKind::Nominal:
                if (record->base_type_id == 0 ||
                    record->base_type_id > 0xFFFFFFFFull) {
                    result = SemType{};
                } else {
                    result = resolve_type(
                        module_index,
                        static_cast<std::uint32_t>(record->base_type_id), visiting);
                }
                break;
            case rcif::TypeKind::Pointer:
            case rcif::TypeKind::Reference:
            case rcif::TypeKind::RvalueReference:
                result = address_type();
                break;
            case rcif::TypeKind::Function:
            case rcif::TypeKind::Method:
                result.kind = SemKind::Function;
                result.width = 64;
                break;
            case rcif::TypeKind::Struct:
            case rcif::TypeKind::Class:
            case rcif::TypeKind::Array:
                result.kind = SemKind::Aggregate;
                break;
            default:
                result.kind = SemKind::Unsupported;
                break;
            }
        }

        visiting.erase(type_id);
        cache.emplace(type_id, result);
        return result;
    }

    void build_type_cache() {
        type_cache_.assign(program_->modules.size(), {});
        for (std::uint32_t module_index = 0;
             module_index < program_->modules.size(); ++module_index) {
            std::unordered_set<std::uint32_t> visiting;
            for (const rcif::TypeRecord& record :
                 program_->modules[module_index].types.types) {
                if (record.type_id > 0xFFFFFFFFull) continue;
                resolve_type(module_index,
                             static_cast<std::uint32_t>(record.type_id), visiting);
            }
        }
    }

    SemType type_sem(std::uint32_t module_index, std::uint32_t type_id) const {
        if (type_id == 0) return SemType{};
        if (module_index >= type_cache_.size()) return SemType{};
        const auto& cache = type_cache_[module_index];
        auto found = cache.find(type_id);
        if (found == cache.end()) return SemType{};
        return found->second;
    }

    SemType require_scalar(std::uint32_t module_index, std::uint32_t type_id,
                           const char* what) const {
        const SemType type = type_sem(module_index, type_id);
        switch (type.kind) {
        case SemKind::Bool:
        case SemKind::Int:
        case SemKind::Float:
        case SemKind::Double:
            return type;
        case SemKind::Unknown:
        case SemKind::Unsupported:
            fail(kErrBadType, std::string(what) + " refers to type id " +
                                  std::to_string(type_id) +
                                  ", which is not a known scalar type");
        case SemKind::Void:
            fail(kErrUnsupported, std::string(what) + " has void type id " +
                                      std::to_string(type_id));
        case SemKind::Address:
            fail(kErrUnsupported,
                 std::string(what) + " uses a pointer/reference value (type id " +
                     std::to_string(type_id) + "); pointer values are stage 2");
        case SemKind::Function:
            fail(kErrUnsupported,
                 std::string(what) + " uses a function value (type id " +
                     std::to_string(type_id) + "); function values are stage 2");
        case SemKind::Aggregate:
            fail(kErrUnsupported,
                 std::string(what) + " uses a struct/array value (type id " +
                     std::to_string(type_id) + "); aggregates are stage 2");
        }
        fail(kErrBadType, std::string(what) + " has an unusable type");
    }

    // A D37 null constant (PUSH_NULL / PUSH_CONST Null) is the zero value of
    // the type named by the instruction.  Scalar nulls are zeros; pointer and
    // function nulls are represented as zero address/code values so that the
    // instruction itself is supported.  Any later pointer/function operation
    // is still rejected as stage 2, and dereferencing the null address is a
    // runtime E_D37_VM_BAD_ADDRESS.
    Value null_value_for_type(const SemType& type, const char* what) const {
        if (is_scalar_sem(type)) return zero_value(type);
        if (type.kind == SemKind::Address) return make_address_value(0);
        if (type.kind == SemKind::Function) {
            Value value;
            value.bits = 0;
            value.type = type;
            return value;
        }
        if (type.kind == SemKind::Aggregate) {
            fail(kErrUnsupported,
                 std::string(what) + " of an aggregate type is stage 2");
        }
        if (type.kind == SemKind::Void) {
            fail(kErrUnsupported,
                 std::string(what) + " has a void type");
        }
        fail(kErrBadType, std::string(what) +
                              " refers to a type that is not known");
    }

    // ---- globals ----

    // Stage 1 executes function imports only.  Type/Const imports are already
    // rejected by the loader; a resolved Global import is rejected here even
    // when no instruction would touch it, so that the unsupported feature is
    // reported instead of being silently ignored.
    void validate_imports() const {
        for (const backend::LoadedModule& mod : program_->modules) {
            for (const backend::LoadedImport& import : mod.imports) {
                if (import.kind != fmt::RcsImportKind::Func) {
                    fail(kErrUnsupported,
                         "module " + std::to_string(mod.module_index) +
                             " imports '" + import.name +
                             "', which is not a function import; global/type/"
                             "const imports are stage 2");
                }
            }
        }
    }

    void initialize_globals() {
        globals_.assign(program_->modules.size(), {});
        for (std::uint32_t module_index = 0;
             module_index < program_->modules.size(); ++module_index) {
            const backend::LoadedModule& mod = module(module_index);
            globals_[module_index].resize(mod.globals.size());
            for (std::size_t global_index = 0; global_index < mod.globals.size();
                 ++global_index) {
                globals_[module_index][global_index] =
                    initial_global_value(mod, mod.globals[global_index]);
            }
        }
    }

    Value initial_global_value(const backend::LoadedModule& mod,
                               const backend::LoadedGlobal& global) {
        if (global.type_id > 0xFFFFFFFFull) {
            fail(kErrBadType, "global " + std::to_string(global.global_index) +
                                  " of module " + std::to_string(mod.module_index) +
                                  " has a type id outside the 32-bit type space");
        }
        const SemType target =
            type_sem(mod.module_index, static_cast<std::uint32_t>(global.type_id));

        if (global.init_kind == rcif::GlobalInitKind::Zero ||
            global.init_kind == rcif::GlobalInitKind::Function) {
            // Function-initialized globals start at zero and are written by the
            // hidden module init function, which is run before the entry.
            return zero_value(target);
        }
        if (global.init_kind != rcif::GlobalInitKind::Const) {
            fail(kErrGlobalInit, "global " + std::to_string(global.global_index) +
                                     " has an unsupported initializer kind");
        }
        if (global.init_ref >= mod.constants.constants.size()) {
            fail(kErrGlobalInit, "global " + std::to_string(global.global_index) +
                                     " refers to constant index " +
                                     std::to_string(global.init_ref) +
                                     " outside the constant table");
        }
        const rcif::Constant& constant =
            mod.constants.constants[static_cast<std::size_t>(global.init_ref)];

        if (constant.kind == rcif::ConstKind::Null) {
            return zero_value(target);
        }
        if (!is_scalar_sem(target)) {
            fail(kErrUnsupported,
                 "global " + std::to_string(global.global_index) + " of type " +
                     sem_kind_name(target.kind) +
                     " has a non-null constant initializer; non-scalar globals "
                     "are stage 2");
        }

        switch (constant.kind) {
        case rcif::ConstKind::I64:
        case rcif::ConstKind::U64: {
            const std::uint64_t bits =
                constant.kind == rcif::ConstKind::I64
                    ? static_cast<std::uint64_t>(constant.i64_value)
                    : constant.u64_value;
            if (target.kind == SemKind::Bool || is_integer_sem(target)) {
                if (target.kind == SemKind::Bool) {
                    return make_bool_value(bits != 0);
                }
                return make_int_value(target, bits);
            }
            // Integer constant for a floating global: interpret the bit
            // pattern with the constant's declared type when that type is a
            // scalar, otherwise as a signed 64-bit integer.
            SemType source_type;
            if (constant.type_ref != 0 && constant.type_ref <= 0xFFFFFFFFull) {
                source_type = type_sem(mod.module_index,
                                       static_cast<std::uint32_t>(constant.type_ref));
            }
            if (!(source_type.kind == SemKind::Bool ||
                  is_integer_sem(source_type))) {
                source_type = int_type(64, false);
            }
            Value source;
            if (source_type.kind == SemKind::Bool) {
                source = make_bool_value(bits != 0);
            } else {
                source = make_int_value(source_type, bits);
            }
            return convert_scalar(source, target);
        }
        case rcif::ConstKind::F64: {
            if (is_floating_sem(target)) {
                return make_float_value(target, constant.f64_value);
            }
            // Floating constant for an integer/bool global.  This is not
            // emitted by the D17 lowering for implicit conversions, but the
            // conversion rules are well defined, so follow the interpreter.
            return convert_scalar(
                make_float_value(float_type(true), constant.f64_value), target);
        }
        default:
            fail(kErrUnsupported,
                 "global " + std::to_string(global.global_index) + " uses constant " +
                     std::to_string(global.init_ref) + " of kind " +
                     std::to_string(static_cast<unsigned>(constant.kind)) +
                     "; string/bytes/typeref global constants are stage 2");
        }
    }

    // ---- entry lookup ----

    Entry find_entry(const std::string& name) const {
        for (const backend::LoadedGlobalSymbol& symbol : program_->global_symbols) {
            if (symbol.name != name) continue;
            if (symbol.kind != fmt::RcsSymbolKind::Func) continue;
            if (!symbol.has_definition) continue;
            const backend::LoadedFunction& fn =
                function(symbol.module_index, symbol.definition_index);
            (void)fn;
            return Entry{symbol.module_index, symbol.definition_index};
        }

        std::vector<Entry> matches;
        for (std::uint32_t module_index = 0;
             module_index < program_->modules.size(); ++module_index) {
            const backend::LoadedModule& mod = program_->modules[module_index];
            for (const backend::LoadedSymbol& symbol : mod.symbols) {
                if (symbol.name != name) continue;
                if (symbol.kind != fmt::RcsSymbolKind::Func) continue;
                if (!symbol.has_definition) continue;
                const backend::LoadedFunction& fn =
                    function(module_index, symbol.definition_index);
                (void)fn;
                bool duplicate = false;
                for (const Entry& existing : matches) {
                    if (existing.module_index == module_index &&
                        existing.function_index == symbol.definition_index) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    matches.push_back(
                        Entry{module_index, symbol.definition_index});
                }
            }
        }
        if (matches.empty()) {
            fail(kErrNoEntry, "entry function '" + name +
                                  "' was not found among the selected modules");
        }
        if (matches.size() > 1) {
            fail(kErrEntryAmbiguous,
                 "entry function '" + name +
                     "' is defined by more than one local function symbol");
        }
        return matches.front();
    }

    // ---- evaluation stack ----

    Value pop_value() {
        Frame& frame = frames_.back();
        if (stack_.size() <= frame.stack_base) {
            fail(kErrStackUnderflow,
                 "instruction needed an operand but the evaluation stack of "
                 "function " + std::to_string(frame.function_index) +
                     " is empty");
        }
        Value value = stack_.back();
        stack_.pop_back();
        return value;
    }

    void push_value(const Value& value) {
        Frame& frame = frames_.back();
        if (stack_.size() < frame.stack_base) {
            fail(kErrBadState, "internal error: evaluation stack is below the frame base");
        }
        if (stack_.size() - frame.stack_base >= frame.max_stack) {
            fail(kErrStackOverflow,
                 "evaluation stack overflow in function " +
                     std::to_string(frame.function_index) + " (max_stack " +
                     std::to_string(frame.max_stack) + ")");
        }
        if (stack_.size() >= kMaxValueStackSlots) {
            fail(kErrStackOverflow, "evaluation stack slot limit exceeded");
        }
        stack_.push_back(value);
    }

    // ---- call frames ----

    void push_frame(std::uint32_t module_index, std::uint32_t function_index,
                    const std::vector<Value>& args) {
        const backend::LoadedFunction& fn = function(module_index, function_index);
        if (args.size() != fn.parameter_count) {
            fail(kErrCallArity,
                 "function " + std::to_string(function_index) + " of module " +
                     std::to_string(module_index) + " expects " +
                     std::to_string(fn.parameter_count) + " argument(s), got " +
                     std::to_string(args.size()));
        }
        if (frames_.size() >= D37VM::kMaxCallDepth) {
            fail(kErrRecursion, "call depth limit exceeded");
        }
        if (fn.max_locals > kMaxFrameLocals) {
            fail(kErrStackOverflow,
                 "function " + std::to_string(function_index) + " of module " +
                     std::to_string(module_index) + " requests " +
                     std::to_string(fn.max_locals) +
                     " local slots, above the stage-1 frame limit");
        }
        if (args.size() > fn.max_locals) {
            fail(kErrStackOverflow,
                 "function " + std::to_string(function_index) +
                     " has more parameters than local slots");
        }
        if (total_locals_ + fn.max_locals > kMaxTotalLocals) {
            fail(kErrStackOverflow, "local storage limit exceeded");
        }
        if (next_frame_id_ > 0xFFFFFFFFull) {
            fail(kErrStackOverflow, "frame id limit exceeded");
        }

        Frame frame;
        frame.module_index = module_index;
        frame.function_index = function_index;
        frame.pc = 0;
        frame.frame_id = next_frame_id_++;
        frame.stack_base = stack_.size();
        frame.max_stack = fn.max_stack;
        frame.locals.assign(fn.max_locals, Value{});
        for (std::size_t i = 0; i < args.size(); ++i) {
            frame.locals[i] = args[i];
        }
        total_locals_ += fn.max_locals;
        frames_.push_back(std::move(frame));
    }

    void do_call(std::uint32_t module_index, std::uint32_t callee,
                 std::uint32_t argc) {
        const backend::LoadedFunction& target = function(module_index, callee);
        if (argc != target.parameter_count) {
            fail(kErrCallArity,
                 "CALL to function " + std::to_string(callee) + " of module " +
                     std::to_string(module_index) + " passes " +
                     std::to_string(argc) + " argument(s), but the callee expects " +
                     std::to_string(target.parameter_count));
        }
        Frame& caller = frames_.back();
        if (stack_.size() - caller.stack_base < argc) {
            fail(kErrStackUnderflow,
                 "CALL needs " + std::to_string(argc) +
                     " argument(s) on the caller's evaluation stack");
        }
        std::vector<Value> args(stack_.end() - argc, stack_.end());
        stack_.resize(stack_.size() - argc);
        push_frame(module_index, callee, args);
    }

    void do_call_ext(std::uint32_t module_index, std::uint32_t argc,
                     std::uint32_t import_index) {
        const backend::LoadedModule& mod = module(module_index);
        if (import_index >= mod.imports.size()) {
            fail(kErrBadImport, "CALL_EXT refers to import " +
                                    std::to_string(import_index) +
                                    " outside module " +
                                    std::to_string(module_index));
        }
        const backend::LoadedImport& import = mod.imports[import_index];
        if (import.kind != fmt::RcsImportKind::Func) {
            fail(kErrUnsupported,
                 "CALL_EXT on non-function import '" + import.name +
                     "' (type/const/global imports are stage 2)");
        }

        if (import.resolution == backend::LoadedImportResolution::ResolvedSymbol) {
            if (import.provider_function == backend::kLoadedNoIndex ||
                import.provider_module_index == backend::kLoadedNoIndex) {
                fail(kErrBadImport,
                     "resolved import '" + import.name +
                         "' has no provider function definition");
            }
            const backend::LoadedFunction& provider =
                function(import.provider_module_index, import.provider_function);
            if (argc != provider.parameter_count) {
                fail(kErrCallArity,
                     "CALL_EXT to '" + import.name + "' passes " +
                         std::to_string(argc) + " argument(s), but the provider "
                         "expects " + std::to_string(provider.parameter_count));
            }
            Frame& caller = frames_.back();
            if (stack_.size() - caller.stack_base < argc) {
                fail(kErrStackUnderflow,
                     "CALL_EXT needs " + std::to_string(argc) +
                         " argument(s) on the caller's evaluation stack");
            }
            std::vector<Value> args(stack_.end() - argc, stack_.end());
            stack_.resize(stack_.size() - argc);
            push_frame(import.provider_module_index, import.provider_function, args);
            return;
        }

        if (import.resolution == backend::LoadedImportResolution::UnresolvedHost) {
            if (import.name != "host::print") {
                fail(kErrHostUnbound,
                     "host import '" + import.name +
                         "' is not bound (stage 1 binds only host::print)");
            }
            if (argc != 1) {
                fail(kErrHostArgs,
                     "host::print expects one argument, but CALL_EXT passes " +
                         std::to_string(argc));
            }
            const Value argument = pop_value();
            const Value integer = convert_scalar(argument, int_type(32, false));
            if (print_) {
                print_(static_cast<std::int64_t>(static_cast<std::int32_t>(integer.bits)));
            }
            push_value(Value{0, int_type(32, false)});
            return;
        }

        fail(kErrBadImport, "import '" + import.name +
                                "' has not been resolved by the loader");
    }

    // ---- address dereference ----

    AddressTarget resolve_address(const Value& address) {
        if (address.type.kind != SemKind::Address) {
            fail(kErrBadAddress,
                 "LOAD_IND/STORE_IND operand is a " +
                     std::string(sem_kind_name(address.type.kind)) +
                     " value, not a local/global address");
        }
        const std::uint8_t tag =
            static_cast<std::uint8_t>(address.bits >> kAddressTagShift);
        const std::uint32_t owner = static_cast<std::uint32_t>(
            (address.bits >> kAddressOwnerShift) & kAddressOwnerMask);
        const std::uint32_t index =
            static_cast<std::uint32_t>(address.bits & kAddressIndexMask);

        if (tag == kAddressTagLocal) {
            if (frames_.empty()) {
                fail(kErrBadAddress, "local address used outside a call frame");
            }
            Frame& frame = frames_.back();
            if (owner != static_cast<std::uint32_t>(frame.frame_id & 0xFFFFFFFFull)) {
                fail(kErrBadAddress,
                     "local address does not belong to the current call frame "
                     "(dangling or cross-frame local address)");
            }
            if (index >= frame.locals.size()) {
                fail(kErrBadAddress,
                     "local address slot " + std::to_string(index) +
                         " is outside the frame's " +
                         std::to_string(frame.locals.size()) + " local slots");
            }
            return AddressTarget{true, owner, index};
        }
        if (tag == kAddressTagGlobal) {
            if (owner >= globals_.size()) {
                fail(kErrBadAddress,
                     "global address names module " + std::to_string(owner) +
                         ", which is outside the loaded program");
            }
            if (index >= globals_[owner].size()) {
                fail(kErrBadAddress,
                     "global address index " + std::to_string(index) +
                         " is outside module " + std::to_string(owner) +
                         "'s " + std::to_string(globals_[owner].size()) +
                         " global slots");
            }
            return AddressTarget{false, owner, index};
        }
        if (address.bits == 0) {
            fail(kErrBadAddress, "null pointer dereference");
        }
        fail(kErrBadAddress, "address value is not a stage-1 local/global address");
    }

    std::uint64_t read_address(const AddressTarget& target) const {
        if (target.is_local) {
            return frames_.back().locals[target.index].bits;
        }
        return globals_[target.owner][target.index].bits;
    }

    void write_address(const AddressTarget& target, const Value& value) {
        if (target.is_local) {
            frames_.back().locals[target.index] = value;
            return;
        }
        globals_[target.owner][target.index] = value;
    }

    // ---- arithmetic ----

    struct BinaryOperands {
        Value lhs;
        Value rhs;
        SemType common;
    };

    BinaryOperands pop_numeric_operands() {
        const Value rhs = pop_value();
        const Value lhs = pop_value();
        if (is_non_scalar_kind(lhs.type) || is_non_scalar_kind(rhs.type)) {
            fail(kErrUnsupported,
                 "arithmetic/bit/shift on pointer/function/aggregate values is "
                 "stage 2");
        }
        if (!is_numeric_sem(lhs.type) || !is_numeric_sem(rhs.type)) {
            fail(kErrRuntimeType, "arithmetic operator requires numeric operands");
        }
        const SemType common = common_numeric(lhs.type, rhs.type);
        if (!is_numeric_sem(common)) {
            fail(kErrRuntimeType, "arithmetic operator requires numeric operands");
        }
        return BinaryOperands{convert_scalar(lhs, common), convert_scalar(rhs, common),
                              common};
    }

    void execute_arithmetic(fmt::RCSOpcode opcode, std::uint8_t flags) {
        BinaryOperands operands = pop_numeric_operands();
        const bool is_floating = is_floating_sem(operands.common);
        if (is_floating) {
            const double a = bits_double(operands.lhs.bits);
            const double b = bits_double(operands.rhs.bits);
            double result = 0.0;
            switch (opcode) {
            case fmt::RCSOpcode::ADD: result = a + b; break;
            case fmt::RCSOpcode::SUB: result = a - b; break;
            case fmt::RCSOpcode::MUL: result = a * b; break;
            case fmt::RCSOpcode::DIV: result = a / b; break;
            default:
                fail(kErrRuntimeType, "unsupported floating operator");
            }
            push_value(make_float_value(operands.common, result));
            return;
        }

        const std::uint64_t left = operands.lhs.bits;
        const std::uint64_t right = operands.rhs.bits;
        std::uint64_t result = 0;
        switch (opcode) {
        case fmt::RCSOpcode::ADD:
            result = left + right;
            break;
        case fmt::RCSOpcode::SUB:
            result = left - right;
            break;
        case fmt::RCSOpcode::MUL:
            result = left * right;
            break;
        case fmt::RCSOpcode::DIV:
        case fmt::RCSOpcode::MOD: {
            if (right == 0) fail(kErrDivZero, "division by zero");
            if ((flags & fmt::kRcsFlagSigned) != 0) {
                const std::int64_t a = static_cast<std::int64_t>(left);
                const std::int64_t b = static_cast<std::int64_t>(right);
                if (b == -1 && a == signed_minimum(operands.common)) {
                    fail(kErrOverflow, "integer division overflow");
                }
                result = static_cast<std::uint64_t>(
                    opcode == fmt::RCSOpcode::DIV ? a / b : a % b);
            } else {
                result = opcode == fmt::RCSOpcode::DIV ? left / right
                                                       : left % right;
            }
            break;
        }
        default:
            fail(kErrRuntimeType, "unsupported arithmetic operator");
        }
        push_value(make_int_value(operands.common, result));
    }

    void execute_bitwise(fmt::RCSOpcode opcode) {
        BinaryOperands operands = pop_numeric_operands();
        if (!is_integer_sem(operands.common)) {
            fail(kErrRuntimeType, "bitwise operator requires integer operands");
        }
        std::uint64_t result = 0;
        switch (opcode) {
        case fmt::RCSOpcode::BAND: result = operands.lhs.bits & operands.rhs.bits; break;
        case fmt::RCSOpcode::BOR: result = operands.lhs.bits | operands.rhs.bits; break;
        case fmt::RCSOpcode::BXOR: result = operands.lhs.bits ^ operands.rhs.bits; break;
        default:
            fail(kErrRuntimeType, "unsupported bitwise operator");
        }
        push_value(make_int_value(operands.common, result));
    }

    void execute_shift(fmt::RCSOpcode opcode, std::uint8_t flags) {
        BinaryOperands operands = pop_numeric_operands();
        if (!is_integer_sem(operands.common)) {
            fail(kErrRuntimeType, "shift operator requires integer operands");
        }
        const std::uint8_t width = operands.common.width;
        if (width == 0) {
            fail(kErrRuntimeType, "shift operator has an unknown integer width");
        }
        std::uint64_t count = 0;
        if (operands.common.is_unsigned) {
            count = operands.rhs.bits;
            if (count >= width) fail(kErrShift, "shift count out of range");
        } else {
            const std::int64_t signed_count =
                static_cast<std::int64_t>(operands.rhs.bits);
            if (signed_count < 0 || signed_count >= width) {
                fail(kErrShift, "shift count out of range");
            }
            count = static_cast<std::uint64_t>(signed_count);
        }

        std::uint64_t result = 0;
        if (opcode == fmt::RCSOpcode::SHL) {
            result = operands.lhs.bits << count;
        } else {
            const bool arithmetic =
                opcode == fmt::RCSOpcode::SHR &&
                (flags & fmt::kRcsFlagSigned) != 0;
            if (arithmetic) {
                result = static_cast<std::uint64_t>(
                    static_cast<std::int64_t>(operands.lhs.bits) >> count);
            } else {
                // Logical shift: stay inside the operand's declared width.
                const std::uint64_t mask =
                    width >= 64 ? ~std::uint64_t{0}
                                : ((std::uint64_t{1} << width) - 1);
                result = (operands.lhs.bits & mask) >> count;
            }
        }
        push_value(make_int_value(operands.common, result));
    }

    void execute_negate(const Value& operand) {
        switch (operand.type.kind) {
        case SemKind::Float:
        case SemKind::Double:
            push_value(make_float_value(operand.type,
                                        -bits_double(operand.bits)));
            return;
        case SemKind::Int: {
            const std::uint64_t negated = std::uint64_t{0} - operand.bits;
            push_value(make_int_value(operand.type, negated));
            return;
        }
        default:
            if (is_non_scalar_kind(operand.type)) {
                fail(kErrUnsupported,
                     "unary '-' on a pointer/function/aggregate value is stage 2");
            }
            fail(kErrRuntimeType, "unary '-' requires a numeric operand");
        }
    }

    void execute_bit_not(const Value& operand) {
        if (is_non_scalar_kind(operand.type)) {
            fail(kErrUnsupported,
                 "unary '~' on a pointer/function/aggregate value is stage 2");
        }
        if (!is_integer_sem(operand.type)) {
            fail(kErrRuntimeType, "unary '~' requires an integer operand");
        }
        push_value(make_int_value(operand.type, ~operand.bits));
    }

    void execute_logical_not(const Value& operand) {
        if (is_non_scalar_kind(operand.type)) {
            fail(kErrUnsupported,
                 "logical not on a pointer/function/aggregate value is stage 2");
        }
        if (operand.type.kind != SemKind::Bool) {
            fail(kErrRuntimeType, "logical not requires a bool operand");
        }
        push_value(make_bool_value(operand.bits == 0));
    }

    void execute_compare(fmt::RCSOpcode opcode, std::uint8_t flags) {
        const Value rhs = pop_value();
        const Value lhs = pop_value();

        if (is_non_scalar_kind(lhs.type) || is_non_scalar_kind(rhs.type)) {
            fail(kErrUnsupported,
                 "comparison of pointer/function/aggregate values is stage 2");
        }

        const bool equality =
            opcode == fmt::RCSOpcode::EQ || opcode == fmt::RCSOpcode::NE;
        if (equality && lhs.type.kind == SemKind::Bool &&
            rhs.type.kind == SemKind::Bool) {
            bool equal = lhs.bits == rhs.bits;
            if (opcode == fmt::RCSOpcode::NE) equal = !equal;
            push_value(make_bool_value(equal));
            return;
        }

        if (equality) {
            if (!is_numeric_sem(lhs.type) || !is_numeric_sem(rhs.type)) {
                fail(kErrCompare, "operands are not comparable");
            }
        } else if (!is_numeric_sem(lhs.type) || !is_numeric_sem(rhs.type)) {
            fail(kErrCompare, "relational operands must be numeric");
        }

        const SemType common = common_numeric(lhs.type, rhs.type);
        if (!is_numeric_sem(common)) {
            fail(kErrCompare, "operands are not comparable");
        }
        const Value a = convert_scalar(lhs, common);
        const Value b = convert_scalar(rhs, common);

        if (is_floating_sem(common)) {
            const double left = bits_double(a.bits);
            const double right = bits_double(b.bits);
            bool result = false;
            switch (opcode) {
            case fmt::RCSOpcode::EQ: result = left == right; break;
            case fmt::RCSOpcode::NE: result = left != right; break;
            case fmt::RCSOpcode::LT: result = left < right; break;
            case fmt::RCSOpcode::GT: result = left > right; break;
            case fmt::RCSOpcode::LE: result = left <= right; break;
            case fmt::RCSOpcode::GE: result = left >= right; break;
            default:
                fail(kErrRuntimeType, "unsupported comparison operator");
            }
            push_value(make_bool_value(result));
            return;
        }

        bool result = false;
        if (equality) {
            const bool equal = a.bits == b.bits;
            result = opcode == fmt::RCSOpcode::EQ ? equal : !equal;
        } else if ((flags & fmt::kRcsFlagSigned) != 0) {
            const std::int64_t left = static_cast<std::int64_t>(a.bits);
            const std::int64_t right = static_cast<std::int64_t>(b.bits);
            switch (opcode) {
            case fmt::RCSOpcode::LT: result = left < right; break;
            case fmt::RCSOpcode::GT: result = left > right; break;
            case fmt::RCSOpcode::LE: result = left <= right; break;
            case fmt::RCSOpcode::GE: result = left >= right; break;
            default:
                fail(kErrRuntimeType, "unsupported comparison operator");
            }
        } else {
            const std::uint64_t left = a.bits;
            const std::uint64_t right = b.bits;
            switch (opcode) {
            case fmt::RCSOpcode::LT: result = left < right; break;
            case fmt::RCSOpcode::GT: result = left > right; break;
            case fmt::RCSOpcode::LE: result = left <= right; break;
            case fmt::RCSOpcode::GE: result = left >= right; break;
            default:
                fail(kErrRuntimeType, "unsupported comparison operator");
            }
        }
        push_value(make_bool_value(result));
    }

    // ---- instruction dispatch ----

    void check_jump_target(const backend::LoadedFunction& fn,
                           std::uint32_t target) const {
        if (target >= fn.code.size()) {
            fail(kErrBadJump, "jump target " + std::to_string(target) +
                                  " is outside the " +
                                  std::to_string(fn.code.size()) +
                                  "-instruction function");
        }
    }

    void step() {
        Frame& frame = frames_.back();
        const std::uint32_t module_index = frame.module_index;
        const std::uint32_t function_index = frame.function_index;
        const backend::LoadedFunction& fn = function(module_index, function_index);
        if (frame.pc >= fn.code.size()) {
            fail(kErrBadState,
                 "function " + std::to_string(function_index) + " of module " +
                     std::to_string(module_index) +
                     " ran past the end of its instruction stream");
        }
        const fmt::RCSInstr instruction = fn.code[frame.pc];
        ++frame.pc;
        ++steps_;
        if (steps_ > D37VM::kMaxSteps) {
            fail(kErrStepLimit, "execution step limit exceeded");
        }

        const std::uint8_t flags = fmt::rcs_flags(instruction);
        const std::uint16_t aux = fmt::rcs_aux(instruction);
        if ((flags & static_cast<std::uint8_t>(~fmt::kRcsFlagV1Mask)) != 0) {
            fail(kErrUnsupported, "D37 instruction uses reserved flag bits");
        }
        if ((flags & fmt::kRcsFlagChecked) != 0) {
            fail(kErrUnsupported,
                 "checked arithmetic (D37 flags bit 1) is not implemented in "
                 "stage 1");
        }
        if (aux != 0) {
            fail(kErrUnsupported,
                 "D37 instruction uses auxiliary operand " + std::to_string(aux) +
                     "; stage 1 defines no auxiliary operands");
        }

        const fmt::RCSOpcode opcode =
            static_cast<fmt::RCSOpcode>(fmt::rcs_opcode(instruction));
        switch (opcode) {
        case fmt::RCSOpcode::NOP:
            return;

        case fmt::RCSOpcode::PUSH_NULL: {
            const SemType type = type_sem(module_index, instruction.b);
            push_value(null_value_for_type(type, "PUSH_NULL"));
            return;
        }

        case fmt::RCSOpcode::PUSH_CONST: {
            const backend::LoadedModule& mod = module(module_index);
            if (instruction.a >= mod.constants.constants.size()) {
                fail(kErrBadConstant,
                     "PUSH_CONST refers to constant " +
                         std::to_string(instruction.a) + " outside module " +
                         std::to_string(module_index) + "'s constant table");
            }
            const rcif::Constant& constant =
                mod.constants.constants[instruction.a];
            if (constant.kind == rcif::ConstKind::Null) {
                push_value(null_value_for_type(
                    type_sem(module_index, instruction.b), "PUSH_CONST"));
                return;
            }
            SemType type = require_scalar(module_index, instruction.b,
                                          "PUSH_CONST");
            switch (constant.kind) {
            case rcif::ConstKind::I64:
            case rcif::ConstKind::U64: {
                const std::uint64_t bits =
                    constant.kind == rcif::ConstKind::I64
                        ? static_cast<std::uint64_t>(constant.i64_value)
                        : constant.u64_value;
                if (type.kind == SemKind::Bool) {
                    push_value(make_bool_value(bits != 0));
                } else if (is_integer_sem(type)) {
                    push_value(make_int_value(type, bits));
                } else {
                    // Integer bit pattern with a floating PUSH_CONST type:
                    // convert through the constant's declared type.
                    SemType source_type;
                    if (constant.type_ref != 0 &&
                        constant.type_ref <= 0xFFFFFFFFull) {
                        source_type = type_sem(
                            module_index,
                            static_cast<std::uint32_t>(constant.type_ref));
                    }
                    if (!(source_type.kind == SemKind::Bool ||
                          is_integer_sem(source_type))) {
                        source_type = int_type(64, false);
                    }
                    Value source;
                    if (source_type.kind == SemKind::Bool) {
                        source = make_bool_value(bits != 0);
                    } else {
                        source = make_int_value(source_type, bits);
                    }
                    push_value(convert_scalar(source, type));
                }
                return;
            }
            case rcif::ConstKind::F64:
                if (is_floating_sem(type)) {
                    push_value(make_float_value(type, constant.f64_value));
                } else {
                    push_value(convert_scalar(
                        make_float_value(float_type(true), constant.f64_value), type));
                }
                return;
            default:
                fail(kErrUnsupported,
                     "PUSH_CONST of a string/bytes/typeref constant is stage 2");
            }
        }

        case fmt::RCSOpcode::LOAD_LOCAL: {
            if (instruction.a >= frame.locals.size()) {
                fail(kErrBadLocal,
                     "LOAD_LOCAL refers to local slot " +
                         std::to_string(instruction.a) +
                         " outside the frame's " +
                         std::to_string(frame.locals.size()) + " slots");
            }
            const SemType type = require_scalar(module_index, instruction.b,
                                                "LOAD_LOCAL");
            push_value(value_from_bits(type, frame.locals[instruction.a].bits));
            return;
        }

        case fmt::RCSOpcode::STORE_LOCAL: {
            if (instruction.a >= frame.locals.size()) {
                fail(kErrBadLocal,
                     "STORE_LOCAL refers to local slot " +
                         std::to_string(instruction.a) +
                         " outside the frame's " +
                         std::to_string(frame.locals.size()) + " slots");
            }
            const SemType type = require_scalar(module_index, instruction.b,
                                                "STORE_LOCAL");
            const Value value = convert_scalar(pop_value(), type);
            frame.locals[instruction.a] = value;
            return;
        }

        case fmt::RCSOpcode::LOAD_GLOBAL: {
            const backend::LoadedModule& mod = module(module_index);
            if (instruction.a >= mod.globals.size()) {
                fail(kErrBadGlobal,
                     "LOAD_GLOBAL refers to global " +
                         std::to_string(instruction.a) + " outside module " +
                         std::to_string(module_index) + "'s global table");
            }
            const SemType type = require_scalar(module_index, instruction.b,
                                                "LOAD_GLOBAL");
            push_value(value_from_bits(
                type, globals_[module_index][instruction.a].bits));
            return;
        }

        case fmt::RCSOpcode::STORE_GLOBAL: {
            const backend::LoadedModule& mod = module(module_index);
            if (instruction.a >= mod.globals.size()) {
                fail(kErrBadGlobal,
                     "STORE_GLOBAL refers to global " +
                         std::to_string(instruction.a) + " outside module " +
                         std::to_string(module_index) + "'s global table");
            }
            const SemType type = require_scalar(module_index, instruction.b,
                                                "STORE_GLOBAL");
            const Value value = convert_scalar(pop_value(), type);
            globals_[module_index][instruction.a] = value;
            return;
        }

        case fmt::RCSOpcode::DUP: {
            Frame& current = frames_.back();
            if (stack_.size() <= current.stack_base) {
                fail(kErrStackUnderflow, "DUP needs a value on the evaluation stack");
            }
            push_value(stack_.back());
            return;
        }

        case fmt::RCSOpcode::POP:
            (void)pop_value();
            return;

        case fmt::RCSOpcode::SWAP: {
            Frame& current = frames_.back();
            if (stack_.size() - current.stack_base < 2) {
                fail(kErrStackUnderflow,
                     "SWAP needs two values on the evaluation stack");
            }
            std::swap(stack_[stack_.size() - 1], stack_[stack_.size() - 2]);
            return;
        }

        case fmt::RCSOpcode::LOAD_FUNC:
            fail(kErrUnsupported,
                 "LOAD_FUNC is a stage-2 function-value instruction");

        case fmt::RCSOpcode::ADD:
        case fmt::RCSOpcode::SUB:
        case fmt::RCSOpcode::MUL:
        case fmt::RCSOpcode::DIV:
        case fmt::RCSOpcode::MOD:
            execute_arithmetic(opcode, flags);
            return;

        case fmt::RCSOpcode::NEG:
            execute_negate(pop_value());
            return;

        case fmt::RCSOpcode::BAND:
        case fmt::RCSOpcode::BOR:
        case fmt::RCSOpcode::BXOR:
            execute_bitwise(opcode);
            return;

        case fmt::RCSOpcode::BNOT:
            execute_bit_not(pop_value());
            return;

        case fmt::RCSOpcode::SHL:
        case fmt::RCSOpcode::SHR:
        case fmt::RCSOpcode::USHR:
            execute_shift(opcode, flags);
            return;

        case fmt::RCSOpcode::EQ:
        case fmt::RCSOpcode::NE:
        case fmt::RCSOpcode::LT:
        case fmt::RCSOpcode::GT:
        case fmt::RCSOpcode::LE:
        case fmt::RCSOpcode::GE:
            execute_compare(opcode, flags);
            return;

        case fmt::RCSOpcode::NOT:
            execute_logical_not(pop_value());
            return;

        case fmt::RCSOpcode::JMP:
            check_jump_target(fn, instruction.a);
            frame.pc = instruction.a;
            return;

        case fmt::RCSOpcode::JZ:
        case fmt::RCSOpcode::JNZ: {
            check_jump_target(fn, instruction.a);
            const Value condition = pop_value();
            bool truth = false;
            if (condition.type.kind == SemKind::Bool ||
                condition.type.kind == SemKind::Int) {
                truth = condition.bits != 0;
            } else if (is_non_scalar_kind(condition.type)) {
                fail(kErrUnsupported,
                     "branch condition of pointer/function/aggregate type is stage 2");
            } else {
                fail(kErrRuntimeType, "branch condition is not a bool/integer value");
            }
            const bool jump = opcode == fmt::RCSOpcode::JZ ? !truth : truth;
            if (jump) frame.pc = instruction.a;
            return;
        }

        case fmt::RCSOpcode::RET: {
            if (fn.return_type_id == 0) {
                fail(kErrBadReturn,
                     "RET executed in a function with no return type (the "
                     "hidden module init function uses RET_VOID)");
            }
            if (instruction.a != fn.return_type_id) {
                fail(kErrBadReturn,
                     "RET return type id " + std::to_string(instruction.a) +
                         " does not match the function header return type id " +
                         std::to_string(fn.return_type_id));
            }
            const SemType return_type =
                type_sem(module_index, fn.return_type_id);
            if (!is_scalar_sem(return_type)) {
                require_scalar(module_index, fn.return_type_id,
                               "function return");
            }
            if (stack_.size() != frame.stack_base + 1) {
                fail(kErrBadState,
                     "RET expects exactly one value on the function's "
                     "evaluation stack");
            }
            const Value value = convert_scalar(stack_.back(), return_type);
            stack_.back() = value;
            const std::size_t locals_size = frame.locals.size();
            total_locals_ -= locals_size;
            frames_.pop_back();
            if (!frames_.empty()) {
                Frame& caller = frames_.back();
                if (stack_.size() - caller.stack_base > caller.max_stack) {
                    fail(kErrStackOverflow,
                         "return value overflows the caller's evaluation stack");
                }
            }
            return;
        }

        case fmt::RCSOpcode::RET_VOID: {
            if (fn.return_type_id != 0) {
                const SemType declared = type_sem(module_index, fn.return_type_id);
                if (declared.kind != SemKind::Void) {
                    fail(kErrBadReturn,
                         "RET_VOID executed in a function whose declared return "
                         "type is " + std::string(sem_kind_name(declared.kind)));
                }
            }
            if (stack_.size() != frame.stack_base) {
                fail(kErrBadState,
                     "RET_VOID expects an empty function evaluation stack");
            }
            total_locals_ -= frame.locals.size();
            frames_.pop_back();
            return;
        }

        case fmt::RCSOpcode::EXIT: {
            const Value code_value = pop_value();
            if (!is_integer_sem(code_value.type)) {
                fail(kErrRuntimeType, "exit code is not an integer");
            }
            throw ExitSignal{static_cast<int>(code_value.bits & 0xFFu)};
        }

        case fmt::RCSOpcode::CALL:
            do_call(module_index, instruction.a, instruction.b);
            return;

        case fmt::RCSOpcode::CALL_EXT:
            do_call_ext(module_index, instruction.b, instruction.a);
            return;

        case fmt::RCSOpcode::CALL_METHOD:
        case fmt::RCSOpcode::CALL_VIRTUAL:
            fail(kErrUnsupported,
                 "method/virtual calls are stage-2 instructions");

        case fmt::RCSOpcode::CALL_INDIRECT:
            fail(kErrUnsupported,
                 "CALL_INDIRECT is a stage-2 function-value instruction");

        case fmt::RCSOpcode::NEW_OBJECT:
        case fmt::RCSOpcode::NEW_ARRAY:
        case fmt::RCSOpcode::LOAD_FIELD:
        case fmt::RCSOpcode::STORE_FIELD:
        case fmt::RCSOpcode::LOAD_ELEM:
        case fmt::RCSOpcode::STORE_ELEM:
        case fmt::RCSOpcode::TEMP_ADDR:
        case fmt::RCSOpcode::FIELD_ADDR:
        case fmt::RCSOpcode::ELEM_ADDR:
            fail(kErrUnsupported,
                 "struct/array/field/element address instructions are stage 2");

        case fmt::RCSOpcode::LOAD_STATIC:
        case fmt::RCSOpcode::STORE_STATIC:
        case fmt::RCSOpcode::STATIC_ADDR:
        case fmt::RCSOpcode::STATIC_GUARD:
        case fmt::RCSOpcode::STATIC_DONE:
        case fmt::RCSOpcode::STATIC_FAIL:
            fail(kErrUnsupported,
                 "static local/global instructions are stage 2");

        case fmt::RCSOpcode::COPY:
        case fmt::RCSOpcode::MOVE:
        case fmt::RCSOpcode::DESTROY:
        case fmt::RCSOpcode::CHECK_NULL:
        case fmt::RCSOpcode::DELETE:
        case fmt::RCSOpcode::SIZE_OF:
            fail(kErrUnsupported,
                 "copy/move/destroy/check-null/delete/sizeof instructions are "
                 "stage 2");

        case fmt::RCSOpcode::LOCAL_ADDR: {
            if (instruction.a >= frame.locals.size()) {
                fail(kErrBadLocal,
                     "LOCAL_ADDR refers to local slot " +
                         std::to_string(instruction.a) +
                         " outside the frame's " +
                         std::to_string(frame.locals.size()) + " slots");
            }
            const std::uint64_t encoded = encode_address(
                kAddressTagLocal, frame.frame_id & 0xFFFFFFFFull, instruction.a);
            push_value(make_address_value(encoded));
            return;
        }

        case fmt::RCSOpcode::GLOBAL_ADDR: {
            const backend::LoadedModule& mod = module(module_index);
            if (instruction.a >= mod.globals.size()) {
                fail(kErrBadGlobal,
                     "GLOBAL_ADDR refers to global " +
                         std::to_string(instruction.a) + " outside module " +
                         std::to_string(module_index) + "'s global table");
            }
            if (instruction.a > kMaxAddressIndex) {
                fail(kErrBadGlobal,
                     "GLOBAL_ADDR index " + std::to_string(instruction.a) +
                         " does not fit the stage-1 address encoding");
            }
            const std::uint64_t encoded = encode_address(
                kAddressTagGlobal, module_index, instruction.a);
            push_value(make_address_value(encoded));
            return;
        }

        case fmt::RCSOpcode::CONVERT: {
            const SemType target = type_sem(module_index, instruction.a);
            if (target.kind == SemKind::Address ||
                target.kind == SemKind::Function ||
                target.kind == SemKind::Aggregate) {
                fail(kErrUnsupported,
                     "conversion to a " + std::string(sem_kind_name(target.kind)) +
                         " value is stage 2");
            }
            if (!is_scalar_sem(target)) {
                fail(kErrBadType,
                     "CONVERT target type id " + std::to_string(instruction.a) +
                         " is not a known scalar type");
            }
            const Value value = convert_scalar(pop_value(), target);
            push_value(value);
            return;
        }

        case fmt::RCSOpcode::LOAD_IND: {
            const Value address = pop_value();
            const SemType type = require_scalar(module_index, instruction.b,
                                                "LOAD_IND");
            const AddressTarget target = resolve_address(address);
            const std::uint64_t bits = read_address(target);
            push_value(value_from_bits(type, bits));
            return;
        }

        case fmt::RCSOpcode::STORE_IND: {
            const Value address = pop_value();
            const Value value = pop_value();
            const SemType type = require_scalar(module_index, instruction.b,
                                                "STORE_IND");
            const Value converted = convert_scalar(value, type);
            const AddressTarget target = resolve_address(address);
            write_address(target, converted);
            return;
        }
        }

        // Unknown opcode bytes.  The loader verifier rejects these, but a
        // hand-built LoadedProgram can still reach the VM.
        const char* name = fmt::rcs_opcode_name(fmt::rcs_opcode(instruction));
        fail(kErrUnsupported,
             name != nullptr ? std::string("unsupported D37 instruction ") + name
                             : std::string("unknown D37 opcode ") +
                                   std::to_string(fmt::rcs_opcode(instruction)));
    }

    void run_loop() {
        while (!frames_.empty()) {
            step();
        }
    }

    bool call_root(std::uint32_t module_index, std::uint32_t function_index,
                   Value* out) {
        if (!frames_.empty() || !stack_.empty()) {
            fail(kErrBadState,
                 "internal error: root call started with a non-empty VM stack");
        }
        const backend::LoadedFunction& fn = function(module_index, function_index);
        if (fn.parameter_count != 0) {
            fail(kErrCallArity,
                 "function " + std::to_string(function_index) +
                     " requires arguments and cannot be called as a root");
        }
        push_frame(module_index, function_index, {});
        run_loop();
        bool has_value = false;
        if (!stack_.empty()) {
            if (stack_.size() != 1) {
                fail(kErrBadState,
                     "internal error: root call finished with " +
                         std::to_string(stack_.size()) + " values");
            }
            has_value = true;
            if (out != nullptr) *out = stack_.back();
        }
        stack_.clear();
        return has_value;
    }

    void reset() {
        globals_.clear();
        frames_.clear();
        stack_.clear();
        type_cache_.clear();
        steps_ = 0;
        next_frame_id_ = 1;
        total_locals_ = 0;
    }

    int execute(const std::string& entry_name) {
        reset();
        build_type_cache();
        validate_imports();
        initialize_globals();

        for (std::uint32_t module_index : program_->init_order) {
            const backend::LoadedModule& mod = module(module_index);
            for (std::uint32_t function_index : mod.init_functions) {
                const backend::LoadedFunction& fn =
                    function(module_index, function_index);
                if (fn.parameter_count != 0) {
                    fail(kErrModuleInit,
                         "module init function " + std::to_string(function_index) +
                             " of module " + std::to_string(module_index) +
                             " takes " + std::to_string(fn.parameter_count) +
                             " parameter(s); init functions take none");
                }
                call_root(module_index, function_index, nullptr);
            }
        }

        const Entry entry = find_entry(entry_name);
        const backend::LoadedFunction& entry_function =
            function(entry.module_index, entry.function_index);
        if (entry_function.parameter_count != 0) {
            fail(kErrEntryArguments,
                 "entry function '" + entry_name + "' takes " +
                     std::to_string(entry_function.parameter_count) +
                     " parameter(s); stage-1 entries take none");
        }

        Value return_value;
        const bool has_value =
            call_root(entry.module_index, entry.function_index, &return_value);
        if (!has_value) {
            fail(kErrMainReturn, "entry function '" + entry_name +
                                     "' did not return an integer value");
        }
        if (!is_integer_sem(return_value.type)) {
            fail(kErrMainReturn, "entry function '" + entry_name +
                                     "' returned a " +
                                     sem_kind_name(return_value.type.kind) +
                                     " value, not an integer");
        }
        return static_cast<int>(return_value.bits & 0xFFu);
    }
};

// ---------------------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------------------

D37VM::D37VM(const backend::LoadedProgram& program, PrintFunction print)
    : impl_(std::make_unique<Impl>(program, std::move(print))) {}

D37VM::~D37VM() = default;

ExecutionResult D37VM::run(const std::string& entry) {
    ExecutionResult result;
    try {
        result.exit_code = impl_->execute(entry);
        result.ok = true;
    } catch (const ExitSignal& exit) {
        result.ok = true;
        result.exit_code = exit.code;
    } catch (const Failure& failure) {
        result.ok = false;
        result.error_code = failure.code;
        result.error_message = failure.message;
    } catch (const std::exception& error) {
        result.ok = false;
        result.error_code = "E_RUNTIME_INTERNAL";
        result.error_message = error.what();
    } catch (...) {
        result.ok = false;
        result.error_code = "E_RUNTIME_INTERNAL";
        result.error_message = "unknown internal VM error";
    }
    return result;
}

} // namespace rc
