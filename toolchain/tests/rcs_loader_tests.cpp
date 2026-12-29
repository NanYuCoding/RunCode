// RCS1 loader/linker stage-1 tests.
//
// Self-contained: no test framework.  The real compiler chain (RC source ->
// D17 -> D37 -> RCS1 emitter) produces one multi-feature container that is
// loaded through the public API.  Hand-built RCSM1 modules/containers cover
// target selection, dependency/init_rank ordering, imports (resolved, host,
// missing, ambiguous, local-only, weak), global/local symbols, type/const
// symbols, CODE-layout validation failures, malformed sections, codecs and
// empty inputs.  A CLI smoke test runs the real RunCodeCLI executable.

#include "rc/backend/d37_backend.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/isa.hpp"
#include "rc/format/rcif.hpp"
#include "rc/format/rcs.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <sstream>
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
using rc::backend::LoadedGlobal;
using rc::backend::LoadedGlobalSymbol;
using rc::backend::LoadedImport;
using rc::backend::LoadedImportResolution;
using rc::backend::LoadedModule;
using rc::backend::LoadedProgram;
using rc::backend::LoadedSymbol;
using rc::backend::LoadedUnresolvedImport;
using rc::backend::LoaderOptions;
using rc::format::Bytes;
using rc::format::RcsContainerImage;
using rc::format::RcsDependency;
using rc::format::RcsImportEntry;
using rc::format::RcsImportKind;
using rc::format::RcsModule;
using rc::format::RcsModuleSectionId;
using rc::format::RcsRelocEntry;
using rc::format::RcsSymbolBinding;
using rc::format::RcsSymbolEntry;
using rc::format::RcsSymbolKind;
using rc::format::RcsTargetEntry;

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
// Real chain: source -> D17 -> D37 -> RCS1 emitter
// ---------------------------------------------------------------------------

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

Compiled compile_to_d37(const std::string& source) {
    Compiled result;
    rc::Compiler compiler(rc::defaultHostTable());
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

// ---------------------------------------------------------------------------
// Hand-built RCSM1 modules
// ---------------------------------------------------------------------------

constexpr std::uint64_t kVoidTypeId = 1;
constexpr std::uint64_t kIntTypeId = 4;
constexpr std::uint64_t kFunctionTypeBase = 1000;

std::uint64_t function_type_id(std::uint32_t arity) {
    return kFunctionTypeBase + arity;
}

std::uint32_t string_id(rcif::StringTable& strings, const std::string& value) {
    std::uint32_t index = 0;
    if (strings.find(value, index)) return index;
    return strings.add(value);
}

void ensure_base_types(rcif::TypeTable& types) {
    if (types.find(kVoidTypeId) == nullptr) {
        rcif::TypeRecord record;
        record.type_id = kVoidTypeId;
        record.kind = rcif::TypeKind::Void;
        types.add(record);
    }
    if (types.find(kIntTypeId) == nullptr) {
        rcif::TypeRecord record;
        record.type_id = kIntTypeId;
        record.kind = rcif::TypeKind::Int;
        types.add(record);
    }
}

void ensure_function_type(rcif::TypeTable& types, std::uint32_t arity) {
    const std::uint64_t id = function_type_id(arity);
    if (types.find(id) != nullptr) return;
    rcif::TypeRecord record;
    record.type_id = id;
    record.kind = rcif::TypeKind::Function;
    rcif::TypeItem returns;
    returns.role = rcif::TypeItemRole::Return;
    returns.type_id = kVoidTypeId;
    record.items.push_back(returns);
    for (std::uint32_t index = 0; index < arity; ++index) {
        rcif::TypeItem parameter;
        parameter.role = rcif::TypeItemRole::Parameter;
        parameter.type_id = kIntTypeId;
        record.items.push_back(parameter);
    }
    types.add(std::move(record));
}

const Bytes& test_section(const RcsModule& module, RcsModuleSectionId id) {
    return module.sections[rc::format::rcsModuleSectionIndex(id)];
}

Bytes& test_section_mut(RcsModule& module, RcsModuleSectionId id) {
    return module.sections[rc::format::rcsModuleSectionIndex(id)];
}

template <typename Mutator>
bool update_symbol_entry(RcsModule& module, std::size_t index, Mutator&& mutator) {
    const Bytes& names = test_section(module, RcsModuleSectionId::Names);
    const Bytes& symbols = test_section(module, RcsModuleSectionId::Symbols);
    const std::size_t count = symbols.size() / rc::format::kRcsSymbolEntrySize;
    try {
        std::vector<RcsSymbolEntry> entries =
            rc::format::decodeRcsSymbolTable(symbols, count, names.size());
        if (index >= entries.size()) return false;
        mutator(entries[index]);
        test_section_mut(module, RcsModuleSectionId::Symbols) =
            rc::format::encodeRcsSymbolTable(entries);
        return true;
    } catch (const std::exception& error) {
        std::cerr << "update_symbol_entry failed: " << error.what() << '\n';
        return false;
    }
}

template <typename Mutator>
bool update_import_entry(RcsModule& module, std::size_t index, Mutator&& mutator) {
    const Bytes& names = test_section(module, RcsModuleSectionId::Names);
    const Bytes& imports = test_section(module, RcsModuleSectionId::Imports);
    try {
        std::vector<RcsImportEntry> entries =
            rc::format::decodeRcsImportTable(imports, names.size());
        if (index >= entries.size()) return false;
        mutator(entries[index]);
        test_section_mut(module, RcsModuleSectionId::Imports) =
            rc::format::encodeRcsImportTable(entries);
        return true;
    } catch (const std::exception& error) {
        std::cerr << "update_import_entry failed: " << error.what() << '\n';
        return false;
    }
}

template <typename Mutator>
bool update_global_entry(RcsModule& module, std::size_t index, Mutator&& mutator) {
    try {
        rcif::GlobalTable table =
            rcif::decode_globals(test_section(module, RcsModuleSectionId::Globals));
        if (index >= table.globals.size()) return false;
        mutator(table.globals[index]);
        test_section_mut(module, RcsModuleSectionId::Globals) =
            rcif::encode_globals(table);
        return true;
    } catch (const std::exception& error) {
        std::cerr << "update_global_entry failed: " << error.what() << '\n';
        return false;
    }
}

bool append_symbol_entry(RcsModule& module, const RcsSymbolEntry& entry) {
    const Bytes& names = test_section(module, RcsModuleSectionId::Names);
    const Bytes& symbols = test_section(module, RcsModuleSectionId::Symbols);
    const std::size_t count = symbols.size() / rc::format::kRcsSymbolEntrySize;
    try {
        std::vector<RcsSymbolEntry> entries =
            rc::format::decodeRcsSymbolTable(symbols, count, names.size());
        entries.push_back(entry);
        test_section_mut(module, RcsModuleSectionId::Symbols) =
            rc::format::encodeRcsSymbolTable(entries);
        return true;
    } catch (const std::exception& error) {
        std::cerr << "append_symbol_entry failed: " << error.what() << '\n';
        return false;
    }
}

struct TestFunction {
    std::string name;
    bool exported = false;
    std::uint32_t parameter_count = 0;
};

struct TestGlobal {
    std::string name;
    bool exported = false;
    std::uint64_t type_id = kIntTypeId;
    rcif::GlobalInitKind init_kind = rcif::GlobalInitKind::Zero;
    std::uint64_t init_ref = 0;
};

struct TestImport {
    std::string provider;
    std::string name;
    RcsImportKind kind = RcsImportKind::Func;
    std::uint32_t arity = 0;
    std::uint64_t expected_type = kIntTypeId;
};

struct TestModuleSpec {
    std::uint32_t module_id = 1;
    std::uint16_t target_id = 0;
    std::uint32_t init_rank = 0;
    std::vector<TestFunction> functions;
    std::vector<TestGlobal> globals;
    std::vector<TestImport> imports;
    bool hidden_init = false;
};

bool build_test_module(const TestModuleSpec& spec, RcsModule& out) {
    D37Module module;
    ensure_base_types(module.types);
    for (const TestFunction& function : spec.functions) {
        ensure_function_type(module.types, function.parameter_count);
    }
    for (const TestImport& import : spec.imports) {
        if (import.kind == RcsImportKind::Func) {
            ensure_function_type(module.types, import.arity);
        }
    }

    for (std::size_t index = 0; index < spec.functions.size(); ++index) {
        const TestFunction& source = spec.functions[index];
        D37Function function;
        function.func_id = index;
        function.d17_func_id = index + 1;
        function.symbol_id = index + 1;
        function.return_type_id = kVoidTypeId;
        function.parameter_count = source.parameter_count;
        function.max_locals = source.parameter_count;
        function.max_stack = 0;
        function.target_id = 0;
        function.code.push_back(rc::format::rcs_make_instr(rc::format::RCSOpcode::RET_VOID));
        module.functions.push_back(function);
    }
    const std::uint64_t hidden_index = module.functions.size();
    if (spec.hidden_init) {
        D37Function function;
        function.func_id = hidden_index;
        function.d17_func_id = hidden_index + 1;
        function.symbol_id = 0;
        function.return_type_id = 0;
        function.parameter_count = 0;
        function.max_locals = 0;
        function.max_stack = 0;
        function.target_id = 0;
        function.code.push_back(rc::format::rcs_make_instr(rc::format::RCSOpcode::RET_VOID));
        module.functions.push_back(function);
    }
    for (std::size_t index = 0; index < spec.globals.size(); ++index) {
        const TestGlobal& source = spec.globals[index];
        D37Global global;
        global.index = index;
        global.global_id = index + 1;
        global.symbol_id = spec.functions.size() + index + 1;
        global.type_id = source.type_id;
        global.init_kind = source.init_kind;
        global.init_ref = source.init_ref;
        global.flags = 0;
        module.globals.push_back(global);
    }
    for (std::size_t index = 0; index < spec.functions.size(); ++index) {
        const TestFunction& source = spec.functions[index];
        rcif::Symbol symbol;
        symbol.symbol_id = index + 1;
        symbol.name_ref = string_id(module.strings, source.name);
        symbol.kind = rcif::SymbolKind::Function;
        symbol.flags =
            source.exported ? rcif::kSymbolFlagExported : static_cast<std::uint16_t>(0);
        symbol.signature_ref = function_type_id(source.parameter_count);
        symbol.definition_ref = index;
        module.symbols.add(symbol);
    }
    for (std::size_t index = 0; index < spec.globals.size(); ++index) {
        const TestGlobal& source = spec.globals[index];
        rcif::Symbol symbol;
        symbol.symbol_id = spec.functions.size() + index + 1;
        symbol.name_ref = string_id(module.strings, source.name);
        symbol.kind = rcif::SymbolKind::Global;
        symbol.flags =
            source.exported ? rcif::kSymbolFlagExported : static_cast<std::uint16_t>(0);
        symbol.signature_ref = source.type_id;
        symbol.definition_ref = index;
        module.symbols.add(symbol);
    }
    for (std::size_t index = 0; index < spec.imports.size(); ++index) {
        const TestImport& source = spec.imports[index];
        D37Import import;
        import.index = index;
        import.import_id = index + 1;
        import.name_ref = string_id(module.strings, source.name);
        import.provider_ref = string_id(module.strings, source.provider);
        import.kind = 0;
        import.flags = 0;
        import.signature_ref = source.kind == RcsImportKind::Func
                                   ? function_type_id(source.arity)
                                   : source.expected_type;
        module.imports.push_back(import);
    }

    rc::Diagnostics diagnostics;
    if (!rc::backend::emit_rcs_module(module, out, diagnostics)) {
        std::cerr << "build_test_module emit failed:\n"
                  << diagnostics.format("<test>");
        return false;
    }
    out.target_id = spec.target_id;
    out.module_id = spec.module_id;
    out.init_rank = spec.init_rank;
    for (std::size_t index = 0; index < spec.imports.size(); ++index) {
        if (spec.imports[index].kind != RcsImportKind::Func) {
            if (!update_import_entry(out, index, [&](RcsImportEntry& entry) {
                    entry.kind = spec.imports[index].kind;
                })) {
                return false;
            }
        }
    }
    return true;
}

RcsTargetEntry make_target(std::uint16_t id) {
    RcsTargetEntry target;
    target.target_id = id;
    target.pointer_size = 8;
    target.os = 0;
    target.arch = 0;
    target.abi = 0;
    target.feature_bits = 0;
    target.reserved = 0;
    return target;
}

bool make_container(const std::vector<RcsModule>& modules,
                    const std::vector<RcsDependency>& dependencies,
                    const std::vector<RcsTargetEntry>& targets, Bytes& out) {
    try {
        rc::format::RcsContainerSpec spec;
        spec.abi_major = rc::backend::kRcsEmitterAbiMajor;
        spec.abi_minor = rc::backend::kRcsEmitterAbiMinor;
        spec.flags = 0;
        spec.fingerprint.fill(0);
        spec.compiler_version = rc::backend::kRcsEmitterCompilerVersion;
        spec.isa_version = rc::format::kRcsIsaVersion;
        spec.manifest.manifest_version = 1;
        spec.manifest.link_flags = 0;
        spec.manifest.dependencies = dependencies;
        spec.targets = targets;
        spec.modules = modules;
        spec.section_flags.fill(0);
        out = rc::format::encodeRcsContainer(spec);
        return true;
    } catch (const std::exception& error) {
        std::cerr << "make_container failed: " << error.what() << '\n';
        return false;
    }
}

bool has_diagnostic_code(const rc::Diagnostics& diagnostics, const std::string& code) {
    for (const rc::Diagnostic& entry : diagnostics.entries()) {
        if (entry.code == code) return true;
    }
    return false;
}

bool same_code(const std::vector<rc::format::RCSInstr>& left,
               const std::vector<rc::format::RCSInstr>& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (left[index].op != right[index].op || left[index].a != right[index].a ||
            left[index].b != right[index].b) {
            return false;
        }
    }
    return true;
}

std::string program_text(const LoadedProgram& program) {
    std::ostringstream out;
    out << "abi " << program.abi_major << '.' << program.abi_minor
        << " compiler " << program.compiler_version << " isa " << program.isa_version
        << " target " << program.options.target_id << " allow "
        << program.options.allow_unresolved_host_imports << '\n';
    for (const LoadedModule& module : program.modules) {
        out << "module " << module.module_index << " container "
            << module.container_index << " id " << module.module_id << " target "
            << module.target_id << " rank " << module.init_rank << " flags "
            << module.flags << " isa " << module.isa_version << " syms "
            << module.symbol_count << " relocs " << module.reloc_count << " names "
            << module.names.size() << " consts " << module.constants.constants.size()
            << " types " << module.types.types.size() << " globals "
            << module.globals.size() << " funcs " << module.functions.size()
            << " symbols " << module.symbols.size() << " imports "
            << module.imports.size() << " hidden " << module.hidden_init_function
            << '\n';
        for (const LoadedGlobal& global : module.globals) {
            out << "  global " << global.global_index << ' ' << global.global_id << ' '
                << global.symbol_id << ' ' << global.type_id << ' '
                << static_cast<int>(global.init_kind) << ' ' << global.init_ref << ' '
                << global.flags << '\n';
        }
        for (const auto& function : module.functions) {
            out << "  func " << function.function_index << ' ' << function.target_id
                << ' ' << function.symbol_id << ' ' << function.return_type_id << ' '
                << function.parameter_count << ' ' << function.max_locals << ' '
                << function.max_stack << ' ' << function.header_offset << ' '
                << function.code_offset << ' ' << function.hidden_init << '\n';
            for (const rc::format::RCSInstr& instruction : function.code) {
                out << "    i " << instruction.op << ' ' << instruction.a << ' '
                    << instruction.b << '\n';
            }
        }
        for (const LoadedSymbol& symbol : module.symbols) {
            out << "  sym " << symbol.symbol_index << ' ' << symbol.name << ' '
                << static_cast<int>(symbol.kind) << ' '
                << static_cast<int>(symbol.binding) << ' ' << symbol.type_id << ' '
                << symbol.def_section << ' ' << symbol.def_offset << ' '
                << symbol.flags << ' ' << symbol.has_definition << ' '
                << symbol.definition_index << '\n';
        }
        for (const LoadedImport& import : module.imports) {
            out << "  imp " << import.import_index << ' ' << import.name << ' '
                << static_cast<int>(import.kind) << ' ' << import.flags << ' '
                << import.expected_type << ' '
                << static_cast<int>(import.resolution) << ' '
                << import.provider_module_index << ' ' << import.provider_module_id
                << ' ' << import.provider_symbol_index << ' '
                << static_cast<int>(import.provider_binding) << ' '
                << import.provider_function << ' ' << import.provider_global << '\n';
        }
        out << "  init";
        for (std::uint32_t index : module.init_functions) out << ' ' << index;
        out << '\n';
        out << "  local";
        for (std::uint32_t index : module.local_symbols) out << ' ' << index;
        out << '\n';
    }
    out << "excluded";
    for (const auto& excluded : program.excluded_modules) {
        out << ' ' << excluded.container_index << ':' << excluded.module_id << ':'
            << excluded.target_id << ':' << excluded.init_rank;
    }
    out << '\n';
    out << "initorder";
    for (std::uint32_t index : program.init_order) out << ' ' << index;
    out << '\n';
    out << "globalsymbols";
    for (const LoadedGlobalSymbol& symbol : program.global_symbols) {
        out << ' ' << symbol.name << ':' << symbol.module_id << ':'
            << symbol.symbol_index << ':' << static_cast<int>(symbol.kind) << ':'
            << static_cast<int>(symbol.binding) << ':' << symbol.type_id << ':'
            << symbol.has_definition << ':' << symbol.definition_index;
    }
    out << '\n';
    out << "unresolved";
    for (const LoadedUnresolvedImport& unresolved : program.unresolved_imports) {
        out << ' ' << unresolved.module_index << ':' << unresolved.module_id << ':'
            << unresolved.import_index << ':' << unresolved.name << ':'
            << unresolved.host;
    }
    out << '\n';
    return out.str();
}

// ---------------------------------------------------------------------------
// Raw container patching (for mutations the format encoder refuses to write)
// ---------------------------------------------------------------------------

std::uint16_t t_read_u16(const Bytes& bytes, std::size_t offset) {
    return static_cast<std::uint16_t>(bytes[offset]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[offset + 1]) << 8);
}

std::uint32_t t_read_u32(const Bytes& bytes, std::size_t offset) {
    std::uint32_t value = 0;
    for (int shift = 0; shift < 32; shift += 8) {
        value |= static_cast<std::uint32_t>(bytes[offset + static_cast<std::size_t>(shift / 8)])
                 << shift;
    }
    return value;
}

std::uint64_t t_read_u64(const Bytes& bytes, std::size_t offset) {
    std::uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 8) {
        value |= static_cast<std::uint64_t>(bytes[offset + static_cast<std::size_t>(shift / 8)])
                 << shift;
    }
    return value;
}

void t_write_u16(Bytes& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value & 0xFFu);
    bytes[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
}

void t_write_u32(Bytes& bytes, std::size_t offset, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        bytes[offset + static_cast<std::size_t>(shift / 8)] =
            static_cast<std::uint8_t>((value >> shift) & 0xFFu);
    }
}

void t_write_u64(Bytes& bytes, std::size_t offset, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        bytes[offset + static_cast<std::size_t>(shift / 8)] =
            static_cast<std::uint8_t>((value >> shift) & 0xFFu);
    }
}

std::size_t container_section_entry(std::size_t section_index) {
    return rc::format::kRcsHeaderSize +
           section_index * rc::format::kRcsSectionEntrySize;
}

bool locate_container_module(const Bytes& container, std::size_t module_index,
                             std::size_t& entry_abs, std::size_t& modules_offset,
                             std::size_t& modules_size, std::size_t& blob_abs) {
    const std::size_t modules_entry = container_section_entry(
        rc::format::rcsSectionIndex(rc::format::RcsSectionId::Modules));
    if (modules_entry + rc::format::kRcsSectionEntrySize > container.size()) return false;
    const std::uint64_t modules_off = t_read_u64(container, modules_entry + 4);
    const std::uint64_t modules_len = t_read_u64(container, modules_entry + 12);
    if (modules_off > container.size() ||
        modules_len > container.size() - modules_off ||
        modules_len < 4) {
        return false;
    }
    modules_offset = static_cast<std::size_t>(modules_off);
    modules_size = static_cast<std::size_t>(modules_len);
    const std::uint64_t count = t_read_u32(container, modules_offset);
    if (count < module_index + 1) return false;
    entry_abs = modules_offset + 4 +
                module_index * rc::format::kRcsModuleEntrySize;
    if (entry_abs + rc::format::kRcsModuleEntrySize > modules_offset + modules_size) {
        return false;
    }
    const std::uint64_t blob_offset = t_read_u64(container, entry_abs + 8);
    if (blob_offset > modules_size ||
        modules_size - blob_offset < rc::format::kRcsModuleHeaderSize) {
        return false;
    }
    blob_abs = modules_offset + static_cast<std::size_t>(blob_offset);
    if (blob_abs + rc::format::kRcsModuleHeaderSize > container.size()) return false;
    return true;
}

bool refresh_modules_section_hash(Bytes& container) {
    const std::size_t modules_entry = container_section_entry(
        rc::format::rcsSectionIndex(rc::format::RcsSectionId::Modules));
    if (modules_entry + rc::format::kRcsSectionEntrySize > container.size()) return false;
    const std::uint64_t offset = t_read_u64(container, modules_entry + 4);
    const std::uint64_t size = t_read_u64(container, modules_entry + 12);
    if (offset > container.size() || size > container.size() - offset) return false;
    const std::uint64_t hash = rc::format::fnv1a64(
        container.data() + static_cast<std::size_t>(offset),
        static_cast<std::size_t>(size));
    t_write_u64(container, modules_entry + 20, hash);
    return true;
}

bool refresh_module_checksum(Bytes& container, std::size_t module_index) {
    std::size_t entry_abs = 0;
    std::size_t modules_offset = 0;
    std::size_t modules_size = 0;
    std::size_t blob_abs = 0;
    if (!locate_container_module(container, module_index, entry_abs, modules_offset,
                                 modules_size, blob_abs)) {
        return false;
    }
    const std::uint64_t module_size = t_read_u64(container, blob_abs + 24);
    if (module_size > container.size() - blob_abs) return false;
    for (std::size_t index = 0; index < 8; ++index) {
        container[blob_abs + 44 + index] = 0;
    }
    const std::uint64_t checksum = rc::format::fnv1a64(
        container.data() + blob_abs, static_cast<std::size_t>(module_size));
    t_write_u64(container, blob_abs + 44, checksum);
    t_write_u64(container, entry_abs + 32, checksum);
    return refresh_modules_section_hash(container);
}

bool patch_module_section(Bytes& container, std::size_t module_index,
                          RcsModuleSectionId section_id, const Bytes& payload) {
    std::size_t entry_abs = 0;
    std::size_t modules_offset = 0;
    std::size_t modules_size = 0;
    std::size_t blob_abs = 0;
    if (!locate_container_module(container, module_index, entry_abs, modules_offset,
                                 modules_size, blob_abs)) {
        return false;
    }
    const std::size_t section_index = rc::format::rcsModuleSectionIndex(section_id);
    const std::size_t section_entry =
        blob_abs + rc::format::kRcsModuleHeaderSize +
        section_index * rc::format::kRcsModuleSectionEntrySize;
    if (section_entry + rc::format::kRcsModuleSectionEntrySize > container.size()) {
        return false;
    }
    const std::uint64_t offset = t_read_u64(container, section_entry + 4);
    const std::uint64_t size = t_read_u64(container, section_entry + 12);
    if (offset > container.size() - blob_abs ||
        size != payload.size() ||
        size > container.size() - blob_abs - offset) {
        return false;
    }
    std::copy(payload.begin(), payload.end(),
              container.begin() + static_cast<std::ptrdiff_t>(blob_abs + offset));
    const std::uint64_t hash = rc::format::fnv1a64(payload);
    t_write_u64(container, section_entry + 20, hash);
    return refresh_module_checksum(container, module_index);
}

bool patch_module_isa_version(Bytes& container, std::size_t module_index,
                              std::uint32_t isa_version) {
    std::size_t entry_abs = 0;
    std::size_t modules_offset = 0;
    std::size_t modules_size = 0;
    std::size_t blob_abs = 0;
    if (!locate_container_module(container, module_index, entry_abs, modules_offset,
                                 modules_size, blob_abs)) {
        return false;
    }
    t_write_u32(container, blob_abs + 52, isa_version);
    return refresh_module_checksum(container, module_index);
}

bool patch_module_entry_module_id(Bytes& container, std::size_t module_index,
                                  std::uint32_t module_id) {
    std::size_t entry_abs = 0;
    std::size_t modules_offset = 0;
    std::size_t modules_size = 0;
    std::size_t blob_abs = 0;
    if (!locate_container_module(container, module_index, entry_abs, modules_offset,
                                 modules_size, blob_abs)) {
        return false;
    }
    t_write_u32(container, entry_abs, module_id);
    return refresh_modules_section_hash(container);
}

bool patch_module_codec(Bytes& container, std::size_t module_index,
                        std::uint16_t codec) {
    std::size_t entry_abs = 0;
    std::size_t modules_offset = 0;
    std::size_t modules_size = 0;
    std::size_t blob_abs = 0;
    if (!locate_container_module(container, module_index, entry_abs, modules_offset,
                                 modules_size, blob_abs)) {
        return false;
    }
    t_write_u16(container, entry_abs + 6, codec);
    return refresh_modules_section_hash(container);
}

bool patch_module_reserved2(Bytes& container, std::size_t module_index,
                            std::uint64_t value) {
    std::size_t entry_abs = 0;
    std::size_t modules_offset = 0;
    std::size_t modules_size = 0;
    std::size_t blob_abs = 0;
    if (!locate_container_module(container, module_index, entry_abs, modules_offset,
                                 modules_size, blob_abs)) {
        return false;
    }
    t_write_u64(container, blob_abs + 56, value);
    return refresh_module_checksum(container, module_index);
}

bool patch_manifest_link_flags(Bytes& container, std::uint32_t flags) {
    const std::size_t entry = container_section_entry(
        rc::format::rcsSectionIndex(rc::format::RcsSectionId::Manifest));
    if (entry + rc::format::kRcsSectionEntrySize > container.size()) return false;
    const std::uint64_t offset = t_read_u64(container, entry + 4);
    const std::uint64_t size = t_read_u64(container, entry + 12);
    if (offset > container.size() || size > container.size() - offset || size < 8) {
        return false;
    }
    t_write_u32(container, static_cast<std::size_t>(offset) + 4, flags);
    const std::uint64_t hash = rc::format::fnv1a64(
        container.data() + static_cast<std::size_t>(offset),
        static_cast<std::size_t>(size));
    t_write_u64(container, entry + 20, hash);
    return true;
}

bool patch_container_section_flags(Bytes& container, std::size_t section_index,
                                   std::uint16_t flags) {
    if (section_index >= rc::format::kRcsSectionCount) return false;
    const std::size_t entry = container_section_entry(section_index);
    if (entry + 4 > container.size()) return false;
    t_write_u16(container, entry + 2, flags);
    return true;
}

// ---------------------------------------------------------------------------
// Real-chain tests
// ---------------------------------------------------------------------------

void test_real_chain(const D37Module& d37, const Bytes& container) {
    LoadedProgram program;
    rc::Diagnostics diagnostics;
    const bool ok = rc::backend::load_and_link_rcs(container, program, diagnostics);
    CHECK(ok);
    CHECK(!diagnostics.has_errors());
    if (!ok) {
        std::cerr << diagnostics.format("<real-chain>");
        return;
    }
    CHECK(program.modules.size() == 1);
    CHECK(program.excluded_modules.empty());
    CHECK(program.init_order.size() == 1);
    CHECK(program.init_order[0] == 0);
    if (program.modules.size() != 1) return;
    const LoadedModule& module = program.modules[0];
    CHECK(module.module_id == 1);
    CHECK(module.target_id == 0);
    CHECK(module.init_rank == 0);
    CHECK(module.functions.size() == d37.functions.size());
    CHECK(module.globals.size() == d37.globals.size());
    CHECK(module.symbols.size() == d37.symbols.symbols.size());
    CHECK(module.imports.size() == d37.imports.size());
    CHECK(module.constants.constants.size() == d37.constants.size());
    CHECK(module.types.types.size() == d37.types.types.size());

    std::uint32_t expected_hidden = rc::backend::kLoadedNoIndex;
    const std::uint64_t headers_start =
        rc::backend::kRcsCodeHeaderSize +
        d37.functions.size() * rc::backend::kRcsCodeFunctionTableEntrySize;
    const std::uint64_t headers_end =
        headers_start +
        d37.functions.size() * rc::backend::kRcsCodeFunctionHeaderSize;
    std::uint64_t expected_code_offset = ((headers_end + 11) / 12) * 12;
    for (std::size_t index = 0; index < d37.functions.size(); ++index) {
        CHECK(index < module.functions.size());
        if (index >= module.functions.size()) break;
        const D37Function& source = d37.functions[index];
        const auto& loaded = module.functions[index];
        CHECK(loaded.module_index == 0);
        CHECK(loaded.function_index == index);
        CHECK(loaded.function_index == source.func_id);
        CHECK(loaded.module_id == 1);
        CHECK(loaded.target_id == source.target_id);
        CHECK(loaded.symbol_id == source.symbol_id);
        CHECK(loaded.return_type_id == source.return_type_id);
        CHECK(loaded.parameter_count == source.parameter_count);
        CHECK(loaded.max_locals == source.max_locals);
        CHECK(loaded.max_stack == source.max_stack);
        CHECK(loaded.header_offset ==
              headers_start + index * rc::backend::kRcsCodeFunctionHeaderSize);
        CHECK(loaded.code_offset == expected_code_offset);
        CHECK(same_code(loaded.code, source.code));
        if (source.symbol_id == 0) {
            expected_hidden = static_cast<std::uint32_t>(index);
            CHECK(loaded.hidden_init);
        } else {
            CHECK(!loaded.hidden_init);
        }
        expected_code_offset +=
            static_cast<std::uint64_t>(source.code.size()) *
            rc::format::kRcsInstrSize;
    }
    CHECK(module.hidden_init_function == expected_hidden);

    for (std::size_t index = 0; index < d37.globals.size(); ++index) {
        CHECK(index < module.globals.size());
        if (index >= module.globals.size()) break;
        const D37Global& source = d37.globals[index];
        const LoadedGlobal& loaded = module.globals[index];
        CHECK(loaded.module_index == 0);
        CHECK(loaded.global_index == index);
        CHECK(loaded.global_id == source.global_id);
        CHECK(loaded.symbol_id == source.symbol_id);
        CHECK(loaded.type_id == source.type_id);
        CHECK(loaded.init_kind == source.init_kind);
        CHECK(loaded.init_ref == source.init_ref);
        CHECK(loaded.flags == source.flags);
    }

    std::vector<std::uint32_t> expected_init_functions;
    for (const D37Global& source : d37.globals) {
        if (source.init_kind != rcif::GlobalInitKind::Function) continue;
        const std::uint32_t id = static_cast<std::uint32_t>(source.init_ref);
        if (std::find(expected_init_functions.begin(), expected_init_functions.end(),
                      id) == expected_init_functions.end()) {
            expected_init_functions.push_back(id);
        }
    }
    CHECK(module.init_functions == expected_init_functions);
    CHECK(!module.init_functions.empty());

    for (std::size_t index = 0; index < d37.symbols.symbols.size(); ++index) {
        CHECK(index < module.symbols.size());
        if (index >= module.symbols.size()) break;
        const rcif::Symbol& source = d37.symbols.symbols[index];
        const LoadedSymbol& loaded = module.symbols[index];
        const std::string expected_name =
            d37.strings.entries[static_cast<std::size_t>(source.name_ref)];
        CHECK(loaded.name == expected_name);
        CHECK(loaded.type_id == source.signature_ref);
        CHECK(loaded.kind == RcsSymbolKind::Func ||
              loaded.kind == RcsSymbolKind::Global);
        CHECK(loaded.binding == RcsSymbolBinding::Local);
        CHECK(loaded.has_definition);
        if (source.kind == rcif::SymbolKind::Function) {
            CHECK(loaded.kind == RcsSymbolKind::Func);
            CHECK(loaded.definition_index ==
                  static_cast<std::uint32_t>(source.definition_ref));
        } else if (source.kind == rcif::SymbolKind::Global) {
            CHECK(loaded.kind == RcsSymbolKind::Global);
            CHECK(loaded.definition_index ==
                  static_cast<std::uint32_t>(source.definition_ref));
        }
    }
    CHECK(module.local_symbols.size() == module.symbols.size());
    CHECK(program.global_symbols.empty());

    CHECK(module.imports.size() == 1);
    if (module.imports.size() == 1) {
        const LoadedImport& import = module.imports[0];
        CHECK(import.name == "host::print");
        CHECK(import.kind == RcsImportKind::Func);
        CHECK(import.resolution == LoadedImportResolution::UnresolvedHost);
        CHECK(import.provider_module_index == rc::backend::kLoadedNoIndex);
        CHECK(import.provider_function == rc::backend::kLoadedNoIndex);
        CHECK(import.provider_global == rc::backend::kLoadedNoIndex);
    }
    CHECK(program.unresolved_imports.size() == 1);
    if (program.unresolved_imports.size() == 1) {
        const LoadedUnresolvedImport& unresolved = program.unresolved_imports[0];
        CHECK(unresolved.module_id == 1);
        CHECK(unresolved.import_index == 0);
        CHECK(unresolved.name == "host::print");
        CHECK(unresolved.host);
    }

    // A second load is deterministic.
    LoadedProgram second;
    rc::Diagnostics second_diagnostics;
    CHECK(rc::backend::load_and_link_rcs(container, second, second_diagnostics));
    CHECK(!second_diagnostics.has_errors());
    CHECK(program_text(program) == program_text(second));

    // Selecting an absent exact target is an error (the stage-1 emitter only
    // writes target 0).
    LoadedProgram target_program;
    rc::Diagnostics target_diagnostics;
    LoaderOptions exact;
    exact.target_id = 2;
    CHECK(!rc::backend::load_and_link_rcs(container, target_program,
                                          target_diagnostics, exact));
    CHECK(target_program.modules.empty());
    CHECK(has_diagnostic_code(target_diagnostics, "E_BACKEND_UNSUPPORTED"));

    // Host imports may be disallowed.
    LoadedProgram strict_program;
    rc::Diagnostics strict_diagnostics;
    LoaderOptions strict;
    strict.allow_unresolved_host_imports = false;
    CHECK(!rc::backend::load_and_link_rcs(container, strict_program,
                                          strict_diagnostics, strict));
    CHECK(strict_program.modules.empty());
    CHECK(has_diagnostic_code(strict_diagnostics, "E_BACKEND_UNSUPPORTED"));
}

TestModuleSpec simple_module(std::uint32_t id, std::uint16_t target,
                             std::uint32_t rank, const std::string& function_name) {
    TestModuleSpec spec;
    spec.module_id = id;
    spec.target_id = target;
    spec.init_rank = rank;
    TestFunction function;
    function.name = function_name;
    spec.functions.push_back(function);
    return spec;
}

TestFunction make_function(const std::string& name, bool exported = false,
                           std::uint32_t arity = 0) {
    TestFunction function;
    function.name = name;
    function.exported = exported;
    function.parameter_count = arity;
    return function;
}

TestGlobal make_global(const std::string& name, bool exported = false,
                       std::uint64_t type_id = kIntTypeId,
                       rcif::GlobalInitKind init_kind = rcif::GlobalInitKind::Zero,
                       std::uint64_t init_ref = 0) {
    TestGlobal global;
    global.name = name;
    global.exported = exported;
    global.type_id = type_id;
    global.init_kind = init_kind;
    global.init_ref = init_ref;
    return global;
}

TestImport make_import(const std::string& provider, const std::string& name,
                       RcsImportKind kind = RcsImportKind::Func,
                       std::uint32_t arity = 0,
                       std::uint64_t expected_type = kIntTypeId) {
    TestImport import;
    import.provider = provider;
    import.name = name;
    import.kind = kind;
    import.arity = arity;
    import.expected_type = expected_type;
    return import;
}

bool load_should_succeed(const Bytes& container, LoadedProgram& program,
                         const LoaderOptions& options = {}) {
    program = LoadedProgram{};
    rc::Diagnostics diagnostics;
    const bool ok =
        rc::backend::load_and_link_rcs(container, program, diagnostics, options);
    if (!ok || diagnostics.has_errors()) {
        if (ok) {
            std::cerr << "successful load added diagnostics:\n"
                      << diagnostics.format("<test>");
        } else {
            std::cerr << "expected successful load:\n"
                      << diagnostics.format("<test>");
        }
        return false;
    }
    return true;
}

bool load_should_fail(const Bytes& container, const LoaderOptions& options,
                      const std::string& expected_code) {
    LoadedProgram program;
    program.options.target_id = 3;
    program.abi_major = 0xBEEF;
    program.abi_minor = 0xCAFE;
    program.compiler_version = 1234;
    program.isa_version = 5678;
    program.modules.resize(2);
    program.excluded_modules.resize(1);
    program.init_order.push_back(99);
    program.global_symbols.resize(1);
    program.unresolved_imports.resize(1);

    rc::Diagnostics diagnostics;
    const bool ok =
        rc::backend::load_and_link_rcs(container, program, diagnostics, options);
    if (ok) {
        std::cerr << "expected load failure but the load succeeded\n";
        return false;
    }
    if (!has_diagnostic_code(diagnostics, expected_code)) {
        std::cerr << "expected diagnostic " << expected_code << " but got:\n"
                  << diagnostics.format("<test>");
        return false;
    }
    const bool cleared = program.modules.empty() &&
                         program.excluded_modules.empty() &&
                         program.init_order.empty() &&
                         program.global_symbols.empty() &&
                         program.unresolved_imports.empty() &&
                         program.abi_major == 0 && program.abi_minor == 0 &&
                         program.compiler_version == 0 && program.isa_version == 0 &&
                         program.options.target_id == 0;
    if (!cleared) {
        std::cerr << "a failed load did not clear every output field\n";
    }
    return cleared;
}

std::vector<std::uint32_t> init_order_ids(const LoadedProgram& program) {
    std::vector<std::uint32_t> ids;
    for (std::uint32_t index : program.init_order) {
        ids.push_back(program.modules[index].module_id);
    }
    return ids;
}

// ---------------------------------------------------------------------------
// Target selection and module selection
// ---------------------------------------------------------------------------

void test_target_selection() {
    RcsModule common;
    RcsModule exact;
    CHECK(build_test_module(simple_module(1, 0, 0, "common"), common));
    CHECK(build_test_module(simple_module(2, 2, 0, "exact"), exact));

    Bytes container;
    CHECK(make_container({common, exact}, {},
                         {make_target(0), make_target(2)}, container));
    LoadedProgram program;
    CHECK(load_should_succeed(container, program));
    CHECK(program.modules.size() == 1);
    CHECK(program.excluded_modules.size() == 1);
    if (program.modules.size() == 1) {
        CHECK(program.modules[0].module_id == 1);
        CHECK(program.modules[0].symbols.size() == 1);
        if (program.modules[0].symbols.size() == 1) {
            CHECK(program.modules[0].symbols[0].name == "common");
        }
    }
    if (program.excluded_modules.size() == 1) {
        CHECK(program.excluded_modules[0].module_id == 2);
        CHECK(program.excluded_modules[0].target_id == 2);
        CHECK(program.excluded_modules[0].container_index == 1);
    }

    LoaderOptions target_two;
    target_two.target_id = 2;
    LoadedProgram exact_program;
    CHECK(load_should_succeed(container, exact_program, target_two));
    CHECK(exact_program.modules.size() == 2);
    CHECK(exact_program.excluded_modules.empty());
    CHECK((init_order_ids(exact_program) ==
           std::vector<std::uint32_t>{1, 2}));
    if (exact_program.modules.size() == 2) {
        CHECK(exact_program.modules[0].module_id == 1);
        CHECK(exact_program.modules[0].module_index == 0);
        CHECK(exact_program.modules[1].module_id == 2);
        CHECK(exact_program.modules[1].module_index == 1);
        CHECK(exact_program.modules[1].container_index == 1);
        CHECK(exact_program.modules[1].target_id == 2);
    }

    LoaderOptions target_one;
    target_one.target_id = 1;
    CHECK(load_should_fail(container, target_one, "E_BACKEND_UNSUPPORTED"));

    // An exact-only container: selecting target 0 leaves nothing selected;
    // selecting target 2 needs a TARGETS entry that is not present.
    Bytes exact_only;
    CHECK(make_container({exact}, {}, {make_target(0)}, exact_only));
    CHECK(load_should_fail(exact_only, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    CHECK(load_should_fail(exact_only, target_two, "E_BACKEND_UNSUPPORTED"));

    // An exact-target-only container needs only its own target entry.
    Bytes exact_only_target_two;
    CHECK(make_container({exact}, {}, {make_target(2)}, exact_only_target_two));
    LoadedProgram exact_only_program;
    CHECK(load_should_succeed(exact_only_target_two, exact_only_program,
                              target_two));
    CHECK(exact_only_program.modules.size() == 1);
    if (exact_only_program.modules.size() == 1) {
        CHECK(exact_only_program.modules[0].module_id == 2);
        CHECK(exact_only_program.modules[0].target_id == 2);
    }
    CHECK(exact_only_program.excluded_modules.empty());

    // Common modules are selected even for an exact target, but the common
    // target entry is then required.
    Bytes no_common_entry;
    CHECK(make_container({common}, {}, {make_target(2)}, no_common_entry));
    CHECK(load_should_fail(no_common_entry, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));
    CHECK(load_should_fail(no_common_entry, target_two, "E_BACKEND_UNSUPPORTED"));

    RcsTargetEntry bad_target = make_target(0);
    bad_target.pointer_size = 4;
    Bytes bad_pointer;
    CHECK(make_container({common}, {}, {bad_target}, bad_pointer));
    CHECK(load_should_fail(bad_pointer, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));

    bad_target = make_target(0);
    bad_target.feature_bits = 1;
    Bytes bad_features;
    CHECK(make_container({common}, {}, {bad_target}, bad_features));
    CHECK(load_should_fail(bad_features, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));

    bad_target = make_target(0);
    bad_target.reserved = 1;
    Bytes bad_reserved;
    CHECK(make_container({common}, {}, {bad_target}, bad_reserved));
    CHECK(load_should_fail(bad_reserved, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));

    // A function header target_id must be common (0) or the module target.
    Bytes code = test_section(exact, RcsModuleSectionId::Code);
    const std::size_t function_count = t_read_u32(code, 4);
    const std::size_t headers_start =
        8 + function_count * rc::backend::kRcsCodeFunctionTableEntrySize;
    t_write_u32(code, headers_start + 24, 3);
    Bytes bad_function_target = container;
    CHECK(patch_module_section(bad_function_target, 1, RcsModuleSectionId::Code,
                               code));
    CHECK(load_should_fail(bad_function_target, target_two,
                           "E_BACKEND_UNSUPPORTED"));

    t_write_u32(code, headers_start + 24, 2);
    Bytes good_function_target = container;
    CHECK(patch_module_section(good_function_target, 1, RcsModuleSectionId::Code,
                               code));
    LoadedProgram target_specific;
    CHECK(load_should_succeed(good_function_target, target_specific, target_two));
    CHECK(target_specific.modules.size() == 2);

    // Common modules are not automatically initialized before exact modules;
    // (init_rank, module_id) decides.  The exact module has the lower id here.
    RcsModule higher_id_common;
    RcsModule lower_id_exact;
    CHECK(build_test_module(simple_module(9, 0, 0, "common9"), higher_id_common));
    CHECK(build_test_module(simple_module(5, 2, 0, "exact5"), lower_id_exact));
    Bytes rank_container;
    CHECK(make_container({higher_id_common, lower_id_exact}, {},
                         {make_target(0), make_target(2)}, rank_container));
    LoadedProgram rank_program;
    CHECK(load_should_succeed(rank_container, rank_program, target_two));
    CHECK((init_order_ids(rank_program) ==
           std::vector<std::uint32_t>{5, 9}));
}

// ---------------------------------------------------------------------------
// Dependency and init_rank order
// ---------------------------------------------------------------------------

void test_init_order() {
    struct Plan {
        std::uint32_t id;
        std::uint32_t rank;
        const char* name;
    };
    const std::vector<Plan> plans = {
        {10, 2, "f10"}, {20, 1, "f20"}, {30, 1, "f30"},
        {40, 0, "f40"}, {5, 1, "f5"}};
    std::vector<RcsModule> modules;
    for (const Plan& plan : plans) {
        RcsModule module;
        CHECK(build_test_module(simple_module(plan.id, 0, plan.rank, plan.name),
                                module));
        modules.push_back(std::move(module));
    }
    const std::vector<RcsDependency> dependencies = {
        RcsDependency{10, 30}, RcsDependency{30, 20}};
    Bytes container;
    CHECK(make_container(modules, dependencies, {make_target(0)}, container));
    LoadedProgram program;
    CHECK(load_should_succeed(container, program));
    CHECK(program.modules.size() == 5);
    CHECK((init_order_ids(program) ==
           std::vector<std::uint32_t>{40, 5, 20, 30, 10}));
    CHECK((program.init_order ==
           std::vector<std::uint32_t>{3, 4, 1, 2, 0}));

    LoadedProgram second;
    CHECK(load_should_succeed(container, second));
    CHECK(program_text(program) == program_text(second));

    std::vector<RcsDependency> cycle = dependencies;
    cycle.push_back(RcsDependency{20, 30});
    Bytes cycle_container;
    CHECK(make_container(modules, cycle, {make_target(0)}, cycle_container));
    CHECK(load_should_fail(cycle_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    std::vector<RcsDependency> unknown = dependencies;
    unknown.push_back(RcsDependency{10, 777});
    Bytes unknown_container;
    CHECK(make_container(modules, unknown, {make_target(0)}, unknown_container));
    CHECK(load_should_fail(unknown_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // A dependency that touches an unselected module is ignored.
    RcsModule exact;
    CHECK(build_test_module(simple_module(99, 2, 0, "f99"), exact));
    std::vector<RcsModule> all_modules = modules;
    all_modules.push_back(exact);
    Bytes unselected_dependency;
    CHECK(make_container(all_modules, {RcsDependency{5, 99}},
                         {make_target(0), make_target(2)},
                         unselected_dependency));
    LoadedProgram target_zero;
    CHECK(load_should_succeed(unselected_dependency, target_zero));
    CHECK((init_order_ids(target_zero) ==
           std::vector<std::uint32_t>{40, 5, 20, 30, 10}));
    CHECK(target_zero.modules.size() == 5);
    CHECK(target_zero.excluded_modules.size() == 1);

    LoaderOptions target_two;
    target_two.target_id = 2;
    LoadedProgram target_two_program;
    CHECK(load_should_succeed(unselected_dependency, target_two_program,
                              target_two));
    CHECK((init_order_ids(target_two_program) ==
           std::vector<std::uint32_t>{40, 99, 5, 20, 30, 10}));
    CHECK(target_two_program.modules.size() == 6);
    CHECK(target_two_program.excluded_modules.empty());
}

// ---------------------------------------------------------------------------
// Imports, weak/global symbols, resolution failures
// ---------------------------------------------------------------------------

void test_imports() {
    RcsModule provider_a;
    {
        TestModuleSpec spec;
        spec.module_id = 1;
        spec.functions.push_back(make_function("f", true, 0));
        spec.globals.push_back(make_global("g", true));
        CHECK(build_test_module(spec, provider_a));
    }
    RcsModule importer;
    {
        TestModuleSpec spec;
        spec.module_id = 2;
        spec.imports.push_back(make_import("", "f", RcsImportKind::Func, 0));
        spec.imports.push_back(
            make_import("", "g", RcsImportKind::Global, 0, kIntTypeId));
        CHECK(build_test_module(spec, importer));
    }
    Bytes container;
    CHECK(make_container({provider_a, importer}, {}, {make_target(0)}, container));
    LoadedProgram program;
    CHECK(load_should_succeed(container, program));
    CHECK(program.modules.size() == 2);
    CHECK(program.global_symbols.size() == 2);
    if (program.modules.size() == 2) {
        const LoadedModule& a = program.modules[0];
        const LoadedModule& b = program.modules[1];
        CHECK(a.module_id == 1);
        CHECK(b.module_id == 2);
        CHECK(a.local_symbols.empty());
        CHECK(a.symbols.size() == 2);
        if (a.symbols.size() == 2) {
            CHECK(a.symbols[0].name == "f");
            CHECK(a.symbols[0].binding == RcsSymbolBinding::Global);
            CHECK(a.symbols[1].name == "g");
            CHECK(a.symbols[1].binding == RcsSymbolBinding::Global);
        }
        CHECK(b.imports.size() == 2);
        if (b.imports.size() == 2) {
            const LoadedImport& f = b.imports[0];
            CHECK(f.kind == RcsImportKind::Func);
            CHECK(f.resolution == LoadedImportResolution::ResolvedSymbol);
            CHECK(f.provider_module_index == 0);
            CHECK(f.provider_module_id == 1);
            CHECK(f.provider_symbol_index == 0);
            CHECK(f.provider_binding == RcsSymbolBinding::Global);
            CHECK(f.provider_function == 0);
            CHECK(f.provider_global == rc::backend::kLoadedNoIndex);
            const LoadedImport& g = b.imports[1];
            CHECK(g.kind == RcsImportKind::Global);
            CHECK(g.resolution == LoadedImportResolution::ResolvedSymbol);
            CHECK(g.provider_module_index == 0);
            CHECK(g.provider_module_id == 1);
            CHECK(g.provider_symbol_index == 1);
            CHECK(g.provider_binding == RcsSymbolBinding::Global);
            CHECK(g.provider_function == rc::backend::kLoadedNoIndex);
            CHECK(g.provider_global == 0);
        }
    }
    if (program.global_symbols.size() == 2) {
        CHECK(program.global_symbols[0].name == "f");
        CHECK(program.global_symbols[0].kind == RcsSymbolKind::Func);
        CHECK(program.global_symbols[0].binding == RcsSymbolBinding::Global);
        CHECK(program.global_symbols[0].definition_index == 0);
        CHECK(program.global_symbols[1].name == "g");
        CHECK(program.global_symbols[1].kind == RcsSymbolKind::Global);
        CHECK(program.global_symbols[1].binding == RcsSymbolBinding::Global);
        CHECK(program.global_symbols[1].definition_index == 0);
    }

    // Host import: unresolved host is allowed or rejected by option.
    RcsModule host_module;
    {
        TestModuleSpec spec;
        spec.module_id = 7;
        spec.imports.push_back(make_import("host", "print", RcsImportKind::Func, 1));
        CHECK(build_test_module(spec, host_module));
    }
    Bytes host_container;
    CHECK(make_container({host_module}, {}, {make_target(0)}, host_container));
    LoadedProgram host_program;
    CHECK(load_should_succeed(host_container, host_program));
    CHECK(host_program.modules.size() == 1);
    if (host_program.modules.size() == 1) {
        CHECK(host_program.modules[0].imports.size() == 1);
        if (host_program.modules[0].imports.size() == 1) {
            const LoadedImport& import = host_program.modules[0].imports[0];
            CHECK(import.name == "host::print");
            CHECK(import.resolution == LoadedImportResolution::UnresolvedHost);
            CHECK(import.provider_module_index == rc::backend::kLoadedNoIndex);
        }
    }
    CHECK(host_program.unresolved_imports.size() == 1);
    if (host_program.unresolved_imports.size() == 1) {
        CHECK(host_program.unresolved_imports[0].name == "host::print");
        CHECK(host_program.unresolved_imports[0].host);
    }
    LoaderOptions strict;
    strict.allow_unresolved_host_imports = false;
    CHECK(load_should_fail(host_container, strict, "E_BACKEND_UNSUPPORTED"));

    // Missing non-host import.
    RcsModule missing_module;
    {
        TestModuleSpec spec;
        spec.module_id = 8;
        spec.imports.push_back(make_import("", "missing", RcsImportKind::Func, 0));
        CHECK(build_test_module(spec, missing_module));
    }
    Bytes missing_container;
    CHECK(make_container({missing_module}, {}, {make_target(0)}, missing_container));
    CHECK(load_should_fail(missing_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // A local symbol never satisfies an import.
    RcsModule local_provider;
    {
        TestModuleSpec spec;
        spec.module_id = 1;
        spec.functions.push_back(make_function("local_only", false, 0));
        CHECK(build_test_module(spec, local_provider));
    }
    RcsModule local_importer;
    {
        TestModuleSpec spec;
        spec.module_id = 2;
        spec.imports.push_back(
            make_import("", "local_only", RcsImportKind::Func, 0));
        CHECK(build_test_module(spec, local_importer));
    }
    Bytes local_container;
    CHECK(make_container({local_provider, local_importer}, {},
                         {make_target(0)}, local_container));
    CHECK(load_should_fail(local_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // A local definition with the same name as a global definition: the
    // import resolves only to the global definition.
    RcsModule local_same;
    {
        TestModuleSpec spec;
        spec.module_id = 1;
        spec.functions.push_back(make_function("f", false, 0));
        CHECK(build_test_module(spec, local_same));
    }
    RcsModule global_same;
    {
        TestModuleSpec spec;
        spec.module_id = 3;
        spec.functions.push_back(make_function("f", true, 0));
        CHECK(build_test_module(spec, global_same));
    }
    RcsModule same_importer;
    {
        TestModuleSpec spec;
        spec.module_id = 4;
        spec.imports.push_back(make_import("", "f", RcsImportKind::Func, 0));
        CHECK(build_test_module(spec, same_importer));
    }
    Bytes same_container;
    CHECK(make_container({local_same, global_same, same_importer}, {},
                         {make_target(0)}, same_container));
    LoadedProgram same_program;
    CHECK(load_should_succeed(same_container, same_program));
    CHECK(same_program.modules.size() == 3);
    if (same_program.modules.size() == 3) {
        CHECK(same_program.modules[0].local_symbols.size() == 1);
        CHECK(same_program.modules[2].imports.size() == 1);
        if (same_program.modules[2].imports.size() == 1) {
            const LoadedImport& import = same_program.modules[2].imports[0];
            CHECK(import.resolution == LoadedImportResolution::ResolvedSymbol);
            CHECK(import.provider_module_index == 1);
            CHECK(import.provider_module_id == 3);
            CHECK(import.provider_function == 0);
        }
    }
    CHECK(same_program.global_symbols.size() == 1);
    if (same_program.global_symbols.size() == 1) {
        CHECK(same_program.global_symbols[0].module_id == 3);
    }

    // Ambiguous strong definitions fail before any import is resolved.
    RcsModule duplicate_a;
    RcsModule duplicate_b;
    {
        TestModuleSpec spec;
        spec.module_id = 1;
        spec.functions.push_back(make_function("dup", true, 0));
        CHECK(build_test_module(spec, duplicate_a));
    }
    {
        TestModuleSpec spec;
        spec.module_id = 2;
        spec.functions.push_back(make_function("dup", true, 0));
        CHECK(build_test_module(spec, duplicate_b));
    }
    Bytes duplicate_container;
    CHECK(make_container({duplicate_a, duplicate_b}, {}, {make_target(0)},
                         duplicate_container));
    CHECK(load_should_fail(duplicate_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // Weak rules.
    RcsModule weak_a = duplicate_a;
    CHECK(update_symbol_entry(weak_a, 0, [](RcsSymbolEntry& entry) {
        entry.binding = RcsSymbolBinding::Weak;
    }));
    RcsModule weak_b = duplicate_b;
    CHECK(update_symbol_entry(weak_b, 0, [](RcsSymbolEntry& entry) {
        entry.binding = RcsSymbolBinding::Weak;
    }));
    RcsModule dup_importer;
    {
        TestModuleSpec spec;
        spec.module_id = 3;
        spec.imports.push_back(make_import("", "dup", RcsImportKind::Func, 0));
        CHECK(build_test_module(spec, dup_importer));
    }

    // GLOBAL beats WEAK.
    Bytes weak_strong_container;
    CHECK(make_container({weak_a, duplicate_b, dup_importer}, {},
                         {make_target(0)}, weak_strong_container));
    LoadedProgram weak_strong_program;
    CHECK(load_should_succeed(weak_strong_container, weak_strong_program));
    CHECK(weak_strong_program.global_symbols.size() == 1);
    if (weak_strong_program.global_symbols.size() == 1) {
        CHECK(weak_strong_program.global_symbols[0].module_id == 2);
        CHECK(weak_strong_program.global_symbols[0].binding ==
              RcsSymbolBinding::Global);
    }
    if (weak_strong_program.modules.size() == 3) {
        const LoadedImport& import = weak_strong_program.modules[2].imports[0];
        CHECK(import.provider_module_index == 1);
        CHECK(import.provider_module_id == 2);
        CHECK(import.provider_binding == RcsSymbolBinding::Global);
    }

    // WEAK + WEAK is an error.
    Bytes weak_weak_container;
    CHECK(make_container({weak_a, weak_b, dup_importer}, {},
                         {make_target(0)}, weak_weak_container));
    CHECK(load_should_fail(weak_weak_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // A lone WEAK definition can satisfy an import.
    Bytes weak_only_container;
    CHECK(make_container({weak_a, dup_importer}, {}, {make_target(0)},
                         weak_only_container));
    LoadedProgram weak_only_program;
    CHECK(load_should_succeed(weak_only_container, weak_only_program));
    CHECK(weak_only_program.global_symbols.size() == 1);
    if (weak_only_program.global_symbols.size() == 1) {
        CHECK(weak_only_program.global_symbols[0].module_id == 1);
        CHECK(weak_only_program.global_symbols[0].binding ==
              RcsSymbolBinding::Weak);
    }
    if (weak_only_program.modules.size() == 2) {
        const LoadedImport& import = weak_only_program.modules[1].imports[0];
        CHECK(import.resolution == LoadedImportResolution::ResolvedSymbol);
        CHECK(import.provider_module_id == 1);
        CHECK(import.provider_binding == RcsSymbolBinding::Weak);
    }

    // Type imports are not part of stage 1.
    RcsModule type_import;
    {
        TestModuleSpec spec;
        spec.module_id = 9;
        spec.imports.push_back(
            make_import("", "T", RcsImportKind::Type, 0, kIntTypeId));
        CHECK(build_test_module(spec, type_import));
    }
    Bytes type_import_container;
    CHECK(make_container({type_import}, {}, {make_target(0)},
                         type_import_container));
    CHECK(load_should_fail(type_import_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // Arity mismatch between import and provider.
    RcsModule zero_arity;
    {
        TestModuleSpec spec;
        spec.module_id = 1;
        spec.functions.push_back(make_function("f", true, 0));
        CHECK(build_test_module(spec, zero_arity));
    }
    RcsModule one_arity_import;
    {
        TestModuleSpec spec;
        spec.module_id = 2;
        spec.imports.push_back(make_import("", "f", RcsImportKind::Func, 1));
        CHECK(build_test_module(spec, one_arity_import));
    }
    Bytes arity_container;
    CHECK(make_container({zero_arity, one_arity_import}, {},
                         {make_target(0)}, arity_container));
    CHECK(load_should_fail(arity_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // Import expected_type must exist in the importing module's TYPES.
    RcsModule missing_type_import = one_arity_import;
    CHECK(update_import_entry(missing_type_import, 0, [](RcsImportEntry& entry) {
        entry.expected_type = 9999;
    }));
    Bytes missing_type_container;
    CHECK(make_container({zero_arity, missing_type_import}, {},
                         {make_target(0)}, missing_type_container));
    CHECK(load_should_fail(missing_type_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // Global import type kind must match the provider global.
    RcsModule global_provider;
    {
        TestModuleSpec spec;
        spec.module_id = 1;
        spec.globals.push_back(make_global("g", true));
        CHECK(build_test_module(spec, global_provider));
    }
    RcsModule global_importer;
    {
        TestModuleSpec spec;
        spec.module_id = 2;
        spec.imports.push_back(
            make_import("", "g", RcsImportKind::Global, 0, kIntTypeId));
        CHECK(build_test_module(spec, global_importer));
    }
    CHECK(update_import_entry(global_importer, 0, [](RcsImportEntry& entry) {
        entry.expected_type = static_cast<std::uint32_t>(kVoidTypeId);
    }));
    Bytes global_kind_container;
    CHECK(make_container({global_provider, global_importer}, {},
                         {make_target(0)}, global_kind_container));
    CHECK(load_should_fail(global_kind_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // A function symbol's type must be a function type with matching arity.
    RcsModule wrong_function_type = provider_a;
    CHECK(update_symbol_entry(wrong_function_type, 0, [](RcsSymbolEntry& entry) {
        entry.type_id = static_cast<std::uint32_t>(kIntTypeId);
    }));
    Bytes wrong_function_type_container;
    CHECK(make_container({wrong_function_type}, {}, {make_target(0)},
                         wrong_function_type_container));
    CHECK(load_should_fail(wrong_function_type_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));
}

// ---------------------------------------------------------------------------
// Symbols, type/const symbols, hidden init, globals
// ---------------------------------------------------------------------------

void test_symbol_metadata() {
    RcsModule module;
    {
        TestModuleSpec spec;
        spec.module_id = 1;
        spec.functions.push_back(make_function("zeta", true, 0));
        spec.globals.push_back(make_global("alpha", true));
        CHECK(build_test_module(spec, module));
    }
    Bytes container;
    CHECK(make_container({module}, {}, {make_target(0)}, container));
    LoadedProgram program;
    CHECK(load_should_succeed(container, program));
    CHECK(program.global_symbols.size() == 2);
    if (program.global_symbols.size() == 2) {
        CHECK(program.global_symbols[0].name == "alpha");
        CHECK(program.global_symbols[0].kind == RcsSymbolKind::Global);
        CHECK(program.global_symbols[0].binding == RcsSymbolBinding::Global);
        CHECK(program.global_symbols[0].definition_index == 0);
        CHECK(program.global_symbols[1].name == "zeta");
        CHECK(program.global_symbols[1].kind == RcsSymbolKind::Func);
        CHECK(program.global_symbols[1].binding == RcsSymbolBinding::Global);
        CHECK(program.global_symbols[1].definition_index == 0);
    }
    CHECK(program.modules.size() == 1);
    if (program.modules.size() == 1) {
        CHECK(program.modules[0].local_symbols.empty());
    }

    RcsModule mixed;
    {
        TestModuleSpec spec;
        spec.module_id = 2;
        spec.functions.push_back(make_function("loc", false, 0));
        spec.globals.push_back(make_global("glob", true));
        CHECK(build_test_module(spec, mixed));
    }
    Bytes mixed_container;
    CHECK(make_container({mixed}, {}, {make_target(0)}, mixed_container));
    LoadedProgram mixed_program;
    CHECK(load_should_succeed(mixed_container, mixed_program));
    CHECK(mixed_program.global_symbols.size() == 1);
    if (mixed_program.global_symbols.size() == 1) {
        CHECK(mixed_program.global_symbols[0].name == "glob");
    }
    if (mixed_program.modules.size() == 1) {
        CHECK((mixed_program.modules[0].local_symbols ==
               std::vector<std::uint32_t>{0}));
    }

    // Append D39 Type and Const symbols after the function symbol.
    RcsModule typed = mixed;
    {
        const std::size_t names_size =
            test_section(typed, RcsModuleSectionId::Names).size();
        std::vector<RcsSymbolEntry> entries = rc::format::decodeRcsSymbolTable(
            test_section(typed, RcsModuleSectionId::Symbols),
            test_section(typed, RcsModuleSectionId::Symbols).size() /
                rc::format::kRcsSymbolEntrySize,
            names_size);
        CHECK(entries.size() == 2);
        if (entries.size() == 2) {
            RcsSymbolEntry type_entry = entries[0];
            type_entry.kind = RcsSymbolKind::Type;
            type_entry.binding = RcsSymbolBinding::Local;
            type_entry.type_id = static_cast<std::uint32_t>(kVoidTypeId);
            type_entry.def_section =
                static_cast<std::uint32_t>(RcsModuleSectionId::Types);
            type_entry.def_offset = 0;
            type_entry.flags = 0;
            CHECK(append_symbol_entry(typed, type_entry));

            RcsSymbolEntry const_entry = entries[0];
            const_entry.kind = RcsSymbolKind::Const;
            const_entry.binding = RcsSymbolBinding::Local;
            const_entry.type_id = static_cast<std::uint32_t>(kIntTypeId);
            const_entry.def_section =
                static_cast<std::uint32_t>(RcsModuleSectionId::Const);
            const_entry.def_offset = 0;
            const_entry.flags = 0;
            CHECK(append_symbol_entry(typed, const_entry));
        }
    }
    Bytes typed_container;
    CHECK(make_container({typed}, {}, {make_target(0)}, typed_container));
    LoadedProgram typed_program;
    CHECK(load_should_succeed(typed_container, typed_program));
    if (typed_program.modules.size() == 1) {
        const LoadedModule& loaded = typed_program.modules[0];
        CHECK(loaded.symbols.size() == 4);
        if (loaded.symbols.size() == 4) {
            CHECK(loaded.symbols[2].kind == RcsSymbolKind::Type);
            CHECK(loaded.symbols[2].has_definition);
            CHECK(loaded.symbols[2].definition_index == 0);
            CHECK(loaded.symbols[3].kind == RcsSymbolKind::Const);
            CHECK(!loaded.symbols[3].has_definition);
            CHECK(loaded.symbols[3].definition_index ==
                  rc::backend::kLoadedNoIndex);
        }
    }

    // Function symbol def_offset must point at the function header.
    RcsModule offset_module;
    {
        TestModuleSpec spec;
        spec.module_id = 3;
        spec.functions.push_back(make_function("f", false, 0));
        CHECK(build_test_module(spec, offset_module));
    }
    CHECK(update_symbol_entry(offset_module, 0, [](RcsSymbolEntry& entry) {
        entry.def_offset = 72; // first instruction stream, not the header
    }));
    Bytes offset_container;
    CHECK(make_container({offset_module}, {}, {make_target(0)}, offset_container));
    CHECK(load_should_fail(offset_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    RcsModule section_module;
    {
        TestModuleSpec spec;
        spec.module_id = 4;
        spec.functions.push_back(make_function("f", false, 0));
        CHECK(build_test_module(spec, section_module));
    }
    CHECK(update_symbol_entry(section_module, 0, [](RcsSymbolEntry& entry) {
        entry.def_section = static_cast<std::uint32_t>(RcsModuleSectionId::Const);
    }));
    Bytes section_container;
    CHECK(make_container({section_module}, {}, {make_target(0)}, section_container));
    CHECK(load_should_fail(section_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    RcsModule type_module;
    {
        TestModuleSpec spec;
        spec.module_id = 5;
        spec.functions.push_back(make_function("f", false, 0));
        CHECK(build_test_module(spec, type_module));
    }
    CHECK(update_symbol_entry(type_module, 0, [](RcsSymbolEntry& entry) {
        entry.type_id = static_cast<std::uint32_t>(kIntTypeId);
    }));
    Bytes type_container;
    CHECK(make_container({type_module}, {}, {make_target(0)}, type_container));
    CHECK(load_should_fail(type_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    RcsModule arity_mismatch;
    {
        TestModuleSpec spec;
        spec.module_id = 11;
        spec.functions.push_back(make_function("f0", false, 0));
        spec.functions.push_back(make_function("f1", false, 1));
        CHECK(build_test_module(spec, arity_mismatch));
    }
    CHECK(update_symbol_entry(arity_mismatch, 0, [](RcsSymbolEntry& entry) {
        entry.type_id = static_cast<std::uint32_t>(function_type_id(1));
    }));
    Bytes arity_mismatch_container;
    CHECK(make_container({arity_mismatch}, {}, {make_target(0)},
                         arity_mismatch_container));
    CHECK(load_should_fail(arity_mismatch_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // Global symbol type_id must match its GLOBALS record.
    RcsModule global_typed;
    {
        TestModuleSpec spec;
        spec.module_id = 6;
        spec.functions.push_back(make_function("f", false, 0));
        spec.globals.push_back(make_global("g", true));
        CHECK(build_test_module(spec, global_typed));
    }
    CHECK(update_symbol_entry(global_typed, 1, [](RcsSymbolEntry& entry) {
        entry.type_id = static_cast<std::uint32_t>(kVoidTypeId);
    }));
    Bytes global_typed_container;
    CHECK(make_container({global_typed}, {}, {make_target(0)},
                         global_typed_container));
    CHECK(load_should_fail(global_typed_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    RcsModule global_record_type;
    {
        TestModuleSpec spec;
        spec.module_id = 7;
        spec.functions.push_back(make_function("f", false, 0));
        spec.globals.push_back(make_global("g", true));
        CHECK(build_test_module(spec, global_record_type));
    }
    CHECK(update_global_entry(global_record_type, 0, [](rcif::Global& global) {
        global.type_id = 9999;
    }));
    Bytes global_record_type_container;
    CHECK(make_container({global_record_type}, {}, {make_target(0)},
                         global_record_type_container));
    CHECK(load_should_fail(global_record_type_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    RcsModule global_flags;
    {
        TestModuleSpec spec;
        spec.module_id = 8;
        spec.functions.push_back(make_function("f", false, 0));
        spec.globals.push_back(make_global("g", true));
        CHECK(build_test_module(spec, global_flags));
    }
    CHECK(update_global_entry(global_flags, 0, [](rcif::Global& global) {
        global.flags = 1;
    }));
    Bytes global_flags_container;
    CHECK(make_container({global_flags}, {}, {make_target(0)},
                         global_flags_container));
    CHECK(load_should_fail(global_flags_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // Hidden symbol_id 0 init function, deduplicated init refs.
    RcsModule hidden;
    {
        TestModuleSpec spec;
        spec.module_id = 9;
        spec.hidden_init = true;
        spec.functions.push_back(make_function("f", false, 0));
        spec.globals.push_back(make_global("g1", false, kIntTypeId,
                                           rcif::GlobalInitKind::Function, 1));
        spec.globals.push_back(make_global("g2", false, kIntTypeId,
                                           rcif::GlobalInitKind::Function, 1));
        CHECK(build_test_module(spec, hidden));
    }
    Bytes hidden_container;
    CHECK(make_container({hidden}, {}, {make_target(0)}, hidden_container));
    LoadedProgram hidden_program;
    CHECK(load_should_succeed(hidden_container, hidden_program));
    if (hidden_program.modules.size() == 1) {
        const LoadedModule& loaded = hidden_program.modules[0];
        CHECK(loaded.functions.size() == 2);
        CHECK(loaded.hidden_init_function == 1);
        CHECK((loaded.init_functions == std::vector<std::uint32_t>{1}));
        CHECK(loaded.symbols.size() == 3);
        CHECK(loaded.globals.size() == 2);
        if (loaded.functions.size() == 2) {
            CHECK(loaded.functions[1].hidden_init);
            CHECK(loaded.functions[1].symbol_id == 0);
        }
    }

    RcsModule hidden_bad_ref = hidden;
    CHECK(update_global_entry(hidden_bad_ref, 0, [](rcif::Global& global) {
        global.init_ref = 0; // a symbol-bearing function, not the hidden init
    }));
    Bytes hidden_bad_ref_container;
    CHECK(make_container({hidden_bad_ref}, {}, {make_target(0)},
                         hidden_bad_ref_container));
    CHECK(load_should_fail(hidden_bad_ref_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    RcsModule hidden_bad_const = hidden;
    CHECK(update_global_entry(hidden_bad_const, 0, [](rcif::Global& global) {
        global.init_kind = rcif::GlobalInitKind::Const;
        global.init_ref = 99;
    }));
    Bytes hidden_bad_const_container;
    CHECK(make_container({hidden_bad_const}, {}, {make_target(0)},
                         hidden_bad_const_container));
    CHECK(load_should_fail(hidden_bad_const_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    RcsModule hidden_bad_header = hidden;
    {
        Bytes code = test_section(hidden_bad_header, RcsModuleSectionId::Code);
        const std::size_t function_count = t_read_u32(code, 4);
        const std::size_t headers_start =
            8 + function_count * rc::backend::kRcsCodeFunctionTableEntrySize;
        const std::size_t hidden_header =
            headers_start + rc::backend::kRcsCodeFunctionHeaderSize;
        t_write_u32(code, hidden_header + 8, 1); // hidden return_type_id
        test_section_mut(hidden_bad_header, RcsModuleSectionId::Code) = code;
    }
    Bytes hidden_bad_header_container;
    CHECK(make_container({hidden_bad_header}, {}, {make_target(0)},
                         hidden_bad_header_container));
    CHECK(load_should_fail(hidden_bad_header_container, LoaderOptions{},
                           "E_BACKEND_UNSUPPORTED"));

    // D17 symbol ids are not stored in D39: function symbols bind by
    // def_offset and global symbols bind by GLOBALS order.  Non-dense numeric
    // ids must still load.
    RcsModule non_dense;
    {
        TestModuleSpec spec;
        spec.module_id = 10;
        spec.functions.push_back(make_function("f", true, 0));
        spec.globals.push_back(make_global("g", true));
        CHECK(build_test_module(spec, non_dense));
    }
    {
        Bytes code = test_section(non_dense, RcsModuleSectionId::Code);
        const std::size_t function_count = t_read_u32(code, 4);
        const std::size_t headers_start =
            8 + function_count * rc::backend::kRcsCodeFunctionTableEntrySize;
        t_write_u32(code, headers_start + 4, 1000); // function header symbol_id
        test_section_mut(non_dense, RcsModuleSectionId::Code) = code;
    }
    CHECK(update_global_entry(non_dense, 0, [](rcif::Global& global) {
        global.symbol_id = 500;
    }));
    Bytes non_dense_container;
    CHECK(make_container({non_dense}, {}, {make_target(0)}, non_dense_container));
    LoadedProgram non_dense_program;
    CHECK(load_should_succeed(non_dense_container, non_dense_program));
    if (non_dense_program.modules.size() == 1) {
        const LoadedModule& loaded = non_dense_program.modules[0];
        CHECK(loaded.functions.size() == 1);
        if (loaded.functions.size() == 1) {
            CHECK(loaded.functions[0].symbol_id == 1000);
        }
        CHECK(loaded.globals.size() == 1);
        if (loaded.globals.size() == 1) {
            CHECK(loaded.globals[0].symbol_id == 500);
        }
    }
    CHECK(non_dense_program.global_symbols.size() == 2);
}

// ---------------------------------------------------------------------------
// CODE layout validation
// ---------------------------------------------------------------------------

void test_code_validation() {
    RcsModule base;
    {
        TestModuleSpec spec;
        spec.module_id = 1;
        spec.functions.push_back(make_function("f0", false, 0));
        spec.functions.push_back(make_function("f1", false, 0));
        CHECK(build_test_module(spec, base));
    }
    Bytes base_container;
    CHECK(make_container({base}, {}, {make_target(0)}, base_container));
    LoadedProgram base_program;
    CHECK(load_should_succeed(base_container, base_program));

    const Bytes base_code = test_section(base, RcsModuleSectionId::Code);
    auto expect_code_failure = [&](const Bytes& code, const char* code_name,
                                   const char* label) {
        Bytes bad = base_container;
        const bool patched =
            patch_module_section(bad, 0, RcsModuleSectionId::Code, code);
        const bool failed_as_expected =
            patched && load_should_fail(bad, LoaderOptions{}, code_name);
        if (!failed_as_expected) {
            std::cerr << "CODE mutation '" << label << "' did not fail as "
                      << code_name << '\n';
        }
        CHECK(patched);
        CHECK(failed_as_expected);
    };

    {
        Bytes code = base_code;
        t_write_u32(code, 0, 2);
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED", "code version");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 4, 3);
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED", "function count");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 8, 1);
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED", "table func id");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 8 + 4, 41);
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED", "table header offset");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 8 + 12, 5);
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED",
                            "table instruction count");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 40, 1); // function header func_id
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED", "header func id");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 40 + 32, 156); // function header code_offset
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED",
                            "header code offset");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 8 + 8, 145);
        t_write_u32(code, 40 + 32, 145);
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED", "code offset");
    }
    {
        Bytes code = base_code;
        code[136] = 1;
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED", "padding");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 40 + 36, 1);
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED", "exception count");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 40 + 40, 1);
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED", "function flags");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 40 + 24, 3);
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED", "function target");
    }
    {
        Bytes code = base_code;
        t_write_u32(code, 40 + 12, 1);
        expect_code_failure(code, "E_BACKEND_UNSUPPORTED",
                            "parameter count > max locals");
    }
    {
        Bytes code = base_code;
        code[144] = 0xFF;
        expect_code_failure(code, "E_BACKEND_VERIFY", "unknown opcode");
    }
    {
        Bytes code = base_code;
        code[145] = 0x80;
        expect_code_failure(code, "E_BACKEND_VERIFY", "reserved flags");
    }
    {
        Bytes code = base_code;
        code[144] = static_cast<std::uint8_t>(rc::format::RCSOpcode::JMP);
        t_write_u32(code, 144 + 4, 5);
        expect_code_failure(code, "E_BACKEND_VERIFY", "jump target");
    }
    CHECK(load_should_succeed(base_container, base_program));
}

// ---------------------------------------------------------------------------
// Container/module validation, codecs, malformed sections, empty inputs
// ---------------------------------------------------------------------------

void test_container_validation() {
    // Empty bytes.
    CHECK(load_should_fail(Bytes{}, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));

    // A structurally valid container with no modules.
    Bytes no_modules;
    CHECK(make_container({}, {}, {make_target(0)}, no_modules));
    CHECK(load_should_fail(no_modules, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));

    // A completely empty module (no functions/globals/imports/symbols).
    RcsModule empty_module;
    {
        TestModuleSpec spec;
        spec.module_id = 1;
        CHECK(build_test_module(spec, empty_module));
    }
    Bytes empty_module_container;
    CHECK(make_container({empty_module}, {}, {make_target(0)},
                         empty_module_container));
    LoadedProgram empty_program;
    CHECK(load_should_succeed(empty_module_container, empty_program));
    CHECK(empty_program.modules.size() == 1);
    if (empty_program.modules.size() == 1) {
        CHECK(empty_program.modules[0].functions.empty());
        CHECK(empty_program.modules[0].globals.empty());
        CHECK(empty_program.modules[0].symbols.empty());
        CHECK(empty_program.modules[0].imports.empty());
    }
    CHECK((empty_program.init_order == std::vector<std::uint32_t>{0}));

    // A module with a function and a host import, used for section mutations.
    RcsModule sample;
    {
        TestModuleSpec spec;
        spec.module_id = 2;
        spec.functions.push_back(make_function("f", false, 0));
        spec.imports.push_back(make_import("host", "print", RcsImportKind::Func, 0));
        CHECK(build_test_module(spec, sample));
    }
    Bytes sample_container;
    CHECK(make_container({sample}, {}, {make_target(0)}, sample_container));
    LoadedProgram sample_program;
    CHECK(load_should_succeed(sample_container, sample_program));

    const std::size_t names_size =
        test_section(sample, RcsModuleSectionId::Names).size();
    {
        Bytes bad = sample_container;
        std::vector<RcsSymbolEntry> entries = rc::format::decodeRcsSymbolTable(
            test_section(sample, RcsModuleSectionId::Symbols),
            test_section(sample, RcsModuleSectionId::Symbols).size() /
                rc::format::kRcsSymbolEntrySize,
            names_size);
        CHECK(!entries.empty());
        if (!entries.empty()) {
            entries[0].name_off = static_cast<std::uint32_t>(names_size + 1);
            Bytes payload = rc::format::encodeRcsSymbolTable(entries);
            CHECK(patch_module_section(bad, 0, RcsModuleSectionId::Symbols, payload));
            CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
        }
    }
    {
        Bytes bad = sample_container;
        std::vector<RcsImportEntry> entries = rc::format::decodeRcsImportTable(
            test_section(sample, RcsModuleSectionId::Imports), names_size);
        CHECK(!entries.empty());
        if (!entries.empty()) {
            entries[0].name_off = static_cast<std::uint32_t>(names_size + 1);
            Bytes payload = rc::format::encodeRcsImportTable(entries);
            CHECK(patch_module_section(bad, 0, RcsModuleSectionId::Imports, payload));
            CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
        }
    }
    {
        Bytes bad = sample_container;
        std::vector<RcsSymbolEntry> entries = rc::format::decodeRcsSymbolTable(
            test_section(sample, RcsModuleSectionId::Symbols),
            test_section(sample, RcsModuleSectionId::Symbols).size() /
                rc::format::kRcsSymbolEntrySize,
            names_size);
        CHECK(!entries.empty());
        if (!entries.empty()) {
            entries[0].name_off = static_cast<std::uint32_t>(names_size);
            entries[0].name_len = 0; // empty symbol name
            Bytes payload = rc::format::encodeRcsSymbolTable(entries);
            CHECK(patch_module_section(bad, 0, RcsModuleSectionId::Symbols, payload));
            CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
        }
    }
    {
        Bytes bad = sample_container;
        std::vector<RcsImportEntry> entries = rc::format::decodeRcsImportTable(
            test_section(sample, RcsModuleSectionId::Imports), names_size);
        CHECK(!entries.empty());
        if (!entries.empty()) {
            entries[0].name_off = static_cast<std::uint32_t>(names_size);
            entries[0].name_len = 0; // empty import name
            Bytes payload = rc::format::encodeRcsImportTable(entries);
            CHECK(patch_module_section(bad, 0, RcsModuleSectionId::Imports, payload));
            CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
        }
    }
    {
        Bytes bad = sample_container;
        Bytes payload = test_section(sample, RcsModuleSectionId::Symbols);
        t_write_u16(payload, 8, 7); // unknown symbol kind
        CHECK(patch_module_section(bad, 0, RcsModuleSectionId::Symbols, payload));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }
    {
        Bytes bad = sample_container;
        Bytes payload = test_section(sample, RcsModuleSectionId::Imports);
        t_write_u16(payload, 8, 7); // unknown import kind
        CHECK(patch_module_section(bad, 0, RcsModuleSectionId::Imports, payload));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }

    // Container header flags, reserved fields, ABI, section flags and
    // manifest link_flags.
    {
        Bytes bad = sample_container;
        t_write_u32(bad, 12, 1);
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }
    {
        Bytes bad = sample_container;
        t_write_u16(bad, 8, 2); // abi_major
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }
    {
        Bytes bad = sample_container;
        t_write_u32(bad, 24, 1); // reserved
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }
    {
        Bytes bad = sample_container;
        t_write_u32(bad, 60, 1); // reserved3
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }
    {
        Bytes bad = sample_container;
        CHECK(patch_container_section_flags(bad, 0, 1));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }
    {
        Bytes bad = sample_container;
        CHECK(patch_manifest_link_flags(bad, 1));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }

    // ISA version mismatch: container header and module header.
    {
        Bytes bad = sample_container;
        t_write_u32(bad, 56, 0x00020000u);
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }
    {
        Bytes bad = sample_container;
        CHECK(patch_module_isa_version(bad, 0, 0x00020000u));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }

    // Duplicate module ids are rejected (the format decoder catches them
    // before target selection).
    {
        RcsModule other;
        CHECK(build_test_module(simple_module(3, 0, 0, "other"), other));
        Bytes duplicated;
        CHECK(make_container({sample, other}, {}, {make_target(0)}, duplicated));
        CHECK(patch_module_entry_module_id(duplicated, 1, sample.module_id));
        CHECK(load_should_fail(duplicated, LoaderOptions{},
                               "E_BACKEND_UNSUPPORTED"));
    }

    // Module flags, module section flags, reserved2.
    {
        RcsModule flagged = sample;
        flagged.flags = 1;
        Bytes bad;
        CHECK(make_container({flagged}, {}, {make_target(0)}, bad));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }
    {
        RcsModule flagged = sample;
        flagged.section_flags[0] = 1;
        Bytes bad;
        CHECK(make_container({flagged}, {}, {make_target(0)}, bad));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }
    {
        Bytes bad = sample_container;
        CHECK(patch_module_reserved2(bad, 0, 1));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }

    // codec 1/2 selected.
    {
        Bytes bad = sample_container;
        CHECK(patch_module_codec(bad, 0, 1));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }
    {
        Bytes bad = sample_container;
        CHECK(patch_module_codec(bad, 0, 2));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }

    // A codec-1/2 module that is not selected is ignored.
    {
        RcsModule common;
        CHECK(build_test_module(simple_module(1, 0, 0, "common"), common));
        RcsModule exact;
        CHECK(build_test_module(simple_module(2, 2, 0, "exact"), exact));
        Bytes mixed;
        CHECK(make_container({common, exact}, {},
                             {make_target(0), make_target(2)}, mixed));
        CHECK(patch_module_codec(mixed, 1, 1));
        LoadedProgram target_zero;
        CHECK(load_should_succeed(mixed, target_zero));
        CHECK(target_zero.modules.size() == 1);
        CHECK(target_zero.excluded_modules.size() == 1);
        LoaderOptions target_two;
        target_two.target_id = 2;
        CHECK(load_should_fail(mixed, target_two, "E_BACKEND_UNSUPPORTED"));
    }

    // A non-empty RELOCS table is rejected.
    {
        RcsModule relocated = sample;
        RcsRelocEntry reloc;
        reloc.site_func = 0;
        reloc.site_pc = 0;
        reloc.site_field = rc::format::RcsRelocSiteField::A;
        reloc.kind = rc::format::RcsRelocKind::Func;
        reloc.target_kind = rc::format::RcsRelocTargetKind::Symbol;
        reloc.target_index = 0;
        reloc.addend = 0;
        test_section_mut(relocated, RcsModuleSectionId::Relocs) =
            rc::format::encodeRcsRelocTable({reloc});
        Bytes bad;
        CHECK(make_container({relocated}, {}, {make_target(0)}, bad));
        CHECK(load_should_fail(bad, LoaderOptions{}, "E_BACKEND_UNSUPPORTED"));
    }

    // DEBUG is opaque and ignored.
    {
        RcsModule debugged = sample;
        test_section_mut(debugged, RcsModuleSectionId::Debug) = Bytes{1, 2, 3};
        Bytes good;
        CHECK(make_container({debugged}, {}, {make_target(0)}, good));
        LoadedProgram debug_program;
        CHECK(load_should_succeed(good, debug_program));
    }

    // Container EXTINFO/EMBED have no stage-1 semantics and must be empty;
    // container DEBUG is opaque like the module DEBUG payload.
    {
        auto make_with_extra = [&](const Bytes& extinfo, const Bytes& embed,
                                   const Bytes& debug, Bytes& out) -> bool {
            try {
                rc::format::RcsContainerSpec spec;
                spec.abi_major = rc::backend::kRcsEmitterAbiMajor;
                spec.abi_minor = rc::backend::kRcsEmitterAbiMinor;
                spec.flags = 0;
                spec.fingerprint.fill(0);
                spec.compiler_version = rc::backend::kRcsEmitterCompilerVersion;
                spec.isa_version = rc::format::kRcsIsaVersion;
                spec.targets.push_back(make_target(0));
                spec.modules.push_back(sample);
                spec.extinfo = extinfo;
                spec.embed = embed;
                spec.debug = debug;
                spec.section_flags.fill(0);
                out = rc::format::encodeRcsContainer(spec);
                return true;
            } catch (const std::exception& error) {
                std::cerr << "make_with_extra failed: " << error.what() << '\n';
                return false;
            }
        };
        Bytes bad_extinfo;
        CHECK(make_with_extra(Bytes{1}, {}, {}, bad_extinfo));
        CHECK(load_should_fail(bad_extinfo, LoaderOptions{},
                               "E_BACKEND_UNSUPPORTED"));
        Bytes bad_embed;
        CHECK(make_with_extra({}, Bytes{1}, {}, bad_embed));
        CHECK(load_should_fail(bad_embed, LoaderOptions{},
                               "E_BACKEND_UNSUPPORTED"));
        Bytes good_debug;
        CHECK(make_with_extra({}, {}, Bytes{1, 2, 3}, good_debug));
        LoadedProgram container_debug_program;
        CHECK(load_should_succeed(good_debug, container_debug_program));
    }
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

bool write_file_bytes(const std::filesystem::path& path, const Bytes& data) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(reinterpret_cast<const char*>(data.data()),
                 static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(output);
}

void test_cli(const std::string& cli_path, const Bytes& valid_container) {
    CHECK(!cli_path.empty());
    if (cli_path.empty()) return;

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path directory =
        std::filesystem::current_path(error) /
        ("rc_rcs_loader_cli_" + std::to_string(stamp));
    CHECK(!error);
    std::filesystem::create_directories(directory, error);
    CHECK(!error);
    if (error) return;

    const std::filesystem::path valid_path = directory / "valid.rcs";
    const std::filesystem::path bad_path = directory / "bad.rcs";
    const std::filesystem::path missing_path = directory / "missing.rcs";
    CHECK(write_file_bytes(valid_path, valid_container));
    CHECK(write_file_bytes(bad_path, Bytes{'n', 'o', 't', ' ', 'a', 'n', ' ',
                                          'r', 'c', 's'}));

    // Existing check/run commands are unchanged.
    const std::filesystem::path source_path = directory / "smoke.rc";
    {
        std::ofstream source(source_path, std::ios::binary | std::ios::trunc);
        source << "int main() { return 3; }\n";
        CHECK(static_cast<bool>(source));
    }
    CHECK(run_process(cli_path, {"check", source_path.string()}) == 0);
    CHECK(run_process(cli_path, {"run", source_path.string()}) == 3);

    CHECK(run_process(cli_path, {"load-rcs", valid_path.string()}) == 0);
    CHECK(run_process(cli_path, {"load-rcs", bad_path.string()}) == 1);
    CHECK(run_process(cli_path, {"load-rcs", missing_path.string()}) == 2);
    CHECK(run_process(cli_path, {"load-rcs"}) == 2);
    CHECK(run_process(cli_path, {"load-rcs", valid_path.string(), "extra"}) == 2);

    std::filesystem::remove_all(directory, error);
}

} // namespace

int main(int argc, char** argv) {
    Compiled compiled = compile_to_d37(kMultiFeatureSource);
    CHECK(compiled.compile_ok);
    CHECK(compiled.lower_ok);
    CHECK(compiled.backend_ok);
    if (!compiled.compile_ok || !compiled.lower_ok || !compiled.backend_ok) {
        std::cerr << "rcs_loader_tests: cannot build the multi-feature D37Module\n";
        return 1;
    }
    CHECK(compiled.module.functions.size() > 1);
    CHECK(!compiled.module.globals.empty());
    CHECK(compiled.module.imports.size() == 1);

    Bytes container;
    rc::Diagnostics emitter_diagnostics;
    CHECK(rc::backend::emit_rcs_container(compiled.module, container,
                                          emitter_diagnostics));
    CHECK(!emitter_diagnostics.has_errors());

    test_real_chain(compiled.module, container);
    test_target_selection();
    test_init_order();
    test_imports();
    test_symbol_metadata();
    test_code_validation();
    test_container_validation();
    test_cli(argc > 1 ? argv[1] : "", container);

    if (failed != 0) {
        std::cerr << "rcs_loader_tests: " << failed << " of " << (passed + failed)
                  << " checks failed\n";
        return 1;
    }
    std::cout << "rcs_loader_tests: " << passed << " checks passed\n";
    return 0;
}
