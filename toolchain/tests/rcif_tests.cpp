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

// Canonical TypeId header shared by the recommended-design tests: the domain
// literal "RCIF-TYPE-v1\0", kind u8 and semantic_flags u16.
Bytes type_id_header(unsigned kind, std::uint16_t semantic_flags) {
    Bytes out;
    append_bytes(out, reinterpret_cast<const std::uint8_t*>("RCIF-TYPE-v1"), 12);
    out.push_back(0x00);
    append_u8(out, static_cast<std::uint8_t>(kind));
    append_u16(out, semantic_flags);
    return out;
}

// Structural TypeRef: tag 0x02 + varuint byte length + TypeId bytes.
Bytes structural_type_ref(const Bytes& type_id) {
    Bytes out{0x02};
    append_varuint(out, static_cast<std::uint64_t>(type_id.size()));
    append_bytes(out, type_id);
    return out;
}

// Finds the payload offset of segment `id` in a serialized image.
std::size_t segment_payload_offset(const Bytes& image, SegmentId id) {
    const Header header = decode_header(image.data(), image.size());
    for (std::uint32_t i = 0; i < header.segment_count; ++i) {
        const SegmentEntry entry = decode_segment_entry(
            image.data() + kHeaderSize + static_cast<std::size_t>(i) * kSegmentEntrySize,
            kSegmentEntrySize);
        if (entry.id == id) return static_cast<std::size_t>(entry.offset);
    }
    return image.size();
}

RcifFile make_base_file() {
    RcifFile file;
    file.header.required_features = kFeatureCore;
    file.header.target_id = static_cast<std::uint16_t>(TargetId::Portable);
    file.set_ir(IrModule{});
    file.set_strings(StringTable{});
    file.set_constants(ConstPool{});
    file.set_types(TypeTable{});
    // SYMBOLS/IMPORTS/DEPENDS/GLOBALS are structured tables now; the empty
    // tables encode as a zero u32 count, keeping the 4-byte payloads.
    file.set_symbols(SymbolTable{});
    file.set_imports(ImportTable{});
    file.set_depends(DependTable{});
    file.set_globals(GlobalTable{});
    return file;
}

// One class record that carries an item for every D17 TypeItem role, with
// distinct values so a roundtrip that swaps fields cannot go unnoticed.
TypeTable make_all_roles_types() {
    TypeTable table;
    TypeRecord record;
    record.type_id = 40;
    record.kind = TypeKind::Class;
    record.flags = static_cast<std::uint16_t>(
        kTypeFlagConst | kTypeFlagVtable | kTypeFlagFinal);
    record.name_ref = 7;
    record.base_type_id = 3;

    TypeItem field;
    field.role = TypeItemRole::Field;
    field.name_ref = 101;
    field.type_id = 102;
    field.visibility = 3;
    record.items.push_back(field);

    TypeItem parameter;
    parameter.role = TypeItemRole::Parameter;
    parameter.flags = 0x1234;
    parameter.name_ref = 103;
    parameter.type_id = 104;
    parameter.default_kind = 5;
    parameter.default_ref = 105;
    record.items.push_back(parameter);

    TypeItem return_item;
    return_item.role = TypeItemRole::Return;
    return_item.flags = 0x0001;
    return_item.type_id = 106;
    record.items.push_back(return_item);

    TypeItem enum_value;
    enum_value.role = TypeItemRole::EnumValue;
    enum_value.name_ref = 107;
    enum_value.value_bits = 0xFEDCBA9876543210ull;
    record.items.push_back(enum_value);

    TypeItem type_param;
    type_param.role = TypeItemRole::TypeParam;
    type_param.name_ref = 108;
    type_param.param_kind = 9;
    record.items.push_back(type_param);

    TypeItem capture;
    capture.role = TypeItemRole::Capture;
    capture.name_ref = 109;
    capture.type_id = 110;
    record.items.push_back(capture);

    TypeItem method;
    method.role = TypeItemRole::Method;
    method.flags = 0xFFFF;
    method.name_ref = 111;
    method.symbol_id = 112;
    method.signature_ref = 113;
    method.visibility = 114;
    method.slot = kTypeItemNoSlot;
    record.items.push_back(method);

    TypeItem constructor_item;
    constructor_item.role = TypeItemRole::Constructor;
    constructor_item.symbol_id = 115;
    constructor_item.signature_ref = 116;
    constructor_item.visibility = 117;
    record.items.push_back(constructor_item);

    TypeItem destructor_item;
    destructor_item.role = TypeItemRole::Destructor;
    destructor_item.symbol_id = 118;
    destructor_item.signature_ref = 119;
    destructor_item.visibility = 120;
    record.items.push_back(destructor_item);

    TypeItem operator_item;
    operator_item.role = TypeItemRole::Operator;
    operator_item.symbol_id = 121;
    operator_item.signature_ref = 122;
    operator_item.visibility = 123;
    record.items.push_back(operator_item);

    TypeItem nested_type;
    nested_type.role = TypeItemRole::NestedType;
    nested_type.name_ref = 124;
    nested_type.type_id = 125;
    nested_type.visibility = 126;
    record.items.push_back(nested_type);

    table.add(record);
    return table;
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

    // Terminator rule (D17 section 8): every block needs at least one
    // instruction and the last one must be in the approved terminator set.
    {
        const std::uint16_t terminators[] = {0x28, 0x29, 0x2A,
                                             0x2B, 0x2C, 0x36};
        for (std::uint16_t opcode : terminators) {
            CHECK(is_terminator_opcode(opcode));
            IrModule module;
            Function function;
            function.func_id = 1;
            function.symbol_id = 1;
            Block block;
            block.block_id = 1;
            Instruction instruction;
            instruction.opcode = opcode;
            block.instructions.push_back(instruction);
            function.blocks.push_back(block);
            module.functions.push_back(function);
            Bytes terminator_bytes = encode_ir(module);
            CHECK(decode_ir(terminator_bytes).functions.size() == 1);
        }
        const std::uint16_t non_terminators[] = {0x00, 0x01, 0x24, 0x27,
                                                 0x2D, 0x37, 0x3B};
        for (std::uint16_t opcode : non_terminators) {
            CHECK(!is_terminator_opcode(opcode));
        }

        // A block ending in NOP is rejected by both writer and reader.
        IrModule nop_module;
        Function nop_function;
        nop_function.func_id = 1;
        nop_function.symbol_id = 1;
        Block nop_block;
        nop_block.block_id = 1;
        Instruction nop_instruction;
        nop_instruction.opcode = static_cast<std::uint16_t>(Opcode::Nop);
        nop_block.instructions.push_back(nop_instruction);
        nop_function.blocks.push_back(nop_block);
        nop_module.functions.push_back(nop_function);
        EXPECT_ERROR(encode_ir(nop_module), ErrorCode::InvalidBlockTerminator);

        Bytes nop_only{
            0x01, 0x00, 0x00, 0x00, // function_count
            0x01,                   // func_id
            0x01,                   // symbol_id
            0x00, 0x00,             // target_id
            0x00, 0x00, 0x00, 0x00, // unit_id
            0x00, 0x00,             // flags
            0x00,                   // local_count
            0x01,                   // block_count
            0x00,                   // exception_count
            0x01,                   // block_id
            0x01,                   // inst_count
            0x00, 0x00,             // opcode NOP
            0x00,                   // instruction flags
            0x00,                   // type_ref
            0x00                    // operand_count
        };
        EXPECT_ERROR(decode_ir(nop_only.data(), nop_only.size()),
                     ErrorCode::InvalidBlockTerminator);

        // A terminator followed by another instruction is still invalid when
        // the block does not end in a terminator (RET then NOP).
        IrModule ret_then_nop = nop_module;
        Instruction return_instruction;
        return_instruction.opcode = static_cast<std::uint16_t>(Opcode::Ret);
        ret_then_nop.functions[0].blocks[0].instructions.insert(
            ret_then_nop.functions[0].blocks[0].instructions.begin(),
            return_instruction);
        EXPECT_ERROR(encode_ir(ret_then_nop),
                     ErrorCode::InvalidBlockTerminator);

        // Empty block: rejected by writer and reader.
        IrModule empty_block_module = nop_module;
        empty_block_module.functions[0].blocks[0].instructions.clear();
        EXPECT_ERROR(encode_ir(empty_block_module), ErrorCode::EmptyBlock);

        Bytes empty_block{
            0x01, 0x00, 0x00, 0x00, // function_count
            0x01,                   // func_id
            0x01,                   // symbol_id
            0x00, 0x00,             // target_id
            0x00, 0x00, 0x00, 0x00, // unit_id
            0x00, 0x00,             // flags
            0x00,                   // local_count
            0x01,                   // block_count
            0x00,                   // exception_count
            0x01,                   // block_id
            0x00                    // inst_count
        };
        EXPECT_ERROR(decode_ir(empty_block.data(), empty_block.size()),
                     ErrorCode::EmptyBlock);

        // A function with no blocks at all stays structurally valid.
        IrModule no_blocks;
        Function no_blocks_function;
        no_blocks_function.func_id = 1;
        no_blocks_function.symbol_id = 1;
        no_blocks.functions.push_back(no_blocks_function);
        CHECK(decode_ir(encode_ir(no_blocks)).functions.size() == 1);
    }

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
    // Every block must end in a terminator, so the CALL is followed by BR.
    Instruction trailing_branch;
    trailing_branch.opcode = static_cast<std::uint16_t>(Opcode::Br);
    first_block.instructions.push_back(trailing_branch);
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
    CHECK(rich_first.blocks[0].instructions.size() == 2);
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
// SYMBOLS / IMPORTS / DEPENDS / GLOBALS
// ---------------------------------------------------------------------------

void test_symbols() {
    SymbolTable table;
    CHECK(table.empty());
    CHECK(table.size() == 0);
    CHECK(table.find(1) == nullptr);

    Symbol first;
    first.symbol_id = 1;
    first.name_ref = 2;
    first.kind = SymbolKind::Type;
    first.flags = 0x0007;
    first.signature_ref = 3;
    first.definition_ref = 4;
    table.add(first);

    Symbol all_flags;
    all_flags.symbol_id = 300;
    all_flags.name_ref = 400;
    all_flags.kind = SymbolKind::TemplateMember;
    all_flags.flags = kSymbolFlagsMask;
    all_flags.signature_ref = 500;
    all_flags.definition_ref = 70000;
    table.add(all_flags);

    CHECK(table.size() == 2);
    CHECK(!table.empty());
    const Symbol* found = table.find(300);
    CHECK(found != nullptr);
    if (found != nullptr) {
        CHECK(found->name_ref == 400);
        CHECK(found->kind == SymbolKind::TemplateMember);
        CHECK(found->flags == kSymbolFlagsMask);
        CHECK(found->signature_ref == 500);
        CHECK(found->definition_ref == 70000);
    }
    CHECK(table.find(301) == nullptr);

    // Golden single-symbol bytes.
    SymbolTable golden;
    golden.add(first);
    Bytes expected{
        0x01, 0x00, 0x00, 0x00, // symbol_count
        0x01,                   // symbol_id
        0x02,                   // name_ref
        0x01,                   // kind = type
        0x07, 0x00,             // flags
        0x03,                   // signature_ref
        0x04                    // definition_ref
    };
    CHECK_BYTES(encode_symbols(golden), expected);

    SymbolTable golden_decoded = decode_symbols(expected);
    CHECK(golden_decoded.size() == 1);
    CHECK(golden_decoded.symbols[0].symbol_id == 1);
    CHECK(golden_decoded.symbols[0].name_ref == 2);
    CHECK(golden_decoded.symbols[0].kind == SymbolKind::Type);
    CHECK(golden_decoded.symbols[0].flags == 0x0007);
    CHECK(golden_decoded.symbols[0].signature_ref == 3);
    CHECK(golden_decoded.symbols[0].definition_ref == 4);

    // Multi-byte varuints roundtrip.
    Bytes encoded = encode_symbols(table);
    SymbolTable decoded = decode_symbols(encoded);
    CHECK(decoded.size() == 2);
    CHECK(decoded.symbols[0].symbol_id == 1);
    CHECK(decoded.symbols[1].symbol_id == 300);
    CHECK(decoded.symbols[1].definition_ref == 70000);
    CHECK_BYTES(encode_symbols(decoded), encoded);

    // Every symbol kind 0..5 is accepted.
    SymbolTable kinds;
    for (std::uint8_t kind = 0; kind <= kSymbolKindMax; ++kind) {
        Symbol symbol;
        symbol.symbol_id = kind;
        symbol.kind = static_cast<SymbolKind>(kind);
        kinds.add(symbol);
    }
    CHECK(decode_symbols(encode_symbols(kinds)).size() == 6);

    // Empty table.
    CHECK_BYTES(encode_symbols(SymbolTable{}), (Bytes{0x00, 0x00, 0x00, 0x00}));

    // Truncation and trailing bytes.
    for (std::size_t cut = 0; cut < encoded.size(); ++cut) {
        EXPECT_ERROR(decode_symbols(encoded.data(), cut), ErrorCode::Truncated);
    }
    Bytes trailing = encoded;
    trailing.push_back(0);
    EXPECT_ERROR(decode_symbols(trailing.data(), trailing.size()),
                 ErrorCode::TrailingBytes);
    Bytes huge_count{0xFF, 0xFF, 0xFF, 0xFF};
    EXPECT_ERROR(decode_symbols(huge_count.data(), huge_count.size()),
                 ErrorCode::Truncated);

    // Invalid kind (writer and reader).
    SymbolTable bad_kind;
    Symbol bad = first;
    bad.kind = static_cast<SymbolKind>(6);
    bad_kind.add(bad);
    EXPECT_ERROR(encode_symbols(bad_kind), ErrorCode::InvalidSymbolKind);
    Bytes bad_kind_bytes = expected;
    bad_kind_bytes[6] = 6;
    EXPECT_ERROR(decode_symbols(bad_kind_bytes.data(), bad_kind_bytes.size()),
                 ErrorCode::InvalidSymbolKind);

    // Reserved flag bits (writer and reader); all documented bits are legal.
    SymbolTable bad_flags;
    bad = first;
    bad.flags = 0x0100;
    bad_flags.add(bad);
    EXPECT_ERROR(encode_symbols(bad_flags), ErrorCode::InvalidSymbolFlags);
    Bytes bad_flag_bytes = expected;
    bad_flag_bytes[8] = 0x01;
    EXPECT_ERROR(decode_symbols(bad_flag_bytes.data(), bad_flag_bytes.size()),
                 ErrorCode::InvalidSymbolFlags);
    SymbolTable known_flags;
    bad = first;
    bad.flags = kSymbolFlagsMask;
    known_flags.add(bad);
    CHECK(decode_symbols(encode_symbols(known_flags)).symbols[0].flags ==
          kSymbolFlagsMask);

    // Duplicate symbol_id (writer and reader).
    SymbolTable duplicate;
    duplicate.add(first);
    Symbol second = first;
    second.name_ref = 9;
    duplicate.add(second);
    EXPECT_ERROR(encode_symbols(duplicate), ErrorCode::DuplicateSymbolId);
    Bytes duplicate_bytes{
        0x02, 0x00, 0x00, 0x00,
        0x01, 0x02, 0x01, 0x07, 0x00, 0x03, 0x04,
        0x01, 0x02, 0x01, 0x07, 0x00, 0x03, 0x04
    };
    EXPECT_ERROR(decode_symbols(duplicate_bytes.data(), duplicate_bytes.size()),
                 ErrorCode::DuplicateSymbolId);
}

void test_imports() {
    ImportTable table;
    CHECK(table.empty());
    CHECK(table.size() == 0);
    CHECK(table.find(5) == nullptr);

    Import first;
    first.import_id = 5;
    first.name_ref = 6;
    first.provider_ref = 7;
    first.kind = 9;
    first.signature_ref = 8;
    first.flags = 0x1234;
    table.add(first);

    // D17 defines no kind/flags semantics: extreme values must survive.
    Import wild;
    wild.import_id = 9;
    wild.name_ref = 600;
    wild.provider_ref = 70000;
    wild.kind = 0xFF;
    wild.signature_ref = 80000;
    wild.flags = 0xFFFF;
    table.add(wild);
    CHECK(table.size() == 2);
    CHECK(!table.empty());
    const Import* found = table.find(9);
    CHECK(found != nullptr);
    if (found != nullptr) {
        CHECK(found->provider_ref == 70000);
        CHECK(found->kind == 0xFF);
        CHECK(found->flags == 0xFFFF);
    }
    CHECK(table.find(6) == nullptr);

    ImportTable golden;
    golden.add(first);
    Bytes expected{
        0x01, 0x00, 0x00, 0x00, // import_count
        0x05,                   // import_id
        0x06,                   // name_ref
        0x07,                   // provider_ref
        0x09,                   // kind
        0x08,                   // signature_ref
        0x34, 0x12              // flags 0x1234
    };
    CHECK_BYTES(encode_imports(golden), expected);

    ImportTable decoded_golden = decode_imports(expected);
    CHECK(decoded_golden.size() == 1);
    CHECK(decoded_golden.imports[0].import_id == 5);
    CHECK(decoded_golden.imports[0].name_ref == 6);
    CHECK(decoded_golden.imports[0].provider_ref == 7);
    CHECK(decoded_golden.imports[0].kind == 9);
    CHECK(decoded_golden.imports[0].signature_ref == 8);
    CHECK(decoded_golden.imports[0].flags == 0x1234);

    Bytes encoded = encode_imports(table);
    ImportTable decoded = decode_imports(encoded);
    CHECK(decoded.size() == 2);
    CHECK(decoded.imports[0].import_id == 5);
    CHECK(decoded.imports[0].kind == 9);
    CHECK(decoded.imports[0].flags == 0x1234);
    CHECK(decoded.imports[1].kind == 0xFF);
    CHECK(decoded.imports[1].flags == 0xFFFF);
    CHECK(decoded.imports[1].signature_ref == 80000);
    CHECK_BYTES(encode_imports(decoded), encoded);

    CHECK_BYTES(encode_imports(ImportTable{}), (Bytes{0x00, 0x00, 0x00, 0x00}));

    for (std::size_t cut = 0; cut < encoded.size(); ++cut) {
        EXPECT_ERROR(decode_imports(encoded.data(), cut), ErrorCode::Truncated);
    }
    Bytes trailing = encoded;
    trailing.push_back(0);
    EXPECT_ERROR(decode_imports(trailing.data(), trailing.size()),
                 ErrorCode::TrailingBytes);
    Bytes huge_count{0xFF, 0xFF, 0xFF, 0xFF};
    EXPECT_ERROR(decode_imports(huge_count.data(), huge_count.size()),
                 ErrorCode::Truncated);

    // Duplicate import_id (structural rule; writer and reader).
    ImportTable duplicate;
    duplicate.add(first);
    Import second = first;
    second.name_ref = 10;
    duplicate.add(second);
    EXPECT_ERROR(encode_imports(duplicate), ErrorCode::DuplicateImportId);
    Bytes duplicate_bytes{
        0x02, 0x00, 0x00, 0x00,
        0x05, 0x06, 0x07, 0x09, 0x08, 0x34, 0x12,
        0x05, 0x06, 0x07, 0x09, 0x08, 0x34, 0x12
    };
    EXPECT_ERROR(decode_imports(duplicate_bytes.data(), duplicate_bytes.size()),
                 ErrorCode::DuplicateImportId);
}

void test_depends() {
    DependTable table;
    CHECK(table.empty());
    CHECK(table.size() == 0);
    CHECK(table.find(3) == nullptr);

    // D17 defines no Depend flag bits: extreme values must survive.
    table.add(Depend{3, 0xABCD});
    table.add(Depend{70000, 0xFFFF});
    CHECK(table.size() == 2);
    CHECK(!table.empty());
    const Depend* found = table.find(70000);
    CHECK(found != nullptr);
    if (found != nullptr) {
        CHECK(found->flags == 0xFFFF);
    }
    CHECK(table.find(4) == nullptr);

    DependTable golden;
    golden.add(Depend{3, 0xABCD});
    Bytes expected{
        0x01, 0x00, 0x00, 0x00, // depend_count
        0x03,                   // name_ref
        0xCD, 0xAB              // flags 0xABCD
    };
    CHECK_BYTES(encode_depends(golden), expected);

    DependTable decoded_golden = decode_depends(expected);
    CHECK(decoded_golden.size() == 1);
    CHECK(decoded_golden.depends[0].name_ref == 3);
    CHECK(decoded_golden.depends[0].flags == 0xABCD);

    Bytes encoded = encode_depends(table);
    DependTable decoded = decode_depends(encoded);
    CHECK(decoded.size() == 2);
    CHECK(decoded.depends[0].name_ref == 3);
    CHECK(decoded.depends[0].flags == 0xABCD);
    CHECK(decoded.depends[1].name_ref == 70000);
    CHECK(decoded.depends[1].flags == 0xFFFF);
    CHECK_BYTES(encode_depends(decoded), encoded);

    // Duplicate name_ref entries are not rejected: D17 defines no rule, and
    // find() returns the first match.
    DependTable repeated;
    repeated.add(Depend{3, 1});
    repeated.add(Depend{3, 2});
    CHECK(decode_depends(encode_depends(repeated)).size() == 2);
    const Depend* first_match = repeated.find(3);
    CHECK(first_match != nullptr);
    if (first_match != nullptr) CHECK(first_match->flags == 1);

    CHECK_BYTES(encode_depends(DependTable{}), (Bytes{0x00, 0x00, 0x00, 0x00}));

    for (std::size_t cut = 0; cut < encoded.size(); ++cut) {
        EXPECT_ERROR(decode_depends(encoded.data(), cut), ErrorCode::Truncated);
    }
    Bytes trailing = encoded;
    trailing.push_back(0);
    EXPECT_ERROR(decode_depends(trailing.data(), trailing.size()),
                 ErrorCode::TrailingBytes);
    Bytes huge_count{0xFF, 0xFF, 0xFF, 0xFF};
    EXPECT_ERROR(decode_depends(huge_count.data(), huge_count.size()),
                 ErrorCode::Truncated);
}

void test_globals() {
    GlobalTable table;
    CHECK(table.empty());
    CHECK(table.size() == 0);
    CHECK(table.find(1) == nullptr);

    Global first;
    first.global_id = 1;
    first.symbol_id = 2;
    first.type_id = 3;
    first.init_kind = GlobalInitKind::Function;
    first.init_ref = 4;
    first.flags = 0x0005;
    table.add(first);

    Global all_flags;
    all_flags.global_id = 300;
    all_flags.symbol_id = 400;
    all_flags.type_id = 500;
    all_flags.init_kind = GlobalInitKind::Const;
    all_flags.init_ref = 70000;
    all_flags.flags = kGlobalFlagsMask;
    table.add(all_flags);

    Global zero_init;
    zero_init.global_id = 7;
    zero_init.init_kind = GlobalInitKind::Zero;
    table.add(zero_init);

    CHECK(table.size() == 3);
    CHECK(!table.empty());
    const Global* found = table.find(300);
    CHECK(found != nullptr);
    if (found != nullptr) {
        CHECK(found->symbol_id == 400);
        CHECK(found->type_id == 500);
        CHECK(found->init_kind == GlobalInitKind::Const);
        CHECK(found->init_ref == 70000);
        CHECK(found->flags == kGlobalFlagsMask);
    }
    CHECK(table.find(301) == nullptr);

    GlobalTable golden;
    golden.add(first);
    Bytes expected{
        0x01, 0x00, 0x00, 0x00, // global_count
        0x01,                   // global_id
        0x02,                   // symbol_id
        0x03,                   // type_id
        0x02,                   // init_kind = function
        0x04,                   // init_ref
        0x05, 0x00              // flags 0x0005
    };
    CHECK_BYTES(encode_globals(golden), expected);

    GlobalTable decoded_golden = decode_globals(expected);
    CHECK(decoded_golden.size() == 1);
    CHECK(decoded_golden.globals[0].global_id == 1);
    CHECK(decoded_golden.globals[0].symbol_id == 2);
    CHECK(decoded_golden.globals[0].type_id == 3);
    CHECK(decoded_golden.globals[0].init_kind == GlobalInitKind::Function);
    CHECK(decoded_golden.globals[0].init_ref == 4);
    CHECK(decoded_golden.globals[0].flags == 0x0005);

    Bytes encoded = encode_globals(table);
    GlobalTable decoded = decode_globals(encoded);
    CHECK(decoded.size() == 3);
    CHECK(decoded.globals[1].global_id == 300);
    CHECK(decoded.globals[1].init_ref == 70000);
    CHECK(decoded.globals[1].flags == kGlobalFlagsMask);
    CHECK(decoded.globals[2].init_kind == GlobalInitKind::Zero);
    CHECK_BYTES(encode_globals(decoded), encoded);

    // Every init_kind 0..2 is accepted.
    GlobalTable kinds;
    for (std::uint8_t kind = 0; kind <= kGlobalInitKindMax; ++kind) {
        Global global;
        global.global_id = kind;
        global.init_kind = static_cast<GlobalInitKind>(kind);
        kinds.add(global);
    }
    CHECK(decode_globals(encode_globals(kinds)).size() == 3);

    CHECK_BYTES(encode_globals(GlobalTable{}), (Bytes{0x00, 0x00, 0x00, 0x00}));

    for (std::size_t cut = 0; cut < encoded.size(); ++cut) {
        EXPECT_ERROR(decode_globals(encoded.data(), cut), ErrorCode::Truncated);
    }
    Bytes trailing = encoded;
    trailing.push_back(0);
    EXPECT_ERROR(decode_globals(trailing.data(), trailing.size()),
                 ErrorCode::TrailingBytes);
    Bytes huge_count{0xFF, 0xFF, 0xFF, 0xFF};
    EXPECT_ERROR(decode_globals(huge_count.data(), huge_count.size()),
                 ErrorCode::Truncated);

    // Invalid init_kind (writer and reader).
    GlobalTable bad_init;
    Global bad = first;
    bad.init_kind = static_cast<GlobalInitKind>(3);
    bad_init.add(bad);
    EXPECT_ERROR(encode_globals(bad_init), ErrorCode::InvalidGlobalInitKind);
    Bytes bad_init_bytes = expected;
    bad_init_bytes[7] = 3;
    EXPECT_ERROR(decode_globals(bad_init_bytes.data(), bad_init_bytes.size()),
                 ErrorCode::InvalidGlobalInitKind);

    // Reserved flag bits (writer and reader); bits 0..2 are legal.
    GlobalTable bad_flags;
    bad = first;
    bad.flags = 0x0008;
    bad_flags.add(bad);
    EXPECT_ERROR(encode_globals(bad_flags), ErrorCode::InvalidGlobalFlags);
    Bytes bad_flag_bytes = expected;
    bad_flag_bytes[10] = 0x01;
    EXPECT_ERROR(decode_globals(bad_flag_bytes.data(), bad_flag_bytes.size()),
                 ErrorCode::InvalidGlobalFlags);
    GlobalTable known_flags;
    bad = first;
    bad.flags = kGlobalFlagsMask;
    known_flags.add(bad);
    CHECK(decode_globals(encode_globals(known_flags)).globals[0].flags ==
          kGlobalFlagsMask);

    // Duplicate global_id (writer and reader).
    GlobalTable duplicate;
    duplicate.add(first);
    Global second = first;
    second.symbol_id = 9;
    duplicate.add(second);
    EXPECT_ERROR(encode_globals(duplicate), ErrorCode::DuplicateGlobalId);
    Bytes duplicate_bytes{
        0x02, 0x00, 0x00, 0x00,
        0x01, 0x02, 0x03, 0x02, 0x04, 0x05, 0x00,
        0x01, 0x02, 0x03, 0x02, 0x04, 0x05, 0x00
    };
    EXPECT_ERROR(decode_globals(duplicate_bytes.data(), duplicate_bytes.size()),
                 ErrorCode::DuplicateGlobalId);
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
// TYPES
// ---------------------------------------------------------------------------

void test_types() {
    // Corrected kind table: scalar block is contiguous 0..7; Struct is 8
    // (D17's old "record"), followed by named aggregates, indirection,
    // compounds, and generic/pack kinds. There is no Record kind.
    CHECK(static_cast<unsigned>(TypeKind::Void) == 0);
    CHECK(static_cast<unsigned>(TypeKind::Bool) == 1);
    CHECK(static_cast<unsigned>(TypeKind::Char) == 2);
    CHECK(static_cast<unsigned>(TypeKind::Short) == 3);
    CHECK(static_cast<unsigned>(TypeKind::Int) == 4);
    CHECK(static_cast<unsigned>(TypeKind::Long) == 5);
    CHECK(static_cast<unsigned>(TypeKind::Float) == 6);
    CHECK(static_cast<unsigned>(TypeKind::Double) == 7);
    CHECK(static_cast<unsigned>(TypeKind::Struct) == 8);
    CHECK(static_cast<unsigned>(TypeKind::Class) == 9);
    CHECK(static_cast<unsigned>(TypeKind::Enum) == 10);
    CHECK(static_cast<unsigned>(TypeKind::Nominal) == 11);
    CHECK(static_cast<unsigned>(TypeKind::Pointer) == 12);
    CHECK(static_cast<unsigned>(TypeKind::Reference) == 13);
    CHECK(static_cast<unsigned>(TypeKind::RvalueReference) == 14);
    CHECK(static_cast<unsigned>(TypeKind::Array) == 15);
    CHECK(static_cast<unsigned>(TypeKind::Function) == 16);
    CHECK(static_cast<unsigned>(TypeKind::Method) == 17);
    CHECK(static_cast<unsigned>(TypeKind::TypeParam) == 18);
    CHECK(static_cast<unsigned>(TypeKind::Group) == 19);
    CHECK(static_cast<unsigned>(TypeKind::Pack) == 20);
    CHECK(kTypeKindMax == 20);

    // Flags and documented-only TypeId semantic flag values.
    CHECK(kTypeFlagStdOrigin == 0x0001u);
    CHECK(kTypeFlagConst == 0x0002u);
    CHECK(kTypeFlagVirtual == 0x0004u);
    CHECK(kTypeFlagOverride == 0x0008u);
    CHECK(kTypeFlagFinal == 0x0010u);
    CHECK(kTypeFlagThreadLocal == 0x0020u);
    CHECK(kTypeFlagVtable == 0x0040u);
    CHECK(kTypeFlagUnsigned == 0x0080u);
    CHECK(kTypeFlagsMask == 0x00FFu);
    CHECK(kTypeSemanticFlagConst == 0x0001u);
    CHECK(kTypeSemanticFlagVirtual == 0x0002u);
    CHECK(kTypeSemanticFlagOverride == 0x0004u);
    CHECK(kTypeSemanticFlagFinal == 0x0008u);
    CHECK(kTypeSemanticFlagVtable == 0x0010u);
    CHECK(kTypeSemanticFlagUnsigned == 0x0020u);
    CHECK(kTypeSemanticFlagsMask == 0x003Fu);
    CHECK(static_cast<unsigned>(TypeItemRole::Field) == 0);
    CHECK(static_cast<unsigned>(TypeItemRole::Parameter) == 1);
    CHECK(static_cast<unsigned>(TypeItemRole::Return) == 2);
    CHECK(static_cast<unsigned>(TypeItemRole::EnumValue) == 3);
    CHECK(static_cast<unsigned>(TypeItemRole::TypeParam) == 4);
    CHECK(static_cast<unsigned>(TypeItemRole::Capture) == 5);
    CHECK(static_cast<unsigned>(TypeItemRole::Method) == 6);
    CHECK(static_cast<unsigned>(TypeItemRole::Constructor) == 7);
    CHECK(static_cast<unsigned>(TypeItemRole::Destructor) == 8);
    CHECK(static_cast<unsigned>(TypeItemRole::Operator) == 9);
    CHECK(static_cast<unsigned>(TypeItemRole::NestedType) == 10);
    CHECK(static_cast<unsigned>(TypeItemRole::GroupItem) == 11);
    CHECK(static_cast<unsigned>(TypeItemRole::PackItem) == 12);
    CHECK(kTypeItemRoleMax == 12);

    // Golden TYPES payload: one Struct record with one field item.
    TypeTable golden;
    TypeRecord golden_record;
    golden_record.type_id = 1;
    golden_record.kind = TypeKind::Struct;
    golden_record.flags = 0;
    golden_record.name_ref = 2;
    golden_record.base_type_id = 0;
    TypeItem golden_field;
    golden_field.role = TypeItemRole::Field;
    golden_field.name_ref = 3;
    golden_field.type_id = 4;
    golden_field.visibility = 1;
    golden_record.items.push_back(golden_field);
    CHECK(golden.add(golden_record) == 0);
    CHECK(golden.size() == 1);
    CHECK(!golden.empty());
    CHECK(golden.find(1) != nullptr);
    CHECK(golden.find(1)->kind == TypeKind::Struct);
    CHECK(golden.find(2) == nullptr);

    Bytes golden_bytes{
        0x01, 0x00, 0x00, 0x00,             // type_count
        0x01,                               // type_id
        0x08,                               // kind Struct
        0x00, 0x00,                         // flags
        0x02,                               // name_ref
        0x00,                               // base_type_id
        0x01,                               // item_count
        0x00, 0x00, 0x00,                   // role field, item flags
        0x03, 0x04, 0x01                    // name_ref, type_id, visibility
    };
    CHECK_BYTES(encode_types(golden), golden_bytes);

    TypeTable golden_back = decode_types(golden_bytes);
    CHECK(golden_back.size() == 1);
    if (golden_back.size() == 1) {
        const TypeRecord& record = golden_back.types[0];
        CHECK(record.type_id == 1);
        CHECK(record.kind == TypeKind::Struct);
        CHECK(record.flags == 0);
        CHECK(record.name_ref == 2);
        CHECK(record.base_type_id == 0);
        CHECK(record.items.size() == 1);
        if (record.items.size() == 1) {
            const TypeItem& item = record.items[0];
            CHECK(item.role == TypeItemRole::Field);
            CHECK(item.flags == 0);
            CHECK(item.name_ref == 3);
            CHECK(item.type_id == 4);
            CHECK(item.visibility == 1);
        }
    }

    for (std::size_t cut = 0; cut < golden_bytes.size(); ++cut) {
        EXPECT_ERROR(decode_types(golden_bytes.data(), cut), ErrorCode::Truncated);
    }
    Bytes trailing = golden_bytes;
    trailing.push_back(0x00);
    EXPECT_ERROR(decode_types(trailing.data(), trailing.size()),
                 ErrorCode::TrailingBytes);
    EXPECT_ERROR(decode_types(nullptr, 0), ErrorCode::Truncated);

    // Every kind 0..20 round-trips.
    for (unsigned kind = 0; kind <= kTypeKindMax; ++kind) {
        TypeTable table;
        TypeRecord record;
        record.type_id = 100 + kind;
        record.kind = static_cast<TypeKind>(kind);
        if (record.kind == TypeKind::Array) record.array_bounds = {3};
        table.add(record);
        TypeTable back = decode_types(encode_types(table));
        CHECK(back.size() == 1);
        CHECK(back.types[0].kind == static_cast<TypeKind>(kind));
    }

    // Empty table is a 4-byte zero count.
    CHECK_BYTES(encode_types(TypeTable{}), (Bytes{0x00, 0x00, 0x00, 0x00}));
    TypeTable empty_back = decode_types(Bytes{0x00, 0x00, 0x00, 0x00});
    CHECK(empty_back.empty());
    EXPECT_ERROR(decode_types(Bytes{0x00, 0x00, 0x00}), ErrorCode::Truncated);

    // Reserved flag bits are rejected; all eight documented bits pass through.
    {
        TypeTable reserved;
        TypeRecord record;
        record.type_id = 1;
        record.kind = TypeKind::Int;
        record.flags = 0x0100;
        reserved.add(record);
        EXPECT_ERROR(encode_types(reserved), ErrorCode::InvalidTypeFlags);
        record.flags = 0x8000;
        reserved.types[0].flags = record.flags;
        EXPECT_ERROR(encode_types(reserved), ErrorCode::InvalidTypeFlags);

        TypeTable all_flags;
        record.flags = kTypeFlagsMask;
        all_flags.add(record);
        TypeTable back = decode_types(encode_types(all_flags));
        CHECK(back.types[0].flags == kTypeFlagsMask);
    }

    // The unsigned flag is legal only on char/short/int/long. Loop every kind
    // so a future kind added to the table cannot silently bypass this rule.
    for (unsigned kind = 0; kind <= kTypeKindMax; ++kind) {
        TypeTable table;
        TypeRecord record;
        record.type_id = 1;
        record.kind = static_cast<TypeKind>(kind);
        if (record.kind == TypeKind::Array) record.array_bounds = {1};
        record.flags = kTypeFlagUnsigned;
        table.add(record);
        const bool unsigned_allowed = kind == 2 || kind == 3 || kind == 4 || kind == 5;
        if (unsigned_allowed) {
            TypeTable back = decode_types(encode_types(table));
            CHECK(back.types[0].flags == kTypeFlagUnsigned);
        } else {
            EXPECT_ERROR(encode_types(table), ErrorCode::InvalidTypeFlags);
        }
    }

    // A record with an invalid kind, and malformed kind/flags bytes in the
    // stream, are all rejected.
    {
        TypeTable bad_kind;
        TypeRecord record;
        record.type_id = 1;
        record.kind = static_cast<TypeKind>(21);
        bad_kind.add(record);
        EXPECT_ERROR(encode_types(bad_kind), ErrorCode::InvalidTypeKind);

        TypeTable int_table;
        TypeRecord int_record;
        int_record.type_id = 1;
        int_record.kind = TypeKind::Int;
        int_table.add(int_record);
        Bytes int_bytes = encode_types(int_table);
        CHECK_BYTES(int_bytes, (Bytes{0x01, 0x00, 0x00, 0x00,
                                       0x01, 0x04, 0x00, 0x00,
                                       0x00, 0x00, 0x00}));
        Bytes bad_kind_bytes = int_bytes;
        bad_kind_bytes[5] = 21;
        EXPECT_ERROR(decode_types(bad_kind_bytes.data(), bad_kind_bytes.size()),
                     ErrorCode::InvalidTypeKind);
        Bytes bad_flags_bytes = int_bytes;
        bad_flags_bytes[7] = 0x01; // reserved bit 8
        EXPECT_ERROR(decode_types(bad_flags_bytes.data(), bad_flags_bytes.size()),
                     ErrorCode::InvalidTypeFlags);
        Bytes bad_unsigned_bytes = int_bytes;
        bad_unsigned_bytes[5] = 1;    // bool
        bad_unsigned_bytes[6] = 0x80; // unsigned
        EXPECT_ERROR(
            decode_types(bad_unsigned_bytes.data(), bad_unsigned_bytes.size()),
            ErrorCode::InvalidTypeFlags);
    }

    // Array dimensions and TypeParam index are part of the corrected type
    // metadata, not inferred from strings or local ids.
    {
        TypeTable array_table;
        TypeRecord array_record;
        array_record.type_id = 1;
        array_record.kind = TypeKind::Array;
        array_record.base_type_id = 3;
        array_record.array_bounds = {3, 4};
        array_table.add(array_record);
        Bytes array_bytes = encode_types(array_table);
        CHECK_BYTES(array_bytes,
                    (Bytes{0x01, 0x00, 0x00, 0x00,
                           0x01, 0x0F, 0x00, 0x00, 0x00, 0x03,
                           0x02, 0x03, 0x04, 0x00}));
        TypeTable array_back = decode_types(array_bytes);
        CHECK(array_back.types[0].kind == TypeKind::Array);
        CHECK(array_back.types[0].array_bounds ==
              (std::vector<std::uint64_t>{3, 4}));
        CHECK(array_back.types[0].type_param_index == 0);

        TypeTable param_table;
        TypeRecord param_record;
        param_record.type_id = 2;
        param_record.kind = TypeKind::TypeParam;
        param_record.name_ref = 5;
        param_record.type_param_index = 2;
        param_table.add(param_record);
        TypeTable param_back = decode_types(encode_types(param_table));
        CHECK(param_back.types[0].kind == TypeKind::TypeParam);
        CHECK(param_back.types[0].type_param_index == 2);
        CHECK(param_back.types[0].array_bounds.empty());
    }

    // Array/TypeParam metadata is kind-specific and rejected on other kinds.
    {
        TypeTable empty_array;
        TypeRecord array_record;
        array_record.type_id = 1;
        array_record.kind = TypeKind::Array;
        empty_array.add(array_record);
        EXPECT_ERROR(encode_types(empty_array), ErrorCode::InvalidTypeMetadata);

        TypeTable scalar_bounds;
        TypeRecord scalar;
        scalar.type_id = 1;
        scalar.kind = TypeKind::Int;
        scalar.array_bounds = {4};
        scalar_bounds.add(scalar);
        EXPECT_ERROR(encode_types(scalar_bounds), ErrorCode::InvalidTypeMetadata);

        TypeTable scalar_index;
        scalar.array_bounds.clear();
        scalar.type_param_index = 1;
        scalar_index.add(scalar);
        EXPECT_ERROR(encode_types(scalar_index), ErrorCode::InvalidTypeMetadata);

        TypeTable param_bounds;
        TypeRecord param;
        param.type_id = 1;
        param.kind = TypeKind::TypeParam;
        param.array_bounds = {2};
        param_bounds.add(param);
        EXPECT_ERROR(encode_types(param_bounds), ErrorCode::InvalidTypeMetadata);
    }

    // The unsigned flag round-trips on each allowed kind.
    for (TypeKind kind : {TypeKind::Char, TypeKind::Short, TypeKind::Int,
                          TypeKind::Long}) {
        TypeTable table;
        TypeRecord record;
        record.type_id = 9;
        record.kind = kind;
        record.flags = static_cast<std::uint16_t>(kTypeFlagUnsigned | kTypeFlagConst);
        table.add(record);
        TypeTable back = decode_types(encode_types(table));
        CHECK(back.types[0].kind == kind);
        CHECK(back.types[0].flags ==
              (kTypeFlagUnsigned | kTypeFlagConst));
    }

    // Duplicate type_ids.
    {
        TypeTable duplicate;
        TypeRecord first;
        first.type_id = 1;
        first.kind = TypeKind::Int;
        TypeRecord second;
        second.type_id = 1;
        second.kind = TypeKind::Float;
        duplicate.add(first);
        duplicate.add(second);
        EXPECT_ERROR(encode_types(duplicate), ErrorCode::DuplicateTypeId);

        Bytes duplicate_bytes{
            0x02, 0x00, 0x00, 0x00,
            0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, // type_id 1, int
            0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00  // type_id 1, float
        };
        EXPECT_ERROR(decode_types(duplicate_bytes.data(), duplicate_bytes.size()),
                     ErrorCode::DuplicateTypeId);
    }

    // Const applies to the node it directly prefixes:
    //   const int*        -> Pointer(base = const Int), pointer flags clear
    //   const (int*)      -> Pointer with the const flag, base = Int
    //   const int&        -> Reference(base = const Int), reference clear
    //   const int&&       -> RvalueReference(base = const Int), reference clear
    {
        TypeTable table;
        TypeRecord int_type;
        int_type.type_id = 1;
        int_type.kind = TypeKind::Int;
        table.add(int_type);

        TypeRecord const_int;
        const_int.type_id = 2;
        const_int.kind = TypeKind::Int;
        const_int.flags = kTypeFlagConst;
        table.add(const_int);

        TypeRecord pointer_to_const;
        pointer_to_const.type_id = 3;
        pointer_to_const.kind = TypeKind::Pointer;
        pointer_to_const.base_type_id = 2;
        table.add(pointer_to_const);

        TypeRecord const_pointer;
        const_pointer.type_id = 4;
        const_pointer.kind = TypeKind::Pointer;
        const_pointer.flags = kTypeFlagConst;
        const_pointer.base_type_id = 1;
        table.add(const_pointer);

        TypeRecord reference_to_const;
        reference_to_const.type_id = 5;
        reference_to_const.kind = TypeKind::Reference;
        reference_to_const.base_type_id = 2;
        table.add(reference_to_const);

        TypeRecord rvalue_reference_to_const;
        rvalue_reference_to_const.type_id = 6;
        rvalue_reference_to_const.kind = TypeKind::RvalueReference;
        rvalue_reference_to_const.base_type_id = 2;
        table.add(rvalue_reference_to_const);

        TypeRecord reference_to_int;
        reference_to_int.type_id = 7;
        reference_to_int.kind = TypeKind::Reference;
        reference_to_int.base_type_id = 1;
        table.add(reference_to_int);

        TypeTable back = decode_types(encode_types(table));
        const TypeRecord* pointer = back.find(3);
        const TypeRecord* const_pointer_back = back.find(4);
        const TypeRecord* reference = back.find(5);
        const TypeRecord* rvalue_reference = back.find(6);
        const TypeRecord* plain_reference = back.find(7);
        const TypeRecord* const_int_back = back.find(2);
        const TypeRecord* int_back = back.find(1);
        CHECK(pointer != nullptr);
        CHECK(const_pointer_back != nullptr);
        CHECK(reference != nullptr);
        CHECK(rvalue_reference != nullptr);
        CHECK(plain_reference != nullptr);
        CHECK(const_int_back != nullptr);
        CHECK(int_back != nullptr);
        if (pointer != nullptr && const_pointer_back != nullptr &&
            reference != nullptr && rvalue_reference != nullptr &&
            plain_reference != nullptr && const_int_back != nullptr &&
            int_back != nullptr) {
            CHECK(pointer->kind == TypeKind::Pointer);
            CHECK(pointer->flags == 0);
            CHECK(pointer->base_type_id == 2);
            CHECK((const_int_back->flags & kTypeFlagConst) != 0);

            CHECK(const_pointer_back->kind == TypeKind::Pointer);
            CHECK((const_pointer_back->flags & kTypeFlagConst) != 0);
            CHECK(const_pointer_back->base_type_id == 1);
            CHECK((int_back->flags & kTypeFlagConst) == 0);

            CHECK(reference->kind == TypeKind::Reference);
            CHECK(reference->flags == 0);
            CHECK(reference->base_type_id == 2);
            CHECK(rvalue_reference->kind == TypeKind::RvalueReference);
            CHECK(rvalue_reference->flags == 0);
            CHECK(rvalue_reference->base_type_id == 2);

            CHECK(plain_reference->kind == TypeKind::Reference);
            CHECK(plain_reference->flags == 0);
            CHECK(plain_reference->base_type_id == 1);
        }
    }

    // All TypeItem roles round-trip with their role-specific fields, item
    // flags preserved verbatim, and non-role fields left at their defaults.
    {
        TypeTable all_roles = make_all_roles_types();
        Bytes all_roles_bytes = encode_types(all_roles);
        TypeTable back = decode_types(all_roles_bytes);
        CHECK(back.size() == 1);
        const TypeRecord* record = back.find(40);
        CHECK(record != nullptr);
        if (record != nullptr) {
            CHECK(record->type_id == 40);
            CHECK(record->kind == TypeKind::Class);
            CHECK(record->flags ==
                  static_cast<std::uint16_t>(kTypeFlagConst | kTypeFlagVtable |
                                             kTypeFlagFinal));
            CHECK(record->name_ref == 7);
            CHECK(record->base_type_id == 3);
            CHECK(record->items.size() == 11);
            if (record->items.size() == 11) {
                const TypeItem& field = record->items[0];
                CHECK(field.role == TypeItemRole::Field);
                CHECK(field.flags == 0);
                CHECK(field.name_ref == 101);
                CHECK(field.type_id == 102);
                CHECK(field.visibility == 3);
                CHECK(field.symbol_id == 0 && field.slot == 0);

                const TypeItem& parameter = record->items[1];
                CHECK(parameter.role == TypeItemRole::Parameter);
                CHECK(parameter.flags == 0x1234);
                CHECK(parameter.name_ref == 103);
                CHECK(parameter.type_id == 104);
                CHECK(parameter.default_kind == 5);
                CHECK(parameter.default_ref == 105);
                CHECK(parameter.value_bits == 0);

                const TypeItem& return_item = record->items[2];
                CHECK(return_item.role == TypeItemRole::Return);
                CHECK(return_item.flags == 0x0001);
                CHECK(return_item.type_id == 106);
                CHECK(return_item.name_ref == 0);
                CHECK(return_item.visibility == 0);

                const TypeItem& enum_value = record->items[3];
                CHECK(enum_value.role == TypeItemRole::EnumValue);
                CHECK(enum_value.name_ref == 107);
                CHECK(enum_value.value_bits == 0xFEDCBA9876543210ull);

                const TypeItem& type_param = record->items[4];
                CHECK(type_param.role == TypeItemRole::TypeParam);
                CHECK(type_param.name_ref == 108);
                CHECK(type_param.param_kind == 9);

                const TypeItem& capture = record->items[5];
                CHECK(capture.role == TypeItemRole::Capture);
                CHECK(capture.name_ref == 109);
                CHECK(capture.type_id == 110);

                const TypeItem& method = record->items[6];
                CHECK(method.role == TypeItemRole::Method);
                CHECK(method.flags == 0xFFFF);
                CHECK(method.name_ref == 111);
                CHECK(method.symbol_id == 112);
                CHECK(method.signature_ref == 113);
                CHECK(method.visibility == 114);
                CHECK(method.slot == 0xFFFF);

                const TypeItem& constructor_item = record->items[7];
                CHECK(constructor_item.role == TypeItemRole::Constructor);
                CHECK(constructor_item.symbol_id == 115);
                CHECK(constructor_item.signature_ref == 116);
                CHECK(constructor_item.visibility == 117);
                CHECK(constructor_item.name_ref == 0);

                const TypeItem& destructor_item = record->items[8];
                CHECK(destructor_item.role == TypeItemRole::Destructor);
                CHECK(destructor_item.symbol_id == 118);
                CHECK(destructor_item.signature_ref == 119);
                CHECK(destructor_item.visibility == 120);

                const TypeItem& operator_item = record->items[9];
                CHECK(operator_item.role == TypeItemRole::Operator);
                CHECK(operator_item.symbol_id == 121);
                CHECK(operator_item.signature_ref == 122);
                CHECK(operator_item.visibility == 123);

                const TypeItem& nested_type = record->items[10];
                CHECK(nested_type.role == TypeItemRole::NestedType);
                CHECK(nested_type.name_ref == 124);
                CHECK(nested_type.type_id == 125);
                CHECK(nested_type.visibility == 126);
            }
        }
        CHECK_BYTES(encode_types(back), all_roles_bytes);
    }

    // Invalid TypeItem role is rejected by both the writer and the reader.
    {
        TypeTable bad_role;
        TypeRecord record;
        record.type_id = 1;
        record.kind = TypeKind::Pointer;
        TypeItem item;
        item.role = static_cast<TypeItemRole>(11);
        record.items.push_back(item);
        bad_role.add(record);
        EXPECT_ERROR(encode_types(bad_role), ErrorCode::InvalidTypeItemRole);

        Bytes bad_role_bytes{
            0x01, 0x00, 0x00, 0x00,
            0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x01,
            0x0B, 0x00, 0x00, 0x00 // role 11, flags, one payload byte
        };
        EXPECT_ERROR(decode_types(bad_role_bytes.data(), bad_role_bytes.size()),
                     ErrorCode::InvalidTypeItemRole);
    }

    // Counts that cannot fit the remaining bytes are rejected before any
    // allocation, both at table and item level.
    {
        EXPECT_ERROR(decode_types(Bytes{0xFF, 0xFF, 0xFF, 0xFF}),
                     ErrorCode::Truncated);
        Bytes count_two = encode_types(golden);
        count_two[0] = 0x02;
        EXPECT_ERROR(decode_types(count_two.data(), count_two.size()),
                     ErrorCode::Truncated);
        Bytes item_count_two = golden_bytes;
        item_count_two[10] = 0x02; // one record, claims two field items
        EXPECT_ERROR(decode_types(item_count_two.data(), item_count_two.size()),
                     ErrorCode::Truncated);
    }

    // A missing TYPES segment is reported as such by the container accessor.
    {
        RcifFile missing;
        EXPECT_ERROR(missing.types(), ErrorCode::MissingSegment);
    }
}

// ---------------------------------------------------------------------------
// Canonical TypeId / TypeRef (recommended design)
// ---------------------------------------------------------------------------

void test_type_ids_basic() {
    // type_id 0 is reserved as no-type/none and may not be a recorded type.
    {
        TypeTable table;
        TypeRecord zero;
        zero.type_id = 0;
        zero.kind = TypeKind::Int;
        table.add(zero);
        EXPECT_ERROR(validate_types(table), ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_types(table), ErrorCode::InvalidTypeMetadata);
        StringTable strings;
        EXPECT_ERROR(encode_type_id(table, strings, 1),
                     ErrorCode::InvalidTypeMetadata);

        TypeTable empty;
        EXPECT_ERROR(encode_type_id(empty, strings, 0),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_id(empty, strings, 9),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_ref(empty, strings, 9),
                     ErrorCode::InvalidTypeMetadata);
    }

    // encode_type_ref(..., 0) is the 0x00 none tag.
    CHECK_BYTES(encode_type_ref(TypeTable{}, StringTable{}, 0), (Bytes{0x00}));

    // Scalar/void TypeIds: header only. semantic flags exclude std_origin and
    // thread_local and map const/virtual/override/final/vtable/unsigned.
    {
        TypeTable table;
        TypeRecord void_record;
        void_record.type_id = 1;
        void_record.kind = TypeKind::Void;
        table.add(void_record);

        TypeRecord int_record;
        int_record.type_id = 2;
        int_record.kind = TypeKind::Int;
        int_record.flags = static_cast<std::uint16_t>(
            kTypeFlagStdOrigin | kTypeFlagConst | kTypeFlagVirtual |
            kTypeFlagOverride | kTypeFlagFinal | kTypeFlagThreadLocal |
            kTypeFlagVtable | kTypeFlagUnsigned);
        table.add(int_record);

        TypeRecord local_record;
        local_record.type_id = 3;
        local_record.kind = TypeKind::Int;
        local_record.flags = static_cast<std::uint16_t>(
            kTypeFlagStdOrigin | kTypeFlagThreadLocal);
        table.add(local_record);

        TypeRecord unsigned_long;
        unsigned_long.type_id = 4;
        unsigned_long.kind = TypeKind::Long;
        unsigned_long.flags = kTypeFlagUnsigned;
        table.add(unsigned_long);

        StringTable strings;
        CHECK_BYTES(encode_type_id(table, strings, 1),
                    (Bytes{'R', 'C', 'I', 'F', '-', 'T', 'Y', 'P', 'E', '-',
                           'v', '1', 0x00, 0x00, 0x00, 0x00}));
        CHECK_BYTES(encode_type_id(table, strings, 2),
                    (Bytes{'R', 'C', 'I', 'F', '-', 'T', 'Y', 'P', 'E', '-',
                           'v', '1', 0x00, 0x04, 0x3F, 0x00}));
        CHECK_BYTES(encode_type_id(table, strings, 3), type_id_header(4, 0));
        CHECK_BYTES(encode_type_id(table, strings, 4), type_id_header(5, 0x20));
    }

    // Pointer / Reference / RvalueReference carry one target TypeRef; Array
    // carries element TypeRef, rank and bounds outer-to-inner.
    {
        TypeTable table;
        TypeRecord int_record;
        int_record.type_id = 1;
        int_record.kind = TypeKind::Int;
        table.add(int_record);

        TypeRecord const_int;
        const_int.type_id = 2;
        const_int.kind = TypeKind::Int;
        const_int.flags = kTypeFlagConst;
        table.add(const_int);

        TypeRecord pointer;
        pointer.type_id = 3;
        pointer.kind = TypeKind::Pointer;
        pointer.base_type_id = 1;
        table.add(pointer);

        TypeRecord reference;
        reference.type_id = 4;
        reference.kind = TypeKind::Reference;
        reference.base_type_id = 1;
        table.add(reference);

        TypeRecord rvalue_reference;
        rvalue_reference.type_id = 5;
        rvalue_reference.kind = TypeKind::RvalueReference;
        rvalue_reference.base_type_id = 1;
        table.add(rvalue_reference);

        TypeRecord pointer_to_const;
        pointer_to_const.type_id = 6;
        pointer_to_const.kind = TypeKind::Pointer;
        pointer_to_const.base_type_id = 2;
        table.add(pointer_to_const);

        TypeRecord pointer_none;
        pointer_none.type_id = 7;
        pointer_none.kind = TypeKind::Pointer;
        pointer_none.base_type_id = 0;
        table.add(pointer_none);

        TypeRecord array;
        array.type_id = 8;
        array.kind = TypeKind::Array;
        array.base_type_id = 1;
        array.array_bounds = {3, 4};
        table.add(array);

        StringTable strings;
        const Bytes int_ref = structural_type_ref(type_id_header(4, 0));
        const Bytes const_int_ref = structural_type_ref(type_id_header(4, 0x01));

        Bytes expected = type_id_header(12, 0);
        append_bytes(expected, int_ref);
        CHECK_BYTES(encode_type_id(table, strings, 3), expected);

        expected = type_id_header(13, 0);
        append_bytes(expected, int_ref);
        CHECK_BYTES(encode_type_id(table, strings, 4), expected);

        expected = type_id_header(14, 0);
        append_bytes(expected, int_ref);
        CHECK_BYTES(encode_type_id(table, strings, 5), expected);

        expected = type_id_header(12, 0);
        append_bytes(expected, const_int_ref);
        CHECK_BYTES(encode_type_id(table, strings, 6), expected);

        expected = type_id_header(12, 0);
        expected.push_back(0x00);
        CHECK_BYTES(encode_type_id(table, strings, 7), expected);

        expected = type_id_header(15, 0);
        append_bytes(expected, int_ref);
        append_varuint(expected, 2); // rank
        append_varuint(expected, 3); // outer bound
        append_varuint(expected, 4); // inner bound
        CHECK_BYTES(encode_type_id(table, strings, 8), expected);
    }

    // TypeParam: index + name string.
    {
        StringTable strings;
        strings.add("T");
        TypeTable table;
        TypeRecord param;
        param.type_id = 1;
        param.kind = TypeKind::TypeParam;
        param.type_param_index = 2;
        param.name_ref = 0;
        table.add(param);

        Bytes expected = type_id_header(18, 0);
        append_varuint(expected, 2);
        append_string(expected, "T");
        CHECK_BYTES(encode_type_id(table, strings, 1), expected);
    }

    // TypeRef tag 0x01 for every named kind, splitting the last "::" that is
    // outside template angle brackets.
    {
        StringTable strings;
        strings.add("ns::Box<A::B>");
        TypeTable table;
        TypeRecord box;
        box.type_id = 1;
        box.kind = TypeKind::Struct;
        box.name_ref = 0;
        table.add(box);

        const Bytes nominal_ref{
            0x01, 0x02, 'n', 's',
            0x09, 'B', 'o', 'x', '<', 'A', ':', ':', 'B', '>'};
        for (unsigned kind = 8; kind <= 11; ++kind) {
            table.types[0].kind = static_cast<TypeKind>(kind);
            CHECK_BYTES(encode_type_ref(table, strings, 1), nominal_ref);
        }

        table.types[0].kind = TypeKind::Struct;
        Bytes expected = type_id_header(8, 0);
        append_string(expected, "ns");
        append_string(expected, "Box<A::B>");
        expected.push_back(0x00); // no base
        append_varuint(expected, 0);
        CHECK_BYTES(encode_type_id(table, strings, 1), expected);

        // Structural TypeRef: tag 0x02 + byte length + TypeId bytes.
        TypeTable int_table;
        TypeRecord int_record;
        int_record.type_id = 1;
        int_record.kind = TypeKind::Int;
        int_table.add(int_record);
        Bytes expected_ref{0x02};
        const Bytes int_type_id = type_id_header(4, 0);
        append_varuint(expected_ref,
                       static_cast<std::uint64_t>(int_type_id.size()));
        append_bytes(expected_ref, int_type_id);
        CHECK_BYTES(encode_type_ref(int_table, StringTable{}, 1), expected_ref);
    }

    // Owner/name splitting: no "::" means empty owner; multiple "::" split at
    // the last one; malformed names and out-of-range refs throw.
    {
        StringTable strings;
        const std::uint32_t plain_ref = strings.add("Plain");
        const std::uint32_t qualified_ref = strings.add("A::B::C");
        const std::uint32_t trailing_ref = strings.add("ns::");
        const std::uint32_t empty_ref = strings.add("");
        const std::uint32_t leading_ref = strings.add("::Name");

        TypeTable table;
        TypeRecord plain;
        plain.type_id = 1;
        plain.kind = TypeKind::Struct;
        plain.name_ref = plain_ref;
        table.add(plain);

        TypeRecord qualified;
        qualified.type_id = 2;
        qualified.kind = TypeKind::Struct;
        qualified.name_ref = qualified_ref;
        table.add(qualified);

        TypeRecord trailing;
        trailing.type_id = 3;
        trailing.kind = TypeKind::Struct;
        trailing.name_ref = trailing_ref;
        table.add(trailing);

        TypeRecord empty;
        empty.type_id = 4;
        empty.kind = TypeKind::Struct;
        empty.name_ref = empty_ref;
        table.add(empty);

        TypeRecord leading;
        leading.type_id = 5;
        leading.kind = TypeKind::Struct;
        leading.name_ref = leading_ref;
        table.add(leading);

        TypeRecord missing;
        missing.type_id = 6;
        missing.kind = TypeKind::Struct;
        missing.name_ref = 99;
        table.add(missing);

        Bytes expected = type_id_header(8, 0);
        append_string(expected, "");
        append_string(expected, "Plain");
        expected.push_back(0x00);
        append_varuint(expected, 0);
        CHECK_BYTES(encode_type_id(table, strings, 1), expected);

        expected = type_id_header(8, 0);
        append_string(expected, "A::B");
        append_string(expected, "C");
        expected.push_back(0x00);
        append_varuint(expected, 0);
        CHECK_BYTES(encode_type_id(table, strings, 2), expected);

        EXPECT_ERROR(encode_type_id(table, strings, 3),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_id(table, strings, 4),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_id(table, strings, 5),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_id(table, strings, 6),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_ref(table, strings, 3),
                     ErrorCode::InvalidTypeMetadata);

        // TypeItem names come from the same StringTable and must be valid.
        TypeTable bad_item;
        TypeRecord cls;
        cls.type_id = 1;
        cls.kind = TypeKind::Class;
        cls.name_ref = plain_ref;
        TypeItem field;
        field.role = TypeItemRole::Field;
        field.name_ref = 99;
        field.type_id = 2;
        cls.items.push_back(field);
        bad_item.add(cls);
        EXPECT_ERROR(encode_type_id(bad_item, strings, 1),
                     ErrorCode::InvalidTypeMetadata);
    }

    // A named aggregate base is a TypeRef and uses the nominal tag.
    {
        StringTable strings;
        strings.add("ns::Base");
        strings.add("ns::Derived");
        TypeTable table;
        TypeRecord base;
        base.type_id = 1;
        base.kind = TypeKind::Struct;
        base.name_ref = 0;
        table.add(base);
        TypeRecord derived;
        derived.type_id = 2;
        derived.kind = TypeKind::Class;
        derived.name_ref = 1;
        derived.base_type_id = 1;
        table.add(derived);

        Bytes expected = type_id_header(9, 0);
        append_string(expected, "ns");
        append_string(expected, "Derived");
        expected.push_back(0x01);
        append_string(expected, "ns");
        append_string(expected, "Base");
        append_varuint(expected, 0);
        CHECK_BYTES(encode_type_id(table, strings, 2), expected);
    }
}

void test_type_ids_structural() {
    // Function/Method: return + parameters only; defaults, parameter names and
    // symbol ids do not appear. Method const is semantic_flags.bit0 only.
    {
        TypeTable table;
        TypeRecord int_record;
        int_record.type_id = 1;
        int_record.kind = TypeKind::Int;
        table.add(int_record);
        TypeRecord long_record;
        long_record.type_id = 2;
        long_record.kind = TypeKind::Long;
        table.add(long_record);

        TypeRecord function;
        function.type_id = 3;
        function.kind = TypeKind::Function;
        TypeItem parameter_int;
        parameter_int.role = TypeItemRole::Parameter;
        parameter_int.name_ref = 0;
        parameter_int.type_id = 1;
        parameter_int.default_kind = 5;
        parameter_int.default_ref = 7;
        function.items.push_back(parameter_int);
        TypeItem ignored_field;
        ignored_field.role = TypeItemRole::Field;
        ignored_field.name_ref = 0;
        ignored_field.type_id = 2;
        function.items.push_back(ignored_field);
        TypeItem function_return;
        function_return.role = TypeItemRole::Return;
        function_return.type_id = 1;
        function.items.push_back(function_return);
        TypeItem parameter_long;
        parameter_long.role = TypeItemRole::Parameter;
        parameter_long.name_ref = 0;
        parameter_long.type_id = 2;
        function.items.push_back(parameter_long);
        table.add(function);

        TypeRecord method;
        method.type_id = 4;
        method.kind = TypeKind::Method;
        method.flags = kTypeFlagConst;
        TypeItem method_return;
        method_return.role = TypeItemRole::Return;
        method_return.type_id = 1;
        method.items.push_back(method_return);
        TypeItem method_parameter;
        method_parameter.role = TypeItemRole::Parameter;
        method_parameter.name_ref = 0;
        method_parameter.type_id = 2;
        method.items.push_back(method_parameter);
        table.add(method);

        TypeRecord missing_return;
        missing_return.type_id = 5;
        missing_return.kind = TypeKind::Function;
        TypeItem only_parameter;
        only_parameter.role = TypeItemRole::Parameter;
        only_parameter.type_id = 1;
        missing_return.items.push_back(only_parameter);
        table.add(missing_return);

        TypeRecord multiple_returns;
        multiple_returns.type_id = 6;
        multiple_returns.kind = TypeKind::Function;
        TypeItem return_one;
        return_one.role = TypeItemRole::Return;
        return_one.type_id = 1;
        multiple_returns.items.push_back(return_one);
        TypeItem return_two;
        return_two.role = TypeItemRole::Return;
        return_two.type_id = 2;
        multiple_returns.items.push_back(return_two);
        table.add(multiple_returns);

        TypeRecord method_missing_return;
        method_missing_return.type_id = 7;
        method_missing_return.kind = TypeKind::Method;
        method_missing_return.items.push_back(only_parameter);
        table.add(method_missing_return);

        StringTable strings;
        const Bytes int_ref = structural_type_ref(type_id_header(4, 0));
        const Bytes long_ref = structural_type_ref(type_id_header(5, 0));

        Bytes expected = type_id_header(16, 0);
        append_bytes(expected, int_ref);
        append_varuint(expected, 2);
        append_bytes(expected, int_ref);
        append_bytes(expected, long_ref);
        CHECK_BYTES(encode_type_id(table, strings, 3), expected);

        expected = type_id_header(17, kTypeSemanticFlagConst);
        append_bytes(expected, int_ref);
        append_varuint(expected, 1);
        append_bytes(expected, long_ref);
        CHECK_BYTES(encode_type_id(table, strings, 4), expected);

        EXPECT_ERROR(encode_type_id(table, strings, 5),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_id(table, strings, 6),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_id(table, strings, 7),
                     ErrorCode::InvalidTypeMetadata);
    }

    // Group/Pack: member TypeRefs in stored order; no item flags or names.
    {
        TypeTable table;
        TypeRecord int_record;
        int_record.type_id = 1;
        int_record.kind = TypeKind::Int;
        table.add(int_record);
        TypeRecord long_record;
        long_record.type_id = 2;
        long_record.kind = TypeKind::Long;
        table.add(long_record);

        TypeRecord group;
        group.type_id = 3;
        group.kind = TypeKind::Group;
        TypeItem group_int;
        group_int.role = TypeItemRole::GroupItem;
        group_int.type_id = 1;
        group.items.push_back(group_int);
        TypeItem group_long;
        group_long.role = TypeItemRole::GroupItem;
        group_long.type_id = 2;
        group.items.push_back(group_long);
        table.add(group);

        TypeRecord pack;
        pack.type_id = 4;
        pack.kind = TypeKind::Pack;
        TypeItem pack_long;
        pack_long.role = TypeItemRole::PackItem;
        pack_long.type_id = 2;
        pack.items.push_back(pack_long);
        TypeItem pack_int;
        pack_int.role = TypeItemRole::PackItem;
        pack_int.type_id = 1;
        pack.items.push_back(pack_int);
        table.add(pack);

        StringTable strings;
        const Bytes int_ref = structural_type_ref(type_id_header(4, 0));
        const Bytes long_ref = structural_type_ref(type_id_header(5, 0));

        Bytes expected = type_id_header(19, 0);
        append_varuint(expected, 2);
        append_bytes(expected, int_ref);
        append_bytes(expected, long_ref);
        CHECK_BYTES(encode_type_id(table, strings, 3), expected);

        expected = type_id_header(20, 0);
        append_varuint(expected, 2);
        append_bytes(expected, long_ref);
        append_bytes(expected, int_ref);
        CHECK_BYTES(encode_type_id(table, strings, 4), expected);
    }

    // On-disk GroupItem/PackItem carry only type_id: role u8, flags u16,
    // type_id. Flags must be zero and are validated.
    {
        TypeTable wire;
        TypeRecord group;
        group.type_id = 1;
        group.kind = TypeKind::Group;
        TypeItem group_one;
        group_one.role = TypeItemRole::GroupItem;
        group_one.type_id = 1;
        group.items.push_back(group_one);
        TypeItem group_two;
        group_two.role = TypeItemRole::GroupItem;
        group_two.type_id = 2;
        group.items.push_back(group_two);
        wire.add(group);

        const Bytes group_bytes{
            0x01, 0x00, 0x00, 0x00,             // type_count
            0x01, 0x13,                         // type_id, kind Group
            0x00, 0x00,                         // flags
            0x00, 0x00,                         // name_ref, base_type_id
            0x02,                               // item_count
            0x0B, 0x00, 0x00, 0x01,             // GroupItem type_id 1
            0x0B, 0x00, 0x00, 0x02              // GroupItem type_id 2
        };
        CHECK_BYTES(encode_types(wire), group_bytes);

        TypeTable back = decode_types(group_bytes);
        CHECK(back.size() == 1);
        if (back.size() == 1) {
            CHECK(back.types[0].kind == TypeKind::Group);
            CHECK(back.types[0].items.size() == 2);
            if (back.types[0].items.size() == 2) {
                CHECK(back.types[0].items[0].role == TypeItemRole::GroupItem);
                CHECK(back.types[0].items[0].type_id == 1);
                CHECK(back.types[0].items[0].flags == 0);
                CHECK(back.types[0].items[1].role == TypeItemRole::GroupItem);
                CHECK(back.types[0].items[1].type_id == 2);
            }
        }

        Bytes bad_flags = group_bytes;
        bad_flags[12] = 0x01; // first item flags low byte
        EXPECT_ERROR(decode_types(bad_flags.data(), bad_flags.size()),
                     ErrorCode::InvalidTypeMetadata);
    }

    // Group/Pack role and field validation.
    {
        const auto expect_types_error = [](const TypeRecord& record, ErrorCode code) {
            TypeTable table;
            table.add(record);
            EXPECT_ERROR(encode_types(table), code);
        };

        TypeItem field;
        field.role = TypeItemRole::Field;

        TypeItem group_item;
        group_item.role = TypeItemRole::GroupItem;
        group_item.type_id = 1;

        TypeItem pack_item;
        pack_item.role = TypeItemRole::PackItem;
        pack_item.type_id = 1;

        // A Group may not carry base_type_id, a mixed/other role, or PackItem.
        TypeRecord group_base;
        group_base.type_id = 1;
        group_base.kind = TypeKind::Group;
        group_base.base_type_id = 1;
        group_base.items.push_back(group_item);
        expect_types_error(group_base, ErrorCode::InvalidTypeMetadata);

        TypeRecord group_mixed;
        group_mixed.type_id = 1;
        group_mixed.kind = TypeKind::Group;
        group_mixed.items.push_back(group_item);
        group_mixed.items.push_back(field);
        expect_types_error(group_mixed, ErrorCode::InvalidTypeMetadata);

        TypeRecord group_pack_item;
        group_pack_item.type_id = 1;
        group_pack_item.kind = TypeKind::Group;
        group_pack_item.items.push_back(pack_item);
        expect_types_error(group_pack_item, ErrorCode::InvalidTypeMetadata);

        TypeRecord pack_group_item;
        pack_group_item.type_id = 1;
        pack_group_item.kind = TypeKind::Pack;
        pack_group_item.items.push_back(group_item);
        expect_types_error(pack_group_item, ErrorCode::InvalidTypeMetadata);

        // A group/pack item may carry nothing besides type_id.
        TypeRecord group_item_flags;
        group_item_flags.type_id = 1;
        group_item_flags.kind = TypeKind::Group;
        TypeItem flagged = group_item;
        flagged.flags = 1;
        group_item_flags.items.push_back(flagged);
        expect_types_error(group_item_flags, ErrorCode::InvalidTypeMetadata);

        TypeRecord group_item_name;
        group_item_name.type_id = 1;
        group_item_name.kind = TypeKind::Group;
        TypeItem named = group_item;
        named.name_ref = 1;
        group_item_name.items.push_back(named);
        expect_types_error(group_item_name, ErrorCode::InvalidTypeMetadata);

        TypeRecord group_item_visibility;
        group_item_visibility.type_id = 1;
        group_item_visibility.kind = TypeKind::Group;
        TypeItem visible = group_item;
        visible.visibility = 1;
        group_item_visibility.items.push_back(visible);
        expect_types_error(group_item_visibility, ErrorCode::InvalidTypeMetadata);

        TypeRecord group_item_slot;
        group_item_slot.type_id = 1;
        group_item_slot.kind = TypeKind::Group;
        TypeItem slotted = group_item;
        slotted.slot = kTypeItemNoSlot;
        group_item_slot.items.push_back(slotted);
        expect_types_error(group_item_slot, ErrorCode::InvalidTypeMetadata);

        // Group/pack items outside Group/Pack are invalid roles, not metadata.
        TypeRecord group_item_in_int;
        group_item_in_int.type_id = 1;
        group_item_in_int.kind = TypeKind::Int;
        group_item_in_int.items.push_back(group_item);
        expect_types_error(group_item_in_int, ErrorCode::InvalidTypeItemRole);

        TypeRecord pack_item_in_int;
        pack_item_in_int.type_id = 1;
        pack_item_in_int.kind = TypeKind::Int;
        pack_item_in_int.items.push_back(pack_item);
        expect_types_error(pack_item_in_int, ErrorCode::InvalidTypeItemRole);
    }

    // Structural recursion cycles are rejected; nominal references stop.
    {
        StringTable strings;

        TypeTable pointer_cycle;
        TypeRecord pointer;
        pointer.type_id = 1;
        pointer.kind = TypeKind::Pointer;
        pointer.base_type_id = 1;
        pointer_cycle.add(pointer);
        EXPECT_ERROR(encode_type_id(pointer_cycle, strings, 1),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_ref(pointer_cycle, strings, 1),
                     ErrorCode::InvalidTypeMetadata);

        TypeTable indirect_cycle;
        TypeRecord indirect_pointer;
        indirect_pointer.type_id = 1;
        indirect_pointer.kind = TypeKind::Pointer;
        indirect_pointer.base_type_id = 2;
        indirect_cycle.add(indirect_pointer);
        TypeRecord indirect_reference;
        indirect_reference.type_id = 2;
        indirect_reference.kind = TypeKind::Reference;
        indirect_reference.base_type_id = 1;
        indirect_cycle.add(indirect_reference);
        EXPECT_ERROR(encode_type_id(indirect_cycle, strings, 1),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_id(indirect_cycle, strings, 2),
                     ErrorCode::InvalidTypeMetadata);

        TypeTable array_cycle;
        TypeRecord array;
        array.type_id = 1;
        array.kind = TypeKind::Array;
        array.base_type_id = 1;
        array.array_bounds = {1};
        array_cycle.add(array);
        EXPECT_ERROR(encode_type_id(array_cycle, strings, 1),
                     ErrorCode::InvalidTypeMetadata);

        TypeTable dangling;
        TypeRecord dangling_pointer;
        dangling_pointer.type_id = 1;
        dangling_pointer.kind = TypeKind::Pointer;
        dangling_pointer.base_type_id = 9;
        dangling.add(dangling_pointer);
        EXPECT_ERROR(encode_type_id(dangling, strings, 1),
                     ErrorCode::InvalidTypeMetadata);
        EXPECT_ERROR(encode_type_ref(dangling, strings, 1),
                     ErrorCode::InvalidTypeMetadata);

        // Node -> Node* -> NominalRef(Node) terminates.
        StringTable node_strings;
        const std::uint32_t node_name = node_strings.add("Node");
        const std::uint32_t next_name = node_strings.add("next");
        TypeTable node_table;
        TypeRecord node;
        node.type_id = 1;
        node.kind = TypeKind::Struct;
        node.name_ref = node_name;
        TypeItem node_field;
        node_field.role = TypeItemRole::Field;
        node_field.name_ref = next_name;
        node_field.type_id = 2;
        node.items.push_back(node_field);
        node_table.add(node);
        TypeRecord node_pointer;
        node_pointer.type_id = 2;
        node_pointer.kind = TypeKind::Pointer;
        node_pointer.base_type_id = 1;
        node_table.add(node_pointer);

        const Bytes node_type_id = encode_type_id(node_table, node_strings, 1);
        CHECK(!node_type_id.empty());
        CHECK(node_type_id == encode_type_id(node_table, node_strings, 1));
        const Bytes nominal_node{0x01, 0x00, 0x04, 'N', 'o', 'd', 'e'};
        CHECK(std::search(node_type_id.begin(), node_type_id.end(),
                          nominal_node.begin(), nominal_node.end()) !=
              node_type_id.end());
    }
}

void test_type_ids_canonical_items() {
    // Golden named aggregate: owner/name, base TypeRef 0x00, item count and a
    // canonical Field item (role, flags, name, TypeRef, visibility).
    {
        StringTable strings;
        const std::uint32_t class_name = strings.add("ns::Point");
        const std::uint32_t field_name = strings.add("x");
        TypeTable table;
        TypeRecord int_record;
        int_record.type_id = 1;
        int_record.kind = TypeKind::Int;
        table.add(int_record);
        TypeRecord point;
        point.type_id = 2;
        point.kind = TypeKind::Class;
        point.name_ref = class_name;
        TypeItem field;
        field.role = TypeItemRole::Field;
        field.name_ref = field_name;
        field.type_id = 1;
        field.visibility = 0;
        point.items.push_back(field);
        table.add(point);

        Bytes expected = type_id_header(9, 0);
        append_string(expected, "ns");
        append_string(expected, "Point");
        expected.push_back(0x00); // no base
        append_varuint(expected, 1);
        expected.push_back(0x00); // role field
        append_u16(expected, 0);  // item flags
        append_string(expected, "x");
        append_bytes(expected, structural_type_ref(type_id_header(4, 0)));
        expected.push_back(0x00); // visibility
        CHECK_BYTES(encode_type_id(table, strings, 2), expected);

        // The TypeTable is not mutated by canonicalization.
        CHECK(table.types[1].items.size() == 1);
        CHECK(table.types[1].items[0].role == TypeItemRole::Field);
        CHECK(table.types[1].items[0].name_ref == field_name);
        CHECK(encode_type_id(table, strings, 2) ==
              encode_type_id(table, strings, 2));
    }

    // Methods are sorted by slot ascending (0xFFFF last), then name; the
    // stored order does not affect the TypeId.
    {
        StringTable strings;
        const std::uint32_t class_name = strings.add("ns::T");
        const std::uint32_t m0 = strings.add("m0");
        const std::uint32_t m1 = strings.add("m1");
        const std::uint32_t m2 = strings.add("m2");
        const std::uint32_t m3 = strings.add("m3");

        const auto make_method = [](std::uint32_t name, std::uint16_t slot,
                                    std::uint64_t signature) {
            TypeItem item;
            item.role = TypeItemRole::Method;
            item.name_ref = name;
            item.signature_ref = signature;
            item.slot = slot;
            return item;
        };

        TypeTable shuffled;
        TypeRecord int_record;
        int_record.type_id = 1;
        int_record.kind = TypeKind::Int;
        shuffled.add(int_record);
        TypeRecord long_record;
        long_record.type_id = 2;
        long_record.kind = TypeKind::Long;
        shuffled.add(long_record);
        TypeRecord cls;
        cls.type_id = 3;
        cls.kind = TypeKind::Class;
        cls.name_ref = class_name;
        cls.items.push_back(make_method(m2, kTypeItemNoSlot, 1));
        cls.items.push_back(make_method(m1, 0, 1));
        cls.items.push_back(make_method(m3, 2, 1));
        cls.items.push_back(make_method(m0, 2, 1));
        shuffled.add(cls);

        TypeTable canonical = shuffled;
        canonical.types[2].items.clear();
        canonical.types[2].items.push_back(make_method(m1, 0, 1));
        canonical.types[2].items.push_back(make_method(m0, 2, 1));
        canonical.types[2].items.push_back(make_method(m3, 2, 1));
        canonical.types[2].items.push_back(make_method(m2, kTypeItemNoSlot, 1));

        CHECK(encode_type_id(shuffled, strings, 3) ==
              encode_type_id(canonical, strings, 3));
        CHECK(encode_type_id(shuffled, strings, 3) ==
              encode_type_id(shuffled, strings, 3));
    }

    // Fields keep their stored order (they are not sorted by name).
    {
        StringTable strings;
        const std::uint32_t class_name = strings.add("ns::T");
        const std::uint32_t a = strings.add("a");
        const std::uint32_t b = strings.add("b");
        const auto make = [&](std::uint32_t first, std::uint32_t second) {
            TypeTable table;
            TypeRecord int_record;
            int_record.type_id = 1;
            int_record.kind = TypeKind::Int;
            table.add(int_record);
            TypeRecord cls;
            cls.type_id = 2;
            cls.kind = TypeKind::Class;
            cls.name_ref = class_name;
            TypeItem field_a;
            field_a.role = TypeItemRole::Field;
            field_a.name_ref = first;
            field_a.type_id = 1;
            TypeItem field_b;
            field_b.role = TypeItemRole::Field;
            field_b.name_ref = second;
            field_b.type_id = 1;
            cls.items.push_back(field_a);
            cls.items.push_back(field_b);
            table.add(cls);
            return table;
        };
        const TypeTable ab = make(a, b);
        const TypeTable ba = make(b, a);
        CHECK(encode_type_id(ab, strings, 2) != encode_type_id(ba, strings, 2));
        CHECK(encode_type_id(ab, strings, 2) == encode_type_id(ab, strings, 2));
    }

    // Parameters keep stored order, ignore default values, and are not sorted.
    {
        StringTable strings;
        const std::uint32_t class_name = strings.add("ns::T");
        const std::uint32_t p = strings.add("p");
        const std::uint32_t q = strings.add("q");
        const auto make = [&](bool defaults, bool swapped) {
            TypeTable table;
            TypeRecord int_record;
            int_record.type_id = 1;
            int_record.kind = TypeKind::Int;
            table.add(int_record);
            TypeRecord cls;
            cls.type_id = 2;
            cls.kind = TypeKind::Class;
            cls.name_ref = class_name;
            TypeItem parameter_p;
            parameter_p.role = TypeItemRole::Parameter;
            parameter_p.name_ref = p;
            parameter_p.type_id = 1;
            TypeItem parameter_q;
            parameter_q.role = TypeItemRole::Parameter;
            parameter_q.name_ref = q;
            parameter_q.type_id = 1;
            if (defaults) {
                parameter_p.default_kind = 1;
                parameter_p.default_ref = 7;
            }
            if (swapped) {
                cls.items.push_back(parameter_q);
                cls.items.push_back(parameter_p);
            } else {
                cls.items.push_back(parameter_p);
                cls.items.push_back(parameter_q);
            }
            table.add(cls);
            return table;
        };
        const TypeTable plain = make(false, false);
        const TypeTable with_default = make(true, false);
        const TypeTable swapped = make(false, true);
        CHECK(encode_type_id(plain, strings, 2) ==
              encode_type_id(with_default, strings, 2));
        CHECK(encode_type_id(plain, strings, 2) !=
              encode_type_id(swapped, strings, 2));
    }

    // Symbol ids are excluded; item flags are part of the canonical bytes.
    {
        StringTable strings;
        const std::uint32_t class_name = strings.add("ns::T");
        const std::uint32_t method_name = strings.add("m");
        const auto make = [&](std::uint64_t symbol, std::uint16_t flags) {
            TypeTable table;
            TypeRecord int_record;
            int_record.type_id = 1;
            int_record.kind = TypeKind::Int;
            table.add(int_record);
            TypeRecord cls;
            cls.type_id = 2;
            cls.kind = TypeKind::Class;
            cls.name_ref = class_name;
            TypeItem method;
            method.role = TypeItemRole::Method;
            method.name_ref = method_name;
            method.signature_ref = 1;
            method.symbol_id = symbol;
            method.flags = flags;
            method.slot = 0;
            cls.items.push_back(method);
            table.add(cls);
            return table;
        };
        CHECK(encode_type_id(make(1, 0), strings, 2) ==
              encode_type_id(make(999, 0), strings, 2));
        CHECK(encode_type_id(make(1, 0), strings, 2) !=
              encode_type_id(make(1, 1), strings, 2));
    }

    // Constructors/operators sort by canonical signature TypeRef bytes and by
    // role value first; nested types sort by name.
    {
        StringTable strings;
        const std::uint32_t class_name = strings.add("ns::T");
        const std::uint32_t nested_a = strings.add("a");
        const std::uint32_t nested_z = strings.add("z");

        const auto make = [&](bool reversed) {
            TypeTable table;
            TypeRecord int_record;
            int_record.type_id = 1;
            int_record.kind = TypeKind::Int;
            table.add(int_record);
            TypeRecord long_record;
            long_record.type_id = 2;
            long_record.kind = TypeKind::Long;
            table.add(long_record);
            TypeRecord cls;
            cls.type_id = 3;
            cls.kind = TypeKind::Class;
            cls.name_ref = class_name;

            TypeItem constructor_int;
            constructor_int.role = TypeItemRole::Constructor;
            constructor_int.signature_ref = 1;
            TypeItem constructor_long;
            constructor_long.role = TypeItemRole::Constructor;
            constructor_long.signature_ref = 2;
            TypeItem operator_int;
            operator_int.role = TypeItemRole::Operator;
            operator_int.signature_ref = 1;
            TypeItem operator_long;
            operator_long.role = TypeItemRole::Operator;
            operator_long.signature_ref = 2;
            TypeItem nested_z_item;
            nested_z_item.role = TypeItemRole::NestedType;
            nested_z_item.name_ref = nested_z;
            nested_z_item.type_id = 1;
            TypeItem nested_a_item;
            nested_a_item.role = TypeItemRole::NestedType;
            nested_a_item.name_ref = nested_a;
            nested_a_item.type_id = 1;

            if (reversed) {
                cls.items.push_back(nested_z_item);
                cls.items.push_back(nested_a_item);
                cls.items.push_back(operator_long);
                cls.items.push_back(constructor_long);
                cls.items.push_back(operator_int);
                cls.items.push_back(constructor_int);
            } else {
                cls.items.push_back(constructor_int);
                cls.items.push_back(constructor_long);
                cls.items.push_back(operator_int);
                cls.items.push_back(operator_long);
                cls.items.push_back(nested_a_item);
                cls.items.push_back(nested_z_item);
            }
            table.add(cls);
            return table;
        };
        const TypeTable canonical = make(false);
        const TypeTable reversed = make(true);
        CHECK(encode_type_id(canonical, strings, 3) ==
              encode_type_id(reversed, strings, 3));
    }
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
    // Empty IR/STRINGS/CONST/TYPES payloads at their offsets, padding at 284.
    CHECK(image[256] == 0 && image[257] == 0 && image[258] == 0 &&
          image[259] == 0);
    CHECK(image[280] == 0 && image[281] == 0 && image[282] == 0 &&
          image[283] == 0);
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
    CHECK(parsed.types().empty());
    CHECK(parsed.symbols().empty());
    CHECK(parsed.imports().empty());
    CHECK(parsed.depends().empty());
    CHECK(parsed.globals().empty());
    const Segment* types = parsed.find(SegmentId::Types);
    CHECK(types != nullptr);
    if (types != nullptr) {
        CHECK(types->payload == Bytes({0x00, 0x00, 0x00, 0x00}));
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
    all.set_types(make_all_roles_types());

    SymbolTable symbols;
    Symbol symbol;
    symbol.symbol_id = 11;
    symbol.name_ref = 1;
    symbol.kind = SymbolKind::Function;
    symbol.flags = kSymbolFlagExported;
    symbol.signature_ref = 2;
    symbol.definition_ref = 3;
    symbols.add(symbol);
    ImportTable imports;
    Import import;
    import.import_id = 21;
    import.name_ref = 1;
    import.provider_ref = 2;
    import.kind = 0x7F; // D17 gives kind no semantics; any u8 roundtrips
    import.signature_ref = 3;
    import.flags = 0xFFFF; // likewise for flags
    imports.add(import);
    DependTable depends;
    depends.add(Depend{1, 0xFFFF}); // D17 gives Depend.flags no semantics
    GlobalTable globals;
    Global global;
    global.global_id = 31;
    global.symbol_id = 11;
    global.type_id = 4;
    global.init_kind = GlobalInitKind::Function;
    global.init_ref = 5;
    global.flags = kGlobalFlagInitGuard | kGlobalFlagThreadLocal;
    globals.add(global);
    all.set_symbols(symbols);
    all.set_imports(imports);
    all.set_depends(depends);
    all.set_globals(globals);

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
    {
        TypeTable all_types = all_back.types();
        CHECK(all_types.size() == 1);
        const TypeRecord* record = all_types.find(40);
        CHECK(record != nullptr);
        if (record != nullptr) {
            CHECK(record->kind == TypeKind::Class);
            CHECK(record->items.size() == 11);
            CHECK(record->items.size() == 11 &&
                  record->items[6].role == TypeItemRole::Method &&
                  record->items[6].slot == 0xFFFF);
            CHECK(record->items.size() == 11 &&
                  record->items[3].value_bits == 0xFEDCBA9876543210ull);
        }
    }
    {
        SymbolTable parsed_symbols = all_back.symbols();
        CHECK(parsed_symbols.size() == 1);
        CHECK(parsed_symbols.find(11) != nullptr);
        if (parsed_symbols.find(11) != nullptr) {
            CHECK(parsed_symbols.find(11)->kind == SymbolKind::Function);
            CHECK(parsed_symbols.find(11)->flags == kSymbolFlagExported);
            CHECK(parsed_symbols.find(11)->definition_ref == 3);
        }
        ImportTable parsed_imports = all_back.imports();
        CHECK(parsed_imports.size() == 1);
        CHECK(parsed_imports.find(21) != nullptr);
        if (parsed_imports.find(21) != nullptr) {
            CHECK(parsed_imports.find(21)->kind == 0x7F);
            CHECK(parsed_imports.find(21)->flags == 0xFFFF);
        }
        DependTable parsed_depends = all_back.depends();
        CHECK(parsed_depends.size() == 1);
        CHECK(parsed_depends.find(1) != nullptr);
        if (parsed_depends.find(1) != nullptr) {
            CHECK(parsed_depends.find(1)->flags == 0xFFFF);
        }
        GlobalTable parsed_globals = all_back.globals();
        CHECK(parsed_globals.size() == 1);
        CHECK(parsed_globals.find(31) != nullptr);
        if (parsed_globals.find(31) != nullptr) {
            CHECK(parsed_globals.find(31)->init_kind ==
                  GlobalInitKind::Function);
            CHECK(parsed_globals.find(31)->flags ==
                  (kGlobalFlagInitGuard | kGlobalFlagThreadLocal));
        }
    }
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

    // TYPES is structured now: arbitrary bytes are rejected, and a malformed
    // kind / flag in an otherwise valid table fails the parse.
    {
        Bytes mutated = image;
        mutated[280] = 0xFF;
        mutated[281] = 0xFF;
        mutated[282] = 0xFF;
        mutated[283] = 0xFF;
        EXPECT_ERROR(RcifFile::parse(mutated), ErrorCode::Truncated);

        RcifFile typed = make_base_file();
        typed.set_types(make_all_roles_types());
        Bytes typed_image = typed.serialize();
        SegmentEntry types_entry =
            decode_segment_entry(typed_image.data() + 64 + 3 * 24, 24);
        CHECK(types_entry.id == SegmentId::Types);
        Bytes bad = typed_image;
        bad[types_entry.offset + 5] = 21; // type record kind
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::InvalidTypeKind);
        bad = typed_image;
        bad[types_entry.offset + 7] = 0x01; // reserved flag bit 8
        EXPECT_ERROR(RcifFile::parse(bad), ErrorCode::InvalidTypeFlags);
    }
    // SYMBOLS/IMPORTS/DEPENDS/GLOBALS are structured tables now: the writer
    // validates their payloads and the reader rejects malformed ones.
    {
        RcifFile bad_symbols = make_base_file();
        bad_symbols.set_segment(
            SegmentId::Symbols,
            Bytes{0x01, 0x00, 0x00, 0x00, 0x01, 0x02, 0x06,
                  0x00, 0x00, 0x03, 0x04},
            kSegmentFlagRequired);
        EXPECT_ERROR(bad_symbols.serialize(), ErrorCode::InvalidSymbolKind);

        RcifFile bad_imports = make_base_file();
        bad_imports.set_segment(
            SegmentId::Imports,
            Bytes{0x02, 0x00, 0x00, 0x00, 0x05, 0x06, 0x07, 0x09, 0x08,
                  0x34, 0x12, 0x05, 0x06, 0x07, 0x09, 0x08, 0x34, 0x12},
            kSegmentFlagRequired);
        EXPECT_ERROR(bad_imports.serialize(), ErrorCode::DuplicateImportId);

        RcifFile short_depends = make_base_file();
        short_depends.set_segment(SegmentId::Depends,
                                  Bytes{0x01, 0x00, 0x00, 0x00, 0x01},
                                  kSegmentFlagRequired);
        EXPECT_ERROR(short_depends.serialize(), ErrorCode::Truncated);

        RcifFile bad_globals = make_base_file();
        bad_globals.set_segment(
            SegmentId::Globals,
            Bytes{0x01, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x03, 0x04,
                  0x00, 0x00},
            kSegmentFlagRequired);
        EXPECT_ERROR(bad_globals.serialize(),
                     ErrorCode::InvalidGlobalInitKind);

        // Reader: invalid symbol kind.
        SymbolTable good_symbols;
        Symbol good_symbol;
        good_symbol.symbol_id = 1;
        good_symbol.name_ref = 2;
        good_symbol.kind = SymbolKind::Function;
        good_symbol.signature_ref = 3;
        good_symbol.definition_ref = 4;
        good_symbols.add(good_symbol);
        RcifFile symbol_file = make_base_file();
        symbol_file.set_symbols(good_symbols);
        Bytes symbol_image = symbol_file.serialize();
        const std::size_t symbol_off =
            segment_payload_offset(symbol_image, SegmentId::Symbols);
        CHECK(symbol_off < symbol_image.size());
        if (symbol_off + 4 + 2 < symbol_image.size()) {
            Bytes bad_symbol_image = symbol_image;
            bad_symbol_image[symbol_off + 4 + 2] = 6; // kind
            EXPECT_ERROR(RcifFile::parse(bad_symbol_image),
                         ErrorCode::InvalidSymbolKind);
        }

        // Reader: duplicate import_id in the second import.
        ImportTable good_imports;
        Import import_a;
        import_a.import_id = 1;
        import_a.name_ref = 1;
        import_a.provider_ref = 2;
        import_a.kind = 3;
        import_a.signature_ref = 4;
        import_a.flags = 5;
        Import import_b = import_a;
        import_b.import_id = 2;
        good_imports.add(import_a);
        good_imports.add(import_b);
        RcifFile import_file = make_base_file();
        import_file.set_imports(good_imports);
        Bytes import_image = import_file.serialize();
        const std::size_t import_off =
            segment_payload_offset(import_image, SegmentId::Imports);
        CHECK(import_off < import_image.size());
        if (import_off + 4 + 7 < import_image.size()) {
            Bytes bad_import_image = import_image;
            // count(4) + first import(7) = start of the second import_id.
            bad_import_image[import_off + 4 + 7] = 1;
            EXPECT_ERROR(RcifFile::parse(bad_import_image),
                         ErrorCode::DuplicateImportId);
        }

        // Reader: DEPENDS count claims one entry but the payload is empty.
        Bytes bad_depends_image = image;
        const std::size_t depends_off =
            segment_payload_offset(bad_depends_image, SegmentId::Depends);
        CHECK(depends_off < bad_depends_image.size());
        if (depends_off < bad_depends_image.size()) {
            bad_depends_image[depends_off] = 1;
            EXPECT_ERROR(RcifFile::parse(bad_depends_image),
                         ErrorCode::Truncated);
        }

        // Reader: invalid global init_kind.
        GlobalTable good_globals;
        Global good_global;
        good_global.global_id = 1;
        good_global.symbol_id = 2;
        good_global.type_id = 3;
        good_global.init_kind = GlobalInitKind::Const;
        good_global.init_ref = 4;
        good_global.flags = kGlobalFlagInitGuard;
        good_globals.add(good_global);
        RcifFile global_file = make_base_file();
        global_file.set_globals(good_globals);
        Bytes global_image = global_file.serialize();
        const std::size_t global_off =
            segment_payload_offset(global_image, SegmentId::Globals);
        CHECK(global_off < global_image.size());
        if (global_off + 4 + 3 < global_image.size()) {
            Bytes bad_global_image = global_image;
            bad_global_image[global_off + 4 + 3] = 3; // init_kind
            EXPECT_ERROR(RcifFile::parse(bad_global_image),
                         ErrorCode::InvalidGlobalInitKind);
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

        RcifFile bad_types = make_base_file();
        bad_types.set_segment(
            SegmentId::Types,
            Bytes{0x01, 0x00, 0x00, 0x00,
                  0x01, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00},
            kSegmentFlagRequired);
        EXPECT_ERROR(bad_types.serialize(), ErrorCode::InvalidTypeKind);

        RcifFile duplicate_types = make_base_file();
        duplicate_types.set_segment(
            SegmentId::Types,
            Bytes{0x02, 0x00, 0x00, 0x00,
                  0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00},
            kSegmentFlagRequired);
        EXPECT_ERROR(duplicate_types.serialize(), ErrorCode::DuplicateTypeId);
    }
}

} // namespace

int main() {
    test_header();
    test_segment_entries();
    test_strings();
    test_ir();
    test_symbols();
    test_imports();
    test_depends();
    test_globals();
    test_consts();
    test_types();
    test_type_ids_basic();
    test_type_ids_structural();
    test_type_ids_canonical_items();
    test_container();
    test_container_errors();

    std::printf("rcif tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
