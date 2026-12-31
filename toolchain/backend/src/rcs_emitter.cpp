#include "rc/backend/rcs_emitter.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rc::backend {
namespace {

namespace rcif = rc::format::rcif;

using rc::format::Bytes;
using rc::format::RcsContainerSpec;
using rc::format::RcsError;
using rc::format::RcsImportEntry;
using rc::format::RcsImportKind;
using rc::format::RcsModule;
using rc::format::RcsModuleSectionId;
using rc::format::RcsSymbolBinding;
using rc::format::RcsSymbolEntry;
using rc::format::RcsSymbolKind;
using rc::format::RcsTargetEntry;

constexpr std::uint32_t kMaxU32 = std::numeric_limits<std::uint32_t>::max();

struct NameRange {
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
};

std::uint64_t align12(std::uint64_t value) {
    return ((value + 11u) / 12u) * 12u;
}

std::uint32_t section_id(RcsModuleSectionId id) {
    return static_cast<std::uint32_t>(id);
}

class Emitter {
public:
    Emitter(const D37Module& module, rc::Diagnostics& diagnostics)
        : module_(module), diagnostics_(diagnostics) {}

    bool build_module(RcsModule& out);

private:
    bool fail(const std::string& message);

    bool build_code(Bytes& code, std::vector<std::uint32_t>& header_offsets);
    bool build_names(Bytes& names, std::vector<NameRange>& string_ranges,
                     std::vector<NameRange>& import_ranges);
    bool build_symbols(const std::vector<std::uint32_t>& header_offsets,
                       const std::vector<NameRange>& string_ranges, Bytes& symbols);
    bool build_imports(const std::vector<NameRange>& import_ranges, Bytes& imports);
    bool build_consts(Bytes& consts);
    bool build_types(Bytes& types);
    bool build_globals(Bytes& globals);

    const D37Module& module_;
    rc::Diagnostics& diagnostics_;
};

bool Emitter::fail(const std::string& message) {
    diagnostics_.error("E_BACKEND_UNSUPPORTED", rc::SourceLocation{},
                       "RCS1 emitter: " + message);
    return false;
}

bool Emitter::build_code(Bytes& code, std::vector<std::uint32_t>& header_offsets) {
    const std::size_t count = module_.functions.size();
    if (static_cast<std::uint64_t>(count) > kMaxU32) {
        return fail("the D37 function table has more than 2^32-1 functions");
    }

    const std::uint64_t table_end =
        static_cast<std::uint64_t>(kRcsCodeHeaderSize) +
        static_cast<std::uint64_t>(count) * kRcsCodeFunctionTableEntrySize;
    if (table_end > kMaxU32) {
        return fail("the CODE function table does not fit the 32-bit code offsets");
    }
    std::uint64_t headers_end =
        table_end + static_cast<std::uint64_t>(count) * kRcsCodeFunctionHeaderSize;
    if (headers_end > kMaxU32) {
        return fail("the CODE function headers do not fit the 32-bit code offsets");
    }

    header_offsets.assign(count, 0);
    std::vector<std::uint32_t> code_offsets(count, 0);
    std::vector<std::uint32_t> instruction_counts(count, 0);

    std::uint64_t cursor = headers_end;
    for (std::size_t index = 0; index < count; ++index) {
        const D37Function& function = module_.functions[index];
        if (function.func_id != static_cast<std::uint64_t>(index)) {
            return fail("function " + std::to_string(index) + " has func_id " +
                        std::to_string(function.func_id) +
                        ", but D37 function ids must be dense and equal to their "
                        "position in D37Module::functions");
        }
        if (function.target_id != kRcsEmitterTargetId) {
            return fail("function " + std::to_string(index) + " has target_id " +
                        std::to_string(function.target_id) +
                        "; stage 1 emits one common (target 0) module");
        }
        if (function.symbol_id > kMaxU32) {
            return fail("function " + std::to_string(index) + " has symbol_id " +
                        std::to_string(function.symbol_id) + " outside the 32-bit CODE range");
        }
        if (function.hidden_teardown &&
            (function.symbol_id != 0 || function.return_type_id != 0 ||
             function.parameter_count != 0)) {
            return fail("function " + std::to_string(index) +
                        " is marked as the hidden module-teardown function but "
                        "has a symbol, return type or parameters");
        }
        if (function.return_type_id > kMaxU32) {
            return fail("function " + std::to_string(index) + " has return_type_id " +
                        std::to_string(function.return_type_id) +
                        " outside the 32-bit CODE range");
        }
        if (function.code.size() > kMaxU32) {
            return fail("function " + std::to_string(index) + " has more than 2^32-1 "
                        "instructions");
        }

        const std::uint64_t offset = align12(cursor);
        const std::uint64_t bytes =
            static_cast<std::uint64_t>(function.code.size()) *
            rc::format::kRcsInstrSize;
        if (offset > kMaxU32 || bytes > kMaxU32 - offset) {
            return fail("the CODE payload does not fit the 32-bit code offsets");
        }
        header_offsets[index] =
            static_cast<std::uint32_t>(table_end +
                                       static_cast<std::uint64_t>(index) *
                                           kRcsCodeFunctionHeaderSize);
        code_offsets[index] = static_cast<std::uint32_t>(offset);
        instruction_counts[index] = static_cast<std::uint32_t>(function.code.size());
        cursor = offset + bytes;
    }

    if (cursor > kMaxU32 ||
        cursor > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        return fail("the CODE payload is too large for this host");
    }

    code.clear();
    code.reserve(static_cast<std::size_t>(cursor));
    rc::format::append_u32(code, kRcsCodeSectionVersion);
    rc::format::append_u32(code, static_cast<std::uint32_t>(count));

    for (std::size_t index = 0; index < count; ++index) {
        const D37Function& function = module_.functions[index];
        rc::format::append_u32(code, static_cast<std::uint32_t>(function.func_id));
        rc::format::append_u32(code, header_offsets[index]);
        rc::format::append_u32(code, code_offsets[index]);
        rc::format::append_u32(code, instruction_counts[index]);
    }
    for (std::size_t index = 0; index < count; ++index) {
        const D37Function& function = module_.functions[index];
        rc::format::append_u32(code, static_cast<std::uint32_t>(function.func_id));
        rc::format::append_u32(code, static_cast<std::uint32_t>(function.symbol_id));
        rc::format::append_u32(code, static_cast<std::uint32_t>(function.return_type_id));
        rc::format::append_u32(code, function.parameter_count);
        rc::format::append_u32(code, function.max_locals);
        rc::format::append_u32(code, function.max_stack);
        rc::format::append_u32(code, function.target_id);
        rc::format::append_u32(code, instruction_counts[index]);
        rc::format::append_u32(code, code_offsets[index]);
        rc::format::append_u32(code, 0); // exception_count; no exception table yet
        rc::format::append_u32(
            code, function.hidden_teardown ? kRcsFunctionFlagHiddenTeardown : 0u);
        rc::format::append_u32(code, 0); // reserved
    }
    for (std::size_t index = 0; index < count; ++index) {
        const D37Function& function = module_.functions[index];
        if (code.size() > code_offsets[index]) {
            return fail("internal error: CODE padding passed the code offset of function " +
                        std::to_string(index));
        }
        rc::format::append_zeros(code, code_offsets[index] - code.size());
        const Bytes stream = rc::format::rcs_encode_stream(function.code);
        if (stream.size() !=
            static_cast<std::size_t>(instruction_counts[index]) *
                rc::format::kRcsInstrSize) {
            return fail("internal error: encoded instruction stream size mismatch for "
                        "function " + std::to_string(index));
        }
        code.insert(code.end(), stream.begin(), stream.end());
    }
    if (code.size() != cursor) {
        return fail("internal error: CODE payload size mismatch");
    }
    return true;
}

bool Emitter::build_names(Bytes& names, std::vector<NameRange>& string_ranges,
                          std::vector<NameRange>& import_ranges) {
    names.clear();
    string_ranges.assign(module_.strings.size(), NameRange{});
    std::unordered_map<std::string, NameRange> by_value;

    for (std::size_t index = 0; index < module_.strings.size(); ++index) {
        const std::string& value = module_.strings.entries[index];
        if (value.size() > kMaxU32) {
            return fail("string " + std::to_string(index) + " does not fit a 32-bit name length");
        }
        if (names.size() > kMaxU32) {
            return fail("the NAMES payload does not fit 32-bit name offsets");
        }
        if (value.size() > kMaxU32 - static_cast<std::uint32_t>(names.size())) {
            return fail("the NAMES payload does not fit 32-bit name ranges");
        }
        NameRange range;
        range.offset = static_cast<std::uint32_t>(names.size());
        range.length = static_cast<std::uint32_t>(value.size());
        names.insert(names.end(),
                     reinterpret_cast<const std::uint8_t*>(value.data()),
                     reinterpret_cast<const std::uint8_t*>(value.data()) + value.size());
        string_ranges[index] = range;
        by_value.emplace(value, range); // first occurrence wins
    }

    import_ranges.assign(module_.imports.size(), NameRange{});
    for (std::size_t index = 0; index < module_.imports.size(); ++index) {
        const D37Import& import = module_.imports[index];
        if (import.index != static_cast<std::uint32_t>(index)) {
            return fail("import " + std::to_string(index) + " has index " +
                        std::to_string(import.index) +
                        ", but D37 import ids must be dense and equal to their "
                        "position in D37Module::imports");
        }
        if (import.name_ref >= module_.strings.size() ||
            import.provider_ref >= module_.strings.size()) {
            return fail("import " + std::to_string(index) +
                        " has a name/provider string reference outside STRINGS");
        }
        const std::string& name =
            module_.strings.entries[static_cast<std::size_t>(import.name_ref)];
        const std::string& provider =
            module_.strings.entries[static_cast<std::size_t>(import.provider_ref)];
        std::string qualified;
        if (provider.empty()) {
            qualified = name;
        } else {
            qualified = provider + "::" + name;
        }
        if (qualified.size() > kMaxU32) {
            return fail("import " + std::to_string(index) +
                        " has a qualified name that does not fit a 32-bit name length");
        }
        auto found = by_value.find(qualified);
        if (found != by_value.end()) {
            import_ranges[index] = found->second;
            continue;
        }
        if (names.size() > kMaxU32 ||
            qualified.size() > kMaxU32 - static_cast<std::uint32_t>(names.size())) {
            return fail("the NAMES payload does not fit 32-bit name ranges");
        }
        NameRange range;
        range.offset = static_cast<std::uint32_t>(names.size());
        range.length = static_cast<std::uint32_t>(qualified.size());
        names.insert(names.end(),
                     reinterpret_cast<const std::uint8_t*>(qualified.data()),
                     reinterpret_cast<const std::uint8_t*>(qualified.data()) +
                         qualified.size());
        by_value.emplace(qualified, range);
        import_ranges[index] = range;
    }
    return true;
}

bool Emitter::build_symbols(const std::vector<std::uint32_t>& header_offsets,
                            const std::vector<NameRange>& string_ranges,
                            Bytes& symbols) {
    const rcif::SymbolTable& source = module_.symbols;
    std::vector<RcsSymbolEntry> entries;
    entries.reserve(source.symbols.size());

    for (std::size_t index = 0; index < source.symbols.size(); ++index) {
        const rcif::Symbol& symbol = source.symbols[index];
        const std::string context = "symbol " + std::to_string(symbol.symbol_id);
        if (symbol.symbol_id == 0) {
            return fail(context +
                        " uses symbol_id 0, which is reserved for the hidden global-init "
                        "function; no D39 symbol may be emitted for it");
        }
        if (symbol.name_ref >= string_ranges.size()) {
            return fail(context + " has name_ref " + std::to_string(symbol.name_ref) +
                        " outside STRINGS");
        }
        if (symbol.signature_ref > kMaxU32) {
            return fail(context + " has type id " + std::to_string(symbol.signature_ref) +
                        " outside the 32-bit D39 type_id range");
        }

        RcsSymbolEntry entry;
        entry.name_off = string_ranges[static_cast<std::size_t>(symbol.name_ref)].offset;
        entry.name_len = string_ranges[static_cast<std::size_t>(symbol.name_ref)].length;
        entry.type_id = static_cast<std::uint32_t>(symbol.signature_ref);
        entry.binding = (symbol.flags & rcif::kSymbolFlagExported) != 0
                            ? RcsSymbolBinding::Global
                            : RcsSymbolBinding::Local;
        entry.flags = symbol.flags;

        switch (symbol.kind) {
        case rcif::SymbolKind::Function:
            if (symbol.definition_ref >= header_offsets.size()) {
                return fail(context + " has Function definition_ref " +
                            std::to_string(symbol.definition_ref) +
                            " outside the D37 function table");
            }
            if (module_.functions[static_cast<std::size_t>(symbol.definition_ref)].symbol_id !=
                symbol.symbol_id) {
                return fail(context + " points at function " +
                            std::to_string(symbol.definition_ref) +
                            ", whose symbol_id does not match");
            }
            entry.kind = RcsSymbolKind::Func;
            entry.def_section = section_id(RcsModuleSectionId::Code);
            entry.def_offset =
                header_offsets[static_cast<std::size_t>(symbol.definition_ref)];
            break;
        case rcif::SymbolKind::Type:
            entry.kind = RcsSymbolKind::Type;
            entry.def_section = section_id(RcsModuleSectionId::Types);
            entry.def_offset = 0;
            break;
        case rcif::SymbolKind::Global:
            if (symbol.definition_ref >= module_.globals.size()) {
                return fail(context + " has Global definition_ref " +
                            std::to_string(symbol.definition_ref) +
                            " outside the D37 global table");
            }
            if (module_.globals[static_cast<std::size_t>(symbol.definition_ref)].symbol_id !=
                symbol.symbol_id) {
                return fail(context + " points at global " +
                            std::to_string(symbol.definition_ref) +
                            ", whose symbol_id does not match");
            }
            entry.kind = RcsSymbolKind::Global;
            entry.def_section = section_id(RcsModuleSectionId::Globals);
            entry.def_offset = 0;
            break;
        case rcif::SymbolKind::Constant:
            entry.kind = RcsSymbolKind::Const;
            entry.def_section = section_id(RcsModuleSectionId::Const);
            entry.def_offset = 0;
            break;
        case rcif::SymbolKind::TemplateGroup:
        case rcif::SymbolKind::TemplateMember:
        default:
            return fail(context + " has a symbol kind that is not mapped by RCS1 stage 1 "
                        "(only Function/Type/Global/Constant are supported)");
        }
        entries.push_back(entry);
    }

    symbols = rc::format::encodeRcsSymbolTable(entries);
    return true;
}

bool Emitter::build_imports(const std::vector<NameRange>& import_ranges,
                            Bytes& imports) {
    std::vector<RcsImportEntry> entries;
    entries.reserve(module_.imports.size());
    for (std::size_t index = 0; index < module_.imports.size(); ++index) {
        const D37Import& import = module_.imports[index];
        if (import.index != static_cast<std::uint32_t>(index)) {
            return fail("import " + std::to_string(index) + " has index " +
                        std::to_string(import.index) +
                        ", but D37 import ids must be dense and equal to their "
                        "position in D37Module::imports");
        }
        if (import.kind != 0) {
            return fail("import " + std::to_string(index) + " has kind " +
                        std::to_string(import.kind) +
                        "; RCS1 stage 1 only maps function imports (D17 kind 0)");
        }
        if (import.signature_ref > kMaxU32) {
            return fail("import " + std::to_string(index) + " has signature type id " +
                        std::to_string(import.signature_ref) +
                        " outside the 32-bit expected_type range");
        }
        RcsImportEntry entry;
        entry.name_off = import_ranges[index].offset;
        entry.name_len = import_ranges[index].length;
        entry.kind = RcsImportKind::Func;
        entry.flags = import.flags;
        entry.expected_type = static_cast<std::uint32_t>(import.signature_ref);
        entries.push_back(entry);
    }
    imports = rc::format::encodeRcsImportTable(entries);
    return true;
}

bool Emitter::build_consts(Bytes& consts) {
    rcif::ConstPool pool;
    pool.constants = module_.constants;
    consts = rcif::encode_consts(pool);
    return true;
}

bool Emitter::build_types(Bytes& types) {
    types = rcif::encode_types(module_.types);
    return true;
}

bool Emitter::build_globals(Bytes& globals) {
    rcif::GlobalTable table;
    table.globals.reserve(module_.globals.size());
    for (std::size_t index = 0; index < module_.globals.size(); ++index) {
        const D37Global& source = module_.globals[index];
        if (source.index != static_cast<std::uint32_t>(index)) {
            return fail("global " + std::to_string(index) + " has index " +
                        std::to_string(source.index) +
                        ", but D37 global ids must be dense and equal to their "
                        "position in D37Module::globals");
        }
        switch (source.init_kind) {
        case rcif::GlobalInitKind::Zero:
            if (source.init_ref != 0) {
                return fail("global " + std::to_string(index) +
                            " is Zero-initialized but has init_ref " +
                            std::to_string(source.init_ref) + " (expected 0)");
            }
            break;
        case rcif::GlobalInitKind::Const:
            if (source.init_ref >= module_.constants.size()) {
                return fail("global " + std::to_string(index) + " has Const init_ref " +
                            std::to_string(source.init_ref) +
                            " outside the D37 constant table");
            }
            break;
        case rcif::GlobalInitKind::Function:
            if (source.init_ref >= module_.functions.size()) {
                return fail("global " + std::to_string(index) + " has Function init_ref " +
                            std::to_string(source.init_ref) +
                            " outside the D37 function table");
            }
            break;
        default:
            return fail("global " + std::to_string(index) +
                        " has an unsupported init_kind");
        }

        rcif::Global record;
        record.global_id = source.global_id;
        record.symbol_id = source.symbol_id;
        record.type_id = source.type_id;
        record.init_kind = source.init_kind;
        record.init_ref = source.init_ref;
        record.flags = source.flags;
        table.add(record);
    }
    globals = rcif::encode_globals(table);
    return true;
}

bool Emitter::build_module(RcsModule& out) {
    try {
        rcif::validate_symbols(module_.symbols);
    } catch (const rcif::Error& error) {
        return fail("D17 symbol table is structurally invalid: " +
                    std::string(error.what()));
    }

    Bytes code;
    std::vector<std::uint32_t> header_offsets;
    if (!build_code(code, header_offsets)) return false;

    Bytes names;
    std::vector<NameRange> string_ranges;
    std::vector<NameRange> import_ranges;
    if (!build_names(names, string_ranges, import_ranges)) return false;

    Bytes symbols;
    if (!build_symbols(header_offsets, string_ranges, symbols)) return false;

    Bytes imports;
    if (!build_imports(import_ranges, imports)) return false;

    Bytes consts;
    if (!build_consts(consts)) return false;

    Bytes types;
    if (!build_types(types)) return false;

    Bytes globals;
    if (!build_globals(globals)) return false;

    RcsModule result;
    result.target_id = kRcsEmitterTargetId;
    result.module_id = kRcsEmitterModuleId;
    result.flags = 0;
    result.init_rank = kRcsEmitterInitRank;
    result.isa_version = rc::format::kRcsIsaVersion;
    result.section_flags.fill(0);
    result.sections[rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Code)] =
        std::move(code);
    result.sections[rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Const)] =
        std::move(consts);
    result.sections[rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Types)] =
        std::move(types);
    result.sections[rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Globals)] =
        std::move(globals);
    result.sections[rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Names)] =
        std::move(names);
    result.sections[rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Symbols)] =
        std::move(symbols);
    result.sections[rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Imports)] =
        std::move(imports);
    result.sections[rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Relocs)].clear();
    result.sections[rc::format::rcsModuleSectionIndex(RcsModuleSectionId::Debug)].clear();
    out = std::move(result);
    return true;
}

} // namespace

bool emit_rcs_module(const D37Module& module, rc::format::RcsModule& module_out,
                     rc::Diagnostics& diagnostics) {
    module_out = RcsModule{};
    RcsModule built;
    try {
        Emitter emitter(module, diagnostics);
        if (!emitter.build_module(built)) {
            module_out = RcsModule{};
            return false;
        }
    } catch (const rcif::Error& error) {
        diagnostics.error("E_BACKEND_UNSUPPORTED", rc::SourceLocation{},
                          "RCS1 emitter: D17 RCIF1 encoder rejected metadata: " +
                              std::string(error.what()));
        module_out = RcsModule{};
        return false;
    } catch (const RcsError& error) {
        diagnostics.error("E_BACKEND_UNSUPPORTED", rc::SourceLocation{},
                          "RCS1 emitter: D39 encoder rejected the module: " +
                              std::string(error.what()));
        module_out = RcsModule{};
        return false;
    } catch (const std::exception& error) {
        diagnostics.error("E_BACKEND_UNSUPPORTED", rc::SourceLocation{},
                          "RCS1 emitter: " + std::string(error.what()));
        module_out = RcsModule{};
        return false;
    }
    module_out = std::move(built);
    return true;
}

bool emit_rcs_container(const D37Module& module, rc::format::Bytes& container_out,
                        rc::Diagnostics& diagnostics) {
    container_out.clear();
    RcsModule emitted;
    if (!emit_rcs_module(module, emitted, diagnostics)) {
        container_out.clear();
        return false;
    }

    try {
        RcsContainerSpec spec;
        spec.abi_major = kRcsEmitterAbiMajor;
        spec.abi_minor = kRcsEmitterAbiMinor;
        spec.flags = 0;
        spec.fingerprint.fill(0);
        spec.compiler_version = kRcsEmitterCompilerVersion;
        spec.isa_version = rc::format::kRcsIsaVersion;
        spec.manifest.manifest_version = 1;
        spec.manifest.link_flags = 0;
        spec.manifest.dependencies.clear();

        RcsTargetEntry target;
        target.target_id = kRcsEmitterTargetId;
        target.pointer_size = kRcsEmitterPointerSize;
        target.os = 0;
        target.arch = 0;
        target.abi = 0;
        target.feature_bits = 0;
        target.reserved = 0;
        spec.targets.push_back(target);

        spec.modules.push_back(emitted);
        spec.extinfo.clear();
        spec.embed.clear();
        spec.debug.clear();
        spec.section_flags.fill(0);

        Bytes built = rc::format::encodeRcsContainer(spec);
        container_out = std::move(built);
        return true;
    } catch (const RcsError& error) {
        diagnostics.error("E_BACKEND_UNSUPPORTED", rc::SourceLocation{},
                          "RCS1 emitter: D39 encoder rejected the container: " +
                              std::string(error.what()));
    } catch (const rcif::Error& error) {
        diagnostics.error("E_BACKEND_UNSUPPORTED", rc::SourceLocation{},
                          "RCS1 emitter: " + std::string(error.what()));
    } catch (const std::exception& error) {
        diagnostics.error("E_BACKEND_UNSUPPORTED", rc::SourceLocation{},
                          "RCS1 emitter: " + std::string(error.what()));
    }
    container_out.clear();
    return false;
}

} // namespace rc::backend
