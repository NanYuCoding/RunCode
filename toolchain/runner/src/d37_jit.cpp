#include "rc/runner/d37_jit.hpp"

#include "rc/format/isa.hpp"
#include "rc/format/rcif.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef DELETE
#undef DELETE
#endif
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace rc {

namespace {

namespace rcif = ::rc::format::rcif;
namespace fmt = ::rc::format;

// Compile-time caps (see the header).  They keep hostile loaded programs from
// exhausting host memory or the native stack.
constexpr std::uint32_t kMaxLocalsPerFunction = 4096;
constexpr std::uint32_t kMaxStackSlotsPerFunction = 4096;
constexpr std::size_t kMaxFunctions = 1u << 16;
constexpr std::size_t kMaxGlobals = 1u << 20;
constexpr std::size_t kMaxInstructions = 1u << 20;
constexpr std::uint64_t kNativeStackBudget = 256u * 1024u;
// M1D-B2a: delete of a pointer that is not a live NEW_OBJECT allocation.
constexpr const char* kErrBadDelete = "E_RUNTIME_BAD_DELETE";

// ---------------------------------------------------------------------------
// Runtime shared with generated code
// ---------------------------------------------------------------------------
//
// Generated code receives a JitRuntime* in a callee-saved register and uses
// these fixed offsets.  The layout is plain data so the same offsets are
// valid for every generated instruction.

struct TrapInfo {
    std::string code;
    std::string message;
};

struct RuntimeContext {
    std::vector<TrapInfo> traps;
    std::function<void(std::int64_t)> print;
    int step_trap = -1;
    int depth_trap = -1;
    int stack_trap = -1;
    int address_trap = -1;
    // M1D-B2a heap new/delete traps.
    int oom_trap = -1;
    int bad_delete_trap = -1;
    // M1D-B2b NEW_ARRAY allocation failure (negative/overflowing count or an
    // allocation beyond the address encoding); the cross-engine runtime code
    // is E_RUNTIME_OUT_OF_MEMORY.
    int array_oom_trap = -1;
    std::string dynamic_code;
    std::string dynamic_message;
};

struct JitRuntime {
    std::uint64_t steps = 0;
    std::uint64_t depth = 0;
    std::uint64_t stop = 0;  // 0 = running, 1 = failed, 2 = exited
    std::uint64_t exit_code = 0;
    std::uint64_t stack_limit = 0;
    RuntimeContext* context = nullptr;
    std::int64_t error_index = -1;
    void* cells = nullptr;                 // run-scoped cell/frame store
    void* functions = nullptr;             // FunctionMeta table
    std::uint64_t function_count = 0;
    std::uint64_t* function_addresses = nullptr;  // native code addresses
    std::uint8_t** global_data = nullptr;  // per-global cell data pointers
    std::uint32_t* global_ids = nullptr;   // per-global cell ids
    std::uint64_t global_count = 0;
};

static_assert(offsetof(JitRuntime, steps) == 0, "JitRuntime layout");
static_assert(offsetof(JitRuntime, depth) == 8, "JitRuntime layout");
static_assert(offsetof(JitRuntime, stop) == 16, "JitRuntime layout");
static_assert(offsetof(JitRuntime, exit_code) == 24, "JitRuntime layout");
static_assert(offsetof(JitRuntime, stack_limit) == 32, "JitRuntime layout");
static_assert(offsetof(JitRuntime, context) == 40, "JitRuntime layout");
static_assert(offsetof(JitRuntime, error_index) == 48, "JitRuntime layout");
static_assert(offsetof(JitRuntime, cells) == 56, "JitRuntime layout");
static_assert(offsetof(JitRuntime, functions) == 64, "JitRuntime layout");
static_assert(offsetof(JitRuntime, function_count) == 72, "JitRuntime layout");
static_assert(offsetof(JitRuntime, function_addresses) == 80,
              "JitRuntime layout");
static_assert(offsetof(JitRuntime, global_data) == 88, "JitRuntime layout");
static_assert(offsetof(JitRuntime, global_ids) == 96, "JitRuntime layout");
static_assert(offsetof(JitRuntime, global_count) == 104, "JitRuntime layout");

using JitFunction = std::uint64_t (*)(JitRuntime*, const std::uint64_t*,
                                      std::uint64_t, std::uint8_t*);

extern "C" void rc_d37jit_trap(JitRuntime* rt, std::int32_t index) {
    if (rt != nullptr && rt->stop == 0) {
        rt->stop = 1;
        rt->error_index = index;
    }
}

extern "C" void rc_d37jit_step_exceeded(JitRuntime* rt) {
    if (rt != nullptr && rt->stop == 0) {
        rt->stop = 1;
        rt->error_index = rt->context != nullptr ? rt->context->step_trap : -1;
    }
}

extern "C" void rc_d37jit_depth_exceeded(JitRuntime* rt) {
    if (rt != nullptr && rt->stop == 0) {
        rt->stop = 1;
        rt->error_index = rt->context != nullptr ? rt->context->depth_trap : -1;
    }
}

extern "C" void rc_d37jit_stack_exceeded(JitRuntime* rt) {
    if (rt != nullptr && rt->stop == 0) {
        rt->stop = 1;
        rt->error_index = rt->context != nullptr ? rt->context->stack_trap : -1;
    }
}

extern "C" void rc_d37jit_print(JitRuntime* rt, std::int64_t value) {
    if (rt == nullptr || rt->context == nullptr) return;
    RuntimeContext* context = rt->context;
    try {
        if (context->print) context->print(value);
    } catch (const std::exception& error) {
        if (rt->stop == 0) {
            rt->stop = 1;
            rt->error_index = -1;
            context->dynamic_code = D37JIT::kErrRuntimeInternal;
            context->dynamic_message = error.what();
        }
    } catch (...) {
        if (rt->stop == 0) {
            rt->stop = 1;
            rt->error_index = -1;
            context->dynamic_code = D37JIT::kErrRuntimeInternal;
            context->dynamic_message = "host::print callback threw an unknown error";
        }
    }
}

// Resolve a function value (a native code address produced by LOAD_FUNC or a
// patched relocation) to the function table entry it names.  Null, data
// addresses and anything else that is not a compiled function address fail
// with the stable E_D37_JIT_BAD_FUNCTION code; generated code then bails out of
// the run instead of calling an invalid address.  The address table is sorted
// by construction (functions are emitted in flat order), so the lookup is a
// binary search.
extern "C" std::uint64_t rc_d37jit_function_target(JitRuntime* rt,
                                                   std::uint64_t value) {
    if (rt == nullptr || rt->stop != 0) return 0;
    if (value != 0 && rt->function_addresses != nullptr) {
        std::size_t low = 0;
        std::size_t high = static_cast<std::size_t>(rt->function_count);
        while (low < high) {
            const std::size_t middle = low + (high - low) / 2;
            const std::uint64_t address = rt->function_addresses[middle];
            if (address < value) {
                low = middle + 1;
            } else if (address > value) {
                high = middle;
            } else {
                return value;
            }
        }
    }
    if (rt->stop == 0) {
        rt->stop = 1;
        rt->error_index = -1;
        if (rt->context != nullptr) {
            rt->context->dynamic_code = D37JIT::kErrBadFunction;
            rt->context->dynamic_message =
                "CALL_INDIRECT target is null or is not a compiled function "
                "address";
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Semantic types
// ---------------------------------------------------------------------------
//
// The type view mirrors the D37 VM's SemType.  Address covers pointer,
// reference and rvalue-reference values (8-byte runtime handles); Aggregate
// covers structs, arrays, enums/nominals over them and empty structs, with the
// TypeTable byte size.  An address may carry the statically known pointee of
// an address produced directly by LOCAL_ADDR/GLOBAL_ADDR/FIELD_ADDR/ELEM_ADDR;
// addresses loaded from memory carry no pointee knowledge (the VM does not
// check pointee types at run time).

struct SType {
    enum class Kind : std::uint8_t {
        Unknown,
        Void,
        Bool,
        Int,
        Float,
        Double,
        Address,
        Function,
        Aggregate
    };

    Kind kind = Kind::Unknown;
    std::uint8_t width = 0;  // Int: 8/16/32/64; Bool: 1; Float: 32; Double: 64
    bool is_unsigned = false;
    std::uint64_t aggregate_size = 0;
    std::uint64_t align = 1;

    // Address only: the statically known pointee (optional).
    bool has_pointee = false;
    Kind pointee_kind = Kind::Unknown;
    std::uint8_t pointee_width = 0;
    bool pointee_unsigned = false;
    std::uint64_t pointee_size = 0;

    // Function values (Kind::Function) and pointers/references whose target is
    // a function type (Kind::Address) carry the module-local type id of the
    // Function/Method record that supplies the signature.  The signature is
    // resolved lazily by CALL_INDIRECT, so recursive function types are not a
    // problem for SType itself.
    bool has_function_signature = false;
    std::uint32_t function_module = 0;
    std::uint64_t function_type_id = 0;

    // RC-EXP-04: a pointer/reference type loaded from a type id carries that
    // type record. The pointee is resolved lazily only when pointer arithmetic
    // needs the element stride; resolving it eagerly would misclassify a
    // self-referential struct through a pointer as a by-value cycle.
    bool has_pointer_record = false;
    std::uint32_t pointer_module = 0;
    std::uint64_t pointer_type_id = 0;

    static SType make_bool() {
        SType t;
        t.kind = Kind::Bool;
        t.width = 1;
        t.align = 1;
        return t;
    }
    static SType make_int(std::uint8_t width, bool is_unsigned) {
        SType t;
        t.kind = Kind::Int;
        t.width = width;
        t.is_unsigned = is_unsigned;
        t.align = width == 0 ? 1 : width / 8;
        return t;
    }
    static SType make_float() {
        SType t;
        t.kind = Kind::Float;
        t.width = 32;
        t.align = 4;
        return t;
    }
    static SType make_double() {
        SType t;
        t.kind = Kind::Double;
        t.width = 64;
        t.align = 8;
        return t;
    }
    static SType make_aggregate(std::uint64_t size, std::uint64_t alignment) {
        SType t;
        t.kind = Kind::Aggregate;
        t.aggregate_size = size;
        t.align = alignment == 0 ? 1 : alignment;
        return t;
    }
    static SType make_address() {
        SType t;
        t.kind = Kind::Address;
        t.width = 64;
        t.align = 8;
        return t;
    }
    static SType make_address(const SType& pointee) {
        SType t = make_address();
        t.has_pointee = true;
        t.pointee_kind = pointee.kind;
        t.pointee_width = pointee.width;
        t.pointee_unsigned = pointee.is_unsigned;
        t.pointee_size = pointee.aggregate_size;
        if (pointee.kind == Kind::Function && pointee.has_function_signature) {
            t.has_function_signature = true;
            t.function_module = pointee.function_module;
            t.function_type_id = pointee.function_type_id;
        }
        return t;
    }
    static SType make_function(std::uint32_t module_index,
                               std::uint64_t type_id) {
        SType t;
        t.kind = Kind::Function;
        t.width = 64;
        t.align = 8;
        t.has_function_signature = true;
        t.function_module = module_index;
        t.function_type_id = type_id;
        return t;
    }

    bool is_scalar() const {
        return kind == Kind::Bool || kind == Kind::Int ||
               kind == Kind::Float || kind == Kind::Double;
    }
    bool is_int() const { return kind == Kind::Int; }
    bool is_float() const {
        return kind == Kind::Float || kind == Kind::Double;
    }
    bool is_numeric() const { return is_int() || is_float(); }
    bool is_address() const { return kind == Kind::Address; }
    bool is_function() const { return kind == Kind::Function; }
    bool is_handle() const { return is_address() || is_function(); }
    bool is_aggregate() const { return kind == Kind::Aggregate; }
    bool is_value() const {
        return is_scalar() || is_handle() || is_aggregate();
    }
    bool is_non_scalar() const { return is_handle() || is_aggregate(); }

    // Byte width of the packed TypeTable representation.
    std::uint64_t byte_size() const {
        switch (kind) {
        case Kind::Bool: return 1;
        case Kind::Int:
            if (width == 0) return 8;
            return width >= 8 ? width / 8 : 1;
        case Kind::Float: return 4;
        case Kind::Double: return 8;
        case Kind::Address:
        case Kind::Function: return 8;
        case Kind::Aggregate: return aggregate_size;
        default: return 0;
        }
    }
    // Number of 8-byte D37 evaluation-stack slots.
    std::uint64_t slot_count() const {
        switch (kind) {
        case Kind::Void: return 0;
        case Kind::Aggregate: return (aggregate_size + 7) / 8;
        default: return 1;
        }
    }
};

bool same_pointee(const SType& address, const SType& type) {
    if (!address.is_address() || !address.has_pointee) return true;
    if (address.pointee_kind != type.kind) return false;
    if (type.kind == SType::Kind::Int) {
        return address.pointee_width == type.width &&
               address.pointee_unsigned == type.is_unsigned;
    }
    if (type.kind == SType::Kind::Bool) return address.pointee_width == 1;
    if (type.kind == SType::Kind::Float) return true;
    if (type.kind == SType::Kind::Double) return true;
    if (type.kind == SType::Kind::Address) return true;
    // Function signatures are kept as static metadata; the VM does not check
    // pointee equality for function handles either.
    if (type.kind == SType::Kind::Function) return true;
    if (type.kind == SType::Kind::Aggregate) {
        return address.pointee_size == type.aggregate_size;
    }
    return false;
}

bool same_type(const SType& a, const SType& b) {
    // The D37 VM's coerce_value() puts pointer/reference and function handles
    // in one class (either converts to the other); mirror that here so a
    // Function value and a Pointer(Function) value agree at merges, locals and
    // CONVERT source declarations.
    if (a.is_handle() && b.is_handle()) return true;
    if (a.kind != b.kind) return false;
    switch (a.kind) {
    case SType::Kind::Unknown:
    case SType::Kind::Void:
    case SType::Kind::Bool:
    case SType::Kind::Float:
    case SType::Kind::Double:
        return true;
    case SType::Kind::Int:
        return a.width == b.width && a.is_unsigned == b.is_unsigned;
    case SType::Kind::Address:
    case SType::Kind::Function:
        // Pointer/reference/function handles are interchangeable values in the
        // VM; pointee and signature knowledge is static bookkeeping only.
        return true;
    case SType::Kind::Aggregate:
        // The VM's SemType carries only the aggregate byte size.
        return a.aggregate_size == b.aggregate_size;
    }
    return false;
}

// The D37 VM's coerce_value() compatibility classes: a scalar target accepts
// any scalar (with a conversion), an address target accepts an address, and an
// aggregate target accepts an aggregate of the same byte size.
bool value_assignable(const SType& target, const SType& source) {
    if (target.is_scalar()) return source.is_scalar();
    if (target.is_handle()) return source.is_handle();
    if (target.is_aggregate()) {
        return source.is_aggregate() &&
               source.aggregate_size == target.aggregate_size;
    }
    return false;
}

std::string describe_type(const SType& t) {
    switch (t.kind) {
    case SType::Kind::Unknown:
        return "<unknown>";
    case SType::Kind::Void:
        return "void";
    case SType::Kind::Bool:
        return "bool";
    case SType::Kind::Float:
        return "float";
    case SType::Kind::Double:
        return "double";
    case SType::Kind::Int:
        return std::string(t.is_unsigned ? "unsigned int" : "int") +
               std::to_string(t.width);
    case SType::Kind::Function:
        return "function";
    case SType::Kind::Address: {
        if (!t.has_pointee) return "pointer/reference";
        SType pointee;
        pointee.kind = t.pointee_kind;
        pointee.width = t.pointee_width;
        pointee.is_unsigned = t.pointee_unsigned;
        pointee.aggregate_size = t.pointee_size;
        pointee.align = 1;
        return "address of " + describe_type(pointee);
    }
    case SType::Kind::Aggregate:
        return "aggregate(" + std::to_string(t.aggregate_size) + " bytes)";
    }
    return "<unknown>";
}

// The D37 VM's normalize_int_bits(): truncate to the type width and sign- or
// zero-extend into 64 bits.  Bool values are canonical 0/1.
std::uint64_t canonical_bits(const SType& type, std::uint64_t raw) {
    if (type.kind == SType::Kind::Bool) return raw != 0 ? 1u : 0u;
    if (type.kind != SType::Kind::Int) return raw;
    if (type.width == 0 || type.width >= 64) return raw;
    const std::uint64_t mask = (std::uint64_t{1} << type.width) - 1;
    std::uint64_t value = raw & mask;
    if (!type.is_unsigned) {
        const std::uint64_t sign = std::uint64_t{1} << (type.width - 1);
        if ((value & sign) != 0) value |= ~mask;
    }
    return value;
}

// The D37 VM's promote_integral(): 8/16-bit integers promote to a 32-bit
// integer (which the VM marks unsigned).  This is intentionally mirrored.
SType promote_integral(SType type) {
    if (type.kind == SType::Kind::Int && (type.width == 8 || type.width == 16)) {
        return SType::make_int(32, true);
    }
    return type;
}

SType common_numeric(const SType& left, const SType& right) {
    if (!left.is_numeric() || !right.is_numeric()) return SType{};
    if (left.kind == SType::Kind::Double ||
        right.kind == SType::Kind::Double) {
        return SType::make_double();
    }
    if (left.kind == SType::Kind::Float || right.kind == SType::Kind::Float) {
        return SType::make_float();
    }
    const SType a = promote_integral(left);
    const SType b = promote_integral(right);
    if (a.is_unsigned == b.is_unsigned) {
        return a.width >= b.width ? a : b;
    }
    const SType unsigned_type = a.is_unsigned ? a : b;
    const SType signed_type = a.is_unsigned ? b : a;
    return unsigned_type.width >= signed_type.width ? unsigned_type : signed_type;
}

// Floating-point values are stored in the same canonical 8-byte slot form as
// the D37 VM: the IEEE-754 double bit pattern of the value.  An F32 (float)
// value is first rounded to single precision and then widened again, exactly
// like the VM's make_float_value().
std::uint64_t double_to_bits(double value) {
    std::uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "double must be 64-bit");
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

double bits_to_double(std::uint64_t bits) {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// Compile-time mirror of the D37 VM's convert_scalar() for the scalar block.
// Used for constant pools and global initializers.  `range_error` reports the
// VM's E_RUNTIME_FLOAT_TO_INT condition instead of throwing.
std::uint64_t convert_scalar_bits(const SType& source, std::uint64_t bits,
                                  const SType& target, bool* range_error) {
    if (range_error != nullptr) *range_error = false;
    switch (target.kind) {
    case SType::Kind::Bool:
        if (source.kind == SType::Kind::Float ||
            source.kind == SType::Kind::Double) {
            return bits_to_double(bits) != 0.0 ? 1u : 0u;
        }
        return bits != 0 ? 1u : 0u;
    case SType::Kind::Int:
        if (source.kind == SType::Kind::Float ||
            source.kind == SType::Kind::Double) {
            const double number = bits_to_double(bits);
            const unsigned width = target.width == 0 ? 64u : target.width;
            bool in_range = std::isfinite(number);
            if (in_range && target.is_unsigned) {
                in_range = number >= 0.0 &&
                           number < std::ldexp(1.0, static_cast<int>(width));
            } else if (in_range) {
                const double bound =
                    std::ldexp(1.0, static_cast<int>(width - 1));
                in_range = number >= -bound && number < bound;
            }
            if (!in_range) {
                if (range_error != nullptr) *range_error = true;
                return 0;
            }
            if (target.is_unsigned) {
                return canonical_bits(
                    target, static_cast<std::uint64_t>(number));
            }
            return canonical_bits(
                target, static_cast<std::uint64_t>(
                            static_cast<std::int64_t>(number)));
        }
        if (source.kind == SType::Kind::Bool) {
            return canonical_bits(target, bits != 0 ? 1u : 0u);
        }
        return canonical_bits(target, bits);
    case SType::Kind::Float:
    case SType::Kind::Double: {
        double value = 0.0;
        if (source.kind == SType::Kind::Bool) {
            value = bits != 0 ? 1.0 : 0.0;
        } else if (source.kind == SType::Kind::Int) {
            const unsigned width = source.width == 0 ? 64u : source.width;
            if (source.is_unsigned) {
                if (width >= 64) {
                    value = static_cast<double>(bits);
                } else {
                    const std::uint64_t mask =
                        (std::uint64_t{1} << width) - 1;
                    value = static_cast<double>(bits & mask);
                }
            } else {
                value = static_cast<double>(static_cast<std::int64_t>(bits));
            }
        } else if (source.kind == SType::Kind::Float ||
                   source.kind == SType::Kind::Double) {
            value = bits_to_double(bits);
        } else {
            return bits;
        }
        if (target.kind == SType::Kind::Float) {
            value = static_cast<double>(static_cast<float>(value));
        }
        return double_to_bits(value);
    }
    default:
        return bits;
    }
}

std::int64_t signed_minimum(std::uint8_t width) {
    if (width == 0 || width >= 64) {
        return std::numeric_limits<std::int64_t>::min();
    }
    return -(std::int64_t{1} << (width - 1));
}

// Encode a canonical scalar value (integer bits, double bit pattern for
// float/double, or an address handle) into its packed TypeTable bytes.
void write_scalar_bytes(std::uint8_t* destination, const SType& type,
                        std::uint64_t canonical) {
    switch (type.kind) {
    case SType::Kind::Bool:
        destination[0] = canonical != 0 ? 1 : 0;
        return;
    case SType::Kind::Int: {
        const std::uint64_t width = type.byte_size();
        for (std::uint64_t i = 0; i < width && i < 8; ++i) {
            destination[i] =
                static_cast<std::uint8_t>(canonical >> (8 * i));
        }
        return;
    }
    case SType::Kind::Float: {
        const float narrow = static_cast<float>(bits_to_double(canonical));
        std::uint32_t bits = 0;
        static_assert(sizeof(bits) == sizeof(narrow), "float must be 32-bit");
        std::memcpy(&bits, &narrow, sizeof(bits));
        std::memcpy(destination, &bits, sizeof(bits));
        return;
    }
    case SType::Kind::Double:
    case SType::Kind::Address:
    case SType::Kind::Function: {
        std::memcpy(destination, &canonical, sizeof(canonical));
        return;
    }
    default:
        return;
    }
}

// Small C-ABI runtime helpers used by generated code for memory, address and
// aggregate services.  These functions do not interpret D37 instructions: they
// implement only cell allocation/dereference, bounds checks, and byte copies.
extern "C" void rc_d37jit_copy(void* destination, const void* source,
                                std::uint64_t bytes) {
    std::memcpy(destination, source, static_cast<std::size_t>(bytes));
}

extern "C" void rc_d37jit_zero(void* destination, std::uint64_t bytes) {
    std::memset(destination, 0, static_cast<std::size_t>(bytes));
}

// ---------------------------------------------------------------------------
// Compile errors
// ---------------------------------------------------------------------------

struct CompileError {
    std::string code;
    std::string message;
};

[[noreturn]] void raise(std::string code, std::string message) {
    throw CompileError{std::move(code), std::move(message)};
}

// ---------------------------------------------------------------------------
// Minimal x86-64 assembler
// ---------------------------------------------------------------------------

enum Reg : int {
    RAX = 0,
    RCX = 1,
    RDX = 2,
    RBX = 3,
    RSP = 4,
    RBP = 5,
    RSI = 6,
    RDI = 7,
    R8 = 8,
    R9 = 9,
    R10 = 10,
    R11 = 11,
    R12 = 12,
    R13 = 13,
    R14 = 14,
    R15 = 15
};

enum Xmm : int { XMM0 = 0, XMM1 = 1, XMM2 = 2, XMM3 = 3 };

// Generated-code ABI argument registers (see the header).
#if defined(_WIN32)
constexpr int kAbiArg1 = RCX;
constexpr int kAbiArg2 = RDX;
constexpr int kAbiArg3 = R8;
constexpr int kAbiArg4 = R9;
#else
constexpr int kAbiArg1 = RDI;
constexpr int kAbiArg2 = RSI;
constexpr int kAbiArg3 = RDX;
constexpr int kAbiArg4 = RCX;
#endif

class Assembler {
public:
    std::vector<std::uint8_t> bytes;

    std::size_t size() const { return bytes.size(); }
    void u8(std::uint8_t v) { bytes.push_back(v); }
    void u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void u64(std::uint64_t v) {
        for (int i = 0; i < 8; ++i) bytes.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }

    void rex(bool w, int reg, int rm) {
        std::uint8_t prefix = 0x40;
        if (w) prefix |= 0x08;
        if (reg >= 8) prefix |= 0x04;
        if (rm >= 8) prefix |= 0x01;
        if (prefix != 0x40) bytes.push_back(prefix);
    }
    void modrm(int mod, int reg, int rm) {
        u8(static_cast<std::uint8_t>((mod << 6) | ((reg & 7) << 3) | (rm & 7)));
    }
    // Emits ModRM(+SIB)+disp for [base + disp].  Never uses RIP-relative and
    // never needs a 32-bit SIB index.  RSP/R12 as base get a SIB byte.
    void mem_modrm(int reg, int base, std::int32_t disp) {
        int mod = 0;
        if (disp == 0 && base != RBP && base != R13) {
            mod = 0;
        } else if (disp >= -128 && disp <= 127) {
            mod = 1;
        } else {
            mod = 2;
        }
        modrm(mod, reg, base);
        if (base == RSP || base == R12) u8(0x24);
        if (mod == 1) {
            u8(static_cast<std::uint8_t>(static_cast<std::int8_t>(disp)));
        } else if (mod == 2) {
            u32(static_cast<std::uint32_t>(disp));
        }
    }

    void push(int reg) {
        if (reg >= 8) u8(0x41);
        u8(static_cast<std::uint8_t>(0x50 + (reg & 7)));
    }
    void pop(int reg) {
        if (reg >= 8) u8(0x41);
        u8(static_cast<std::uint8_t>(0x58 + (reg & 7)));
    }
    void ret() { u8(0xC3); }

    void mov_r64_imm64(int reg, std::uint64_t imm) {
        rex(true, 0, reg);
        u8(static_cast<std::uint8_t>(0xB8 + (reg & 7)));
        u64(imm);
    }
    void mov_r32_imm32(int reg, std::uint32_t imm) {
        rex(false, 0, reg);
        u8(static_cast<std::uint8_t>(0xB8 + (reg & 7)));
        u32(imm);
    }
    void mov_r64_r64(int dst, int src) {
        rex(true, src, dst);
        u8(0x89);
        modrm(3, src, dst);
    }
    void mov_r32_r32(int dst, int src) {
        rex(false, src, dst);
        u8(0x89);
        modrm(3, src, dst);
    }
    void mov_r64_mem(int dst, int base, std::int32_t disp) {
        rex(true, dst, base);
        u8(0x8B);
        mem_modrm(dst, base, disp);
    }
    void mov_mem_r64(int base, std::int32_t disp, int src) {
        rex(true, src, base);
        u8(0x89);
        mem_modrm(src, base, disp);
    }
    void mov_mem_imm32(int base, std::int32_t disp, std::int32_t imm) {
        rex(true, 0, base);
        u8(0xC7);
        mem_modrm(0, base, disp);
        u32(static_cast<std::uint32_t>(imm));
    }

    void add_r64_imm32(int reg, std::int32_t imm) {
        rex(true, 0, reg);
        u8(0x81);
        modrm(3, 0, reg);
        u32(static_cast<std::uint32_t>(imm));
    }
    void sub_r64_imm32(int reg, std::int32_t imm) {
        rex(true, 5, reg);
        u8(0x81);
        modrm(3, 5, reg);
        u32(static_cast<std::uint32_t>(imm));
    }
    void and_r64_imm32(int reg, std::int32_t imm) {
        rex(true, 4, reg);
        u8(0x81);
        modrm(3, 4, reg);
        u32(static_cast<std::uint32_t>(imm));
    }
    void xor_r64_imm8(int reg, std::uint8_t imm) {
        rex(true, 6, reg);
        u8(0x83);
        modrm(3, 6, reg);
        u8(imm);
    }
    void add_rax_imm32(std::int32_t imm) {
        u8(0x48);
        u8(0x05);
        u32(static_cast<std::uint32_t>(imm));
    }
    void and_rax_imm32(std::uint32_t imm) {
        u8(0x48);
        u8(0x25);
        u32(imm);
    }

    void add_r64_r64(int dst, int src) {
        rex(true, src, dst);
        u8(0x01);
        modrm(3, src, dst);
    }
    void sub_r64_r64(int dst, int src) {
        rex(true, src, dst);
        u8(0x29);
        modrm(3, src, dst);
    }
    void and_r64_r64(int dst, int src) {
        rex(true, src, dst);
        u8(0x21);
        modrm(3, src, dst);
    }
    void or_r64_r64(int dst, int src) {
        rex(true, src, dst);
        u8(0x09);
        modrm(3, src, dst);
    }
    void xor_r64_r64(int dst, int src) {
        rex(true, src, dst);
        u8(0x31);
        modrm(3, src, dst);
    }
    void xor_r32_r32(int dst, int src) {
        rex(false, src, dst);
        u8(0x31);
        modrm(3, src, dst);
    }
    void imul_r64_r64(int dst, int src) {
        rex(true, dst, src);
        u8(0x0F);
        u8(0xAF);
        modrm(3, dst, src);
    }
    void neg_r64(int reg) {
        rex(true, 3, reg);
        u8(0xF7);
        modrm(3, 3, reg);
    }
    void not_r64(int reg) {
        rex(true, 2, reg);
        u8(0xF7);
        modrm(3, 2, reg);
    }
    void cqo() {
        u8(0x48);
        u8(0x99);
    }
    void idiv_r64(int reg) {
        rex(true, 7, reg);
        u8(0xF7);
        modrm(3, 7, reg);
    }
    void div_r64(int reg) {
        rex(true, 6, reg);
        u8(0xF7);
        modrm(3, 6, reg);
    }
    void shl_r64_cl(int reg) {
        rex(true, 4, reg);
        u8(0xD3);
        modrm(3, 4, reg);
    }
    void shr_r64_cl(int reg) {
        rex(true, 5, reg);
        u8(0xD3);
        modrm(3, 5, reg);
    }
    void sar_r64_cl(int reg) {
        rex(true, 7, reg);
        u8(0xD3);
        modrm(3, 7, reg);
    }

    void inc_mem(int base, std::int32_t disp) {
        rex(true, 0, base);
        u8(0xFF);
        mem_modrm(0, base, disp);
    }
    void dec_mem(int base, std::int32_t disp) {
        rex(true, 1, base);
        u8(0xFF);
        mem_modrm(1, base, disp);
    }
    void add_mem_imm8(int base, std::int32_t disp, std::uint8_t imm) {
        rex(true, 0, base);
        u8(0x83);
        mem_modrm(0, base, disp);
        u8(imm);
    }
    void add_mem_imm32(int base, std::int32_t disp, std::int32_t imm) {
        rex(true, 0, base);
        u8(0x81);
        mem_modrm(0, base, disp);
        u32(static_cast<std::uint32_t>(imm));
    }
    void cmp_mem_imm32(int base, std::int32_t disp, std::int32_t imm) {
        if (imm >= -128 && imm <= 127) {
            rex(true, 7, base);
            u8(0x83);
            mem_modrm(7, base, disp);
            u8(static_cast<std::uint8_t>(static_cast<std::int8_t>(imm)));
            return;
        }
        rex(true, 7, base);
        u8(0x81);
        mem_modrm(7, base, disp);
        u32(static_cast<std::uint32_t>(imm));
    }
    void cmp_r64_imm32(int reg, std::int32_t imm) {
        if (imm >= -128 && imm <= 127) {
            rex(true, 7, reg);
            u8(0x83);
            modrm(3, 7, reg);
            u8(static_cast<std::uint8_t>(static_cast<std::int8_t>(imm)));
            return;
        }
        rex(true, 7, reg);
        u8(0x81);
        modrm(3, 7, reg);
        u32(static_cast<std::uint32_t>(imm));
    }
    void cmp_r64_r64(int a, int b) {
        // flags of (a - b)
        rex(true, b, a);
        u8(0x39);
        modrm(3, b, a);
    }
    void cmp_r64_mem(int reg, int base, std::int32_t disp) {
        // flags of (reg - [base + disp])
        rex(true, reg, base);
        u8(0x3B);
        mem_modrm(reg, base, disp);
    }
    void test_r64_r64(int a, int b) {
        rex(true, b, a);
        u8(0x85);
        modrm(3, b, a);
    }
    void test_r32_r32(int reg) {
        rex(false, reg, reg);
        u8(0x85);
        modrm(3, reg, reg);
    }
    void lea_rbp(int dst, std::int32_t disp) {
        rex(true, dst, RBP);
        u8(0x8D);
        mem_modrm(dst, RBP, disp);
    }
    void call_r64(int reg) {
        rex(false, 0, reg);
        u8(0xFF);
        modrm(3, 2, reg);
    }
    void setcc_r8(std::uint8_t cc, int rm) {
        u8(0x0F);
        u8(static_cast<std::uint8_t>(0x90 + (cc & 0x0F)));
        modrm(3, 0, rm);
    }
    void movsx_r64_r8(int dst, int src) {
        rex(true, dst, src);
        u8(0x0F);
        u8(0xBE);
        modrm(3, dst, src);
    }
    void movzx_r32_r8(int dst, int src) {
        rex(false, dst, src);
        u8(0x0F);
        u8(0xB6);
        modrm(3, dst, src);
    }
    void movsx_r64_r16(int dst, int src) {
        rex(true, dst, src);
        u8(0x0F);
        u8(0xBF);
        modrm(3, dst, src);
    }
    void movzx_r32_r16(int dst, int src) {
        rex(false, dst, src);
        u8(0x0F);
        u8(0xB7);
        modrm(3, dst, src);
    }
    void movsxd_r64_r32(int dst, int src) {
        rex(true, dst, src);
        u8(0x63);
        modrm(3, dst, src);
    }

    // ---- SSE2 scalar floating-point support ----
    // Values stay in the canonical double-bit-pattern slot form; XMM
    // registers are scratch only and are never live across a call.
    void movq_xmm_r64(int xmm, int gpr) {
        u8(0x66);
        rex(true, xmm, gpr);
        u8(0x0F);
        u8(0x6E);
        modrm(3, xmm, gpr);
    }
    void movq_r64_xmm(int gpr, int xmm) {
        u8(0x66);
        rex(true, xmm, gpr);
        u8(0x0F);
        u8(0x7E);
        modrm(3, xmm, gpr);
    }
    void movd_r32_xmm(int gpr, int xmm) {
        u8(0x66);
        rex(false, xmm, gpr);
        u8(0x0F);
        u8(0x7E);
        modrm(3, xmm, gpr);
    }
    void sse_rr(std::uint8_t prefix, std::uint8_t opcode, int dst, int src) {
        u8(prefix);
        rex(false, dst, src);
        u8(0x0F);
        u8(opcode);
        modrm(3, dst, src);
    }
    void addsd(int dst, int src) { sse_rr(0xF2, 0x58, dst, src); }
    void subsd(int dst, int src) { sse_rr(0xF2, 0x5C, dst, src); }
    void mulsd(int dst, int src) { sse_rr(0xF2, 0x59, dst, src); }
    void divsd(int dst, int src) { sse_rr(0xF2, 0x5E, dst, src); }
    void cvtsd2ss(int dst, int src) { sse_rr(0xF2, 0x5A, dst, src); }
    void cvtss2sd(int dst, int src) { sse_rr(0xF3, 0x5A, dst, src); }
    void ucomisd(int dst, int src) { sse_rr(0x66, 0x2E, dst, src); }
    void cvtsi2sd_r64(int xmm, int gpr) {
        u8(0xF2);
        rex(true, xmm, gpr);
        u8(0x0F);
        u8(0x2A);
        modrm(3, xmm, gpr);
    }
    void cvttsd2si_r64(int gpr, int xmm) {
        u8(0xF2);
        rex(true, gpr, xmm);
        u8(0x0F);
        u8(0x2C);
        modrm(3, gpr, xmm);
    }

    // Normalize the canonical scalar value in `reg` (RAX or RCX) to `type`.
    // Float/double values are already the VM's double bit pattern; no
    // integer normalization applies to them.
    void normalize_reg(int reg, const SType& type) {
        if (type.kind == SType::Kind::Bool) {
            test_r64_r64(reg, reg);
            setcc_r8(0x95, reg);  // setne
            movzx_r32_r8(reg, reg);
            return;
        }
        if (type.kind != SType::Kind::Int) return;
        switch (type.width) {
        case 8:
            if (type.is_unsigned) {
                movzx_r32_r8(reg, reg);
            } else {
                movsx_r64_r8(reg, reg);
            }
            break;
        case 16:
            if (type.is_unsigned) {
                movzx_r32_r16(reg, reg);
            } else {
                movsx_r64_r16(reg, reg);
            }
            break;
        case 32:
            if (type.is_unsigned) {
                mov_r32_r32(reg, reg);
            } else {
                movsxd_r64_r32(reg, reg);
            }
            break;
        default:
            break;
        }
    }

    // Load a canonical value of `type` from [base + disp] into RAX.
    void load_typed(int base, std::int32_t disp, const SType& type) {
        if (type.kind == SType::Kind::Bool) {
            rex(false, RAX, base);
            u8(0x0F);
            u8(0xB6);
            mem_modrm(RAX, base, disp);
            test_r32_r32(RAX);
            setcc_r8(0x95, RAX);
            movzx_r32_r8(RAX, RAX);
            return;
        }
        if (type.kind == SType::Kind::Float ||
            type.kind == SType::Kind::Double) {
            // JIT local/global cells hold the VM's 8-byte double bit pattern.
            rex(true, RAX, base);
            u8(0x8B);
            mem_modrm(RAX, base, disp);
            return;
        }
        if (type.kind != SType::Kind::Int) return;
        switch (type.width) {
        case 8:
            if (type.is_unsigned) {
                rex(false, RAX, base);
                u8(0x0F);
                u8(0xB6);
            } else {
                rex(true, RAX, base);
                u8(0x0F);
                u8(0xBE);
            }
            mem_modrm(RAX, base, disp);
            break;
        case 16:
            if (type.is_unsigned) {
                rex(false, RAX, base);
                u8(0x0F);
                u8(0xB7);
            } else {
                rex(true, RAX, base);
                u8(0x0F);
                u8(0xBF);
            }
            mem_modrm(RAX, base, disp);
            break;
        case 32:
            if (type.is_unsigned) {
                rex(false, RAX, base);
                u8(0x8B);
            } else {
                rex(true, RAX, base);
                u8(0x63);
            }
            mem_modrm(RAX, base, disp);
            break;
        default:
            rex(true, RAX, base);
            u8(0x8B);
            mem_modrm(RAX, base, disp);
            break;
        }
    }

    // Store the low bytes of the canonical value in RAX to [base + disp].
    void store_typed(int base, std::int32_t disp, const SType& type) {
        if (type.kind == SType::Kind::Bool ||
            (type.kind == SType::Kind::Int && type.width == 8)) {
            rex(false, RAX, base);
            u8(0x88);
            mem_modrm(RAX, base, disp);
            return;
        }
        if (type.kind == SType::Kind::Int && type.width == 16) {
            u8(0x66);
            rex(false, RAX, base);
            u8(0x89);
            mem_modrm(RAX, base, disp);
            return;
        }
        if (type.kind == SType::Kind::Int && type.width == 32) {
            rex(false, RAX, base);
            u8(0x89);
            mem_modrm(RAX, base, disp);
            return;
        }
        rex(true, RAX, base);
        u8(0x89);
        mem_modrm(RAX, base, disp);
    }

    // Load a packed TypeTable scalar from [base + disp] into RAX as the
    // canonical D37 value (normalized integer/bool, double bit pattern for
    // float/double, 8-byte handle for an address).  A packed float is a
    // 4-byte IEEE F32 value widened to the double slot form.
    void load_packed(int base, std::int32_t disp, const SType& type) {
        if (type.kind == SType::Kind::Bool) {
            rex(false, RAX, base);
            u8(0x0F);
            u8(0xB6);
            mem_modrm(RAX, base, disp);
            test_r32_r32(RAX);
            setcc_r8(0x95, RAX);  // setne
            movzx_r32_r8(RAX, RAX);
            return;
        }
        if (type.kind == SType::Kind::Float) {
            rex(false, RAX, base);
            u8(0x8B);
            mem_modrm(RAX, base, disp);
            movq_xmm_r64(XMM0, RAX);
            cvtss2sd(XMM0, XMM0);
            movq_r64_xmm(RAX, XMM0);
            return;
        }
        if (type.kind == SType::Kind::Int) {
            switch (type.width) {
            case 8:
                if (type.is_unsigned) {
                    rex(false, RAX, base);
                    u8(0x0F);
                    u8(0xB6);
                } else {
                    rex(true, RAX, base);
                    u8(0x0F);
                    u8(0xBE);
                }
                mem_modrm(RAX, base, disp);
                break;
            case 16:
                if (type.is_unsigned) {
                    rex(false, RAX, base);
                    u8(0x0F);
                    u8(0xB7);
                } else {
                    rex(true, RAX, base);
                    u8(0x0F);
                    u8(0xBF);
                }
                mem_modrm(RAX, base, disp);
                break;
            case 32:
                if (type.is_unsigned) {
                    rex(false, RAX, base);
                    u8(0x8B);
                } else {
                    rex(true, RAX, base);
                    u8(0x63);
                }
                mem_modrm(RAX, base, disp);
                break;
            default:
                rex(true, RAX, base);
                u8(0x8B);
                mem_modrm(RAX, base, disp);
                break;
            }
            return;
        }
        // Double and address handles are 8 bytes.
        rex(true, RAX, base);
        u8(0x8B);
        mem_modrm(RAX, base, disp);
    }

    // Store the canonical scalar value in RAX into packed TypeTable bytes at
    // [base + disp].  A float is narrowed to its 4-byte IEEE F32 bits.
    void store_packed(int base, std::int32_t disp, const SType& type) {
        if (type.kind == SType::Kind::Float) {
            movq_xmm_r64(XMM0, RAX);
            cvtsd2ss(XMM0, XMM0);
            movd_r32_xmm(RAX, XMM0);
            rex(false, RAX, base);
            u8(0x89);
            mem_modrm(RAX, base, disp);
            return;
        }
        if (type.kind == SType::Kind::Address ||
            type.kind == SType::Kind::Double) {
            rex(true, RAX, base);
            u8(0x89);
            mem_modrm(RAX, base, disp);
            return;
        }
        store_typed(base, disp, type);
    }
};

// ---------------------------------------------------------------------------
// Compilation
// ---------------------------------------------------------------------------

struct Resolved {
    enum class Kind { Void, Value, Unsupported, Bad };
    Kind kind = Kind::Bad;
    SType type;
    std::string reason;
};

struct EntrySymbol {
    std::string name;
    std::uint32_t flat_function = 0;
};

struct FunctionMeta {
    std::uint32_t module_index = 0;
    std::uint32_t function_index = 0;
    bool is_void = true;
    SType return_type;
    std::uint32_t parameter_count = 0;
    std::vector<SType> parameter_types;
    std::vector<SType> local_types;
    std::vector<std::uint8_t> local_addressed;
    std::uint32_t code_offset = 0;
};

struct FunctionRelocation {
    std::size_t offset = 0;
    std::uint32_t target = 0;
};

struct CompiledProgram {
    bool ok = false;
    std::string error_code;
    std::string error_message;
    std::vector<std::vector<std::uint8_t>> global_init;
    std::vector<SType> global_types;
    std::vector<std::uint32_t> init_sequence;
    // M1D-B2b: hidden module-teardown functions in reverse init_order (a
    // module tears down before its dependencies). Each function tears down its
    // own class-object globals in reverse construction order. Empty when no
    // module has a teardown function.
    std::vector<std::uint32_t> teardown_sequence;
    std::vector<EntrySymbol> global_entries;
    std::vector<EntrySymbol> local_entries;
    std::vector<FunctionMeta> functions;
    std::vector<TrapInfo> traps;
    int step_trap = -1;
    int depth_trap = -1;
    int stack_trap = -1;
    int address_trap = -1;
    int oom_trap = -1;
    int bad_delete_trap = -1;
    int array_oom_trap = -1;
    std::vector<std::uint8_t> code;
    std::vector<FunctionRelocation> relocations;
    std::vector<std::uint64_t> function_addresses;
    void* executable = nullptr;
    std::size_t executable_size = 0;
};

// ---------------------------------------------------------------------------
// Runtime cell store, frame records, and address helpers
// ---------------------------------------------------------------------------
//
// An address handle is tag:8 | cell-id:32 | byte-offset:24, exactly like the
// D37 VM's cell address.  Every addressed local and every global owns a JitCell
// in the run-scoped CellStore; cells are never freed during a run, so an
// address that escapes its creating frame remains valid (M0's shared cell
// lifetime).  Unaddressed locals live in a per-call FrameRecord byte buffer and
// have no addressable handle.

constexpr std::uint64_t kJitAddressTagShift = 56;
constexpr std::uint64_t kJitAddressCellIdShift = 24;
constexpr std::uint64_t kJitAddressOffsetMask = (std::uint64_t{1} << 24) - 1;
constexpr std::uint64_t kJitAddressCellIdMask = (std::uint64_t{1} << 32) - 1;
constexpr std::uint8_t kJitAddressCellTag = 0xC1;

constexpr std::uint64_t kCellStoreCellLimit = 0xFFFFFFFFull;
constexpr std::uint64_t kFrameStoreInlineLimit = 1ull << 30;

std::uint64_t encode_cell_address(std::uint32_t cell_id,
                                  std::uint32_t offset) {
    return (static_cast<std::uint64_t>(kJitAddressCellTag)
            << kJitAddressTagShift) |
           ((static_cast<std::uint64_t>(cell_id) & kJitAddressCellIdMask)
            << kJitAddressCellIdShift) |
           (static_cast<std::uint64_t>(offset) & kJitAddressOffsetMask);
}

struct JitCell {
    std::uint32_t id = 0;
    std::vector<std::uint8_t> bytes;
    // M1D-B2a heap lifetime: NEW_OBJECT cells are heap-owned; DELETE releases
    // them and leaves a tombstone so stale/double deletes fail with the
    // cross-engine E_RUNTIME_BAD_DELETE instead of double-freeing.
    bool heap = false;
    bool released = false;
    // M1D-B2b new-class-array metadata: NEW_OBJECT=1, NEW_ARRAY=runtime count.
    // ARRAY_LENGTH returns it after proving this is the live allocation start.
    std::uint64_t heap_length = 0;
};

// The first field is the local cell data-pointer array read by generated code.
struct FrameRecord {
    std::uint8_t** data = nullptr;  // offset 0
    std::uint32_t* ids = nullptr;   // offset 8
    std::uint64_t count = 0;        // offset 16
    std::uint8_t* inline_storage = nullptr;
    std::uint64_t inline_size = 0;
};
static_assert(offsetof(FrameRecord, data) == 0, "FrameRecord layout");
static_assert(offsetof(FrameRecord, ids) == 8, "FrameRecord layout");

struct CellStore {
    std::vector<std::unique_ptr<JitCell>> cells;
    std::vector<FrameRecord*> frames;
    std::vector<FrameRecord*> free_frames;

    CellStore() { reset(); }
    ~CellStore() { release_all(); }
    CellStore(const CellStore&) = delete;
    CellStore& operator=(const CellStore&) = delete;

    void release_all() {
        for (FrameRecord* frame : frames) {
            if (frame != nullptr) {
                delete[] frame->data;
                delete[] frame->ids;
                delete[] frame->inline_storage;
                delete frame;
            }
        }
        frames.clear();
        free_frames.clear();
        cells.clear();
    }
    void reset() {
        release_all();
        cells.push_back(nullptr);  // cell id 0 is the null address
    }
    JitCell* add_cell(std::size_t bytes) {
        if (cells.size() > kCellStoreCellLimit) return nullptr;
        auto cell = std::make_unique<JitCell>();
        cell->id = static_cast<std::uint32_t>(cells.size());
        cell->bytes.assign(bytes == 0 ? 1 : bytes, 0);
        JitCell* raw = cell.get();
        cells.push_back(std::move(cell));
        return raw;
    }
    JitCell* cell_by_id(std::uint32_t id) {
        if (id == 0 || id >= cells.size()) return nullptr;
        return cells[id].get();
    }
    FrameRecord* alloc_frame() {
        FrameRecord* frame = nullptr;
        if (!free_frames.empty()) {
            frame = free_frames.back();
            free_frames.pop_back();
        } else {
            frame = new FrameRecord();
            frames.push_back(frame);
        }
        return frame;
    }
    void release_frame(FrameRecord* frame) {
        if (frame == nullptr) return;
        delete[] frame->data;
        delete[] frame->ids;
        delete[] frame->inline_storage;
        frame->data = nullptr;
        frame->ids = nullptr;
        frame->count = 0;
        frame->inline_storage = nullptr;
        frame->inline_size = 0;
        free_frames.push_back(frame);
    }
};

std::uint64_t local_byte_size(const SType& type) {
    const std::uint64_t size = type.byte_size();
    return size == 0 ? 8 : size;
}

void set_stop_trap(JitRuntime* rt, int trap) {
    if (rt == nullptr || rt->stop != 0) return;
    rt->stop = 1;
    rt->error_index = trap;
}

void address_fail(JitRuntime* rt) {
    if (rt == nullptr || rt->stop != 0) return;
    rt->stop = 1;
    rt->error_index = rt->context != nullptr ? rt->context->address_trap : -1;
}

struct ResolvedAddress {
    JitCell* cell = nullptr;
    std::uint32_t cell_id = 0;
    std::uint32_t offset = 0;
};

bool resolve_address(JitRuntime* rt, std::uint64_t handle, ResolvedAddress& out) {
    if (handle == 0) return false;
    const std::uint8_t tag =
        static_cast<std::uint8_t>(handle >> kJitAddressTagShift);
    if (tag != kJitAddressCellTag) return false;
    const std::uint32_t cell_id = static_cast<std::uint32_t>(
        (handle >> kJitAddressCellIdShift) & kJitAddressCellIdMask);
    if (cell_id == 0) return false;
    CellStore* store = rt != nullptr ? static_cast<CellStore*>(rt->cells)
                                     : nullptr;
    if (store == nullptr) return false;
    JitCell* cell = store->cell_by_id(cell_id);
    if (cell == nullptr || cell->released) return false;
    out.cell = cell;
    out.cell_id = cell_id;
    out.offset = static_cast<std::uint32_t>(handle & kJitAddressOffsetMask);
    return true;
}

extern "C" std::uint8_t* rc_d37jit_deref(JitRuntime* rt, std::uint64_t handle,
                                          std::uint64_t width) {
    if (rt == nullptr || rt->stop != 0) return nullptr;
    ResolvedAddress address;
    if (!resolve_address(rt, handle, address)) {
        address_fail(rt);
        return nullptr;
    }
    const std::uint64_t root_size = address.cell->bytes.size();
    if (address.offset > root_size || width > root_size - address.offset) {
        address_fail(rt);
        return nullptr;
    }
    return address.cell->bytes.data() + address.offset;
}

extern "C" std::uint64_t rc_d37jit_field_address(
    JitRuntime* rt, std::uint64_t base, std::uint64_t owner_size,
    std::uint64_t offset_and_size) {
    if (rt == nullptr || rt->stop != 0) return 0;
    ResolvedAddress address;
    if (!resolve_address(rt, base, address)) {
        address_fail(rt);
        return 0;
    }
    const std::uint64_t field_offset = offset_and_size & 0xFFFFFFFFull;
    const std::uint64_t field_size = offset_and_size >> 32;
    const std::uint64_t root_size = address.cell->bytes.size();
    if (address.offset > root_size ||
        owner_size > root_size - address.offset) {
        address_fail(rt);
        return 0;
    }
    const std::uint64_t new_offset =
        static_cast<std::uint64_t>(address.offset) + field_offset;
    if (field_offset > owner_size ||
        field_size > owner_size - field_offset ||
        new_offset > kJitAddressOffsetMask) {
        address_fail(rt);
        return 0;
    }
    return encode_cell_address(address.cell_id,
                               static_cast<std::uint32_t>(new_offset));
}

std::uint64_t elem_address_impl(JitRuntime* rt, std::uint64_t base,
                                std::uint64_t index_bits,
                                std::uint64_t stride_and_size,
                                bool index_unsigned) {
    if (rt == nullptr || rt->stop != 0) return 0;
    ResolvedAddress address;
    if (!resolve_address(rt, base, address)) {
        address_fail(rt);
        return 0;
    }
    std::uint64_t index = index_bits;
    if (!index_unsigned) {
        const std::int64_t signed_index = static_cast<std::int64_t>(index_bits);
        if (signed_index < 0) {
            address_fail(rt);
            return 0;
        }
        index = static_cast<std::uint64_t>(signed_index);
    }
    const std::uint64_t stride = stride_and_size & 0xFFFFFFFFull;
    const std::uint64_t element_size = stride_and_size >> 32;
    if (stride == 0 ||
        index > std::numeric_limits<std::uint64_t>::max() / stride) {
        address_fail(rt);
        return 0;
    }
    const std::uint64_t delta = index * stride;
    const std::uint64_t root_size = address.cell->bytes.size();
    if (address.offset > root_size || delta > root_size - address.offset) {
        address_fail(rt);
        return 0;
    }
    const std::uint64_t new_offset =
        static_cast<std::uint64_t>(address.offset) + delta;
    if (element_size > root_size - new_offset ||
        new_offset > kJitAddressOffsetMask) {
        address_fail(rt);
        return 0;
    }
    return encode_cell_address(address.cell_id,
                               static_cast<std::uint32_t>(new_offset));
}

extern "C" std::uint64_t rc_d37jit_elem_address_signed(
    JitRuntime* rt, std::uint64_t base, std::uint64_t index,
    std::uint64_t stride_and_size) {
    return elem_address_impl(rt, base, index, stride_and_size, false);
}

extern "C" std::uint64_t rc_d37jit_elem_address_unsigned(
    JitRuntime* rt, std::uint64_t base, std::uint64_t index,
    std::uint64_t stride_and_size) {
    return elem_address_impl(rt, base, index, stride_and_size, true);
}

extern "C" std::uint64_t rc_d37jit_local_address(JitRuntime* rt,
                                                 void* frame_pointer,
                                                 std::uint64_t slot) {
    if (rt == nullptr || rt->stop != 0) return 0;
    FrameRecord* frame = static_cast<FrameRecord*>(frame_pointer);
    if (frame == nullptr || slot >= frame->count || frame->ids == nullptr) {
        address_fail(rt);
        return 0;
    }
    const std::uint32_t id = frame->ids[slot];
    if (id == 0) {
        address_fail(rt);
        return 0;
    }
    return encode_cell_address(id, 0);
}

extern "C" std::uint64_t rc_d37jit_global_address(JitRuntime* rt,
                                                  std::uint64_t global) {
    if (rt == nullptr || rt->stop != 0) return 0;
    if (rt->global_ids == nullptr || global >= rt->global_count) {
        address_fail(rt);
        return 0;
    }
    const std::uint32_t id = rt->global_ids[global];
    if (id == 0) {
        address_fail(rt);
        return 0;
    }
    return encode_cell_address(id, 0);
}

// M1D-B2a heap allocation. Allocates one zeroed VM-style cell of `size` bytes
// and returns its address handle; 0 means the allocation failed and the OOM
// trap was recorded. Heap cells live in the same run-scoped CellStore as
// promoted locals/globals, so NEW_OBJECT addresses are ordinary handles. Every
// NEW_OBJECT allocation has element length 1 for ARRAY_LENGTH.
extern "C" std::uint64_t rc_d37jit_new_object(JitRuntime* rt,
                                              std::uint64_t size) {
    if (rt == nullptr || rt->stop != 0) return 0;
    CellStore* store = static_cast<CellStore*>(rt->cells);
    if (store == nullptr) {
        set_stop_trap(rt, rt->context != nullptr ? rt->context->oom_trap : -1);
        return 0;
    }
    if (size == 0) size = 1;
    if (size > kJitAddressOffsetMask) {
        set_stop_trap(rt, rt->context != nullptr ? rt->context->oom_trap : -1);
        return 0;
    }
    JitCell* cell = store->add_cell(static_cast<std::size_t>(size));
    if (cell == nullptr) {
        set_stop_trap(rt, rt->context != nullptr ? rt->context->oom_trap : -1);
        return 0;
    }
    cell->heap = true;
    cell->released = false;
    cell->heap_length = 1;
    return encode_cell_address(cell->id, 0);
}

// M1D-B2b: NEW_ARRAY allocation. Count is the runtime element count (an
// unsigned-normalized 64-bit value; a signed negative count arrives as a huge
// value and fails the multiplication check), element_size is the D37 element
// type's byte width. The allocation is one ordinary heap cell of exactly
// count*element_size bytes, so ELEM_ADDR/LOAD_IND bounds checks use the cell's
// root size and DELETE uses the same registry as NEW_OBJECT. The element count
// (including 0) is stored as the cell's ARRAY_LENGTH value; class element types
// use their physical D17 record size like any other element type.
extern "C" std::uint64_t rc_d37jit_new_array(JitRuntime* rt,
                                             std::uint64_t count,
                                             std::uint64_t element_size) {
    if (rt == nullptr || rt->stop != 0) return 0;
    if (element_size != 0 &&
        count > std::numeric_limits<std::uint64_t>::max() / element_size) {
        set_stop_trap(rt,
                      rt->context != nullptr ? rt->context->array_oom_trap : -1);
        return 0;
    }
    std::uint64_t total = count * element_size;
    if (total == 0) total = 1;
    if (total > kJitAddressOffsetMask) {
        set_stop_trap(rt,
                      rt->context != nullptr ? rt->context->array_oom_trap : -1);
        return 0;
    }
    CellStore* store = static_cast<CellStore*>(rt->cells);
    if (store == nullptr) {
        set_stop_trap(rt,
                      rt->context != nullptr ? rt->context->array_oom_trap : -1);
        return 0;
    }
    JitCell* cell = store->add_cell(static_cast<std::size_t>(total));
    if (cell == nullptr) {
        set_stop_trap(rt,
                      rt->context != nullptr ? rt->context->array_oom_trap : -1);
        return 0;
    }
    cell->heap = true;
    cell->released = false;
    cell->heap_length = count;
    return encode_cell_address(cell->id, 0);
}

// M1D-B2b new-class-array ARRAY_LENGTH. Returns the allocation's element count
// encoded as length+1 (0 means "not a live allocation start", with the
// E_RUNTIME_BAD_DELETE trap recorded) so a valid 0-length array is still a
// success. The pointer must name the live heap cell at offset 0; a null,
// local/global, stale, interior or foreign handle fails.
extern "C" std::uint64_t rc_d37jit_array_length(JitRuntime* rt,
                                                std::uint64_t handle) {
    if (rt == nullptr || rt->stop != 0) return 0;
    if (handle == 0) {
        set_stop_trap(rt,
                      rt->context != nullptr ? rt->context->bad_delete_trap : -1);
        return 0;
    }
    ResolvedAddress address;
    if (!resolve_address(rt, handle, address)) {
        set_stop_trap(rt,
                      rt->context != nullptr ? rt->context->bad_delete_trap : -1);
        return 0;
    }
    JitCell* cell = address.cell;
    if (!cell->heap || cell->released || address.offset != 0) {
        set_stop_trap(rt,
                      rt->context != nullptr ? rt->context->bad_delete_trap : -1);
        return 0;
    }
    return cell->heap_length + 1;
}

// M1D-B2a DELETE. A null pointer is a no-op (returns 1). A live heap cell at
// offset 0 is released (returns 1); a local/global address, stale (double)
// delete, interior pointer or unknown handle is rejected with the
// cross-engine E_RUNTIME_BAD_DELETE trap (returns 0).
extern "C" std::uint64_t rc_d37jit_delete(JitRuntime* rt,
                                          std::uint64_t handle) {
    if (rt == nullptr || rt->stop != 0) return 0;
    if (handle == 0) return 1;
    ResolvedAddress address;
    if (!resolve_address(rt, handle, address)) {
        set_stop_trap(rt,
                      rt->context != nullptr ? rt->context->bad_delete_trap : -1);
        return 0;
    }
    JitCell* cell = address.cell;
    if (!cell->heap || cell->released || address.offset != 0) {
        set_stop_trap(rt,
                      rt->context != nullptr ? rt->context->bad_delete_trap : -1);
        return 0;
    }
    cell->released = true;
    cell->heap = false;
    cell->bytes.clear();
    cell->bytes.shrink_to_fit();
    return 1;
}

extern "C" void* rc_d37jit_enter(JitRuntime* rt, std::uint64_t function,
                                 const std::uint64_t* argv,
                                 std::uint64_t argc) {
    if (rt == nullptr) return nullptr;
    if (rt->stop != 0) return nullptr;
    try {
        CellStore* store = static_cast<CellStore*>(rt->cells);
        const FunctionMeta* functions = static_cast<const FunctionMeta*>(rt->functions);
        if (store == nullptr || functions == nullptr ||
            function >= rt->function_count) {
            set_stop_trap(rt, rt->context != nullptr ? rt->context->stack_trap : -1);
            return nullptr;
        }
        const FunctionMeta& meta = functions[function];
        const std::size_t local_count = meta.local_types.size();
        FrameRecord* frame = store->alloc_frame();
        frame->count = local_count;
        frame->data = local_count == 0 ? nullptr : new std::uint8_t*[local_count];
        frame->ids = local_count == 0 ? nullptr : new std::uint32_t[local_count];
        for (std::size_t i = 0; i < local_count; ++i) {
            frame->data[i] = nullptr;
            frame->ids[i] = 0;
        }
        std::uint64_t inline_total = 0;
        for (std::size_t i = 0; i < local_count; ++i) {
            if (i < meta.local_addressed.size() && meta.local_addressed[i]) continue;
            const std::uint64_t size = local_byte_size(meta.local_types[i]);
            if (size > kFrameStoreInlineLimit - inline_total) {
                store->release_frame(frame);
                set_stop_trap(rt, rt->context != nullptr ? rt->context->stack_trap : -1);
                return nullptr;
            }
            inline_total += (size + 7) & ~std::uint64_t{7};
        }
        frame->inline_size = inline_total;
        frame->inline_storage =
            inline_total == 0 ? nullptr : new std::uint8_t[inline_total];
        if (frame->inline_storage != nullptr) {
            std::memset(frame->inline_storage, 0, static_cast<std::size_t>(inline_total));
        }
        std::uint64_t cursor = 0;
        for (std::size_t i = 0; i < local_count; ++i) {
            const std::uint64_t size = local_byte_size(meta.local_types[i]);
            const bool addressed =
                i < meta.local_addressed.size() && meta.local_addressed[i] != 0;
            if (addressed) {
                JitCell* cell = store->add_cell(static_cast<std::size_t>(size));
                if (cell == nullptr) {
                    store->release_frame(frame);
                    set_stop_trap(rt, rt->context != nullptr ? rt->context->stack_trap : -1);
                    return nullptr;
                }
                frame->data[i] = cell->bytes.data();
                frame->ids[i] = cell->id;
            } else {
                frame->data[i] = frame->inline_storage + cursor;
                frame->ids[i] = 0;
                cursor += (size + 7) & ~std::uint64_t{7};
            }
        }
        // Copy parameters from the caller's canonical slot array into the
        // callee's packed local cells.  The slot offset of parameter i is the
        // sum of the slot counts of the preceding declared parameter types.
        const std::size_t parameters = std::min<std::size_t>(
            meta.parameter_count, meta.parameter_types.size());
        if (argc < parameters || (parameters != 0 && argv == nullptr)) {
            store->release_frame(frame);
            set_stop_trap(rt, rt->context != nullptr ? rt->context->stack_trap : -1);
            return nullptr;
        }
        std::uint64_t slot_offset = 0;
        for (std::size_t i = 0; i < parameters; ++i) {
            const SType& type = meta.parameter_types[i];
            if (type.kind == SType::Kind::Unknown) {
                ++slot_offset;
                continue;
            }
            const std::uint8_t* source = reinterpret_cast<const std::uint8_t*>(
                argv + slot_offset);
            std::uint8_t* destination = frame->data[i];
            if (type.is_aggregate()) {
                std::memcpy(destination, source,
                            static_cast<std::size_t>(type.aggregate_size));
            } else if (type.is_handle()) {
                std::memcpy(destination, source, 8);
            } else {
                const std::uint64_t canonical = argv[slot_offset];
                write_scalar_bytes(destination, type, canonical);
            }
            slot_offset += type.slot_count();
        }
        return frame;
    } catch (const std::exception&) {
        set_stop_trap(rt, rt->context != nullptr ? rt->context->stack_trap : -1);
        return nullptr;
    } catch (...) {
        set_stop_trap(rt, rt->context != nullptr ? rt->context->stack_trap : -1);
        return nullptr;
    }
}

extern "C" void rc_d37jit_leave(JitRuntime* rt, void* frame_pointer) {
    if (rt == nullptr) return;
    CellStore* store = static_cast<CellStore*>(rt->cells);
    if (store == nullptr) return;
    store->release_frame(static_cast<FrameRecord*>(frame_pointer));
}

class CompileUnit {
public:
    explicit CompileUnit(const backend::LoadedProgram& program)
        : program_(&program) {}

    CompiledProgram compile() {
        out_ = CompiledProgram{};
        try {
            setup_modules();
            out_.step_trap = add_trap(D37JIT::kErrStepLimit,
                                      "execution step limit exceeded");
            out_.depth_trap = add_trap(D37JIT::kErrRecursion,
                                       "call depth limit exceeded");
            out_.stack_trap = add_trap(D37JIT::kErrStackOverflow,
                                       "native stack budget exceeded");
            out_.address_trap = add_trap(
                D37JIT::kErrBadAddress,
                "invalid, null, stale or out-of-bounds address");
            out_.oom_trap = add_trap(
                D37JIT::kErrStackOverflow,
                "heap object allocation failed or exceeded a runtime limit");
            out_.bad_delete_trap = add_trap(
                kErrBadDelete,
                "delete operand is not a live heap object pointer");
            out_.array_oom_trap = add_trap(
                "E_RUNTIME_OUT_OF_MEMORY",
                "NEW_ARRAY allocation failed or exceeded a runtime limit");
            build_globals();
            build_functions();
            build_links();
            scan_locals();
            analyze_functions();
            build_function_meta();
            generate_functions();
            out_.ok = true;
        } catch (const CompileError& error) {
            CompiledProgram failure;
            failure.ok = false;
            failure.error_code = error.code;
            failure.error_message = error.message;
            out_ = std::move(failure);
        } catch (const std::exception& error) {
            CompiledProgram failure;
            failure.ok = false;
            failure.error_code = D37JIT::kErrInternal;
            failure.error_message = std::string("JIT compilation failed: ") +
                                    error.what();
            out_ = std::move(failure);
        } catch (...) {
            CompiledProgram failure;
            failure.ok = false;
            failure.error_code = D37JIT::kErrInternal;
            failure.error_message = "JIT compilation failed with an unknown error";
            out_ = std::move(failure);
        }
        return std::move(out_);
    }

private:
    struct TypeMeta {
        Resolved resolved;
        bool is_struct = false;
        std::uint64_t size = 0;
        std::uint64_t align = 1;
        std::vector<std::uint64_t> field_offsets;
        std::vector<std::uint64_t> field_type_ids;
    };

    struct ModuleData {
        const backend::LoadedModule* module = nullptr;
        std::uint32_t function_base = 0;
        std::uint32_t global_base = 0;
        std::vector<std::uint32_t> signature_ids;
        std::unordered_map<std::uint64_t, std::unique_ptr<TypeMeta>> type_cache;
        std::unordered_set<std::uint64_t> resolving;
    };

    struct FuncData {
        std::uint32_t module = 0;
        std::uint32_t index = 0;
        std::uint32_t flat = 0;
        const backend::LoadedFunction* def = nullptr;
        std::uint32_t return_type_id = 0;
        bool is_void = true;
        bool return_is_rvalue_reference = false;
        std::uint32_t rvalue_target_type_id = 0;
        SType return_type;
        std::uint32_t param_count = 0;
        std::vector<SType> param_types;
        std::uint32_t max_locals = 0;
        std::vector<SType> local_types;
        std::vector<std::uint8_t> local_addressed;
        std::vector<std::uint8_t> reachable;
        std::vector<std::vector<SType>> stack_before;
        std::uint32_t max_stack = 0;
        std::uint32_t code_offset = 0;
        std::uint32_t code_size = 0;
    };

    const backend::LoadedProgram* program_ = nullptr;
    CompiledProgram out_;
    std::vector<ModuleData> modules_;
    std::vector<FuncData> functions_;
    std::vector<std::uint32_t> module_function_base_;
    std::vector<std::uint32_t> module_global_base_;

    int add_trap(const char* code, std::string message) {
        out_.traps.push_back(TrapInfo{code, std::move(message)});
        return static_cast<int>(out_.traps.size()) - 1;
    }

    std::string function_context(const FuncData& f) const {
        return "function " + std::to_string(f.index) + " of module " +
               std::to_string(f.module);
    }

    std::uint64_t checked_type_id(std::uint64_t type_id,
                                  const std::string& what) const {
        if (type_id == 0 || type_id > 0xFFFFFFFFull) {
            raise(D37JIT::kErrBadType,
                  what + ": type id " + std::to_string(type_id) +
                      " is not usable");
        }
        return type_id;
    }

    Resolved resolve_type(std::uint32_t module_index, std::uint64_t type_id) {
        Resolved result;
        if (type_id == 0 || type_id > 0xFFFFFFFFull) {
            result.kind = Resolved::Kind::Bad;
            result.reason = "type id " + std::to_string(type_id) +
                            " is outside the type table";
            return result;
        }
        if (module_index >= modules_.size()) {
            result.kind = Resolved::Kind::Bad;
            result.reason = "module index is outside the loaded program";
            return result;
        }
        ModuleData& m = modules_[module_index];
        auto cached = m.type_cache.find(type_id);
        if (cached != m.type_cache.end()) return cached->second->resolved;
        if (!m.resolving.insert(type_id).second) {
            result.kind = Resolved::Kind::Bad;
            result.reason = "type id " + std::to_string(type_id) +
                            " is part of a recursive by-value type";
            return result;
        }
        const rcif::TypeRecord* record = m.module->types.find(type_id);
        if (record == nullptr) {
            result.kind = Resolved::Kind::Bad;
            result.reason = "type id " + std::to_string(type_id) +
                            " is not in the module's TYPES table";
            auto meta = std::make_unique<TypeMeta>();
            meta->resolved = result;
            m.resolving.erase(type_id);
            m.type_cache.emplace(type_id, std::move(meta));
            return result;
        }
        TypeMeta meta;
        auto bad = [&](std::string reason) {
            result = Resolved{};
            result.kind = Resolved::Kind::Bad;
            result.reason = std::move(reason);
        };
        auto unsupported = [&](std::string reason) {
            result = Resolved{};
            result.kind = Resolved::Kind::Unsupported;
            result.reason = std::move(reason);
        };
        switch (record->kind) {
        case rcif::TypeKind::Void:
            result.kind = Resolved::Kind::Void;
            break;
        case rcif::TypeKind::Bool:
            result.kind = Resolved::Kind::Value;
            result.type = SType::make_bool();
            break;
        case rcif::TypeKind::Char:
        case rcif::TypeKind::Short:
        case rcif::TypeKind::Int:
        case rcif::TypeKind::Long: {
            std::uint8_t width = 32;
            if (record->kind == rcif::TypeKind::Char) width = 8;
            if (record->kind == rcif::TypeKind::Short) width = 16;
            if (record->kind == rcif::TypeKind::Long) width = 64;
            result.kind = Resolved::Kind::Value;
            result.type = SType::make_int(
                width, (record->flags & rcif::kTypeFlagUnsigned) != 0);
            break;
        }
        case rcif::TypeKind::Float:
            result.kind = Resolved::Kind::Value;
            result.type = SType::make_float();
            break;
        case rcif::TypeKind::Double:
            result.kind = Resolved::Kind::Value;
            result.type = SType::make_double();
            break;
        case rcif::TypeKind::Enum: {
            if (record->base_type_id == 0) {
                result.kind = Resolved::Kind::Value;
                result.type = SType::make_int(32, false);
                break;
            }
            Resolved base = resolve_type(module_index, record->base_type_id);
            if (base.kind == Resolved::Kind::Value && base.type.is_int()) {
                result = base;
            } else if (base.kind == Resolved::Kind::Unsupported ||
                       base.kind == Resolved::Kind::Bad) {
                result = base;
                result.reason = "enum base: " + result.reason;
            } else {
                bad("enum type id " + std::to_string(type_id) +
                    " does not have an integer base type");
            }
            break;
        }
        case rcif::TypeKind::Nominal: {
            if (record->base_type_id == 0) {
                bad("nominal type id " + std::to_string(type_id) +
                    " has no base type");
                break;
            }
            Resolved base = resolve_type(module_index, record->base_type_id);
            if (base.kind == Resolved::Kind::Value) {
                result = base;
                // A nominal over a struct/class keeps the underlying field
                // layout, exactly like the VM's TypeMeta copy.
                auto underlying = m.type_cache.find(record->base_type_id);
                if (underlying != m.type_cache.end() &&
                    underlying->second != nullptr) {
                    const TypeMeta& source = *underlying->second;
                    meta.is_struct = source.is_struct;
                    meta.size = source.size;
                    meta.align = source.align;
                    meta.field_offsets = source.field_offsets;
                    meta.field_type_ids = source.field_type_ids;
                }
            } else if (base.kind == Resolved::Kind::Unsupported ||
                       base.kind == Resolved::Kind::Bad) {
                result = base;
                result.reason = "nominal base: " + result.reason;
            } else {
                bad("nominal type id " + std::to_string(type_id) +
                    " does not have a value base type");
            }
            break;
        }
        case rcif::TypeKind::Pointer: {
            if (record->base_type_id == 0 ||
                m.module->types.find(record->base_type_id) == nullptr) {
                bad("pointer type id " + std::to_string(type_id) +
                    " has no pointee type record");
                break;
            }
            result.kind = Resolved::Kind::Value;
            result.type = SType::make_address();
            result.type.has_pointer_record = true;
            result.type.pointer_module = module_index;
            result.type.pointer_type_id = type_id;
            const rcif::TypeRecord* pointee =
                m.module->types.find(record->base_type_id);
            if (pointee != nullptr &&
                (pointee->kind == rcif::TypeKind::Function ||
                 pointee->kind == rcif::TypeKind::Method)) {
                // Pointer-to-function values carry the function signature for
                // CALL_INDIRECT exactly like Function values (the VM maps both
                // to an 8-byte handle).
                result.type.has_function_signature = true;
                result.type.function_module = module_index;
                result.type.function_type_id = record->base_type_id;
            } else if (pointee != nullptr &&
                       pointee->kind == rcif::TypeKind::Nominal) {
                // A pointer to a nominal over a function type is still a
                // function pointer value.  Keep the VM's permissive mapping of
                // any pointer record to Address if the nominal is unusable.
                Resolved base =
                    resolve_type(module_index, record->base_type_id);
                if (base.kind == Resolved::Kind::Value &&
                    base.type.kind == SType::Kind::Function &&
                    base.type.has_function_signature) {
                    result.type.has_function_signature = true;
                    result.type.function_module = base.type.function_module;
                    result.type.function_type_id = base.type.function_type_id;
                }
            }
            break;
        }
        case rcif::TypeKind::Reference:
        case rcif::TypeKind::RvalueReference: {
            if (record->base_type_id == 0 ||
                m.module->types.find(record->base_type_id) == nullptr) {
                bad("reference type id " + std::to_string(type_id) +
                    " has no target type record");
                break;
            }
            // M4: a reference whose target is a never-completed named type
            // (the canonical D17 opaque Nominal with base_type_id 0) is still
            // an 8-byte address. Do not resolve the target: it has no value
            // representation. This lets reference parameters/returns use
            // incomplete targets without inventing a layout.
            const rcif::TypeRecord* reference_target =
                m.module->types.find(record->base_type_id);
            if (reference_target != nullptr &&
                reference_target->kind == rcif::TypeKind::Nominal &&
                reference_target->base_type_id == 0) {
                result.kind = Resolved::Kind::Value;
                result.type = SType::make_address();
                break;
            }
            Resolved base = resolve_type(module_index, record->base_type_id);
            if (base.kind == Resolved::Kind::Value) {
                result.kind = Resolved::Kind::Value;
                result.type = SType::make_address();
                if (base.type.kind == SType::Kind::Function &&
                    base.type.has_function_signature) {
                    result.type.has_function_signature = true;
                    result.type.function_module = base.type.function_module;
                    result.type.function_type_id = base.type.function_type_id;
                }
            } else if (base.kind == Resolved::Kind::Unsupported ||
                       base.kind == Resolved::Kind::Bad) {
                result = base;
                result.reason = "reference target: " + result.reason;
            } else {
                bad("reference type id " + std::to_string(type_id) +
                    " has a void or unusable target type");
            }
            break;
        }
        case rcif::TypeKind::Array: {
            if (record->base_type_id == 0) {
                bad("array type id " + std::to_string(type_id) +
                    " has no element type");
                break;
            }
            Resolved element = resolve_type(module_index, record->base_type_id);
            if (element.kind != Resolved::Kind::Value) {
                if (element.kind == Resolved::Kind::Unsupported ||
                    element.kind == Resolved::Kind::Bad) {
                    result = element;
                    result.reason = "array element: " + result.reason;
                } else {
                    bad("array type id " + std::to_string(type_id) +
                        " has a void element type");
                }
                break;
            }
            if (record->array_bounds.empty()) {
                bad("array type id " + std::to_string(type_id) +
                    " has no array bounds");
                break;
            }
            std::uint64_t count = 1;
            bool overflow = false;
            for (std::uint64_t bound : record->array_bounds) {
                if (bound == 0) {
                    count = 0;
                    break;
                }
                if (count >
                    std::numeric_limits<std::uint64_t>::max() / bound) {
                    overflow = true;
                    break;
                }
                count *= bound;
            }
            if (overflow) {
                bad("array type id " + std::to_string(type_id) +
                    " element count overflows");
                break;
            }
            if (count == 0) {
                bad("array type id " + std::to_string(type_id) +
                    " is a zero-sized array value");
                break;
            }
            if (element.type.aggregate_size != 0 &&
                element.type.aggregate_size >
                    std::numeric_limits<std::uint64_t>::max() / count) {
                bad("array type id " + std::to_string(type_id) +
                    " byte size overflows");
                break;
            }
            const std::uint64_t element_size =
                element.type.kind == SType::Kind::Aggregate
                    ? element.type.aggregate_size
                    : element.type.byte_size();
            if (element_size == 0 ||
                element_size >
                    std::numeric_limits<std::uint64_t>::max() / count) {
                bad("array type id " + std::to_string(type_id) +
                    " byte size overflows");
                break;
            }
            result.kind = Resolved::Kind::Value;
            result.type = SType::make_aggregate(element_size * count,
                                                element.type.align);
            meta.size = result.type.aggregate_size;
            meta.align = result.type.align;
            break;
        }
        case rcif::TypeKind::Struct:
        case rcif::TypeKind::Class: {
            if (record->base_type_id != 0) {
                unsupported("struct/class inheritance is stage 2C");
                break;
            }
            std::uint64_t offset = 0;
            std::uint64_t max_align = 1;
            std::size_t fields = 0;
            bool field_failed = false;
            for (const rcif::TypeItem& item : record->items) {
                if (item.role != rcif::TypeItemRole::Field) continue;
                if (item.type_id == 0) {
                    bad("struct type id " + std::to_string(type_id) +
                        " has a field with no type");
                    field_failed = true;
                    break;
                }
                Resolved field =
                    resolve_type(module_index, item.type_id);
                if (field.kind != Resolved::Kind::Value) {
                    if (field.kind == Resolved::Kind::Unsupported ||
                        field.kind == Resolved::Kind::Bad) {
                        result = field;
                        result.reason = "struct field: " + result.reason;
                    } else {
                        bad("struct type id " + std::to_string(type_id) +
                            " has a void field type");
                    }
                    field_failed = true;
                    break;
                }
                const std::uint64_t field_align =
                    field.type.align == 0 ? 1 : field.type.align;
                if (offset >
                    std::numeric_limits<std::uint64_t>::max() -
                        (field_align - 1)) {
                    bad("struct type id " + std::to_string(type_id) +
                        " layout overflows");
                    field_failed = true;
                    break;
                }
                const std::uint64_t aligned =
                    (offset + field_align - 1) / field_align * field_align;
                const std::uint64_t field_size = field.type.byte_size();
                if (aligned >
                    std::numeric_limits<std::uint64_t>::max() - field_size) {
                    bad("struct type id " + std::to_string(type_id) +
                        " layout overflows");
                    field_failed = true;
                    break;
                }
                meta.field_offsets.push_back(aligned);
                meta.field_type_ids.push_back(item.type_id);
                offset = aligned + field_size;
                if (field_align > max_align) max_align = field_align;
                ++fields;
            }
            if (field_failed) break;
            meta.is_struct = true;
            if (fields == 0) {
                meta.size = 1;
                meta.align = 1;
            } else {
                if (offset >
                    std::numeric_limits<std::uint64_t>::max() -
                        (max_align - 1)) {
                    bad("struct type id " + std::to_string(type_id) +
                        " layout overflows");
                    break;
                }
                meta.size = (offset + max_align - 1) / max_align * max_align;
                if (meta.size == 0) meta.size = 1;
                meta.align = max_align;
            }
            result.kind = Resolved::Kind::Value;
            result.type = SType::make_aggregate(meta.size, meta.align);
            break;
        }
        case rcif::TypeKind::Function:
        case rcif::TypeKind::Method:
            // Function/Method records are 8-byte function values (handles or
            // native code pointers).  They do not create Method call semantics:
            // CALL_METHOD/CALL_VIRTUAL stay rejected.  The signature is resolved
            // lazily by CALL_INDIRECT.
            result.kind = Resolved::Kind::Value;
            result.type = SType::make_function(module_index, type_id);
            break;
        case rcif::TypeKind::TypeParam:
        case rcif::TypeKind::Group:
        case rcif::TypeKind::Pack:
        default:
            unsupported("type kind " +
                        std::to_string(static_cast<unsigned>(record->kind)) +
                        " is not supported by the stage-2B JIT");
            break;
        }
        meta.resolved = result;
        m.resolving.erase(type_id);
        m.type_cache.emplace(type_id, std::make_unique<TypeMeta>(std::move(meta)));
        return result;
    }

    const TypeMeta* find_type_meta(std::uint32_t module_index,
                                   std::uint64_t type_id) {
        if (module_index >= modules_.size()) return nullptr;
        resolve_type(module_index, type_id);
        auto& cache = modules_[module_index].type_cache;
        auto found = cache.find(type_id);
        return found == cache.end() ? nullptr : found->second.get();
    }

    SType value_type(std::uint32_t module_index, std::uint64_t type_id,
                     const std::string& what) {
        Resolved resolved = resolve_type(module_index, type_id);
        switch (resolved.kind) {
        case Resolved::Kind::Value:
            return resolved.type;
        case Resolved::Kind::Void:
            raise(D37JIT::kErrBadType,
                  what + ": void type id " + std::to_string(type_id) +
                      " is not a value type");
        case Resolved::Kind::Unsupported:
            raise(D37JIT::kErrUnsupported, what + ": " + resolved.reason);
        case Resolved::Kind::Bad:
            raise(D37JIT::kErrBadType, what + ": " + resolved.reason);
        }
        raise(D37JIT::kErrBadType, what + ": unusable type");
    }

    // RC-EXP-04: the physical byte stride of a pointer's pointee. A static
    // address produced by ADDR_* already carries its pointee; a pointer loaded
    // from a type id resolves the type record lazily here (never earlier, so a
    // self-referential struct through a pointer is not a by-value cycle).
    // void*, function pointers and incomplete pointees have no element stride.
    bool pointer_element_stride(const SType& pointer, std::uint64_t& stride,
                                std::string& why) {
        if (pointer.kind != SType::Kind::Address) {
            why = "pointer arithmetic requires a pointer operand";
            return false;
        }
        if (pointer.has_pointee) {
            switch (pointer.pointee_kind) {
            case SType::Kind::Void:
            case SType::Kind::Function:
            case SType::Kind::Unknown:
                why = "pointer arithmetic requires a complete object pointee";
                return false;
            case SType::Kind::Aggregate:
                stride = pointer.pointee_size;
                break;
            case SType::Kind::Address:
                stride = 8;
                break;
            default: {
                SType pointee;
                pointee.kind = pointer.pointee_kind;
                pointee.width = pointer.pointee_width;
                pointee.is_unsigned = pointer.pointee_unsigned;
                stride = pointee.byte_size();
                break;
            }
            }
            if (stride == 0) {
                why = "pointer arithmetic pointee has zero size";
                return false;
            }
            return true;
        }
        if (!pointer.has_pointer_record) {
            why = "pointer operand has no element type information";
            return false;
        }
        if (pointer.pointer_module >= modules_.size()) {
            why = "pointer type module is outside the loaded program";
            return false;
        }
        const ModuleData& m = modules_[pointer.pointer_module];
        if (m.module == nullptr) {
            why = "pointer type module is unavailable";
            return false;
        }
        const rcif::TypeRecord* record =
            m.module->types.find(pointer.pointer_type_id);
        if (record == nullptr ||
            (record->kind != rcif::TypeKind::Pointer &&
             record->kind != rcif::TypeKind::Reference &&
             record->kind != rcif::TypeKind::RvalueReference) ||
            record->base_type_id == 0) {
            why = "pointer operand has no usable pointer type record";
            return false;
        }
        Resolved base = resolve_type(pointer.pointer_module,
                                     record->base_type_id);
        if (base.kind != Resolved::Kind::Value) {
            why = "pointer arithmetic requires a complete object pointee";
            return false;
        }
        if (base.type.kind == SType::Kind::Void ||
            base.type.kind == SType::Kind::Function ||
            base.type.kind == SType::Kind::Unknown) {
            why = "pointer arithmetic requires a complete object pointee";
            return false;
        }
        stride = base.type.byte_size();
        if (stride == 0) {
            why = "pointer arithmetic pointee has zero size";
            return false;
        }
        return true;
    }

    // True when a pointer value's pointee reaches a Function/Method record.
    // Function pointers compare only for equality.
    bool pointer_is_function(const SType& pointer) {
        if (pointer.kind != SType::Kind::Address) return false;
        if (pointer.has_pointee) {
            return pointer.pointee_kind == SType::Kind::Function;
        }
        if (!pointer.has_pointer_record ||
            pointer.pointer_module >= modules_.size()) {
            return false;
        }
        const ModuleData& m = modules_[pointer.pointer_module];
        if (m.module == nullptr) return false;
        const rcif::TypeRecord* record =
            m.module->types.find(pointer.pointer_type_id);
        if (record == nullptr || record->base_type_id == 0) return false;
        Resolved base = resolve_type(pointer.pointer_module,
                                     record->base_type_id);
        return base.kind == Resolved::Kind::Value &&
               base.type.kind == SType::Kind::Function;
    }

    // The signature of a function value, recovered from the Function/Method
    // record named by the value's static type.  Function values are native
    // code addresses at run time; CALL_INDIRECT uses this static signature for
    // its argument conversions and result stack type, exactly like the D37
    // backend's own stack analysis.  A value with no signature metadata (for
    // example a void* cast that was never given a function type) yields an
    // invalid signature.
    struct FunctionSignature {
        bool valid = false;
        bool is_void = true;
        SType return_type;
        std::vector<SType> param_types;
    };

    FunctionSignature function_signature_of(const SType& value,
                                            const std::string& what) {
        FunctionSignature signature;
        if (!value.has_function_signature) return signature;
        const std::uint32_t module_index = value.function_module;
        if (module_index >= modules_.size()) return signature;
        const backend::LoadedModule& mod =
            *modules_[module_index].module;
        const rcif::TypeRecord* record =
            mod.types.find(value.function_type_id);
        if (record == nullptr ||
            (record->kind != rcif::TypeKind::Function &&
             record->kind != rcif::TypeKind::Method)) {
            return signature;
        }
        std::size_t returns = 0;
        for (const rcif::TypeItem& item : record->items) {
            if (item.role == rcif::TypeItemRole::Return) {
                ++returns;
                if (returns > 1) {
                    raise(D37JIT::kErrBadType,
                          what + ": function signature type id " +
                              std::to_string(value.function_type_id) +
                              " carries more than one Return item");
                }
                if (item.type_id == 0) {
                    signature.is_void = true;
                    signature.return_type = SType{};
                    continue;
                }
                const rcif::TypeRecord* return_record =
                    mod.types.find(item.type_id);
                if (return_record != nullptr &&
                    return_record->kind == rcif::TypeKind::RvalueReference) {
                    // An rvalue-reference return is an M0 value return: the
                    // call result has the target value type.
                    if (return_record->base_type_id == 0) {
                        raise(D37JIT::kErrBadType,
                              what + ": rvalue-reference return has no target "
                                     "type");
                    }
                    signature.return_type =
                        value_type(module_index, return_record->base_type_id,
                                   what + " return value");
                    signature.is_void = false;
                } else {
                    Resolved resolved =
                        resolve_type(module_index, item.type_id);
                    if (resolved.kind == Resolved::Kind::Value) {
                        signature.is_void = false;
                        signature.return_type = resolved.type;
                    } else if (resolved.kind == Resolved::Kind::Void) {
                        signature.is_void = true;
                        signature.return_type = SType{};
                    } else if (resolved.kind == Resolved::Kind::Unsupported) {
                        raise(D37JIT::kErrUnsupported,
                              what + ": function return: " + resolved.reason);
                    } else {
                        raise(D37JIT::kErrBadType,
                              what + ": function return: " + resolved.reason);
                    }
                }
            } else if (item.role == rcif::TypeItemRole::Parameter) {
                signature.param_types.push_back(value_type(
                    module_index, item.type_id,
                    what + " parameter " +
                        std::to_string(signature.param_types.size())));
            }
        }
        if (returns != 1) {
            raise(D37JIT::kErrBadType,
                  what + ": function signature type id " +
                      std::to_string(value.function_type_id) +
                      " must carry exactly one Return item");
        }
        signature.valid = true;
        return signature;
    }

    SType scalar_type(std::uint32_t module_index, std::uint64_t type_id,
                      const std::string& what) {
        Resolved resolved = resolve_type(module_index, type_id);
        switch (resolved.kind) {
        case Resolved::Kind::Value:
            if (resolved.type.is_scalar()) return resolved.type;
            raise(D37JIT::kErrUnsupported,
                  what + ": type id " + std::to_string(type_id) +
                      " is " + describe_type(resolved.type) +
                      ", not a scalar type (the D37 instruction requires a "
                      "scalar)");
        case Resolved::Kind::Void:
            raise(D37JIT::kErrBadType,
                  what + ": void type id " + std::to_string(type_id) +
                      " is not a value type");
        case Resolved::Kind::Unsupported:
            raise(D37JIT::kErrUnsupported, what + ": " + resolved.reason);
        case Resolved::Kind::Bad:
            raise(D37JIT::kErrBadType, what + ": " + resolved.reason);
        }
        raise(D37JIT::kErrBadType, what + ": unusable type");
    }

    SType pointer_pointee_type(std::uint32_t module_index,
                               std::uint64_t type_id, const std::string& what) {
        if (type_id == 0 || type_id > 0xFFFFFFFFull) {
            raise(D37JIT::kErrBadType,
                  what + ": pointer type id " + std::to_string(type_id) +
                      " is outside the type table");
        }
        const ModuleData& m = modules_[module_index];
        const rcif::TypeRecord* record = m.module->types.find(type_id);
        if (record == nullptr) {
            raise(D37JIT::kErrBadType,
                  what + ": pointer type id " + std::to_string(type_id) +
                      " is not in the module's TYPES table");
        }
        if (record->kind != rcif::TypeKind::Pointer &&
            record->kind != rcif::TypeKind::Reference &&
            record->kind != rcif::TypeKind::RvalueReference) {
            raise(D37JIT::kErrBadType,
                  what + ": type id " + std::to_string(type_id) +
                      " is not a pointer/reference type");
        }
        if (record->base_type_id == 0) {
            raise(D37JIT::kErrBadType,
                  what + ": pointer type id " + std::to_string(type_id) +
                      " has no pointee type");
        }
        return value_type(module_index, record->base_type_id,
                          what + " pointee");
    }

    // The source type the VM derives for an integer constant: the constant's
    // declared scalar integer/bool type when it has one, otherwise an unsigned
    // 64-bit integer (D37 VM PUSH_CONST / initial_global_value).
    SType constant_integer_source_type(std::uint32_t module_index,
                                       std::uint64_t type_ref) {
        SType source = SType::make_int(64, true);
        if (type_ref == 0 || type_ref > 0xFFFFFFFFull) return source;
        Resolved resolved = resolve_type(
            module_index, type_ref);
        if (resolved.kind == Resolved::Kind::Value &&
            (resolved.type.kind == SType::Kind::Bool ||
             resolved.type.kind == SType::Kind::Int)) {
            return resolved.type;
        }
        return source;
    }

    // Value bits of a constant under the target type, matching the VM.  An F64
    // constant remains restricted to a float/double result type in stage 2A
    // (the D37 lowering only emits it for floating scalars); integer constants
    // of a floating result type go through the VM's declared-source-type
    // conversion, and F64 into float is rounded to F32.
    std::uint64_t constant_bits_for(std::uint32_t module_index,
                                    const rcif::Constant& constant,
                                    const SType& target,
                                    const std::string& what) {
        switch (constant.kind) {
        case rcif::ConstKind::Null:
            return 0;
        case rcif::ConstKind::I64:
        case rcif::ConstKind::U64: {
            const std::uint64_t raw =
                constant.kind == rcif::ConstKind::I64
                    ? static_cast<std::uint64_t>(constant.i64_value)
                    : constant.u64_value;
            if (target.kind == SType::Kind::Bool ||
                target.kind == SType::Kind::Int) {
                return canonical_bits(target, raw);
            }
            const SType source = constant_integer_source_type(
                module_index, constant.type_ref);
            if (source.kind == SType::Kind::Bool) {
                return convert_scalar_bits(source, raw != 0 ? 1u : 0u, target,
                                           nullptr);
            }
            return convert_scalar_bits(source, canonical_bits(source, raw),
                                       target, nullptr);
        }
        case rcif::ConstKind::F64: {
            if (!target.is_float()) {
                raise(D37JIT::kErrUnsupported,
                      what + ": float/double constants are only supported with "
                             "a float/double result type in the stage-2A JIT");
            }
            bool range_error = false;
            const std::uint64_t bits = convert_scalar_bits(
                SType::make_double(), double_to_bits(constant.f64_value), target,
                &range_error);
            if (range_error) {
                raise(D37JIT::kErrUnsupported,
                      what + ": float constant cannot be converted to the "
                             "target type");
            }
            return bits;
        }
        default:
            raise(D37JIT::kErrUnsupported,
                  what + ": string/bytes/typeref constant initializers are "
                         "stage 2");
        }
    }

    void setup_modules() {
        const backend::LoadedProgram& program = *program_;
        if (program.modules.empty()) {
            // Nothing to execute and nothing to look up; an empty program is
            // still well formed and run() reports E_D37_JIT_NO_ENTRY.
            return;
        }
        std::size_t total_functions = 0;
        std::size_t total_globals = 0;
        std::size_t total_instructions = 0;
        modules_.resize(program.modules.size());
        module_function_base_.resize(program.modules.size());
        module_global_base_.resize(program.modules.size());
        for (std::size_t m = 0; m < program.modules.size(); ++m) {
            const backend::LoadedModule& mod = program.modules[m];
            modules_[m].module = &mod;
            modules_[m].function_base = static_cast<std::uint32_t>(total_functions);
            modules_[m].global_base = static_cast<std::uint32_t>(total_globals);
            module_function_base_[m] = static_cast<std::uint32_t>(total_functions);
            module_global_base_[m] = static_cast<std::uint32_t>(total_globals);
            total_functions += mod.functions.size();
            total_globals += mod.globals.size();
            for (const backend::LoadedFunction& fn : mod.functions) {
                total_instructions += fn.code.size();
            }
            if (total_functions > kMaxFunctions) {
                raise(D37JIT::kErrBadState,
                      "loaded program has more than " +
                          std::to_string(kMaxFunctions) + " functions");
            }
            if (total_globals > kMaxGlobals) {
                raise(D37JIT::kErrBadState,
                      "loaded program has more than " +
                          std::to_string(kMaxGlobals) + " globals");
            }
            if (total_instructions > kMaxInstructions) {
                raise(D37JIT::kErrBadState,
                      "loaded program has more than " +
                          std::to_string(kMaxInstructions) + " instructions");
            }
        }
        functions_.resize(total_functions);
        std::uint32_t flat = 0;
        for (std::size_t m = 0; m < program.modules.size(); ++m) {
            const backend::LoadedModule& mod = program.modules[m];
            for (std::size_t i = 0; i < mod.functions.size(); ++i, ++flat) {
                FuncData& f = functions_[flat];
                f.module = static_cast<std::uint32_t>(m);
                f.index = static_cast<std::uint32_t>(i);
                f.flat = flat;
                f.def = &mod.functions[i];
            }
        }
    }

    void collect_signatures(ModuleData& m) {
        const backend::LoadedModule& mod = *m.module;
        m.signature_ids.assign(mod.functions.size(), 0);
        for (const backend::LoadedSymbol& symbol : mod.symbols) {
            if (symbol.kind != fmt::RcsSymbolKind::Func || !symbol.has_definition) {
                continue;
            }
            if (symbol.definition_index >= mod.functions.size()) {
                raise(D37JIT::kErrBadState,
                      "function symbol '" + symbol.name +
                          "' refers to function index " +
                          std::to_string(symbol.definition_index) +
                          " outside module " + std::to_string(mod.module_index));
            }
            if (symbol.type_id == 0) continue;
            std::uint32_t& slot = m.signature_ids[symbol.definition_index];
            if (slot != 0 && slot != symbol.type_id) {
                raise(D37JIT::kErrBadType,
                      "function " + std::to_string(symbol.definition_index) +
                          " of module " + std::to_string(mod.module_index) +
                          " has conflicting function signatures");
            }
            slot = static_cast<std::uint32_t>(symbol.type_id);
        }
    }

    void build_globals() {
        const backend::LoadedProgram& program = *program_;
        out_.global_init.clear();
        out_.global_types.clear();
        for (std::size_t m = 0; m < program.modules.size(); ++m) {
            const backend::LoadedModule& mod = program.modules[m];
            for (std::size_t g = 0; g < mod.globals.size(); ++g) {
                const backend::LoadedGlobal& global = mod.globals[g];
                const std::string what = "global " + std::to_string(g) +
                                         " of module " + std::to_string(m);
                if (global.flags != 0) {
                    raise(D37JIT::kErrUnsupported,
                          what + " uses global flags " +
                              std::to_string(global.flags) +
                              " (static/thread-local/init-guard globals are "
                              "stage 2C)");
                }
                SType type = value_type(static_cast<std::uint32_t>(m),
                                        global.type_id, what);
                std::vector<std::uint8_t> bytes(
                    static_cast<std::size_t>(type.byte_size()), 0);
                switch (global.init_kind) {
                case rcif::GlobalInitKind::Zero:
                case rcif::GlobalInitKind::Function:
                    break;
                case rcif::GlobalInitKind::Const: {
                    if (global.init_ref >= mod.constants.constants.size()) {
                        raise(D37JIT::kErrGlobalInit,
                              what + " refers to constant " +
                                  std::to_string(global.init_ref) +
                                  " outside the constant table");
                    }
                    const rcif::Constant& constant =
                        mod.constants.constants[static_cast<std::size_t>(
                            global.init_ref)];
                    if (constant.kind == rcif::ConstKind::Null) break;
                    if (!type.is_scalar()) {
                        raise(D37JIT::kErrUnsupported,
                              what + " has a non-null constant initializer but "
                                     "its type is " + describe_type(type) +
                                     "; only scalar/Null constant initializers "
                                     "are supported");
                    }
                    const std::uint64_t value = constant_bits_for(
                        static_cast<std::uint32_t>(m), constant, type, what);
                    if (!bytes.empty()) {
                        write_scalar_bytes(bytes.data(), type, value);
                    }
                    break;
                }
                default:
                    raise(D37JIT::kErrGlobalInit,
                          what + " has an unsupported initializer kind");
                }
                out_.global_types.push_back(type);
                out_.global_init.push_back(std::move(bytes));
            }
        }
    }

    void build_functions() {
        const backend::LoadedProgram& program = *program_;
        for (std::size_t m = 0; m < program.modules.size(); ++m) {
            collect_signatures(modules_[m]);
        }
        for (std::size_t module_index = 0; module_index < modules_.size();
             ++module_index) {
            ModuleData& m = modules_[module_index];
            const backend::LoadedModule& mod = *m.module;
            for (std::size_t i = 0; i < mod.functions.size(); ++i) {
                const backend::LoadedFunction& def = mod.functions[i];
                FuncData& f = functions_[m.function_base + i];
                f.return_type_id = def.return_type_id;
                f.param_count = def.parameter_count;
                f.max_locals = def.max_locals;
                const std::string what = "function " + std::to_string(i) +
                                         " of module " +
                                         std::to_string(mod.module_index);
                if (def.max_locals > kMaxLocalsPerFunction) {
                    raise(D37JIT::kErrBadState,
                          what + " requests " + std::to_string(def.max_locals) +
                              " local slots (stage-1 JIT limit " +
                              std::to_string(kMaxLocalsPerFunction) + ")");
                }
                if (def.parameter_count > def.max_locals) {
                    raise(D37JIT::kErrBadState,
                          what + " has more parameters than local slots");
                }
                // Return type: id 0 is the symbol-less/hidden convention and
                // behaves as void (the D37 VM treats it the same way).  An
                // rvalue-reference return is an M0 value return: RET and the
                // caller see the target value type, as in the D37 VM.
                f.is_void = true;
                f.return_type = SType{};
                f.return_is_rvalue_reference = false;
                f.rvalue_target_type_id = 0;
                if (def.return_type_id != 0) {
                    const rcif::TypeRecord* return_record =
                        mod.types.find(def.return_type_id);
                    if (return_record != nullptr &&
                        return_record->kind ==
                            rcif::TypeKind::RvalueReference) {
                        if (return_record->base_type_id == 0) {
                            raise(D37JIT::kErrBadType,
                                  what + " rvalue-reference return type has no "
                                         "target type");
                        }
                        SType target = value_type(
                            static_cast<std::uint32_t>(module_index),
                            return_record->base_type_id,
                            what + " rvalue-reference return target");
                        f.is_void = false;
                        f.return_type = target;
                        f.return_is_rvalue_reference = true;
                        f.rvalue_target_type_id = static_cast<std::uint32_t>(
                            return_record->base_type_id);
                    } else {
                        Resolved resolved = resolve_type(
                            static_cast<std::uint32_t>(module_index),
                            def.return_type_id);
                        if (resolved.kind == Resolved::Kind::Value) {
                            f.is_void = false;
                            f.return_type = resolved.type;
                        } else if (resolved.kind == Resolved::Kind::Void) {
                            f.is_void = true;
                            f.return_type = SType{};
                        } else if (resolved.kind ==
                                   Resolved::Kind::Unsupported) {
                            raise(D37JIT::kErrUnsupported,
                                  what + " return type: " + resolved.reason);
                        } else {
                            raise(D37JIT::kErrBadType,
                                  what + " return type: " + resolved.reason);
                        }
                    }
                }
                f.param_types.assign(def.parameter_count, SType{});
                const std::uint32_t signature_id = m.signature_ids[i];
                if (signature_id != 0) {
                    const rcif::TypeRecord* sig = mod.types.find(signature_id);
                    if (sig == nullptr ||
                        (sig->kind != rcif::TypeKind::Function &&
                         sig->kind != rcif::TypeKind::Method)) {
                        raise(D37JIT::kErrBadType,
                              what + ": function signature type id " +
                                  std::to_string(signature_id) +
                                  " is not a Function record");
                    }
                    std::size_t return_items = 0;
                    std::size_t parameter_items = 0;
                    for (const rcif::TypeItem& item : sig->items) {
                        if (item.role == rcif::TypeItemRole::Return) {
                            ++return_items;
                            if (item.type_id != def.return_type_id) {
                                raise(D37JIT::kErrBadType,
                                      what + ": signature return type id " +
                                          std::to_string(item.type_id) +
                                          " differs from the function header");
                            }
                        } else if (item.role == rcif::TypeItemRole::Parameter) {
                            if (parameter_items >= f.param_types.size()) {
                                raise(D37JIT::kErrBadType,
                                      what + ": signature has more parameters "
                                             "than the function header");
                            }
                            f.param_types[parameter_items] = value_type(
                                static_cast<std::uint32_t>(module_index),
                                item.type_id,
                                what + " parameter " +
                                    std::to_string(parameter_items));
                            ++parameter_items;
                        }
                    }
                    if (return_items != 1) {
                        raise(D37JIT::kErrBadType,
                              what + ": signature must carry exactly one Return "
                                     "item");
                    }
                    if (parameter_items != def.parameter_count) {
                        raise(D37JIT::kErrBadType,
                              what + ": signature parameter count " +
                                  std::to_string(parameter_items) +
                                  " differs from the function header (" +
                                  std::to_string(def.parameter_count) + ")");
                    }
                }
            }
        }
    }

    void build_links() {
        const backend::LoadedProgram& program = *program_;
        for (const backend::LoadedGlobalSymbol& symbol : program.global_symbols) {
            if (symbol.kind != fmt::RcsSymbolKind::Func) continue;
            if (!symbol.has_definition) continue;
            if (symbol.module_index >= modules_.size()) {
                raise(D37JIT::kErrBadState,
                      "function symbol '" + symbol.name +
                          "' refers to a module outside the loaded program");
            }
            const backend::LoadedModule& mod =
                *modules_[symbol.module_index].module;
            if (symbol.definition_index >= mod.functions.size()) {
                raise(D37JIT::kErrBadState,
                      "function symbol '" + symbol.name +
                          "' refers to a function outside its module");
            }
            out_.global_entries.push_back(EntrySymbol{
                symbol.name,
                modules_[symbol.module_index].function_base +
                    symbol.definition_index});
        }
        for (std::size_t m = 0; m < modules_.size(); ++m) {
            const backend::LoadedModule& mod = *modules_[m].module;
            for (const backend::LoadedSymbol& symbol : mod.symbols) {
                if (symbol.kind != fmt::RcsSymbolKind::Func) continue;
                if (!symbol.has_definition) continue;
                if (symbol.definition_index >= mod.functions.size()) {
                    raise(D37JIT::kErrBadState,
                          "local function symbol '" + symbol.name +
                              "' refers to a function outside its module");
                }
                out_.local_entries.push_back(EntrySymbol{
                    symbol.name,
                    modules_[m].function_base + symbol.definition_index});
            }
        }
        for (std::size_t m = 0; m < modules_.size(); ++m) {
            const backend::LoadedModule& mod = *modules_[m].module;
            for (const backend::LoadedImport& import : mod.imports) {
                if (import.kind != fmt::RcsImportKind::Func) {
                    raise(D37JIT::kErrUnsupported,
                          "module " + std::to_string(m) + " imports '" +
                              import.name +
                              "', which is not a function import; global/type/"
                              "const imports are stage 2");
                }
                // Resolved function imports are linked by CALL_EXT from the
                // provider data recorded by the loader.  Resolved non-function
                // imports were rejected above; an unresolved host import is
                // still limited to the single stage-1 host binding.
                if (import.resolution ==
                    backend::LoadedImportResolution::ResolvedSymbol) {
                    continue;
                }
                if (import.resolution ==
                    backend::LoadedImportResolution::UnresolvedHost) {
                    if (import.name != "host::print") {
                        raise(D37JIT::kErrHostUnbound,
                              "host import '" + import.name +
                                  "' is not bound (stage 1 binds only "
                                  "host::print)");
                    }
                    continue;
                }
                raise(D37JIT::kErrBadImport,
                      "import '" + import.name +
                          "' has not been resolved by the loader");
            }
        }
        for (std::uint32_t module_index : program.init_order) {
            if (module_index >= modules_.size()) {
                raise(D37JIT::kErrBadState,
                      "init_order refers to module " +
                          std::to_string(module_index) +
                          " outside the loaded program");
            }
            const backend::LoadedModule& mod =
                *modules_[module_index].module;
            for (std::uint32_t function_index : mod.init_functions) {
                if (function_index >= mod.functions.size()) {
                    raise(D37JIT::kErrBadState,
                          "module init refers to function " +
                              std::to_string(function_index) +
                              " outside module " +
                              std::to_string(module_index));
                }
                const std::uint32_t flat =
                    modules_[module_index].function_base + function_index;
                if (functions_[flat].param_count != 0) {
                    raise(D37JIT::kErrModuleInit,
                          "module init function " +
                              std::to_string(function_index) + " of module " +
                              std::to_string(module_index) + " takes " +
                              std::to_string(functions_[flat].param_count) +
                              " parameter(s); init functions take none");
                }
                out_.init_sequence.push_back(flat);
            }
            // M1D-B2b: collect the hidden module-teardown function (if any).
            // The per-module sequence is reversed after the loop so modules
            // tear down in reverse init_order.
            if (mod.hidden_teardown_function != backend::kLoadedNoIndex) {
                if (mod.hidden_teardown_function >= mod.functions.size()) {
                    raise(D37JIT::kErrBadState,
                          "module teardown refers to function " +
                              std::to_string(mod.hidden_teardown_function) +
                              " outside module " +
                              std::to_string(module_index));
                }
                const std::uint32_t flat =
                    modules_[module_index].function_base +
                    mod.hidden_teardown_function;
                if (functions_[flat].param_count != 0) {
                    raise(D37JIT::kErrModuleInit,
                          "module teardown function " +
                              std::to_string(mod.hidden_teardown_function) +
                              " of module " + std::to_string(module_index) +
                              " takes " +
                              std::to_string(functions_[flat].param_count) +
                              " parameter(s); teardown functions take none");
                }
                out_.teardown_sequence.push_back(flat);
            }
        }
        std::reverse(out_.teardown_sequence.begin(),
                     out_.teardown_sequence.end());
    }

    SType& local_type(std::uint32_t module_index, FuncData& f,
                      std::uint64_t slot, const SType& type,
                      const std::string& what) {
        if (slot >= f.local_types.size()) {
            raise(D37JIT::kErrBadLocal,
                  what + " refers to local slot " + std::to_string(slot) +
                      " outside the " + std::to_string(f.local_types.size()) +
                      " declared local slots");
        }
        SType& existing = f.local_types[static_cast<std::size_t>(slot)];
        if (existing.kind == SType::Kind::Unknown) {
            existing = type;
        } else if (!same_type(existing, type)) {
            raise(D37JIT::kErrBadType,
                  what + ": local slot " + std::to_string(slot) +
                      " is accessed as " + describe_type(existing) + " and " +
                      describe_type(type));
        }
        (void)module_index;
        return existing;
    }

    void scan_locals() {
        for (FuncData& f : functions_) {
            f.local_types.assign(f.max_locals, SType{});
            f.local_addressed.assign(f.max_locals, 0);
            for (std::uint32_t i = 0; i < f.param_count; ++i) {
                if (f.param_types[i].kind != SType::Kind::Unknown) {
                    f.local_types[i] = f.param_types[i];
                }
            }
            const std::string context = function_context(f);
            const backend::LoadedFunction& def = *f.def;
            for (std::size_t idx = 0; idx < def.code.size(); ++idx) {
                const fmt::RCSInstr& ins = def.code[idx];
                const fmt::RCSOpcode opcode =
                    static_cast<fmt::RCSOpcode>(fmt::rcs_opcode(ins));
                const std::string what =
                    context + " instruction " + std::to_string(idx);
                switch (opcode) {
                case fmt::RCSOpcode::LOAD_LOCAL:
                case fmt::RCSOpcode::STORE_LOCAL: {
                    SType type = value_type(f.module, ins.b,
                                            what + " (local value)");
                    local_type(f.module, f, ins.a, type, what);
                    break;
                }
                case fmt::RCSOpcode::LOCAL_ADDR: {
                    SType pointee = pointer_pointee_type(f.module, ins.b,
                                                         what + " (LOCAL_ADDR)");
                    local_type(f.module, f, ins.a, pointee, what);
                    if (ins.a < f.local_addressed.size()) {
                        f.local_addressed[ins.a] = 1;
                    }
                    break;
                }
                default:
                    break;
                }
            }
            for (std::uint32_t i = 0; i < f.param_count; ++i) {
                if (f.param_types[i].kind == SType::Kind::Unknown) {
                    f.param_types[i] = f.local_types[i];
                }
            }
        }
    }

    // ---- control-flow / type analysis ----

    void push_value(std::vector<SType>& stack, const SType& type) {
        stack.push_back(type);
    }
    SType pop_value(std::vector<SType>& stack, const std::string& what) {
        if (stack.empty()) {
            raise(D37JIT::kErrBadState, what + ": evaluation stack underflow");
        }
        SType type = stack.back();
        stack.pop_back();
        return type;
    }

    struct SimResult {
        std::vector<SType> out;
        std::vector<std::size_t> successors;
    };

    SimResult simulate(const FuncData& f, std::size_t idx) {
        const backend::LoadedFunction& def = *f.def;
        const fmt::RCSInstr& ins = def.code[idx];
        const std::string context = function_context(f) + " instruction " +
                                    std::to_string(idx);
        const fmt::RCSOpcode opcode =
            static_cast<fmt::RCSOpcode>(fmt::rcs_opcode(ins));
        const std::uint8_t flags = fmt::rcs_flags(ins);
        if ((flags & static_cast<std::uint8_t>(~fmt::kRcsFlagV1Mask)) != 0) {
            raise(D37JIT::kErrUnsupported,
                  context + ": instruction uses reserved flag bits");
        }
        if ((flags & fmt::kRcsFlagChecked) != 0) {
            raise(D37JIT::kErrUnsupported,
                  context +
                      ": checked arithmetic (D37 flags bit 1) is not implemented");
        }
        if (fmt::rcs_aux(ins) != 0) {
            raise(D37JIT::kErrUnsupported,
                  context + ": non-zero auxiliary operand " +
                      std::to_string(fmt::rcs_aux(ins)) +
                      " is not defined in stage 1");
        }

        std::vector<SType> stack = f.stack_before[idx];
        SimResult result;

        auto finish = [&]() {
            result.out = std::move(stack);
            return result;
        };
        auto require = [&](std::size_t count) {
            if (stack.size() < count) {
                raise(D37JIT::kErrBadState,
                      context + ": instruction needs " + std::to_string(count) +
                          " operand(s) but the stack has " +
                          std::to_string(stack.size()));
            }
        };
        auto next_successor = [&]() {
            if (idx + 1 >= def.code.size()) {
                raise(D37JIT::kErrBadState,
                      context + ": control falls off the end of the function "
                                "without RET/RET_VOID/EXIT");
            }
            result.successors.push_back(idx + 1);
        };
        auto jump_target = [&](std::uint32_t target) -> std::size_t {
            if (target >= def.code.size()) {
                raise(D37JIT::kErrBadState,
                      context + ": jump target " + std::to_string(target) +
                          " is outside the " + std::to_string(def.code.size()) +
                          "-instruction function");
            }
            return static_cast<std::size_t>(target);
        };

        switch (opcode) {
        case fmt::RCSOpcode::NOP:
            next_successor();
            return finish();

        case fmt::RCSOpcode::PUSH_NULL: {
            SType type = value_type(f.module, ins.b, context + " PUSH_NULL");
            push_value(stack, type);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::PUSH_CONST: {
            const ModuleData& m = modules_[f.module];
            const backend::LoadedModule& mod = *m.module;
            if (ins.a >= mod.constants.constants.size()) {
                raise(D37JIT::kErrBadConstant,
                      context + ": PUSH_CONST refers to constant " +
                          std::to_string(ins.a) + " outside the constant table");
            }
            const rcif::Constant& constant =
                mod.constants.constants[static_cast<std::size_t>(ins.a)];
            SType type;
            if (constant.kind == rcif::ConstKind::Null) {
                type = value_type(f.module, ins.b, context + " PUSH_CONST");
            } else {
                type = scalar_type(f.module, ins.b, context + " PUSH_CONST");
                switch (constant.kind) {
                case rcif::ConstKind::I64:
                case rcif::ConstKind::U64:
                    break;
                case rcif::ConstKind::F64:
                    if (!type.is_float()) {
                        raise(D37JIT::kErrUnsupported,
                              context + ": float/double constants are only "
                                        "supported with a float/double result "
                                        "type in the JIT");
                    }
                    break;
                default:
                    raise(D37JIT::kErrUnsupported,
                          context +
                              ": string/bytes/typeref constants are stage 2C");
                }
            }
            push_value(stack, type);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::LOAD_LOCAL: {
            SType type = value_type(f.module, ins.b, context + " LOAD_LOCAL");
            if (f.local_types[ins.a].kind == SType::Kind::Unknown ||
                !same_type(f.local_types[ins.a], type)) {
                raise(D37JIT::kErrBadType,
                      context + ": LOAD_LOCAL type does not match the local "
                                "slot's recovered type");
            }
            push_value(stack, type);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::STORE_LOCAL: {
            SType type = value_type(f.module, ins.b, context + " STORE_LOCAL");
            require(1);
            SType value = pop_value(stack, context + " STORE_LOCAL");
            if (!same_type(f.local_types[ins.a], type)) {
                raise(D37JIT::kErrBadType,
                      context + ": STORE_LOCAL type does not match the local "
                                "slot's recovered type");
            }
            if (!value_assignable(type, value)) {
                raise(D37JIT::kErrBadType,
                      context + ": STORE_LOCAL cannot store " +
                          describe_type(value) + " into " +
                          describe_type(type));
            }
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::LOAD_GLOBAL: {
            const ModuleData& m = modules_[f.module];
            const backend::LoadedModule& mod = *m.module;
            if (ins.a >= mod.globals.size()) {
                raise(D37JIT::kErrBadGlobal,
                      context + ": LOAD_GLOBAL refers to global " +
                          std::to_string(ins.a) + " outside the global table");
            }
            SType type = value_type(f.module, ins.b, context + " LOAD_GLOBAL");
            if (!same_type(global_types(f.module, ins.a), type)) {
                raise(D37JIT::kErrBadGlobal,
                      context + ": LOAD_GLOBAL type does not match the global's "
                                "declared type");
            }
            push_value(stack, type);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::STORE_GLOBAL: {
            const ModuleData& m = modules_[f.module];
            const backend::LoadedModule& mod = *m.module;
            if (ins.a >= mod.globals.size()) {
                raise(D37JIT::kErrBadGlobal,
                      context + ": STORE_GLOBAL refers to global " +
                          std::to_string(ins.a) + " outside the global table");
            }
            SType type = value_type(f.module, ins.b, context + " STORE_GLOBAL");
            if (!same_type(global_types(f.module, ins.a), type)) {
                raise(D37JIT::kErrBadGlobal,
                      context + ": STORE_GLOBAL type does not match the "
                                "global's declared type");
            }
            require(1);
            SType value = pop_value(stack, context + " STORE_GLOBAL");
            if (!value_assignable(type, value)) {
                raise(D37JIT::kErrBadType,
                      context + ": STORE_GLOBAL cannot store " +
                          describe_type(value) + " into " +
                          describe_type(type));
            }
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::DUP:
            require(1);
            push_value(stack, stack.back());
            next_successor();
            return finish();

        case fmt::RCSOpcode::POP:
            require(1);
            (void)pop_value(stack, context + " POP");
            next_successor();
            return finish();

        case fmt::RCSOpcode::SWAP: {
            require(2);
            if (stack[stack.size() - 1].is_aggregate() ||
                stack[stack.size() - 2].is_aggregate()) {
                raise(D37JIT::kErrUnsupported,
                      context + ": SWAP of aggregate values is not supported "
                                "(the D37 lowering never emits SWAP; aggregates "
                                "would need a multi-slot swap)");
            }
            std::swap(stack[stack.size() - 1], stack[stack.size() - 2]);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::ADD:
        case fmt::RCSOpcode::SUB:
        case fmt::RCSOpcode::MUL:
        case fmt::RCSOpcode::DIV:
        case fmt::RCSOpcode::MOD: {
            require(2);
            const SType rhs = pop_value(stack, context + " arithmetic");
            const SType lhs = pop_value(stack, context + " arithmetic");
            // RC-EXP-04: the D37 ADD/SUB opcodes carry object pointer
            // arithmetic too. The static operand types select the stride;
            // p+n and n+p keep the pointer type, p-q yields signed long.
            if (opcode == fmt::RCSOpcode::ADD ||
                opcode == fmt::RCSOpcode::SUB) {
                if (lhs.is_address() || rhs.is_address()) {
                    std::string why;
                    if (opcode == fmt::RCSOpcode::ADD) {
                        if (lhs.is_address() && !rhs.is_address() &&
                            rhs.is_int()) {
                            std::uint64_t stride = 0;
                            if (!pointer_element_stride(lhs, stride, why)) {
                                raise(D37JIT::kErrUnsupported,
                                      context + ": " + why);
                            }
                            push_value(stack, lhs);
                            next_successor();
                            return finish();
                        }
                        if (rhs.is_address() && !lhs.is_address() &&
                            lhs.is_int()) {
                            std::uint64_t stride = 0;
                            if (!pointer_element_stride(rhs, stride, why)) {
                                raise(D37JIT::kErrUnsupported,
                                      context + ": " + why);
                            }
                            push_value(stack, rhs);
                            next_successor();
                            return finish();
                        }
                        raise(D37JIT::kErrBadType,
                              context + ": pointer addition requires one "
                                        "object pointer and one integer, got " +
                                  describe_type(lhs) + " and " +
                                  describe_type(rhs));
                    }
                    if (lhs.is_address() && !rhs.is_address() &&
                        rhs.is_int()) {
                        std::uint64_t stride = 0;
                        if (!pointer_element_stride(lhs, stride, why)) {
                            raise(D37JIT::kErrUnsupported,
                                  context + ": " + why);
                        }
                        push_value(stack, lhs);
                        next_successor();
                        return finish();
                    }
                    if (lhs.is_address() && rhs.is_address()) {
                        std::uint64_t left_stride = 0;
                        std::uint64_t right_stride = 0;
                        if (!pointer_element_stride(lhs, left_stride, why) ||
                            !pointer_element_stride(rhs, right_stride, why)) {
                            raise(D37JIT::kErrUnsupported,
                                  context + ": " + why);
                        }
                        if (left_stride != right_stride) {
                            raise(D37JIT::kErrBadType,
                                  context + ": pointer difference requires "
                                            "similar pointee types with the "
                                            "same element stride");
                        }
                        push_value(stack, SType::make_int(64, false));
                        next_successor();
                        return finish();
                    }
                    raise(D37JIT::kErrBadType,
                          context + ": pointer subtraction requires a pointer "
                                    "minus an integer or two similar object "
                                    "pointers, got " +
                              describe_type(lhs) + " and " +
                              describe_type(rhs));
                }
            }
            if (!lhs.is_numeric() || !rhs.is_numeric()) {
                if (lhs.is_non_scalar() || rhs.is_non_scalar()) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": arithmetic on pointer/aggregate values is "
                                    "not supported, got " +
                              describe_type(lhs) + " and " +
                              describe_type(rhs));
                }
                raise(D37JIT::kErrBadType,
                      context + ": arithmetic requires numeric operands, got " +
                          describe_type(lhs) + " and " + describe_type(rhs));
            }
            {
                const SType common = common_numeric(lhs, rhs);
                if (common.is_float() && opcode == fmt::RCSOpcode::MOD) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": floating-point remainder (MOD) is not "
                                    "part of the JIT");
                }
                push_value(stack, common);
            }
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::NEG: {
            require(1);
            const SType operand = pop_value(stack, context + " NEG");
            if (!operand.is_numeric()) {
                if (operand.is_non_scalar()) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": unary '-' on a pointer/aggregate value is "
                                    "not supported");
                }
                raise(D37JIT::kErrBadType,
                      context + ": unary '-' requires a numeric operand, got " +
                          describe_type(operand));
            }
            push_value(stack, operand);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::BAND:
        case fmt::RCSOpcode::BOR:
        case fmt::RCSOpcode::BXOR: {
            require(2);
            const SType rhs = pop_value(stack, context + " bitwise");
            const SType lhs = pop_value(stack, context + " bitwise");
            if (!lhs.is_int() || !rhs.is_int()) {
                if (lhs.is_non_scalar() || rhs.is_non_scalar()) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": bitwise operators on pointer/aggregate "
                                    "values are not supported");
                }
                raise(D37JIT::kErrBadType,
                      context + ": bitwise operators require integer operands");
            }
            push_value(stack, common_numeric(lhs, rhs));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::BNOT: {
            require(1);
            const SType operand = pop_value(stack, context + " BNOT");
            if (!operand.is_int()) {
                if (operand.is_non_scalar()) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": unary '~' on a pointer/aggregate value is "
                                    "not supported");
                }
                raise(D37JIT::kErrBadType,
                      context + ": unary '~' requires an integer operand");
            }
            push_value(stack, operand);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::SHL:
        case fmt::RCSOpcode::SHR:
        case fmt::RCSOpcode::USHR: {
            require(2);
            const SType rhs = pop_value(stack, context + " shift");
            const SType lhs = pop_value(stack, context + " shift");
            if (!lhs.is_int() || !rhs.is_int()) {
                if (lhs.is_non_scalar() || rhs.is_non_scalar()) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": shift operators on pointer/aggregate "
                                    "values are not supported");
                }
                raise(D37JIT::kErrBadType,
                      context + ": shift operators require integer operands");
            }
            push_value(stack, common_numeric(lhs, rhs));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::EQ:
        case fmt::RCSOpcode::NE: {
            require(2);
            const SType rhs = pop_value(stack, context + " comparison");
            const SType lhs = pop_value(stack, context + " comparison");
            if (lhs.kind == SType::Kind::Bool && rhs.kind == SType::Kind::Bool) {
                push_value(stack, SType::make_bool());
            } else if (lhs.is_numeric() && rhs.is_numeric()) {
                push_value(stack, SType::make_bool());
            } else if (lhs.is_handle() && rhs.is_handle()) {
                push_value(stack, SType::make_bool());
            } else {
                raise(D37JIT::kErrBadType,
                      context + ": equality requires two bools, two numeric "
                                "operands or two pointer/reference/function "
                                "operands, got " +
                          describe_type(lhs) + " and " + describe_type(rhs));
            }
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::LT:
        case fmt::RCSOpcode::GT:
        case fmt::RCSOpcode::LE:
        case fmt::RCSOpcode::GE: {
            require(2);
            const SType rhs = pop_value(stack, context + " comparison");
            const SType lhs = pop_value(stack, context + " comparison");
            // RC-EXP-04: object pointers order by their address handles.
            // Function pointers only compare for equality.
            if (lhs.is_address() || rhs.is_address()) {
                if (!lhs.is_address() || !rhs.is_address()) {
                    raise(D37JIT::kErrBadType,
                          context + ": pointer relational comparison requires "
                                    "two object pointer operands, got " +
                              describe_type(lhs) + " and " +
                              describe_type(rhs));
                }
                if (pointer_is_function(lhs) || pointer_is_function(rhs)) {
                    raise(D37JIT::kErrBadType,
                          context + ": function pointers do not support "
                                    "relational ordering");
                }
                push_value(stack, SType::make_bool());
                next_successor();
                return finish();
            }
            if (!lhs.is_numeric() || !rhs.is_numeric()) {
                raise(D37JIT::kErrBadType,
                      context + ": relational comparison requires numeric "
                                "operands, got " + describe_type(lhs) + " and " +
                          describe_type(rhs));
            }
            push_value(stack, SType::make_bool());
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::NOT: {
            require(1);
            const SType operand = pop_value(stack, context + " NOT");
            if (operand.kind != SType::Kind::Bool) {
                if (operand.is_non_scalar()) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": logical not on a pointer/aggregate value "
                                    "is not supported");
                }
                raise(D37JIT::kErrBadType,
                      context + ": logical not requires a bool operand, got " +
                          describe_type(operand));
            }
            push_value(stack, SType::make_bool());
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::CONVERT: {
            SType target =
                value_type(f.module, ins.a, context + " CONVERT target");
            require(1);
            const SType source = pop_value(stack, context + " CONVERT");
            if (ins.b != 0) {
                SType declared =
                    value_type(f.module, ins.b, context + " CONVERT source");
                if (!same_type(declared, source)) {
                    raise(D37JIT::kErrBadType,
                          context + ": CONVERT source type " +
                              describe_type(declared) +
                              " does not match the stack value type " +
                              describe_type(source));
                }
            }
            if (!value_assignable(target, source)) {
                raise(D37JIT::kErrUnsupported,
                      context + ": CONVERT from " + describe_type(source) +
                          " to " + describe_type(target) +
                          " is not a supported conversion");
            }
            // Address-to-address and same-size aggregate conversions are
            // identity copies; scalar conversions are emitted natively.
            push_value(stack, target);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::LOCAL_ADDR: {
            SType pointee =
                pointer_pointee_type(f.module, ins.b, context + " LOCAL_ADDR");
            if (f.local_types[ins.a].kind == SType::Kind::Unknown ||
                !same_type(f.local_types[ins.a], pointee)) {
                raise(D37JIT::kErrBadType,
                      context + ": LOCAL_ADDR pointee type does not match the "
                                "local slot's recovered type");
            }
            push_value(stack, SType::make_address(pointee));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::GLOBAL_ADDR: {
            const ModuleData& m = modules_[f.module];
            const backend::LoadedModule& mod = *m.module;
            if (ins.a >= mod.globals.size()) {
                raise(D37JIT::kErrBadGlobal,
                      context + ": GLOBAL_ADDR refers to global " +
                          std::to_string(ins.a) + " outside the global table");
            }
            SType pointee =
                pointer_pointee_type(f.module, ins.b, context + " GLOBAL_ADDR");
            if (!same_type(global_types(f.module, ins.a), pointee)) {
                raise(D37JIT::kErrBadGlobal,
                      context + ": GLOBAL_ADDR pointee type does not match the "
                                "global's declared type");
            }
            push_value(stack, SType::make_address(pointee));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::LOAD_IND: {
            SType type = value_type(f.module, ins.b, context + " LOAD_IND");
            require(1);
            const SType address = pop_value(stack, context + " LOAD_IND");
            if (!address.is_address()) {
                raise(D37JIT::kErrBadType,
                      context + ": LOAD_IND operand is " +
                          describe_type(address) + ", not a pointer/reference");
            }
            if (!same_pointee(address, type)) {
                raise(D37JIT::kErrBadType,
                      context + ": LOAD_IND type " + describe_type(type) +
                          " does not match the statically known pointee " +
                          "type of the address");
            }
            push_value(stack, type);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::STORE_IND: {
            SType type = value_type(f.module, ins.b, context + " STORE_IND");
            require(2);
            const SType address = pop_value(stack, context + " STORE_IND");
            const SType value = pop_value(stack, context + " STORE_IND");
            if (!address.is_address()) {
                raise(D37JIT::kErrBadType,
                      context + ": STORE_IND operand is " +
                          describe_type(address) + ", not a pointer/reference");
            }
            if (!same_pointee(address, type)) {
                raise(D37JIT::kErrBadType,
                      context + ": STORE_IND type " + describe_type(type) +
                          " does not match the statically known pointee "
                          "type of the address");
            }
            if (!value_assignable(type, value)) {
                raise(D37JIT::kErrBadType,
                      context + ": STORE_IND cannot store " +
                          describe_type(value) + " into " +
                          describe_type(type));
            }
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::JMP: {
            result.successors.push_back(jump_target(ins.a));
            return finish();
        }

        case fmt::RCSOpcode::JZ:
        case fmt::RCSOpcode::JNZ: {
            require(1);
            const SType condition = pop_value(stack, context + " branch");
            if (condition.kind != SType::Kind::Bool &&
                condition.kind != SType::Kind::Int) {
                if (condition.is_non_scalar()) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": branch condition of pointer/aggregate "
                                    "type is not supported");
                }
                raise(D37JIT::kErrBadType,
                      context + ": branch condition must be bool/integer, got " +
                          describe_type(condition));
            }
            result.successors.push_back(jump_target(ins.a));
            if (idx + 1 >= def.code.size()) {
                raise(D37JIT::kErrBadState,
                      context + ": conditional branch falls off the end of the "
                                "function");
            }
            result.successors.push_back(idx + 1);
            return finish();
        }

        case fmt::RCSOpcode::RET: {
            if (f.is_void) {
                raise(D37JIT::kErrBadReturn,
                      context + ": RET executed in a void-returning function");
            }
            const bool exact = ins.a == f.return_type_id;
            const bool rvalue_target =
                f.return_is_rvalue_reference &&
                ins.a == f.rvalue_target_type_id;
            if (!exact && !rvalue_target) {
                raise(D37JIT::kErrBadReturn,
                      context + ": RET type id " + std::to_string(ins.a) +
                          " does not match the function return type id " +
                          std::to_string(f.return_type_id));
            }
            if (stack.size() != 1) {
                raise(D37JIT::kErrBadState,
                      context + ": RET expects exactly one value on the "
                                "evaluation stack");
            }
            const SType value = pop_value(stack, context + " RET");
            if (!value_assignable(f.return_type, value)) {
                raise(D37JIT::kErrBadType,
                      context + ": RET cannot return " + describe_type(value) +
                          " from a function declared to return " +
                          describe_type(f.return_type));
            }
            return finish();
        }

        case fmt::RCSOpcode::RET_VOID: {
            if (!f.is_void) {
                raise(D37JIT::kErrBadReturn,
                      context + ": RET_VOID executed in a function whose "
                                "declared return type is not void");
            }
            if (!stack.empty()) {
                raise(D37JIT::kErrBadState,
                      context + ": RET_VOID expects an empty evaluation stack");
            }
            return finish();
        }

        case fmt::RCSOpcode::EXIT: {
            require(1);
            const SType code = pop_value(stack, context + " EXIT");
            if (!code.is_int()) {
                raise(D37JIT::kErrBadType,
                      context + ": exit code must be an integer, got " +
                          describe_type(code));
            }
            return finish();
        }

        case fmt::RCSOpcode::UNREACHABLE: {
            // M0 F1 additive trap: no operands, no stack effect, no successor.
            if (!stack.empty()) {
                raise(D37JIT::kErrBadState,
                      context + ": UNREACHABLE expects an empty evaluation "
                                "stack");
            }
            return finish();
        }

        case fmt::RCSOpcode::CALL: {
            const ModuleData& m = modules_[f.module];
            const backend::LoadedModule& mod = *m.module;
            if (ins.a >= mod.functions.size()) {
                raise(D37JIT::kErrBadFunction,
                      context + ": CALL refers to function " +
                          std::to_string(ins.a) + " outside the module");
            }
            const FuncData& callee =
                functions_[m.function_base + static_cast<std::size_t>(ins.a)];
            if (ins.b != callee.param_count) {
                raise(D37JIT::kErrCallArity,
                      context + ": CALL passes " + std::to_string(ins.b) +
                          " argument(s) but function " +
                          std::to_string(ins.a) + " expects " +
                          std::to_string(callee.param_count));
            }
            require(static_cast<std::size_t>(ins.b));
            std::vector<SType> arguments(ins.b);
            for (std::uint32_t arg = ins.b; arg > 0; --arg) {
                arguments[arg - 1] =
                    pop_value(stack, context + " CALL argument");
            }
            for (std::uint32_t arg = 0; arg < ins.b; ++arg) {
                const SType& value = arguments[arg];
                if (arg >= callee.param_types.size()) {
                    raise(D37JIT::kErrCallArity,
                          context + ": CALL argument type metadata is missing");
                }
                const SType& target = callee.param_types[arg];
                if (target.kind == SType::Kind::Unknown) {
                    if (value.is_aggregate()) {
                        raise(D37JIT::kErrBadType,
                              context + ": CALL passes an aggregate argument to "
                                        "a parameter whose type is not declared "
                                        "or recovered from the function body");
                    }
                    continue;
                }
                if (!value_assignable(target, value)) {
                    raise(D37JIT::kErrBadType,
                          context + ": CALL argument " +
                              std::to_string(arg) + " is " +
                              describe_type(value) + " but the parameter type is " +
                              describe_type(target));
                }
            }
            if (!callee.is_void) push_value(stack, callee.return_type);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::CALL_EXT: {
            const ModuleData& m = modules_[f.module];
            const backend::LoadedModule& mod = *m.module;
            if (ins.a >= mod.imports.size()) {
                raise(D37JIT::kErrBadImport,
                      context + ": CALL_EXT refers to import " +
                          std::to_string(ins.a) + " outside the module");
            }
            const backend::LoadedImport& import =
                mod.imports[static_cast<std::size_t>(ins.a)];
            if (import.kind != fmt::RcsImportKind::Func) {
                raise(D37JIT::kErrUnsupported,
                      context + ": CALL_EXT on non-function import '" +
                          import.name + "' is stage 2");
            }
            if (import.resolution ==
                backend::LoadedImportResolution::ResolvedSymbol) {
                if (import.provider_module_index == backend::kLoadedNoIndex ||
                    import.provider_module_index >= modules_.size() ||
                    import.provider_function == backend::kLoadedNoIndex) {
                    raise(D37JIT::kErrBadImport,
                          context + ": resolved import '" + import.name +
                              "' has no provider function definition");
                }
                const ModuleData& provider_module =
                    modules_[import.provider_module_index];
                if (import.provider_function >=
                    provider_module.module->functions.size()) {
                    raise(D37JIT::kErrBadImport,
                          context + ": resolved import '" + import.name +
                              "' refers to provider function " +
                              std::to_string(import.provider_function) +
                              " outside module " +
                              std::to_string(import.provider_module_index));
                }
                const FuncData& callee =
                    functions_[provider_module.function_base +
                               import.provider_function];
                if (ins.b != callee.param_count) {
                    raise(D37JIT::kErrCallArity,
                          context + ": CALL_EXT to '" + import.name +
                              "' passes " + std::to_string(ins.b) +
                              " argument(s) but the provider expects " +
                              std::to_string(callee.param_count));
                }
                require(static_cast<std::size_t>(ins.b));
                std::vector<SType> arguments(ins.b);
                for (std::uint32_t arg = ins.b; arg > 0; --arg) {
                    arguments[arg - 1] =
                        pop_value(stack, context + " CALL_EXT argument");
                }
                for (std::uint32_t arg = 0; arg < ins.b; ++arg) {
                    const SType& value = arguments[arg];
                    if (arg >= callee.param_types.size()) {
                        raise(D37JIT::kErrCallArity,
                              context + ": CALL_EXT argument type metadata is "
                                        "missing");
                    }
                    const SType& target = callee.param_types[arg];
                    if (target.kind == SType::Kind::Unknown) {
                        if (value.is_aggregate()) {
                            raise(D37JIT::kErrBadType,
                                  context + ": CALL_EXT passes an aggregate "
                                            "argument to a parameter whose "
                                            "type is not declared or recovered "
                                            "from the function body");
                        }
                        continue;
                    }
                    if (!value_assignable(target, value)) {
                        raise(D37JIT::kErrBadType,
                              context + ": CALL_EXT argument " +
                                  std::to_string(arg) + " is " +
                                  describe_type(value) +
                                  " but the provider parameter type is " +
                                  describe_type(target));
                    }
                }
                if (!callee.is_void) push_value(stack, callee.return_type);
                next_successor();
                return finish();
            }
            if (import.resolution !=
                backend::LoadedImportResolution::UnresolvedHost) {
                raise(D37JIT::kErrBadImport,
                      context + ": import '" + import.name +
                          "' was not resolved by the loader");
            }
            if (import.name != "host::print") {
                raise(D37JIT::kErrHostUnbound,
                      context + ": host import '" + import.name +
                          "' is not bound (stage 1 binds only host::print)");
            }
            if (ins.b != 1) {
                raise(D37JIT::kErrHostArgs,
                      context + ": host::print expects one argument but "
                                "CALL_EXT passes " + std::to_string(ins.b));
            }
            require(1);
            const SType value = pop_value(stack, context + " host::print");
            if (value.is_float()) {
                raise(D37JIT::kErrUnsupported,
                      context + ": host::print accepts only integer/bool "
                                "arguments in the JIT (float/double arguments "
                                "are rejected)");
            }
            if (!value.is_scalar()) {
                raise(D37JIT::kErrUnsupported,
                      context + ": host::print of a pointer/aggregate value is "
                                "not supported (integer/bool only)");
            }
            push_value(stack, SType::make_int(32, false));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::LOAD_FUNC: {
            const ModuleData& m = modules_[f.module];
            const backend::LoadedModule& mod = *m.module;
            if (ins.a >= mod.functions.size()) {
                raise(D37JIT::kErrBadFunction,
                      context + ": LOAD_FUNC refers to function " +
                          std::to_string(ins.a) + " outside the module");
            }
            const rcif::TypeRecord* value_record = mod.types.find(ins.b);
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
                // Mirrors the D37 VM's LOAD_FUNC check: only a Function record
                // or a Pointer(Function) record describes the loaded value.
                raise(D37JIT::kErrBadType,
                      context + ": LOAD_FUNC result type id " +
                          std::to_string(ins.b) +
                          " is not a Function or Pointer(Function) type");
            }
            SType type = value_type(f.module, ins.b, context + " LOAD_FUNC");
            if (!(type.is_function() || type.is_address())) {
                raise(D37JIT::kErrBadType,
                      context + ": LOAD_FUNC result type is " +
                          describe_type(type));
            }
            push_value(stack, type);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::CALL_INDIRECT: {
            // The instruction's `a` operand is the 0-based evaluation-stack
            // slot of the function value; `b` is the number of argument values
            // above it.  This is exactly the D37 backend/VM convention.
            std::size_t slot = 0;
            std::size_t function_index = stack.size();
            for (std::size_t i = 0; i < stack.size(); ++i) {
                if (slot == ins.a) {
                    function_index = i;
                    break;
                }
                slot += static_cast<std::size_t>(stack[i].slot_count());
            }
            if (function_index == stack.size()) {
                raise(D37JIT::kErrBadState,
                      context + ": CALL_INDIRECT function value slot " +
                          std::to_string(ins.a) +
                          " is not an evaluation-stack slot of the current "
                          "function");
            }
            if (stack[function_index].slot_count() != 1) {
                raise(D37JIT::kErrBadFunction,
                      context + ": CALL_INDIRECT function value occupies " +
                          std::to_string(stack[function_index].slot_count()) +
                          " slots; expected 1");
            }
            if (stack.size() - function_index - 1 != ins.b) {
                raise(D37JIT::kErrCallArity,
                      context + ": CALL_INDIRECT passes " +
                          std::to_string(ins.b) +
                          " argument value(s) but the stack holds " +
                          std::to_string(stack.size() - function_index - 1) +
                          " value(s) above the function value");
            }
            const SType& function_type = stack[function_index];
            if (!function_type.is_handle()) {
                raise(D37JIT::kErrBadType,
                      context + ": CALL_INDIRECT found a " +
                          describe_type(function_type) +
                          " value where a function value was expected");
            }
            FunctionSignature signature =
                function_signature_of(function_type, context + " CALL_INDIRECT");
            if (!signature.valid) {
                raise(D37JIT::kErrBadType,
                      context + ": CALL_INDIRECT function value type " +
                          describe_type(function_type) +
                          " has no function signature");
            }
            if (signature.param_types.size() != ins.b) {
                raise(D37JIT::kErrCallArity,
                      context + ": CALL_INDIRECT passes " +
                          std::to_string(ins.b) +
                          " argument(s) but the function signature expects " +
                          std::to_string(signature.param_types.size()));
            }
            for (std::uint32_t arg = 0; arg < ins.b; ++arg) {
                const SType& value = stack[function_index + 1 + arg];
                const SType& target = signature.param_types[arg];
                if (!value_assignable(target, value)) {
                    raise(D37JIT::kErrBadType,
                          context + ": CALL_INDIRECT argument " +
                              std::to_string(arg) + " is " +
                              describe_type(value) +
                              " but the function signature parameter type is " +
                              describe_type(target));
                }
            }
            stack.resize(function_index);
            if (!signature.is_void) {
                push_value(stack, signature.return_type);
            }
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::FIELD_ADDR: {
            require(1);
            const SType base = pop_value(stack, context + " FIELD_ADDR");
            if (!base.is_address()) {
                raise(D37JIT::kErrBadType,
                      context + ": FIELD_ADDR base is " + describe_type(base) +
                          ", not a pointer/reference");
            }
            const TypeMeta* owner = find_type_meta(f.module, ins.b);
            if (owner == nullptr || !owner->is_struct) {
                const Resolved resolved = resolve_type(f.module, ins.b);
                if (resolved.kind == Resolved::Kind::Unsupported) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": FIELD_ADDR owner type " +
                              std::to_string(ins.b) + ": " + resolved.reason);
                }
                raise(D37JIT::kErrBadType,
                      context + ": FIELD_ADDR owner type id " +
                          std::to_string(ins.b) +
                          " is not a struct/class type with a usable layout");
            }
            if (ins.a >= owner->field_offsets.size()) {
                raise(D37JIT::kErrBadType,
                      context + ": FIELD_ADDR field " + std::to_string(ins.a) +
                          " is outside type id " + std::to_string(ins.b) +
                          "'s " + std::to_string(owner->field_offsets.size()) +
                          " fields");
            }
            SType field = value_type(
                f.module, owner->field_type_ids[ins.a],
                context + " FIELD_ADDR field type");
            push_value(stack, SType::make_address(field));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::ELEM_ADDR: {
            require(2);
            const SType index = pop_value(stack, context + " ELEM_ADDR");
            const SType base = pop_value(stack, context + " ELEM_ADDR");
            if (!base.is_address()) {
                raise(D37JIT::kErrBadType,
                      context + ": ELEM_ADDR base is " + describe_type(base) +
                          ", not a pointer/reference");
            }
            if (!index.is_int()) {
                raise(D37JIT::kErrBadType,
                      context + ": ELEM_ADDR index is " + describe_type(index) +
                          ", not an integer");
            }
            SType element = value_type(f.module, ins.b,
                                       context + " ELEM_ADDR element type");
            if (element.byte_size() > 0xFFFFFFFFull) {
                raise(D37JIT::kErrBadType,
                      context + ": ELEM_ADDR element type is larger than the "
                                "address encoding limit");
            }
            push_value(stack, SType::make_address(element));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::LOAD_FIELD:
        case fmt::RCSOpcode::STORE_FIELD:
        case fmt::RCSOpcode::LOAD_ELEM:
        case fmt::RCSOpcode::STORE_ELEM: {
            const char* name = fmt::rcs_opcode_name(opcode);
            raise(D37JIT::kErrUnsupported,
                  context + ": " + (name != nullptr ? name : "unknown opcode") +
                      " is not emitted by the D17/D37 lowering (only the "
                      "FIELD_ADDR/ELEM_ADDR + LOAD_IND/STORE_IND forms are) "
                      "and is not supported by the stage-2B JIT");
        }

        case fmt::RCSOpcode::NEW_OBJECT: {
            SType object =
                value_type(f.module, ins.a, context + " NEW_OBJECT object");
            push_value(stack, SType::make_address(object));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::NEW_ARRAY: {
            require(1);
            const SType count = pop_value(stack, context + " NEW_ARRAY count");
            if (!count.is_int()) {
                raise(D37JIT::kErrBadType,
                      context + ": NEW_ARRAY element count is " +
                          describe_type(count) + ", not an integer");
            }
            SType element = value_type(f.module, ins.a,
                                       context + " NEW_ARRAY element");
            push_value(stack, SType::make_address(element));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::DELETE: {
            require(1);
            const SType operand = pop_value(stack, context + " DELETE");
            if (!operand.is_address()) {
                raise(D37JIT::kErrBadType,
                      context + ": DELETE operand is " +
                          describe_type(operand) +
                          ", not a heap object pointer");
            }
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::ARRAY_LENGTH: {
            require(1);
            const SType operand = pop_value(stack, context + " ARRAY_LENGTH");
            if (!operand.is_address()) {
                raise(D37JIT::kErrBadType,
                      context + ": ARRAY_LENGTH operand is " +
                          describe_type(operand) +
                          ", not a heap object pointer");
            }
            push_value(stack, SType::make_int(64, false));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::CALL_METHOD:
        case fmt::RCSOpcode::CALL_VIRTUAL:
        case fmt::RCSOpcode::TEMP_ADDR:
        case fmt::RCSOpcode::LOAD_STATIC:
        case fmt::RCSOpcode::STORE_STATIC:
        case fmt::RCSOpcode::STATIC_ADDR:
        case fmt::RCSOpcode::STATIC_GUARD:
        case fmt::RCSOpcode::STATIC_DONE:
        case fmt::RCSOpcode::STATIC_FAIL:
        case fmt::RCSOpcode::COPY:
        case fmt::RCSOpcode::MOVE:
        case fmt::RCSOpcode::DESTROY:
        case fmt::RCSOpcode::CHECK_NULL:
        case fmt::RCSOpcode::SIZE_OF: {
            const char* name = fmt::rcs_opcode_name(opcode);
            raise(D37JIT::kErrUnsupported,
                  context + ": " + (name != nullptr ? name : "unknown opcode") +
                      " is not part of the stage-2B JIT (stage 2C feature)");
        }
        }

        const char* name = fmt::rcs_opcode_name(opcode);
        raise(D37JIT::kErrUnsupported,
              context + ": " +
                  (name != nullptr ? std::string(name)
                                   : "unknown opcode " +
                                         std::to_string(
                                             fmt::rcs_opcode(ins))));
    }

    SType global_types(std::uint32_t module_index, std::uint32_t global_index) {
        return out_.global_types[module_global_base_[module_index] + global_index];
    }

    std::uint64_t stack_slots(const std::vector<SType>& stack) const {
        std::uint64_t slots = 0;
        for (const SType& type : stack) slots += type.slot_count();
        return slots;
    }

    void analyze_functions() {
        for (FuncData& f : functions_) {
            const backend::LoadedFunction& def = *f.def;
            const std::size_t n = def.code.size();
            if (n == 0) {
                raise(D37JIT::kErrBadState,
                      function_context(f) +
                          ": function has no instructions and cannot terminate");
            }
            f.reachable.assign(n, 0);
            f.stack_before.assign(n, {});
            f.max_stack = 0;
            std::vector<std::size_t> work;
            f.reachable[0] = 1;
            f.stack_before[0].clear();
            work.push_back(0);
            std::size_t head = 0;
            auto record_slots = [&](std::uint64_t slots) {
                if (slots > 0xFFFFFFFFull) {
                    raise(D37JIT::kErrStackOverflow,
                          function_context(f) +
                              ": evaluation stack size overflows the 32-bit "
                              "slot count");
                }
                if (slots > f.max_stack) {
                    f.max_stack = static_cast<std::uint32_t>(slots);
                }
            };
            while (head < work.size()) {
                const std::size_t idx = work[head++];
                const std::vector<SType>& input = f.stack_before[idx];
                record_slots(stack_slots(input));
                SimResult result = simulate(f, idx);
                record_slots(stack_slots(result.out));
                for (std::size_t successor : result.successors) {
                    if (successor >= n) {
                        raise(D37JIT::kErrBadState,
                              function_context(f) +
                                  ": internal successor outside the function");
                    }
                    if (!f.reachable[successor]) {
                        f.reachable[successor] = 1;
                        f.stack_before[successor] = result.out;
                        work.push_back(successor);
                    } else if (f.stack_before[successor].size() !=
                               result.out.size()) {
                        raise(D37JIT::kErrBadType,
                              function_context(f) + " instruction " +
                                  std::to_string(successor) +
                                  ": branch merge stack depth differs (" +
                                  std::to_string(f.stack_before[successor].size()) +
                                  " vs " + std::to_string(result.out.size()) +
                                  ")");
                    } else {
                        for (std::size_t s = 0; s < result.out.size(); ++s) {
                            if (!same_type(f.stack_before[successor][s],
                                           result.out[s])) {
                                raise(D37JIT::kErrBadType,
                                      function_context(f) + " instruction " +
                                          std::to_string(successor) +
                                          ": branch merge type differs at stack "
                                          "slot " + std::to_string(s) + " (" +
                                          describe_type(
                                              f.stack_before[successor][s]) +
                                          " vs " + describe_type(result.out[s]) +
                                          ")");
                            }
                        }
                    }
                }
            }
            for (std::size_t i = 0; i < n; ++i) {
                if (!f.reachable[i]) {
                    raise(D37JIT::kErrBadState,
                          function_context(f) + " instruction " +
                              std::to_string(i) +
                              ": unreachable instructions are not compiled by the "
                              "stage-1 JIT");
                }
            }
            if (f.max_stack > kMaxStackSlotsPerFunction) {
                raise(D37JIT::kErrStackOverflow,
                      function_context(f) + " requires " +
                          std::to_string(f.max_stack) +
                          " evaluation-stack slots (stage-1 JIT limit " +
                          std::to_string(kMaxStackSlotsPerFunction) + ")");
            }
            if (f.max_stack > def.max_stack) {
                raise(D37JIT::kErrBadState,
                      function_context(f) + " needs stack depth " +
                          std::to_string(f.max_stack) +
                          " but its header declares max_stack " +
                          std::to_string(def.max_stack));
            }
        }
    }

    void build_function_meta() {
        out_.functions.resize(functions_.size());
        for (std::size_t i = 0; i < functions_.size(); ++i) {
            const FuncData& f = functions_[i];
            FunctionMeta& meta = out_.functions[i];
            meta.module_index = f.module;
            meta.function_index = f.index;
            meta.is_void = f.is_void;
            meta.return_type = f.return_type;
            meta.parameter_count = f.param_count;
            meta.parameter_types = f.param_types;
            meta.local_types = f.local_types;
            meta.local_addressed = f.local_addressed;
        }
    }

    // ---- code generation ----

    struct Fixup {
        std::uint32_t position = 0;
        int label = 0;
    };

    void generate_functions() {
        for (FuncData& f : functions_) generate_function(f);
    }

    void generate_function(FuncData& f) {
        const backend::LoadedFunction& def = *f.def;
        const std::size_t n = def.code.size();
        const std::uint32_t max_locals = f.max_locals;
        const std::uint32_t max_stack = f.max_stack;
        const std::uint32_t frame_size = frame_bytes(max_locals, max_stack);

        Assembler a;
        std::vector<std::int64_t> label_offset;
        std::vector<Fixup> fixups;
        std::vector<FunctionRelocation> local_relocations;

        auto new_label = [&]() {
            label_offset.push_back(-1);
            return static_cast<int>(label_offset.size()) - 1;
        };
        auto bind = [&](int label) {
            label_offset[static_cast<std::size_t>(label)] =
                static_cast<std::int64_t>(a.size());
        };
        auto jmp_label = [&](int label) {
            a.u8(0xE9);
            fixups.push_back(Fixup{static_cast<std::uint32_t>(a.size()), label});
            a.u32(0);
        };
        auto jcc_label = [&](std::uint8_t cc, int label) {
            a.u8(0x0F);
            a.u8(static_cast<std::uint8_t>(0x80 + (cc & 0x0F)));
            fixups.push_back(Fixup{static_cast<std::uint32_t>(a.size()), label});
            a.u32(0);
        };

        std::vector<int> instruction_labels(n);
        for (std::size_t i = 0; i < n; ++i) {
            instruction_labels[i] = new_label();
        }
        const int epilogue_label = new_label();
        const int bail_label = new_label();
        const int step_stub = new_label();
        const int depth_stub = new_label();
        const int stack_stub = new_label();
        const int arity_stub = new_label();
        const int div_zero_stub = new_label();
        const int overflow_stub = new_label();
        const int shift_stub = new_label();
        const int float_to_int_stub = new_label();
        const int no_return_stub = new_label();

        const std::string context = function_context(f);
        const int arity_trap = add_trap(
            D37JIT::kErrCallArity,
            context + " called with the wrong number of arguments");
        const int div_zero_trap =
            add_trap(D37JIT::kErrDivZero, context + ": division by zero");
        const int overflow_trap =
            add_trap(D37JIT::kErrOverflow, context + ": integer division overflow");
        const int shift_trap =
            add_trap(D37JIT::kErrShift, context + ": shift count out of range");
        const int float_to_int_trap = add_trap(
            D37JIT::kErrFloatToInt,
            context + ": float-to-integer conversion is out of range");
        const int no_return_trap = add_trap(
            D37JIT::kErrNoReturn,
            context + ": function ended without returning a value");

        const std::int32_t steps_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, steps));
        const std::int32_t depth_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, depth));
        const std::int32_t stop_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, stop));
        const std::int32_t exit_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, exit_code));
        const std::int32_t global_data_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, global_data));
        const std::int32_t stack_limit_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, stack_limit));

        // Frame layout: [rbp-8] saved RBX, three header slots (retbuf,
        // FrameRecord*, epilogue scratch), then the evaluation stack slots.
        // The local value area is replaced by runtime cells referenced through
        // the FrameRecord.  Header slot 0 (retbuf) is the 4th ABI argument.
        const std::uint32_t header_slots = 3;
        auto header_disp = [&](std::uint32_t header) {
            return static_cast<std::int32_t>(16 + header * 8);
        };
        // The max_locals * 8 reservation is kept as native-stack budget for
        // the old frame layout; local values themselves live in runtime cells,
        // but this keeps the documented hostile-frame guard intact.
        auto stack_disp = [&](std::uint32_t slot) {
            return static_cast<std::int32_t>(
                16 + header_slots * 8 + max_locals * 8 +
                (max_stack - 1 - slot) * 8);
        };

        auto emit_trap_stub = [&](int trap_index) {
            a.mov_r64_r64(kAbiArg1, RBX);
            a.mov_r32_imm32(kAbiArg2, static_cast<std::uint32_t>(trap_index));
            a.mov_r64_imm64(
                RAX, static_cast<std::uint64_t>(
                         reinterpret_cast<std::uintptr_t>(&rc_d37jit_trap)));
            a.call_r64(RAX);
            jmp_label(bail_label);
        };
        auto emit_helper_stub = [&](void (*helper)(JitRuntime*)) {
            a.mov_r64_r64(kAbiArg1, RBX);
            a.mov_r64_imm64(RAX, static_cast<std::uint64_t>(
                                     reinterpret_cast<std::uintptr_t>(helper)));
            a.call_r64(RAX);
            jmp_label(bail_label);
        };

        // ---- prologue ----
        a.push(RBP);
        a.mov_r64_r64(RBP, RSP);
        a.push(RBX);
        a.sub_r64_imm32(RSP, static_cast<std::int32_t>(frame_size));
        a.mov_r64_r64(RBX, kAbiArg1);
        // Initialize the header slots so a trap before frame allocation can
        // still reach the epilogue safely.
        a.xor_r32_r32(RAX, RAX);
        a.mov_mem_r64(RBP, -header_disp(1), RAX);  // FrameRecord*
        a.mov_mem_r64(RBP, -header_disp(2), RAX);  // epilogue scratch
        a.inc_mem(RBX, depth_off);
        a.cmp_mem_imm32(RBX, depth_off,
                        static_cast<std::int32_t>(D37JIT::kMaxCallDepth));
        int label_ok = new_label();
        jcc_label(0x86, label_ok);  // jbe
        jmp_label(depth_stub);
        bind(label_ok);
        a.cmp_r64_mem(RSP, RBX, stack_limit_off);
        label_ok = new_label();
        jcc_label(0x83, label_ok);  // jae
        jmp_label(stack_stub);
        bind(label_ok);
        // Save the caller-provided aggregate-return buffer before the argument
        // registers are reused for the runtime enter helper.
        a.mov_mem_r64(RBP, -header_disp(0), kAbiArg4);
        a.cmp_r64_imm32(kAbiArg3, static_cast<std::int32_t>(f.param_count));
        label_ok = new_label();
        jcc_label(0x84, label_ok);  // je
        jmp_label(arity_stub);
        bind(label_ok);
        if (max_locals != 0) {
            // enter(rt, flat_function, argv, argc)
            a.mov_r64_r64(kAbiArg4, kAbiArg3);
            a.mov_r64_r64(kAbiArg3, kAbiArg2);
            a.mov_r32_imm32(kAbiArg2, f.flat);
            a.mov_r64_r64(kAbiArg1, RBX);
            a.mov_r64_imm64(
                RAX, static_cast<std::uint64_t>(
                         reinterpret_cast<std::uintptr_t>(&rc_d37jit_enter)));
            a.call_r64(RAX);
            a.test_r64_r64(RAX, RAX);
            label_ok = new_label();
            jcc_label(0x85, label_ok);  // jne
            jmp_label(bail_label);
            bind(label_ok);
            a.mov_mem_r64(RBP, -header_disp(1), RAX);
        }

        const ModuleData& module = modules_[f.module];
        const backend::LoadedModule& mod = *module.module;
        const std::uint32_t global_base = module_global_base_[f.module];

        auto load_slot = [&](std::uint32_t slot) {
            a.mov_r64_mem(RAX, RBP, -stack_disp(slot));
        };
        auto store_slot = [&](std::uint32_t slot) {
            a.mov_mem_r64(RBP, -stack_disp(slot), RAX);
        };
        auto load_slot_reg = [&](int reg, std::uint32_t slot) {
            a.mov_r64_mem(reg, RBP, -stack_disp(slot));
        };
        auto store_slot_reg = [&](std::uint32_t slot, int reg) {
            a.mov_mem_r64(RBP, -stack_disp(slot), reg);
        };
        // Load the local cell data pointer for `slot` into `reg`.
        auto local_ptr = [&](int reg, std::uint32_t slot) {
            a.mov_r64_mem(reg, RBP, -header_disp(1));
            a.mov_r64_mem(reg, reg, 0);
            a.mov_r64_mem(reg, reg, static_cast<std::int32_t>(slot * 8));
        };
        // Load the global cell data pointer for the flat global `index`.
        auto global_ptr = [&](int reg, std::uint32_t index) {
            a.mov_r64_mem(reg, RBX, global_data_off);
            a.mov_r64_mem(reg, reg, static_cast<std::int32_t>(index * 8));
        };
        auto emit_copy = [&](std::uint64_t size) {
            a.mov_r64_imm64(kAbiArg3, size);
            a.mov_r64_imm64(
                RAX, static_cast<std::uint64_t>(
                         reinterpret_cast<std::uintptr_t>(&rc_d37jit_copy)));
            a.call_r64(RAX);
        };
        auto emit_zero = [&](std::uint64_t size) {
            a.mov_r64_imm64(kAbiArg2, size);
            a.mov_r64_imm64(
                RAX, static_cast<std::uint64_t>(
                         reinterpret_cast<std::uintptr_t>(&rc_d37jit_zero)));
            a.call_r64(RAX);
        };
        auto stack_slot_address = [&](int reg, std::uint32_t slot) {
            a.lea_rbp(reg, -stack_disp(slot));
        };

        // Convert the canonical scalar value in RAX from `source` to `target`
        // exactly as the D37 VM's convert_scalar() does.  RAX holds the
        // canonical 8-byte slot form (double bits for float/double, normalized
        // integer bits otherwise).  CRITICAL: the float-to-integer range check
        // matches the VM (finite and -2^63 <= x < 2^63) and traps with
        // E_RUNTIME_FLOAT_TO_INT instead of using undefined cvttsd2si output.
        auto convert_rax = [&](const SType& source, const SType& target) {
            const bool source_float = source.is_float();
            switch (target.kind) {
            case SType::Kind::Bool:
                if (source_float) {
                    // double != 0.0: clear the sign bit and test the rest, so
                    // -0.0 is false and NaN is true like the VM.
                    a.mov_r64_imm64(RDX, 0x7FFFFFFFFFFFFFFFull);
                    a.and_r64_r64(RAX, RDX);
                }
                a.test_r64_r64(RAX, RAX);
                a.setcc_r8(0x95, RAX);  // setne
                a.movzx_r32_r8(RAX, RAX);
                return;
            case SType::Kind::Int:
                if (source_float) {
                    // M10: range-check against the target integer type, not
                    // just int64. NaN, infinity, signed overflow, unsigned
                    // negatives and unsigned values >= 2^width all trap.
                    const unsigned width = target.width == 0 ? 64u : target.width;
                    double lower = 0.0;
                    double upper = 0.0;
                    if (target.is_unsigned) {
                        lower = 0.0;
                        upper = std::ldexp(1.0, static_cast<int>(width));
                    } else {
                        upper = std::ldexp(1.0, static_cast<int>(width - 1));
                        lower = -upper;
                    }
                    a.movq_xmm_r64(XMM0, RAX);
                    a.ucomisd(XMM0, XMM0);
                    jcc_label(0x8A, float_to_int_stub);  // jp: NaN
                    a.mov_r64_imm64(RDX, double_to_bits(upper));
                    a.movq_xmm_r64(XMM1, RDX);
                    a.ucomisd(XMM0, XMM1);  // value vs upper
                    jcc_label(0x83, float_to_int_stub);  // jae: >= upper
                    a.mov_r64_imm64(RDX, double_to_bits(lower));
                    a.movq_xmm_r64(XMM1, RDX);
                    a.ucomisd(XMM0, XMM1);  // value vs lower
                    jcc_label(0x82, float_to_int_stub);  // jb: < lower
                    if (target.is_unsigned && width >= 64) {
                        // cvttsd2si cannot represent [2^63, 2^64). Split the
                        // range at 2^63 and re-add the high bit after
                        // converting the low half.
                        const int high_label = new_label();
                        const int done_label = new_label();
                        a.mov_r64_imm64(RDX, 0x43E0000000000000ull);  // 2^63
                        a.movq_xmm_r64(XMM1, RDX);
                        a.ucomisd(XMM0, XMM1);
                        jcc_label(0x83, high_label);  // jae: >= 2^63
                        a.cvttsd2si_r64(RAX, XMM0);
                        jmp_label(done_label);
                        bind(high_label);
                        a.subsd(XMM0, XMM1);
                        a.cvttsd2si_r64(RAX, XMM0);
                        a.mov_r64_imm64(RDX, 0x8000000000000000ull);
                        a.add_r64_r64(RAX, RDX);
                        bind(done_label);
                    } else {
                        a.cvttsd2si_r64(RAX, XMM0);
                    }
                }
                a.normalize_reg(RAX, target);
                return;
            case SType::Kind::Float:
            case SType::Kind::Double: {
                if (source.kind == SType::Kind::Bool) {
                    a.cvtsi2sd_r64(XMM0, RAX);
                } else if (source.kind == SType::Kind::Int) {
                    const unsigned width =
                        source.width == 0 ? 64u : source.width;
                    if (source.is_unsigned && width >= 64) {
                        // M11: unsigned long values above INT64_MAX must stay
                        // positive. cvtsi2sd is signed, so convert the top bit
                        // separately: (x >> 1 | x & 1) * 2 keeps round-to-
                        // nearest semantics and fits in int64.
                        const int high_label = new_label();
                        const int done_label = new_label();
                        a.test_r64_r64(RAX, RAX);
                        jcc_label(0x88, high_label);  // js: bit 63 set
                        a.cvtsi2sd_r64(XMM0, RAX);
                        jmp_label(done_label);
                        bind(high_label);
                        a.mov_r64_r64(RDX, RAX);
                        a.mov_r32_imm32(RCX, 1);
                        a.shr_r64_cl(RDX);
                        a.and_r64_imm32(RAX, 1);
                        a.or_r64_r64(RDX, RAX);
                        a.cvtsi2sd_r64(XMM0, RDX);
                        a.addsd(XMM0, XMM0);
                        bind(done_label);
                    } else {
                        a.cvtsi2sd_r64(XMM0, RAX);
                    }
                } else {
                    a.movq_xmm_r64(XMM0, RAX);
                }
                if (target.kind == SType::Kind::Float) {
                    a.cvtsd2ss(XMM0, XMM0);
                    a.cvtss2sd(XMM0, XMM0);
                }
                a.movq_r64_xmm(RAX, XMM0);
                return;
            }
            default:
                return;
            }
        };

        for (std::size_t idx = 0; idx < n; ++idx) {
            bind(instruction_labels[idx]);
            const fmt::RCSInstr& ins = def.code[idx];
            const fmt::RCSOpcode opcode =
                static_cast<fmt::RCSOpcode>(fmt::rcs_opcode(ins));
            const std::uint8_t flags = fmt::rcs_flags(ins);
            const std::vector<SType>& in = f.stack_before[idx];
            std::vector<std::uint32_t> slot_start(in.size() + 1, 0);
            for (std::size_t value = 0; value < in.size(); ++value) {
                slot_start[value + 1] = slot_start[value] +
                    static_cast<std::uint32_t>(in[value].slot_count());
            }
            const std::uint32_t depth = slot_start.back();

            // Per-instruction step accounting: ++steps; if (steps > max) trap.
            a.add_mem_imm8(RBX, steps_off, 1);
            a.cmp_mem_imm32(RBX, steps_off,
                            static_cast<std::int32_t>(D37JIT::kMaxSteps));
            jcc_label(0x87, step_stub);  // ja

            auto scalar = [&](std::uint64_t type_id, const char* what) {
                return scalar_type(f.module, type_id,
                                   context + " instruction " +
                                       std::to_string(idx) + " " + what);
            };
            auto common_of_top = [&]() {
                const std::vector<SType>& in = f.stack_before[idx];
                return common_numeric(in[in.size() - 2], in[in.size() - 1]);
            };

            switch (opcode) {
            case fmt::RCSOpcode::NOP:
                break;

            case fmt::RCSOpcode::PUSH_NULL: {
                SType type = value_type(
                    f.module, ins.b,
                    context + " instruction " + std::to_string(idx) +
                        " PUSH_NULL");
                if (type.is_aggregate()) {
                    stack_slot_address(kAbiArg1, depth);
                    emit_zero(type.aggregate_size);
                } else {
                    a.xor_r32_r32(RAX, RAX);
                    store_slot(depth);
                }
                break;
            }

            case fmt::RCSOpcode::PUSH_CONST: {
                const rcif::Constant& constant =
                    mod.constants.constants[static_cast<std::size_t>(ins.a)];
                if (constant.kind == rcif::ConstKind::Null) {
                    SType type = value_type(
                        f.module, ins.b,
                        context + " instruction " + std::to_string(idx) +
                            " PUSH_CONST");
                    if (type.is_aggregate()) {
                        stack_slot_address(kAbiArg1, depth);
                        emit_zero(type.aggregate_size);
                    } else {
                        a.xor_r32_r32(RAX, RAX);
                        store_slot(depth);
                    }
                    break;
                }
                SType type = scalar(
                    ins.b, "PUSH_CONST");
                const std::uint64_t bits = constant_bits_for(
                    f.module, constant, type,
                    context + " instruction " + std::to_string(idx) +
                        " PUSH_CONST");
                a.mov_r64_imm64(RAX, bits);
                store_slot(depth);
                break;
            }

            case fmt::RCSOpcode::LOAD_LOCAL: {
                SType type = value_type(
                    f.module, ins.b,
                    context + " instruction " + std::to_string(idx) +
                        " LOAD_LOCAL");
                local_ptr(RDX, ins.a);
                if (type.is_aggregate()) {
                    stack_slot_address(kAbiArg1, depth);
                    a.mov_r64_r64(kAbiArg2, RDX);
                    emit_copy(type.aggregate_size);
                } else {
                    a.load_packed(RDX, 0, type);
                    store_slot(depth);
                }
                break;
            }

            case fmt::RCSOpcode::STORE_LOCAL: {
                SType type = value_type(
                    f.module, ins.b,
                    context + " instruction " + std::to_string(idx) +
                        " STORE_LOCAL");
                const SType source = f.stack_before[idx].back();
                const std::uint32_t source_slot = slot_start[in.size() - 1];
                if (type.is_aggregate()) {
                    local_ptr(kAbiArg1, ins.a);
                    stack_slot_address(kAbiArg2, source_slot);
                    emit_copy(type.aggregate_size);
                } else if (type.is_address()) {
                    load_slot(source_slot);
                    local_ptr(RDX, ins.a);
                    a.mov_mem_r64(RDX, 0, RAX);
                } else {
                    load_slot(source_slot);
                    convert_rax(source, type);
                    local_ptr(RDX, ins.a);
                    a.store_packed(RDX, 0, type);
                }
                break;
            }

            case fmt::RCSOpcode::LOAD_GLOBAL: {
                SType type = value_type(
                    f.module, ins.b,
                    context + " instruction " + std::to_string(idx) +
                        " LOAD_GLOBAL");
                global_ptr(RDX, global_base + ins.a);
                if (type.is_aggregate()) {
                    stack_slot_address(kAbiArg1, depth);
                    a.mov_r64_r64(kAbiArg2, RDX);
                    emit_copy(type.aggregate_size);
                } else {
                    a.load_packed(RDX, 0, type);
                    store_slot(depth);
                }
                break;
            }

            case fmt::RCSOpcode::STORE_GLOBAL: {
                SType type = value_type(
                    f.module, ins.b,
                    context + " instruction " + std::to_string(idx) +
                        " STORE_GLOBAL");
                const SType source = f.stack_before[idx].back();
                const std::uint32_t source_slot = slot_start[in.size() - 1];
                if (type.is_aggregate()) {
                    global_ptr(kAbiArg1, global_base + ins.a);
                    stack_slot_address(kAbiArg2, source_slot);
                    emit_copy(type.aggregate_size);
                } else if (type.is_address()) {
                    load_slot(source_slot);
                    global_ptr(RDX, global_base + ins.a);
                    a.mov_mem_r64(RDX, 0, RAX);
                } else {
                    load_slot(source_slot);
                    convert_rax(source, type);
                    global_ptr(RDX, global_base + ins.a);
                    a.store_packed(RDX, 0, type);
                }
                break;
            }

            case fmt::RCSOpcode::DUP: {
                if (in.empty()) break;  // analysis already rejected underflow
                const SType& top = in.back();
                const std::uint32_t source_slot = slot_start[in.size() - 1];
                if (top.is_aggregate()) {
                    stack_slot_address(kAbiArg1, depth);
                    stack_slot_address(kAbiArg2, source_slot);
                    emit_copy(top.aggregate_size);
                } else {
                    load_slot(source_slot);
                    store_slot(depth);
                }
                break;
            }

            case fmt::RCSOpcode::POP:
                break;

            case fmt::RCSOpcode::SWAP:
                load_slot(depth - 1);
                load_slot_reg(RCX, depth - 2);
                store_slot_reg(depth - 1, RCX);
                store_slot(depth - 2);
                break;

            case fmt::RCSOpcode::ADD:
            case fmt::RCSOpcode::SUB:
            case fmt::RCSOpcode::MUL:
            case fmt::RCSOpcode::DIV:
            case fmt::RCSOpcode::MOD: {
                const std::vector<SType>& in = f.stack_before[idx];
                const SType lhs_type = in[in.size() - 2];
                const SType rhs_type = in[in.size() - 1];
                // RC-EXP-04: pointer arithmetic. Handles are cell-id/offset
                // encoded, so adding n*stride to the 64-bit handle adjusts the
                // low offset field; p-q subtracts the handles and divides by
                // the element stride to produce the signed long difference.
                if ((opcode == fmt::RCSOpcode::ADD ||
                     opcode == fmt::RCSOpcode::SUB) &&
                    (lhs_type.is_address() || rhs_type.is_address())) {
                    std::string why;
                    const bool lhs_pointer = lhs_type.is_address();
                    const bool rhs_pointer = rhs_type.is_address();
                    if (opcode == fmt::RCSOpcode::ADD) {
                        const SType& pointer_type =
                            lhs_pointer ? lhs_type : rhs_type;
                        std::uint64_t stride = 0;
                        if (!pointer_element_stride(pointer_type, stride,
                                                    why)) {
                            raise(D37JIT::kErrUnsupported,
                                  context + ": " + why);
                        }
                        const std::uint32_t pointer_slot =
                            lhs_pointer ? depth - 2 : depth - 1;
                        const std::uint32_t index_slot =
                            lhs_pointer ? depth - 1 : depth - 2;
                        load_slot(pointer_slot);
                        load_slot_reg(RCX, index_slot);
                        a.mov_r64_imm64(RDX, stride);
                        a.imul_r64_r64(RCX, RDX);
                        a.add_r64_r64(RAX, RCX);
                        store_slot(depth - 2);
                        break;
                    }
                    if (lhs_pointer && !rhs_pointer) {
                        std::uint64_t stride = 0;
                        if (!pointer_element_stride(lhs_type, stride, why)) {
                            raise(D37JIT::kErrUnsupported,
                                  context + ": " + why);
                        }
                        load_slot(depth - 2);
                        load_slot_reg(RCX, depth - 1);
                        a.mov_r64_imm64(RDX, stride);
                        a.imul_r64_r64(RCX, RDX);
                        a.sub_r64_r64(RAX, RCX);
                        store_slot(depth - 2);
                        break;
                    }
                    if (!lhs_pointer || !rhs_pointer) {
                        raise(D37JIT::kErrBadType,
                              context + ": pointer subtraction requires a "
                                        "pointer minus an integer or two "
                                        "similar object pointers");
                    }
                    std::uint64_t left_stride = 0;
                    std::uint64_t right_stride = 0;
                    if (!pointer_element_stride(lhs_type, left_stride, why) ||
                        !pointer_element_stride(rhs_type, right_stride, why)) {
                        raise(D37JIT::kErrUnsupported, context + ": " + why);
                    }
                    if (left_stride != right_stride) {
                        raise(D37JIT::kErrBadType,
                              context + ": pointer difference requires similar "
                                        "pointee types with the same element "
                                        "stride");
                    }
                    load_slot(depth - 2);
                    load_slot_reg(RCX, depth - 1);
                    a.sub_r64_r64(RAX, RCX);
                    a.cqo();
                    a.mov_r64_imm64(RCX, left_stride);
                    a.idiv_r64(RCX);
                    store_slot(depth - 2);
                    break;
                }
                const SType common = common_numeric(lhs_type, rhs_type);
                if (common.is_float()) {
                    // Analysis rejects floating MOD.  Arithmetic is performed
                    // in double precision like the VM (the VM widens both
                    // operands to the common floating type, computes in
                    // double, then rounds an F32 result back to a float).
                    load_slot(depth - 2);
                    convert_rax(lhs_type, common);
                    a.movq_xmm_r64(XMM2, RAX);
                    load_slot_reg(RAX, depth - 1);
                    convert_rax(rhs_type, common);
                    a.movq_xmm_r64(XMM1, RAX);
                    if (opcode == fmt::RCSOpcode::ADD) {
                        a.addsd(XMM2, XMM1);
                    } else if (opcode == fmt::RCSOpcode::SUB) {
                        a.subsd(XMM2, XMM1);
                    } else if (opcode == fmt::RCSOpcode::MUL) {
                        a.mulsd(XMM2, XMM1);
                    } else {
                        a.divsd(XMM2, XMM1);
                    }
                    if (common.kind == SType::Kind::Float) {
                        a.cvtsd2ss(XMM2, XMM2);
                        a.cvtss2sd(XMM2, XMM2);
                    }
                    a.movq_r64_xmm(RAX, XMM2);
                    store_slot(depth - 2);
                    break;
                }
                load_slot(depth - 2);
                a.normalize_reg(RAX, common);
                load_slot_reg(RCX, depth - 1);
                a.normalize_reg(RCX, common);
                if (opcode == fmt::RCSOpcode::ADD) {
                    a.add_r64_r64(RAX, RCX);
                } else if (opcode == fmt::RCSOpcode::SUB) {
                    a.sub_r64_r64(RAX, RCX);
                } else if (opcode == fmt::RCSOpcode::MUL) {
                    a.imul_r64_r64(RAX, RCX);
                } else {
                    a.test_r64_r64(RCX, RCX);
                    jcc_label(0x84, div_zero_stub);  // je
                    if ((flags & fmt::kRcsFlagSigned) != 0) {
                        a.cmp_r64_imm32(RCX, -1);
                        int do_div = new_label();
                        jcc_label(0x85, do_div);  // jne
                        a.mov_r64_imm64(
                            RDX,
                            static_cast<std::uint64_t>(
                                signed_minimum(common.width)));
                        a.cmp_r64_r64(RAX, RDX);
                        jcc_label(0x84, overflow_stub);  // je
                        bind(do_div);
                        a.cqo();
                        a.idiv_r64(RCX);
                    } else {
                        a.xor_r32_r32(RDX, RDX);
                        a.div_r64(RCX);
                    }
                    if (opcode == fmt::RCSOpcode::MOD) a.mov_r64_r64(RAX, RDX);
                }
                a.normalize_reg(RAX, common);
                store_slot(depth - 2);
                break;
            }

            case fmt::RCSOpcode::NEG: {
                const SType type = f.stack_before[idx].back();
                load_slot(depth - 1);
                if (type.is_float()) {
                    // IEEE negation flips the sign bit (including NaN and
                    // zero).  The VM then re-rounds an F32 result.
                    a.mov_r64_imm64(RDX, 0x8000000000000000ull);
                    a.xor_r64_r64(RAX, RDX);
                    if (type.kind == SType::Kind::Float) {
                        a.movq_xmm_r64(XMM0, RAX);
                        a.cvtsd2ss(XMM0, XMM0);
                        a.cvtss2sd(XMM0, XMM0);
                        a.movq_r64_xmm(RAX, XMM0);
                    }
                } else {
                    a.neg_r64(RAX);
                    a.normalize_reg(RAX, type);
                }
                store_slot(depth - 1);
                break;
            }

            case fmt::RCSOpcode::BAND:
            case fmt::RCSOpcode::BOR:
            case fmt::RCSOpcode::BXOR: {
                const SType common = common_of_top();
                load_slot(depth - 2);
                a.normalize_reg(RAX, common);
                load_slot_reg(RCX, depth - 1);
                a.normalize_reg(RCX, common);
                if (opcode == fmt::RCSOpcode::BAND) {
                    a.and_r64_r64(RAX, RCX);
                } else if (opcode == fmt::RCSOpcode::BOR) {
                    a.or_r64_r64(RAX, RCX);
                } else {
                    a.xor_r64_r64(RAX, RCX);
                }
                a.normalize_reg(RAX, common);
                store_slot(depth - 2);
                break;
            }

            case fmt::RCSOpcode::BNOT: {
                const SType type = f.stack_before[idx].back();
                load_slot(depth - 1);
                a.not_r64(RAX);
                a.normalize_reg(RAX, type);
                store_slot(depth - 1);
                break;
            }

            case fmt::RCSOpcode::SHL:
            case fmt::RCSOpcode::SHR:
            case fmt::RCSOpcode::USHR: {
                const SType common = common_of_top();
                load_slot(depth - 2);
                a.normalize_reg(RAX, common);
                load_slot_reg(RCX, depth - 1);
                a.normalize_reg(RCX, common);
                if (common.is_unsigned) {
                    a.cmp_r64_imm32(RCX, static_cast<std::int32_t>(common.width));
                    jcc_label(0x83, shift_stub);  // jae
                } else {
                    a.test_r64_r64(RCX, RCX);
                    jcc_label(0x88, shift_stub);  // js
                    a.cmp_r64_imm32(RCX, static_cast<std::int32_t>(common.width));
                    jcc_label(0x8D, shift_stub);  // jge
                }
                if (opcode == fmt::RCSOpcode::SHL) {
                    a.shl_r64_cl(RAX);
                } else if (opcode == fmt::RCSOpcode::SHR &&
                           (flags & fmt::kRcsFlagSigned) != 0) {
                    a.sar_r64_cl(RAX);
                } else {
                    // Logical right shift (SHR without the signed flag, and
                    // USHR): the D37 VM masks the left operand to the common
                    // type's width before shifting.  Mirror that exactly so a
                    // signed-typed operand (for example hand-built USHR on an
                    // int) produces the same bits as the VM.
                    if (common.width < 64) {
                        a.mov_r64_imm64(
                            RDX,
                            (std::uint64_t{1} << common.width) - 1);
                        a.and_r64_r64(RAX, RDX);
                    }
                    a.shr_r64_cl(RAX);
                }
                a.normalize_reg(RAX, common);
                store_slot(depth - 2);
                break;
            }

            case fmt::RCSOpcode::EQ:
            case fmt::RCSOpcode::NE:
            case fmt::RCSOpcode::LT:
            case fmt::RCSOpcode::GT:
            case fmt::RCSOpcode::LE:
            case fmt::RCSOpcode::GE: {
                const std::vector<SType>& in = f.stack_before[idx];
                const SType lhs = in[in.size() - 2];
                const SType rhs = in[in.size() - 1];
                const bool both_bool =
                    lhs.kind == SType::Kind::Bool && rhs.kind == SType::Kind::Bool;
                if (!both_bool) {
                    const SType common = common_numeric(lhs, rhs);
                    if (common.is_float()) {
                        load_slot(depth - 2);
                        convert_rax(lhs, common);
                        a.movq_xmm_r64(XMM2, RAX);
                        load_slot_reg(RAX, depth - 1);
                        convert_rax(rhs, common);
                        a.movq_xmm_r64(XMM1, RAX);
                        a.ucomisd(XMM2, XMM1);
                        // IEEE comparisons: EQ/ordered relations are false
                        // for NaN, NE is true.  ucomisd sets ZF=PF=CF=1 on
                        // unordered, so pair the primary condition with setnp
                        // (or setp, for NE) exactly like C++ operators.
                        std::uint8_t primary = 0x94;
                        std::uint8_t secondary = 0x9B;  // setnp
                        bool combine_or = false;
                        switch (opcode) {
                        case fmt::RCSOpcode::EQ: primary = 0x94; break;  // sete
                        case fmt::RCSOpcode::NE:
                            primary = 0x95;  // setne
                            secondary = 0x9A;  // setp
                            combine_or = true;
                            break;
                        case fmt::RCSOpcode::LT: primary = 0x92; break;  // setb
                        case fmt::RCSOpcode::GT: primary = 0x97; break;  // seta
                        case fmt::RCSOpcode::LE: primary = 0x96; break;  // setbe
                        case fmt::RCSOpcode::GE: primary = 0x93; break;  // setae
                        default: break;
                        }
                        a.setcc_r8(primary, RAX);
                        a.movzx_r32_r8(RAX, RAX);
                        a.setcc_r8(secondary, RDX);
                        a.movzx_r32_r8(RDX, RDX);
                        if (combine_or) {
                            a.or_r64_r64(RAX, RDX);
                        } else {
                            a.and_r64_r64(RAX, RDX);
                        }
                        store_slot(depth - 2);
                        break;
                    }
                    load_slot(depth - 2);
                    a.normalize_reg(RAX, common);
                    load_slot_reg(RCX, depth - 1);
                    a.normalize_reg(RCX, common);
                } else {
                    load_slot(depth - 2);
                    load_slot_reg(RCX, depth - 1);
                }
                a.cmp_r64_r64(RAX, RCX);
                const bool is_signed = (flags & fmt::kRcsFlagSigned) != 0;
                std::uint8_t cc = 0x94;  // sete
                switch (opcode) {
                case fmt::RCSOpcode::EQ: cc = 0x94; break;
                case fmt::RCSOpcode::NE: cc = 0x95; break;
                case fmt::RCSOpcode::LT: cc = is_signed ? 0x9C : 0x92; break;
                case fmt::RCSOpcode::GT: cc = is_signed ? 0x9F : 0x97; break;
                case fmt::RCSOpcode::LE: cc = is_signed ? 0x9E : 0x96; break;
                case fmt::RCSOpcode::GE: cc = is_signed ? 0x9D : 0x93; break;
                default: break;
                }
                a.setcc_r8(cc, RAX);
                a.movzx_r32_r8(RAX, RAX);
                store_slot(depth - 2);
                break;
            }

            case fmt::RCSOpcode::NOT:
                load_slot(depth - 1);
                a.xor_r64_imm8(RAX, 1);
                store_slot(depth - 1);
                break;

            case fmt::RCSOpcode::CONVERT: {
                SType target = value_type(
                    f.module, ins.a,
                    context + " instruction " + std::to_string(idx) +
                        " CONVERT target");
                const SType source = f.stack_before[idx].back();
                if (target.is_scalar()) {
                    load_slot(depth - 1);
                    convert_rax(source, target);
                    store_slot(depth - 1);
                }
                // Address-to-address and same-size aggregate conversions are
                // identity copies: the value already occupies the stack slot.
                break;
            }

            case fmt::RCSOpcode::JMP:
                jmp_label(instruction_labels[ins.a]);
                break;

            case fmt::RCSOpcode::JZ:
            case fmt::RCSOpcode::JNZ:
                load_slot(depth - 1);
                a.test_r64_r64(RAX, RAX);
                jcc_label(opcode == fmt::RCSOpcode::JZ ? 0x84 : 0x85,
                          instruction_labels[ins.a]);
                break;

            case fmt::RCSOpcode::RET: {
                const SType source = f.stack_before[idx].back();
                if (f.return_type.is_aggregate()) {
                    const int skip_return_copy = new_label();
                    a.mov_r64_mem(RAX, RBP, -header_disp(0));
                    a.test_r64_r64(RAX, RAX);
                    jcc_label(0x84, skip_return_copy);  // je (no retbuf)
                    a.mov_r64_r64(kAbiArg1, RAX);
                    stack_slot_address(kAbiArg2, 0);
                    emit_copy(f.return_type.aggregate_size);
                    bind(skip_return_copy);
                    a.xor_r32_r32(RAX, RAX);
                } else if (f.return_type.is_address()) {
                    load_slot(0);
                } else {
                    load_slot(0);
                    convert_rax(source, f.return_type);
                }
                jmp_label(epilogue_label);
                break;
            }

            case fmt::RCSOpcode::RET_VOID:
                a.xor_r32_r32(RAX, RAX);
                jmp_label(epilogue_label);
                break;

            case fmt::RCSOpcode::EXIT:
                load_slot(depth - 1);
                a.and_rax_imm32(0xFFu);
                a.mov_mem_r64(RBX, exit_off, RAX);
                a.mov_mem_imm32(RBX, stop_off, 2);
                jmp_label(bail_label);
                break;

            case fmt::RCSOpcode::UNREACHABLE:
                // M0 F1: unconditional trap -> E_RUNTIME_NO_RETURN.
                jmp_label(no_return_stub);
                break;

            case fmt::RCSOpcode::CALL: {
                const FuncData& callee =
                    functions_[module.function_base + ins.a];
                const std::uint32_t argc = ins.b;
                const std::size_t first_arg = in.size() - argc;
                const std::uint32_t base = slot_start[first_arg];
                for (std::uint32_t arg = 0; arg < argc; ++arg) {
                    const SType source = in[first_arg + arg];
                    const SType& target = callee.param_types[arg];
                    if (target.kind == SType::Kind::Unknown ||
                        !target.is_scalar()) {
                        continue;  // aggregates/addresses are passed verbatim
                    }
                    const std::uint32_t slot = slot_start[first_arg + arg];
                    load_slot(slot);
                    convert_rax(source, target);
                    store_slot(slot);
                }
                a.mov_r64_r64(kAbiArg1, RBX);
                if (argc == 0) {
                    a.xor_r32_r32(kAbiArg2, kAbiArg2);
                } else {
                    a.lea_rbp(kAbiArg2, -stack_disp(base));
                }
                a.mov_r32_imm32(kAbiArg3, argc);
                // The result (and an aggregate return buffer) starts at the
                // first argument's slot; for a zero-argument call it starts at
                // the current stack top.
                a.lea_rbp(kAbiArg4, -stack_disp(base));
                // mov rax, imm64(callee address); patched after allocation.
                a.mov_r64_imm64(RAX, 0);
                local_relocations.push_back(FunctionRelocation{
                    a.size() - 8, callee.flat});
                a.call_r64(RAX);
                a.cmp_mem_imm32(RBX, stop_off, 0);
                jcc_label(0x85, bail_label);  // jne
                if (!callee.is_void && !callee.return_type.is_aggregate()) {
                    store_slot(base);
                }
                break;
            }

            case fmt::RCSOpcode::CALL_EXT: {
                if (ins.a >= mod.imports.size()) {
                    raise(D37JIT::kErrBadImport,
                          context + " instruction " + std::to_string(idx) +
                              ": CALL_EXT refers to import " +
                              std::to_string(ins.a) + " outside the module");
                }
                const backend::LoadedImport& import =
                    mod.imports[static_cast<std::size_t>(ins.a)];
                if (import.resolution ==
                    backend::LoadedImportResolution::ResolvedSymbol) {
                    // Analysis already validated the provider and the argument
                    // types.  Call the provider's generated native entry with
                    // the same internal convention as a direct CALL.
                    if (import.provider_module_index ==
                            backend::kLoadedNoIndex ||
                        import.provider_module_index >= modules_.size() ||
                        import.provider_function ==
                            backend::kLoadedNoIndex) {
                        raise(D37JIT::kErrBadImport,
                              context + " instruction " +
                                  std::to_string(idx) +
                                  ": resolved import has no provider function");
                    }
                    const ModuleData& provider_module =
                        modules_[import.provider_module_index];
                    if (import.provider_function >=
                        provider_module.module->functions.size()) {
                        raise(D37JIT::kErrBadImport,
                              context + " instruction " +
                                  std::to_string(idx) +
                                  ": resolved import provider function is "
                                  "outside its module");
                    }
                    const FuncData& callee =
                        functions_[provider_module.function_base +
                                   import.provider_function];
                    const std::uint32_t argc = ins.b;
                    const std::size_t first_arg = in.size() - argc;
                    const std::uint32_t base = slot_start[first_arg];
                    for (std::uint32_t arg = 0; arg < argc; ++arg) {
                        const SType source = in[first_arg + arg];
                        const SType& target = callee.param_types[arg];
                        if (target.kind == SType::Kind::Unknown ||
                            !target.is_scalar()) {
                            continue;  // aggregates/addresses are passed verbatim
                        }
                        const std::uint32_t slot = slot_start[first_arg + arg];
                        load_slot(slot);
                        convert_rax(source, target);
                        store_slot(slot);
                    }
                    a.mov_r64_r64(kAbiArg1, RBX);
                    if (argc == 0) {
                        a.xor_r32_r32(kAbiArg2, kAbiArg2);
                    } else {
                        a.lea_rbp(kAbiArg2, -stack_disp(base));
                    }
                    a.mov_r32_imm32(kAbiArg3, argc);
                    a.lea_rbp(kAbiArg4, -stack_disp(base));
                    a.mov_r64_imm64(RAX, 0);
                    local_relocations.push_back(FunctionRelocation{
                        a.size() - 8, callee.flat});
                    a.call_r64(RAX);
                    a.cmp_mem_imm32(RBX, stop_off, 0);
                    jcc_label(0x85, bail_label);  // jne
                    if (!callee.is_void &&
                        !callee.return_type.is_aggregate()) {
                        store_slot(base);
                    }
                    break;
                }
                if (import.resolution !=
                    backend::LoadedImportResolution::UnresolvedHost) {
                    raise(D37JIT::kErrBadImport,
                          context + " instruction " + std::to_string(idx) +
                              ": import was not resolved by the loader");
                }
                // Analysis guarantees this is the unresolved host::print with
                // exactly one scalar argument.
                load_slot(depth - 1);
                a.normalize_reg(RAX, SType::make_int(32, false));
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_r64(kAbiArg2, RAX);
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                             &rc_d37jit_print)));
                a.call_r64(RAX);
                a.cmp_mem_imm32(RBX, stop_off, 0);
                jcc_label(0x85, bail_label);  // jne
                a.mov_mem_imm32(RBP, -stack_disp(depth - 1), 0);
                break;
            }

            case fmt::RCSOpcode::LOAD_FUNC: {
                // The function address is patched after code allocation by the
                // normal FunctionRelocation pass, exactly like a direct CALL.
                const FuncData& callee =
                    functions_[module.function_base + ins.a];
                a.mov_r64_imm64(RAX, 0);
                local_relocations.push_back(FunctionRelocation{
                    a.size() - 8, callee.flat});
                store_slot(depth);
                break;
            }

            case fmt::RCSOpcode::CALL_INDIRECT: {
                std::size_t function_index = in.size();
                for (std::size_t i = 0; i < in.size(); ++i) {
                    if (slot_start[i] == ins.a) {
                        function_index = i;
                        break;
                    }
                }
                if (function_index >= in.size()) {
                    raise(D37JIT::kErrInternal,
                          context + " instruction " + std::to_string(idx) +
                              ": CALL_INDIRECT function slot was not validated");
                }
                FunctionSignature signature = function_signature_of(
                    in[function_index],
                    context + " instruction " + std::to_string(idx) +
                        " CALL_INDIRECT");
                if (!signature.valid ||
                    signature.param_types.size() != ins.b) {
                    raise(D37JIT::kErrInternal,
                          context + " instruction " + std::to_string(idx) +
                              ": CALL_INDIRECT signature was not validated");
                }
                const std::uint32_t argc = ins.b;
                // Convert scalar arguments to the signature's parameter types,
                // exactly like the direct CALL site.  Aggregates and handles
                // are passed as canonical slot bytes.
                for (std::uint32_t arg = 0; arg < argc; ++arg) {
                    const SType& source = in[function_index + 1 + arg];
                    const SType& target = signature.param_types[arg];
                    if (target.kind == SType::Kind::Unknown ||
                        !target.is_scalar()) {
                        continue;
                    }
                    const std::uint32_t slot =
                        slot_start[function_index + 1 + arg];
                    load_slot(slot);
                    convert_rax(source, target);
                    store_slot(slot);
                }
                // Resolve the function value to its native code address and
                // validate that it names a compiled function.  Null, data
                // addresses and stale handles trap through the runtime's
                // dynamic error path.
                load_slot_reg(kAbiArg2, ins.a);
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(
                             reinterpret_cast<std::uintptr_t>(
                                 &rc_d37jit_function_target)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je: invalid function value
                a.mov_r64_r64(R11, RAX);
                a.mov_r64_r64(kAbiArg1, RBX);
                if (argc == 0) {
                    a.xor_r32_r32(kAbiArg2, kAbiArg2);
                } else {
                    // The function value occupies slot a; the arguments begin
                    // at slot a + 1.  The result lands at slot a.
                    a.lea_rbp(kAbiArg2, -stack_disp(ins.a + 1));
                }
                a.mov_r32_imm32(kAbiArg3, argc);
                a.lea_rbp(kAbiArg4, -stack_disp(ins.a));
                a.call_r64(R11);
                a.cmp_mem_imm32(RBX, stop_off, 0);
                jcc_label(0x85, bail_label);  // jne
                if (!signature.is_void &&
                    !signature.return_type.is_aggregate()) {
                    store_slot(ins.a);
                }
                break;
            }

            case fmt::RCSOpcode::LOCAL_ADDR: {
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_mem(kAbiArg2, RBP, -header_disp(1));
                a.mov_r32_imm32(kAbiArg3, ins.a);
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                             &rc_d37jit_local_address)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je
                store_slot(depth);
                break;
            }

            case fmt::RCSOpcode::GLOBAL_ADDR: {
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r32_imm32(kAbiArg2, global_base + ins.a);
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                             &rc_d37jit_global_address)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je
                store_slot(depth);
                break;
            }

            case fmt::RCSOpcode::NEW_OBJECT: {
                const SType object = value_type(
                    f.module, ins.a,
                    context + " instruction " + std::to_string(idx) +
                        " NEW_OBJECT object");
                const std::uint64_t object_size = object.byte_size();
                if (object_size == 0) {
                    raise(D37JIT::kErrInternal,
                          context + " instruction " + std::to_string(idx) +
                              ": NEW_OBJECT object size was not validated");
                }
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_imm64(kAbiArg2, object_size);
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(
                             reinterpret_cast<std::uintptr_t>(
                                 &rc_d37jit_new_object)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je: allocation failed
                store_slot(depth);
                break;
            }

            case fmt::RCSOpcode::NEW_ARRAY: {
                const SType element = value_type(
                    f.module, ins.a,
                    context + " instruction " + std::to_string(idx) +
                        " NEW_ARRAY element");
                const std::uint64_t element_size = element.byte_size();
                if (element_size == 0) {
                    raise(D37JIT::kErrInternal,
                          context + " instruction " + std::to_string(idx) +
                              ": NEW_ARRAY element size was not validated");
                }
                load_slot_reg(kAbiArg2, depth - 1);
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_imm64(kAbiArg3, element_size);
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(
                             reinterpret_cast<std::uintptr_t>(
                                 &rc_d37jit_new_array)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je: allocation failed
                store_slot(depth - 1);
                break;
            }

            case fmt::RCSOpcode::DELETE: {
                load_slot_reg(kAbiArg2, depth - 1);
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(
                             reinterpret_cast<std::uintptr_t>(
                                 &rc_d37jit_delete)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je: not a live heap object
                break;
            }

            case fmt::RCSOpcode::ARRAY_LENGTH: {
                // The helper returns length+1 on success and 0 (with the
                // E_RUNTIME_BAD_DELETE trap recorded) for a null/local/stale/
                // interior/foreign pointer. The operand and result occupy the
                // same 8-byte evaluation-stack slot.
                load_slot_reg(kAbiArg2, depth - 1);
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(
                             reinterpret_cast<std::uintptr_t>(
                                 &rc_d37jit_array_length)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je: not a live heap object
                a.sub_r64_imm32(RAX, 1);
                store_slot(depth - 1);
                break;
            }

            case fmt::RCSOpcode::FIELD_ADDR: {
                const TypeMeta* owner = find_type_meta(f.module, ins.b);
                if (owner == nullptr || !owner->is_struct ||
                    ins.a >= owner->field_offsets.size()) {
                    raise(D37JIT::kErrInternal,
                          context + " instruction " + std::to_string(idx) +
                              ": FIELD_ADDR layout was not validated");
                }
                SType field = value_type(
                    f.module, owner->field_type_ids[ins.a],
                    context + " FIELD_ADDR field type");
                const std::uint64_t field_offset = owner->field_offsets[ins.a];
                const std::uint64_t field_size = field.byte_size();
                if (field_offset > 0xFFFFFFFFull ||
                    field_size > 0xFFFFFFFFull) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": FIELD_ADDR field offset/size exceeds the "
                                    "address encoding limit");
                }
                const std::uint64_t packed =
                    field_offset | (field_size << 32);
                load_slot_reg(kAbiArg2, depth - 1);
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_imm64(kAbiArg3, owner->size);
                a.mov_r64_imm64(kAbiArg4, packed);
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                             &rc_d37jit_field_address)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je
                store_slot(depth - 1);
                break;
            }

            case fmt::RCSOpcode::ELEM_ADDR: {
                SType element = value_type(
                    f.module, ins.b,
                    context + " ELEM_ADDR element type");
                const std::uint64_t element_size = element.byte_size();
                if (element_size > 0xFFFFFFFFull) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": ELEM_ADDR element type exceeds the "
                                    "address encoding limit");
                }
                const std::uint64_t packed =
                    static_cast<std::uint64_t>(ins.a) | (element_size << 32);
                const SType index_type = f.stack_before[idx].back();
                load_slot_reg(kAbiArg2, depth - 2);
                load_slot_reg(kAbiArg3, depth - 1);
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_imm64(kAbiArg4, packed);
                void* helper = index_type.is_unsigned
                                   ? reinterpret_cast<void*>(
                                         &rc_d37jit_elem_address_unsigned)
                                   : reinterpret_cast<void*>(
                                         &rc_d37jit_elem_address_signed);
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(
                             reinterpret_cast<std::uintptr_t>(helper)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je
                store_slot(depth - 2);
                break;
            }

            case fmt::RCSOpcode::LOAD_IND: {
                SType type = value_type(
                    f.module, ins.b,
                    context + " instruction " + std::to_string(idx) +
                        " LOAD_IND");
                load_slot_reg(kAbiArg2, depth - 1);
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_imm64(kAbiArg3, type.byte_size());
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                             &rc_d37jit_deref)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je
                if (type.is_aggregate()) {
                    a.mov_r64_r64(kAbiArg2, RAX);
                    stack_slot_address(kAbiArg1, depth - 1);
                    emit_copy(type.aggregate_size);
                } else {
                    a.load_packed(RAX, 0, type);
                    store_slot(depth - 1);
                }
                break;
            }

            case fmt::RCSOpcode::STORE_IND: {
                SType type = value_type(
                    f.module, ins.b,
                    context + " instruction " + std::to_string(idx) +
                        " STORE_IND");
                const SType source = f.stack_before[idx][f.stack_before[idx].size() - 2];
                const std::uint32_t source_slot =
                    slot_start[in.size() - 2];
                load_slot_reg(kAbiArg2, depth - 1);
                a.mov_r64_r64(kAbiArg1, RBX);
                a.mov_r64_imm64(kAbiArg3, type.byte_size());
                a.mov_r64_imm64(
                    RAX, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                             &rc_d37jit_deref)));
                a.call_r64(RAX);
                a.test_r64_r64(RAX, RAX);
                jcc_label(0x84, bail_label);  // je
                a.mov_mem_r64(RBP, -header_disp(2), RAX);
                if (type.is_aggregate()) {
                    a.mov_r64_mem(kAbiArg1, RBP, -header_disp(2));
                    stack_slot_address(kAbiArg2, source_slot);
                    emit_copy(type.aggregate_size);
                } else if (type.is_address()) {
                    load_slot(source_slot);
                    a.mov_r64_mem(RDX, RBP, -header_disp(2));
                    a.mov_mem_r64(RDX, 0, RAX);
                } else {
                    load_slot(source_slot);
                    convert_rax(source, type);
                    a.mov_r64_mem(RDX, RBP, -header_disp(2));
                    a.store_packed(RDX, 0, type);
                }
                break;
            }

            default: {
                const char* name = fmt::rcs_opcode_name(opcode);
                raise(D37JIT::kErrInternal,
                      context + " instruction " + std::to_string(idx) +
                          ": code generation reached unsupported instruction " +
                          (name != nullptr ? name : "?"));
            }
            }
        }

        // ---- epilogue and stubs ----
        bind(epilogue_label);
        a.mov_mem_r64(RBP, -header_disp(2), RAX);
        a.mov_r64_r64(kAbiArg1, RBX);
        a.mov_r64_mem(kAbiArg2, RBP, -header_disp(1));
        a.mov_r64_imm64(
            RAX, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                     &rc_d37jit_leave)));
        a.call_r64(RAX);
        a.mov_r64_mem(RAX, RBP, -header_disp(2));
        a.dec_mem(RBX, depth_off);
        a.add_r64_imm32(RSP, static_cast<std::int32_t>(frame_size));
        a.pop(RBX);
        a.pop(RBP);
        a.ret();

        bind(bail_label);
        a.xor_r32_r32(RAX, RAX);
        jmp_label(epilogue_label);

        bind(step_stub);
        emit_helper_stub(&rc_d37jit_step_exceeded);
        bind(depth_stub);
        emit_helper_stub(&rc_d37jit_depth_exceeded);
        bind(stack_stub);
        emit_helper_stub(&rc_d37jit_stack_exceeded);
        bind(arity_stub);
        emit_trap_stub(arity_trap);
        bind(div_zero_stub);
        emit_trap_stub(div_zero_trap);
        bind(overflow_stub);
        emit_trap_stub(overflow_trap);
        bind(shift_stub);
        emit_trap_stub(shift_trap);
        bind(float_to_int_stub);
        emit_trap_stub(float_to_int_trap);
        bind(no_return_stub);
        emit_trap_stub(no_return_trap);

        // Resolve branch fixups.
        for (const Fixup& fixup : fixups) {
            if (fixup.label < 0 ||
                static_cast<std::size_t>(fixup.label) >= label_offset.size() ||
                label_offset[static_cast<std::size_t>(fixup.label)] < 0) {
                raise(D37JIT::kErrInternal,
                      context + ": unresolved code-generation label");
            }
            const std::int64_t target =
                label_offset[static_cast<std::size_t>(fixup.label)];
            const std::int64_t next = static_cast<std::int64_t>(fixup.position) + 4;
            const std::int64_t relative = target - next;
            if (relative < std::numeric_limits<std::int32_t>::min() ||
                relative > std::numeric_limits<std::int32_t>::max()) {
                raise(D37JIT::kErrInternal,
                      context + ": branch displacement does not fit rel32");
            }
            const std::uint32_t value = static_cast<std::uint32_t>(
                static_cast<std::int32_t>(relative));
            a.bytes[fixup.position + 0] = static_cast<std::uint8_t>(value);
            a.bytes[fixup.position + 1] = static_cast<std::uint8_t>(value >> 8);
            a.bytes[fixup.position + 2] = static_cast<std::uint8_t>(value >> 16);
            a.bytes[fixup.position + 3] = static_cast<std::uint8_t>(value >> 24);
        }

        const std::uint64_t base_offset = out_.code.size();
        out_.code.insert(out_.code.end(), a.bytes.begin(), a.bytes.end());
        out_.functions[f.flat].code_offset =
            static_cast<std::uint32_t>(base_offset);
        f.code_offset = static_cast<std::uint32_t>(base_offset);
        f.code_size = static_cast<std::uint32_t>(a.bytes.size());
        for (const FunctionRelocation& reloc : local_relocations) {
            out_.relocations.push_back(FunctionRelocation{
                static_cast<std::size_t>(base_offset + reloc.offset),
                reloc.target});
        }
    }

    static std::uint32_t frame_bytes(std::uint32_t max_locals,
                                     std::uint32_t max_stack) {
        // saved rbx + header slots (retbuf, FrameRecord*, scratch) + the
        // legacy local reservation + stack slots + Windows x64 shadow space.
        std::uint32_t frame = 8 + (3 + max_locals + max_stack) * 8 + 32;
        while (frame % 16 != 8) frame += 8;
        return frame;
    }
};

// ---------------------------------------------------------------------------
// D37JIT::Impl
// ---------------------------------------------------------------------------

} // namespace

struct D37JIT::Impl {
    CompiledProgram program;
    RuntimeContext context;
    JitRuntime runtime;
    CellStore cell_store;
    std::vector<std::uint8_t*> global_data;
    std::vector<std::uint32_t> global_ids;

    Impl(const backend::LoadedProgram& loaded, D37JIT::PrintFunction print) {
        context.print = std::move(print);
        CompileUnit unit(loaded);
        program = unit.compile();
        if (!program.ok) return;
        context.traps = program.traps;
        context.step_trap = program.step_trap;
        context.depth_trap = program.depth_trap;
        context.stack_trap = program.stack_trap;
        context.address_trap = program.address_trap;
        context.oom_trap = program.oom_trap;
        context.bad_delete_trap = program.bad_delete_trap;
        context.array_oom_trap = program.array_oom_trap;
        runtime.cells = &cell_store;
        runtime.functions = program.functions.data();
        runtime.function_count = program.functions.size();
        if (!publish()) {
            release();
            program.ok = false;
            program.error_code = D37JIT::kErrAlloc;
            program.error_message =
                "could not allocate or protect the executable code page";
        } else {
            runtime.function_addresses =
                program.function_addresses.empty()
                    ? nullptr
                    : program.function_addresses.data();
        }
    }

    ~Impl() { release(); }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    bool publish() {
        program.function_addresses.assign(program.functions.size(), 0);
        if (program.code.empty()) return true;
        const std::size_t size = program.code.size();
#ifdef _WIN32
        void* memory = VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE,
                                    PAGE_READWRITE);
        if (memory == nullptr) return false;
        std::memcpy(memory, program.code.data(), size);
        const std::uintptr_t base =
            reinterpret_cast<std::uintptr_t>(memory);
        for (const FunctionRelocation& reloc : program.relocations) {
            if (reloc.target >= program.functions.size()) {
                VirtualFree(memory, 0, MEM_RELEASE);
                return false;
            }
            const std::uint64_t target = static_cast<std::uint64_t>(
                base + program.functions[reloc.target].code_offset);
            std::memcpy(static_cast<std::uint8_t*>(memory) + reloc.offset,
                        &target, sizeof(target));
        }
        DWORD previous = 0;
        if (!VirtualProtect(memory, size, PAGE_EXECUTE_READ, &previous)) {
            VirtualFree(memory, 0, MEM_RELEASE);
            return false;
        }
        if (!FlushInstructionCache(GetCurrentProcess(), memory, size)) {
            VirtualFree(memory, 0, MEM_RELEASE);
            return false;
        }
        program.executable = memory;
        program.executable_size = size;
        for (std::size_t i = 0; i < program.functions.size(); ++i) {
            program.function_addresses[i] =
                static_cast<std::uint64_t>(base) +
                program.functions[i].code_offset;
        }
        return true;
#else
        void* memory = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED) return false;
        std::memcpy(memory, program.code.data(), size);
        const std::uintptr_t base =
            reinterpret_cast<std::uintptr_t>(memory);
        for (const FunctionRelocation& reloc : program.relocations) {
            if (reloc.target >= program.functions.size()) {
                munmap(memory, size);
                return false;
            }
            const std::uint64_t target = static_cast<std::uint64_t>(
                base + program.functions[reloc.target].code_offset);
            std::memcpy(static_cast<std::uint8_t*>(memory) + reloc.offset,
                        &target, sizeof(target));
        }
        if (mprotect(memory, size, PROT_READ | PROT_EXEC) != 0) {
            munmap(memory, size);
            return false;
        }
        program.executable = memory;
        program.executable_size = size;
        for (std::size_t i = 0; i < program.functions.size(); ++i) {
            program.function_addresses[i] =
                static_cast<std::uint64_t>(base) +
                program.functions[i].code_offset;
        }
        return true;
#endif
    }

    void release() {
        if (program.executable == nullptr) {
            program.executable_size = 0;
            return;
        }
#ifdef _WIN32
        VirtualFree(program.executable, 0, MEM_RELEASE);
#else
        munmap(program.executable, program.executable_size);
#endif
        program.executable = nullptr;
        program.executable_size = 0;
    }

    void set_dynamic_error(const std::string& code, const std::string& message) {
        runtime.stop = 1;
        runtime.error_index = -1;
        context.dynamic_code = code;
        context.dynamic_message = message;
    }

    void fill_error(ExecutionResult& result) const {
        result.ok = false;
        if (runtime.error_index >= 0 &&
            static_cast<std::size_t>(runtime.error_index) < context.traps.size()) {
            const TrapInfo& trap =
                context.traps[static_cast<std::size_t>(runtime.error_index)];
            result.error_code = trap.code;
            result.error_message = trap.message;
            return;
        }
        if (!context.dynamic_code.empty()) {
            result.error_code = context.dynamic_code;
            result.error_message = context.dynamic_message;
            return;
        }
        result.error_code = D37JIT::kErrInternal;
        result.error_message =
            "generated code stopped without recording a runtime error";
    }

    std::uint64_t call_root(std::uint32_t flat) {
        const JitFunction fn = reinterpret_cast<JitFunction>(
            static_cast<std::uintptr_t>(program.function_addresses[flat]));
        return fn(&runtime, nullptr, 0, nullptr);
    }

    ExecutionResult execute(const std::string& entry);
};

D37JIT::D37JIT(const backend::LoadedProgram& program, PrintFunction print)
    : impl_(std::make_unique<Impl>(program, std::move(print))) {}

D37JIT::~D37JIT() = default;

ExecutionResult D37JIT::Impl::execute(const std::string& entry) {
    ExecutionResult result;
    Impl& impl = *this;
    const CompiledProgram& program = impl.program;
    if (!program.ok) {
        result.ok = false;
        result.error_code = program.error_code;
        result.error_message = program.error_message;
        return result;
    }

    impl.runtime.steps = 0;
    impl.runtime.depth = 0;
    impl.runtime.stop = 0;
    impl.runtime.exit_code = 0;
    impl.runtime.error_index = -1;
    impl.runtime.context = &impl.context;
    impl.context.dynamic_code.clear();
    impl.context.dynamic_message.clear();

    // Re-create the run-scoped cell store and every global cell.  Addressed
    // local/global cells from a previous run are discarded here, just like the
    // D37 VM resets its cells between runs.
    impl.cell_store.reset();
    impl.global_data.assign(program.global_types.size(), nullptr);
    impl.global_ids.assign(program.global_types.size(), 0);
    for (std::size_t i = 0; i < program.global_types.size(); ++i) {
        const std::uint64_t size = program.global_types[i].byte_size();
        JitCell* cell = impl.cell_store.add_cell(
            static_cast<std::size_t>(size == 0 ? 1 : size));
        if (cell == nullptr) {
            result.ok = false;
            result.error_code = kErrStackOverflow;
            result.error_message =
                "could not allocate runtime storage for a global cell";
            return result;
        }
        if (i < program.global_init.size() &&
            !program.global_init[i].empty()) {
            std::memcpy(cell->bytes.data(), program.global_init[i].data(),
                        std::min<std::size_t>(cell->bytes.size(),
                                              program.global_init[i].size()));
        }
        impl.global_data[i] = cell->bytes.data();
        impl.global_ids[i] = cell->id;
    }
    impl.runtime.global_data =
        impl.global_data.empty() ? nullptr : impl.global_data.data();
    impl.runtime.global_ids =
        impl.global_ids.empty() ? nullptr : impl.global_ids.data();
    impl.runtime.global_count = impl.global_data.size();
    const char stack_anchor = 0;
    impl.runtime.stack_limit =
        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&stack_anchor)) -
        kNativeStackBudget;

    auto finish_exit = [&]() {
        result.ok = true;
        result.exit_code = static_cast<int>(impl.runtime.exit_code & 0xFFu);
        return result;
    };

    // 1. module initialization (globals were reset above; init functions run
    //    in first-seen order within LoadedProgram::init_order).
    for (std::uint32_t flat : program.init_sequence) {
        if (flat >= program.functions.size() ||
            program.function_addresses[flat] == 0) {
            result.ok = false;
            result.error_code = kErrModuleInit;
            result.error_message = "module init function is not compiled";
            return result;
        }
        impl.call_root(flat);
        if (impl.runtime.stop == 2) return finish_exit();
        if (impl.runtime.stop == 1) {
            impl.fill_error(result);
            return result;
        }
    }

    // 2. entry lookup, like the D37 VM: global symbols first, then unique
    //    local (module) function symbols.
    std::uint32_t entry_flat = 0;
    bool entry_found = false;
    for (const EntrySymbol& symbol : program.global_entries) {
        if (symbol.name == entry) {
            entry_flat = symbol.flat_function;
            entry_found = true;
            break;
        }
    }
    if (!entry_found) {
        std::vector<std::uint32_t> matches;
        for (const EntrySymbol& symbol : program.local_entries) {
            if (symbol.name != entry) continue;
            bool duplicate = false;
            for (std::uint32_t existing : matches) {
                if (existing == symbol.flat_function) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) matches.push_back(symbol.flat_function);
        }
        if (matches.empty()) {
            result.ok = false;
            result.error_code = kErrNoEntry;
            result.error_message = "entry function '" + entry +
                                   "' was not found among the selected modules";
            return result;
        }
        if (matches.size() > 1) {
            result.ok = false;
            result.error_code = kErrEntryAmbiguous;
            result.error_message =
                "entry function '" + entry +
                "' is defined by more than one local function symbol";
            return result;
        }
        entry_flat = matches.front();
        entry_found = true;
    }
    if (entry_flat >= program.functions.size() ||
        program.function_addresses[entry_flat] == 0) {
        result.ok = false;
        result.error_code = kErrNoEntry;
        result.error_message = "entry function '" + entry + "' has no compiled body";
        return result;
    }
    const FunctionMeta& meta = program.functions[entry_flat];
    if (meta.parameter_count != 0) {
        result.ok = false;
        result.error_code = kErrEntryArguments;
        result.error_message = "entry function '" + entry + "' takes " +
                               std::to_string(meta.parameter_count) +
                               " parameter(s); stage-1 entries take none";
        return result;
    }

    // 3. call the entry.
    const std::uint64_t value = impl.call_root(entry_flat);
    if (impl.runtime.stop == 2) return finish_exit();
    if (impl.runtime.stop == 1) {
        impl.fill_error(result);
        return result;
    }
    if (meta.is_void || meta.return_type.kind != SType::Kind::Int) {
        result.ok = false;
        result.error_code = kErrMainReturn;
        result.error_message = "entry function '" + entry + "' did not return "
                               "an integer value";
        return result;
    }
    result.ok = true;
    result.exit_code = static_cast<int>(value & 0xFFu);

    // M1D-B2b module teardown: after a normal entry return, run each module's
    // hidden teardown function in reverse init_order. An EXIT or runtime error
    // raised by a destructor takes over the result through the same runtime
    // stop state the entry uses; a normal entry EXIT returns above and never
    // reaches this loop, so destructors are not run on that path.
    for (std::uint32_t flat : program.teardown_sequence) {
        if (flat >= program.functions.size() ||
            program.function_addresses[flat] == 0) {
            result.ok = false;
            result.error_code = kErrModuleInit;
            result.error_message = "module teardown function is not compiled";
            return result;
        }
        impl.call_root(flat);
        if (impl.runtime.stop == 2) return finish_exit();
        if (impl.runtime.stop == 1) {
            impl.fill_error(result);
            return result;
        }
    }
    return result;
}

ExecutionResult D37JIT::run(const std::string& entry) {
    try {
        return impl_->execute(entry);
    } catch (const std::exception& error) {
        ExecutionResult result;
        result.ok = false;
        result.error_code = kErrRuntimeInternal;
        result.error_message = error.what();
        return result;
    } catch (...) {
        ExecutionResult result;
        result.ok = false;
        result.error_code = kErrRuntimeInternal;
        result.error_message = "unknown internal JIT runtime error";
        return result;
    }
}

} // namespace rc
