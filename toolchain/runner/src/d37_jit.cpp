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
    std::string dynamic_code;
    std::string dynamic_message;
};

struct JitRuntime {
    std::uint64_t steps = 0;
    std::uint64_t depth = 0;
    std::uint64_t stop = 0;  // 0 = running, 1 = failed, 2 = exited
    std::uint64_t exit_code = 0;
    std::uint64_t* globals = nullptr;
    std::uint64_t stack_limit = 0;
    RuntimeContext* context = nullptr;
    std::int64_t error_index = -1;
};

static_assert(offsetof(JitRuntime, steps) == 0, "JitRuntime layout");
static_assert(offsetof(JitRuntime, depth) == 8, "JitRuntime layout");
static_assert(offsetof(JitRuntime, stop) == 16, "JitRuntime layout");
static_assert(offsetof(JitRuntime, exit_code) == 24, "JitRuntime layout");
static_assert(offsetof(JitRuntime, globals) == 32, "JitRuntime layout");
static_assert(offsetof(JitRuntime, stack_limit) == 40, "JitRuntime layout");
static_assert(offsetof(JitRuntime, context) == 48, "JitRuntime layout");
static_assert(offsetof(JitRuntime, error_index) == 56, "JitRuntime layout");

using JitFunction = std::uint64_t (*)(JitRuntime*, const std::uint64_t*,
                                      std::uint64_t);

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

// ---------------------------------------------------------------------------
// Semantic types
// ---------------------------------------------------------------------------
//
// The type view mirrors the D37 VM's SemType for the scalar block.  Address
// is an *internal* address produced by LOCAL_ADDR/GLOBAL_ADDR; it is not a
// language pointer value and is rejected everywhere a value could escape.

struct SType {
    enum class Kind : std::uint8_t {
        Unknown,
        Bool,
        Int,
        Float,
        Double,
        Address
    };

    Kind kind = Kind::Unknown;
    std::uint8_t width = 0;  // Int: 8/16/32/64; Bool: 1; Float: 32; Double: 64
    bool is_unsigned = false;
    // Address only: the pointed-to scalar.
    Kind pointee_kind = Kind::Unknown;
    std::uint8_t pointee_width = 0;
    bool pointee_unsigned = false;

    static SType make_bool() {
        SType t;
        t.kind = Kind::Bool;
        t.width = 1;
        return t;
    }
    static SType make_int(std::uint8_t width, bool is_unsigned) {
        SType t;
        t.kind = Kind::Int;
        t.width = width;
        t.is_unsigned = is_unsigned;
        return t;
    }
    static SType make_float() {
        SType t;
        t.kind = Kind::Float;
        t.width = 32;
        return t;
    }
    static SType make_double() {
        SType t;
        t.kind = Kind::Double;
        t.width = 64;
        return t;
    }
    static SType make_address(const SType& pointee) {
        SType t;
        t.kind = Kind::Address;
        t.pointee_kind = pointee.kind;
        t.pointee_width = pointee.width;
        t.pointee_unsigned = pointee.is_unsigned;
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
};

bool same_type(const SType& a, const SType& b) {
    if (a.kind != b.kind) return false;
    switch (a.kind) {
    case SType::Kind::Unknown:
        return true;
    case SType::Kind::Bool:
        return true;
    case SType::Kind::Int:
        return a.width == b.width && a.is_unsigned == b.is_unsigned;
    case SType::Kind::Float:
    case SType::Kind::Double:
        return true;
    case SType::Kind::Address:
        return a.pointee_kind == b.pointee_kind &&
               a.pointee_width == b.pointee_width &&
               a.pointee_unsigned == b.pointee_unsigned;
    }
    return false;
}

std::string describe_type(const SType& t) {
    switch (t.kind) {
    case SType::Kind::Unknown:
        return "<unknown>";
    case SType::Kind::Bool:
        return "bool";
    case SType::Kind::Float:
        return "float";
    case SType::Kind::Double:
        return "double";
    case SType::Kind::Int:
        return std::string(t.is_unsigned ? "unsigned int" : "int") +
               std::to_string(t.width);
    case SType::Kind::Address: {
        SType pointee;
        pointee.kind = t.pointee_kind;
        pointee.width = t.pointee_width;
        pointee.is_unsigned = t.pointee_unsigned;
        return "internal address of " + describe_type(pointee);
    }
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
            if (!std::isfinite(number) ||
                number < static_cast<double>(
                             std::numeric_limits<std::int64_t>::min()) ||
                number >= 9223372036854775808.0) {
                if (range_error != nullptr) *range_error = true;
                return 0;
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
            value = static_cast<double>(static_cast<std::int64_t>(bits));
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
#else
constexpr int kAbiArg1 = RDI;
constexpr int kAbiArg2 = RSI;
constexpr int kAbiArg3 = RDX;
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
};

// ---------------------------------------------------------------------------
// Compilation
// ---------------------------------------------------------------------------

struct Resolved {
    enum class Kind { Void, Scalar, Unsupported, Bad };
    Kind kind = Kind::Bad;
    SType scalar;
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
    std::vector<std::uint64_t> global_init;
    std::vector<std::uint32_t> init_sequence;
    std::vector<EntrySymbol> global_entries;
    std::vector<EntrySymbol> local_entries;
    std::vector<FunctionMeta> functions;
    std::vector<TrapInfo> traps;
    int step_trap = -1;
    int depth_trap = -1;
    int stack_trap = -1;
    std::vector<std::uint8_t> code;
    std::vector<FunctionRelocation> relocations;
    std::vector<std::uint64_t> function_addresses;
    void* executable = nullptr;
    std::size_t executable_size = 0;
};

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
    struct ModuleData {
        const backend::LoadedModule* module = nullptr;
        std::uint32_t function_base = 0;
        std::uint32_t global_base = 0;
        std::vector<std::uint32_t> signature_ids;
        std::unordered_map<std::uint64_t, Resolved> type_cache;
        std::unordered_set<std::uint64_t> resolving;
    };

    struct FuncData {
        std::uint32_t module = 0;
        std::uint32_t index = 0;
        std::uint32_t flat = 0;
        const backend::LoadedFunction* def = nullptr;
        std::uint32_t return_type_id = 0;
        bool is_void = true;
        SType return_type;
        std::uint32_t param_count = 0;
        std::vector<SType> param_types;
        std::uint32_t max_locals = 0;
        std::vector<SType> local_types;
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
    std::vector<std::uint64_t> global_init_;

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
        if (cached != m.type_cache.end()) return cached->second;
        if (!m.resolving.insert(type_id).second) {
            result.kind = Resolved::Kind::Bad;
            result.reason = "type id " + std::to_string(type_id) +
                            " is part of a recursive by-value type";
            return result;
        }
        const rcif::TypeRecord* record = m.module->types.find(type_id);
        if (record == nullptr) {
            m.resolving.erase(type_id);
            result.kind = Resolved::Kind::Bad;
            result.reason = "type id " + std::to_string(type_id) +
                            " is not in the module's TYPES table";
            m.type_cache.emplace(type_id, result);
            return result;
        }
        switch (record->kind) {
        case rcif::TypeKind::Void:
            result.kind = Resolved::Kind::Void;
            break;
        case rcif::TypeKind::Bool:
            result.kind = Resolved::Kind::Scalar;
            result.scalar = SType::make_bool();
            break;
        case rcif::TypeKind::Char:
        case rcif::TypeKind::Short:
        case rcif::TypeKind::Int:
        case rcif::TypeKind::Long: {
            std::uint8_t width = 32;
            if (record->kind == rcif::TypeKind::Char) width = 8;
            if (record->kind == rcif::TypeKind::Short) width = 16;
            if (record->kind == rcif::TypeKind::Long) width = 64;
            result.kind = Resolved::Kind::Scalar;
            result.scalar = SType::make_int(
                width, (record->flags & rcif::kTypeFlagUnsigned) != 0);
            break;
        }
        case rcif::TypeKind::Enum: {
            if (record->base_type_id == 0) {
                result.kind = Resolved::Kind::Scalar;
                result.scalar = SType::make_int(32, false);
                break;
            }
            Resolved base = resolve_type(module_index, record->base_type_id);
            if (base.kind == Resolved::Kind::Scalar && base.scalar.is_int()) {
                result = base;
            } else if (base.kind == Resolved::Kind::Unsupported ||
                       base.kind == Resolved::Kind::Bad) {
                result = base;
                result.reason = "enum base: " + result.reason;
            } else {
                result.kind = Resolved::Kind::Bad;
                result.reason = "enum type id " + std::to_string(type_id) +
                                " does not have an integer base type";
            }
            break;
        }
        case rcif::TypeKind::Nominal: {
            if (record->base_type_id == 0) {
                result.kind = Resolved::Kind::Bad;
                result.reason = "nominal type id " + std::to_string(type_id) +
                                " has no base type";
                break;
            }
            Resolved base = resolve_type(module_index, record->base_type_id);
            if (base.kind == Resolved::Kind::Scalar && base.scalar.is_scalar()) {
                result = base;
            } else if (base.kind == Resolved::Kind::Unsupported ||
                       base.kind == Resolved::Kind::Bad) {
                result = base;
                result.reason = "nominal base: " + result.reason;
            } else {
                result.kind = Resolved::Kind::Bad;
                result.reason = "nominal type id " + std::to_string(type_id) +
                                " does not have a scalar base type";
            }
            break;
        }
        case rcif::TypeKind::Float:
            result.kind = Resolved::Kind::Scalar;
            result.scalar = SType::make_float();
            break;
        case rcif::TypeKind::Double:
            result.kind = Resolved::Kind::Scalar;
            result.scalar = SType::make_double();
            break;
        case rcif::TypeKind::Pointer:
        case rcif::TypeKind::Reference:
        case rcif::TypeKind::RvalueReference:
            result.kind = Resolved::Kind::Unsupported;
            result.reason = "pointer/reference values are stage 2 (only internal "
                            "LOCAL_ADDR/GLOBAL_ADDR addresses are used)";
            break;
        case rcif::TypeKind::Function:
        case rcif::TypeKind::Method:
            result.kind = Resolved::Kind::Unsupported;
            result.reason = "function values are stage 2";
            break;
        case rcif::TypeKind::Array:
            result.kind = Resolved::Kind::Unsupported;
            result.reason = "array values are stage 2";
            break;
        case rcif::TypeKind::Struct:
        case rcif::TypeKind::Class:
            result.kind = Resolved::Kind::Unsupported;
            result.reason = "struct/class values are stage 2";
            break;
        default:
            result.kind = Resolved::Kind::Unsupported;
            result.reason = "type kind " +
                            std::to_string(static_cast<unsigned>(record->kind)) +
                            " is not part of the stage-1 JIT";
            break;
        }
        m.resolving.erase(type_id);
        m.type_cache.emplace(type_id, result);
        return result;
    }

    SType scalar_type(std::uint32_t module_index, std::uint64_t type_id,
                      const std::string& what) {
        Resolved resolved = resolve_type(module_index, type_id);
        switch (resolved.kind) {
        case Resolved::Kind::Scalar:
            return resolved.scalar;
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
        if (record->kind != rcif::TypeKind::Pointer) {
            raise(D37JIT::kErrUnsupported,
                  what + ": type id " + std::to_string(type_id) +
                      " is not a plain pointer type (reference/function "
                      "addresses are stage 2)");
        }
        if (record->base_type_id == 0) {
            raise(D37JIT::kErrBadType,
                  what + ": pointer type id " + std::to_string(type_id) +
                      " has no pointee type");
        }
        return scalar_type(module_index, record->base_type_id,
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
        if (resolved.kind == Resolved::Kind::Scalar &&
            (resolved.scalar.kind == SType::Kind::Bool ||
             resolved.scalar.kind == SType::Kind::Int)) {
            return resolved.scalar;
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
        std::size_t total = 0;
        for (const backend::LoadedModule& mod : program.modules) {
            total += mod.globals.size();
        }
        global_init_.assign(total, 0);
        for (std::size_t m = 0; m < program.modules.size(); ++m) {
            const backend::LoadedModule& mod = program.modules[m];
            const std::uint32_t base = module_global_base_[m];
            for (std::size_t g = 0; g < mod.globals.size(); ++g) {
                const backend::LoadedGlobal& global = mod.globals[g];
                const std::string what = "global " + std::to_string(g) +
                                         " of module " + std::to_string(m);
                SType type = scalar_type(static_cast<std::uint32_t>(m),
                                         global.type_id, what);
                std::uint64_t value = 0;
                switch (global.init_kind) {
                case rcif::GlobalInitKind::Zero:
                case rcif::GlobalInitKind::Function:
                    value = 0;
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
                    value = constant_bits_for(static_cast<std::uint32_t>(m),
                                              constant, type, what);
                    break;
                }
                default:
                    raise(D37JIT::kErrGlobalInit,
                          what + " has an unsupported initializer kind");
                }
                global_init_[base + g] = value;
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
                // behaves as void (the D37 VM treats it the same way).
                if (def.return_type_id == 0) {
                    f.is_void = true;
                    f.return_type = SType{};
                } else {
                    Resolved resolved = resolve_type(
                        static_cast<std::uint32_t>(module_index),
                        def.return_type_id);
                    if (resolved.kind == Resolved::Kind::Scalar) {
                        f.is_void = false;
                        f.return_type = resolved.scalar;
                    } else if (resolved.kind == Resolved::Kind::Void) {
                        f.is_void = true;
                        f.return_type = SType{};
                    } else if (resolved.kind == Resolved::Kind::Unsupported) {
                        raise(D37JIT::kErrUnsupported,
                              what + " return type: " + resolved.reason);
                    } else {
                        raise(D37JIT::kErrBadType,
                              what + " return type: " + resolved.reason);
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
                            f.param_types[parameter_items] = scalar_type(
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
        out_.global_init = global_init_;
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
                if (import.resolution ==
                    backend::LoadedImportResolution::ResolvedSymbol) {
                    raise(D37JIT::kErrUnsupported,
                          "module " + std::to_string(m) + " resolves import '" +
                              import.name +
                              "' to another module; cross-module resolved "
                              "imports are not supported by the stage-1 JIT");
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
        }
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
                    SType type = scalar_type(f.module, ins.b,
                                             what + " (local value)");
                    local_type(f.module, f, ins.a, type, what);
                    break;
                }
                case fmt::RCSOpcode::LOCAL_ADDR: {
                    SType pointee = pointer_pointee_type(f.module, ins.b,
                                                         what + " (LOCAL_ADDR)");
                    local_type(f.module, f, ins.a, pointee, what);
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
            SType type = scalar_type(f.module, ins.b, context + " PUSH_NULL");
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
            SType type = scalar_type(f.module, ins.b, context + " PUSH_CONST");
            const rcif::Constant& constant =
                mod.constants.constants[static_cast<std::size_t>(ins.a)];
            switch (constant.kind) {
            case rcif::ConstKind::Null:
            case rcif::ConstKind::I64:
            case rcif::ConstKind::U64:
                break;
            case rcif::ConstKind::F64:
                if (!type.is_float()) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": float/double constants are only supported "
                                    "with a float/double result type in the "
                                    "stage-2A JIT");
                }
                break;
            default:
                raise(D37JIT::kErrUnsupported,
                      context + ": string/bytes/typeref constants are stage 2");
            }
            push_value(stack, type);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::LOAD_LOCAL: {
            SType type = scalar_type(f.module, ins.b, context + " LOAD_LOCAL");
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
            SType type = scalar_type(f.module, ins.b, context + " STORE_LOCAL");
            require(1);
            SType value = pop_value(stack, context + " STORE_LOCAL");
            if (!value.is_scalar()) {
                raise(D37JIT::kErrUnsupported,
                      context + ": STORE_LOCAL of an internal address value is "
                                "not a stage-1 pointer feature");
            }
            if (!same_type(f.local_types[ins.a], type)) {
                raise(D37JIT::kErrBadType,
                      context + ": STORE_LOCAL type does not match the local "
                                "slot's recovered type");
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
            SType type = scalar_type(f.module, ins.b, context + " LOAD_GLOBAL");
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
            SType type = scalar_type(f.module, ins.b, context + " STORE_GLOBAL");
            if (!same_type(global_types(f.module, ins.a), type)) {
                raise(D37JIT::kErrBadGlobal,
                      context + ": STORE_GLOBAL type does not match the "
                                "global's declared type");
            }
            require(1);
            SType value = pop_value(stack, context + " STORE_GLOBAL");
            if (!value.is_scalar()) {
                raise(D37JIT::kErrUnsupported,
                      context + ": STORE_GLOBAL of an internal address value "
                                "is not a stage-1 pointer feature");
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
            if (!lhs.is_numeric() || !rhs.is_numeric()) {
                raise(D37JIT::kErrBadType,
                      context + ": arithmetic requires numeric operands, got " +
                          describe_type(lhs) + " and " + describe_type(rhs));
            }
            {
                const SType common = common_numeric(lhs, rhs);
                if (common.is_float() && opcode == fmt::RCSOpcode::MOD) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": floating-point remainder (MOD) is not "
                                    "part of the stage-2A JIT");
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
            } else {
                raise(D37JIT::kErrBadType,
                      context + ": equality requires two bools or two numeric "
                                "operands, got " + describe_type(lhs) + " and " +
                          describe_type(rhs));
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
                scalar_type(f.module, ins.a, context + " CONVERT target");
            require(1);
            const SType source = pop_value(stack, context + " CONVERT");
            if (!source.is_scalar()) {
                raise(D37JIT::kErrUnsupported,
                      context + ": conversion of an internal address is not a "
                                "stage-1 pointer feature");
            }
            if (ins.b != 0) {
                SType declared =
                    scalar_type(f.module, ins.b, context + " CONVERT source");
                if (!same_type(declared, source)) {
                    raise(D37JIT::kErrBadType,
                          context + ": CONVERT source type " +
                              describe_type(declared) +
                              " does not match the stack value type " +
                              describe_type(source));
                }
            }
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
            SType type = scalar_type(f.module, ins.b, context + " LOAD_IND");
            require(1);
            const SType address = pop_value(stack, context + " LOAD_IND");
            if (!address.is_address()) {
                raise(D37JIT::kErrBadType,
                      context + ": LOAD_IND operand is " +
                          describe_type(address) + ", not an internal address");
            }
            if (address.pointee_kind != type.kind ||
                address.pointee_width != type.width ||
                address.pointee_unsigned != type.is_unsigned) {
                raise(D37JIT::kErrBadType,
                      context + ": LOAD_IND type does not match the addressed "
                                "local/global type");
            }
            push_value(stack, type);
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::STORE_IND: {
            SType type = scalar_type(f.module, ins.b, context + " STORE_IND");
            require(2);
            const SType address = pop_value(stack, context + " STORE_IND");
            const SType value = pop_value(stack, context + " STORE_IND");
            if (!address.is_address()) {
                raise(D37JIT::kErrBadType,
                      context + ": STORE_IND operand is " +
                          describe_type(address) + ", not an internal address");
            }
            if (address.pointee_kind != type.kind ||
                address.pointee_width != type.width ||
                address.pointee_unsigned != type.is_unsigned) {
                raise(D37JIT::kErrBadType,
                      context + ": STORE_IND type does not match the addressed "
                                "local/global type");
            }
            if (!value.is_scalar()) {
                raise(D37JIT::kErrUnsupported,
                      context + ": STORE_IND of an internal address value is "
                                "not supported");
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
            if (ins.a != f.return_type_id) {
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
            if (!value.is_scalar()) {
                raise(D37JIT::kErrUnsupported,
                      context + ": returning an internal address value is not "
                                "a stage-1 pointer feature");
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
            for (std::uint32_t arg = 0; arg < ins.b; ++arg) {
                const SType value =
                    pop_value(stack, context + " CALL argument");
                if (!value.is_scalar()) {
                    raise(D37JIT::kErrUnsupported,
                          context + ": passing an internal address as a call "
                                    "argument is not a stage-1 pointer feature");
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
                raise(D37JIT::kErrUnsupported,
                      context + ": resolved cross-module import '" +
                          import.name + "' is not supported by the stage-1 JIT");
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
                      context + ": host::print of an internal address value is "
                                "not a stage-1 pointer feature");
            }
            push_value(stack, SType::make_int(32, false));
            next_successor();
            return finish();
        }

        case fmt::RCSOpcode::LOAD_FUNC:
        case fmt::RCSOpcode::CALL_INDIRECT:
        case fmt::RCSOpcode::CALL_METHOD:
        case fmt::RCSOpcode::CALL_VIRTUAL:
        case fmt::RCSOpcode::NEW_OBJECT:
        case fmt::RCSOpcode::NEW_ARRAY:
        case fmt::RCSOpcode::LOAD_FIELD:
        case fmt::RCSOpcode::STORE_FIELD:
        case fmt::RCSOpcode::LOAD_ELEM:
        case fmt::RCSOpcode::STORE_ELEM:
        case fmt::RCSOpcode::TEMP_ADDR:
        case fmt::RCSOpcode::FIELD_ADDR:
        case fmt::RCSOpcode::ELEM_ADDR:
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
        case fmt::RCSOpcode::DELETE:
        case fmt::RCSOpcode::SIZE_OF: {
            const char* name = fmt::rcs_opcode_name(opcode);
            raise(D37JIT::kErrUnsupported,
                  context + ": " + (name != nullptr ? name : "unknown opcode") +
                      " is not part of the stage-1 scalar JIT");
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
        const ModuleData& m = modules_[module_index];
        const backend::LoadedModule& mod = *m.module;
        return scalar_type(module_index, mod.globals[global_index].type_id,
                           "global " + std::to_string(global_index) +
                               " of module " + std::to_string(module_index));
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
            while (head < work.size()) {
                const std::size_t idx = work[head++];
                const std::vector<SType>& input = f.stack_before[idx];
                if (input.size() > f.max_stack) {
                    f.max_stack = static_cast<std::uint32_t>(input.size());
                }
                SimResult result = simulate(f, idx);
                if (result.out.size() > f.max_stack) {
                    f.max_stack = static_cast<std::uint32_t>(result.out.size());
                }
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

        const std::int32_t steps_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, steps));
        const std::int32_t depth_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, depth));
        const std::int32_t stop_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, stop));
        const std::int32_t exit_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, exit_code));
        const std::int32_t globals_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, globals));
        const std::int32_t stack_limit_off =
            static_cast<std::int32_t>(offsetof(JitRuntime, stack_limit));

        auto local_disp = [&](std::uint32_t slot) {
            return static_cast<std::int32_t>(16 + slot * 8);
        };
        auto stack_disp = [&](std::uint32_t slot) {
            return static_cast<std::int32_t>(16 + max_locals * 8 +
                                             (max_stack - 1 - slot) * 8);
        };
        auto lea_rax_rbp = [&](std::int32_t disp) { a.lea_rbp(RAX, disp); };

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
        a.cmp_r64_imm32(kAbiArg3, static_cast<std::int32_t>(f.param_count));
        label_ok = new_label();
        jcc_label(0x84, label_ok);  // je
        jmp_label(arity_stub);
        bind(label_ok);

        a.xor_r32_r32(RAX, RAX);
        for (std::uint32_t slot = 0; slot < max_locals; ++slot) {
            if (f.local_types[slot].kind != SType::Kind::Unknown) {
                // Zero the whole 8-byte cell: double/float locals (and long
                // locals) are read as 64-bit values.
                a.mov_mem_r64(RBP, -local_disp(slot), RAX);
            }
        }
        for (std::uint32_t i = 0; i < f.param_count; ++i) {
            if (f.param_types[i].kind == SType::Kind::Unknown) continue;
            a.mov_r64_mem(RAX, kAbiArg2, static_cast<std::int32_t>(i * 8));
            a.normalize_reg(RAX, f.param_types[i]);
            a.store_typed(RBP, -local_disp(i), f.param_types[i]);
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
                    a.movq_xmm_r64(XMM0, RAX);
                    a.mov_r64_imm64(RDX, 0x43E0000000000000ull);  // 2^63
                    a.movq_xmm_r64(XMM1, RDX);
                    a.ucomisd(XMM1, XMM0);  // 2^63 vs value
                    jcc_label(0x86, float_to_int_stub);  // jbe: >= or NaN
                    a.mov_r64_imm64(RDX, 0xC3E0000000000000ull);  // -2^63
                    a.movq_xmm_r64(XMM3, RDX);
                    a.ucomisd(XMM0, XMM3);  // value vs -2^63
                    jcc_label(0x82, float_to_int_stub);  // jb: < or NaN
                    a.cvttsd2si_r64(RAX, XMM0);
                }
                a.normalize_reg(RAX, target);
                return;
            case SType::Kind::Float:
            case SType::Kind::Double: {
                if (source.kind == SType::Kind::Bool ||
                    source.kind == SType::Kind::Int) {
                    // The VM converts the stored integer bit pattern as a
                    // signed 64-bit integer (even for unsigned source types).
                    a.cvtsi2sd_r64(XMM0, RAX);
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
            const std::uint32_t depth =
                static_cast<std::uint32_t>(f.stack_before[idx].size());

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
                SType type = scalar(ins.b, "PUSH_NULL");
                (void)type;
                a.xor_r32_r32(RAX, RAX);
                store_slot(depth);
                break;
            }

            case fmt::RCSOpcode::PUSH_CONST: {
                SType type = scalar(ins.b, "PUSH_CONST");
                const rcif::Constant& constant =
                    mod.constants.constants[static_cast<std::size_t>(ins.a)];
                const std::uint64_t bits = constant_bits_for(
                    f.module, constant, type,
                    context + " instruction " + std::to_string(idx) +
                        " PUSH_CONST");
                a.mov_r64_imm64(RAX, bits);
                store_slot(depth);
                break;
            }

            case fmt::RCSOpcode::LOAD_LOCAL: {
                SType type = scalar(ins.b, "LOAD_LOCAL");
                a.load_typed(RBP, -local_disp(ins.a), type);
                store_slot(depth);
                break;
            }

            case fmt::RCSOpcode::STORE_LOCAL: {
                SType type = scalar(ins.b, "STORE_LOCAL");
                const SType source = f.stack_before[idx].back();
                load_slot(depth - 1);
                convert_rax(source, type);
                a.store_typed(RBP, -local_disp(ins.a), type);
                break;
            }

            case fmt::RCSOpcode::LOAD_GLOBAL: {
                SType type = scalar(ins.b, "LOAD_GLOBAL");
                a.mov_r64_mem(RDX, RBX, globals_off);
                a.load_typed(RDX,
                             static_cast<std::int32_t>((global_base + ins.a) * 8),
                             type);
                store_slot(depth);
                break;
            }

            case fmt::RCSOpcode::STORE_GLOBAL: {
                SType type = scalar(ins.b, "STORE_GLOBAL");
                const SType source = f.stack_before[idx].back();
                load_slot(depth - 1);
                convert_rax(source, type);
                a.mov_r64_mem(RDX, RBX, globals_off);
                a.store_typed(RDX,
                              static_cast<std::int32_t>((global_base + ins.a) * 8),
                              type);
                break;
            }

            case fmt::RCSOpcode::DUP:
                load_slot(depth - 1);
                store_slot(depth);
                break;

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
                SType target = scalar(ins.a, "CONVERT target");
                const SType source = f.stack_before[idx].back();
                load_slot(depth - 1);
                convert_rax(source, target);
                store_slot(depth - 1);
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
                load_slot(0);
                convert_rax(source, f.return_type);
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

            case fmt::RCSOpcode::CALL: {
                const FuncData& callee =
                    functions_[module.function_base + ins.a];
                const std::uint32_t argc = ins.b;
                const std::uint32_t base = depth - argc;
                for (std::uint32_t arg = 0; arg < argc; ++arg) {
                    const SType source = f.stack_before[idx][base + arg];
                    load_slot(base + arg);
                    if (callee.param_types[arg].kind != SType::Kind::Unknown) {
                        convert_rax(source, callee.param_types[arg]);
                    }
                    store_slot(base + arg);
                }
                a.mov_r64_r64(kAbiArg1, RBX);
                if (argc == 0) {
                    a.xor_r32_r32(kAbiArg2, kAbiArg2);
                } else {
                    a.lea_rbp(kAbiArg2, -stack_disp(base));
                }
                a.mov_r32_imm32(kAbiArg3, argc);
                // mov rax, imm64(callee address); patched after allocation.
                a.mov_r64_imm64(RAX, 0);
                local_relocations.push_back(FunctionRelocation{
                    a.size() - 8, callee.flat});
                a.call_r64(RAX);
                a.cmp_mem_imm32(RBX, stop_off, 0);
                jcc_label(0x85, bail_label);  // jne
                if (!callee.is_void) store_slot(base);
                break;
            }

            case fmt::RCSOpcode::CALL_EXT: {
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

            case fmt::RCSOpcode::LOCAL_ADDR:
                lea_rax_rbp(-local_disp(ins.a));
                store_slot(depth);
                break;

            case fmt::RCSOpcode::GLOBAL_ADDR:
                a.mov_r64_mem(RAX, RBX, globals_off);
                a.add_rax_imm32(
                    static_cast<std::int32_t>((global_base + ins.a) * 8));
                store_slot(depth);
                break;

            case fmt::RCSOpcode::LOAD_IND: {
                SType type = scalar(ins.b, "LOAD_IND");
                load_slot_reg(RDX, depth - 1);
                a.load_typed(RDX, 0, type);
                store_slot(depth - 1);
                break;
            }

            case fmt::RCSOpcode::STORE_IND: {
                SType type = scalar(ins.b, "STORE_IND");
                const std::vector<SType>& in = f.stack_before[idx];
                const SType source = in[in.size() - 2];
                load_slot(depth - 2);
                // The VM converts the stored scalar to the addressed type
                // (bool conversion is not just a truncation), so convert
                // before writing the typed-width bytes.
                convert_rax(source, type);
                load_slot_reg(RDX, depth - 1);
                a.store_typed(RDX, 0, type);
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
        std::uint32_t frame =
            8 + (max_locals + max_stack) * 8 + 32;  // rbx slot + slots + shadow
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
    std::vector<std::uint64_t> globals;

    Impl(const backend::LoadedProgram& loaded, D37JIT::PrintFunction print) {
        context.print = std::move(print);
        CompileUnit unit(loaded);
        program = unit.compile();
        if (!program.ok) return;
        context.traps = program.traps;
        context.step_trap = program.step_trap;
        context.depth_trap = program.depth_trap;
        context.stack_trap = program.stack_trap;
        if (!publish()) {
            release();
            program.ok = false;
            program.error_code = D37JIT::kErrAlloc;
            program.error_message =
                "could not allocate or protect the executable code page";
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
        return fn(&runtime, nullptr, 0);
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

    impl.globals = program.global_init;
    impl.runtime.globals = impl.globals.empty() ? nullptr : impl.globals.data();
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
