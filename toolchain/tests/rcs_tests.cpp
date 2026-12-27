// Self-contained RCS1 / RCSM1 format tests.  Build without CMake:
//
//   g++ -std=c++17 -Itoolchain/format/include toolchain/format/src/rcs.cpp
//       toolchain/tests/rcs_tests.cpp -o toolchain/build/rcs_format_tests.exe
//   ./toolchain/build/rcs_format_tests.exe

#include "rc/format/rcs.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace rc::format;

int g_passed = 0;
int g_failed = 0;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void require_range(const Bytes& data, std::size_t offset, std::size_t count) {
    if (offset > data.size() || count > data.size() - offset) {
        throw std::runtime_error("test helper: access past the end of the buffer");
    }
}

std::uint16_t get_u16(const Bytes& data, std::size_t offset) {
    require_range(data, offset, 2);
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(data[offset]) |
        (static_cast<std::uint16_t>(data[offset + 1]) << 8));
}

std::uint32_t get_u32(const Bytes& data, std::size_t offset) {
    require_range(data, offset, 4);
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(data[offset + static_cast<std::size_t>(index)])
                 << (index * 8);
    }
    return value;
}

std::uint64_t get_u64(const Bytes& data, std::size_t offset) {
    require_range(data, offset, 8);
    std::uint64_t value = 0;
    for (int index = 0; index < 8; ++index) {
        value |= static_cast<std::uint64_t>(data[offset + static_cast<std::size_t>(index)])
                 << (index * 8);
    }
    return value;
}

void set_u16(Bytes& data, std::size_t offset, std::uint16_t value) {
    require_range(data, offset, 2);
    data[offset] = static_cast<std::uint8_t>(value & 0xFFu);
    data[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
}

void set_u32(Bytes& data, std::size_t offset, std::uint32_t value) {
    require_range(data, offset, 4);
    for (int index = 0; index < 4; ++index) {
        data[offset + static_cast<std::size_t>(index)] =
            static_cast<std::uint8_t>((value >> (index * 8)) & 0xFFu);
    }
}

void set_u64(Bytes& data, std::size_t offset, std::uint64_t value) {
    require_range(data, offset, 8);
    for (int index = 0; index < 8; ++index) {
        data[offset + static_cast<std::size_t>(index)] =
            static_cast<std::uint8_t>((value >> (index * 8)) & 0xFFu);
    }
}

void expect_value(std::uint64_t actual, std::uint64_t expected,
                  const std::string& what) {
    if (actual != expected) {
        std::ostringstream out;
        out << what << ": expected " << expected << " (0x" << std::hex << expected
            << "), got " << std::dec << actual << " (0x" << std::hex << actual << ")";
        throw std::runtime_error(out.str());
    }
}

void expect_u16(const Bytes& data, std::size_t offset, std::uint16_t expected,
                const std::string& what) {
    expect_value(get_u16(data, offset), expected, what);
}

void expect_u32(const Bytes& data, std::size_t offset, std::uint32_t expected,
                const std::string& what) {
    expect_value(get_u32(data, offset), expected, what);
}

void expect_u64(const Bytes& data, std::size_t offset, std::uint64_t expected,
                const std::string& what) {
    expect_value(get_u64(data, offset), expected, what);
}

void expect_bytes_at(const Bytes& data, std::size_t offset, const std::uint8_t* expected,
                     std::size_t count, const std::string& what) {
    require_range(data, offset, count);
    for (std::size_t index = 0; index < count; ++index) {
        if (data[offset + index] != expected[index]) {
            std::ostringstream out;
            out << what << ": byte at offset " << (offset + index) << " expected "
                << static_cast<unsigned>(expected[index]) << ", got "
                << static_cast<unsigned>(data[offset + index]);
            throw std::runtime_error(out.str());
        }
    }
}

template <std::size_t N>
void expect_bytes_at(const Bytes& data, std::size_t offset,
                     const std::array<std::uint8_t, N>& expected,
                     const std::string& what) {
    expect_bytes_at(data, offset, expected.data(), expected.size(), what);
}

void expect_bytes_at(const Bytes& data, std::size_t offset,
                     std::initializer_list<std::uint8_t> expected,
                     const std::string& what) {
    const std::vector<std::uint8_t> copy(expected);
    expect_bytes_at(data, offset, copy.data(), copy.size(), what);
}

void expect_rcs_error(RcsErrorCode expected, const std::function<void()>& action,
                      const std::string& what) {
    try {
        action();
    } catch (const RcsError& error) {
        if (error.code() != expected) {
            throw std::runtime_error(what + ": expected " + rcsErrorCodeName(expected) +
                                     " but got " + rcsErrorCodeName(error.code()) + " (" +
                                     error.what() + ")");
        }
        return;
    } catch (const std::exception& error) {
        throw std::runtime_error(what + ": unexpected exception: " + error.what());
    }
    throw std::runtime_error(what + ": expected " + rcsErrorCodeName(expected) +
                             " but nothing was thrown");
}

// ---------------------------------------------------------------------------
// Sample data
// ---------------------------------------------------------------------------

Bytes text_bytes(const char* text) {
    return Bytes(text, text + std::char_traits<char>::length(text));
}

// "main\0helper\0ext\0": main at 0 (4), helper at 5 (6), ext at 12 (3).
Bytes sample_names() {
    static const char text[] = "main\0helper\0ext\0";
    return Bytes(text, text + sizeof(text) - 1);
}

std::vector<RcsSymbolEntry> sample_symbols() {
    RcsSymbolEntry main_symbol;
    main_symbol.name_off = 0;
    main_symbol.name_len = 4;
    main_symbol.kind = RcsSymbolKind::Func;
    main_symbol.binding = RcsSymbolBinding::Global;
    main_symbol.type_id = 0x01020304u;
    main_symbol.def_section = 1;
    main_symbol.def_offset = 12;
    main_symbol.flags = 0x00000011u;

    RcsSymbolEntry helper_symbol;
    helper_symbol.name_off = 5;
    helper_symbol.name_len = 6;
    helper_symbol.kind = RcsSymbolKind::Type;
    helper_symbol.binding = RcsSymbolBinding::Local;
    helper_symbol.type_id = 0x05060708u;
    helper_symbol.def_section = 3;
    helper_symbol.def_offset = 0x00112233u;
    helper_symbol.flags = 0x00000022u;

    return {main_symbol, helper_symbol};
}

std::vector<RcsImportEntry> sample_imports() {
    RcsImportEntry import;
    import.name_off = 12;
    import.name_len = 3;
    import.kind = RcsImportKind::Func;
    import.flags = 0xABCDu;
    import.expected_type = 0x01000002u;
    return {import};
}

std::vector<RcsRelocEntry> sample_relocs() {
    RcsRelocEntry symbol_reloc;
    symbol_reloc.site_func = 0;
    symbol_reloc.site_pc = 8;
    symbol_reloc.site_field = RcsRelocSiteField::A;
    symbol_reloc.kind = RcsRelocKind::Func;
    symbol_reloc.target_kind = RcsRelocTargetKind::Symbol;
    symbol_reloc.target_index = 1;
    symbol_reloc.addend = 0;

    RcsRelocEntry import_reloc;
    import_reloc.site_func = 0;
    import_reloc.site_pc = 16;
    import_reloc.site_field = RcsRelocSiteField::B;
    import_reloc.kind = RcsRelocKind::Import;
    import_reloc.target_kind = RcsRelocTargetKind::Import;
    import_reloc.target_index = 0;
    import_reloc.addend = 7;

    RcsRelocEntry absolute_reloc;
    absolute_reloc.site_func = 1;
    absolute_reloc.site_pc = 24;
    absolute_reloc.site_field = RcsRelocSiteField::Aux;
    absolute_reloc.kind = RcsRelocKind::Global;
    absolute_reloc.target_kind = RcsRelocTargetKind::Absolute;
    absolute_reloc.target_index = 0x88776655u;
    absolute_reloc.addend = 0x11223344u;

    return {symbol_reloc, import_reloc, absolute_reloc};
}

RcsModule sample_module(std::uint32_t module_id, std::uint16_t target_id,
                        std::uint32_t init_rank) {
    RcsModule module;
    module.module_id = module_id;
    module.target_id = target_id;
    module.init_rank = init_rank;
    module.flags = 0x1000u + module_id;
    module.isa_version = kRcsIsaVersion;
    module.section_flags = {0x0011, 0x0022, 0x0033, 0x0044, 0x0055,
                            0x0066, 0x0077, 0x0088, 0x0099};
    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Code)] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Const)] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Types)] = {0x10, 0x20, 0x30};
    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Globals)] = {0x55};
    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Names)] = sample_names();
    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Symbols)] =
        encodeRcsSymbolTable(sample_symbols());
    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Imports)] =
        encodeRcsImportTable(sample_imports());
    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Relocs)] =
        encodeRcsRelocTable(sample_relocs());
    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Debug)] = {0xDE, 0xAD, 0xBE, 0xEF};
    return module;
}

RcsDependency dependency(std::uint32_t from, std::uint32_t to) {
    RcsDependency result;
    result.from_module = from;
    result.to_module = to;
    return result;
}

RcsTargetEntry target_entry(std::uint16_t target_id, std::uint16_t pointer_size,
                            std::uint32_t os, std::uint32_t arch, std::uint32_t abi,
                            std::uint32_t feature_bits, std::uint32_t reserved) {
    RcsTargetEntry result;
    result.target_id = target_id;
    result.pointer_size = pointer_size;
    result.os = os;
    result.arch = arch;
    result.abi = abi;
    result.feature_bits = feature_bits;
    result.reserved = reserved;
    return result;
}

RcsContainerSpec minimal_spec() {
    RcsContainerSpec spec;
    spec.abi_major = 1;
    spec.abi_minor = 0;
    spec.flags = 0;
    for (std::size_t index = 0; index < spec.fingerprint.size(); ++index) {
        spec.fingerprint[index] = static_cast<std::uint8_t>(index);
    }
    spec.compiler_version = 0x01020304u;
    spec.isa_version = kRcsIsaVersion;
    spec.manifest.manifest_version = 1;
    spec.manifest.link_flags = 0;

    RcsModule module;
    module.module_id = 1;
    module.target_id = 0;
    module.isa_version = kRcsIsaVersion;
    spec.modules.push_back(module);
    return spec;
}

RcsContainerSpec rich_spec() {
    RcsContainerSpec spec;
    spec.abi_major = 1;
    spec.abi_minor = 7;
    spec.flags = 0xA5A5A5A5u;
    for (std::size_t index = 0; index < spec.fingerprint.size(); ++index) {
        spec.fingerprint[index] = static_cast<std::uint8_t>(0xF0u - index);
    }
    spec.compiler_version = 0x11223344u;
    spec.isa_version = kRcsIsaVersion;
    spec.manifest.manifest_version = 1;
    spec.manifest.link_flags = 3;
    spec.manifest.dependencies.push_back(dependency(1, 2));
    spec.manifest.dependencies.push_back(dependency(2, 1));
    spec.targets.push_back(target_entry(0, 8, 0, 0, 0, 0x00000001u, 0));
    spec.targets.push_back(target_entry(2, 8, 1, 2, 3, 0x5A5A5A5Au, 0));
    spec.modules.push_back(sample_module(1, 0, 10));
    spec.modules.push_back(sample_module(2, 2, 20));
    spec.extinfo = text_bytes("{\"project\":{\"name\":\"demo\"}}");
    spec.embed = {0x00, 0x01, 0xFE, 0xFF, 0x7F};
    spec.debug = text_bytes("line table");
    spec.section_flags = {0x0101, 0x0202, 0x0303, 0x0404, 0x0505, 0x0606};
    return spec;
}

// ---------------------------------------------------------------------------
// Mutation helpers
// ---------------------------------------------------------------------------

std::size_t section_entry_offset(std::size_t index) {
    return kRcsHeaderSize + index * kRcsSectionEntrySize;
}

void refresh_section_hash(Bytes& file, std::size_t section_index) {
    const std::size_t entry = section_entry_offset(section_index);
    const std::uint64_t offset = get_u64(file, entry + 4);
    const std::uint64_t size = get_u64(file, entry + 12);
    require(offset <= file.size() && size <= file.size() - offset,
            "test helper: section outside the file");
    const std::uint64_t hash =
        fnv1a64(file.data() + static_cast<std::size_t>(offset),
                static_cast<std::size_t>(size));
    set_u64(file, entry + 20, hash);
}

void finalize_module_checksum(Bytes& module) {
    require(module.size() >= kRcsModuleChecksumOffset + 8,
            "test helper: module too small for a checksum");
    std::fill(module.begin() + kRcsModuleChecksumOffset,
              module.begin() + kRcsModuleChecksumOffset + 8, 0);
    const std::uint64_t checksum = fnv1a64(module);
    set_u64(module, kRcsModuleChecksumOffset, checksum);
}

std::size_t modules_section_offset(const Bytes& file) {
    return static_cast<std::size_t>(get_u64(file, section_entry_offset(0) + 4));
}

std::size_t module_entry_offset(const Bytes& file, std::size_t module_index) {
    return modules_section_offset(file) + 4 + module_index * kRcsModuleEntrySize;
}

std::size_t module_blob_offset(const Bytes& file, std::size_t module_index) {
    return modules_section_offset(file) +
           static_cast<std::size_t>(get_u64(file, module_entry_offset(file, module_index) + 8));
}

std::size_t module_blob_size(const Bytes& file, std::size_t module_index) {
    return static_cast<std::size_t>(
        get_u64(file, module_entry_offset(file, module_index) + 16));
}

// Recomputes the RCSM1 checksum field after a module header edit, copies the
// same value into the container's ModuleEntry.checksum, and refreshes the
// MODULES section hash so the edit is actually reached by the reader.
void refresh_container_module_checksum(Bytes& file, std::size_t module_index) {
    const std::size_t blob_offset = module_blob_offset(file, module_index);
    const std::size_t blob_size = module_blob_size(file, module_index);
    require_range(file, blob_offset, blob_size);
    Bytes module(file.data() + blob_offset, file.data() + blob_offset + blob_size);
    std::fill(module.begin() + kRcsModuleChecksumOffset,
              module.begin() + kRcsModuleChecksumOffset + 8, 0);
    const std::uint64_t checksum = fnv1a64(module);
    set_u64(file, blob_offset + kRcsModuleChecksumOffset, checksum);
    set_u64(file, module_entry_offset(file, module_index) + 32, checksum);
    refresh_section_hash(file, 0);
}

RcsModule rebuild_module(const RcsModuleImage& image) {
    RcsModule module;
    module.target_id = image.header.target_id;
    module.module_id = image.header.module_id;
    module.flags = image.header.flags;
    module.init_rank = image.header.init_rank;
    module.isa_version = image.header.isa_version;
    module.sections = image.sections;
    for (std::size_t index = 0; index < image.section_table.size(); ++index) {
        module.section_flags[index] = image.section_table[index].flags;
    }
    return module;
}

RcsContainerSpec rebuild_container(const RcsContainerImage& image) {
    RcsContainerSpec spec;
    spec.abi_major = image.header.abi_major;
    spec.abi_minor = image.header.abi_minor;
    spec.flags = image.header.flags;
    spec.fingerprint = image.header.fingerprint;
    spec.compiler_version = image.header.compiler_version;
    spec.isa_version = image.header.isa_version;
    spec.manifest = image.manifest;
    spec.targets = image.targets;
    spec.extinfo = image.extinfo;
    spec.embed = image.embed;
    spec.debug = image.debug;
    for (std::size_t index = 0; index < image.section_table.size(); ++index) {
        spec.section_flags[index] = image.section_table[index].flags;
    }
    for (const RcsContainerModule& module : image.modules) {
        spec.modules.push_back(rebuild_module(decodeRcsModule(module.blob)));
    }
    return spec;
}

// ---------------------------------------------------------------------------
// Container tests
// ---------------------------------------------------------------------------

// The minimal container is one empty module, an empty manifest, an empty
// target list and no optional payloads.  Its exact size and offsets are:
//   header 0..63, table 64..231,
//   MODULES 232 (size 384), MANIFEST 616 (12), TARGETS 632 (4),
//   EXTINFO/EMBED/DEBUG 640 (size 0), file_size 640.
void test_container_header_golden() {
    const RcsContainerSpec spec = minimal_spec();
    const Bytes bytes = encodeRcsContainer(spec);
    expect_value(bytes.size(), 640, "minimal container file size");

    const std::array<std::uint8_t, 64> expected_header = {
        'R',  'C',  'S',  '1',  1,    0,    1,    0,    1,    0,    0,    0,
        0,    0,    0,    0,    64,   0,    0,    0,    6,    0,    0,    0,
        0,    0,    0,    0,    0x80, 0x02, 0,    0,    0,    0,    0,    0,
        0,    1,    2,    3,    4,    5,    6,    7,    8,    9,    10,   11,
        12,   13,   14,   15,   4,    3,    2,    1,    0,    0,    1,    0,
        0,    0,    0,    0,
    };
    static_assert(expected_header.size() == kRcsHeaderSize, "header golden size");
    expect_bytes_at(bytes, 0, expected_header, "RCS1 header golden bytes");

    const std::array<std::uint64_t, 6> offsets = {232, 616, 632, 640, 640, 640};
    const std::array<std::uint64_t, 6> sizes = {384, 12, 4, 0, 0, 0};
    for (std::size_t index = 0; index < 6; ++index) {
        const std::size_t entry = section_entry_offset(index);
        expect_u16(bytes, entry, static_cast<std::uint16_t>(index + 1), "section id");
        expect_u16(bytes, entry + 2, 0, "section flags");
        expect_u64(bytes, entry + 4, offsets[index], "section offset");
        expect_u64(bytes, entry + 12, sizes[index], "section size");
        expect_u64(bytes, entry + 20,
                   fnv1a64(bytes.data() + static_cast<std::size_t>(offsets[index]),
                           static_cast<std::size_t>(sizes[index])),
                   "section hash");
    }

    // MODULES payload at 232: count, 56-byte ModuleEntry, then the module blob.
    expect_u32(bytes, 232, 1, "module_count");
    expect_u32(bytes, 236, 1, "ModuleEntry.module_id");
    expect_u16(bytes, 240, 0, "ModuleEntry.target_id");
    expect_u16(bytes, 242, 0, "ModuleEntry.codec");
    expect_u64(bytes, 244, 64, "ModuleEntry.offset");
    expect_u64(bytes, 252, 320, "ModuleEntry.stored_size");
    expect_u64(bytes, 260, 320, "ModuleEntry.raw_size");
    expect_u32(bytes, 276, 0, "ModuleEntry.symbol_count");
    expect_u32(bytes, 280, 0, "ModuleEntry.reloc_count");
    expect_u32(bytes, 284, 0, "ModuleEntry.init_rank");
    expect_u32(bytes, 288, 0, "ModuleEntry.flags");
    expect_u64(bytes, 268, get_u64(bytes, 296 + kRcsModuleChecksumOffset),
               "ModuleEntry.checksum == module header checksum");

    expect_bytes_at(bytes, 296, {'R', 'C', 'S', 'M'}, "RCSM module magic");
    expect_u16(bytes, 296 + 4, 1, "RCSM format_version");
    expect_u16(bytes, 296 + 16, 9, "RCSM section_count");
    expect_u16(bytes, 296 + 20, 64, "RCSM header_size");
    expect_u64(bytes, 296 + 24, 320, "RCSM module_size");
    for (std::size_t index = 0; index < 9; ++index) {
        const std::size_t entry = 296 + kRcsModuleHeaderSize + index * kRcsSectionEntrySize;
        expect_u16(bytes, entry, static_cast<std::uint16_t>(index + 1), "module section id");
        expect_u64(bytes, entry + 4, 320, "module section offset");
        expect_u64(bytes, entry + 12, 0, "module section size");
        expect_u64(bytes, entry + 20, fnv1a64(Bytes{}), "module empty section hash");
    }

    // Empty optional sections decode as empty payloads.
    const RcsContainerImage image = decodeRcsContainer(bytes);
    require(image.extinfo.empty() && image.embed.empty() && image.debug.empty(),
            "empty optional sections must decode as empty payloads");
    require(image.section_table[3].size == 0 && image.section_table[4].size == 0 &&
                image.section_table[5].size == 0,
            "optional sections must have size 0 in the table");
}

void test_container_roundtrip() {
    const RcsContainerSpec spec = rich_spec();
    const Bytes bytes = encodeRcsContainer(spec);
    const RcsContainerImage image = decodeRcsContainer(bytes);

    expect_value(image.header.file_size, bytes.size(), "file_size");
    expect_value(image.header.abi_major, 1, "abi_major");
    expect_value(image.header.abi_minor, 7, "abi_minor");
    expect_value(image.header.flags, 0xA5A5A5A5u, "header flags");
    expect_value(image.header.compiler_version, 0x11223344u, "compiler_version");
    expect_value(image.header.isa_version, kRcsIsaVersion, "isa_version");
    for (std::size_t index = 0; index < spec.fingerprint.size(); ++index) {
        require(image.header.fingerprint[index] == spec.fingerprint[index],
                "fingerprint byte " + std::to_string(index) + " differs");
    }

    for (std::size_t index = 0; index < image.section_table.size(); ++index) {
        const RcsSectionEntry& entry = image.section_table[index];
        expect_value(entry.id, index + 1, "section id");
        expect_value(entry.flags, spec.section_flags[index], "section flags");
        expect_value(entry.offset % 8, 0, "container section 8-byte alignment");
        expect_value(entry.offset < bytes.size(), 1, "section offset in file");
    }
    require(image.section_table[3].size == spec.extinfo.size(), "EXTINFO size");
    require(image.section_table[4].size == spec.embed.size(), "EMBED size");
    require(image.section_table[5].size == spec.debug.size(), "DEBUG size");

    expect_value(image.manifest.manifest_version, 1, "manifest_version");
    expect_value(image.manifest.link_flags, 3, "link_flags");
    require(image.manifest.dependencies.size() == 2, "dependency count");
    expect_value(image.manifest.dependencies[0].from_module, 1, "dependency 0 from");
    expect_value(image.manifest.dependencies[0].to_module, 2, "dependency 0 to");
    expect_value(image.manifest.dependencies[1].from_module, 2, "dependency 1 from");
    expect_value(image.manifest.dependencies[1].to_module, 1, "dependency 1 to");

    require(image.targets.size() == 2, "target count");
    expect_value(image.targets[0].target_id, 0, "target 0 id");
    expect_value(image.targets[0].feature_bits, 1, "target 0 feature_bits");
    expect_value(image.targets[1].target_id, 2, "target 1 id");
    expect_value(image.targets[1].pointer_size, 8, "target 1 pointer_size");
    expect_value(image.targets[1].os, 1, "target 1 os");
    expect_value(image.targets[1].arch, 2, "target 1 arch");
    expect_value(image.targets[1].abi, 3, "target 1 abi");
    expect_value(image.targets[1].feature_bits, 0x5A5A5A5Au, "target 1 feature_bits");
    expect_value(image.targets[1].reserved, 0, "target 1 reserved");

    require(image.modules.size() == 2, "module count");
    for (std::size_t index = 0; index < image.modules.size(); ++index) {
        const RcsModule& source = spec.modules[index];
        const RcsContainerModule& parsed = image.modules[index];
        expect_value(parsed.entry.module_id, source.module_id, "entry module_id");
        expect_value(parsed.entry.target_id, source.target_id, "entry target_id");
        expect_value(parsed.entry.codec, kRcsCodecNone, "entry codec");
        expect_value(parsed.entry.init_rank, source.init_rank, "entry init_rank");
        expect_value(parsed.entry.flags, source.flags, "entry flags");
        expect_value(parsed.entry.symbol_count, 2, "entry symbol_count");
        expect_value(parsed.entry.reloc_count, 3, "entry reloc_count");
        expect_value(parsed.entry.offset % 8, 0, "module blob 8-byte alignment");
        require(parsed.entry.stored_size == parsed.entry.raw_size &&
                    parsed.entry.stored_size == parsed.blob.size(),
                "codec 0 module sizes and blob length must agree");

        const RcsModuleImage module = decodeRcsModule(parsed.blob);
        expect_value(module.header.module_id, source.module_id, "module header module_id");
        expect_value(module.header.target_id, source.target_id, "module header target_id");
        expect_value(module.header.flags, source.flags, "module header flags");
        expect_value(module.header.init_rank, source.init_rank, "module header init_rank");
        expect_value(module.header.isa_version, source.isa_version, "module header isa");
        expect_value(module.header.module_size, parsed.blob.size(), "module_size");
        expect_value(module.header.checksum, parsed.entry.checksum,
                     "module header checksum == entry checksum");
        expect_value(module.header.symbol_count, 2, "module header symbol_count");
        expect_value(module.header.reloc_count, 3, "module header reloc_count");
        for (std::size_t section = 0; section < module.sections.size(); ++section) {
            require(module.sections[section] == source.sections[section],
                    "module section " + std::to_string(section + 1) + " differs");
            expect_value(module.section_table[section].id, section + 1, "module section id");
            expect_value(module.section_table[section].flags, source.section_flags[section],
                         "module section flags");
            expect_value(module.section_table[section].offset % 8, 0,
                         "module section 8-byte alignment");
            expect_value(module.section_table[section].size,
                         source.sections[section].size(), "module section size");
        }

        const Bytes& names = module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Names)];
        const std::vector<RcsSymbolEntry> symbols = decodeRcsSymbolTable(
            module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Symbols)], 2,
            names.size());
        require(encodeRcsSymbolTable(symbols) ==
                    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Symbols)],
                "SYMBOLS table must re-encode to the same bytes");
        const std::vector<RcsImportEntry> imports = decodeRcsImportTable(
            module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Imports)], names.size());
        require(encodeRcsImportTable(imports) ==
                    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Imports)],
                "IMPORTS table must re-encode to the same bytes");
        const std::vector<RcsRelocEntry> relocs = decodeRcsRelocTable(
            module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Relocs)], 3, 2, 1);
        require(encodeRcsRelocTable(relocs) ==
                    module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Relocs)],
                "RELOCS table must re-encode to the same bytes");
    }

    require(image.extinfo == spec.extinfo, "EXTINFO payload");
    require(image.embed == spec.embed, "EMBED payload");
    require(image.debug == spec.debug, "DEBUG payload");

    const Bytes reencoded = encodeRcsContainer(rebuild_container(image));
    require(reencoded == bytes, "container decode/encode must be byte-identical");
}

void test_container_section_table_validation() {
    const Bytes base = encodeRcsContainer(rich_spec());

    {
        Bytes bytes = base;
        bytes[0] = 'X';
        expect_rcs_error(RcsErrorCode::BadMagic,
                         [&] { (void)decodeRcsContainer(bytes); }, "bad container magic");
    }
    {
        Bytes bytes = base;
        set_u16(bytes, 4, 2);
        expect_rcs_error(RcsErrorCode::BadVersion,
                         [&] { (void)decodeRcsContainer(bytes); }, "bad container version");
    }
    {
        Bytes bytes = base;
        set_u16(bytes, 6, 2);
        expect_rcs_error(RcsErrorCode::BadKind,
                         [&] { (void)decodeRcsContainer(bytes); }, "bad container kind");
    }
    {
        Bytes bytes = base;
        set_u32(bytes, 16, 63);
        expect_rcs_error(RcsErrorCode::BadHeaderSize,
                         [&] { (void)decodeRcsContainer(bytes); }, "bad header_size");
    }
    {
        Bytes bytes = base;
        set_u32(bytes, 20, 5);
        expect_rcs_error(RcsErrorCode::BadSectionCount,
                         [&] { (void)decodeRcsContainer(bytes); }, "bad section_count");
    }
    {
        Bytes bytes = base;
        set_u32(bytes, 56, kRcsIsaVersion + 1);
        expect_rcs_error(RcsErrorCode::BadIsaVersion,
                         [&] { (void)decodeRcsContainer(bytes); }, "bad container isa_version");
    }
    {
        Bytes bytes = base;
        set_u16(bytes, section_entry_offset(0), 2);
        expect_rcs_error(RcsErrorCode::BadSectionOrder,
                         [&] { (void)decodeRcsContainer(bytes); }, "section IDs out of order");
    }
}

void test_container_section_layout_validation() {
    const Bytes base = encodeRcsContainer(rich_spec());

    {
        Bytes bytes = base;
        // Point section 1 at section 0's payload: sections overlap.
        set_u64(bytes, section_entry_offset(1) + 4,
                get_u64(bytes, section_entry_offset(0) + 4));
        expect_rcs_error(RcsErrorCode::BadSectionLayout,
                         [&] { (void)decodeRcsContainer(bytes); }, "section overlap");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, section_entry_offset(0) + 4, 100);
        expect_rcs_error(RcsErrorCode::BadSectionLayout,
                         [&] { (void)decodeRcsContainer(bytes); }, "section inside header");
    }
    {
        Bytes bytes = base;
        const std::size_t debug_offset =
            static_cast<std::size_t>(get_u64(bytes, section_entry_offset(5) + 4));
        require(debug_offset < bytes.size(), "test helper: DEBUG offset");
        bytes[debug_offset] ^= 0xFFu;
        expect_rcs_error(RcsErrorCode::BadSectionHash,
                         [&] { (void)decodeRcsContainer(bytes); }, "DEBUG payload mutation");
    }
    {
        Bytes bytes = base;
        const std::size_t modules_offset =
            static_cast<std::size_t>(get_u64(bytes, section_entry_offset(0) + 4));
        require(modules_offset + 16 < bytes.size(), "test helper: MODULES offset");
        bytes[modules_offset + 16] ^= 0xFFu;
        expect_rcs_error(RcsErrorCode::BadSectionHash,
                         [&] { (void)decodeRcsContainer(bytes); }, "MODULES payload mutation");
    }
    {
        Bytes bytes = base;
        // Empty TARGETS: required section missing.
        set_u64(bytes, section_entry_offset(2) + 12, 0);
        expect_rcs_error(RcsErrorCode::MissingSection,
                         [&] { (void)decodeRcsContainer(bytes); }, "required TARGETS empty");
    }
}

void test_container_truncation_and_file_size() {
    const Bytes base = encodeRcsContainer(rich_spec());
    const std::size_t total = base.size();
    const std::array<std::size_t, 7> cuts = {0, 1, 63, 64, 100, 231, total - 1};
    for (const std::size_t cut : cuts) {
        Bytes bytes(base.begin(), base.begin() + static_cast<std::ptrdiff_t>(cut));
        expect_rcs_error(RcsErrorCode::Truncated,
                         [&] { (void)decodeRcsContainer(bytes); },
                         "container truncated to " + std::to_string(cut));
    }
    {
        Bytes bytes = base;
        bytes.push_back(0);
        expect_rcs_error(RcsErrorCode::BadFileSize,
                         [&] { (void)decodeRcsContainer(bytes); }, "container trailing byte");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, 28, total - 1);
        expect_rcs_error(RcsErrorCode::BadFileSize,
                         [&] { (void)decodeRcsContainer(bytes); }, "file_size smaller than file");
    }
    {
        Bytes bytes = base;
        bytes.resize(100);
        set_u64(bytes, 28, 100);
        expect_rcs_error(RcsErrorCode::BadFileSize,
                         [&] { (void)decodeRcsContainer(bytes); },
                         "file_size smaller than header + section table");
    }
}

void test_container_manifest_targets_validation() {
    const Bytes base = encodeRcsContainer(rich_spec());

    {
        Bytes bytes = base;
        const std::size_t manifest_offset =
            static_cast<std::size_t>(get_u64(bytes, section_entry_offset(1) + 4));
        set_u32(bytes, manifest_offset, 2);
        refresh_section_hash(bytes, 1);
        expect_rcs_error(RcsErrorCode::BadManifestVersion,
                         [&] { (void)decodeRcsContainer(bytes); }, "manifest_version");
    }
    {
        Bytes bytes = base;
        const std::size_t manifest_offset =
            static_cast<std::size_t>(get_u64(bytes, section_entry_offset(1) + 4));
        set_u32(bytes, manifest_offset + 8, 3);
        refresh_section_hash(bytes, 1);
        expect_rcs_error(RcsErrorCode::BadManifest,
                         [&] { (void)decodeRcsContainer(bytes); }, "manifest dependency count");
    }
    {
        Bytes bytes = base;
        const std::size_t targets_offset =
            static_cast<std::size_t>(get_u64(bytes, section_entry_offset(2) + 4));
        set_u16(bytes, targets_offset + 4 + kRcsTargetEntrySize, 0);
        refresh_section_hash(bytes, 2);
        expect_rcs_error(RcsErrorCode::BadTargetEntry,
                         [&] { (void)decodeRcsContainer(bytes); }, "duplicate target id");
    }
    {
        Bytes bytes = base;
        const std::size_t targets_offset =
            static_cast<std::size_t>(get_u64(bytes, section_entry_offset(2) + 4));
        set_u32(bytes, targets_offset, 1);
        refresh_section_hash(bytes, 2);
        expect_rcs_error(RcsErrorCode::BadTargets,
                         [&] { (void)decodeRcsContainer(bytes); }, "TARGETS trailing entries");
    }
}

void test_container_modules_payload_validation() {
    const Bytes base = encodeRcsContainer(rich_spec());
    const std::size_t first = module_entry_offset(base, 0);
    const std::size_t second = module_entry_offset(base, 1);

    {
        Bytes bytes = base;
        set_u64(bytes, first + 8, get_u64(bytes, first + 8) + 1);
        refresh_section_hash(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadModuleEntry,
                         [&] { (void)decodeRcsContainer(bytes); },
                         "module blob offset alignment");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, first + 8, 64);
        refresh_section_hash(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadModuleEntry,
                         [&] { (void)decodeRcsContainer(bytes); },
                         "module blob offset inside entry table");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, second + 8, get_u64(bytes, first + 8));
        refresh_section_hash(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadModuleEntry,
                         [&] { (void)decodeRcsContainer(bytes); }, "module blob overlap");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, first + 8, 0xFFFFFFFFFFFFF000ull);
        refresh_section_hash(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadModuleEntry,
                         [&] { (void)decodeRcsContainer(bytes); },
                         "module blob outside MODULES payload");
    }
    {
        Bytes bytes = base;
        set_u32(bytes, second, get_u32(bytes, first));
        refresh_section_hash(bytes, 0);
        expect_rcs_error(RcsErrorCode::DuplicateModuleId,
                         [&] { (void)decodeRcsContainer(bytes); }, "duplicate module_id");
    }
    {
        Bytes bytes = base;
        set_u16(bytes, first + 4, 5);
        refresh_section_hash(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadModuleEntry,
                         [&] { (void)decodeRcsContainer(bytes); }, "module entry target_id");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, first + 24, get_u64(bytes, first + 24) + 1);
        refresh_section_hash(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadModuleEntry,
                         [&] { (void)decodeRcsContainer(bytes); },
                         "codec 0 stored_size/raw_size mismatch");
    }
}

void test_container_codec_structural() {
    const Bytes base = encodeRcsContainer(rich_spec());
    const std::size_t entry = module_entry_offset(base, 0);
    const Bytes original_blob(
        base.data() + module_blob_offset(base, 0),
        base.data() + module_blob_offset(base, 0) + module_blob_size(base, 0));

    {
        Bytes bytes = base;
        set_u16(bytes, entry + 6, kRcsCodecZstd);
        refresh_section_hash(bytes, 0);
        const RcsContainerImage image = decodeRcsContainer(bytes);
        expect_value(image.modules[0].entry.codec, kRcsCodecZstd, "codec field");
        require(image.modules[0].blob == original_blob,
                "codec 1 blob must be returned stored");
    }
    {
        Bytes bytes = base;
        set_u16(bytes, entry + 6, 3);
        refresh_section_hash(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadCodec,
                         [&] { (void)decodeRcsContainer(bytes); }, "unknown codec");
    }
}

void test_container_module_entry_checks() {
    const Bytes base = encodeRcsContainer(rich_spec());
    const std::size_t entry = module_entry_offset(base, 0);
    const std::size_t blob = module_blob_offset(base, 0);

    {
        Bytes bytes = base;
        set_u64(bytes, entry + 32, get_u64(bytes, entry + 32) ^ 1u);
        refresh_section_hash(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadModuleEntryChecksum,
                         [&] { (void)decodeRcsContainer(bytes); }, "entry checksum mismatch");
    }
    {
        Bytes bytes = base;
        set_u32(bytes, blob + 44 + 4, get_u32(bytes, blob + 44 + 4) ^ 0x40u);
        refresh_section_hash(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadModuleChecksum,
                         [&] { (void)decodeRcsContainer(bytes); }, "module header checksum");
    }
    {
        Bytes bytes = base;
        set_u32(bytes, blob + 12, get_u32(bytes, blob + 12) ^ 0x55u);
        refresh_container_module_checksum(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadModuleConsistency,
                         [&] { (void)decodeRcsContainer(bytes); }, "module flags mismatch");
    }
    {
        Bytes bytes = base;
        set_u32(bytes, blob + 52, kRcsIsaVersion + 1);
        refresh_container_module_checksum(bytes, 0);
        expect_rcs_error(RcsErrorCode::BadIsaVersion,
                         [&] { (void)decodeRcsContainer(bytes); }, "module isa mismatch");
    }
}

// ---------------------------------------------------------------------------
// Module tests
// ---------------------------------------------------------------------------

// One module with all nine sections empty: header 64 + table 252 + 4 bytes of
// padding to the first 8-byte-aligned section = 320 bytes, module_size 320.
void test_module_header_golden() {
    RcsModule module;
    module.module_id = 1;
    module.target_id = 0;
    module.isa_version = kRcsIsaVersion;
    const Bytes blob = encodeRcsModule(module);
    expect_value(blob.size(), 320, "empty module size");

    expect_bytes_at(blob, 0, {'R', 'C', 'S', 'M'}, "RCSM magic");
    expect_u16(blob, 4, 1, "module format_version");
    expect_u16(blob, 6, 0, "module target_id");
    expect_u32(blob, 8, 1, "module module_id");
    expect_u32(blob, 12, 0, "module flags");
    expect_u32(blob, 16, 9, "module section_count");
    expect_u32(blob, 20, 64, "module header_size");
    expect_u64(blob, 24, 320, "module module_size");
    expect_u32(blob, 32, 0, "module init_rank");
    expect_u32(blob, 36, 0, "module symbol_count");
    expect_u32(blob, 40, 0, "module reloc_count");
    expect_u32(blob, 52, kRcsIsaVersion, "module isa_version");
    expect_u64(blob, 56, 0, "module reserved2");

    Bytes zeroed = blob;
    std::fill(zeroed.begin() + kRcsModuleChecksumOffset,
              zeroed.begin() + kRcsModuleChecksumOffset + 8, 0);
    expect_u64(blob, kRcsModuleChecksumOffset, fnv1a64(zeroed),
               "module checksum (checksum field zeroed)");

    for (std::size_t index = 0; index < 9; ++index) {
        const std::size_t entry = kRcsModuleHeaderSize + index * kRcsSectionEntrySize;
        expect_u16(blob, entry, static_cast<std::uint16_t>(index + 1), "module section id");
        expect_u16(blob, entry + 2, 0, "module section flags");
        expect_u64(blob, entry + 4, 320, "module section offset");
        expect_u64(blob, entry + 12, 0, "module section size");
        expect_u64(blob, entry + 20, fnv1a64(Bytes{}), "module empty section hash");
    }

    const RcsModuleImage image = decodeRcsModule(blob);
    expect_value(image.header.module_size, 320, "decoded module_size");
    for (const Bytes& section : image.sections) {
        require(section.empty(), "empty module sections must decode empty");
    }
}

void test_module_roundtrip() {
    const RcsModule source = sample_module(42, 2, 7);
    const Bytes blob = encodeRcsModule(source);
    const RcsModuleImage image = decodeRcsModule(blob);

    expect_value(image.header.module_id, 42, "module_id");
    expect_value(image.header.target_id, 2, "target_id");
    expect_value(image.header.flags, source.flags, "flags");
    expect_value(image.header.init_rank, 7, "init_rank");
    expect_value(image.header.isa_version, kRcsIsaVersion, "isa_version");
    expect_value(image.header.symbol_count, 2, "symbol_count");
    expect_value(image.header.reloc_count, 3, "reloc_count");
    expect_value(image.header.module_size, blob.size(), "module_size");
    expect_value(image.header.checksum, get_u64(blob, kRcsModuleChecksumOffset),
                 "checksum field");
    for (std::size_t index = 0; index < image.sections.size(); ++index) {
        require(image.sections[index] == source.sections[index],
                "module section " + std::to_string(index + 1) + " differs");
        expect_value(image.section_table[index].id, index + 1, "section id");
        expect_value(image.section_table[index].flags, source.section_flags[index],
                     "section flags");
        expect_value(image.section_table[index].offset % 8, 0, "section alignment");
        expect_value(image.section_table[index].size, source.sections[index].size(),
                     "section size");
        expect_value(image.section_table[index].hash, fnv1a64(source.sections[index]),
                     "section hash");
    }
    require(image.section_table[0].offset == 320, "first module section must start at 320");

    const Bytes reencoded = encodeRcsModule(rebuild_module(image));
    require(reencoded == blob, "module decode/encode must be byte-identical");
}

void test_module_header_validation() {
    const Bytes base = encodeRcsModule(sample_module(42, 2, 7));

    {
        Bytes bytes = base;
        bytes[0] = 'X';
        expect_rcs_error(RcsErrorCode::BadModuleMagic,
                         [&] { (void)decodeRcsModule(bytes); }, "bad module magic");
    }
    {
        Bytes bytes = base;
        set_u16(bytes, 4, 2);
        expect_rcs_error(RcsErrorCode::BadModuleVersion,
                         [&] { (void)decodeRcsModule(bytes); }, "bad module version");
    }
    {
        Bytes bytes = base;
        set_u32(bytes, 20, 63);
        expect_rcs_error(RcsErrorCode::BadModuleHeaderSize,
                         [&] { (void)decodeRcsModule(bytes); }, "bad module header_size");
    }
    {
        Bytes bytes = base;
        set_u32(bytes, 16, 8);
        expect_rcs_error(RcsErrorCode::BadModuleSectionCount,
                         [&] { (void)decodeRcsModule(bytes); }, "bad module section_count");
    }
    {
        Bytes bytes = base;
        set_u16(bytes, 6, 5);
        expect_rcs_error(RcsErrorCode::BadValue,
                         [&] { (void)decodeRcsModule(bytes); }, "bad module target_id");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, 24, base.size() - 8);
        expect_rcs_error(RcsErrorCode::BadModuleSize,
                         [&] { (void)decodeRcsModule(bytes); }, "module_size smaller than blob");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, 24, base.size() + 8);
        expect_rcs_error(RcsErrorCode::Truncated,
                         [&] { (void)decodeRcsModule(bytes); }, "module_size larger than blob");
    }
    {
        Bytes bytes = base;
        bytes.push_back(0);
        expect_rcs_error(RcsErrorCode::BadModuleSize,
                         [&] { (void)decodeRcsModule(bytes); }, "module trailing byte");
    }
    {
        Bytes bytes(base.begin(), base.end() - 1);
        expect_rcs_error(RcsErrorCode::Truncated,
                         [&] { (void)decodeRcsModule(bytes); }, "module truncated by one byte");
    }
    {
        Bytes bytes(base.begin(), base.begin() + 63);
        expect_rcs_error(RcsErrorCode::Truncated,
                         [&] { (void)decodeRcsModule(bytes); }, "module shorter than header");
    }
}

void test_module_checksum_and_section_hash() {
    const Bytes base = encodeRcsModule(sample_module(42, 2, 7));

    {
        Bytes bytes = base;
        bytes[kRcsModuleChecksumOffset] ^= 1u;
        expect_rcs_error(RcsErrorCode::BadModuleChecksum,
                         [&] { (void)decodeRcsModule(bytes); }, "module checksum field");
    }
    {
        Bytes bytes = base;
        const std::uint64_t code_offset = get_u64(bytes, kRcsModuleHeaderSize + 4);
        require(code_offset < bytes.size(), "test helper: CODE offset");
        bytes[static_cast<std::size_t>(code_offset)] ^= 0xFFu;
        finalize_module_checksum(bytes);
        expect_rcs_error(RcsErrorCode::BadModuleSectionHash,
                         [&] { (void)decodeRcsModule(bytes); }, "module CODE payload mutation");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, kRcsModuleHeaderSize + 20,
                get_u64(bytes, kRcsModuleHeaderSize + 20) ^ 1u);
        finalize_module_checksum(bytes);
        expect_rcs_error(RcsErrorCode::BadModuleSectionHash,
                         [&] { (void)decodeRcsModule(bytes); }, "module section hash field");
    }
}

void test_module_section_order_and_layout() {
    const Bytes base = encodeRcsModule(sample_module(42, 2, 7));

    {
        Bytes bytes = base;
        set_u16(bytes, kRcsModuleHeaderSize + kRcsSectionEntrySize, 1);
        finalize_module_checksum(bytes);
        expect_rcs_error(RcsErrorCode::BadModuleSectionOrder,
                         [&] { (void)decodeRcsModule(bytes); }, "module section id order");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, kRcsModuleHeaderSize + 4, 321);
        finalize_module_checksum(bytes);
        expect_rcs_error(RcsErrorCode::BadModuleLayout,
                         [&] { (void)decodeRcsModule(bytes); }, "module section alignment");
    }
    {
        Bytes bytes = base;
        const std::uint64_t first_offset = get_u64(bytes, kRcsModuleHeaderSize + 4);
        set_u64(bytes, kRcsModuleHeaderSize + kRcsSectionEntrySize + 4, first_offset);
        finalize_module_checksum(bytes);
        expect_rcs_error(RcsErrorCode::BadModuleLayout,
                         [&] { (void)decodeRcsModule(bytes); }, "module section overlap");
    }
    {
        Bytes bytes = base;
        set_u64(bytes, kRcsModuleHeaderSize + 4, 0xFFFF0000ull);
        finalize_module_checksum(bytes);
        expect_rcs_error(RcsErrorCode::BadModuleLayout,
                         [&] { (void)decodeRcsModule(bytes); }, "module section outside blob");
    }
}

void test_writer_validation() {
    {
        RcsContainerSpec spec = rich_spec();
        spec.modules.push_back(sample_module(1, 0, 30));
        expect_rcs_error(RcsErrorCode::DuplicateModuleId,
                         [&] { (void)encodeRcsContainer(spec); }, "writer duplicate module_id");
    }
    {
        RcsContainerSpec spec = rich_spec();
        spec.manifest.manifest_version = 2;
        expect_rcs_error(RcsErrorCode::BadManifestVersion,
                         [&] { (void)encodeRcsContainer(spec); }, "writer manifest version");
    }
    {
        RcsContainerSpec spec = rich_spec();
        spec.targets[1].target_id = spec.targets[0].target_id;
        expect_rcs_error(RcsErrorCode::BadTargetEntry,
                         [&] { (void)encodeRcsContainer(spec); }, "writer duplicate target id");
    }
    {
        RcsContainerSpec spec = rich_spec();
        spec.isa_version = 1;
        expect_rcs_error(RcsErrorCode::BadIsaVersion,
                         [&] { (void)encodeRcsContainer(spec); }, "writer container isa");
    }
    {
        RcsContainerSpec spec = rich_spec();
        spec.modules[0].isa_version = 1;
        expect_rcs_error(RcsErrorCode::BadIsaVersion,
                         [&] { (void)encodeRcsContainer(spec); }, "writer module isa mismatch");
    }
    {
        RcsModule module = sample_module(5, 0, 1);
        module.target_id = 5;
        expect_rcs_error(RcsErrorCode::BadValue,
                         [&] { (void)encodeRcsModule(module); }, "writer module target_id");
    }
    {
        RcsModule module = sample_module(5, 0, 1);
        module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Symbols)].push_back(0);
        expect_rcs_error(RcsErrorCode::BadSymbolEntry,
                         [&] { (void)encodeRcsModule(module); }, "writer SYMBOLS misaligned size");
    }
    {
        RcsModule module = sample_module(5, 0, 1);
        Bytes& names = module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Names)];
        names.resize(14);
        expect_rcs_error(RcsErrorCode::BadNameRange,
                         [&] { (void)encodeRcsModule(module); }, "writer import name past NAMES");
    }
    {
        RcsModule module = sample_module(5, 0, 1);
        Bytes& relocs = module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Relocs)];
        set_u32(relocs, 16, 9);
        expect_rcs_error(RcsErrorCode::BadRelocEntry,
                         [&] { (void)encodeRcsModule(module); }, "writer reloc target out of range");
    }
}

// ---------------------------------------------------------------------------
// Record table tests
// ---------------------------------------------------------------------------

void test_record_tables_roundtrip() {
    // Lock the enum values that D39 leaves numeric-unspecified.
    expect_value(static_cast<std::uint16_t>(RcsSymbolKind::Func), 0, "symbol kind FUNC");
    expect_value(static_cast<std::uint16_t>(RcsSymbolKind::Type), 1, "symbol kind TYPE");
    expect_value(static_cast<std::uint16_t>(RcsSymbolKind::Global), 2, "symbol kind GLOBAL");
    expect_value(static_cast<std::uint16_t>(RcsSymbolKind::Const), 3, "symbol kind CONST");
    expect_value(static_cast<std::uint16_t>(RcsSymbolBinding::Local), 0, "binding LOCAL");
    expect_value(static_cast<std::uint16_t>(RcsSymbolBinding::Weak), 1, "binding WEAK");
    expect_value(static_cast<std::uint16_t>(RcsSymbolBinding::Global), 2, "binding GLOBAL");
    expect_value(static_cast<std::uint16_t>(RcsRelocKind::Func), 0, "reloc kind FUNC");
    expect_value(static_cast<std::uint16_t>(RcsRelocKind::Type), 1, "reloc kind TYPE");
    expect_value(static_cast<std::uint16_t>(RcsRelocKind::Global), 2, "reloc kind GLOBAL");
    expect_value(static_cast<std::uint16_t>(RcsRelocKind::Const), 3, "reloc kind CONST");
    expect_value(static_cast<std::uint16_t>(RcsRelocKind::Import), 4, "reloc kind IMPORT");
    expect_value(static_cast<std::uint32_t>(RcsRelocTargetKind::Symbol), 0, "target SYMBOL");
    expect_value(static_cast<std::uint32_t>(RcsRelocTargetKind::Import), 1, "target IMPORT");
    expect_value(static_cast<std::uint32_t>(RcsRelocTargetKind::Absolute), 2, "target ABSOLUTE");
    expect_value(static_cast<std::uint16_t>(RcsRelocSiteField::A), 0, "site field a");
    expect_value(static_cast<std::uint16_t>(RcsRelocSiteField::B), 1, "site field b");
    expect_value(static_cast<std::uint16_t>(RcsRelocSiteField::Aux), 2, "site field aux");

    const std::vector<RcsSymbolEntry> symbols = sample_symbols();
    const Bytes symbol_bytes = encodeRcsSymbolTable(symbols);
    expect_value(symbol_bytes.size(), 2 * kRcsSymbolEntrySize, "SymbolEntry size");
    expect_value(kRcsSymbolEntrySize, 28, "SymbolEntry byte size");
    expect_u32(symbol_bytes, 0, 0, "symbol0.name_off");
    expect_u32(symbol_bytes, 4, 4, "symbol0.name_len");
    expect_u16(symbol_bytes, 8, 0, "symbol0.kind");
    expect_u16(symbol_bytes, 10, 2, "symbol0.binding");
    expect_u32(symbol_bytes, 12, 0x01020304u, "symbol0.type_id");
    expect_u32(symbol_bytes, 16, 1, "symbol0.def_section");
    expect_u32(symbol_bytes, 20, 12, "symbol0.def_offset");
    expect_u32(symbol_bytes, 24, 0x11u, "symbol0.flags");
    expect_u32(symbol_bytes, 28, 5, "symbol1.name_off");
    expect_u32(symbol_bytes, 32, 6, "symbol1.name_len");
    expect_u16(symbol_bytes, 36, 1, "symbol1.kind");
    expect_u16(symbol_bytes, 38, 0, "symbol1.binding");
    const std::vector<RcsSymbolEntry> decoded_symbols =
        decodeRcsSymbolTable(symbol_bytes, symbols.size(), sample_names().size());
    require(decoded_symbols.size() == symbols.size(), "symbol count");
    for (std::size_t index = 0; index < symbols.size(); ++index) {
        require(decoded_symbols[index].name_off == symbols[index].name_off &&
                    decoded_symbols[index].name_len == symbols[index].name_len &&
                    decoded_symbols[index].kind == symbols[index].kind &&
                    decoded_symbols[index].binding == symbols[index].binding &&
                    decoded_symbols[index].type_id == symbols[index].type_id &&
                    decoded_symbols[index].def_section == symbols[index].def_section &&
                    decoded_symbols[index].def_offset == symbols[index].def_offset &&
                    decoded_symbols[index].flags == symbols[index].flags,
                "symbol " + std::to_string(index) + " roundtrip");
    }

    const std::vector<RcsImportEntry> imports = sample_imports();
    const Bytes import_bytes = encodeRcsImportTable(imports);
    expect_value(import_bytes.size(), kRcsImportEntrySize, "ImportEntry size");
    expect_u32(import_bytes, 0, 12, "import.name_off");
    expect_u32(import_bytes, 4, 3, "import.name_len");
    expect_u16(import_bytes, 8, 0, "import.kind");
    expect_u16(import_bytes, 10, 0xABCDu, "import.flags");
    expect_u32(import_bytes, 12, 0x01000002u, "import.expected_type");
    const std::vector<RcsImportEntry> decoded_imports =
        decodeRcsImportTable(import_bytes, sample_names().size());
    require(decoded_imports.size() == 1, "import count");
    require(decoded_imports[0].name_off == 12 && decoded_imports[0].name_len == 3 &&
                decoded_imports[0].kind == RcsImportKind::Func &&
                decoded_imports[0].flags == 0xABCDu &&
                decoded_imports[0].expected_type == 0x01000002u,
            "import roundtrip");

    const std::vector<RcsRelocEntry> relocs = sample_relocs();
    const Bytes reloc_bytes = encodeRcsRelocTable(relocs);
    expect_value(reloc_bytes.size(), 3 * kRcsRelocEntrySize, "RelocEntry size");
    expect_value(kRcsRelocEntrySize, 24, "RelocEntry byte size");
    expect_u32(reloc_bytes, 0, 0, "reloc0.site_func");
    expect_u32(reloc_bytes, 4, 8, "reloc0.site_pc");
    expect_u16(reloc_bytes, 8, 0, "reloc0.site_field");
    expect_u16(reloc_bytes, 10, 0, "reloc0.kind");
    expect_u32(reloc_bytes, 12, 0, "reloc0.target_kind");
    expect_u32(reloc_bytes, 16, 1, "reloc0.target_index");
    expect_u32(reloc_bytes, 20, 0, "reloc0.addend");
    expect_u16(reloc_bytes, 24 + 8, 1, "reloc1.site_field");
    expect_u16(reloc_bytes, 24 + 10, 4, "reloc1.kind");
    expect_u32(reloc_bytes, 24 + 12, 1, "reloc1.target_kind");
    expect_u16(reloc_bytes, 48 + 8, 2, "reloc2.site_field");
    expect_u32(reloc_bytes, 48 + 12, 2, "reloc2.target_kind");
    expect_u32(reloc_bytes, 48 + 16, 0x88776655u, "reloc2.target_index");
    expect_u32(reloc_bytes, 48 + 20, 0x11223344u, "reloc2.addend");
    const std::vector<RcsRelocEntry> decoded_relocs =
        decodeRcsRelocTable(reloc_bytes, 3, 2, 1);
    require(decoded_relocs.size() == relocs.size(), "reloc count");
    for (std::size_t index = 0; index < relocs.size(); ++index) {
        require(decoded_relocs[index].site_func == relocs[index].site_func &&
                    decoded_relocs[index].site_pc == relocs[index].site_pc &&
                    decoded_relocs[index].site_field == relocs[index].site_field &&
                    decoded_relocs[index].kind == relocs[index].kind &&
                    decoded_relocs[index].target_kind == relocs[index].target_kind &&
                    decoded_relocs[index].target_index == relocs[index].target_index &&
                    decoded_relocs[index].addend == relocs[index].addend,
                "reloc " + std::to_string(index) + " roundtrip");
    }
}

void test_record_tables_validation() {
    // Name range helper, including the zero-length boundary case.
    validateRcsNameRange(12, 3, 16);
    validateRcsNameRange(16, 0, 16);
    expect_rcs_error(RcsErrorCode::BadNameRange,
                     [] { validateRcsNameRange(12, 5, 16); }, "name range past NAMES end");
    expect_rcs_error(RcsErrorCode::BadNameRange,
                     [] { validateRcsNameRange(17, 0, 16); }, "name offset past NAMES end");

    Bytes symbols = encodeRcsSymbolTable(sample_symbols());
    {
        expect_rcs_error(RcsErrorCode::BadSymbolEntry,
                         [&] {
                             (void)decodeRcsSymbolTable(symbols, 3, sample_names().size());
                         },
                         "SYMBOLS count too large");
        expect_rcs_error(RcsErrorCode::BadSymbolEntry,
                         [&] {
                             (void)decodeRcsSymbolTable(symbols, 1, sample_names().size());
                         },
                         "SYMBOLS trailing record");
        Bytes bad = symbols;
        set_u32(bad, 0, 15);
        set_u32(bad, 4, 2);
        expect_rcs_error(RcsErrorCode::BadNameRange,
                         [&] { (void)decodeRcsSymbolTable(bad, 2, 16); },
                         "SYMBOLS name range");
        bad = symbols;
        set_u16(bad, 8, 9);
        expect_rcs_error(RcsErrorCode::BadSymbolEntry,
                         [&] { (void)decodeRcsSymbolTable(bad, 2, 16); },
                         "SYMBOLS unknown kind");
        bad = symbols;
        set_u16(bad, 10, 9);
        expect_rcs_error(RcsErrorCode::BadSymbolEntry,
                         [&] { (void)decodeRcsSymbolTable(bad, 2, 16); },
                         "SYMBOLS unknown binding");
    }

    Bytes imports = encodeRcsImportTable(sample_imports());
    {
        Bytes bad = imports;
        bad.pop_back();
        expect_rcs_error(RcsErrorCode::BadImportEntry,
                         [&] { (void)decodeRcsImportTable(bad, 16); }, "IMPORTS size");
        bad = imports;
        set_u32(bad, 0, 16);
        set_u32(bad, 4, 1);
        expect_rcs_error(RcsErrorCode::BadNameRange,
                         [&] { (void)decodeRcsImportTable(bad, 16); }, "IMPORTS name range");
        bad = imports;
        set_u16(bad, 8, 4);
        expect_rcs_error(RcsErrorCode::BadImportEntry,
                         [&] { (void)decodeRcsImportTable(bad, 16); }, "IMPORTS unknown kind");
    }

    Bytes relocs = encodeRcsRelocTable(sample_relocs());
    {
        expect_rcs_error(RcsErrorCode::BadRelocEntry,
                         [&] { (void)decodeRcsRelocTable(relocs, 4, 2, 1); },
                         "RELOCS count too large");
        Bytes bad = relocs;
        set_u32(bad, 16, 2);
        expect_rcs_error(RcsErrorCode::BadRelocEntry,
                         [&] { (void)decodeRcsRelocTable(bad, 3, 2, 1); },
                         "RELOCS symbol index out of range");
        bad = relocs;
        set_u32(bad, 24 + 16, 1);
        expect_rcs_error(RcsErrorCode::BadRelocEntry,
                         [&] { (void)decodeRcsRelocTable(bad, 3, 2, 1); },
                         "RELOCS import index out of range");
        bad = relocs;
        set_u16(bad, 8, 3);
        expect_rcs_error(RcsErrorCode::BadRelocEntry,
                         [&] { (void)decodeRcsRelocTable(bad, 3, 2, 1); },
                         "RELOCS unknown site_field");
        bad = relocs;
        set_u16(bad, 10, 5);
        expect_rcs_error(RcsErrorCode::BadRelocEntry,
                         [&] { (void)decodeRcsRelocTable(bad, 3, 2, 1); },
                         "RELOCS unknown kind");
        bad = relocs;
        set_u32(bad, 12, 3);
        expect_rcs_error(RcsErrorCode::BadRelocEntry,
                         [&] { (void)decodeRcsRelocTable(bad, 3, 2, 1); },
                         "RELOCS unknown target_kind");
    }
}

} // namespace

int main() {
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"container_header_golden", test_container_header_golden},
        {"container_roundtrip", test_container_roundtrip},
        {"container_section_table_validation", test_container_section_table_validation},
        {"container_section_layout_validation", test_container_section_layout_validation},
        {"container_truncation_and_file_size", test_container_truncation_and_file_size},
        {"container_manifest_targets_validation", test_container_manifest_targets_validation},
        {"container_modules_payload_validation", test_container_modules_payload_validation},
        {"container_codec_structural", test_container_codec_structural},
        {"container_module_entry_checks", test_container_module_entry_checks},
        {"module_header_golden", test_module_header_golden},
        {"module_roundtrip", test_module_roundtrip},
        {"module_header_validation", test_module_header_validation},
        {"module_checksum_and_section_hash", test_module_checksum_and_section_hash},
        {"module_section_order_and_layout", test_module_section_order_and_layout},
        {"writer_validation", test_writer_validation},
        {"record_tables_roundtrip", test_record_tables_roundtrip},
        {"record_tables_validation", test_record_tables_validation},
    };

    for (const auto& test : tests) {
        try {
            test.second();
            ++g_passed;
            std::cout << "[PASS] " << test.first << '\n';
        } catch (const std::exception& error) {
            ++g_failed;
            std::cout << "[FAIL] " << test.first << ": " << error.what() << '\n';
        }
    }
    std::cout << "RCS tests: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
