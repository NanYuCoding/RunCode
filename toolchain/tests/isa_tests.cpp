// D37 RCS bytecode ISA encoding-layer tests.
//
// Self-contained: no test framework.  Build with isa.cpp, e.g.
//   g++ -std=c++17 -Itoolchain/format/include
//       toolchain/format/src/isa.cpp toolchain/tests/isa_tests.cpp
//       -o toolchain/build/isa_format_tests.exe
//
// Prints only failures and one summary line; returns nonzero on failure.

#include "rc/format/isa.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using rc::format::Bytes;
using rc::format::Reader;
using rc::format::RCSInstr;
using rc::format::RCSOpcode;
using rc::format::RCSVerifyError;
using rc::format::RCSVerifyLimits;
using rc::format::RCSVerifyResult;
using rc::format::kRcsFlagChecked;
using rc::format::kRcsFlagSigned;
using rc::format::kRcsInstrSize;
using rc::format::kRcsOpcodeCount;
using rc::format::rcs_append_instr;
using rc::format::rcs_aux;
using rc::format::rcs_decode_instr;
using rc::format::rcs_decode_stream;
using rc::format::rcs_encode_instr;
using rc::format::rcs_encode_stream;
using rc::format::rcs_flags;
using rc::format::rcs_make_instr;
using rc::format::rcs_make_raw_instr;
using rc::format::rcs_opcode;
using rc::format::rcs_opcode_known;
using rc::format::rcs_opcode_name;
using rc::format::rcs_pack_op;
using rc::format::rcs_verify_error_name;
using rc::format::rcs_verify_stream;

// Freeze anchors for the numeric opcode mapping (D37 §5 group/listing order).
static_assert(sizeof(RCSInstr) == 12, "D37 I1: RCSInstr must be 12 bytes");
static_assert(kRcsInstrSize == 12, "D37 I1: instruction size must be 12 bytes");
static_assert(kRcsOpcodeCount == 70,
              "D37 §5 name set has 68 opcodes plus the additive UNREACHABLE "
              "(68) and ARRAY_LENGTH (69) opcodes");
static_assert(static_cast<std::uint8_t>(RCSOpcode::NOP) == 0, "NOP = 0");
static_assert(static_cast<std::uint8_t>(RCSOpcode::LOAD_FUNC) == 10, "LOAD_FUNC = 10");
static_assert(static_cast<std::uint8_t>(RCSOpcode::ADD) == 11, "ADD = 11");
static_assert(static_cast<std::uint8_t>(RCSOpcode::NOT) == 30, "NOT = 30");
static_assert(static_cast<std::uint8_t>(RCSOpcode::JMP) == 31, "JMP = 31");
static_assert(static_cast<std::uint8_t>(RCSOpcode::EXIT) == 36, "EXIT = 36");
static_assert(static_cast<std::uint8_t>(RCSOpcode::CALL) == 37, "CALL = 37");
static_assert(static_cast<std::uint8_t>(RCSOpcode::CALL_INDIRECT) == 41, "CALL_INDIRECT = 41");
static_assert(static_cast<std::uint8_t>(RCSOpcode::NEW_OBJECT) == 42, "NEW_OBJECT = 42");
static_assert(static_cast<std::uint8_t>(RCSOpcode::ELEM_ADDR) == 52, "ELEM_ADDR = 52");
static_assert(static_cast<std::uint8_t>(RCSOpcode::LOAD_STATIC) == 53, "LOAD_STATIC = 53");
static_assert(static_cast<std::uint8_t>(RCSOpcode::STATIC_FAIL) == 58, "STATIC_FAIL = 58");
static_assert(static_cast<std::uint8_t>(RCSOpcode::COPY) == 59, "COPY = 59");
static_assert(static_cast<std::uint8_t>(RCSOpcode::SIZE_OF) == 67, "SIZE_OF = 67");
static_assert(static_cast<std::uint8_t>(RCSOpcode::UNREACHABLE) == 68,
              "UNREACHABLE = 68 (M0 F1 additive trap)");
static_assert(static_cast<std::uint8_t>(RCSOpcode::ARRAY_LENGTH) == 69,
              "ARRAY_LENGTH = 69 (M1D-B2b additive heap-length query)");

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool condition, const char* expression, const char* file, int line) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("FAIL %s:%d: %s\n", file, line, expression);
    }
}

#define CHECK(condition) check((condition), #condition, __FILE__, __LINE__)

bool same_instr(const RCSInstr& lhs, const RCSInstr& rhs) {
    return lhs.op == rhs.op && lhs.a == rhs.a && lhs.b == rhs.b;
}

void test_layout_and_packing() {
    CHECK(sizeof(RCSInstr) == 12);
    CHECK(offsetof(RCSInstr, op) == 0);
    CHECK(offsetof(RCSInstr, a) == 4);
    CHECK(offsetof(RCSInstr, b) == 8);

    const RCSInstr zero{};
    CHECK(zero.op == 0);
    CHECK(zero.a == 0);
    CHECK(zero.b == 0);
    CHECK(rcs_opcode(zero) == 0);
    CHECK(rcs_flags(zero) == 0);
    CHECK(rcs_aux(zero) == 0);

    // opcode:8 | flags:8 | aux:16, opcode in the low byte.
    const RCSInstr packed =
        rcs_make_instr(RCSOpcode::PUSH_CONST, 0x03, 0xABCD, 0x11223344u, 0x55667788u);
    CHECK(rcs_opcode(packed) == 2);
    CHECK(rcs_flags(packed) == 0x03);
    CHECK(rcs_aux(packed) == 0xABCD);
    CHECK(packed.op == 0xABCD0302u);
    CHECK(packed.a == 0x11223344u);
    CHECK(packed.b == 0x55667788u);

    // Boundary values: all field bits set.
    const RCSInstr all_ones =
        rcs_make_raw_instr(0xFF, 0xFF, 0xFFFF, 0xFFFFFFFFu, 0xFFFFFFFFu);
    CHECK(all_ones.op == 0xFFFFFFFFu);
    CHECK(rcs_opcode(all_ones) == 0xFF);
    CHECK(rcs_flags(all_ones) == 0xFF);
    CHECK(rcs_aux(all_ones) == 0xFFFF);
    CHECK(all_ones.a == 0xFFFFFFFFu);
    CHECK(all_ones.b == 0xFFFFFFFFu);

    CHECK(rcs_pack_op(0x00, 0x00, 0x0000) == 0x00000000u);
    CHECK(rcs_pack_op(0xFF, 0xFF, 0xFFFF) == 0xFFFFFFFFu);
    CHECK(rcs_pack_op(0x12, 0x34, 0xABCD) == 0xABCD3412u);
}

void test_flags() {
    const RCSInstr valid[] = {
        rcs_make_instr(RCSOpcode::NOP, 0x00),
        rcs_make_instr(RCSOpcode::NOP, kRcsFlagSigned),
        rcs_make_instr(RCSOpcode::NOP, kRcsFlagChecked),
        rcs_make_instr(RCSOpcode::NOP, kRcsFlagSigned | kRcsFlagChecked),
    };
    for (const RCSInstr& instr : valid) {
        CHECK(rcs_verify_stream(&instr, 1).ok);
    }

    // bit2 (wide), bit3 (tail) and bits 4..7 are all reserved in v1.
    const std::uint8_t invalid_flags[] = {0x04, 0x08, 0x10, 0x80, 0xFF};
    for (const std::uint8_t flags : invalid_flags) {
        const RCSInstr instr = rcs_make_instr(RCSOpcode::NOP, flags);
        const RCSVerifyResult result = rcs_verify_stream(&instr, 1);
        CHECK(!result.ok);
        CHECK(result.error == RCSVerifyError::ReservedFlags);
        CHECK(result.pc == 0);
        CHECK(!result.detail.empty());
    }

    // Flags survive the codec bit-for-bit (validity is the verifier's job).
    const RCSInstr flagged =
        rcs_make_instr(RCSOpcode::ADD, kRcsFlagSigned | kRcsFlagChecked, 0x1234, 7, 8);
    const Bytes bytes = rcs_encode_instr(flagged);
    Reader reader(bytes);
    RCSInstr decoded;
    CHECK(rcs_decode_instr(reader, decoded));
    CHECK(same_instr(flagged, decoded));
    CHECK(rcs_flags(decoded) == 0x03);
}

void test_encoding() {
    // Exact little-endian byte layout, including the packed op word.
    const RCSInstr instr =
        rcs_make_instr(RCSOpcode::PUSH_CONST, 0x01, 0x1234u, 0x04030201u, 0x0C0B0A09u);
    const std::uint8_t expected[] = {
        0x02, 0x01, 0x34, 0x12,  // op word 0x12340102
        0x01, 0x02, 0x03, 0x04,  // a = 0x04030201
        0x09, 0x0A, 0x0B, 0x0C,  // b = 0x0C0B0A09
    };
    const Bytes encoded = rcs_encode_instr(instr);
    CHECK(encoded.size() == 12);
    CHECK(std::memcmp(encoded.data(), expected, sizeof(expected)) == 0);

    Bytes appended;
    rcs_append_instr(appended, instr);
    CHECK(appended == encoded);

    // Boundary encodings: all bits set and all bits clear.
    const RCSInstr all_ones =
        rcs_make_raw_instr(0xFF, 0xFF, 0xFFFF, 0xFFFFFFFFu, 0xFFFFFFFFu);
    CHECK(rcs_encode_instr(all_ones) == Bytes(12, 0xFF));
    CHECK(rcs_encode_instr(RCSInstr{}) == Bytes(12, 0x00));
}

void test_roundtrip() {
    // Every frozen opcode with boundary operand/aux/flag values.
    std::vector<RCSInstr> original;
    original.reserve(kRcsOpcodeCount + 4);
    for (std::uint32_t index = 0; index < kRcsOpcodeCount; ++index) {
        original.push_back(rcs_make_raw_instr(
            static_cast<std::uint8_t>(index),
            static_cast<std::uint8_t>(index & 0x03u),
            static_cast<std::uint16_t>((0x1234u + index * 0x0101u) & 0xFFFFu),
            0x80000000u | index, 0xFFFFFFFEu - index));
    }
    // Boundary instruction shapes.
    original.push_back(RCSInstr{});
    original.push_back(rcs_make_raw_instr(0xFF, 0xFF, 0xFFFF, 0xFFFFFFFFu, 0xFFFFFFFFu));
    original.push_back(rcs_make_raw_instr(0x00, 0x03, 0x0000u, 0x80000000u, 0x7FFFFFFFu));
    original.push_back(rcs_make_instr(RCSOpcode::SIZE_OF, 0x02, 0xFFFFu, 0xFFFFFFFFu, 0u));

    const Bytes encoded = rcs_encode_stream(original);
    CHECK(encoded.size() == original.size() * 12);
    CHECK(rcs_encode_stream(original.data(), original.size()) == encoded);

    std::vector<RCSInstr> decoded;
    std::string detail = "stale";
    CHECK(rcs_decode_stream(encoded, decoded, &detail));
    CHECK(detail.empty());
    CHECK(decoded.size() == original.size());
    for (std::size_t index = 0; index < original.size(); ++index) {
        CHECK(same_instr(decoded[index], original[index]));
    }

    std::vector<RCSInstr> decoded_pointer;
    CHECK(rcs_decode_stream(encoded.data(), encoded.size(), decoded_pointer));
    CHECK(decoded_pointer.size() == original.size());

    // Reader-based single-instruction decoding.
    Reader reader(encoded);
    RCSInstr instr;
    std::size_t consumed = 0;
    while (reader.remaining() != 0) {
        CHECK(rcs_decode_instr(reader, instr));
        CHECK(same_instr(instr, original[consumed]));
        ++consumed;
    }
    CHECK(consumed == original.size());

    // A failed single decode marks the reader and leaves the output alone.
    Reader short_reader(encoded.data(), 11);
    RCSInstr untouched = rcs_make_instr(RCSOpcode::DUP);
    CHECK(!rcs_decode_instr(short_reader, untouched));
    CHECK(short_reader.failed());
    CHECK(same_instr(untouched, rcs_make_instr(RCSOpcode::DUP)));
}

void test_stream_errors() {
    // Empty stream is well-formed.
    std::vector<RCSInstr> empty_decoded;
    std::string detail = "stale";
    CHECK(rcs_decode_stream(Bytes{}, empty_decoded, &detail));
    CHECK(empty_decoded.empty());
    CHECK(detail.empty());
    CHECK(rcs_encode_stream(std::vector<RCSInstr>{}).empty());

    // Non-multiple-of-12 sizes are rejected and the output is preserved.
    std::vector<RCSInstr> output = {rcs_make_instr(RCSOpcode::NOP)};
    const RCSInstr before = output.front();
    const Bytes eleven(11, 0);
    CHECK(!rcs_decode_stream(eleven, output, &detail));
    CHECK(!detail.empty());
    CHECK(output.size() == 1);
    CHECK(same_instr(output.front(), before));
    const Bytes thirteen(13, 0);
    CHECK(!rcs_decode_stream(thirteen, output, &detail));
    CHECK(output.size() == 1);
    CHECK(!rcs_decode_stream(static_cast<const std::uint8_t*>(nullptr), 1, output, &detail));
    CHECK(!detail.empty());
}

void test_opcode_registry() {
    const char* const expected_names[] = {
        // D37 §5.1
        "NOP", "PUSH_NULL", "PUSH_CONST", "LOAD_LOCAL", "STORE_LOCAL",
        "LOAD_GLOBAL", "STORE_GLOBAL", "DUP", "POP", "SWAP", "LOAD_FUNC",
        // D37 §5.2
        "ADD", "SUB", "MUL", "DIV", "MOD", "NEG",
        "BAND", "BOR", "BXOR", "BNOT", "SHL", "SHR", "USHR",
        "EQ", "NE", "LT", "GT", "LE", "GE", "NOT",
        // D37 §5.3
        "JMP", "JZ", "JNZ", "RET", "RET_VOID", "EXIT",
        // D37 §5.4
        "CALL", "CALL_METHOD", "CALL_VIRTUAL", "CALL_EXT", "CALL_INDIRECT",
        // D37 §5.5
        "NEW_OBJECT", "NEW_ARRAY", "LOAD_FIELD", "STORE_FIELD", "LOAD_ELEM",
        "STORE_ELEM", "LOCAL_ADDR", "GLOBAL_ADDR", "TEMP_ADDR", "FIELD_ADDR",
        "ELEM_ADDR",
        // D37 §5.6
        "LOAD_STATIC", "STORE_STATIC", "STATIC_ADDR", "STATIC_GUARD",
        "STATIC_DONE", "STATIC_FAIL",
        // D37 §5.7
        "COPY", "MOVE", "DESTROY", "CONVERT", "CHECK_NULL", "LOAD_IND",
        "STORE_IND", "DELETE", "SIZE_OF",
        // M0 F1 additive trap
        "UNREACHABLE",
        // M1D-B2b additive heap-length query
        "ARRAY_LENGTH",
    };
    CHECK(sizeof(expected_names) / sizeof(expected_names[0]) == kRcsOpcodeCount);

    for (std::uint32_t index = 0; index < kRcsOpcodeCount; ++index) {
        const std::uint8_t raw = static_cast<std::uint8_t>(index);
        const char* raw_name = rcs_opcode_name(raw);
        const char* typed_name = rcs_opcode_name(static_cast<RCSOpcode>(raw));
        CHECK(raw_name != nullptr);
        CHECK(raw_name != nullptr && std::strcmp(raw_name, expected_names[index]) == 0);
        CHECK(typed_name != nullptr);
        CHECK(typed_name != nullptr && std::strcmp(typed_name, expected_names[index]) == 0);
        CHECK(rcs_opcode_known(raw));
    }

    CHECK(rcs_opcode_known(static_cast<std::uint8_t>(RCSOpcode::SIZE_OF)));
    CHECK(!rcs_opcode_known(static_cast<std::uint8_t>(kRcsOpcodeCount)));
    CHECK(!rcs_opcode_known(0xFF));
    CHECK(rcs_opcode_name(static_cast<std::uint8_t>(kRcsOpcodeCount)) == nullptr);
    CHECK(rcs_opcode_name(static_cast<std::uint8_t>(0xFF)) == nullptr);
}

void test_verifier_valid() {
    RCSVerifyLimits limits;
    limits.constant_count = 2;
    limits.local_count = 2;
    limits.global_count = 1;
    limits.function_count = 2;
    limits.import_count = 1;
    limits.method_count = 1;

    const std::vector<RCSInstr> code = {
        rcs_make_instr(RCSOpcode::PUSH_CONST, 0, 0, 1, 0),       // 0
        rcs_make_instr(RCSOpcode::LOAD_LOCAL, 0, 0, 1, 0),       // 1
        rcs_make_instr(RCSOpcode::ADD, kRcsFlagSigned, 0),       // 2
        rcs_make_instr(RCSOpcode::JZ, 0, 0, 7, 0),               // 3 -> 7
        rcs_make_instr(RCSOpcode::LOAD_GLOBAL, 0, 0, 0, 0),      // 4
        rcs_make_instr(RCSOpcode::STORE_LOCAL, 0, 0, 0, 0),      // 5
        rcs_make_instr(RCSOpcode::CALL, 0, 0, 1, 2),             // 6
        rcs_make_instr(RCSOpcode::RET, 0, 0, 0, 0),              // 7
        rcs_make_instr(RCSOpcode::JNZ, 0, 0, 8, 0),              // 8 -> 8 (self)
        rcs_make_instr(RCSOpcode::CALL_EXT, 0, 0, 0, 0),         // 9
        rcs_make_instr(RCSOpcode::CALL_METHOD, 0, 0, 0, 0),      // 10
        rcs_make_instr(RCSOpcode::CALL_VIRTUAL, 0, 0, 0, 0),     // 11
        rcs_make_instr(RCSOpcode::CALL_INDIRECT, 0, 0, 999, 0),  // 12
        rcs_make_instr(RCSOpcode::RET_VOID),                     // 13
    };

    const RCSVerifyResult result = rcs_verify_stream(code, limits);
    CHECK(result.ok);
    CHECK(result.error == RCSVerifyError::None);
    CHECK(result.pc == 0);
    CHECK(result.detail.empty());
    CHECK(static_cast<bool>(result));

    CHECK(rcs_verify_stream(code.data(), code.size(), limits).ok);
    CHECK(rcs_verify_stream(static_cast<const RCSInstr*>(nullptr), 0).ok);
}

void test_verifier_errors() {
    // Unknown opcode: the first invalid instruction is reported.
    {
        const std::vector<RCSInstr> code = {
            rcs_make_instr(RCSOpcode::NOP),
            rcs_make_raw_instr(kRcsOpcodeCount, 0, 0, 0, 0),
        };
        const RCSVerifyResult result = rcs_verify_stream(code);
        CHECK(!result.ok);
        CHECK(result.error == RCSVerifyError::UnknownOpcode);
        CHECK(result.pc == 1);
        CHECK(!result.detail.empty());
    }
    {
        const RCSInstr code[] = {rcs_make_raw_instr(0xFF, 0, 0, 0, 0)};
        const RCSVerifyResult result = rcs_verify_stream(code, 1);
        CHECK(!result.ok);
        CHECK(result.error == RCSVerifyError::UnknownOpcode);
        CHECK(result.pc == 0);
    }
    // Unknown opcode is diagnosed before reserved flags.
    {
        const RCSInstr code[] = {rcs_make_raw_instr(kRcsOpcodeCount, 0x10, 0, 0, 0)};
        const RCSVerifyResult result = rcs_verify_stream(code, 1);
        CHECK(result.error == RCSVerifyError::UnknownOpcode);
    }

    // Jump targets: must be an existing instruction index, 0 <= target < count.
    const RCSOpcode jumps[] = {RCSOpcode::JMP, RCSOpcode::JZ, RCSOpcode::JNZ};
    for (const RCSOpcode jump : jumps) {
        const std::vector<RCSInstr> one_past_end = {
            rcs_make_instr(RCSOpcode::NOP),
            rcs_make_instr(RCSOpcode::NOP),
            rcs_make_instr(jump, 0, 0, 3, 0),
        };
        const RCSVerifyResult bad = rcs_verify_stream(one_past_end);
        CHECK(!bad.ok);
        CHECK(bad.error == RCSVerifyError::JumpTargetOutOfRange);
        CHECK(bad.pc == 2);
        CHECK(!bad.detail.empty());

        const std::vector<RCSInstr> last = {
            rcs_make_instr(RCSOpcode::NOP),
            rcs_make_instr(jump, 0, 0, 2, 0),
            rcs_make_instr(RCSOpcode::NOP),
        };
        CHECK(rcs_verify_stream(last).ok);

        const std::vector<RCSInstr> huge = {
            rcs_make_instr(jump, 0, 0, 0xFFFFFFFFu, 0),
        };
        const RCSVerifyResult huge_result = rcs_verify_stream(huge);
        CHECK(huge_result.error == RCSVerifyError::JumpTargetOutOfRange);
        CHECK(huge_result.pc == 0);

        const std::vector<RCSInstr> self = {
            rcs_make_instr(jump, 0, 0, 0, 0),
        };
        CHECK(rcs_verify_stream(self).ok);
    }

    RCSVerifyLimits limits;
    limits.constant_count = 2;
    limits.local_count = 3;
    limits.global_count = 1;
    limits.function_count = 2;
    limits.import_count = 2;
    limits.method_count = 1;

    // Constant index (b is a type id and is not checked here).
    {
        const RCSInstr bad[] = {rcs_make_instr(RCSOpcode::PUSH_CONST, 0, 0, 2, 0xFFFFFFFFu)};
        const RCSVerifyResult result = rcs_verify_stream(bad, 1, limits);
        CHECK(!result.ok);
        CHECK(result.error == RCSVerifyError::ConstantIndexOutOfRange);
        CHECK(result.pc == 0);
        CHECK(!result.detail.empty());
        const RCSInstr good[] = {rcs_make_instr(RCSOpcode::PUSH_CONST, 0, 0, 1, 0xFFFFFFFFu)};
        CHECK(rcs_verify_stream(good, 1, limits).ok);
    }

    // Local slots.
    const RCSOpcode local_ops[] = {RCSOpcode::LOAD_LOCAL, RCSOpcode::STORE_LOCAL};
    for (const RCSOpcode opcode : local_ops) {
        const RCSInstr bad[] = {rcs_make_instr(opcode, 0, 0, 3, 0)};
        const RCSVerifyResult result = rcs_verify_stream(bad, 1, limits);
        CHECK(!result.ok);
        CHECK(result.error == RCSVerifyError::LocalIndexOutOfRange);
        CHECK(result.pc == 0);
        const RCSInstr good[] = {rcs_make_instr(opcode, 0, 0, 2, 0)};
        CHECK(rcs_verify_stream(good, 1, limits).ok);
    }

    // Global indices.
    const RCSOpcode global_ops[] = {RCSOpcode::LOAD_GLOBAL, RCSOpcode::STORE_GLOBAL};
    for (const RCSOpcode opcode : global_ops) {
        const RCSInstr bad[] = {rcs_make_instr(opcode, 0, 0, 1, 0)};
        const RCSVerifyResult result = rcs_verify_stream(bad, 1, limits);
        CHECK(!result.ok);
        CHECK(result.error == RCSVerifyError::GlobalIndexOutOfRange);
        CHECK(result.pc == 0);
        const RCSInstr good[] = {rcs_make_instr(opcode, 0, 0, 0, 0)};
        CHECK(rcs_verify_stream(good, 1, limits).ok);
    }

    // Direct call ids.
    {
        const RCSInstr bad[] = {rcs_make_instr(RCSOpcode::CALL, 0, 0, 2, 0)};
        const RCSVerifyResult result = rcs_verify_stream(bad, 1, limits);
        CHECK(!result.ok);
        CHECK(result.error == RCSVerifyError::FunctionIndexOutOfRange);
        CHECK(result.pc == 0);
        const RCSInstr good[] = {rcs_make_instr(RCSOpcode::CALL, 0, 0, 1, 0)};
        CHECK(rcs_verify_stream(good, 1, limits).ok);
    }
    {
        const RCSInstr bad[] = {rcs_make_instr(RCSOpcode::CALL_EXT, 0, 0, 2, 0)};
        const RCSVerifyResult result = rcs_verify_stream(bad, 1, limits);
        CHECK(!result.ok);
        CHECK(result.error == RCSVerifyError::ImportIndexOutOfRange);
        CHECK(result.pc == 0);
        const RCSInstr good[] = {rcs_make_instr(RCSOpcode::CALL_EXT, 0, 0, 1, 0)};
        CHECK(rcs_verify_stream(good, 1, limits).ok);
    }

    // Method ids are checked only when a method count is supplied.
    const RCSOpcode method_ops[] = {RCSOpcode::CALL_METHOD, RCSOpcode::CALL_VIRTUAL};
    for (const RCSOpcode opcode : method_ops) {
        const RCSInstr bad[] = {rcs_make_instr(opcode, 0, 0, 1, 0)};
        const RCSVerifyResult result = rcs_verify_stream(bad, 1, limits);
        CHECK(!result.ok);
        CHECK(result.error == RCSVerifyError::MethodIndexOutOfRange);
        CHECK(result.pc == 0);
        const RCSInstr good[] = {rcs_make_instr(opcode, 0, 0, 0, 0)};
        CHECK(rcs_verify_stream(good, 1, limits).ok);
    }
    {
        RCSVerifyLimits no_methods = limits;
        no_methods.method_count.reset();
        const RCSInstr code[] = {rcs_make_instr(RCSOpcode::CALL_METHOD, 0, 0, 99, 0)};
        CHECK(rcs_verify_stream(code, 1, no_methods).ok);
    }

    // CALL_INDIRECT a is a function-value slot and is not bound-checked.
    {
        const RCSInstr code[] = {rcs_make_instr(RCSOpcode::CALL_INDIRECT, 0, 0, 999, 0)};
        CHECK(rcs_verify_stream(code, 1, limits).ok);
    }

    // With no table information supplied, index checks are skipped.
    {
        const RCSInstr code[] = {
            rcs_make_instr(RCSOpcode::PUSH_CONST, 0, 0, 0xFFFFFFFFu, 0),
            rcs_make_instr(RCSOpcode::LOAD_LOCAL, 0, 0, 0xFFFFFFFFu, 0),
            rcs_make_instr(RCSOpcode::LOAD_GLOBAL, 0, 0, 0xFFFFFFFFu, 0),
            rcs_make_instr(RCSOpcode::CALL, 0, 0, 0xFFFFFFFFu, 0),
            rcs_make_instr(RCSOpcode::CALL_EXT, 0, 0, 0xFFFFFFFFu, 0),
        };
        CHECK(rcs_verify_stream(code, 5).ok);
    }

    // The first failing instruction wins.
    {
        const std::vector<RCSInstr> code = {
            rcs_make_instr(RCSOpcode::NOP),
            rcs_make_instr(RCSOpcode::PUSH_CONST, 0, 0, 9, 0),
            rcs_make_instr(RCSOpcode::JMP, 0, 0, 99, 0),
        };
        const RCSVerifyResult result = rcs_verify_stream(code, limits);
        CHECK(result.error == RCSVerifyError::ConstantIndexOutOfRange);
        CHECK(result.pc == 1);
    }

    CHECK(std::strcmp(rcs_verify_error_name(RCSVerifyError::None), "none") == 0);
    CHECK(std::strcmp(rcs_verify_error_name(RCSVerifyError::ReservedFlags),
                      "reserved_flags") == 0);
    CHECK(std::strcmp(rcs_verify_error_name(RCSVerifyError::MethodIndexOutOfRange),
                      "method_index_out_of_range") == 0);
}

} // namespace

int main() {
    test_layout_and_packing();
    test_flags();
    test_encoding();
    test_roundtrip();
    test_stream_errors();
    test_opcode_registry();
    test_verifier_valid();
    test_verifier_errors();

    if (g_failures != 0) {
        std::printf("isa_tests: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("isa_tests: %d checks passed\n", g_checks);
    return 0;
}
