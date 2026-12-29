// RCS1 stage-1 emitter tests (D37Module -> RCSM1 module -> RCS1 container).
//
// Self-contained: no test framework.  One multi-feature RC source is compiled
// with the real compiler, lowered to D17 RCIF1 and then to the D37 stage.  The
// resulting D37Module is emitted through the public rcs_emitter API and decoded
// with the real format crate.  Hand-built mutations cover failure paths,
// extra symbol kinds and checksum/hash sensitivity.  A CLI smoke test runs the
// real RunCodeCompiler executable (passed as argv[1] by CTest).

#include "rc/backend/d37_backend.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/rcs.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

namespace rcif = rc::format::rcif;

using rc::backend::D37Function;
using rc::backend::D37Global;
using rc::backend::D37Import;
using rc::backend::D37Module;
using rc::format::Bytes;
using rc::format::RcsContainerImage;
using rc::format::RcsImportEntry;
using rc::format::RcsModule;
using rc::format::RcsModuleImage;
using rc::format::RcsModuleSectionId;
using rc::format::RcsSymbolEntry;

const char* const kMultiFeatureSource = R"RC(
struct Pair { int a; int b; }

int add(int a, int b) { return a + b; }
int apply(int(int, int)* f, int a, int b) { return (*f)(a, b); }

int g;
int h = 5;
int[3] ga;
int[3] gb = {1, 2, 3};
int gsum = add(2, 3);
int(int, int) gfn = add;
Pair gp;

int main() {
    int x = 3;
    int y = 0;
    if (x > 1) {
        y = x + 2;
    } else {
        y = 1;
    }
    while (y < 5) {
        y = y + 1;
    }
    ga[1] = y;
    gp.a = x;
    gp.b = ga[1];
    int(int, int) f = add;
    print(gp.a + gp.b + g + h + gsum + f(x, 4) + gb[1] + gfn(1, 2));
    return apply(&add, 3, 4) + gb[0];
}
)RC";

int passed = 0;
int failed = 0;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (condition) {                                                       \
            ++passed;                                                          \
        } else {                                                               \
            ++failed;                                                          \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__ << ": "      \
                      << #condition << '\n';                                   \
        }                                                                      \
    } while (false)

// ---------------------------------------------------------------------------
// Compilation helper
// ---------------------------------------------------------------------------

struct Compiled {
    bool compile_ok = false;
    bool lower_ok = false;
    bool backend_ok = false;
    rc::Program program;
    rc::Diagnostics compile_diagnostics;
    rc::Diagnostics lowering_diagnostics;
    rc::Diagnostics backend_diagnostics;
    rcif::RcifFile file;
    D37Module module;
};

Compiled compile_to_d37(const std::string& source,
                        const rc::HostTable& hosts = rc::defaultHostTable()) {
    Compiled result;
    rc::Compiler compiler(hosts);
    result.compile_ok =
        compiler.compile(source, result.program, result.compile_diagnostics, false);
    if (!result.compile_ok) return result;
    result.lower_ok = rc::lower_to_rcif(result.program, compiler.hosts(), result.file,
                                        result.lowering_diagnostics);
    if (!result.lower_ok) return result;
    result.backend_ok = rc::backend::lower_to_d37(result.file, result.module,
                                                  result.backend_diagnostics);
    return result;
}

void print_compiled_diagnostics(const Compiled& compiled) {
    if (!compiled.compile_ok) {
        std::cerr << "compile diagnostics:\n"
                  << compiled.compile_diagnostics.format("<test>");
    }
    if (!compiled.lower_ok) {
        std::cerr << "lowering diagnostics:\n"
                  << compiled.lowering_diagnostics.format("<test>");
    }
    if (!compiled.backend_ok) {
        std::cerr << "backend diagnostics:\n"
                  << compiled.backend_diagnostics.format("<test>");
    }
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

bool has_diagnostic_code(const rc::Diagnostics& diagnostics, const std::string& code) {
    for (const rc::Diagnostic& entry : diagnostics.entries()) {
        if (entry.code == code) return true;
    }
    return false;
}

bool decode_container(const Bytes& bytes, RcsContainerImage& out,
                      const std::string& label) {
    try {
        out = rc::format::decodeRcsContainer(bytes);
        return true;
    } catch (const std::exception& error) {
        std::cerr << label << ": decodeRcsContainer failed: " << error.what() << '\n';
        return false;
    }
}

bool decode_module(const Bytes& blob, RcsModuleImage& out, const std::string& label) {
    try {
        out = rc::format::decodeRcsModule(blob);
        return true;
    } catch (const std::exception& error) {
        std::cerr << label << ": decodeRcsModule failed: " << error.what() << '\n';
        return false;
    }
}

bool decode_first_module(const RcsContainerImage& image, RcsModuleImage& out,
                         const std::string& label) {
    if (image.modules.size() != 1) {
        std::cerr << label << ": expected exactly one module\n";
        return false;
    }
    return decode_module(image.modules[0].blob, out, label);
}

const Bytes& section_of(const RcsModule& module, RcsModuleSectionId id) {
    return module.sections[rc::format::rcsModuleSectionIndex(id)];
}

const Bytes& section_of(const RcsModuleImage& module, RcsModuleSectionId id) {
    return module.sections[rc::format::rcsModuleSectionIndex(id)];
}

std::uint32_t u32_at(const Bytes& data, std::size_t offset) {
    if (offset > data.size() || data.size() - offset < 4) return 0;
    return static_cast<std::uint32_t>(data[offset]) |
           (static_cast<std::uint32_t>(data[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(data[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(data[offset + 3]) << 24);
}

std::string bytes_to_string(const Bytes& data, std::size_t offset, std::size_t length) {
    if (offset > data.size() || length > data.size() - offset) return {};
    return std::string(reinterpret_cast<const char*>(data.data() + offset), length);
}

std::size_t align12(std::size_t value) {
    return ((value + 11) / 12) * 12;
}

const rcif::Symbol* find_symbol(const D37Module& module, const std::string& name,
                                rcif::SymbolKind kind) {
    for (const rcif::Symbol& symbol : module.symbols.symbols) {
        if (symbol.kind != kind) continue;
        if (symbol.name_ref >= module.strings.entries.size()) continue;
        if (module.strings.entries[static_cast<std::size_t>(symbol.name_ref)] == name) {
            return &symbol;
        }
    }
    return nullptr;
}

bool find_function_index(const D37Module& module, const std::string& name,
                         std::size_t& index) {
    const rcif::Symbol* symbol =
        find_symbol(module, name, rcif::SymbolKind::Function);
    if (symbol == nullptr) return false;
    if (symbol->definition_ref >= module.functions.size()) return false;
    index = static_cast<std::size_t>(symbol->definition_ref);
    return module.functions[index].symbol_id == symbol->symbol_id;
}

const rcif::TypeRecord* find_type_by_kind(const D37Module& module,
                                          rcif::TypeKind kind) {
    for (const rcif::TypeRecord& record : module.types.types) {
        if (record.kind == kind) return &record;
    }
    return nullptr;
}

bool module_has_opcode(const D37Module& module, rc::format::RCSOpcode opcode) {
    for (const D37Function& function : module.functions) {
        for (const rc::format::RCSInstr& instruction : function.code) {
            if (rc::format::rcs_opcode(instruction) ==
                static_cast<std::uint8_t>(opcode)) {
                return true;
            }
        }
    }
    return false;
}

bool same_constant(const rcif::Constant& a, const rcif::Constant& b) {
    if (a.id != b.id || a.kind != b.kind || a.type_ref != b.type_ref) return false;
    switch (a.kind) {
    case rcif::ConstKind::I64:
        return a.i64_value == b.i64_value;
    case rcif::ConstKind::U64:
        return a.u64_value == b.u64_value;
    case rcif::ConstKind::F64: {
        std::uint64_t a_bits = 0;
        std::uint64_t b_bits = 0;
        std::memcpy(&a_bits, &a.f64_value, sizeof(a_bits));
        std::memcpy(&b_bits, &b.f64_value, sizeof(b_bits));
        return a_bits == b_bits;
    }
    case rcif::ConstKind::String:
        return a.string_value == b.string_value;
    case rcif::ConstKind::Bytes:
        return a.bytes_value == b.bytes_value;
    case rcif::ConstKind::TypeRef:
        return a.reference == b.reference;
    case rcif::ConstKind::Null:
        return true;
    }
    return false;
}

bool same_type_item(const rcif::TypeItem& a, const rcif::TypeItem& b) {
    return a.role == b.role && a.flags == b.flags && a.name_ref == b.name_ref &&
           a.type_id == b.type_id && a.visibility == b.visibility &&
           a.default_kind == b.default_kind && a.default_ref == b.default_ref &&
           a.value_bits == b.value_bits && a.param_kind == b.param_kind &&
           a.symbol_id == b.symbol_id && a.signature_ref == b.signature_ref &&
           a.slot == b.slot;
}

bool same_type_record(const rcif::TypeRecord& a, const rcif::TypeRecord& b) {
    if (a.type_id != b.type_id || a.kind != b.kind || a.flags != b.flags ||
        a.name_ref != b.name_ref || a.base_type_id != b.base_type_id ||
        a.array_bounds != b.array_bounds || a.type_param_index != b.type_param_index ||
        a.items.size() != b.items.size()) {
        return false;
    }
    for (std::size_t index = 0; index < a.items.size(); ++index) {
        if (!same_type_item(a.items[index], b.items[index])) return false;
    }
    return true;
}

bool same_type_table(const rcif::TypeTable& a, const rcif::TypeTable& b) {
    if (a.types.size() != b.types.size()) return false;
    for (std::size_t index = 0; index < a.types.size(); ++index) {
        if (!same_type_record(a.types[index], b.types[index])) return false;
    }
    return true;
}

bool same_global(const rcif::Global& a, const D37Global& b) {
    return a.global_id == b.global_id && a.symbol_id == b.symbol_id &&
           a.type_id == b.type_id && a.init_kind == b.init_kind &&
           a.init_ref == b.init_ref && a.flags == b.flags;
}

bool module_is_reset(const RcsModule& module) {
    if (module.target_id != 0 || module.module_id != 0 || module.flags != 0 ||
        module.init_rank != 0 || module.isa_version != rc::format::kRcsIsaVersion) {
        return false;
    }
    for (std::uint16_t flags : module.section_flags) {
        if (flags != 0) return false;
    }
    for (const Bytes& section : module.sections) {
        if (!section.empty()) return false;
    }
    return true;
}

// Compare the decoded module's nine section payloads with the emitted RcsModule.
bool decoded_sections_match(const RcsModuleImage& image, const RcsModule& module) {
    if (image.sections.size() != module.sections.size()) return false;
    for (std::size_t index = 0; index < image.sections.size(); ++index) {
        if (image.sections[index] != module.sections[index]) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Header, target, manifest, module counts and checksums
// ---------------------------------------------------------------------------

void test_container_and_module_headers(const D37Module& module) {
    RcsModule emitted;
    rc::Diagnostics module_diagnostics;
    const bool module_emitted =
        rc::backend::emit_rcs_module(module, emitted, module_diagnostics);
    CHECK(module_emitted);
    CHECK(!module_diagnostics.has_errors());
    if (!module_emitted) return;

    CHECK(emitted.target_id == rc::backend::kRcsEmitterTargetId);
    CHECK(emitted.module_id == rc::backend::kRcsEmitterModuleId);
    CHECK(emitted.init_rank == rc::backend::kRcsEmitterInitRank);
    CHECK(emitted.isa_version == rc::format::kRcsIsaVersion);
    CHECK(emitted.flags == 0);
    for (std::uint16_t flags : emitted.section_flags) CHECK(flags == 0);
    CHECK(!section_of(emitted, RcsModuleSectionId::Code).empty());
    CHECK(!section_of(emitted, RcsModuleSectionId::Const).empty());
    CHECK(!section_of(emitted, RcsModuleSectionId::Types).empty());
    CHECK(!section_of(emitted, RcsModuleSectionId::Globals).empty());
    CHECK(!section_of(emitted, RcsModuleSectionId::Names).empty());
    CHECK(!section_of(emitted, RcsModuleSectionId::Symbols).empty());
    CHECK(!section_of(emitted, RcsModuleSectionId::Imports).empty());
    CHECK(section_of(emitted, RcsModuleSectionId::Relocs).empty());
    CHECK(section_of(emitted, RcsModuleSectionId::Debug).empty());

    Bytes container;
    rc::Diagnostics container_diagnostics;
    const bool container_emitted =
        rc::backend::emit_rcs_container(module, container, container_diagnostics);
    CHECK(container_emitted);
    CHECK(!container_diagnostics.has_errors());
    if (!container_emitted) return;
    CHECK(!container.empty());

    RcsContainerImage image;
    const bool container_decoded = decode_container(container, image, "container");
    CHECK(container_decoded);
    if (!container_decoded) return;

    CHECK(image.header.magic == rc::format::kRcsMagic);
    CHECK(image.header.format_version == rc::format::kRcsFormatVersion);
    CHECK(image.header.kind == rc::format::kRcsKind);
    CHECK(image.header.abi_major == rc::backend::kRcsEmitterAbiMajor);
    CHECK(image.header.abi_minor == rc::backend::kRcsEmitterAbiMinor);
    CHECK(image.header.flags == 0);
    CHECK(image.header.header_size == rc::format::kRcsHeaderSize);
    CHECK(image.header.section_count == rc::format::kRcsSectionCount);
    CHECK(image.header.reserved == 0);
    CHECK(image.header.file_size == container.size());
    CHECK(image.header.compiler_version == rc::backend::kRcsEmitterCompilerVersion);
    CHECK(image.header.isa_version == rc::format::kRcsIsaVersion);
    CHECK(image.header.reserved3 == 0);
    const std::array<std::uint8_t, 16> zero_fingerprint{};
    CHECK(image.header.fingerprint == zero_fingerprint);

    CHECK(image.section_table.size() == rc::format::kRcsSectionCount);
    for (std::size_t index = 0; index < image.section_table.size(); ++index) {
        CHECK(image.section_table[index].id == index + 1);
    }
    CHECK(image.section_table[rc::format::rcsSectionIndex(rc::format::RcsSectionId::Modules)].size != 0);
    CHECK(image.section_table[rc::format::rcsSectionIndex(rc::format::RcsSectionId::Manifest)].size ==
          rc::format::kRcsManifestSize);
    CHECK(image.section_table[rc::format::rcsSectionIndex(rc::format::RcsSectionId::Targets)].size ==
          4 + rc::format::kRcsTargetEntrySize);
    CHECK(image.section_table[rc::format::rcsSectionIndex(rc::format::RcsSectionId::ExtInfo)].size == 0);
    CHECK(image.section_table[rc::format::rcsSectionIndex(rc::format::RcsSectionId::Embed)].size == 0);
    CHECK(image.section_table[rc::format::rcsSectionIndex(rc::format::RcsSectionId::Debug)].size == 0);

    // Every container section hash is FNV-1a-64 of the stored payload.  The
    // decoder already checked this; re-check the MODULES and header-derived
    // values so the test also pins the format crate's documented convention.
    for (std::size_t index = 0; index < image.section_table.size(); ++index) {
        const rc::format::RcsSectionEntry& entry = image.section_table[index];
        if (entry.offset > container.size() ||
            entry.size > container.size() - entry.offset) {
            CHECK(false);
            continue;
        }
        CHECK(entry.hash == rc::format::fnv1a64(
                                container.data() + entry.offset,
                                static_cast<std::size_t>(entry.size)));
    }

    CHECK(image.manifest.manifest_version == 1);
    CHECK(image.manifest.link_flags == 0);
    CHECK(image.manifest.dependencies.empty());

    CHECK(image.targets.size() == 1);
    if (image.targets.size() == 1) {
        const rc::format::RcsTargetEntry& target = image.targets[0];
        CHECK(target.target_id == rc::backend::kRcsEmitterTargetId);
        CHECK(target.pointer_size == rc::backend::kRcsEmitterPointerSize);
        CHECK(target.os == 0);
        CHECK(target.arch == 0);
        CHECK(target.abi == 0);
        CHECK(target.feature_bits == 0);
        CHECK(target.reserved == 0);
    }

    CHECK(image.extinfo.empty());
    CHECK(image.embed.empty());
    CHECK(image.debug.empty());

    CHECK(image.modules.size() == 1);
    if (image.modules.size() != 1) return;
    const rc::format::RcsModuleEntry& entry = image.modules[0].entry;
    CHECK(entry.module_id == rc::backend::kRcsEmitterModuleId);
    CHECK(entry.target_id == rc::backend::kRcsEmitterTargetId);
    CHECK(entry.codec == rc::format::kRcsCodecNone);
    CHECK(entry.offset % 8 == 0);
    CHECK(entry.stored_size == image.modules[0].blob.size());
    CHECK(entry.raw_size == entry.stored_size);
    CHECK(entry.symbol_count == module.symbols.symbols.size());
    CHECK(entry.reloc_count == 0);
    CHECK(entry.init_rank == rc::backend::kRcsEmitterInitRank);
    CHECK(entry.flags == 0);
    CHECK(entry.offset + entry.stored_size <=
          image.section_table[rc::format::rcsSectionIndex(rc::format::RcsSectionId::Modules)].size);

    RcsModuleImage module_image;
    const bool module_decoded =
        decode_module(image.modules[0].blob, module_image, "module");
    CHECK(module_decoded);
    if (!module_decoded) return;

    CHECK(module_image.header.magic == rc::format::kRcsModuleMagic);
    CHECK(module_image.header.format_version == rc::format::kRcsModuleFormatVersion);
    CHECK(module_image.header.target_id == rc::backend::kRcsEmitterTargetId);
    CHECK(module_image.header.module_id == rc::backend::kRcsEmitterModuleId);
    CHECK(module_image.header.flags == 0);
    CHECK(module_image.header.section_count == rc::format::kRcsModuleSectionCount);
    CHECK(module_image.header.header_size == rc::format::kRcsModuleHeaderSize);
    CHECK(module_image.header.module_size == image.modules[0].blob.size());
    CHECK(module_image.header.init_rank == rc::backend::kRcsEmitterInitRank);
    CHECK(module_image.header.symbol_count == entry.symbol_count);
    CHECK(module_image.header.reloc_count == 0);
    CHECK(module_image.header.checksum == entry.checksum);
    CHECK(module_image.header.isa_version == image.header.isa_version);
    CHECK(module_image.header.isa_version == rc::format::kRcsIsaVersion);
    CHECK(module_image.header.reserved2 == 0);

    CHECK(module_image.section_table.size() == rc::format::kRcsModuleSectionCount);
    for (std::size_t index = 0; index < module_image.section_table.size(); ++index) {
        CHECK(module_image.section_table[index].id == index + 1);
    }
    CHECK(decoded_sections_match(module_image, emitted));

    try {
        CHECK(rc::format::encodeRcsModule(emitted) == image.modules[0].blob);
    } catch (const std::exception& error) {
        std::cerr << "re-encoding the emitted module failed: " << error.what() << '\n';
        CHECK(false);
    }

    CHECK(module_image.section_table[rc::format::rcsModuleSectionIndex(
              RcsModuleSectionId::Relocs)]
              .size == 0);
    CHECK(module_image.section_table[rc::format::rcsModuleSectionIndex(
              RcsModuleSectionId::Debug)]
              .size == 0);
    CHECK(section_of(module_image, RcsModuleSectionId::Relocs).empty());
    CHECK(section_of(module_image, RcsModuleSectionId::Debug).empty());
    CHECK(section_of(module_image, RcsModuleSectionId::Code) ==
          section_of(emitted, RcsModuleSectionId::Code));
}

// ---------------------------------------------------------------------------
// CODE payload layout
// ---------------------------------------------------------------------------

void test_code_section(const D37Module& module) {
    RcsModule emitted;
    rc::Diagnostics diagnostics;
    const bool emitted_ok = rc::backend::emit_rcs_module(module, emitted, diagnostics);
    CHECK(emitted_ok);
    CHECK(!diagnostics.has_errors());
    if (!emitted_ok) return;

    const Bytes& code = section_of(emitted, RcsModuleSectionId::Code);
    CHECK(code.size() >= rc::backend::kRcsCodeHeaderSize);
    if (code.size() < rc::backend::kRcsCodeHeaderSize) return;
    CHECK(u32_at(code, 0) == rc::backend::kRcsCodeSectionVersion);
    CHECK(u32_at(code, 4) == module.functions.size());

    const std::size_t count = module.functions.size();
    const std::size_t table_end =
        rc::backend::kRcsCodeHeaderSize + count * rc::backend::kRcsCodeFunctionTableEntrySize;
    const std::size_t headers_end =
        table_end + count * rc::backend::kRcsCodeFunctionHeaderSize;
    std::size_t expected_code_cursor = align12(headers_end);
    CHECK(expected_code_cursor % 12 == 0);

    std::size_t hidden_functions = 0;
    for (std::size_t index = 0; index < count; ++index) {
        const D37Function& function = module.functions[index];
        if (function.symbol_id == 0) ++hidden_functions;

        const std::size_t table_offset =
            rc::backend::kRcsCodeFunctionTableOffset +
            index * rc::backend::kRcsCodeFunctionTableEntrySize;
        CHECK(u32_at(code, table_offset + rc::backend::kRcsFunctionTableFuncIdOffset) ==
              function.func_id);
        const std::uint32_t header_offset =
            u32_at(code, table_offset + rc::backend::kRcsFunctionTableHeaderOffset);
        const std::uint32_t code_offset =
            u32_at(code, table_offset + rc::backend::kRcsFunctionTableCodeOffset);
        const std::uint32_t instruction_count =
            u32_at(code, table_offset +
                            rc::backend::kRcsFunctionTableInstructionCountOffset);
        CHECK(header_offset == table_end + index * rc::backend::kRcsCodeFunctionHeaderSize);
        CHECK(instruction_count == function.code.size());
        CHECK(code_offset % 12 == 0);
        CHECK(code_offset == expected_code_cursor);

        CHECK(static_cast<std::size_t>(header_offset) +
                  rc::backend::kRcsCodeFunctionHeaderSize <=
              code.size());
        if (static_cast<std::size_t>(header_offset) +
                rc::backend::kRcsCodeFunctionHeaderSize >
            code.size()) {
            continue;
        }
        const std::size_t h = header_offset;
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderFuncIdOffset) ==
              function.func_id);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderSymbolIdOffset) ==
              function.symbol_id);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderReturnTypeIdOffset) ==
              function.return_type_id);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderParameterCountOffset) ==
              function.parameter_count);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderMaxLocalsOffset) ==
              function.max_locals);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderMaxStackOffset) ==
              function.max_stack);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderTargetIdOffset) ==
              function.target_id);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderInstructionCountOffset) ==
              instruction_count);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderCodeOffsetOffset) ==
              code_offset);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderExceptionCountOffset) == 0);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderFlagsOffset) == 0);
        CHECK(u32_at(code, h + rc::backend::kRcsFunctionHeaderReservedOffset) == 0);

        const Bytes expected_stream = rc::format::rcs_encode_stream(function.code);
        CHECK(expected_stream.size() ==
              function.code.size() * rc::format::kRcsInstrSize);
        if (static_cast<std::size_t>(code_offset) + expected_stream.size() > code.size()) {
            CHECK(false);
            continue;
        }
        CHECK(std::equal(expected_stream.begin(), expected_stream.end(),
                         code.begin() + code_offset));

        std::vector<rc::format::RCSInstr> decoded_stream;
        std::string detail;
        const bool stream_decoded = rc::format::rcs_decode_stream(
            code.data() + code_offset, expected_stream.size(), decoded_stream, &detail);
        CHECK(stream_decoded);
        if (stream_decoded) {
            CHECK(decoded_stream.size() == function.code.size());
            if (decoded_stream.size() == function.code.size()) {
                for (std::size_t instruction = 0; instruction < function.code.size();
                     ++instruction) {
                    CHECK(decoded_stream[instruction].op ==
                          function.code[instruction].op);
                    CHECK(decoded_stream[instruction].a ==
                          function.code[instruction].a);
                    CHECK(decoded_stream[instruction].b ==
                          function.code[instruction].b);
                }
            }
        }
        expected_code_cursor += expected_stream.size();
    }
    CHECK(expected_code_cursor == code.size());
    CHECK(hidden_functions == 1);
}

// ---------------------------------------------------------------------------
// NAMES and SYMBOLS
// ---------------------------------------------------------------------------

void test_symbols_and_names(const D37Module& module) {
    RcsModule emitted;
    rc::Diagnostics diagnostics;
    const bool emitted_ok = rc::backend::emit_rcs_module(module, emitted, diagnostics);
    CHECK(emitted_ok);
    CHECK(!diagnostics.has_errors());
    if (!emitted_ok) return;

    const Bytes& names = section_of(emitted, RcsModuleSectionId::Names);
    const Bytes& symbols_payload = section_of(emitted, RcsModuleSectionId::Symbols);
    const std::size_t symbol_count = module.symbols.symbols.size();

    // The NAMES pool starts with every D17 string in index order.
    Bytes expected_prefix;
    std::vector<std::size_t> string_offsets(module.strings.entries.size(), 0);
    for (std::size_t index = 0; index < module.strings.entries.size(); ++index) {
        string_offsets[index] = expected_prefix.size();
        const std::string& value = module.strings.entries[index];
        expected_prefix.insert(expected_prefix.end(),
                               reinterpret_cast<const std::uint8_t*>(value.data()),
                               reinterpret_cast<const std::uint8_t*>(value.data()) +
                                   value.size());
    }
    CHECK(names.size() >= expected_prefix.size());
    if (names.size() < expected_prefix.size()) return;
    CHECK(std::equal(expected_prefix.begin(), expected_prefix.end(), names.begin()));
    for (std::size_t index = 0; index < module.strings.entries.size(); ++index) {
        const std::string& value = module.strings.entries[index];
        CHECK(bytes_to_string(names, string_offsets[index], value.size()) == value);
    }

    CHECK(symbols_payload.size() ==
          symbol_count * rc::format::kRcsSymbolEntrySize);
    std::vector<RcsSymbolEntry> symbols;
    try {
        symbols = rc::format::decodeRcsSymbolTable(symbols_payload, symbol_count,
                                                   names.size());
    } catch (const std::exception& error) {
        std::cerr << "decodeRcsSymbolTable failed: " << error.what() << '\n';
        CHECK(false);
        return;
    }
    CHECK(symbols.size() == symbol_count);

    std::size_t hidden_function_index = module.functions.size();
    for (std::size_t index = 0; index < module.functions.size(); ++index) {
        if (module.functions[index].symbol_id == 0) {
            hidden_function_index = index;
            break;
        }
    }
    CHECK(hidden_function_index < module.functions.size());

    for (std::size_t index = 0; index < symbol_count; ++index) {
        const rcif::Symbol& source = module.symbols.symbols[index];
        const RcsSymbolEntry& entry = symbols[index];
        CHECK(source.symbol_id != 0);
        CHECK(source.name_ref < module.strings.entries.size());
        if (source.name_ref < module.strings.entries.size()) {
            const std::string& expected_name =
                module.strings.entries[static_cast<std::size_t>(source.name_ref)];
            CHECK(entry.name_off == string_offsets[source.name_ref]);
            CHECK(entry.name_len == expected_name.size());
            CHECK(bytes_to_string(names, entry.name_off, entry.name_len) == expected_name);
        }
        CHECK(entry.type_id == static_cast<std::uint32_t>(source.signature_ref));
        CHECK(entry.flags == source.flags);
        const rc::format::RcsSymbolBinding expected_binding =
            (source.flags & rcif::kSymbolFlagExported) != 0
                ? rc::format::RcsSymbolBinding::Global
                : rc::format::RcsSymbolBinding::Local;
        CHECK(entry.binding == expected_binding);
        switch (source.kind) {
        case rcif::SymbolKind::Function:
            CHECK(entry.kind == rc::format::RcsSymbolKind::Func);
            CHECK(entry.def_section ==
                  static_cast<std::uint32_t>(RcsModuleSectionId::Code));
            CHECK(source.definition_ref < module.functions.size());
            if (source.definition_ref >= module.functions.size()) break;
            {
                const std::size_t table_end =
                    rc::backend::kRcsCodeHeaderSize +
                    module.functions.size() *
                        rc::backend::kRcsCodeFunctionTableEntrySize;
                CHECK(entry.def_offset ==
                      table_end + source.definition_ref *
                                      rc::backend::kRcsCodeFunctionHeaderSize);
                CHECK(module.functions[static_cast<std::size_t>(source.definition_ref)]
                          .symbol_id == source.symbol_id);
            }
            break;
        case rcif::SymbolKind::Global:
            CHECK(entry.kind == rc::format::RcsSymbolKind::Global);
            CHECK(entry.def_section ==
                  static_cast<std::uint32_t>(RcsModuleSectionId::Globals));
            CHECK(entry.def_offset == 0);
            CHECK(source.definition_ref < module.globals.size());
            if (source.definition_ref < module.globals.size()) {
                CHECK(module.globals[static_cast<std::size_t>(source.definition_ref)]
                          .symbol_id == source.symbol_id);
            }
            break;
        default:
            CHECK(false);
            break;
        }
    }

    // Hidden init function: represented in CODE but never in SYMBOLS.
    for (const rcif::Symbol& source : module.symbols.symbols) {
        CHECK(source.symbol_id != 0);
    }
    if (hidden_function_index < module.functions.size()) {
        const std::size_t table_end =
            rc::backend::kRcsCodeHeaderSize +
            module.functions.size() * rc::backend::kRcsCodeFunctionTableEntrySize;
        const std::uint32_t hidden_header =
            static_cast<std::uint32_t>(table_end +
                                       hidden_function_index *
                                           rc::backend::kRcsCodeFunctionHeaderSize);
        bool hidden_has_symbol = false;
        for (const RcsSymbolEntry& entry : symbols) {
            if (entry.def_section == static_cast<std::uint32_t>(RcsModuleSectionId::Code) &&
                entry.def_offset == hidden_header) {
                hidden_has_symbol = true;
            }
        }
        CHECK(!hidden_has_symbol);
        CHECK(module.functions[hidden_function_index].symbol_id == 0);
    }
}

// ---------------------------------------------------------------------------
// IMPORTS
// ---------------------------------------------------------------------------

std::string qualified_import_name(const D37Module& module, const D37Import& import) {
    if (import.name_ref >= module.strings.entries.size() ||
        import.provider_ref >= module.strings.entries.size()) {
        return {};
    }
    const std::string& name =
        module.strings.entries[static_cast<std::size_t>(import.name_ref)];
    const std::string& provider =
        module.strings.entries[static_cast<std::size_t>(import.provider_ref)];
    if (provider.empty()) return name;
    return provider + "::" + name;
}

void test_imports(const D37Module& module) {
    RcsModule emitted;
    rc::Diagnostics diagnostics;
    const bool emitted_ok = rc::backend::emit_rcs_module(module, emitted, diagnostics);
    CHECK(emitted_ok);
    CHECK(!diagnostics.has_errors());
    if (!emitted_ok) return;

    const Bytes& names = section_of(emitted, RcsModuleSectionId::Names);
    const Bytes& payload = section_of(emitted, RcsModuleSectionId::Imports);
    CHECK(payload.size() == module.imports.size() * rc::format::kRcsImportEntrySize);
    std::vector<RcsImportEntry> imports;
    try {
        imports = rc::format::decodeRcsImportTable(payload, names.size());
    } catch (const std::exception& error) {
        std::cerr << "decodeRcsImportTable failed: " << error.what() << '\n';
        CHECK(false);
        return;
    }
    CHECK(imports.size() == module.imports.size());
    CHECK(module.imports.size() == 1);

    std::size_t prefix_total = 0;
    for (const std::string& value : module.strings.entries) {
        prefix_total += value.size();
    }

    for (std::size_t index = 0; index < imports.size(); ++index) {
        const D37Import& source = module.imports[index];
        const RcsImportEntry& entry = imports[index];
        CHECK(entry.kind == rc::format::RcsImportKind::Func);
        CHECK(entry.flags == source.flags);
        CHECK(entry.expected_type == static_cast<std::uint32_t>(source.signature_ref));
        const std::string expected_name = qualified_import_name(module, source);
        CHECK(!expected_name.empty());
        CHECK(bytes_to_string(names, entry.name_off, entry.name_len) == expected_name);
        CHECK(entry.name_off <= names.size() &&
              entry.name_len <= names.size() - entry.name_off);
        const rcif::TypeRecord* signature = module.types.find(source.signature_ref);
        CHECK(signature != nullptr);
        if (signature != nullptr) CHECK(signature->kind == rcif::TypeKind::Function);
        bool present_in_d17_strings = false;
        for (const std::string& value : module.strings.entries) {
            if (value == expected_name) present_in_d17_strings = true;
        }
        if (!present_in_d17_strings) CHECK(entry.name_off == prefix_total);
    }

    if (imports.size() == 1) {
        CHECK(bytes_to_string(names, imports[0].name_off, imports[0].name_len) ==
              "host::print");
    }
}

void test_multiple_import_order() {
    rc::HostTable hosts = rc::defaultHostTable();
    hosts.push_back(rc::HostFunction{
        "combine", rc::makeScalar(rc::TypeKind::Int),
        {rc::makeScalar(rc::TypeKind::Int), rc::makeScalar(rc::TypeKind::Int)}});
    Compiled compiled = compile_to_d37(
        "int main() { print(1); print(2); return combine(3, 4); }\n", hosts);
    CHECK(compiled.compile_ok);
    CHECK(compiled.lower_ok);
    CHECK(compiled.backend_ok);
    if (!compiled.backend_ok) {
        print_compiled_diagnostics(compiled);
        return;
    }
    CHECK(compiled.module.imports.size() == 2);

    RcsModule emitted;
    rc::Diagnostics diagnostics;
    const bool emitted_ok =
        rc::backend::emit_rcs_module(compiled.module, emitted, diagnostics);
    CHECK(emitted_ok);
    CHECK(!diagnostics.has_errors());
    if (!emitted_ok) return;

    const Bytes& names = section_of(emitted, RcsModuleSectionId::Names);
    const Bytes& payload = section_of(emitted, RcsModuleSectionId::Imports);
    std::vector<RcsImportEntry> imports;
    try {
        imports = rc::format::decodeRcsImportTable(payload, names.size());
    } catch (const std::exception& error) {
        std::cerr << "decodeRcsImportTable (multi) failed: " << error.what() << '\n';
        CHECK(false);
        return;
    }
    CHECK(imports.size() == 2);
    if (imports.size() != 2) return;
    CHECK(bytes_to_string(names, imports[0].name_off, imports[0].name_len) ==
          "host::print");
    CHECK(bytes_to_string(names, imports[1].name_off, imports[1].name_len) ==
          "host::combine");
    for (std::size_t index = 0; index < imports.size(); ++index) {
        CHECK(imports[index].kind == rc::format::RcsImportKind::Func);
        CHECK(imports[index].expected_type ==
              static_cast<std::uint32_t>(compiled.module.imports[index].signature_ref));
    }

    const std::string pool(reinterpret_cast<const char*>(names.data()), names.size());
    std::size_t print_occurrences = 0;
    for (std::size_t position = pool.find("host::print");
         position != std::string::npos;
         position = pool.find("host::print", position + 1)) {
        ++print_occurrences;
    }
    std::size_t combine_occurrences = 0;
    for (std::size_t position = pool.find("host::combine");
         position != std::string::npos;
         position = pool.find("host::combine", position + 1)) {
        ++combine_occurrences;
    }
    CHECK(print_occurrences == 1);
    CHECK(combine_occurrences == 1);
}

// ---------------------------------------------------------------------------
// CONST / TYPES / GLOBALS
// ---------------------------------------------------------------------------

void test_const_types_globals(const D37Module& module) {
    RcsModule emitted;
    rc::Diagnostics diagnostics;
    const bool emitted_ok = rc::backend::emit_rcs_module(module, emitted, diagnostics);
    CHECK(emitted_ok);
    CHECK(!diagnostics.has_errors());
    if (!emitted_ok) return;

    const Bytes& const_payload = section_of(emitted, RcsModuleSectionId::Const);
    const Bytes& types_payload = section_of(emitted, RcsModuleSectionId::Types);
    const Bytes& globals_payload = section_of(emitted, RcsModuleSectionId::Globals);

    rcif::ConstPool constants;
    rcif::TypeTable types;
    rcif::GlobalTable globals;
    try {
        constants = rcif::decode_consts(const_payload);
        types = rcif::decode_types(types_payload);
        globals = rcif::decode_globals(globals_payload);
    } catch (const std::exception& error) {
        std::cerr << "RCIF1 metadata decode failed: " << error.what() << '\n';
        CHECK(false);
        return;
    }

    CHECK(constants.constants.size() == module.constants.size());
    CHECK(constants.constants.size() > 0);
    for (std::size_t index = 0;
         index < constants.constants.size() && index < module.constants.size();
         ++index) {
        CHECK(same_constant(constants.constants[index], module.constants[index]));
    }

    CHECK(same_type_table(types, module.types));
    CHECK(!module.types.types.empty());

    CHECK(globals.globals.size() == module.globals.size());
    CHECK(globals.globals.size() > 0);
    bool saw_zero = false;
    bool saw_const = false;
    bool saw_function = false;
    for (std::size_t index = 0; index < globals.globals.size(); ++index) {
        const rcif::Global& decoded = globals.globals[index];
        const D37Global& source = module.globals[index];
        CHECK(same_global(decoded, source));
        CHECK(source.index == index);
        switch (source.init_kind) {
        case rcif::GlobalInitKind::Zero:
            saw_zero = true;
            CHECK(source.init_ref == 0);
            break;
        case rcif::GlobalInitKind::Const:
            saw_const = true;
            CHECK(source.init_ref < module.constants.size());
            break;
        case rcif::GlobalInitKind::Function:
            saw_function = true;
            CHECK(source.init_ref < module.functions.size());
            break;
        }
    }
    CHECK(saw_zero);
    CHECK(saw_const);
    CHECK(saw_function);

    // The reused D17 encoders are deterministic on the decoded tables.
    CHECK(rcif::encode_consts(constants) == const_payload);
    CHECK(rcif::encode_types(types) == types_payload);
    CHECK(rcif::encode_globals(globals) == globals_payload);
}

// ---------------------------------------------------------------------------
// Empty sections, deterministic output, mutation sensitivity
// ---------------------------------------------------------------------------

void test_empty_sections(const D37Module& module) {
    RcsModule emitted;
    rc::Diagnostics diagnostics;
    const bool emitted_ok = rc::backend::emit_rcs_module(module, emitted, diagnostics);
    CHECK(emitted_ok);
    CHECK(!diagnostics.has_errors());
    if (!emitted_ok) return;
    CHECK(section_of(emitted, RcsModuleSectionId::Relocs).empty());
    CHECK(section_of(emitted, RcsModuleSectionId::Debug).empty());

    Bytes container;
    rc::Diagnostics container_diagnostics;
    const bool container_emitted =
        rc::backend::emit_rcs_container(module, container, container_diagnostics);
    CHECK(container_emitted);
    CHECK(!container_diagnostics.has_errors());
    if (!container_emitted) return;
    RcsContainerImage image;
    const bool container_decoded =
        decode_container(container, image, "empty-sections container");
    CHECK(container_decoded);
    if (!container_decoded) return;
    RcsModuleImage module_image;
    const bool module_decoded =
        decode_first_module(image, module_image, "empty-sections module");
    CHECK(module_decoded);
    if (!module_decoded) return;

    CHECK(module_image.header.reloc_count == 0);
    CHECK(module_image.section_table[rc::format::rcsModuleSectionIndex(
              RcsModuleSectionId::Relocs)]
              .size == 0);
    CHECK(module_image.section_table[rc::format::rcsModuleSectionIndex(
              RcsModuleSectionId::Debug)]
              .size == 0);
    CHECK(section_of(module_image, RcsModuleSectionId::Relocs).empty());
    CHECK(section_of(module_image, RcsModuleSectionId::Debug).empty());
    CHECK(image.debug.empty());
    CHECK(image.embed.empty());
    CHECK(image.extinfo.empty());
    CHECK(image.section_table[rc::format::rcsSectionIndex(
              rc::format::RcsSectionId::Debug)]
              .size == 0);
}

void test_determinism_and_mutations(const D37Module& module) {
    RcsModule first;
    RcsModule second;
    rc::Diagnostics first_diagnostics;
    rc::Diagnostics second_diagnostics;
    const bool first_ok =
        rc::backend::emit_rcs_module(module, first, first_diagnostics);
    const bool second_ok =
        rc::backend::emit_rcs_module(module, second, second_diagnostics);
    CHECK(first_ok);
    CHECK(second_ok);
    CHECK(!first_diagnostics.has_errors());
    CHECK(!second_diagnostics.has_errors());
    if (!first_ok || !second_ok) return;
    CHECK(first.target_id == second.target_id);
    CHECK(first.module_id == second.module_id);
    CHECK(first.flags == second.flags);
    CHECK(first.init_rank == second.init_rank);
    CHECK(first.isa_version == second.isa_version);
    CHECK(first.section_flags == second.section_flags);
    CHECK(first.sections.size() == second.sections.size());
    for (std::size_t index = 0; index < first.sections.size(); ++index) {
        CHECK(first.sections[index] == second.sections[index]);
    }

    Bytes first_container;
    Bytes second_container;
    rc::Diagnostics first_container_diagnostics;
    rc::Diagnostics second_container_diagnostics;
    const bool first_container_ok = rc::backend::emit_rcs_container(
        module, first_container, first_container_diagnostics);
    const bool second_container_ok = rc::backend::emit_rcs_container(
        module, second_container, second_container_diagnostics);
    CHECK(first_container_ok);
    CHECK(second_container_ok);
    CHECK(!first_container_diagnostics.has_errors());
    CHECK(!second_container_diagnostics.has_errors());
    if (!first_container_ok || !second_container_ok) return;
    CHECK(first_container == second_container);

    RcsContainerImage base_image;
    const bool base_decoded =
        decode_container(first_container, base_image, "determinism base");
    CHECK(base_decoded);
    if (!base_decoded) return;
    RcsModuleImage base_module_image;
    const bool base_module_decoded =
        decode_first_module(base_image, base_module_image, "determinism base module");
    CHECK(base_module_decoded);
    if (!base_module_decoded) return;

    // Mutate instruction bytes: CODE hash, module checksum and the container
    // MODULES hash/module-entry checksum must all change.
    D37Module code_mutated = module;
    bool code_changed = false;
    for (D37Function& function : code_mutated.functions) {
        if (!function.code.empty()) {
            function.code[0].a ^= 0x01020304u;
            code_changed = true;
            break;
        }
    }
    CHECK(code_changed);
    Bytes code_container;
    rc::Diagnostics code_diagnostics;
    const bool code_container_ok =
        rc::backend::emit_rcs_container(code_mutated, code_container, code_diagnostics);
    CHECK(code_container_ok);
    CHECK(!code_diagnostics.has_errors());
    if (code_container_ok) {
        RcsContainerImage code_image;
        const bool code_decoded =
            decode_container(code_container, code_image, "code-mutated container");
        CHECK(code_decoded);
        if (code_decoded) {
            RcsModuleImage code_module_image;
            const bool code_module_decoded = decode_first_module(
                code_image, code_module_image, "code-mutated module");
            CHECK(code_module_decoded);
            if (code_module_decoded) {
                const std::size_t code_index =
                    rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Code);
                CHECK(base_module_image.section_table[code_index].hash !=
                      code_module_image.section_table[code_index].hash);
                CHECK(base_module_image.header.checksum !=
                      code_module_image.header.checksum);
                CHECK(base_module_image.sections[code_index] !=
                      code_module_image.sections[code_index]);
            }
            const std::size_t modules_index =
                rc::format::rcsSectionIndex(rc::format::RcsSectionId::Modules);
            CHECK(base_image.section_table[modules_index].hash !=
                  code_image.section_table[modules_index].hash);
            CHECK(base_image.modules[0].entry.checksum !=
                  code_image.modules[0].entry.checksum);
        }
    }

    // Add an unreferenced D17 string: NAMES changes, CODE does not, and the
    // module checksum / container MODULES hash follow.
    D37Module names_mutated = module;
    names_mutated.strings.add("rcs_emitter_extra_name");
    Bytes names_container;
    rc::Diagnostics names_diagnostics;
    const bool names_container_ok = rc::backend::emit_rcs_container(
        names_mutated, names_container, names_diagnostics);
    CHECK(names_container_ok);
    CHECK(!names_diagnostics.has_errors());
    if (names_container_ok) {
        RcsContainerImage names_image;
        const bool names_decoded =
            decode_container(names_container, names_image, "names-mutated container");
        CHECK(names_decoded);
        if (names_decoded) {
            RcsModuleImage names_module_image;
            const bool names_module_decoded = decode_first_module(
                names_image, names_module_image, "names-mutated module");
            CHECK(names_module_decoded);
            if (names_module_decoded) {
                const std::size_t names_index =
                    rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Names);
                const std::size_t code_index =
                    rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Code);
                CHECK(base_module_image.section_table[names_index].hash !=
                      names_module_image.section_table[names_index].hash);
                CHECK(base_module_image.section_table[code_index].hash ==
                      names_module_image.section_table[code_index].hash);
                CHECK(base_module_image.header.checksum !=
                      names_module_image.header.checksum);
            }
            const std::size_t modules_index =
                rc::format::rcsSectionIndex(rc::format::RcsSectionId::Modules);
            CHECK(base_image.section_table[modules_index].hash !=
                  names_image.section_table[modules_index].hash);
            CHECK(base_image.modules[0].entry.checksum !=
                  names_image.modules[0].entry.checksum);
        }
    }
}

// ---------------------------------------------------------------------------
// Type / Constant symbols and exported binding
// ---------------------------------------------------------------------------

void test_type_and_const_symbol_mapping(const D37Module& module) {
    D37Module extended = module;
    const rcif::TypeRecord* pair = find_type_by_kind(extended, rcif::TypeKind::Struct);
    CHECK(pair != nullptr);
    CHECK(!extended.constants.empty());
    if (pair == nullptr || extended.constants.empty()) return;

    std::uint64_t next_symbol_id = 1;
    for (const rcif::Symbol& symbol : extended.symbols.symbols) {
        next_symbol_id = std::max(next_symbol_id, symbol.symbol_id + 1);
    }

    const std::size_t original_symbols = extended.symbols.symbols.size();
    rcif::Symbol type_symbol;
    type_symbol.symbol_id = next_symbol_id++;
    type_symbol.name_ref = pair->name_ref;
    type_symbol.kind = rcif::SymbolKind::Type;
    type_symbol.flags = 0;
    type_symbol.signature_ref = pair->type_id;
    type_symbol.definition_ref = 0;
    extended.symbols.add(type_symbol);

    const std::uint32_t constant_name_index =
        extended.strings.add("rcs_emitter_const_symbol");
    rcif::Symbol const_symbol;
    const_symbol.symbol_id = next_symbol_id++;
    const_symbol.name_ref = constant_name_index;
    const_symbol.kind = rcif::SymbolKind::Constant;
    const_symbol.flags = 0;
    const_symbol.signature_ref = extended.constants[0].type_ref;
    const_symbol.definition_ref = extended.constants[0].id;
    extended.symbols.add(const_symbol);

    // Exercise the Local/Global binding rule and D17 flag carry-through.
    std::size_t exported_symbol = extended.symbols.symbols.size();
    for (std::size_t index = 0; index < original_symbols; ++index) {
        if (extended.symbols.symbols[index].kind == rcif::SymbolKind::Function) {
            extended.symbols.symbols[index].flags |= rcif::kSymbolFlagExported;
            exported_symbol = index;
            break;
        }
    }
    CHECK(exported_symbol < original_symbols);

    RcsModule emitted;
    rc::Diagnostics diagnostics;
    const bool emitted_ok =
        rc::backend::emit_rcs_module(extended, emitted, diagnostics);
    CHECK(emitted_ok);
    CHECK(!diagnostics.has_errors());
    if (!emitted_ok) return;

    const Bytes& names = section_of(emitted, RcsModuleSectionId::Names);
    const Bytes& symbols_payload = section_of(emitted, RcsModuleSectionId::Symbols);
    std::vector<RcsSymbolEntry> symbols;
    try {
        symbols = rc::format::decodeRcsSymbolTable(
            symbols_payload, extended.symbols.symbols.size(), names.size());
    } catch (const std::exception& error) {
        std::cerr << "decodeRcsSymbolTable (extended) failed: " << error.what() << '\n';
        CHECK(false);
        return;
    }
    CHECK(symbols.size() == extended.symbols.symbols.size());
    CHECK(symbols.size() == original_symbols + 2);
    if (symbols.size() != original_symbols + 2) return;

    CHECK(symbols[exported_symbol].binding == rc::format::RcsSymbolBinding::Global);
    CHECK((symbols[exported_symbol].flags & rcif::kSymbolFlagExported) != 0);
    for (std::size_t index = 0; index < symbols.size(); ++index) {
        if (index == exported_symbol) continue;
        CHECK(symbols[index].binding == rc::format::RcsSymbolBinding::Local);
    }

    const RcsSymbolEntry& type_entry = symbols[original_symbols];
    CHECK(type_entry.kind == rc::format::RcsSymbolKind::Type);
    CHECK(type_entry.binding == rc::format::RcsSymbolBinding::Local);
    CHECK(type_entry.type_id == pair->type_id);
    CHECK(type_entry.def_section ==
          static_cast<std::uint32_t>(RcsModuleSectionId::Types));
    CHECK(type_entry.def_offset == 0);
    CHECK(type_entry.flags == 0);
    CHECK(bytes_to_string(names, type_entry.name_off, type_entry.name_len) ==
          extended.strings.entries[static_cast<std::size_t>(pair->name_ref)]);

    const RcsSymbolEntry& const_entry = symbols[original_symbols + 1];
    CHECK(const_entry.kind == rc::format::RcsSymbolKind::Const);
    CHECK(const_entry.binding == rc::format::RcsSymbolBinding::Local);
    CHECK(const_entry.type_id == static_cast<std::uint32_t>(extended.constants[0].type_ref));
    CHECK(const_entry.def_section ==
          static_cast<std::uint32_t>(RcsModuleSectionId::Const));
    CHECK(const_entry.def_offset == 0);
    CHECK(const_entry.flags == 0);
    CHECK(bytes_to_string(names, const_entry.name_off, const_entry.name_len) ==
          "rcs_emitter_const_symbol");
}

// ---------------------------------------------------------------------------
// Empty D37Module edge case
// ---------------------------------------------------------------------------

void test_empty_module() {
    D37Module empty;
    Bytes container;
    rc::Diagnostics diagnostics;
    const bool emitted =
        rc::backend::emit_rcs_container(empty, container, diagnostics);
    CHECK(emitted);
    CHECK(!diagnostics.has_errors());
    if (!emitted) return;

    RcsContainerImage image;
    const bool container_decoded =
        decode_container(container, image, "empty-module container");
    CHECK(container_decoded);
    if (!container_decoded) return;
    RcsModuleImage module_image;
    const bool module_decoded =
        decode_first_module(image, module_image, "empty-module module");
    CHECK(module_decoded);
    if (!module_decoded) return;
    CHECK(module_image.header.symbol_count == 0);
    CHECK(module_image.header.reloc_count == 0);
    const Bytes& code = section_of(module_image, RcsModuleSectionId::Code);
    CHECK(code.size() == rc::backend::kRcsCodeHeaderSize);
    if (code.size() == rc::backend::kRcsCodeHeaderSize) {
        CHECK(u32_at(code, 0) == rc::backend::kRcsCodeSectionVersion);
        CHECK(u32_at(code, 4) == 0);
    }
    CHECK(section_of(module_image, RcsModuleSectionId::Const).size() == 4);
    CHECK(section_of(module_image, RcsModuleSectionId::Types).size() == 4);
    CHECK(section_of(module_image, RcsModuleSectionId::Globals).size() == 4);
    CHECK(section_of(module_image, RcsModuleSectionId::Names).empty());
    CHECK(section_of(module_image, RcsModuleSectionId::Symbols).empty());
    CHECK(section_of(module_image, RcsModuleSectionId::Imports).empty());
    CHECK(section_of(module_image, RcsModuleSectionId::Relocs).empty());
    CHECK(section_of(module_image, RcsModuleSectionId::Debug).empty());
}

// ---------------------------------------------------------------------------
// Failure paths
// ---------------------------------------------------------------------------

void test_failure_paths(const D37Module& module) {
    auto expect_failure = [&](const char* label, auto mutate) {
        const int failures_before = failed;
        D37Module bad = module;
        mutate(bad);

        RcsModule module_out;
        module_out.target_id = 7;
        module_out.module_id = 99;
        module_out.init_rank = 42;
        module_out.sections[0] = Bytes{1, 2, 3, 4};
        rc::Diagnostics module_diagnostics;
        const bool module_ok =
            rc::backend::emit_rcs_module(bad, module_out, module_diagnostics);
        CHECK(!module_ok);
        CHECK(has_diagnostic_code(module_diagnostics, "E_BACKEND_UNSUPPORTED"));
        CHECK(module_is_reset(module_out));

        Bytes container{9, 8, 7, 6};
        rc::Diagnostics container_diagnostics;
        const bool container_ok =
            rc::backend::emit_rcs_container(bad, container, container_diagnostics);
        CHECK(!container_ok);
        CHECK(container.empty());
        CHECK(has_diagnostic_code(container_diagnostics, "E_BACKEND_UNSUPPORTED"));

        if (failed != failures_before) {
            std::cerr << "  (failure case: " << label << ")\n";
        }
    };

    CHECK(!module.functions.empty());
    CHECK(!module.globals.empty());
    CHECK(!module.symbols.symbols.empty());
    CHECK(!module.constants.empty());
    CHECK(!module.types.types.empty());
    CHECK(!module.imports.empty());
    if (module.functions.empty() || module.globals.empty() ||
        module.symbols.symbols.empty() || module.constants.empty() ||
        module.types.types.empty() || module.imports.empty()) {
        return;
    }

    expect_failure("function func_id is not dense", [](D37Module& m) {
        m.functions[0].func_id = 99;
    });
    expect_failure("function target is not common", [](D37Module& m) {
        m.functions[0].target_id = 1;
    });
    expect_failure("function symbol_id outside u32", [](D37Module& m) {
        m.functions[0].symbol_id = std::uint64_t{1} << 32;
    });
    expect_failure("function return_type_id outside u32", [](D37Module& m) {
        m.functions[0].return_type_id = std::uint64_t{1} << 32;
    });
    expect_failure("function symbol_id disagrees with its symbol", [](D37Module& m) {
        m.functions[0].symbol_id = 987654;
    });
    expect_failure("symbol name_ref outside STRINGS", [](D37Module& m) {
        m.symbols.symbols[0].name_ref = 999999;
    });
    expect_failure("function symbol definition_ref outside functions", [](D37Module& m) {
        for (rcif::Symbol& symbol : m.symbols.symbols) {
            if (symbol.kind == rcif::SymbolKind::Function) {
                symbol.definition_ref = 999999;
                break;
            }
        }
    });
    expect_failure("global symbol definition_ref outside globals", [](D37Module& m) {
        for (rcif::Symbol& symbol : m.symbols.symbols) {
            if (symbol.kind == rcif::SymbolKind::Global) {
                symbol.definition_ref = 999999;
                break;
            }
        }
    });
    expect_failure("symbol signature_ref outside u32", [](D37Module& m) {
        m.symbols.symbols[0].signature_ref = std::uint64_t{1} << 32;
    });
    expect_failure("symbol flags have reserved bits", [](D37Module& m) {
        m.symbols.symbols[0].flags = 0xFFFF;
    });
    expect_failure("symbol kind is a template symbol", [](D37Module& m) {
        m.symbols.symbols[0].kind = rcif::SymbolKind::TemplateGroup;
    });
    expect_failure("symbol uses the hidden-init symbol_id 0", [](D37Module& m) {
        rcif::Symbol zero;
        zero.symbol_id = 0;
        zero.name_ref = 0;
        zero.kind = rcif::SymbolKind::Function;
        zero.flags = 0;
        zero.signature_ref = 0;
        zero.definition_ref = 0;
        m.symbols.add(zero);
    });
    expect_failure("symbol table has duplicate ids", [](D37Module& m) {
        m.symbols.symbols[1].symbol_id = m.symbols.symbols[0].symbol_id;
    });
    expect_failure("global index is not dense", [](D37Module& m) {
        m.globals[0].index = 999;
    });
    expect_failure("Zero global has a nonzero init_ref", [](D37Module& m) {
        m.globals[0].init_kind = rcif::GlobalInitKind::Zero;
        m.globals[0].init_ref = 5;
    });
    expect_failure("Const global points outside CONST", [](D37Module& m) {
        m.globals[0].init_kind = rcif::GlobalInitKind::Const;
        m.globals[0].init_ref = 999999;
    });
    expect_failure("Function global points outside functions", [](D37Module& m) {
        m.globals[0].init_kind = rcif::GlobalInitKind::Function;
        m.globals[0].init_ref = 999999;
    });
    expect_failure("global init_kind is invalid", [](D37Module& m) {
        m.globals[0].init_kind = static_cast<rcif::GlobalInitKind>(99);
    });
    expect_failure("global flags have reserved bits", [](D37Module& m) {
        m.globals[0].init_kind = rcif::GlobalInitKind::Zero;
        m.globals[0].init_ref = 0;
        m.globals[0].flags = 0xFFFF;
    });
    expect_failure("import index is not dense", [](D37Module& m) {
        m.imports[0].index = 99;
    });
    expect_failure("import name_ref outside STRINGS", [](D37Module& m) {
        m.imports[0].name_ref = 999999;
    });
    expect_failure("import provider_ref outside STRINGS", [](D37Module& m) {
        m.imports[0].provider_ref = 999999;
    });
    expect_failure("import kind is not a function import", [](D37Module& m) {
        m.imports[0].kind = 7;
    });
    expect_failure("import signature_ref outside u32", [](D37Module& m) {
        m.imports[0].signature_ref = std::uint64_t{1} << 32;
    });
    expect_failure("type table has a reserved type id", [](D37Module& m) {
        m.types.types[0].type_id = 0;
    });
    expect_failure("constant kind is invalid", [](D37Module& m) {
        m.constants[0].kind = static_cast<rcif::ConstKind>(99);
    });
}

// ---------------------------------------------------------------------------
// CLI smoke test
// ---------------------------------------------------------------------------

int run_process(const std::string& program, const std::vector<std::string>& args) {
#ifdef _WIN32
    std::vector<const char*> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(program.c_str());
    for (const std::string& arg : args) argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    return static_cast<int>(_spawnv(_P_WAIT, program.c_str(), argv.data()));
#else
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char*>(program.c_str()));
        for (const std::string& arg : args) {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);
        execvp(program.c_str(), argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (!WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
#endif
}

bool read_file_bytes(const std::filesystem::path& path, Bytes& out) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    out.assign(std::istreambuf_iterator<char>(input),
               std::istreambuf_iterator<char>());
    return true;
}

void test_cli(const std::string& compiler_path) {
    CHECK(!compiler_path.empty());
    if (compiler_path.empty()) return;

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    // Use the current directory rather than temp_directory_path(): on this
    // toolchain TMP/TEMP can be a POSIX-style path that cmd.exe (std::system)
    // cannot resolve, while the MinGW filesystem layer can.
    const std::filesystem::path directory =
        std::filesystem::current_path(error) /
        ("rc_rcs_emitter_cli_" + std::to_string(stamp));
    CHECK(!error);
    std::filesystem::create_directories(directory, error);
    CHECK(!error);
    if (error) return;

    const std::filesystem::path source_path = directory / "smoke.rc";
    const std::filesystem::path bad_source_path = directory / "bad.rc";
    const std::filesystem::path output_path = directory / "smoke.rcs";
    const std::filesystem::path bad_output_path = directory / "bad.rcs";
    const std::filesystem::path missing_output_path = directory / "missing.rcs";

    {
        std::ofstream source(source_path, std::ios::binary | std::ios::trunc);
        source << "int add(int a, int b) { return a + b; }\n"
                  "int main() { int x = 3; print(add(x, 4)); return 0; }\n";
        CHECK(static_cast<bool>(source));
    }
    {
        std::ofstream source(bad_source_path, std::ios::binary | std::ios::trunc);
        source << "int main() { return missing; }\n";
        CHECK(static_cast<bool>(source));
    }

    const std::vector<std::string> valid_args = {
        "emit-rcs", source_path.string(), output_path.string()};
    CHECK(run_process(compiler_path, valid_args) == 0);
    CHECK(std::filesystem::exists(output_path));
    Bytes output_bytes;
    if (read_file_bytes(output_path, output_bytes)) {
        RcsContainerImage image;
        const bool decoded = decode_container(output_bytes, image, "CLI output");
        CHECK(decoded);
        if (decoded) {
            CHECK(image.modules.size() == 1);
            if (image.modules.size() == 1) {
                RcsModuleImage module_image;
                CHECK(decode_module(image.modules[0].blob, module_image,
                                    "CLI module"));
            }
        }
    } else {
        CHECK(false);
    }

    const std::vector<std::string> bad_args = {
        "emit-rcs", bad_source_path.string(), bad_output_path.string()};
    CHECK(run_process(compiler_path, bad_args) == 1);
    CHECK(!std::filesystem::exists(bad_output_path));

    CHECK(run_process(compiler_path, {"emit-rcs"}) == 2);
    CHECK(run_process(compiler_path,
                      {"emit-rcs", (directory / "does_not_exist.rc").string(),
                       missing_output_path.string()}) == 2);
    CHECK(!std::filesystem::exists(missing_output_path));
    CHECK(run_process(compiler_path, {"emit-rcs", "a", "b", "c"}) == 2);

    std::filesystem::remove_all(directory, error);
}

} // namespace

int main(int argc, char** argv) {
    Compiled compiled = compile_to_d37(kMultiFeatureSource);
    CHECK(compiled.compile_ok);
    CHECK(compiled.lower_ok);
    CHECK(compiled.backend_ok);
    if (!compiled.compile_ok || !compiled.lower_ok || !compiled.backend_ok) {
        print_compiled_diagnostics(compiled);
        std::cerr << "rcs_emitter_tests: cannot build the multi-feature D37Module\n";
        return 1;
    }

    // Confirm that the source really exercises the requested feature set.
    CHECK(compiled.module.functions.size() > 1);
    CHECK(!compiled.module.globals.empty());
    CHECK(compiled.module.imports.size() == 1);
    CHECK(module_has_opcode(compiled.module, rc::format::RCSOpcode::CALL));
    CHECK(module_has_opcode(compiled.module, rc::format::RCSOpcode::CALL_EXT));
    CHECK(module_has_opcode(compiled.module, rc::format::RCSOpcode::CALL_INDIRECT));
    CHECK(module_has_opcode(compiled.module, rc::format::RCSOpcode::LOAD_FUNC));
    CHECK(module_has_opcode(compiled.module, rc::format::RCSOpcode::FIELD_ADDR));
    CHECK(module_has_opcode(compiled.module, rc::format::RCSOpcode::ELEM_ADDR));
    CHECK(module_has_opcode(compiled.module, rc::format::RCSOpcode::JZ));
    CHECK(module_has_opcode(compiled.module, rc::format::RCSOpcode::ADD));
    std::size_t hidden_functions = 0;
    for (const D37Function& function : compiled.module.functions) {
        if (function.symbol_id == 0) ++hidden_functions;
    }
    CHECK(hidden_functions == 1);

    test_container_and_module_headers(compiled.module);
    test_code_section(compiled.module);
    test_symbols_and_names(compiled.module);
    test_imports(compiled.module);
    test_const_types_globals(compiled.module);
    test_empty_sections(compiled.module);
    test_determinism_and_mutations(compiled.module);
    test_type_and_const_symbol_mapping(compiled.module);
    test_failure_paths(compiled.module);
    test_multiple_import_order();
    test_empty_module();
    test_cli(argc > 1 ? argv[1] : "");

    if (failed != 0) {
        std::cerr << "rcs_emitter_tests: " << failed << " of "
                  << (passed + failed) << " checks failed\n";
        return 1;
    }
    std::cout << "rcs_emitter_tests: " << passed << " checks passed\n";
    return 0;
}
