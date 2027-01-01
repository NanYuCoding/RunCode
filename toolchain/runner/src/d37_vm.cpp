#include "rc/runner/d37_vm.hpp"

#include "rc/format/isa.hpp"
#include "rc/format/rcif.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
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
    std::uint64_t size = 0;      // aggregate byte size (Aggregate only)

    // RC-EXP-04: an Address value carries the static pointee information it
    // was loaded/converted with, so ADD/SUB can select the element stride.
    // This mirrors the verifier's VType and the JIT's SType.
    bool has_pointee = false;
    SemKind pointee_kind = SemKind::Unknown;
    std::uint64_t pointee_size = 0;
};

struct Value {
    // Integer: two's-complement/zero-extended bit pattern.  Bool: 0 or 1.
    // Float/double: the IEEE-754 double bit pattern (F32 values are already
    // rounded and stored in the same double form as the M0 interpreter).
    // Address: the VM's encoded cell address.  Function: an encoded
    // module/function handle.  Aggregate: `bytes` carries the packed
    // TypeTable layout (field/element offsets, scalar widths, pointer and
    // function handles); `bits` is unused.
    std::uint64_t bits = 0;
    SemType type;
    std::vector<std::uint8_t> bytes;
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
    type.size = 8;
    return type;
}

SemType function_type() noexcept {
    SemType type;
    type.kind = SemKind::Function;
    type.width = 64;
    type.size = 8;
    return type;
}

SemType aggregate_type(std::uint64_t bytes) noexcept {
    SemType type;
    type.kind = SemKind::Aggregate;
    type.size = bytes;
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

// Size in bytes of the scalar/handle representation used by TypeTable layout.
// Aggregates carry their size in SemType::size.  Void has size 0.
std::uint64_t scalar_byte_size(const SemType& type) noexcept {
    switch (type.kind) {
    case SemKind::Bool: return 1;
    case SemKind::Int:
        if (type.width == 0) return 8;
        return type.width >= 8 ? (type.width / 8) : 1;
    case SemKind::Float: return 4;
    case SemKind::Double: return 8;
    case SemKind::Address:
    case SemKind::Function: return 8;
    case SemKind::Aggregate: return type.size;
    default: return 0;
    }
}

std::uint64_t value_byte_size(const SemType& type) noexcept {
    if (type.kind == SemKind::Aggregate) return type.size;
    return scalar_byte_size(type);
}

// RC-EXP-04: build an Address semantic type whose static pointee is `pointee`.
// The pointer arithmetic stride is the pointee's physical byte size (classes
// include the hidden class-id field because their D17 record does).
SemType address_to(const SemType& pointee) noexcept {
    SemType type = address_type();
    type.has_pointee = true;
    type.pointee_kind = pointee.kind;
    type.pointee_size = value_byte_size(pointee);
    return type;
}

// Number of 8-byte D37 evaluation-stack slots a value occupies.  This mirrors
// the D37 backend's value_slots(): 0 for void, ceil(size/8) for aggregates,
// one for every scalar/handle.
std::uint64_t value_slot_count(const SemType& type) noexcept {
    if (type.kind == SemKind::Void) return 0;
    if (type.kind == SemKind::Aggregate) return (type.size + 7) / 8;
    return 1;
}

Value zero_value(const SemType& type) noexcept {
    Value value;
    value.bits = 0;
    value.type = type;
    if (type.kind == SemKind::Aggregate) {
        value.bytes.assign(static_cast<std::size_t>(type.size), 0);
    }
    return value;
}

Value make_function_value(std::uint64_t bits) noexcept {
    Value value;
    value.bits = bits;
    value.type = function_type();
    return value;
}

std::uint64_t double_to_float_bits(double value) noexcept {
    const float narrow = static_cast<float>(value);
    std::uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(narrow), "float must be 32-bit");
    std::memcpy(&bits, &narrow, sizeof(bits));
    return bits;
}

double float_bits_to_double(std::uint64_t bits) noexcept {
    const std::uint32_t narrow = static_cast<std::uint32_t>(bits);
    float value = 0.0f;
    std::memcpy(&value, &narrow, sizeof(value));
    return static_cast<double>(value);
}

std::uint64_t read_le(const std::vector<std::uint8_t>& bytes, std::size_t offset,
                      std::size_t count) noexcept {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < count && i < 8; ++i) {
        value |= static_cast<std::uint64_t>(bytes[offset + i]) << (8 * i);
    }
    return value;
}

void write_le(std::vector<std::uint8_t>& bytes, std::size_t offset,
              std::size_t count, std::uint64_t value) {
    for (std::size_t i = 0; i < count; ++i) {
        bytes[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

Value decode_scalar(const SemType& type, std::uint64_t raw_bits) {
    switch (type.kind) {
    case SemKind::Bool:
        return make_bool_value(raw_bits != 0);
    case SemKind::Int:
        return make_int_value(type, raw_bits);
    case SemKind::Float:
        return make_float_value(type, float_bits_to_double(raw_bits));
    case SemKind::Double:
        return make_float_value(type, bits_double(raw_bits));
    case SemKind::Address: {
        Value value;
        value.bits = raw_bits;
        value.type = type;
        return value;
    }
    case SemKind::Function: {
        Value value;
        value.bits = raw_bits;
        value.type = type;
        return value;
    }
    default: {
        Value value;
        value.bits = raw_bits;
        value.type = type;
        return value;
    }
    }
}

std::uint64_t encode_scalar(const SemType& type, const Value& value) noexcept {
    switch (type.kind) {
    case SemKind::Float:
        return double_to_float_bits(bits_double(value.bits));
    case SemKind::Bool:
        return value.bits != 0 ? 1u : 0u;
    default:
        return value.bits;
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
// M0 F1: a non-void function reached its implicit end (the D37 UNREACHABLE
// trap).  The same code is produced by the AST interpreter, the JIT and AOT.
constexpr const char* kErrNoReturn = "E_RUNTIME_NO_RETURN";
// M1D-B2a: DELETE of a pointer that is not a live NEW_OBJECT allocation
// (local/global object, stale/double delete, interior pointer). The same code
// is produced by the AST interpreter, the JIT and the AOT runtime.
constexpr const char* kErrBadDelete = "E_RUNTIME_BAD_DELETE";
// M1D-B2b: NEW_ARRAY with a negative/overflowing element count or an
// allocation beyond the VM address encoding. A runtime error, never null.
constexpr const char* kErrOutOfMemory = "E_RUNTIME_OUT_OF_MEMORY";

struct Failure {
    std::string code;
    std::string message;
};

// Thrown by EXIT.  run() turns it into a successful ExecutionResult.
struct ExitSignal {
    int code = 0;
};

// ---------------------------------------------------------------------------
// VM addresses and function handles
//
// An address is an opaque 8-byte value owned by this VM.  It names a VM cell
// (a promoted local/global storage cell) and a byte offset inside the cell's
// current value:  tag:8 | cell-id:32 | byte-offset:24.  Every dereference
// re-validates the tag, the cell id and the byte span against the cell's
// current layout size.  Addresses point at cells rather than at host frames
// or host memory, so an address that outlives its creating frame keeps the
// cell alive exactly like the M0 interpreter's shared_ptr cells.  A zero value
// is the null address.  A function value is  tag:8 | module:24 | function:32
// and is never a valid data address.
// ---------------------------------------------------------------------------

constexpr std::uint64_t kAddressTagShift = 56;
constexpr std::uint64_t kAddressCellIdShift = 24;
constexpr std::uint64_t kAddressOffsetMask = (std::uint64_t{1} << 24) - 1;
constexpr std::uint64_t kAddressCellIdMask = (std::uint64_t{1} << 32) - 1;
constexpr std::uint8_t kAddressTagCell = 0xC1;
constexpr std::uint8_t kFunctionHandleTag = 0xF1;
constexpr std::uint64_t kFunctionModuleMask = (std::uint64_t{1} << 24) - 1;
constexpr std::uint64_t kFunctionIndexMask = (std::uint64_t{1} << 32) - 1;

std::uint64_t encode_cell_address(std::uint32_t cell_id,
                                  std::uint32_t offset) noexcept {
    return (static_cast<std::uint64_t>(kAddressTagCell) << kAddressTagShift) |
           ((static_cast<std::uint64_t>(cell_id) & kAddressCellIdMask)
            << kAddressCellIdShift) |
           (static_cast<std::uint64_t>(offset) & kAddressOffsetMask);
}

std::uint64_t encode_function_handle(std::uint32_t module_index,
                                     std::uint32_t function_index) noexcept {
    return (static_cast<std::uint64_t>(kFunctionHandleTag) << kAddressTagShift) |
           ((static_cast<std::uint64_t>(module_index) & kFunctionModuleMask)
            << 32) |
           (static_cast<std::uint64_t>(function_index) & kFunctionIndexMask);
}

Value make_address_value(std::uint64_t bits, const SemType& pointee) noexcept {
    Value value;
    value.bits = bits;
    value.type = address_to(pointee);
    return value;
}

struct Cell {
    std::uint32_t id = 0;
    Value value;
    // M1D-B2a heap lifetime: NEW_OBJECT cells are heap-owned; DELETE releases
    // them and leaves a tombstone so a stale/double delete is rejected rather
    // than silently freeing twice. Local/global cells are never heap cells.
    bool heap = false;
    bool released = false;
    // M1D-B2b new-class-array metadata: one NEW_OBJECT allocation has length
    // 1, one NEW_ARRAY allocation the runtime element count (0 is valid).
    // ARRAY_LENGTH reads this only after proving the pointer is the allocation
    // start of a live heap cell, so D17 delete can run one destructor per
    // element before DELETE frees the whole allocation.
    std::uint64_t heap_length = 0;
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
            const unsigned width = target.width == 0 ? 64u : target.width;
            if (!std::isfinite(number)) {
                throw Failure{kErrFloatToInt,
                              "float-to-integer conversion is out of range"};
            }
            if (target.is_unsigned) {
                const double upper =
                    std::ldexp(1.0, static_cast<int>(width));
                if (number < 0.0 || number >= upper) {
                    throw Failure{kErrFloatToInt,
                                  "float-to-integer conversion is out of range"};
                }
                return make_int_value(target,
                                      static_cast<std::uint64_t>(number));
            }
            const double bound =
                std::ldexp(1.0, static_cast<int>(width - 1));
            if (number < -bound || number >= bound) {
                throw Failure{kErrFloatToInt,
                              "float-to-integer conversion is out of range"};
            }
            return make_int_value(
                target,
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
        case SemKind::Int: {
            // M11: convert the stored integer according to its declared
            // signedness. Unsigned long values above INT64_MAX stay positive.
            const unsigned width =
                value.type.width == 0 ? 64u : value.type.width;
            double converted = 0.0;
            if (value.type.is_unsigned) {
                if (width >= 64) {
                    converted = static_cast<double>(value.bits);
                } else {
                    const std::uint64_t mask =
                        (std::uint64_t{1} << width) - 1;
                    converted = static_cast<double>(value.bits & mask);
                }
            } else {
                converted = static_cast<double>(
                    static_cast<std::int64_t>(value.bits));
            }
            return make_float_value(target, converted);
        }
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
    // A local slot is promoted to a heap cell the first time its address is
    // taken.  Promoted cells are retained by the VM for the whole run (M0's
    // shared_ptr-cell lifetime), so an address that escapes its frame stays
    // valid; unaddressed locals cost nothing extra.
    std::vector<std::shared_ptr<Cell>> local_cells;
};

// TypeTable layout plus the semantic view of one D17/D37 type record.
struct TypeMeta {
    SemType sem;
    std::uint64_t size = 0;
    std::uint64_t align = 1;
    bool is_struct = false;
    std::vector<std::uint64_t> field_offsets;
    std::vector<std::uint64_t> field_type_ids;
};

TypeMeta unsupported_meta() {
    TypeMeta meta;
    meta.sem.kind = SemKind::Unsupported;
    meta.size = 0;
    meta.align = 1;
    return meta;
}

struct D37VM::Impl {
    Impl(const backend::LoadedProgram& program, std::function<void(int64_t)> print)
        : program_(&program), print_(std::move(print)) {}

    const backend::LoadedProgram* program_;
    std::function<void(int64_t)> print_;

    std::vector<std::vector<Value>> globals_;
    std::vector<std::vector<std::shared_ptr<Cell>>> global_cells_;
    std::vector<Frame> frames_;
    std::vector<Value> stack_;
    std::vector<std::unordered_map<std::uint64_t, TypeMeta>> type_cache_;
    // Cell id 0 is reserved for the null address.  Cells are never reused for
    // the lifetime of one run(); reset() drops them all.
    std::vector<std::shared_ptr<Cell>> cells_;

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

    TypeMeta resolve_type_meta(std::uint32_t module_index, std::uint64_t type_id,
                               std::unordered_set<std::uint64_t>& visiting) {
        if (type_id == 0) return unsupported_meta();
        auto& cache = type_cache_[module_index];
        auto found = cache.find(type_id);
        if (found != cache.end()) return found->second;
        if (!visiting.insert(type_id).second) {
            // A recursive by-value layout (or alias cycle) has no value
            // semantics.
            return unsupported_meta();
        }
        const rcif::TypeRecord* record =
            module(module_index).types.find(type_id);
        if (record == nullptr) {
            visiting.erase(type_id);
            cache.emplace(type_id, unsupported_meta());
            return cache[type_id];
        }

        TypeMeta meta;
        bool ok = true;
        auto child = [&](std::uint64_t child_id, TypeMeta& out) -> bool {
            if (child_id == 0) return false;
            out = resolve_type_meta(module_index, child_id, visiting);
            return out.sem.kind != SemKind::Unknown &&
                   out.sem.kind != SemKind::Unsupported;
        };

        switch (record->kind) {
        case rcif::TypeKind::Void:
            meta.sem.kind = SemKind::Void;
            meta.size = 0;
            meta.align = 1;
            break;
        case rcif::TypeKind::Bool:
            meta.sem = bool_type();
            meta.size = 1;
            meta.align = 1;
            break;
        case rcif::TypeKind::Char:
            meta.sem = int_type(8, (record->flags & rcif::kTypeFlagUnsigned) != 0);
            meta.size = 1;
            meta.align = 1;
            break;
        case rcif::TypeKind::Short:
            meta.sem = int_type(16, (record->flags & rcif::kTypeFlagUnsigned) != 0);
            meta.size = 2;
            meta.align = 2;
            break;
        case rcif::TypeKind::Int:
            meta.sem = int_type(32, (record->flags & rcif::kTypeFlagUnsigned) != 0);
            meta.size = 4;
            meta.align = 4;
            break;
        case rcif::TypeKind::Long:
            meta.sem = int_type(64, (record->flags & rcif::kTypeFlagUnsigned) != 0);
            meta.size = 8;
            meta.align = 8;
            break;
        case rcif::TypeKind::Float:
            meta.sem = float_type(false);
            meta.size = 4;
            meta.align = 4;
            break;
        case rcif::TypeKind::Double:
            meta.sem = float_type(true);
            meta.size = 8;
            meta.align = 8;
            break;
        case rcif::TypeKind::Enum: {
            if (record->base_type_id != 0) {
                TypeMeta base;
                if (!child(record->base_type_id, base) ||
                    !is_integer_sem(base.sem)) {
                    ok = false;
                    break;
                }
                meta = base;
            } else {
                // The D17 lowering represents an enum as a signed int.
                meta.sem = int_type(32, false);
                meta.size = 4;
                meta.align = 4;
            }
            break;
        }
        case rcif::TypeKind::Nominal: {
            TypeMeta base;
            if (record->base_type_id == 0 ||
                !child(record->base_type_id, base)) {
                ok = false;
                break;
            }
            meta = base;
            break;
        }
        case rcif::TypeKind::Pointer:
        case rcif::TypeKind::Reference:
        case rcif::TypeKind::RvalueReference:
            meta.sem = address_type();
            meta.size = 8;
            meta.align = 8;
            break;
        case rcif::TypeKind::Function:
        case rcif::TypeKind::Method:
            meta.sem = function_type();
            meta.size = 8;
            meta.align = 8;
            break;
        case rcif::TypeKind::Array: {
            TypeMeta element;
            if (record->base_type_id == 0 ||
                !child(record->base_type_id, element) ||
                record->array_bounds.empty()) {
                ok = false;
                break;
            }
            std::uint64_t count = 1;
            for (std::uint64_t bound : record->array_bounds) {
                if (bound != 0 &&
                    count > std::numeric_limits<std::uint64_t>::max() / bound) {
                    ok = false;
                    break;
                }
                count *= bound;
            }
            if (!ok) break;
            if (count != 0 &&
                element.size > std::numeric_limits<std::uint64_t>::max() / count) {
                ok = false;
                break;
            }
            meta.size = count == 0 ? 0 : element.size * count;
            meta.align = element.align;
            meta.sem = aggregate_type(meta.size);
            break;
        }
        case rcif::TypeKind::Struct:
        case rcif::TypeKind::Class: {
            if (record->base_type_id != 0) {
                ok = false;
                break;
            }
            std::uint64_t offset = 0;
            std::uint64_t max_align = 1;
            std::size_t fields = 0;
            for (const rcif::TypeItem& item : record->items) {
                if (item.role != rcif::TypeItemRole::Field) continue;
                TypeMeta field;
                if (!child(item.type_id, field)) {
                    ok = false;
                    break;
                }
                if (field.align == 0) {
                    ok = false;
                    break;
                }
                if (offset >
                    std::numeric_limits<std::uint64_t>::max() - (field.align - 1)) {
                    ok = false;
                    break;
                }
                const std::uint64_t aligned =
                    (offset + field.align - 1) / field.align * field.align;
                if (aligned >
                    std::numeric_limits<std::uint64_t>::max() - field.size) {
                    ok = false;
                    break;
                }
                meta.field_offsets.push_back(aligned);
                meta.field_type_ids.push_back(item.type_id);
                offset = aligned + field.size;
                if (field.align > max_align) max_align = field.align;
                ++fields;
            }
            if (!ok) break;
            if (fields == 0) {
                meta.size = 1;
                meta.align = 1;
            } else {
                if (offset >
                    std::numeric_limits<std::uint64_t>::max() - (max_align - 1)) {
                    ok = false;
                    break;
                }
                meta.size = (offset + max_align - 1) / max_align * max_align;
                if (meta.size == 0) meta.size = 1;
                meta.align = max_align;
            }
            meta.is_struct = true;
            meta.sem = aggregate_type(meta.size);
            break;
        }
        default:
            ok = false;
            break;
        }

        if (!ok) meta = unsupported_meta();
        visiting.erase(type_id);
        cache.emplace(type_id, meta);
        return meta;
    }

    void build_type_cache() {
        type_cache_.assign(program_->modules.size(), {});
        for (std::uint32_t module_index = 0;
             module_index < program_->modules.size(); ++module_index) {
            std::unordered_set<std::uint64_t> visiting;
            for (const rcif::TypeRecord& record :
                 program_->modules[module_index].types.types) {
                resolve_type_meta(module_index, record.type_id, visiting);
            }
        }
        // RC-EXP-04 second pass: every pointer/reference type names its
        // pointee's physical byte size. The first pass resolves all layouts;
        // this pass only reads them, so a pointer to a containing struct does
        // not disturb the by-value cycle detection. ADD/SUB use this stride.
        for (std::uint32_t module_index = 0;
             module_index < program_->modules.size(); ++module_index) {
            auto& cache = type_cache_[module_index];
            for (const rcif::TypeRecord& record :
                 program_->modules[module_index].types.types) {
                if (record.kind != rcif::TypeKind::Pointer &&
                    record.kind != rcif::TypeKind::Reference &&
                    record.kind != rcif::TypeKind::RvalueReference) {
                    continue;
                }
                if (record.base_type_id == 0) continue;
                auto base = cache.find(record.base_type_id);
                auto self = cache.find(record.type_id);
                if (base == cache.end() || self == cache.end()) continue;
                self->second.sem.has_pointee = true;
                self->second.sem.pointee_kind = base->second.sem.kind;
                self->second.sem.pointee_size = value_byte_size(base->second.sem);
            }
        }
    }

    SemType type_sem(std::uint32_t module_index, std::uint32_t type_id) const {
        if (type_id == 0) return SemType{};
        if (module_index >= type_cache_.size()) return SemType{};
        const auto& cache = type_cache_[module_index];
        auto found = cache.find(type_id);
        if (found == cache.end()) return SemType{};
        return found->second.sem;
    }

    const TypeMeta* find_type_meta(std::uint32_t module_index,
                                   std::uint32_t type_id) const {
        if (type_id == 0 || module_index >= type_cache_.size()) return nullptr;
        const auto& cache = type_cache_[module_index];
        auto found = cache.find(type_id);
        return found == cache.end() ? nullptr : &found->second;
    }

    SemType require_value(std::uint32_t module_index, std::uint32_t type_id,
                          const char* what) const {
        const SemType type = type_sem(module_index, type_id);
        switch (type.kind) {
        case SemKind::Bool:
        case SemKind::Int:
        case SemKind::Float:
        case SemKind::Double:
        case SemKind::Address:
        case SemKind::Function:
        case SemKind::Aggregate:
            return type;
        case SemKind::Unknown:
        case SemKind::Unsupported:
            fail(kErrBadType, std::string(what) + " refers to type id " +
                                  std::to_string(type_id) +
                                  ", which is not a known value type");
        case SemKind::Void:
            fail(kErrUnsupported, std::string(what) + " has void type id " +
                                      std::to_string(type_id));
        }
        fail(kErrBadType, std::string(what) + " has an unusable type");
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
        case SemKind::Function:
        case SemKind::Aggregate:
            fail(kErrUnsupported,
                 std::string(what) + " requires a scalar type (type id " +
                     std::to_string(type_id) + " is a " +
                     sem_kind_name(type.kind) + " type)");
        }
        fail(kErrBadType, std::string(what) + " has an unusable type");
    }

    // Pointer/reference pointee type id (LOCAL_ADDR/GLOBAL_ADDR carry the
    // pointer type, so the pointee names the addressed storage type).
    std::uint32_t pointer_pointee_id(std::uint32_t module_index,
                                     std::uint32_t pointer_type_id,
                                     const char* what) const {
        const rcif::TypeRecord* record =
            module(module_index).types.find(pointer_type_id);
        if (record == nullptr) {
            fail(kErrBadType, std::string(what) + " refers to pointer type id " +
                                  std::to_string(pointer_type_id) +
                                  ", which is not in the TYPES table");
        }
        if (record->kind != rcif::TypeKind::Pointer &&
            record->kind != rcif::TypeKind::Reference &&
            record->kind != rcif::TypeKind::RvalueReference) {
            fail(kErrBadType, std::string(what) + " type id " +
                                  std::to_string(pointer_type_id) +
                                  " is not a pointer/reference type");
        }
        if (record->base_type_id == 0 || record->base_type_id > 0xFFFFFFFFull) {
            fail(kErrBadType, std::string(what) + " pointer type id " +
                                  std::to_string(pointer_type_id) +
                                  " has an invalid pointee type id");
        }
        return static_cast<std::uint32_t>(record->base_type_id);
    }

    // A D37 null constant (PUSH_NULL / PUSH_CONST Null) is the zero value of
    // the type named by the instruction.  For aggregates this is the
    // all-zero aggregate; for pointers/functions the null handle.
    Value null_value_for_type(const SemType& type, const char* what) const {
        switch (type.kind) {
        case SemKind::Bool:
        case SemKind::Int:
        case SemKind::Float:
        case SemKind::Double:
        case SemKind::Address:
        case SemKind::Function:
        case SemKind::Aggregate:
            return zero_value(type);
        case SemKind::Void:
            fail(kErrUnsupported, std::string(what) + " has a void type");
        case SemKind::Unknown:
        case SemKind::Unsupported:
            break;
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
        global_cells_.assign(program_->modules.size(), {});
        for (std::uint32_t module_index = 0;
             module_index < program_->modules.size(); ++module_index) {
            const backend::LoadedModule& mod = module(module_index);
            globals_[module_index].resize(mod.globals.size());
            global_cells_[module_index].resize(mod.globals.size());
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
        const SemType target = require_value(
            mod.module_index, static_cast<std::uint32_t>(global.type_id),
            "global initializer");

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
                     " has a non-null constant initializer; only scalar/pointer/"
                     "function globals can be constant-initialized");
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

    std::uint64_t frame_stack_slots(const Frame& frame) const {
        std::uint64_t slots = 0;
        for (std::size_t i = frame.stack_base; i < stack_.size(); ++i) {
            slots += value_slot_count(stack_[i].type);
        }
        return slots;
    }

    void push_value(const Value& value) {
        Frame& frame = frames_.back();
        if (stack_.size() < frame.stack_base) {
            fail(kErrBadState, "internal error: evaluation stack is below the frame base");
        }
        const std::uint64_t used = frame_stack_slots(frame);
        const std::uint64_t add = value_slot_count(value.type);
        if (used + add > frame.max_stack) {
            fail(kErrStackOverflow,
                 "evaluation stack overflow in function " +
                     std::to_string(frame.function_index) + " (max_stack " +
                     std::to_string(frame.max_stack) + ", used " +
                     std::to_string(used) + " slots, pushing " +
                     std::to_string(add) + ")");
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
        frame.local_cells.assign(fn.max_locals, nullptr);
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

    void resolve_function_handle(const Value& value,
                                 std::uint32_t& module_index,
                                 std::uint32_t& function_index) const {
        if (value.type.kind != SemKind::Address &&
            value.type.kind != SemKind::Function) {
            fail(kErrBadFunction,
                 "CALL_INDIRECT found a " +
                     std::string(sem_kind_name(value.type.kind)) +
                     " value where a function value was expected");
        }
        if (value.bits == 0) {
            fail(kErrBadFunction, "null function value called indirectly");
        }
        const std::uint8_t tag =
            static_cast<std::uint8_t>(value.bits >> kAddressTagShift);
        if (tag != kFunctionHandleTag) {
            fail(kErrBadFunction,
                 "CALL_INDIRECT value is not a function handle (it may be a "
                 "data address or a corrupted pointer)");
        }
        module_index = static_cast<std::uint32_t>(
            (value.bits >> 32) & kFunctionModuleMask);
        function_index = static_cast<std::uint32_t>(value.bits & kFunctionIndexMask);
        function(module_index, function_index);
    }

    void do_call_indirect(std::uint32_t slot, std::uint32_t argc) {
        Frame& caller = frames_.back();
        std::uint64_t offset = 0;
        std::size_t index = stack_.size();
        for (std::size_t i = caller.stack_base; i < stack_.size(); ++i) {
            if (offset == slot) {
                index = i;
                break;
            }
            offset += value_slot_count(stack_[i].type);
        }
        if (index == stack_.size()) {
            fail(kErrBadState,
                 "CALL_INDIRECT function value slot " + std::to_string(slot) +
                     " is not an evaluation-stack slot of the current function");
        }
        if (stack_.size() - index - 1 != argc) {
            fail(kErrCallArity,
                 "CALL_INDIRECT passes " + std::to_string(argc) +
                     " argument value(s) but the stack holds " +
                     std::to_string(stack_.size() - index - 1) +
                     " value(s) above the function value");
        }
        const Value function_value = stack_[index];
        if (value_slot_count(function_value.type) != 1) {
            fail(kErrBadFunction,
                 "CALL_INDIRECT function value does not occupy exactly one "
                 "8-byte slot");
        }
        std::uint32_t callee_module = 0;
        std::uint32_t callee_function = 0;
        resolve_function_handle(function_value, callee_module, callee_function);
        const backend::LoadedFunction& target =
            function(callee_module, callee_function);
        if (argc != target.parameter_count) {
            fail(kErrCallArity,
                 "CALL_INDIRECT to function " + std::to_string(callee_function) +
                     " of module " + std::to_string(callee_module) + " passes " +
                     std::to_string(argc) + " argument(s), but the callee expects " +
                     std::to_string(target.parameter_count));
        }
        std::vector<Value> args(stack_.begin() + static_cast<std::ptrdiff_t>(index) + 1,
                                stack_.end());
        stack_.resize(index);
        push_frame(callee_module, callee_function, args);
    }

    // ---- storage cells, addresses, byte-level memory ----

    // Promotes a local/global slot to a heap cell the first time its address
    // is needed.  The cell is retained for the whole run (see cells_).
    std::uint32_t promote_slot(std::shared_ptr<Cell>& slot_cell,
                               const Value& current, const SemType& expected,
                               const char* what) {
        if (slot_cell) return slot_cell->id;
        if (expected.kind == SemKind::Void ||
            expected.kind == SemKind::Unknown ||
            expected.kind == SemKind::Unsupported) {
            fail(kErrBadType, std::string(what) +
                                  " has no addressable storage type");
        }
        if (cells_.size() > kAddressCellIdMask) {
            fail(kErrStackOverflow, "address cell limit exceeded");
        }
        Value value = current;
        if (value.type.kind == SemKind::Unknown ||
            value.type.kind == SemKind::Unsupported) {
            value = zero_value(expected);
        }
        auto cell = std::make_shared<Cell>();
        cell->id = static_cast<std::uint32_t>(cells_.size());
        cell->value = std::move(value);
        cells_.push_back(cell);
        slot_cell = cell;
        return cell->id;
    }

    struct ResolvedAddress {
        std::uint32_t cell_id = 0;
        std::uint32_t offset = 0;
        std::shared_ptr<Cell> cell;
    };

    ResolvedAddress resolve_address(const Value& address) {
        if (address.type.kind != SemKind::Address) {
            fail(kErrBadAddress,
                 "indirect load/store operand is a " +
                     std::string(sem_kind_name(address.type.kind)) +
                     " value, not an address");
        }
        if (address.bits == 0) {
            fail(kErrBadAddress, "null pointer dereference");
        }
        const std::uint8_t tag =
            static_cast<std::uint8_t>(address.bits >> kAddressTagShift);
        if (tag != kAddressTagCell) {
            fail(kErrBadAddress,
                 "address value is not a VM cell address (it may be a function "
                 "handle or a corrupted/stale pointer)");
        }
        const std::uint32_t cell_id = static_cast<std::uint32_t>(
            (address.bits >> kAddressCellIdShift) & kAddressCellIdMask);
        if (cell_id == 0 || cell_id >= cells_.size() || !cells_[cell_id]) {
            fail(kErrBadAddress,
                 "address names unknown cell " + std::to_string(cell_id));
        }
        if (cells_[cell_id]->released) {
            fail(kErrBadAddress,
                 "address names a released heap object (cell " +
                     std::to_string(cell_id) + ")");
        }
        ResolvedAddress resolved;
        resolved.cell_id = cell_id;
        resolved.offset = static_cast<std::uint32_t>(address.bits & kAddressOffsetMask);
        resolved.cell = cells_[cell_id];
        return resolved;
    }

    std::uint64_t root_size_of(const Value& root) const {
        if (root.type.kind == SemKind::Unknown ||
            root.type.kind == SemKind::Unsupported) {
            return 0;
        }
        return value_byte_size(root.type);
    }

    std::vector<std::uint8_t> root_bytes_of(const Value& root) const {
        if (root.type.kind == SemKind::Aggregate) {
            if (root.bytes.size() != root.type.size) {
                fail(kErrBadState,
                     "aggregate cell payload size " +
                         std::to_string(root.bytes.size()) +
                         " does not match its type size " +
                         std::to_string(root.type.size));
            }
            return root.bytes;
        }
        const std::uint64_t n = scalar_byte_size(root.type);
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(n), 0);
        write_le(bytes, 0, static_cast<std::size_t>(n),
                 encode_scalar(root.type, root));
        return bytes;
    }

    void check_address_span(const ResolvedAddress& ref, std::uint64_t width,
                            const char* what) const {
        const std::uint64_t root_size = root_size_of(ref.cell->value);
        if (ref.cell->value.type.kind == SemKind::Aggregate) {
            if (ref.cell->value.bytes.size() != ref.cell->value.type.size) {
                fail(kErrBadState,
                     "aggregate cell payload size does not match its type size");
            }
        }
        if (ref.offset > root_size || width > root_size - ref.offset) {
            fail(kErrBadAddress,
                 std::string(what) + " byte range [" +
                     std::to_string(ref.offset) + ", " +
                     std::to_string(ref.offset + width) + ") is outside the " +
                     std::to_string(root_size) + "-byte cell (out-of-bounds or "
                     "stale address)");
        }
    }

    Value read_memory(const ResolvedAddress& ref, const SemType& type) {
        const std::uint64_t width = value_byte_size(type);
        check_address_span(ref, width, "LOAD_IND");
        const std::vector<std::uint8_t> bytes = root_bytes_of(ref.cell->value);
        if (type.kind == SemKind::Aggregate) {
            Value value;
            value.type = type;
            value.bytes.assign(bytes.begin() + ref.offset,
                               bytes.begin() + ref.offset + width);
            return value;
        }
        if (width == 0 || width > 8) {
            fail(kErrBadType, "LOAD_IND has an unsupported value width");
        }
        const std::uint64_t raw = read_le(bytes, ref.offset,
                                          static_cast<std::size_t>(width));
        return decode_scalar(type, raw);
    }

    void write_memory(const ResolvedAddress& ref, const SemType& type,
                      const Value& source) {
        const std::uint64_t width = value_byte_size(type);
        check_address_span(ref, width, "STORE_IND");
        std::vector<std::uint8_t> payload(static_cast<std::size_t>(width), 0);
        if (type.kind == SemKind::Aggregate) {
            if (source.type.kind != SemKind::Aggregate ||
                source.bytes.size() != type.size) {
                fail(kErrRuntimeType,
                     "STORE_IND of an aggregate value has a mismatched source "
                     "value (" + std::string(sem_kind_name(source.type.kind)) +
                     ")");
            }
            payload = source.bytes;
        } else if (is_scalar_sem(type)) {
            if (!is_scalar_sem(source.type)) {
                fail(kErrRuntimeType,
                     "STORE_IND of a scalar value received a " +
                         std::string(sem_kind_name(source.type.kind)) + " value");
            }
            const Value converted = convert_scalar(source, type);
            write_le(payload, 0, static_cast<std::size_t>(width),
                     encode_scalar(type, converted));
        } else if (type.kind == SemKind::Address || type.kind == SemKind::Function) {
            if (source.type.kind != SemKind::Address &&
                source.type.kind != SemKind::Function) {
                fail(kErrRuntimeType,
                     "STORE_IND of a pointer/function value received a " +
                         std::string(sem_kind_name(source.type.kind)) + " value");
            }
            write_le(payload, 0, static_cast<std::size_t>(width), source.bits);
        } else {
            fail(kErrBadType, "STORE_IND has an unsupported target type");
        }

        Value& root = ref.cell->value;
        std::vector<std::uint8_t> bytes = root_bytes_of(root);
        std::copy(payload.begin(), payload.end(), bytes.begin() + ref.offset);
        if (root.type.kind == SemKind::Aggregate) {
            root.bytes = std::move(bytes);
        } else {
            const std::uint64_t n = scalar_byte_size(root.type);
            root = decode_scalar(root.type,
                                 read_le(bytes, 0, static_cast<std::size_t>(n)));
        }
    }

    // Converts a whole value to an instruction/declared type.  This is the
    // aggregate-copy, pointer/function-handle and scalar-conversion point used
    // by LOAD/STORE_LOCAL, LOAD/STORE_GLOBAL and RET.
    Value coerce_value(const Value& source, const SemType& target,
                       const char* what) const {
        switch (target.kind) {
        case SemKind::Aggregate: {
            if (source.type.kind == SemKind::Unknown) return zero_value(target);
            if (source.type.kind != SemKind::Aggregate) {
                fail(kErrRuntimeType,
                     std::string(what) + " needs an aggregate value but got a " +
                         sem_kind_name(source.type.kind));
            }
            if (source.bytes.size() != target.size) {
                fail(kErrRuntimeType,
                     std::string(what) + " aggregate copy size mismatch (" +
                         std::to_string(source.bytes.size()) + " vs " +
                         std::to_string(target.size) + ")");
            }
            Value value;
            value.type = target;
            value.bytes = source.bytes;
            return value;
        }
        case SemKind::Address:
        case SemKind::Function: {
            if (source.type.kind == SemKind::Unknown) {
                Value value;
                value.type = target;
                value.bits = 0;
                return value;
            }
            if (source.type.kind != SemKind::Address &&
                source.type.kind != SemKind::Function) {
                fail(kErrRuntimeType,
                     std::string(what) + " needs a pointer/function value but got a " +
                         sem_kind_name(source.type.kind));
            }
            Value value;
            value.type = target;
            value.bits = source.bits;
            return value;
        }
        case SemKind::Bool:
        case SemKind::Int:
        case SemKind::Float:
        case SemKind::Double: {
            if (source.type.kind == SemKind::Unknown) return zero_value(target);
            if (!is_scalar_sem(source.type)) {
                fail(kErrRuntimeType,
                     std::string(what) + " needs a scalar value but got a " +
                         sem_kind_name(source.type.kind));
            }
            return convert_scalar(source, target);
        }
        case SemKind::Void:
            fail(kErrUnsupported, std::string(what) + " has a void type");
        default:
            fail(kErrBadType, std::string(what) + " has an unusable type");
        }
    }

    Value load_slot_value(const Value& raw, const SemType& target,
                          const char* what) const {
        if (raw.type.kind == SemKind::Unknown ||
            raw.type.kind == SemKind::Unsupported) {
            return zero_value(target);
        }
        return coerce_value(raw, target, what);
    }

    Value fetch_local(Frame& frame, std::uint32_t slot) const {
        if (frame.local_cells[slot]) return frame.local_cells[slot]->value;
        return frame.locals[slot];
    }

    void store_local(Frame& frame, std::uint32_t slot, const Value& value,
                     const SemType& target, const char* what) {
        const Value converted = coerce_value(value, target, what);
        if (frame.local_cells[slot]) {
            frame.local_cells[slot]->value = converted;
        } else {
            frame.locals[slot] = converted;
        }
    }

    Value fetch_global(std::uint32_t module_index, std::uint32_t slot) const {
        if (module_index >= global_cells_.size() ||
            slot >= global_cells_[module_index].size()) {
            fail(kErrBadGlobal, "global slot is outside the global table");
        }
        if (global_cells_[module_index][slot]) {
            return global_cells_[module_index][slot]->value;
        }
        return globals_[module_index][slot];
    }

    void store_global(std::uint32_t module_index, std::uint32_t slot,
                      const Value& value, const SemType& target,
                      const char* what) {
        if (module_index >= global_cells_.size() ||
            slot >= global_cells_[module_index].size()) {
            fail(kErrBadGlobal, "global slot is outside the global table");
        }
        const Value converted = coerce_value(value, target, what);
        if (global_cells_[module_index][slot]) {
            global_cells_[module_index][slot]->value = converted;
        } else {
            globals_[module_index][slot] = converted;
        }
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

    // RC-EXP-04: the physical element stride of an Address operand. The pointee
    // size comes from the static pointer metadata (classes include the hidden
    // class-id field). void*, function pointers and incomplete pointees have
    // no valid element stride.
    std::uint64_t pointer_stride_sem(const SemType& pointer,
                                     const char* what) const {
        if (pointer.kind != SemKind::Address || !pointer.has_pointee) {
            fail(kErrRuntimeType,
                 std::string(what) + ": pointer arithmetic requires a pointer "
                                     "operand with a known pointee type");
        }
        if (pointer.pointee_kind == SemKind::Void ||
            pointer.pointee_kind == SemKind::Function ||
            pointer.pointee_kind == SemKind::Unknown ||
            pointer.pointee_kind == SemKind::Unsupported) {
            fail(kErrRuntimeType,
                 std::string(what) + ": pointer arithmetic requires a complete "
                                     "object pointee type");
        }
        if (pointer.pointee_size == 0) {
            fail(kErrRuntimeType,
                 std::string(what) + ": pointer arithmetic pointee has zero "
                                     "size");
        }
        return pointer.pointee_size;
    }

    void execute_pointer_arithmetic(fmt::RCSOpcode opcode, const Value& lhs,
                                    const Value& rhs) {
        const bool lhs_pointer = lhs.type.kind == SemKind::Address;
        const bool rhs_pointer = rhs.type.kind == SemKind::Address;
        auto offset_by = [](std::uint64_t bits, std::uint64_t index_bits,
                            std::uint64_t stride, bool subtract) {
            const std::uint64_t delta =
                static_cast<std::uint64_t>(static_cast<std::int64_t>(index_bits)) *
                stride;
            return subtract ? bits - delta : bits + delta;
        };
        if (opcode == fmt::RCSOpcode::ADD) {
            if (lhs_pointer && !rhs_pointer && is_integer_sem(rhs.type)) {
                const std::uint64_t stride =
                    pointer_stride_sem(lhs.type, "pointer addition");
                Value result = lhs;
                result.bits = offset_by(lhs.bits, rhs.bits, stride, false);
                push_value(result);
                return;
            }
            if (rhs_pointer && !lhs_pointer && is_integer_sem(lhs.type)) {
                const std::uint64_t stride =
                    pointer_stride_sem(rhs.type, "pointer addition");
                Value result = rhs;
                result.bits = offset_by(rhs.bits, lhs.bits, stride, false);
                push_value(result);
                return;
            }
            fail(kErrRuntimeType,
                 "pointer addition requires one object pointer and one "
                 "integer offset");
        }
        if (opcode == fmt::RCSOpcode::SUB) {
            if (lhs_pointer && !rhs_pointer && is_integer_sem(rhs.type)) {
                const std::uint64_t stride =
                    pointer_stride_sem(lhs.type, "pointer subtraction");
                Value result = lhs;
                result.bits = offset_by(lhs.bits, rhs.bits, stride, true);
                push_value(result);
                return;
            }
            if (lhs_pointer && rhs_pointer) {
                const std::uint64_t left_stride =
                    pointer_stride_sem(lhs.type, "pointer difference");
                const std::uint64_t right_stride =
                    pointer_stride_sem(rhs.type, "pointer difference");
                if (left_stride != right_stride) {
                    fail(kErrRuntimeType,
                         "pointer difference requires similar pointee types "
                         "with the same element stride");
                }
                const std::int64_t byte_difference =
                    static_cast<std::int64_t>(lhs.bits - rhs.bits);
                const std::int64_t elements =
                    byte_difference / static_cast<std::int64_t>(left_stride);
                push_value(make_int_value(
                    int_type(64, false), static_cast<std::uint64_t>(elements)));
                return;
            }
            fail(kErrRuntimeType,
                 "pointer subtraction requires a pointer minus an integer or "
                 "two similar object pointers");
        }
        fail(kErrUnsupported,
             "pointer arithmetic supports only addition and subtraction");
    }

    void execute_arithmetic(fmt::RCSOpcode opcode, std::uint8_t flags) {
        const Value rhs_value = pop_value();
        const Value lhs_value = pop_value();
        if (lhs_value.type.kind == SemKind::Address ||
            rhs_value.type.kind == SemKind::Address) {
            execute_pointer_arithmetic(opcode, lhs_value, rhs_value);
            return;
        }
        if (is_non_scalar_kind(lhs_value.type) ||
            is_non_scalar_kind(rhs_value.type)) {
            fail(kErrUnsupported,
                 "arithmetic/bit/shift on pointer/function/aggregate values is "
                 "stage 2");
        }
        if (!is_numeric_sem(lhs_value.type) ||
            !is_numeric_sem(rhs_value.type)) {
            fail(kErrRuntimeType,
                 "arithmetic operator requires numeric operands");
        }
        const SemType common = common_numeric(lhs_value.type, rhs_value.type);
        if (!is_numeric_sem(common)) {
            fail(kErrRuntimeType,
                 "arithmetic operator requires numeric operands");
        }
        BinaryOperands operands{convert_scalar(lhs_value, common),
                                convert_scalar(rhs_value, common), common};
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

        const bool equality =
            opcode == fmt::RCSOpcode::EQ || opcode == fmt::RCSOpcode::NE;
        const bool lhs_handle = lhs.type.kind == SemKind::Address ||
                                lhs.type.kind == SemKind::Function;
        const bool rhs_handle = rhs.type.kind == SemKind::Address ||
                                rhs.type.kind == SemKind::Function;
        if (lhs_handle || rhs_handle) {
            if (equality && lhs_handle && rhs_handle) {
                bool equal = lhs.bits == rhs.bits;
                if (opcode == fmt::RCSOpcode::NE) equal = !equal;
                push_value(make_bool_value(equal));
                return;
            }
            // RC-EXP-04: object pointer relational ordering compares the raw
            // address handles as unsigned values (in-array offsets are the low
            // bits of the handle). Function pointers only compare for equality.
            if (!equality && lhs.type.kind == SemKind::Address &&
                rhs.type.kind == SemKind::Address) {
                if (lhs.type.pointee_kind == SemKind::Function ||
                    rhs.type.pointee_kind == SemKind::Function) {
                    fail(kErrCompare,
                         "function pointers do not support relational ordering");
                }
                bool result = false;
                switch (opcode) {
                case fmt::RCSOpcode::LT: result = lhs.bits < rhs.bits; break;
                case fmt::RCSOpcode::GT: result = lhs.bits > rhs.bits; break;
                case fmt::RCSOpcode::LE: result = lhs.bits <= rhs.bits; break;
                case fmt::RCSOpcode::GE: result = lhs.bits >= rhs.bits; break;
                default:
                    fail(kErrCompare, "unsupported pointer comparison");
                }
                push_value(make_bool_value(result));
                return;
            }
            fail(kErrCompare,
                 "pointer/function values can only be compared for equality");
        }
        if (lhs.type.kind == SemKind::Aggregate ||
            rhs.type.kind == SemKind::Aggregate) {
            fail(kErrCompare, "aggregate values are not comparable");
        }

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
            const SemType type = require_value(module_index, instruction.b,
                                               "LOAD_LOCAL");
            const Value raw = fetch_local(frame, instruction.a);
            push_value(load_slot_value(raw, type, "LOAD_LOCAL"));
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
            const SemType type = require_value(module_index, instruction.b,
                                               "STORE_LOCAL");
            const Value value = pop_value();
            store_local(frame, instruction.a, value, type, "STORE_LOCAL");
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
            const SemType type = require_value(module_index, instruction.b,
                                               "LOAD_GLOBAL");
            const Value raw = fetch_global(module_index, instruction.a);
            push_value(load_slot_value(raw, type, "LOAD_GLOBAL"));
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
            const SemType type = require_value(module_index, instruction.b,
                                               "STORE_GLOBAL");
            const Value value = pop_value();
            store_global(module_index, instruction.a, value, type, "STORE_GLOBAL");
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

        case fmt::RCSOpcode::LOAD_FUNC: {
            const backend::LoadedModule& mod = module(module_index);
            if (instruction.a >= mod.functions.size()) {
                fail(kErrBadFunction,
                     "LOAD_FUNC refers to function " +
                         std::to_string(instruction.a) + " outside module " +
                         std::to_string(module_index) + "'s function table");
            }
            const rcif::TypeRecord* value_record =
                mod.types.find(instruction.b);
            bool function_type = false;
            if (value_record != nullptr) {
                if (value_record->kind == rcif::TypeKind::Function) {
                    function_type = true;
                } else if (value_record->kind == rcif::TypeKind::Pointer &&
                           value_record->base_type_id != 0) {
                    const rcif::TypeRecord* pointee =
                        mod.types.find(value_record->base_type_id);
                    function_type = pointee != nullptr &&
                                    pointee->kind == rcif::TypeKind::Function;
                }
            }
            if (!function_type) {
                fail(kErrBadType,
                     "LOAD_FUNC result type id " +
                         std::to_string(instruction.b) +
                         " is not a Function or Pointer(Function) type");
            }
            const SemType value_type = require_value(module_index, instruction.b,
                                                     "LOAD_FUNC");
            Value value;
            value.type = value_type;
            value.bits = encode_function_handle(module_index, instruction.a);
            push_value(value);
            return;
        }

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
            bool matches = instruction.a == fn.return_type_id;
            if (!matches) {
                // An rvalue-reference return is a value return in M0: the
                // function signature keeps the RvalueReference record, while
                // RET carries the target value type.
                const rcif::TypeRecord* declared =
                    module(module_index).types.find(fn.return_type_id);
                matches = declared != nullptr &&
                          declared->kind == rcif::TypeKind::RvalueReference &&
                          declared->base_type_id == instruction.a;
            }
            if (!matches) {
                fail(kErrBadReturn,
                     "RET return type id " + std::to_string(instruction.a) +
                         " does not match the function header return type id " +
                         std::to_string(fn.return_type_id));
            }
            const SemType return_type =
                require_value(module_index, instruction.a, "function return");
            if (stack_.size() != frame.stack_base + 1) {
                fail(kErrBadState,
                     "RET expects exactly one value on the function's "
                     "evaluation stack");
            }
            stack_.back() = coerce_value(stack_.back(), return_type, "RET");
            const std::size_t locals_size = frame.locals.size();
            total_locals_ -= locals_size;
            frames_.pop_back();
            if (!frames_.empty()) {
                Frame& caller = frames_.back();
                if (frame_stack_slots(caller) > caller.max_stack) {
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

        case fmt::RCSOpcode::UNREACHABLE: {
            // M0 F1: the D17 lowering closes a non-void function that can fall
            // through with this trap.  It has no operands and no stack effect;
            // reaching it is the M0 E_RUNTIME_NO_RETURN runtime error.
            fail(kErrNoReturn,
                 "function ended without returning a value");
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
            do_call_indirect(instruction.a, instruction.b);
            return;

        case fmt::RCSOpcode::NEW_OBJECT: {
            // M1D-B2b: allocate one zeroed object as a VM-owned heap cell. The
            // object may be a class/struct aggregate or a scalar/pointer object;
            // the cell's Value drives field, element and indirect load/store.
            const TypeMeta* meta =
                find_type_meta(module_index, instruction.a);
            if (meta == nullptr || meta->sem.kind == SemKind::Void ||
                meta->sem.kind == SemKind::Unknown ||
                meta->sem.kind == SemKind::Unsupported ||
                meta->sem.kind == SemKind::Function) {
                fail(kErrBadType,
                     "NEW_OBJECT type id " + std::to_string(instruction.a) +
                         " is not an allocatable object type");
            }
            if (meta->sem.size > kAddressOffsetMask) {
                fail(kErrBadType,
                     "NEW_OBJECT object type is too large for the VM address "
                     "encoding");
            }
            if (cells_.size() > kAddressCellIdMask) {
                fail(kErrStackOverflow, "heap object cell limit exceeded");
            }
            auto cell = std::make_shared<Cell>();
            cell->id = static_cast<std::uint32_t>(cells_.size());
            cell->heap = true;
            cell->heap_length = 1;
            cell->value.type = meta->sem;
            if (meta->sem.kind == SemKind::Aggregate) {
                cell->value.bytes.assign(
                    static_cast<std::size_t>(meta->sem.size), 0);
            }
            cells_.push_back(cell);
            push_value(make_address_value(
                encode_cell_address(cell->id, 0), meta->sem));
            return;
        }

        case fmt::RCSOpcode::NEW_ARRAY: {
            // M1D-B2b: NEW_ARRAY pops the runtime element count and allocates a
            // VM-owned cell holding exactly count * sizeof(T) zeroed bytes. The
            // address names the first element; ELEM_ADDR/LOAD_IND index it with
            // bounds checks against the cell's root size. There is no header or
            // per-element object: these elements are trivial scalars/structs.
            const TypeMeta* element =
                find_type_meta(module_index, instruction.a);
            if (element == nullptr || element->sem.kind == SemKind::Void ||
                element->sem.kind == SemKind::Unknown ||
                element->sem.kind == SemKind::Unsupported ||
                element->sem.kind == SemKind::Function) {
                fail(kErrBadType,
                     "NEW_ARRAY element type id " +
                         std::to_string(instruction.a) +
                         " is not an allocatable element type");
            }
            const Value count_value = pop_value();
            if (!is_integer_sem(count_value.type)) {
                fail(kErrRuntimeType,
                     "NEW_ARRAY element count is not an integer value");
            }
            std::uint64_t count = count_value.bits;
            if (!count_value.type.is_unsigned) {
                const std::int64_t signed_count =
                    static_cast<std::int64_t>(count_value.bits);
                if (signed_count < 0) {
                    fail(kErrOutOfMemory,
                         "NEW_ARRAY element count is negative");
                }
                count = static_cast<std::uint64_t>(signed_count);
            } else if (count_value.type.width != 0 &&
                       count_value.type.width < 64) {
                count &= (std::uint64_t{1} << count_value.type.width) - 1;
            }
            const std::uint64_t element_size = element->size;
            if (element_size != 0 &&
                count > std::numeric_limits<std::uint64_t>::max() /
                            element_size) {
                fail(kErrOutOfMemory,
                     "NEW_ARRAY allocation size overflows");
            }
            const std::uint64_t total = count * element_size;
            if (total > kAddressOffsetMask) {
                fail(kErrOutOfMemory,
                     "NEW_ARRAY allocation is too large for the VM address "
                     "encoding");
            }
            if (cells_.size() > kAddressCellIdMask) {
                fail(kErrOutOfMemory, "heap allocation cell limit exceeded");
            }
            auto cell = std::make_shared<Cell>();
            cell->id = static_cast<std::uint32_t>(cells_.size());
            cell->heap = true;
            cell->heap_length = count;
            cell->value.type = aggregate_type(total);
            cell->value.bytes.assign(static_cast<std::size_t>(total), 0);
            cells_.push_back(cell);
            push_value(make_address_value(
                encode_cell_address(cell->id, 0), element->sem));
            return;
        }

        case fmt::RCSOpcode::ARRAY_LENGTH: {
            // M1D-B2b: read the element count of one live heap allocation.
            // The pointer must be the allocation start (offset 0); a null,
            // local/global, stale, interior or foreign pointer fails with the
            // cross-engine E_RUNTIME_BAD_DELETE before any destructor runs.
            // The result is a 64-bit signed long; a NEW_OBJECT allocation has
            // length 1 and a NEW_ARRAY allocation its runtime count.
            const Value operand = pop_value();
            if (operand.type.kind != SemKind::Address) {
                fail(kErrBadDelete,
                     "ARRAY_LENGTH operand is not a heap object pointer");
            }
            if (operand.bits == 0) {
                fail(kErrBadDelete,
                     "ARRAY_LENGTH operand is a null pointer");
            }
            const std::uint8_t tag =
                static_cast<std::uint8_t>(operand.bits >> kAddressTagShift);
            const std::uint32_t cell_id = static_cast<std::uint32_t>(
                (operand.bits >> kAddressCellIdShift) & kAddressCellIdMask);
            const std::uint32_t offset = static_cast<std::uint32_t>(
                operand.bits & kAddressOffsetMask);
            if (tag != kAddressTagCell || cell_id == 0 ||
                cell_id >= cells_.size() || !cells_[cell_id] ||
                !cells_[cell_id]->heap || cells_[cell_id]->released ||
                offset != 0) {
                fail(kErrBadDelete,
                     "ARRAY_LENGTH operand is not a live heap object pointer (it "
                     "may be a local/global object, an already-deleted object, an "
                     "interior pointer, or otherwise not allocated by new)");
            }
            push_value(make_int_value(int_type(64, false),
                                      cells_[cell_id]->heap_length));
            return;
        }

        case fmt::RCSOpcode::DELETE: {
            // M1D-B2b: release one NEW_OBJECT/NEW_ARRAY cell. A null pointer is
            // a no-op; a local/global pointer, a stale (double) delete or an
            // interior pointer is rejected with the cross-engine
            // E_RUNTIME_BAD_DELETE. The destructor chain (class objects) has
            // already run in D17 lowering.
            const Value operand = pop_value();
            if (operand.type.kind != SemKind::Address) {
                fail(kErrBadDelete,
                     "DELETE operand is not a heap object pointer");
            }
            if (operand.bits == 0) return;
            const std::uint8_t tag =
                static_cast<std::uint8_t>(operand.bits >> kAddressTagShift);
            const std::uint32_t cell_id = static_cast<std::uint32_t>(
                (operand.bits >> kAddressCellIdShift) & kAddressCellIdMask);
            const std::uint32_t offset = static_cast<std::uint32_t>(
                operand.bits & kAddressOffsetMask);
            if (tag != kAddressTagCell || cell_id == 0 ||
                cell_id >= cells_.size() || !cells_[cell_id] ||
                !cells_[cell_id]->heap || cells_[cell_id]->released ||
                offset != 0) {
                fail(kErrBadDelete,
                     "DELETE operand is not a live heap object pointer (it may "
                     "be a local/global object, an already-deleted object, an "
                     "interior pointer, or otherwise not allocated by new)");
            }
            cells_[cell_id]->released = true;
            cells_[cell_id]->heap = false;
            cells_[cell_id]->value = Value{};
            return;
        }

        case fmt::RCSOpcode::LOAD_FIELD:
        case fmt::RCSOpcode::STORE_FIELD:
        case fmt::RCSOpcode::LOAD_ELEM:
        case fmt::RCSOpcode::STORE_ELEM:
        case fmt::RCSOpcode::TEMP_ADDR:
            fail(kErrUnsupported,
                 "heap array/field/element/temp instructions are not part of "
                 "the M0 subset");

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
        case fmt::RCSOpcode::SIZE_OF:
            fail(kErrUnsupported,
                 "copy/move/destroy/check-null/sizeof instructions are "
                 "stage 2");

        case fmt::RCSOpcode::LOCAL_ADDR: {
            if (instruction.a >= frame.locals.size()) {
                fail(kErrBadLocal,
                     "LOCAL_ADDR refers to local slot " +
                         std::to_string(instruction.a) +
                         " outside the frame's " +
                         std::to_string(frame.locals.size()) + " slots");
            }
            const std::uint32_t pointee = pointer_pointee_id(
                module_index, instruction.b, "LOCAL_ADDR");
            const SemType expected = require_value(module_index, pointee,
                                                   "LOCAL_ADDR");
            const Value current = fetch_local(frame, instruction.a);
            const std::uint32_t cell_id =
                promote_slot(frame.local_cells[instruction.a], current, expected,
                             "LOCAL_ADDR");
            push_value(make_address_value(encode_cell_address(cell_id, 0),
                                          expected));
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
            const std::uint32_t pointee = pointer_pointee_id(
                module_index, instruction.b, "GLOBAL_ADDR");
            const SemType expected = require_value(module_index, pointee,
                                                   "GLOBAL_ADDR");
            const Value current = fetch_global(module_index, instruction.a);
            const std::uint32_t cell_id = promote_slot(
                global_cells_[module_index][instruction.a], current, expected,
                "GLOBAL_ADDR");
            push_value(make_address_value(encode_cell_address(cell_id, 0),
                                          expected));
            return;
        }

        case fmt::RCSOpcode::FIELD_ADDR: {
            const Value base = pop_value();
            const ResolvedAddress base_ref = resolve_address(base);
            const std::uint32_t field_index = instruction.a;
            const std::uint32_t owner_type = instruction.b;
            const TypeMeta* owner = find_type_meta(module_index, owner_type);
            if (owner == nullptr || !owner->is_struct) {
                fail(kErrBadType,
                     "FIELD_ADDR owner type id " + std::to_string(owner_type) +
                         " is not a struct/class type");
            }
            if (field_index >= owner->field_offsets.size()) {
                fail(kErrBadAddress,
                     "FIELD_ADDR field " + std::to_string(field_index) +
                         " is outside type id " + std::to_string(owner_type) +
                         "'s " + std::to_string(owner->field_offsets.size()) +
                         " fields");
            }
            const SemType field_type = require_value(
                module_index,
                static_cast<std::uint32_t>(
                    owner->field_type_ids[field_index]),
                "FIELD_ADDR");
            const std::uint64_t field_offset = owner->field_offsets[field_index];
            const std::uint64_t field_size = value_byte_size(field_type);
            const std::uint64_t root_size = root_size_of(base_ref.cell->value);
            if (base_ref.offset > root_size ||
                owner->size > root_size - base_ref.offset) {
                fail(kErrBadAddress,
                     "FIELD_ADDR base does not span its " +
                         std::to_string(owner->size) + "-byte struct inside the " +
                         std::to_string(root_size) + "-byte cell");
            }
            const std::uint64_t new_offset =
                static_cast<std::uint64_t>(base_ref.offset) + field_offset;
            if (field_offset > owner->size ||
                field_size > owner->size - field_offset ||
                new_offset > kAddressOffsetMask) {
                fail(kErrBadAddress,
                     "FIELD_ADDR field offset is outside the addressable range");
            }
            push_value(make_address_value(
                encode_cell_address(base_ref.cell_id,
                                    static_cast<std::uint32_t>(new_offset)),
                field_type));
            return;
        }

        case fmt::RCSOpcode::ELEM_ADDR: {
            const Value index_value = pop_value();
            const Value base = pop_value();
            const ResolvedAddress base_ref = resolve_address(base);
            if (!is_integer_sem(index_value.type)) {
                fail(kErrRuntimeType,
                     "ELEM_ADDR index is not an integer value");
            }
            std::uint64_t index = index_value.bits;
            if (!index_value.type.is_unsigned) {
                const std::int64_t signed_index =
                    static_cast<std::int64_t>(index_value.bits);
                if (signed_index < 0) {
                    fail(kErrBadAddress,
                         "ELEM_ADDR negative element index " +
                             std::to_string(signed_index));
                }
                index = static_cast<std::uint64_t>(signed_index);
            }
            const std::uint64_t stride = instruction.a;
            if (stride == 0) {
                fail(kErrBadAddress, "ELEM_ADDR element stride is zero");
            }
            if (index >
                std::numeric_limits<std::uint64_t>::max() / stride) {
                fail(kErrBadAddress, "ELEM_ADDR element offset overflow");
            }
            const std::uint64_t delta = index * stride;
            const SemType element_type = require_value(
                module_index, instruction.b, "ELEM_ADDR");
            const std::uint64_t element_size = value_byte_size(element_type);
            const std::uint64_t root_size = root_size_of(base_ref.cell->value);
            if (base_ref.offset > root_size ||
                delta > root_size - base_ref.offset) {
                fail(kErrBadAddress,
                     "ELEM_ADDR element index " + std::to_string(index) +
                         " (stride " + std::to_string(stride) +
                         ") is outside the " + std::to_string(root_size) +
                         "-byte cell");
            }
            const std::uint64_t new_offset =
                static_cast<std::uint64_t>(base_ref.offset) + delta;
            if (element_size > root_size - new_offset ||
                new_offset > kAddressOffsetMask) {
                fail(kErrBadAddress,
                     "ELEM_ADDR element range is outside the " +
                         std::to_string(root_size) + "-byte cell");
            }
            push_value(make_address_value(
                encode_cell_address(base_ref.cell_id,
                                    static_cast<std::uint32_t>(new_offset)),
                element_type));
            return;
        }

        case fmt::RCSOpcode::CONVERT: {
            const SemType target = type_sem(module_index, instruction.a);
            const Value value = pop_value();
            push_value(coerce_value(value, target, "CONVERT"));
            return;
        }

        case fmt::RCSOpcode::LOAD_IND: {
            const Value address = pop_value();
            const SemType type = require_value(module_index, instruction.b,
                                               "LOAD_IND");
            const ResolvedAddress target = resolve_address(address);
            push_value(read_memory(target, type));
            return;
        }

        case fmt::RCSOpcode::STORE_IND: {
            const Value address = pop_value();
            const Value value = pop_value();
            const SemType type = require_value(module_index, instruction.b,
                                               "STORE_IND");
            const ResolvedAddress target = resolve_address(address);
            write_memory(target, type, value);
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
        global_cells_.clear();
        frames_.clear();
        stack_.clear();
        type_cache_.clear();
        cells_.clear();
        cells_.push_back(nullptr); // cell id 0 is the null address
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
        // M1D-B2b module teardown: after a normal entry return, run each
        // selected module's hidden teardown function. Modules are torn down in
        // reverse init_order (a module before its dependencies); inside a
        // module the hidden teardown function destroys its class-object
        // globals in reverse construction order. EXIT/runtime errors raised by
        // a destructor propagate through call_root exactly like ones raised by
        // the entry; an EXIT from the entry itself never reaches here, so
        // destructors are not run on that path and never run twice.
        for (auto it = program_->init_order.rbegin();
             it != program_->init_order.rend(); ++it) {
            const std::uint32_t module_index = *it;
            const backend::LoadedModule& mod = module(module_index);
            if (mod.hidden_teardown_function == backend::kLoadedNoIndex) {
                continue;
            }
            const backend::LoadedFunction& fn =
                function(module_index, mod.hidden_teardown_function);
            if (fn.parameter_count != 0) {
                fail(kErrModuleInit,
                     "module teardown function " +
                         std::to_string(mod.hidden_teardown_function) +
                         " of module " + std::to_string(module_index) +
                         " takes " + std::to_string(fn.parameter_count) +
                         " parameter(s); teardown functions take none");
            }
            call_root(module_index, mod.hidden_teardown_function, nullptr);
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
