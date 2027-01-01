#ifndef RC_FORMAT_ISA_HPP
#define RC_FORMAT_ISA_HPP

// D37 RCS bytecode ISA encoding layer.
//
// D37 §3 fixes the 12-byte instruction and §5 fixes the opcode names,
// groups and operand roles.  §5 says the numeric assignment is frozen in
// "rcs_isa.h"; in this C++ toolchain the frozen registry lives here
// (rc/format/isa.hpp).  The numbering below is the implementation freeze:
// contiguous 0..67 in D37 §5 group and listing order, plus the additive
// UNREACHABLE=68 and ARRAY_LENGTH=69 described below.  Do not renumber
// existing entries; D37 requires an ISA major-version bump for any reordering.
//
// M0 F1 repair: UNREACHABLE (68) is appended after the D37 §5 set.  It is an
// unconditional runtime trap used for a non-void function that reaches its
// implicit end (runtime error E_RUNTIME_NO_RETURN).  It is additive only: the
// D37 §5 names keep their numbers, and no existing program changes meaning.

#include "rc/format/binary.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace rc::format {

// ---------------------------------------------------------------------------
// D37 §3 encoding
//
//   op = opcode:8 | flags:8 | aux:16      (opcode in bits 0..7)
//   a  = primary operand
//   b  = secondary operand
//
// Every 32-bit field is little-endian on disk, so one instruction is the
// 12 bytes: opcode, flags, aux lo, aux hi, a (4 bytes), b (4 bytes).
// ---------------------------------------------------------------------------

constexpr std::size_t kRcsInstrSize = 12;

// Win32's <windows.h> defines DELETE as an access-mask macro, while D37
// fixes the opcode name DELETE.  Hide the macro only while the enumerator is
// declared and restore it immediately afterwards; callers that need to spell
// RCSOpcode::DELETE after <windows.h> must #undef DELETE themselves.
#ifdef DELETE
#pragma push_macro("DELETE")
#undef DELETE
#define RC_FORMAT_ISA_RESTORE_DELETE 1
#endif

// Frozen opcode registry.  Numbers are fixed here; the comments record the
// D37 §5 number map (group, then listing order inside the group).
enum class RCSOpcode : std::uint8_t {
    // D37 §5.1  stack / local / global  (0..10)
    NOP = 0,
    PUSH_NULL = 1,
    PUSH_CONST = 2,
    LOAD_LOCAL = 3,
    STORE_LOCAL = 4,
    LOAD_GLOBAL = 5,
    STORE_GLOBAL = 6,
    DUP = 7,
    POP = 8,
    SWAP = 9,
    LOAD_FUNC = 10,

    // D37 §5.2  arithmetic / bit / compare / logic  (11..30)
    ADD = 11,
    SUB = 12,
    MUL = 13,
    DIV = 14,
    MOD = 15,
    NEG = 16,
    BAND = 17,
    BOR = 18,
    BXOR = 19,
    BNOT = 20,
    SHL = 21,
    SHR = 22,
    USHR = 23,
    EQ = 24,
    NE = 25,
    LT = 26,
    GT = 27,
    LE = 28,
    GE = 29,
    NOT = 30,

    // D37 §5.3  control  (31..36)
    JMP = 31,
    JZ = 32,
    JNZ = 33,
    RET = 34,
    RET_VOID = 35,
    EXIT = 36,

    // D37 §5.4  call  (37..41)
    CALL = 37,
    CALL_METHOD = 38,
    CALL_VIRTUAL = 39,
    CALL_EXT = 40,
    CALL_INDIRECT = 41,

    // D37 §5.5  object / array / address  (42..52)
    // M1D-B2b conventions: NEW_OBJECT has a = allocated object type id, b = 0,
    // and pushes its zero-initialized address (class/struct, scalar, pointer or
    // enum). NEW_ARRAY has a = element type id, b = 0, pops the integral
    // runtime element count and pushes the first-element address; count is on
    // the stack (this ISA's stack form takes precedence over the D37 §6 table's
    // "count slot" role). Both allocations are one live-heap entry released by
    // DELETE, which accepts any pointer to an object/array allocated by these
    // two instructions.
    NEW_OBJECT = 42,
    NEW_ARRAY = 43,
    LOAD_FIELD = 44,
    STORE_FIELD = 45,
    LOAD_ELEM = 46,
    STORE_ELEM = 47,
    LOCAL_ADDR = 48,
    GLOBAL_ADDR = 49,
    TEMP_ADDR = 50,
    FIELD_ADDR = 51,
    ELEM_ADDR = 52,

    // D37 §5.6  static  (53..58)
    LOAD_STATIC = 53,
    STORE_STATIC = 54,
    STATIC_ADDR = 55,
    STATIC_GUARD = 56,
    STATIC_DONE = 57,
    STATIC_FAIL = 58,

    // D37 §5.7  value / lifetime  (59..67)
    COPY = 59,
    MOVE = 60,
    DESTROY = 61,
    CONVERT = 62,
    CHECK_NULL = 63,
    LOAD_IND = 64,
    STORE_IND = 65,
    DELETE = 66,
    SIZE_OF = 67,

    // M0 F1 additive extension (not in D37 §5 v1.1): unconditional trap for a
    // non-void function reaching its implicit end; raises
    // E_RUNTIME_NO_RETURN.  a = b = 0, no flags, no stack effect, no successor.
    UNREACHABLE = 68,

    // M1D-B2b new-class-array extension (additive, after UNREACHABLE): pop a
    // pointer/reference to a live NEW_OBJECT/NEW_ARRAY allocation and push its
    // element count as an unsigned-normalized 64-bit integer (D17 long).  A
    // NEW_OBJECT allocation has length 1, a NEW_ARRAY allocation has the
    // runtime element count (0 is a valid length).  a = b = 0.  A null, local,
    // stale, interior or foreign pointer is rejected with
    // E_RUNTIME_BAD_DELETE; D17 delete lowering calls this before running any
    // destructor so an invalid class-pointer delete never observes a
    // destructor.  See D17 ARRAY_LENGTH for the matching typed instruction.
    ARRAY_LENGTH = 69,
};

#ifdef RC_FORMAT_ISA_RESTORE_DELETE
#pragma pop_macro("DELETE")
#undef RC_FORMAT_ISA_RESTORE_DELETE
#endif

constexpr std::uint8_t kRcsOpcodeCount = 70;

static_assert(static_cast<std::uint8_t>(RCSOpcode::NOP) == 0,
              "D37 opcode registry must start at 0");
static_assert(static_cast<unsigned>(RCSOpcode::UNREACHABLE) + 1u == 69,
              "UNREACHABLE stays at 68 in the D37 opcode registry");
static_assert(static_cast<unsigned>(RCSOpcode::ARRAY_LENGTH) + 1u ==
                  kRcsOpcodeCount,
              "D37 opcode registry must remain contiguous through ARRAY_LENGTH");

// D37 §3 flags.  v1 uses only bit0/bit1; bit2 (wide), bit3 (tail) and
// bits 4..7 are reserved in v1, so verification accepts only these two bits.
constexpr std::uint8_t kRcsFlagSigned = 0x01u;
constexpr std::uint8_t kRcsFlagChecked = 0x02u;
constexpr std::uint8_t kRcsFlagV1Mask = kRcsFlagSigned | kRcsFlagChecked;

// Field positions inside the packed op word.
constexpr std::uint32_t kRcsOpcodeMask = 0xFFu;
constexpr std::uint32_t kRcsFlagsMask = 0xFF00u;
constexpr std::uint32_t kRcsAuxMask = 0xFFFF0000u;
constexpr unsigned kRcsFlagsShift = 8u;
constexpr unsigned kRcsAuxShift = 16u;

struct RCSInstr {
    std::uint32_t op = 0;  // opcode:8 | flags:8 | aux:16
    std::uint32_t a = 0;   // primary operand
    std::uint32_t b = 0;   // secondary operand
};

static_assert(sizeof(RCSInstr) == kRcsInstrSize,
              "D37 I1: RCSInstr must be exactly 12 bytes");
static_assert(offsetof(RCSInstr, op) == 0, "RCSInstr.op must be at offset 0");
static_assert(offsetof(RCSInstr, a) == 4, "RCSInstr.a must be at offset 4");
static_assert(offsetof(RCSInstr, b) == 8, "RCSInstr.b must be at offset 8");

// Word <-> fields.  opcode occupies the low byte, then flags, then aux.
constexpr std::uint32_t rcs_pack_op(std::uint8_t opcode, std::uint8_t flags,
                                    std::uint16_t aux) noexcept {
    return static_cast<std::uint32_t>(opcode) |
           (static_cast<std::uint32_t>(flags) << kRcsFlagsShift) |
           (static_cast<std::uint32_t>(aux) << kRcsAuxShift);
}

constexpr std::uint8_t rcs_opcode_of(std::uint32_t word) noexcept {
    return static_cast<std::uint8_t>(word & kRcsOpcodeMask);
}

constexpr std::uint8_t rcs_flags_of(std::uint32_t word) noexcept {
    return static_cast<std::uint8_t>((word & kRcsFlagsMask) >> kRcsFlagsShift);
}

constexpr std::uint16_t rcs_aux_of(std::uint32_t word) noexcept {
    return static_cast<std::uint16_t>((word & kRcsAuxMask) >> kRcsAuxShift);
}

// Instruction field inspection.
constexpr std::uint8_t rcs_opcode(const RCSInstr& instr) noexcept {
    return rcs_opcode_of(instr.op);
}

constexpr std::uint8_t rcs_flags(const RCSInstr& instr) noexcept {
    return rcs_flags_of(instr.op);
}

constexpr std::uint16_t rcs_aux(const RCSInstr& instr) noexcept {
    return rcs_aux_of(instr.op);
}

// Instruction construction.  The typed form names a frozen opcode; the raw
// form accepts any byte and exists for decoding/diagnostics tests.
constexpr RCSInstr rcs_make_instr(RCSOpcode opcode, std::uint8_t flags = 0,
                                  std::uint16_t aux = 0, std::uint32_t a = 0,
                                  std::uint32_t b = 0) noexcept {
    return RCSInstr{rcs_pack_op(static_cast<std::uint8_t>(opcode), flags, aux), a, b};
}

constexpr RCSInstr rcs_make_raw_instr(std::uint8_t opcode, std::uint8_t flags,
                                      std::uint16_t aux, std::uint32_t a,
                                      std::uint32_t b) noexcept {
    return RCSInstr{rcs_pack_op(opcode, flags, aux), a, b};
}

// Registry helpers.  The name table is the D37 §5 set; unknown bytes return
// nullptr from rcs_opcode_name().
constexpr bool rcs_opcode_known(std::uint8_t opcode) noexcept {
    return opcode < kRcsOpcodeCount;
}

const char* rcs_opcode_name(std::uint8_t opcode) noexcept;

inline const char* rcs_opcode_name(RCSOpcode opcode) noexcept {
    return rcs_opcode_name(static_cast<std::uint8_t>(opcode));
}

// ---------------------------------------------------------------------------
// Stream codec
//
// The codec is raw: it preserves any bit pattern.  Validity (known opcode,
// v1 flags, jump and operand bounds) belongs to rcs_verify_stream().
// ---------------------------------------------------------------------------

void rcs_append_instr(Bytes& out, const RCSInstr& instr);

Bytes rcs_encode_instr(const RCSInstr& instr);

// `code` must point to `count` instructions unless count is 0.
Bytes rcs_encode_stream(const RCSInstr* code, std::size_t count);
Bytes rcs_encode_stream(const std::vector<RCSInstr>& code);

// Decode exactly one 12-byte instruction from the reader.  On failure the
// reader is marked failed and `out` is left untouched.
bool rcs_decode_instr(Reader& reader, RCSInstr& out);

// Decode a complete instruction stream.  A size that is not a multiple of
// 12 bytes is rejected.  `out` is written only on success; when `detail` is
// given it is cleared on success and receives a reason on failure.
bool rcs_decode_stream(const std::uint8_t* data, std::size_t size,
                       std::vector<RCSInstr>& out, std::string* detail = nullptr);
bool rcs_decode_stream(const Bytes& data, std::vector<RCSInstr>& out,
                       std::string* detail = nullptr);

// ---------------------------------------------------------------------------
// Minimal structural verification (D37 §11)
//
// Checks performed here:
//   * 12-byte instruction boundaries (enforced by rcs_decode_stream());
//   * opcode is one of the 68 frozen D37 §5 names;
//   * flags uses only the v1 bits 0x01/0x02;
//   * JMP/JZ/JNZ `a` is an absolute instruction index inside the stream
//     (0 <= a < instruction count);
//   * optional table bounds for the operand roles documented in D37 §6.
//
// Target-independent: no address, word size, target id or host state is
// consulted.  This pass deliberately does not check stack shape, types,
// call signatures, `b` operands, `aux`, per-opcode flag legality,
// max_stack/max_locals, or reachability.  Those belong to the later type
// verifier.  D37 does not define the method-id table used by
// CALL_METHOD/CALL_VIRTUAL, so method ids are checked only when the caller
// supplies method_count.  CALL_INDIRECT `a` is a "function value slot"
// (D37 §6) whose index space D37 does not define, so it is not checked.
// ---------------------------------------------------------------------------

enum class RCSVerifyError : std::uint8_t {
    None = 0,
    UnknownOpcode,
    ReservedFlags,
    JumpTargetOutOfRange,
    ConstantIndexOutOfRange,
    LocalIndexOutOfRange,
    GlobalIndexOutOfRange,
    FunctionIndexOutOfRange,
    ImportIndexOutOfRange,
    MethodIndexOutOfRange,
};

// Each optional is the number of entries in the corresponding module-local
// table; a referenced index must be strictly less than that count.  A
// missing optional means the verifier was not given that table and skips
// that check.  local_count is D37 §7's max_locals (number of local slots).
// method_count is caller-defined: D37 does not define the method table.
struct RCSVerifyLimits {
    std::optional<std::uint32_t> constant_count;
    std::optional<std::uint32_t> local_count;
    std::optional<std::uint32_t> global_count;
    std::optional<std::uint32_t> function_count;
    std::optional<std::uint32_t> import_count;
    std::optional<std::uint32_t> method_count;
};

struct RCSVerifyResult {
    bool ok = true;
    RCSVerifyError error = RCSVerifyError::None;
    std::size_t pc = 0;    // failing instruction index; 0 when ok
    std::string detail;    // human-readable; empty when ok
    explicit operator bool() const noexcept { return ok; }
};

RCSVerifyResult rcs_verify_stream(const RCSInstr* code, std::size_t count,
                                  const RCSVerifyLimits& limits = RCSVerifyLimits{});
RCSVerifyResult rcs_verify_stream(const std::vector<RCSInstr>& code,
                                  const RCSVerifyLimits& limits = RCSVerifyLimits{});

const char* rcs_verify_error_name(RCSVerifyError error) noexcept;

} // namespace rc::format

#endif
