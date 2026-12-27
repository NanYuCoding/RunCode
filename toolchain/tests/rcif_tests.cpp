// Self-contained RCIF1 format tests.
// Build without CMake:
//   g++ -std=c++17 -Itoolchain/format/include toolchain/format/src/rcif.cpp
//       toolchain/tests/rcif_tests.cpp -o toolchain/build/rcif_format_tests.exe

#include "rc/format/rcif.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

using namespace rc::format;
using namespace rc::format::rcif;

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const char* expression, int line) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL test:%d: %s\n", line, expression);
    }
}

void check_bytes(const Bytes& actual, const Bytes& expected, const char* label, int line) {
    ++g_checks;
    if (actual == expected) return;
    ++g_failures;
    std::printf("FAIL test:%d: %s\n", line, label);
    const std::size_t limit =
        actual.size() < expected.size() ? actual.size() : expected.size();
    for (std::size_t i = 0; i < limit; ++i) {
        if (actual[i] != expected[i]) {
            std::printf("  byte %zu: actual=0x%02X expected=0x%02X "
                        "(actual=%zu bytes, expected=%zu bytes)\n",
                        i, static_cast<unsigned>(actual[i]),
                        static_cast<unsigned>(expected[i]), actual.size(),
                        expected.size());
            return;
        }
    }
    std::printf("  sizes differ: actual=%zu expected=%zu\n", actual.size(),
                expected.size());
}

template <typename Fn>
void expect_error(Fn&& fn, ErrorCode code, const char* label, int line) {
    ++g_checks;
    try {
        fn();
        ++g_failures;
        std::printf("FAIL test:%d: %s: expected error %s, nothing thrown\n", line,
                    label, error_code_name(code));
    } catch (const Error& error) {
        if (error.code() != code) {
            ++g_failures;
            std::printf("FAIL test:%d: %s: expected error %s, got %s (%s)\n",
                        line, label, error_code_name(code),
                        error_code_name(error.code()), error.what());
        }
    } catch (const std::exception& error) {
        ++g_failures;
        std::printf("FAIL test:%d: %s: unexpected std::exception: %s\n", line,
                    label, error.what());
    } catch (...) {
        ++g_failures;
        std::printf("FAIL test:%d: %s: unexpected exception\n", line, label);
    }
}

#define CHECK(expression) check((expression), #expression, __LINE__)
#define CHECK_BYTES(actual, expected) \
    check_bytes((actual), (expected), #actual, __LINE__)
#define EXPECT_ERROR(expression, error_code)                              \
    expect_error([&]() { (void)(expression); }, (error_code), #expression, \
                 __LINE__)

void put_u64(Bytes& data, std::size_t offset, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        data[offset + static_cast<std::size_t>(shift / 8)] =
            static_cast<std::uint8_t>((value >> shift) & 0xFFu);
    }
}

RcifFile make_base_file() {
    RcifFile file;
    file.header.required_features = kFeatureCore;
    file.header.target_id = static_cast<std::uint16_t>(TargetId::Portable);
    file.set_ir(IrModule{});
    file.set_strings(StringTable{});
    file.set_constants(ConstPool{});
    file.set_segment(SegmentId::Types, Bytes{0x11, 0x22, 0x33, 0x44},
                     kSegmentFlagRequired);
    file.set_segment(SegmentId::Symbols, Bytes{0x55, 0x66, 0x77, 0x88},
                     kSegmentFlagRequired);
    file.set_segment(SegmentId::Imports, Bytes{0x99, 0xAA, 0xBB, 0xCC},
                     kSegmentFlagRequired);
    file.set_segment(SegmentId::Depends, Bytes{0xDD, 0xEE, 0xFF, 0x01},
                     kSegmentFlagRequired);
    file.set_segment(SegmentId::Globals, Bytes{0x02, 0x03, 0x04, 0x05},
                     kSegmentFlagRequired);
    return file;
}

// ---------------------------------------------------------------------------
// Header
// ---------------------------------------------------------------------------

void test_header() {
    Header header;
    header.flags = kHeaderFlagHasDebug;
    header.segment_count = 0x01020304u;
    header.file_size = 0x0102030405060708ull;
    header.required_features = kKnownFeaturesMask;
    header.optional_features = 0xFEDCBA9876543210ull; // unknown optional bits
    header.target_id = static_cast<std::uint16_t>(TargetId::WindowsX64);

    Bytes encoded;
    encode_header(encoded, header);
    CHECK(encoded.size() == kHeaderSize);

    // Offset 0..3 is the 4-byte magic RCIF; the "1" of RCIF1 is format_major=1.
    CHECK(encoded[0] == 'R' && encoded[1] == 'C' && encoded[2] == 'I' &&
          encoded[3] == 'F');
    CHECK(encoded[4] == 0x01 && encoded[5] == 0x00); // format_major 1
    CHECK(encoded[6] == 0x00 && encoded[7] == 0x00); // format_minor 0
    CHECK(encoded[8] == 0x00 && encoded[9] == 0x00); // reserved
    CHECK(encoded[10] == 0x40 && encoded[11] == 0x00); // header_size 64
    CHECK(encoded[12] == kKindRci);                    // kind 1
    CHECK(encoded[13] == kEndianLittle);               // endian 1
    CHECK(encoded[14] == 0x01 && encoded[15] == 0x00); // flags has_debug
    CHECK(encoded[16] == 0x04 && encoded[17] == 0x03 && encoded[18] == 0x02 &&
          encoded[19] == 0x01); // segment_count
    CHECK(encoded[20] == 0 && encoded[21] == 0 && encoded[22] == 0 &&
          encoded[23] == 0); // reserved
    for (std::size_t i = 0; i < 8; ++i) {
        CHECK(encoded[24 + i] == static_cast<std::uint8_t>(8 - i)); // file_size
    }
    CHECK(encoded[32] == 0x7F);
    for (std::size_t i = 33; i < 40; ++i) CHECK(encoded[i] == 0);
    CHECK(encoded[40] == 0x10 && encoded[41] == 0x32 && encoded[42] == 0x54 &&
          encoded[43] == 0x76 && encoded[44] == 0x98 && encoded[45] == 0xBA &&
          encoded[46] == 0xDC && encoded[47] == 0xFE); // optional_features
    CHECK(encoded[48] == 0x02 && encoded[49] == 0x00); // target_id 2
    for (std::size_t i = 50; i < 64; ++i) CHECK(encoded[i] == 0); // reserved

    Header decoded = decode_header(encoded.data(), encoded.size());
    CHECK(decoded.format_major == kFormatMajor);
    CHECK(decoded.format_minor == kFormatMinor);
    CHECK(decoded.kind == kKindRci);
    CHECK(decoded.endian == kEndianLittle);
    CHECK(decoded.flags == header.flags);
    CHECK(decoded.segment_count == header.segment_count);
    CHECK(decoded.file_size == header.file_size);
    CHECK(decoded.required_features == header.required_features);
    CHECK(decoded.optional_features == header.optional_features);
    CHECK(decoded.target_id == header.target_id);

    Bytes appended{0xAA};
    encode_header(appended, header);
    CHECK(appended.size() == kHeaderSize + 1);
    CHECK(appended[0] == 0xAA);
    Header appended_decoded =
        decode_header(appended.data() + 1, appended.size() - 1);
    CHECK(appended_decoded.file_size == header.file_size);

    Bytes bad;
    bad = encoded;
    bad[0] = 'X';
    EXPECT_ERROR(decode_header(bad.data(), bad.size()), ErrorCode::BadMagic);
    bad = encoded;
    bad[4] = 2;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()),
                 ErrorCode::UnsupportedVersion);
    bad = encoded;
    bad[6] = 1;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()),
                 ErrorCode::UnsupportedVersion);
    bad = encoded;
    bad[8] = 1;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()), ErrorCode::BadHeader);
    bad = encoded;
    bad[10] = 0x3F;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()), ErrorCode::BadHeader);
    bad = encoded;
    bad[12] = 2;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()), ErrorCode::BadHeader);
    bad = encoded;
    bad[13] = 2;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()), ErrorCode::BadHeader);
    bad = encoded;
    bad[14] = 0x02;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()), ErrorCode::BadHeader);
    bad = encoded;
    bad[20] = 1;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()), ErrorCode::BadHeader);
    bad = encoded;
    bad[63] = 1;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()), ErrorCode::BadHeader);
    bad = encoded;
    bad[32] = 0x80;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()),
                 ErrorCode::UnsupportedFeature);
    bad = encoded;
    bad[48] = 5;
    EXPECT_ERROR(decode_header(bad.data(), bad.size()), ErrorCode::BadTargetId);
    EXPECT_ERROR(decode_header(encoded.data(), encoded.size() - 1),
                 ErrorCode::Truncated);

    Bytes sink;
    Header bad_header = header;
    bad_header.required_features = 1ull << 63;
    EXPECT_ERROR(encode_header(sink, bad_header), ErrorCode::UnsupportedFeature);
    bad_header = header;
    bad_header.optional_features = 1ull << 63;
    sink.clear();
    encode_header(sink, bad_header);
    CHECK(sink.size() == kHeaderSize);
    bad_header = header;
    bad_header.target_id = 5;
    sink.clear();
    EXPECT_ERROR(encode_header(sink, bad_header), ErrorCode::BadTargetId);
    bad_header = header;
    bad_header.flags = 0x0002;
    sink.clear();
    EXPECT_ERROR(encode_header(sink, bad_header), ErrorCode::BadHeader);
    bad_header = header;
    bad_header.kind = 2;
    sink.clear();
    EXPECT_ERROR(encode_header(sink, bad_header), ErrorCode::BadHeader);
    bad_header = header;
    bad_header.endian = 0;
    sink.clear();
    EXPECT_ERROR(encode_header(sink, bad_header), ErrorCode::BadHeader);
    bad_header = header;
    bad_header.format_major = 2;
    sink.clear();
    EXPECT_ERROR(encode_header(sink, bad_header),
                 ErrorCode::UnsupportedVersion);
}

// ---------------------------------------------------------------------------
// Segment table entries
// ---------------------------------------------------------------------------

void test_segment_entries() {
    SegmentEntry entry;
    entry.id = SegmentId::Templates;
    entry.flags = kSegmentFlagOptional;
    entry.offset = 0x0102030405060708ull;
    entry.size = 0x1112131415161718ull;
    Bytes expected{0x0A, 0x00, 0x02, 0x00,
                   0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
                   0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11,
                   0x00, 0x00, 0x00, 0x00};
    Bytes encoded;
    encode_segment_entry(encoded, entry);
    CHECK_BYTES(encoded, expected);

    SegmentEntry decoded = decode_segment_entry(encoded.data(), encoded.size());
    CHECK(decoded.id == entry.id);
    CHECK(decoded.flags == entry.flags);
    CHECK(decoded.offset == entry.offset);
    CHECK(decoded.size == entry.size);

    // Segment table codec covers all 16 D17 IDs (container-level .rci rules
    // separately forbid EXPORTS and DOCS).
    for (std::uint16_t id = 0x01; id <= 0x10; ++id) {
        SegmentEntry loop;
        loop.id = static_cast<SegmentId>(id);
        loop.flags =
            (id % 2 == 0) ? kSegmentFlagOptional : kSegmentFlagRequired;
        loop.offset = static_cast<std::uint64_t>(id) * 8;
        loop.size = id;
        Bytes loop_encoded;
        encode_segment_entry(loop_encoded, loop);
        CHECK(loop_encoded.size() == 24);
        SegmentEntry loop_decoded =
            decode_segment_entry(loop_encoded.data(), loop_encoded.size());
        CHECK(static_cast<std::uint16_t>(loop_decoded.id) == id);
        CHECK(loop_decoded.flags == loop.flags);
        CHECK(loop_decoded.offset == loop.offset);
        CHECK(loop_decoded.size == loop.size);
    }

    // flags = 0 is accepted ("not required, not optional").
    SegmentEntry zero_flags = entry;
    zero_flags.flags = 0;
    Bytes zero_encoded;
    encode_segment_entry(zero_encoded, zero_flags);
    CHECK(decode_segment_entry(zero_encoded.data(), zero_encoded.size()).flags ==
          0);

    SegmentEntry bad = entry;
    bad.flags = 0x0004;
    Bytes out;
    EXPECT_ERROR(encode_segment_entry(out, bad), ErrorCode::SegmentFlags);
    bad = entry;
    bad.flags = static_cast<std::uint16_t>(kSegmentFlagRequired |
                                           kSegmentFlagOptional);
    out.clear();
    EXPECT_ERROR(encode_segment_entry(out, bad), ErrorCode::SegmentFlags);
    bad = entry;
    bad.id = static_cast<SegmentId>(0x11);
    out.clear();
    EXPECT_ERROR(encode_segment_entry(out, bad), ErrorCode::UnknownSegment);

    Bytes mutated = encoded;
    mutated[20] = 1;
    EXPECT_ERROR(decode_segment_entry(mutated.data(), mutated.size()),
                 ErrorCode::BadSegmentTable);
    mutated = encoded;
    mutated[2] = 0x04;
    EXPECT_ERROR(decode_segment_entry(mutated.data(), mutated.size()),
                 ErrorCode::SegmentFlags);
    mutated = encoded;
    mutated[0] = 0x11;
    EXPECT_ERROR(decode_segment_entry(mutated.data(), mutated.size()),
                 ErrorCode::UnknownSegment);
    EXPECT_ERROR(decode_segment_entry(encoded.data(), 23),
                 ErrorCode::Truncated);
}

// ---------------------------------------------------------------------------
// STRINGS
// ---------------------------------------------------------------------------

void test_strings() {
    StringTable table;
    CHECK(table.add("") == 0);
    CHECK(table.add("int") == 1);
    CHECK(table.add(std::string("\xE6\x95\xB0\xE5\xAD\xA6", 6)) == 2);

    Bytes expected{0x03, 0x00, 0x00, 0x00, 0x00, 0x03, 'i', 'n', 't',
                   0x06, 0xE6, 0x95, 0xB0, 0xE5, 0xAD, 0xA6};
    Bytes encoded = encode_strings(table);
    CHECK_BYTES(encoded, expected);

    StringTable decoded = decode_strings(encoded);
    CHECK(decoded.entries == table.entries);
    CHECK(decoded.at(1) == "int");
    CHECK(decoded.at(2) == std::string("\xE6\x95\xB0\xE5\xAD\xA6", 6));
    std::uint32_t index = 99;
    CHECK(table.find("int", index) && index == 1);
    CHECK(!table.find("missing", index));

    StringTable empty;
    CHECK_BYTES(encode_strings(empty), (Bytes{0x00, 0x00, 0x00, 0x00}));

    for (std::size_t cut = 0; cut < encoded.size(); ++cut) {
        EXPECT_ERROR(decode_strings(encoded.data(), cut), ErrorCode::Truncated);
    }

    Bytes trailing = encoded;
    trailing.push_back(0x00);
    EXPECT_ERROR(decode_strings(trailing.data(), trailing.size()),
                 ErrorCode::TrailingBytes);

    // Length claims more bytes than the segment holds.
    Bytes bad_length{0x01, 0x00, 0x00, 0x00, 0x05, 'a', 'b'};
    EXPECT_ERROR(decode_strings(bad_length.data(), bad_length.size()),
                 ErrorCode::Truncated);
}

// ---------------------------------------------------------------------------
// IR
// ---------------------------------------------------------------------------

void test_ir() {
    // Golden: a tiny function const(3, const_id=0) ; ret
    IrModule golden_module;
    Function golden_function;
    golden_function.func_id = 1;
    golden_function.symbol_id = 2;
    golden_function.local_count = 1;
    Block golden_block;
    golden_block.block_id = 1;
    Instruction constant_instruction;
    constant_instruction.opcode = static_cast<std::uint16_t>(Opcode::Const);
    constant_instruction.type_ref = 3;
    constant_instruction.operands.push_back(Operand::const_id(0));
    Instruction return_instruction;
    return_instruction.opcode = static_cast<std::uint16_t>(Opcode::Ret);
    golden_block.instructions.push_back(constant_instruction);
    golden_block.instructions.push_back(return_instruction);
    golden_function.blocks.push_back(golden_block);
    golden_module.functions.push_back(golden_function);

    Bytes expected{
        0x01, 0x00, 0x00, 0x00,                         // function_count
        0x01,                                            // func_id
        0x02,                                            // symbol_id
        0x00, 0x00,                                      // target_id
        0x00, 0x00, 0x00, 0x00,                          // unit_id
        0x00, 0x00,                                      // flags
        0x01,                                            // local_count
        0x01,                                            // block_count
        0x00,                                            // exception_count
        0x01,                                            // block_id
        0x02,                                            // inst_count
        0x01, 0x00,                                      // opcode CONST
        0x00,                                            // instruction flags
        0x03,                                            // type_ref
        0x01,                                            // operand_count
        0x01, 0x00,                                      // kind const_id, value 0
        0x28, 0x00,                                      // opcode RET
        0x00,                                            // instruction flags
        0x00,                                            // type_ref
        0x00                                             // operand_count
    };
    CHECK_BYTES(encode_ir(golden_module), expected);

    IrModule decoded_golden = decode_ir(expected);
    CHECK(decoded_golden.functions.size() == 1);
    const Function& golden_decoded = decoded_golden.functions[0];
    CHECK(golden_decoded.func_id == 1);
    CHECK(golden_decoded.symbol_id == 2);
    CHECK(golden_decoded.target_id == 0);
    CHECK(golden_decoded.unit_id == 0);
    CHECK(golden_decoded.flags == 0);
    CHECK(golden_decoded.local_count == 1);
    CHECK(golden_decoded.blocks.size() == 1);
    CHECK(golden_decoded.exceptions.empty());
    CHECK(golden_decoded.blocks[0].block_id == 1);
    CHECK(golden_decoded.blocks[0].instructions.size() == 2);
    CHECK(golden_decoded.blocks[0].instructions[0].opcode == 0x01);
    CHECK(golden_decoded.blocks[0].instructions[0].type_ref == 3);
    CHECK(golden_decoded.blocks[0].instructions[0].operands.size() == 1);
    CHECK(golden_decoded.blocks[0].instructions[0].operands[0].kind ==
          OperandKind::ConstId);
    CHECK(golden_decoded.blocks[0].instructions[0].operands[0].value == 0);
    CHECK(golden_decoded.blocks[0].instructions[1].opcode == 0x28);
    CHECK(golden_decoded.blocks[0].instructions[1].operands.empty());

    for (std::size_t cut = 0; cut < expected.size(); ++cut) {
        EXPECT_ERROR(decode_ir(expected.data(), cut), ErrorCode::Truncated);
    }

    // Invalid operand kind in the decoded stream (kind byte is at offset 24).
    Bytes bad_kind = expected;
    bad_kind[24] = 0x07;
    EXPECT_ERROR(decode_ir(bad_kind.data(), bad_kind.size()),
                 ErrorCode::InvalidOperandKind);

    // Invalid operand kind rejected by the writer too.
    IrModule bad_operand_module;
    Function bad_operand_function;
    bad_operand_function.func_id = 1;
    bad_operand_function.symbol_id = 1;
    Block bad_operand_block;
    bad_operand_block.block_id = 1;
    Instruction bad_operand_instruction;
    bad_operand_instruction.opcode = 0x28;
    Operand bad_operand;
    bad_operand.kind = static_cast<OperandKind>(7);
    bad_operand_instruction.operands.push_back(bad_operand);
    bad_operand_block.instructions.push_back(bad_operand_instruction);
    bad_operand_function.blocks.push_back(bad_operand_block);
    bad_operand_module.functions.push_back(bad_operand_function);
    EXPECT_ERROR(encode_ir(bad_operand_module), ErrorCode::InvalidOperandKind);

    // Exception table reference to a block outside the function (decode).
    Bytes bad_exception{
        0x01, 0x00, 0x00, 0x00, // function_count
        0x01,                   // func_id
        0x01,                   // symbol_id
        0x00, 0x00,             // target_id
        0x00, 0x00, 0x00, 0x00, // unit_id
        0x00, 0x00,             // flags
        0x01,                   // local_count
        0x01,                   // block_count
        0x01,                   // exception_count
        0x01, 0x01,             // block_id, inst_count
        0x28, 0x00, 0x00, 0x00, 0x00, // RET
        0x02, 0x01, 0x00, 0x00, 0x00, 0x00 // try=2 catch=1 cleanup=0 type=0 flags=0
    };
    EXPECT_ERROR(decode_ir(bad_exception.data(), bad_exception.size()),
                 ErrorCode::InvalidExceptionReference);

    IrModule bad_exception_module;
    Function bad_exception_function;
    bad_exception_function.func_id = 1;
    bad_exception_function.symbol_id = 1;
    Block only_block;
    only_block.block_id = 1;
    Instruction only_return;
    only_return.opcode = 0x28;
    only_block.instructions.push_back(only_return);
    bad_exception_function.blocks.push_back(only_block);
    bad_exception_function.exceptions.push_back(
        ExceptionRecord{2, 1, 0, 0, 0});
    bad_exception_module.functions.push_back(bad_exception_function);
    EXPECT_ERROR(encode_ir(bad_exception_module),
                 ErrorCode::InvalidExceptionReference);

    // Duplicate (symbol_id, target_id) variant.
    IrModule duplicate_variants;
    Function variant_a;
    variant_a.func_id = 1;
    variant_a.symbol_id = 5;
    variant_a.target_id = 0;
    Function variant_b;
    variant_b.func_id = 2;
    variant_b.symbol_id = 5;
    variant_b.target_id = 0;
    duplicate_variants.functions.push_back(variant_a);
    duplicate_variants.functions.push_back(variant_b);
    EXPECT_ERROR(encode_ir(duplicate_variants),
                 ErrorCode::DuplicateFunctionVariant);
    // The same symbol on a different target is a legal variant pair.
    duplicate_variants.functions[1].target_id = 2;
    Bytes variant_bytes = encode_ir(duplicate_variants);
    CHECK(decode_ir(variant_bytes).functions.size() == 2);

    // Out-of-range function target (writer and reader).
    IrModule bad_target_module;
    Function bad_target_function;
    bad_target_function.func_id = 1;
    bad_target_function.symbol_id = 1;
    bad_target_function.target_id = 5;
    bad_target_module.functions.push_back(bad_target_function);
    EXPECT_ERROR(encode_ir(bad_target_module), ErrorCode::BadTargetId);
    Bytes bad_target_bytes = expected;
    bad_target_bytes[6] = 5;
    EXPECT_ERROR(decode_ir(bad_target_bytes.data(), bad_target_bytes.size()),
                 ErrorCode::BadTargetId);

    // Empty module.
    CHECK_BYTES(encode_ir(IrModule{}), (Bytes{0x00, 0x00, 0x00, 0x00}));

    // Builder API, including template_body conditional fields.
    IrBuilder builder;
    FunctionBuilder& function_builder = builder.begin_function(10, 20);
    function_builder.target(1)
        .unit(5)
        .locals(2)
        .flags(static_cast<std::uint16_t>(kFunctionFlagTemplateBody |
                                          kFunctionFlagSpecializationBody))
        .template_body(9, 4);
    function_builder.begin_block(1)
        .emit(Opcode::Const, 3, {Operand::const_id(1)})
        .emit(Opcode::Ret, 0);
    function_builder.begin_block(2).emit(Opcode::Br, 0);
    function_builder.add_exception(ExceptionRecord{1, 2, 0, 5, 7});
    IrModule built_module = builder.build();
    CHECK(built_module.functions.size() == 1);
    const Function& built_function = built_module.functions[0];
    CHECK(built_function.func_id == 10);
    CHECK(built_function.symbol_id == 20);
    CHECK(built_function.target_id == 1);
    CHECK(built_function.unit_id == 5);
    CHECK(built_function.local_count == 2);
    CHECK(built_function.flags ==
          (kFunctionFlagTemplateBody | kFunctionFlagSpecializationBody));
    CHECK(built_function.template_id == 9);
    CHECK(built_function.member_index == 4);
    CHECK(built_function.blocks.size() == 2);
    CHECK(built_function.blocks[0].block_id == 1);
    CHECK(built_function.blocks[0].instructions.size() == 2);
    CHECK(built_function.blocks[0].instructions[0].opcode ==
          static_cast<std::uint16_t>(Opcode::Const));
    CHECK(built_function.blocks[0].instructions[0].operands.size() == 1);
    CHECK(built_function.blocks[1].block_id == 2);
    CHECK(built_function.exceptions.size() == 1);
    CHECK(built_function.exceptions[0].try_block == 1);
    CHECK(built_function.exceptions[0].catch_block == 2);
    CHECK(built_function.exceptions[0].cleanup_block == 0);
    CHECK(built_function.exceptions[0].catch_type == 5);
    CHECK(built_function.exceptions[0].flags == 7);

    IrModule built_decoded = decode_ir(encode_ir(built_module));
    CHECK(built_decoded.functions.size() == 1);
    CHECK(built_decoded.functions[0].template_id == 9);
    CHECK(built_decoded.functions[0].member_index == 4);
    CHECK(built_decoded.functions[0].flags ==
          (kFunctionFlagTemplateBody | kFunctionFlagSpecializationBody));

    // Rich roundtrip: all operand kinds, multi-byte varuints, flags,
    // template fields and an exception table with valid block references.
    IrModule rich;
    Function first;
    first.func_id = 5;
    first.symbol_id = 7;
    first.target_id = 2;
    first.unit_id = 3;
    first.flags = static_cast<std::uint16_t>(kFunctionFlagTemplateBody |
                                             kFunctionFlagSpecializationBody);
    first.local_count = 300;
    first.template_id = 77;
    first.member_index = 88;
    Block first_block;
    first_block.block_id = 100;
    Instruction call_instruction;
    call_instruction.opcode = static_cast<std::uint16_t>(Opcode::Call);
    call_instruction.flags = 0x5A;
    call_instruction.type_ref = 300;
    call_instruction.operands = {
        Operand::value_id(1),          Operand::const_id(300),
        Operand::symbol_id(70000),     Operand::block_id(100),
        Operand::field_id(2),          Operand::immediate(0xFFFFFFFFFFFFFFFFull),
        Operand::import_id(9)};
    first_block.instructions.push_back(call_instruction);
    first.blocks.push_back(first_block);
    Block second_block;
    second_block.block_id = 200;
    Instruction second_return;
    second_return.opcode = static_cast<std::uint16_t>(Opcode::Ret);
    second_block.instructions.push_back(second_return);
    first.blocks.push_back(second_block);
    first.exceptions.push_back(ExceptionRecord{100, 200, 0, 42, 3});
    rich.functions.push_back(first);
    Function second;
    second.func_id = 6;
    second.symbol_id = 7; // same symbol as `first`, different target
    second.target_id = 0;
    Block second_function_block;
    second_function_block.block_id = 1;
    Instruction second_function_return;
    second_function_return.opcode = static_cast<std::uint16_t>(Opcode::Ret);
    second_function_block.instructions.push_back(second_function_return);
    second.blocks.push_back(second_function_block);
    rich.functions.push_back(second);

    Bytes rich_bytes = encode_ir(rich);
    IrModule rich_decoded = decode_ir(rich_bytes);
    CHECK(rich_decoded.functions.size() == 2);
    const Function& rich_first = rich_decoded.functions[0];
    CHECK(rich_first.func_id == 5);
    CHECK(rich_first.symbol_id == 7);
    CHECK(rich_first.target_id == 2);
    CHECK(rich_first.unit_id == 3);
    CHECK(rich_first.flags ==
          (kFunctionFlagTemplateBody | kFunctionFlagSpecializationBody));
    CHECK(rich_first.local_count == 300);
    CHECK(rich_first.template_id == 77);
    CHECK(rich_first.member_index == 88);
    CHECK(rich_first.blocks.size() == 2);
    CHECK(rich_first.blocks[0].block_id == 100);
    CHECK(rich_first.blocks[0].instructions.size() == 1);
    CHECK(rich_first.blocks[0].instructions[0].opcode == 0x24);
    CHECK(rich_first.blocks[0].instructions[0].flags == 0x5A);
    CHECK(rich_first.blocks[0].instructions[0].type_ref == 300);
    CHECK(rich_first.blocks[0].instructions[0].operands.size() == 7);
    CHECK(rich_first.blocks[0].instructions[0].operands[0].kind ==
          OperandKind::ValueId);
    CHECK(rich_first.blocks[0].instructions[0].operands[0].value == 1);
    CHECK(rich_first.blocks[0].instructions[0].operands[1].kind ==
          OperandKind::ConstId);
    CHECK(rich_first.blocks[0].instructions[0].operands[1].value == 300);
    CHECK(rich_first.blocks[0].instructions[0].operands[2].kind ==
          OperandKind::SymbolId);
    CHECK(rich_first.blocks[0].instructions[0].operands[2].value == 70000);
    CHECK(rich_first.blocks[0].instructions[0].operands[3].kind ==
          OperandKind::BlockId);
    CHECK(rich_first.blocks[0].instructions[0].operands[3].value == 100);
    CHECK(rich_first.blocks[0].instructions[0].operands[4].kind ==
          OperandKind::FieldId);
    CHECK(rich_first.blocks[0].instructions[0].operands[4].value == 2);
    CHECK(rich_first.blocks[0].instructions[0].operands[5].kind ==
          OperandKind::Immediate);
    CHECK(rich_first.blocks[0].instructions[0].operands[5].value ==
          0xFFFFFFFFFFFFFFFFull);
    CHECK(rich_first.blocks[0].instructions[0].operands[6].kind ==
          OperandKind::ImportId);
    CHECK(rich_first.blocks[0].instructions[0].operands[6].value == 9);
    CHECK(rich_first.blocks[1].block_id == 200);
    CHECK(rich_first.exceptions.size() == 1);
    CHECK(rich_first.exceptions[0].try_block == 100);
    CHECK(rich_first.exceptions[0].catch_block == 200);
    CHECK(rich_first.exceptions[0].cleanup_block == 0);
    CHECK(rich_first.exceptions[0].catch_type == 42);
    CHECK(rich_first.exceptions[0].flags == 3);
    CHECK(rich_decoded.functions[1].func_id == 6);
    CHECK(rich_decoded.functions[1].symbol_id == 7);
    CHECK(rich_decoded.functions[1].target_id == 0);
    CHECK_BYTES(encode_ir(rich_decoded), rich_bytes);
}

// ---------------------------------------------------------------------------
// CONST
// ---------------------------------------------------------------------------

void test_consts() {
    ConstPool pool;
    pool.add(Constant::make_i64(1, 2, -1));
    pool.add(Constant::make_f64(2, 3, 1.0));
    pool.add(Constant::make_string(3, 4, "hi"));
    pool.add(Constant::make_bytes(4, 5, Bytes{0x00, 0xFF}));
    pool.add(Constant::make_type_ref(5, 6, 7));
    pool.add(Constant::make_null(6, 0));
    pool.add(Constant::make_u64(7, 8, 0x0102030405060708ull));

    Bytes expected{
        0x07, 0x00, 0x00, 0x00,                         // const_count
        0x01, 0x00, 0x02,                               // id kind type_ref
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, // i64 -1
        0x02, 0x02, 0x03,                               // id kind type_ref
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF0, 0x3F, // f64 1.0
        0x03, 0x03, 0x04, 0x02, 'h', 'i',               // string "hi"
        0x04, 0x04, 0x05, 0x02, 0x00, 0xFF,             // bytes {00, FF}
        0x05, 0x05, 0x06, 0x07,                         // type_ref payload 7
        0x06, 0x06, 0x00,                               // null
        0x07, 0x01, 0x08, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01 // u64
    };
    Bytes encoded = encode_consts(pool);
    CHECK_BYTES(encoded, expected);

    ConstPool decoded = decode_consts(encoded);
    CHECK(decoded.constants.size() == 7);
    CHECK(decoded.constants[0].id == 1);
    CHECK(decoded.constants[0].kind == ConstKind::I64);
    CHECK(decoded.constants[0].type_ref == 2);
    CHECK(decoded.constants[0].i64_value == -1);
    CHECK(decoded.constants[1].kind == ConstKind::F64);
    CHECK(decoded.constants[1].f64_value == 1.0);
    CHECK(decoded.constants[2].kind == ConstKind::String);
    CHECK(decoded.constants[2].string_value == "hi");
    CHECK(decoded.constants[3].kind == ConstKind::Bytes);
    CHECK(decoded.constants[3].bytes_value == Bytes({0x00, 0xFF}));
    CHECK(decoded.constants[4].kind == ConstKind::TypeRef);
    CHECK(decoded.constants[4].reference == 7);
    CHECK(decoded.constants[5].kind == ConstKind::Null);
    CHECK(decoded.constants[6].kind == ConstKind::U64);
    CHECK(decoded.constants[6].u64_value == 0x0102030405060708ull);
    CHECK(decoded.find(3) != nullptr);
    CHECK(decoded.find(3)->string_value == "hi");
    CHECK(decoded.find(99) == nullptr);

    for (std::size_t cut = 0; cut < encoded.size(); ++cut) {
        EXPECT_ERROR(decode_consts(encoded.data(), cut), ErrorCode::Truncated);
    }

    // Invalid kind byte for const_id 1 (count is 4 bytes, id 1, kind 1).
    Bytes bad_kind = encoded;
    bad_kind[5] = 0x07;
    EXPECT_ERROR(decode_consts(bad_kind.data(), bad_kind.size()),
                 ErrorCode::InvalidConstKind);

    Constant invalid = Constant::make_null(1, 0);
    invalid.kind = static_cast<ConstKind>(7);
    ConstPool bad_pool;
    bad_pool.add(invalid);
    EXPECT_ERROR(encode_consts(bad_pool), ErrorCode::InvalidConstKind);

    Bytes trailing = encoded;
    trailing.push_back(0x00);
    EXPECT_ERROR(decode_consts(trailing.data(), trailing.size()),
                 ErrorCode::TrailingBytes);

    // Empty pool is a 4-byte zero count.
    CHECK_BYTES(encode_consts(ConstPool{}), (Bytes{0x00, 0x00, 0x00, 0x00}));

    // String/bytes payload lengths are bounded by the remaining payload.
    Bytes bad_string{0x01, 0x00, 0x00, 0x00, 0x01, 0x03, 0x00, 0x05, 'a', 'b'};
    EXPECT_ERROR(decode_consts(bad_string.data(), bad_string.size()),
                 ErrorCode::Truncated);
}

// ---------------------------------------------------------------------------
// Container
// ---------------------------------------------------------------------------

void test_container() {
    RcifFile base = make_base_file();
    Bytes image = base.serialize();
    CHECK(image.size() == 316);

    const Bytes expected_header{
        'R', 'C', 'I', 'F',
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00,
        0x01, 0x01, 0x00, 0x00,
        0x08, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x3C, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00
    };
    CHECK_BYTES(Bytes(image.begin(), image.begin() + 64), expected_header);

    const Bytes expected_first_entry{
        0x01, 0x00, 0x01, 0x00,
        0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00
    };
    CHECK_BYTES(Bytes(image.begin() + 64, image.begin() + 88),
                expected_first_entry);

    const std::uint16_t ids[8] = {0x01, 0x02, 0x03, 0x04,
                                  0x05, 0x07, 0x08, 0x09};
    for (int i = 0; i < 8; ++i) {
        SegmentEntry entry =
            decode_segment_entry(image.data() + 64 + static_cast<std::size_t>(i) * 24,
                                 24);
        CHECK(static_cast<std::uint16_t>(entry.id) == ids[i]);
        CHECK(entry.flags == kSegmentFlagRequired);
        CHECK(entry.offset == 256u + static_cast<std::uint64_t>(i) * 8u);
        CHECK(entry.size == 4);
    }
    // Empty IR/STRINGS/CONST payloads at their offsets, TYPES payload, padding.
    CHECK(image[256] == 0 && image[257] == 0 && image[258] == 0 &&
          image[259] == 0);
    CHECK(image[280] == 0x11 && image[281] == 0x22 && image[282] == 0x33 &&
          image[283] == 0x44);
    CHECK(image[284] == 0 && image[285] == 0 && image[286] == 0 &&
          image[287] == 0);

    RcifFile parsed = RcifFile::parse(image);
    CHECK(parsed.header.flags == 0);
    CHECK(parsed.header.required_features == kFeatureCore);
    CHECK(parsed.header.optional_features == 0);
    CHECK(parsed.header.target_id == 0);
    CHECK(parsed.segments.size() == 8);
    CHECK(parsed.has(SegmentId::Ir));
    CHECK(parsed.ir().functions.empty());
    CHECK(parsed.strings().entries.empty());
    CHECK(parsed.constants().constants.empty());
    const Segment* types = parsed.find(SegmentId::Types);
    CHECK(types != nullptr);
    if (types != nullptr) {
        CHECK(types->payload == Bytes({0x11, 0x22, 0x33, 0x44}));
    }
    CHECK(parsed.find(SegmentId::Debug) == nullptr);
    CHECK_BYTES(parsed.serialize(), image);

    // All 14 segment IDs allowed in .rci, opaque payloads preserved, optional
    // segment order normalized on write.
    StringTable names;
    names.add("alpha");
    names.add("beta");
    names.add("");
    IrBuilder ir_builder;
    FunctionBuilder& function_builder = ir_builder.begin_function(1, 2);
    function_builder.begin_block(1).emit(Opcode::Ret, 0);
    IrModule module = ir_builder.build();
    ConstPool constants;
    constants.add(Constant::make_i64(1, 2, -7));
    constants.add(Constant::make_string(2, 3, "hello"));

    RcifFile all = make_base_file();
    all.header.flags = kHeaderFlagHasDebug;
    all.header.optional_features =
        kFeatureTemplates | kFeatureEmbed | kFeatureDebug |
        kFeatureTargetConditions | kFeatureAliases | (1ull << 63);
    all.set_strings(names);
    all.set_ir(module);
    all.set_constants(constants);
    all.set_segment(SegmentId::Aliases, Bytes{0x00, 0x01, 0x02},
                    kSegmentFlagOptional);
    all.set_segment(SegmentId::Debug, Bytes{0x42}, kSegmentFlagOptional);
    all.set_segment(SegmentId::Targets, Bytes{0xFF}, kSegmentFlagOptional);
    all.set_segment(SegmentId::Extinfo, Bytes{0x01}, kSegmentFlagOptional);
    all.set_segment(SegmentId::Embed, Bytes{0xDE, 0xAD}, kSegmentFlagOptional);
    all.set_segment(SegmentId::Templates, Bytes{0xBE, 0xEF}, kSegmentFlagOptional);
    Bytes all_image = all.serialize();

    RcifFile all_back = RcifFile::parse(all_image);
    CHECK(all_back.header.flags == all.header.flags);
    CHECK(all_back.header.required_features == all.header.required_features);
    CHECK(all_back.header.optional_features == all.header.optional_features);
    CHECK(all_back.header.target_id == all.header.target_id);
    CHECK(all_back.segments.size() == 14);
    CHECK(all_back.strings().entries == names.entries);
    CHECK(all_back.ir().functions.size() == 1);
    CHECK(all_back.constants().constants.size() == 2);
    std::uint16_t previous_id = 0;
    for (const Segment& segment : all_back.segments) {
        CHECK(static_cast<std::uint16_t>(segment.id) > previous_id);
        previous_id = static_cast<std::uint16_t>(segment.id);
        const Segment* found = all_back.find(segment.id);
        CHECK(found != nullptr);
        if (found != nullptr) {
            CHECK(found->flags == segment.flags);
            CHECK(found->payload == segment.payload);
        }
    }
    for (const Segment& segment : all.segments) {
        const Segment* found = all_back.find(segment.id);
        CHECK(found != nullptr);
        if (found != nullptr) {
            CHECK(found->flags == segment.flags);
            CHECK(found->payload == segment.payload);
        }
    }
    CHECK_BYTES(all_back.serialize(), all_image);
}

void test_container_errors() {
    RcifFile base = make_base_file();
    Bytes image = base.serialize();

    // TYPES payload is opaque in this pass: arbitrary bytes are preserved.
    {
        Bytes mutated = image;
        mutated[280] = 0xFF;
        mutated[281] = 0xFF;
        mutated[282] = 0xFF;
        mutated[283] = 0xFF;
        RcifFile parsed = RcifFile::parse(mutated);
        const Segment* types = parsed.find(SegmentId::Types);
        CHECK(types != nullptr);
        if (types != nullptr) {
            CHECK(types->payload == Bytes({0xFF, 0xFF, 0xFF, 0xFF}));
        }
    }
    // Header/file size and segment table bounds.
    {
        EXPECT_ERROR(RcifFile::parse(Bytes{}), ErrorCode::BadFileSize);
        Bytes bad = image;
        bad[24] ^= 0x01;
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::BadFileSize);
        bad = image;
        bad[16] = 0xFF;
        bad[17] = 0xFF;
        bad[18] = 0xFF;
        bad[19] = 0x7F;
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::BadSegmentTable);
        Bytes truncated(image.begin(), image.end() - 1);
        EXPECT_ERROR(RcifFile::parse(truncated), ErrorCode::BadFileSize);
    }
    // Ordering, duplicates, unknown and forbidden IDs.
    {
        Bytes bad = image;
        for (std::size_t i = 0; i < 24; ++i) {
            std::swap(bad[64 + i], bad[88 + i]);
        }
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::SegmentOrder);
        bad = image;
        for (std::size_t i = 0; i < 24; ++i) {
            bad[88 + i] = bad[64 + i];
        }
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::SegmentDuplicate);
        bad = image;
        bad[64] = 0x11;
        bad[65] = 0x00;
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::UnknownSegment);
        bad = image;
        bad[64 + 2 * 24] = 0x06; // CONST ID -> EXPORTS
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::ForbiddenSegment);
        bad = image;
        bad[64 + 2 * 24] = 0x0D; // CONST ID -> DOCS (reserved, not written)
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::ForbiddenSegment);
        bad = image;
        bad[64 + 20] = 0x01; // entry reserved word
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::BadSegmentTable);
        bad = image;
        bad[64 + 2] = 0x04; // entry flags reserved bit
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::SegmentFlags);
    }
    // Alignment, range and overlap.
    {
        Bytes bad = image;
        put_u64(bad, 64 + 4, 257);
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::SegmentAlignment);
        bad = image;
        put_u64(bad, 64 + 4, 320);
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::SegmentRange);
        bad = image;
        put_u64(bad, 64 + 4, 128);
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::SegmentRange);
        bad = image;
        put_u64(bad, 64 + 24 + 4, 256);
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::SegmentOverlap);
    }
    // Missing mandatory segment: GLOBALS entry becomes TEMPLATES.
    {
        Bytes bad = image;
        bad[64 + 7 * 24] = 0x0A;
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::MissingSegment);
    }
    // Required feature bits unknown: byte 32 is required_features low byte.
    {
        Bytes bad = image;
        bad[32] = 0x80;
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::UnsupportedFeature);
    }
    // Writer-side rules.
    {
        RcifFile no_globals = make_base_file();
        Segment* globals = no_globals.find(SegmentId::Globals);
        CHECK(globals != nullptr);
        if (globals != nullptr) globals->id = SegmentId::Templates;
        EXPECT_ERROR(no_globals.serialize(), ErrorCode::MissingSegment);

        RcifFile forbidden = make_base_file();
        Segment* types = forbidden.find(SegmentId::Types);
        CHECK(types != nullptr);
        if (types != nullptr) types->id = SegmentId::Exports;
        EXPECT_ERROR(forbidden.serialize(), ErrorCode::ForbiddenSegment);

        RcifFile reserved_docs = make_base_file();
        Segment* const_segment = reserved_docs.find(SegmentId::Const);
        CHECK(const_segment != nullptr);
        if (const_segment != nullptr) const_segment->id = SegmentId::Docs;
        EXPECT_ERROR(reserved_docs.serialize(), ErrorCode::ForbiddenSegment);

        RcifFile duplicate = make_base_file();
        duplicate.segments.push_back(
            Segment{SegmentId::Ir, kSegmentFlagRequired, Bytes{0, 0, 0, 0}});
        EXPECT_ERROR(duplicate.serialize(), ErrorCode::SegmentDuplicate);

        RcifFile bad_flags = make_base_file();
        bad_flags.segments[0].flags =
            static_cast<std::uint16_t>(kSegmentFlagRequired | kSegmentFlagOptional);
        EXPECT_ERROR(bad_flags.serialize(), ErrorCode::SegmentFlags);

        RcifFile bad_features = make_base_file();
        bad_features.header.required_features = 1ull << 10;
        EXPECT_ERROR(bad_features.serialize(), ErrorCode::UnsupportedFeature);

        RcifFile bad_target = make_base_file();
        bad_target.header.target_id = 5;
        EXPECT_ERROR(bad_target.serialize(), ErrorCode::BadTargetId);

        RcifFile bad_header_flags = make_base_file();
        bad_header_flags.header.flags = 0x0002;
        EXPECT_ERROR(bad_header_flags.serialize(), ErrorCode::BadHeader);

        RcifFile unknown_id = make_base_file();
        unknown_id.segments[0].id = static_cast<SegmentId>(0x11);
        EXPECT_ERROR(unknown_id.serialize(), ErrorCode::UnknownSegment);

        RcifFile bad_ir = make_base_file();
        Segment* ir_segment = bad_ir.find(SegmentId::Ir);
        CHECK(ir_segment != nullptr);
        if (ir_segment != nullptr) ir_segment->payload = Bytes{0x01};
        EXPECT_ERROR(bad_ir.serialize(), ErrorCode::Truncated);
    }
}

} // namespace

int main() {
    test_header();
    test_segment_entries();
    test_strings();
    test_ir();
    test_consts();
    test_container();
    test_container_errors();

    std::printf("rcif tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
