#include "rc/backend/rcs_loader.hpp"

#include "rc/backend/rcs_emitter.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rc::backend {
namespace {

namespace rcif = rc::format::rcif;

using rc::format::Bytes;
using rc::format::RcsContainerImage;
using rc::format::RcsContainerModule;
using rc::format::RcsError;
using rc::format::RcsImportKind;
using rc::format::RcsModuleImage;
using rc::format::RcsModuleSectionId;
using rc::format::RcsSymbolBinding;
using rc::format::RcsSymbolEntry;
using rc::format::RcsSymbolKind;
using rc::format::RcsTargetEntry;

constexpr std::uint32_t kMaxU32 = std::numeric_limits<std::uint32_t>::max();

std::uint32_t read_u32(const Bytes& bytes, std::size_t offset) {
    std::uint32_t value = 0;
    for (int shift = 0; shift < 32; shift += 8) {
        value |= static_cast<std::uint32_t>(bytes[offset + static_cast<std::size_t>(shift / 8)])
                 << shift;
    }
    return value;
}

std::uint64_t align12(std::uint64_t value) {
    return ((value + 11u) / 12u) * 12u;
}

std::uint32_t section_id(RcsModuleSectionId id) {
    return static_cast<std::uint32_t>(id);
}

const Bytes& module_section(const RcsModuleImage& image, RcsModuleSectionId id) {
    return image.sections[rc::format::rcsModuleSectionIndex(id)];
}

bool is_host_import_name(const std::string& name) {
    return name.size() > 6 && name.compare(0, 6, "host::") == 0;
}

std::string name_from_pool(const Bytes& names, std::uint32_t offset, std::uint32_t length) {
    if (length == 0) return {};
    return std::string(reinterpret_cast<const char*>(names.data() + offset), length);
}

const rcif::TypeRecord* find_type(const rcif::TypeTable& types, std::uint64_t type_id) {
    return types.find(type_id);
}

bool find_type_index(const rcif::TypeTable& types, std::uint64_t type_id,
                     std::uint32_t& index) {
    for (std::size_t position = 0; position < types.types.size(); ++position) {
        if (types.types[position].type_id == type_id) {
            index = static_cast<std::uint32_t>(position);
            return true;
        }
    }
    return false;
}

struct FunctionTypeShape {
    std::uint64_t return_type_id = 0;
    rcif::TypeKind return_kind = rcif::TypeKind::Void;
    std::vector<rcif::TypeKind> parameter_kinds;
};

// Extracts the stage-1 function-type view used for symbol/import consistency:
// exactly one Return item and zero or more Parameter items.  Parameter and
// return type ids must resolve in this module's TYPES table.
bool function_type_shape(const rcif::TypeTable& types, std::uint64_t type_id,
                         FunctionTypeShape& out, std::string& why) {
    out = FunctionTypeShape{};
    if (type_id == 0) {
        why = "type id 0 is not a function type";
        return false;
    }
    const rcif::TypeRecord* record = find_type(types, type_id);
    if (record == nullptr) {
        why = "type id " + std::to_string(type_id) + " is not in TYPES";
        return false;
    }
    if (record->kind != rcif::TypeKind::Function &&
        record->kind != rcif::TypeKind::Method) {
        why = "type id " + std::to_string(type_id) + " is not a Function/Method type";
        return false;
    }

    std::size_t returns = 0;
    for (const rcif::TypeItem& item : record->items) {
        if (item.role == rcif::TypeItemRole::Return) {
            ++returns;
            out.return_type_id = item.type_id;
        } else if (item.role == rcif::TypeItemRole::Parameter) {
            const rcif::TypeRecord* parameter_type = find_type(types, item.type_id);
            if (parameter_type == nullptr) {
                why = "function type " + std::to_string(type_id) +
                      " references parameter type id " + std::to_string(item.type_id) +
                      " that is not in TYPES";
                return false;
            }
            out.parameter_kinds.push_back(parameter_type->kind);
        }
    }
    if (returns != 1) {
        why = "function type " + std::to_string(type_id) + " has " +
              std::to_string(returns) + " Return items (expected exactly 1)";
        return false;
    }
    const rcif::TypeRecord* return_type = find_type(types, out.return_type_id);
    if (return_type == nullptr) {
        why = "function type " + std::to_string(type_id) +
              " references return type id " + std::to_string(out.return_type_id) +
              " that is not in TYPES";
        return false;
    }
    out.return_kind = return_type->kind;
    return true;
}

class Loader {
public:
    Loader(const Bytes& container, LoadedProgram& output,
           rc::Diagnostics& diagnostics, const LoaderOptions& options)
        : container_(container), output_(output), diagnostics_(diagnostics),
          options_(options) {}

    bool run();

private:
    bool fail(const std::string& message,
              const char* code = "E_BACKEND_UNSUPPORTED");
    bool fail_verify(const std::string& message);

    bool validate_header(const RcsContainerImage& image);
    bool validate_targets(const RcsContainerImage& image);
    bool validate_manifest(const RcsContainerImage& image);
    bool validate_container_sections(const RcsContainerImage& image);

    bool load_module(const RcsContainerModule& container_module,
                     const RcsContainerImage& image, std::uint32_t container_index,
                     std::uint32_t module_index, LoadedModule& out);
    bool decode_metadata(const RcsModuleImage& image, std::uint32_t module_id,
                         LoadedModule& out);
    bool parse_code(const Bytes& code, std::uint32_t module_id,
                    std::uint16_t module_target_id, std::size_t constant_count,
                    std::size_t global_count, std::size_t import_count,
                    std::uint32_t module_index, std::vector<LoadedFunction>& functions,
                    std::uint32_t& hidden_index,
                    std::uint32_t& hidden_teardown_index);
    bool validate_globals(const LoadedModule& module, const rcif::GlobalTable& table,
                          LoadedModule& out);
    bool validate_symbols(LoadedModule& module);
    bool build_global_symbol_table();
    bool resolve_imports();
    bool build_init_order();

    const Bytes& container_;
    LoadedProgram& output_;
    rc::Diagnostics& diagnostics_;
    LoaderOptions options_;
    LoadedProgram built_;
    std::uint32_t container_isa_version_ = 0;
    std::vector<rc::format::RcsDependency> dependencies_;
};

bool Loader::fail(const std::string& message, const char* code) {
    diagnostics_.error(code, rc::SourceLocation{}, "RCS1 loader: " + message);
    return false;
}

bool Loader::fail_verify(const std::string& message) {
    return fail(message, "E_BACKEND_VERIFY");
}

bool Loader::validate_header(const RcsContainerImage& image) {
    if (image.header.abi_major != kRcsEmitterAbiMajor) {
        return fail("container abi_major " + std::to_string(image.header.abi_major) +
                    " is not supported by the stage-1 loader (expected " +
                    std::to_string(kRcsEmitterAbiMajor) + ")");
    }
    if (image.header.flags != 0) {
        return fail("container flags " + std::to_string(image.header.flags) +
                    " are not supported (signature blocks are not implemented)");
    }
    if (image.header.reserved != 0 || image.header.reserved3 != 0) {
        return fail("container reserved header fields must be zero");
    }
    return true;
}

bool Loader::validate_container_sections(const RcsContainerImage& image) {
    for (std::size_t index = 0; index < image.section_table.size(); ++index) {
        if (image.section_table[index].flags != 0) {
            return fail("container section " + std::to_string(index + 1) +
                        " has unsupported flags " +
                        std::to_string(image.section_table[index].flags));
        }
    }
    if (!image.extinfo.empty()) {
        return fail("container EXTINFO payload is unsupported in stage 1");
    }
    if (!image.embed.empty()) {
        return fail("container EMBED payload is unsupported in stage 1");
    }
    return true;
}

bool Loader::validate_manifest(const RcsContainerImage& image) {
    if (image.manifest.link_flags != 0) {
        return fail("manifest link_flags " + std::to_string(image.manifest.link_flags) +
                    " are not supported by stage 1 (weak-override/DCE policy is not "
                    "implemented)");
    }
    std::unordered_set<std::uint32_t> all_module_ids;
    for (const RcsContainerModule& module : image.modules) {
        all_module_ids.insert(module.entry.module_id);
    }
    for (const rc::format::RcsDependency& dependency : image.manifest.dependencies) {
        if (all_module_ids.find(dependency.from_module) == all_module_ids.end()) {
            return fail("manifest dependency from unknown module_id " +
                        std::to_string(dependency.from_module));
        }
        if (all_module_ids.find(dependency.to_module) == all_module_ids.end()) {
            return fail("manifest dependency references unknown module_id " +
                        std::to_string(dependency.to_module));
        }
    }
    return true;
}

bool Loader::validate_targets(const RcsContainerImage& image) {
    auto find_target = [&image](std::uint16_t target_id) -> const RcsTargetEntry* {
        for (const RcsTargetEntry& target : image.targets) {
            if (target.target_id == target_id) return &target;
        }
        return nullptr;
    };
    auto validate_target = [this](const RcsTargetEntry& target) -> bool {
        const std::string label = "target " + std::to_string(target.target_id);
        if (target.pointer_size != kRcsEmitterPointerSize) {
            return fail(label + " has pointer_size " +
                        std::to_string(target.pointer_size) + " (stage 1 requires " +
                        std::to_string(kRcsEmitterPointerSize) + ")");
        }
        if (target.feature_bits != 0) {
            return fail(label + " has unsupported feature_bits " +
                        std::to_string(target.feature_bits));
        }
        if (target.reserved != 0) {
            return fail(label + " has a nonzero reserved field");
        }
        return true;
    };

    const RcsTargetEntry* requested = find_target(options_.target_id);
    if (requested == nullptr) {
        return fail("TARGETS has no entry for requested target_id " +
                    std::to_string(options_.target_id));
    }
    if (!validate_target(*requested)) return false;

    // Common modules (target_id 0) are always selected, so a container with
    // any common module must describe the common target.
    bool has_common_module = false;
    for (const RcsContainerModule& module : image.modules) {
        if (module.entry.target_id == 0) {
            has_common_module = true;
            break;
        }
    }
    if (has_common_module) {
        const RcsTargetEntry* common = find_target(0);
        if (common == nullptr) {
            return fail("TARGETS has no common target entry (target_id 0) but "
                        "the container has common modules");
        }
        if (!validate_target(*common)) return false;
    }
    return true;
}

bool Loader::decode_metadata(const RcsModuleImage& image, std::uint32_t module_id,
                             LoadedModule& out) {
    const Bytes& names = module_section(image, RcsModuleSectionId::Names);
    const Bytes& symbols = module_section(image, RcsModuleSectionId::Symbols);
    const Bytes& imports = module_section(image, RcsModuleSectionId::Imports);
    const Bytes& constants = module_section(image, RcsModuleSectionId::Const);
    const Bytes& types = module_section(image, RcsModuleSectionId::Types);
    const Bytes& globals = module_section(image, RcsModuleSectionId::Globals);

    out.names = names;
    try {
        out.constants = rcif::decode_consts(constants);
        out.types = rcif::decode_types(types);
        out.globals.clear();
        out.symbols.clear();
        out.imports.clear();
    } catch (const rcif::Error& error) {
        return fail("module " + std::to_string(module_id) +
                    ": D17 metadata section rejected: " + error.what());
    } catch (const std::exception& error) {
        return fail("module " + std::to_string(module_id) +
                    ": D17 metadata section rejected: " + error.what());
    }

    try {
        const std::vector<RcsSymbolEntry> entries = rc::format::decodeRcsSymbolTable(
            symbols, image.header.symbol_count, names.size());
        const std::vector<rc::format::RcsImportEntry> import_entries =
            rc::format::decodeRcsImportTable(imports, names.size());

        out.symbols.resize(entries.size());
        for (std::size_t index = 0; index < entries.size(); ++index) {
            const RcsSymbolEntry& entry = entries[index];
            LoadedSymbol symbol;
            symbol.module_index = out.module_index;
            symbol.symbol_index = static_cast<std::uint32_t>(index);
            symbol.name = name_from_pool(names, entry.name_off, entry.name_len);
            symbol.kind = entry.kind;
            symbol.binding = entry.binding;
            symbol.type_id = entry.type_id;
            symbol.def_section = entry.def_section;
            symbol.def_offset = entry.def_offset;
            symbol.flags = entry.flags;
            out.symbols[index] = std::move(symbol);
        }

        out.imports.resize(import_entries.size());
        for (std::size_t index = 0; index < import_entries.size(); ++index) {
            const rc::format::RcsImportEntry& entry = import_entries[index];
            LoadedImport import;
            import.module_index = out.module_index;
            import.import_index = static_cast<std::uint32_t>(index);
            import.name = name_from_pool(names, entry.name_off, entry.name_len);
            import.kind = entry.kind;
            import.flags = entry.flags;
            import.expected_type = entry.expected_type;
            out.imports[index] = std::move(import);
        }
    } catch (const RcsError& error) {
        return fail("module " + std::to_string(module_id) +
                    ": D39 symbol/import table rejected: " + error.what());
    } catch (const std::exception& error) {
        return fail("module " + std::to_string(module_id) +
                    ": D39 symbol/import table rejected: " + error.what());
    }

    // D17 GlobalTable validation is separate because it also needs the
    // decoded function and type tables.
    return true;
}

bool Loader::validate_globals(const LoadedModule& module, const rcif::GlobalTable& table,
                              LoadedModule& out) {
    out.globals.clear();
    out.globals.reserve(table.globals.size());
    std::unordered_set<std::uint64_t> symbol_ids;
    out.init_functions.clear();
    std::unordered_set<std::uint32_t> init_seen;

    for (std::size_t index = 0; index < table.globals.size(); ++index) {
        const rcif::Global& source = table.globals[index];
        const std::string context =
            "module " + std::to_string(module.module_id) + " global " +
            std::to_string(index);
        if (source.flags != 0) {
            return fail(context + " has unsupported flags " +
                        std::to_string(source.flags) +
                        " (stage 1 supports no static/thread-local/guard globals)");
        }
        if (source.type_id == 0 || find_type(module.types, source.type_id) == nullptr) {
            return fail(context + " has type_id " + std::to_string(source.type_id) +
                        " that is not in TYPES");
        }
        if (source.symbol_id == 0) {
            return fail(context + " has symbol_id 0 (a global must have a D39 Global "
                        "symbol)");
        }
        if (!symbol_ids.insert(source.symbol_id).second) {
            return fail(context + " reuses global symbol_id " +
                        std::to_string(source.symbol_id));
        }
        switch (source.init_kind) {
        case rcif::GlobalInitKind::Zero:
            if (source.init_ref != 0) {
                return fail(context + " is Zero-initialized but has init_ref " +
                            std::to_string(source.init_ref));
            }
            break;
        case rcif::GlobalInitKind::Const:
            if (source.init_ref >= module.constants.constants.size()) {
                return fail(context + " has Const init_ref " +
                            std::to_string(source.init_ref) +
                            " outside the constant table");
            }
            break;
        case rcif::GlobalInitKind::Function:
            if (source.init_ref >= module.functions.size()) {
                return fail(context + " has Function init_ref " +
                            std::to_string(source.init_ref) +
                            " outside the function table");
            }
            if (!module.functions[static_cast<std::size_t>(source.init_ref)].hidden_init) {
                return fail(context + " has Function init_ref " +
                            std::to_string(source.init_ref) +
                            " that is not the hidden symbol_id 0 init function");
            }
            if (init_seen.insert(static_cast<std::uint32_t>(source.init_ref)).second) {
                out.init_functions.push_back(
                    static_cast<std::uint32_t>(source.init_ref));
            }
            break;
        default:
            return fail(context + " has an unsupported init_kind");
        }

        LoadedGlobal global;
        global.module_index = module.module_index;
        global.global_index = static_cast<std::uint32_t>(index);
        global.global_id = source.global_id;
        global.symbol_id = source.symbol_id;
        global.type_id = source.type_id;
        global.init_kind = source.init_kind;
        global.init_ref = source.init_ref;
        global.flags = source.flags;
        out.globals.push_back(global);
    }
    return true;
}

bool Loader::parse_code(const Bytes& code, std::uint32_t module_id,
                        std::uint16_t module_target_id, std::size_t constant_count,
                        std::size_t global_count, std::size_t import_count,
                        std::uint32_t module_index,
                        std::vector<LoadedFunction>& functions,
                        std::uint32_t& hidden_index,
                        std::uint32_t& hidden_teardown_index) {
    hidden_index = kLoadedNoIndex;
    hidden_teardown_index = kLoadedNoIndex;
    if (code.size() < kRcsCodeHeaderSize) {
        return fail("module " + std::to_string(module_id) + ": CODE payload is " +
                    std::to_string(code.size()) + " bytes; the stage-1 header needs " +
                    std::to_string(kRcsCodeHeaderSize));
    }
    const std::uint32_t version = read_u32(code, 0);
    if (version != kRcsCodeSectionVersion) {
        return fail("module " + std::to_string(module_id) + ": CODE code_version " +
                    std::to_string(version) + " is not supported (expected " +
                    std::to_string(kRcsCodeSectionVersion) + ")");
    }
    const std::uint64_t function_count = read_u32(code, 4);
    if (function_count > kMaxU32) {
        return fail("module " + std::to_string(module_id) + ": CODE function count is "
                    "outside the 32-bit range");
    }
    const std::uint64_t table_start = kRcsCodeFunctionTableOffset;
    const std::uint64_t headers_start =
        table_start + function_count * kRcsCodeFunctionTableEntrySize;
    const std::uint64_t headers_end =
        headers_start + function_count * kRcsCodeFunctionHeaderSize;
    if (headers_end > code.size()) {
        return fail("module " + std::to_string(module_id) + ": CODE declares " +
                    std::to_string(function_count) +
                    " functions whose table/headers do not fit the " +
                    std::to_string(code.size()) + "-byte payload");
    }
    if (constant_count > kMaxU32 || global_count > kMaxU32 ||
        import_count > kMaxU32) {
        return fail("module " + std::to_string(module_id) +
                    ": a module table has more than 2^32-1 entries");
    }

    rc::format::RCSVerifyLimits limits;
    limits.constant_count = static_cast<std::uint32_t>(constant_count);
    limits.global_count = static_cast<std::uint32_t>(global_count);
    limits.function_count = static_cast<std::uint32_t>(function_count);
    limits.import_count = static_cast<std::uint32_t>(import_count);

    functions.clear();
    functions.reserve(static_cast<std::size_t>(function_count));

    std::uint64_t cursor = headers_end;
    for (std::uint64_t index = 0; index < function_count; ++index) {
        const std::string context = "module " + std::to_string(module_id) +
                                    " function " + std::to_string(index);
        const std::size_t table_entry =
            static_cast<std::size_t>(table_start +
                                     index * kRcsCodeFunctionTableEntrySize);
        const std::uint32_t table_func_id =
            read_u32(code, table_entry + kRcsFunctionTableFuncIdOffset);
        const std::uint32_t table_header_offset =
            read_u32(code, table_entry + kRcsFunctionTableHeaderOffset);
        const std::uint32_t table_code_offset =
            read_u32(code, table_entry + kRcsFunctionTableCodeOffset);
        const std::uint32_t table_instruction_count =
            read_u32(code, table_entry + kRcsFunctionTableInstructionCountOffset);

        const std::uint64_t expected_header_offset =
            headers_start + index * kRcsCodeFunctionHeaderSize;
        if (expected_header_offset > kMaxU32) {
            return fail(context + ": function header offset does not fit u32");
        }
        if (table_header_offset != expected_header_offset) {
            return fail(context + ": function table header_offset " +
                        std::to_string(table_header_offset) + " does not match " +
                        std::to_string(expected_header_offset));
        }
        if (table_func_id != index) {
            return fail(context + ": function table func_id " +
                        std::to_string(table_func_id) +
                        " does not match its index (function ids must be dense)");
        }

        const std::size_t header_position =
            static_cast<std::size_t>(expected_header_offset);
        const std::uint32_t header_func_id =
            read_u32(code, header_position + kRcsFunctionHeaderFuncIdOffset);
        const std::uint32_t symbol_id =
            read_u32(code, header_position + kRcsFunctionHeaderSymbolIdOffset);
        const std::uint32_t return_type_id =
            read_u32(code, header_position + kRcsFunctionHeaderReturnTypeIdOffset);
        const std::uint32_t parameter_count =
            read_u32(code, header_position + kRcsFunctionHeaderParameterCountOffset);
        const std::uint32_t max_locals =
            read_u32(code, header_position + kRcsFunctionHeaderMaxLocalsOffset);
        const std::uint32_t max_stack =
            read_u32(code, header_position + kRcsFunctionHeaderMaxStackOffset);
        const std::uint32_t target_id =
            read_u32(code, header_position + kRcsFunctionHeaderTargetIdOffset);
        const std::uint32_t instruction_count =
            read_u32(code, header_position + kRcsFunctionHeaderInstructionCountOffset);
        const std::uint32_t header_code_offset =
            read_u32(code, header_position + kRcsFunctionHeaderCodeOffsetOffset);
        const std::uint32_t exception_count =
            read_u32(code, header_position + kRcsFunctionHeaderExceptionCountOffset);
        const std::uint32_t flags =
            read_u32(code, header_position + kRcsFunctionHeaderFlagsOffset);
        const std::uint32_t reserved =
            read_u32(code, header_position + kRcsFunctionHeaderReservedOffset);

        if (header_func_id != index) {
            return fail(context + ": function header func_id " +
                        std::to_string(header_func_id) +
                        " does not match its index");
        }
        if (target_id != 0 && target_id != module_target_id) {
            return fail(context + ": function target_id " + std::to_string(target_id) +
                        " is neither common (0) nor the module target " +
                        std::to_string(module_target_id));
        }
        if (exception_count != 0) {
            return fail(context + ": exception_count " +
                        std::to_string(exception_count) +
                        " is unsupported in stage 1 (no exception table payload)");
        }
        if ((flags & ~kRcsFunctionFlagsMask) != 0) {
            return fail(context + ": unsupported function header flags " +
                        std::to_string(flags));
        }
        if (reserved != 0) {
            return fail(context + ": function header reserved field must be zero");
        }
        if (parameter_count > max_locals) {
            return fail(context + ": parameter_count " +
                        std::to_string(parameter_count) +
                        " exceeds max_locals " + std::to_string(max_locals));
        }
        const bool hidden = symbol_id == 0;
        const bool hidden_teardown_flag =
            (flags & kRcsFunctionFlagHiddenTeardown) != 0;
        if (hidden_teardown_flag && !hidden) {
            return fail(context + ": the hidden teardown flag requires "
                        "symbol_id 0");
        }
        if (hidden) {
            if (return_type_id != 0) {
                return fail(context + ": a hidden symbol-less function must "
                            "have return_type_id 0");
            }
            if (parameter_count != 0) {
                return fail(context + ": a hidden symbol-less function must "
                            "have parameter_count 0");
            }
            if (hidden_teardown_flag) {
                if (hidden_teardown_index != kLoadedNoIndex) {
                    return fail("module " + std::to_string(module_id) +
                                ": more than one hidden module-teardown "
                                "function");
                }
                hidden_teardown_index = static_cast<std::uint32_t>(index);
            } else {
                if (hidden_index != kLoadedNoIndex) {
                    return fail("module " + std::to_string(module_id) +
                                ": more than one symbol_id 0 (hidden init) "
                                "function");
                }
                hidden_index = static_cast<std::uint32_t>(index);
            }
        } else if (return_type_id == 0) {
            return fail(context + ": a symbol-bearing function must have a nonzero "
                        "return_type_id");
        }
        if (table_instruction_count != instruction_count) {
            return fail(context + ": function table instruction_count " +
                        std::to_string(table_instruction_count) +
                        " differs from the function header count " +
                        std::to_string(instruction_count));
        }
        if (header_code_offset != table_code_offset) {
            return fail(context + ": function table code_offset " +
                        std::to_string(table_code_offset) +
                        " differs from the function header code_offset " +
                        std::to_string(header_code_offset));
        }

        const std::uint64_t expected_code_offset = align12(cursor);
        if (expected_code_offset > kMaxU32) {
            return fail(context + ": code offset does not fit u32");
        }
        if (table_code_offset != expected_code_offset) {
            return fail(context + ": code_offset " + std::to_string(table_code_offset) +
                        " is not the expected next 12-byte-aligned offset " +
                        std::to_string(expected_code_offset));
        }
        if (expected_code_offset > code.size()) {
            return fail(context + ": code_offset lies outside the CODE payload");
        }
        for (std::uint64_t padding = cursor; padding < expected_code_offset; ++padding) {
            if (code[static_cast<std::size_t>(padding)] != 0) {
                return fail(context + ": nonzero padding byte at CODE offset " +
                            std::to_string(padding));
            }
        }
        const std::uint64_t stream_bytes =
            static_cast<std::uint64_t>(instruction_count) * rc::format::kRcsInstrSize;
        if (stream_bytes > code.size() - expected_code_offset) {
            return fail(context + ": instruction stream [" +
                        std::to_string(expected_code_offset) + ", +" +
                        std::to_string(stream_bytes) + ") lies outside the CODE payload");
        }

        LoadedFunction function;
        function.module_index = module_index;
        function.function_index = static_cast<std::uint32_t>(index);
        function.module_id = module_id;
        function.target_id = target_id;
        function.symbol_id = symbol_id;
        function.return_type_id = return_type_id;
        function.parameter_count = parameter_count;
        function.max_locals = max_locals;
        function.max_stack = max_stack;
        function.header_offset = static_cast<std::uint32_t>(expected_header_offset);
        function.code_offset = static_cast<std::uint32_t>(expected_code_offset);
        function.hidden_init = hidden && !hidden_teardown_flag;
        function.hidden_teardown = hidden && hidden_teardown_flag;

        limits.local_count = max_locals;
        std::string decode_detail;
        const std::uint8_t* stream_data = stream_bytes == 0
                                              ? nullptr
                                              : code.data() + expected_code_offset;
        if (!rc::format::rcs_decode_stream(stream_data,
                                           static_cast<std::size_t>(stream_bytes),
                                           function.code, &decode_detail)) {
            return fail_verify(context + ": instruction stream decode failed: " +
                               decode_detail);
        }
        const rc::format::RCSVerifyResult verified =
            rc::format::rcs_verify_stream(function.code, limits);
        if (!verified.ok) {
            return fail_verify(context + ": instruction stream verification failed at "
                               "instruction " + std::to_string(verified.pc) + ": " +
                               verified.detail);
        }

        cursor = expected_code_offset + stream_bytes;
        functions.push_back(std::move(function));
    }

    if (cursor != code.size()) {
        return fail("module " + std::to_string(module_id) + ": CODE payload has " +
                    std::to_string(code.size() - static_cast<std::size_t>(cursor)) +
                    " trailing byte(s) after the last instruction stream");
    }
    return true;
}

bool Loader::validate_symbols(LoadedModule& module) {
    const std::uint64_t function_count = module.functions.size();
    const std::uint64_t headers_start =
        kRcsCodeFunctionTableOffset +
        function_count * kRcsCodeFunctionTableEntrySize;

    std::vector<bool> function_has_symbol(module.functions.size(), false);
    std::unordered_set<std::uint32_t> function_symbol_ids;
    std::size_t global_symbol_ordinal = 0;
    module.local_symbols.clear();

    for (std::size_t index = 0; index < module.symbols.size(); ++index) {
        LoadedSymbol& symbol = module.symbols[index];
        const std::string context = "module " + std::to_string(module.module_id) +
                                    " symbol " + std::to_string(index);
        if (symbol.name.empty()) {
            return fail(context + " has an empty name");
        }
        switch (symbol.kind) {
        case RcsSymbolKind::Func: {
            if (symbol.def_section != section_id(RcsModuleSectionId::Code)) {
                return fail(context + " is a function symbol whose def_section is " +
                            std::to_string(symbol.def_section) +
                            " (expected CODE)");
            }
            if (symbol.def_offset < headers_start ||
                (symbol.def_offset - headers_start) %
                        kRcsCodeFunctionHeaderSize !=
                    0) {
                return fail(context + ": function def_offset " +
                            std::to_string(symbol.def_offset) +
                            " does not point at a function header");
            }
            const std::uint64_t function_index =
                (symbol.def_offset - headers_start) / kRcsCodeFunctionHeaderSize;
            if (function_index >= module.functions.size()) {
                return fail(context + ": function def_offset " +
                            std::to_string(symbol.def_offset) +
                            " points outside the function header table");
            }
            const LoadedFunction& function =
                module.functions[static_cast<std::size_t>(function_index)];
            if (function.hidden_init || function.hidden_teardown ||
                function.symbol_id == 0) {
                return fail(context + " points at a hidden symbol-id-0 function, "
                            "which must not have a D39 symbol");
            }
            if (!function_symbol_ids.insert(function.symbol_id).second) {
                return fail(context + ": function symbol_id " +
                            std::to_string(function.symbol_id) +
                            " is used by more than one function");
            }
            if (function_has_symbol[static_cast<std::size_t>(function_index)]) {
                return fail(context + " and another symbol both define function " +
                            std::to_string(function_index));
            }
            FunctionTypeShape shape;
            std::string why;
            if (!function_type_shape(module.types, symbol.type_id, shape, why)) {
                return fail(context + ": " + why);
            }
            if (shape.parameter_kinds.size() != function.parameter_count) {
                return fail(context + ": function type parameter count " +
                            std::to_string(shape.parameter_kinds.size()) +
                            " differs from the function header parameter_count " +
                            std::to_string(function.parameter_count));
            }
            if (shape.return_type_id != function.return_type_id) {
                return fail(context + ": function type return type id " +
                            std::to_string(shape.return_type_id) +
                            " differs from the function header return_type_id " +
                            std::to_string(function.return_type_id));
            }
            function_has_symbol[static_cast<std::size_t>(function_index)] = true;
            symbol.has_definition = true;
            symbol.definition_index = static_cast<std::uint32_t>(function_index);
            break;
        }
        case RcsSymbolKind::Global: {
            if (symbol.def_section != section_id(RcsModuleSectionId::Globals)) {
                return fail(context + " is a global symbol whose def_section is " +
                            std::to_string(symbol.def_section) +
                            " (expected GLOBALS)");
            }
            if (symbol.def_offset != 0) {
                return fail(context + ": stage-1 global def_offset must be 0 (got " +
                            std::to_string(symbol.def_offset) + ")");
            }
            if (global_symbol_ordinal >= module.globals.size()) {
                return fail(context + ": more D39 Global symbols than GLOBALS "
                            "records");
            }
            const LoadedGlobal& global = module.globals[global_symbol_ordinal];
            if (global.type_id != symbol.type_id) {
                return fail(context + ": symbol type_id " +
                            std::to_string(symbol.type_id) +
                            " differs from the GLOBALS record type_id " +
                            std::to_string(global.type_id));
            }
            symbol.has_definition = true;
            symbol.definition_index =
                static_cast<std::uint32_t>(global_symbol_ordinal);
            ++global_symbol_ordinal;
            break;
        }
        case RcsSymbolKind::Type: {
            if (symbol.def_section != section_id(RcsModuleSectionId::Types)) {
                return fail(context + " is a type symbol whose def_section is " +
                            std::to_string(symbol.def_section) +
                            " (expected TYPES)");
            }
            if (symbol.def_offset != 0) {
                return fail(context + ": stage-1 type def_offset must be 0 (got " +
                            std::to_string(symbol.def_offset) + ")");
            }
            std::uint32_t type_index = 0;
            if (!find_type_index(module.types, symbol.type_id, type_index)) {
                return fail(context + ": type symbol type_id " +
                            std::to_string(symbol.type_id) + " is not in TYPES");
            }
            symbol.has_definition = true;
            symbol.definition_index = type_index;
            break;
        }
        case RcsSymbolKind::Const: {
            if (symbol.def_section != section_id(RcsModuleSectionId::Const)) {
                return fail(context + " is a const symbol whose def_section is " +
                            std::to_string(symbol.def_section) +
                            " (expected CONST)");
            }
            if (symbol.def_offset != 0) {
                return fail(context + ": stage-1 const def_offset must be 0 (got " +
                            std::to_string(symbol.def_offset) + ")");
            }
            break;
        }
        default:
            return fail(context + " has an unsupported symbol kind");
        }

        if (symbol.binding == RcsSymbolBinding::Local) {
            module.local_symbols.push_back(static_cast<std::uint32_t>(index));
        } else if (symbol.binding != RcsSymbolBinding::Global &&
                   symbol.binding != RcsSymbolBinding::Weak) {
            return fail(context + " has an unsupported binding");
        }
    }

    if (global_symbol_ordinal != module.globals.size()) {
        return fail("module " + std::to_string(module.module_id) +
                    ": GLOBALS record " + std::to_string(global_symbol_ordinal) +
                    " has no D39 Global symbol");
    }

    // Every function except the hidden init/teardown functions must have
    // exactly one D39 Func symbol; both hidden functions must have none.
    for (std::size_t index = 0; index < module.functions.size(); ++index) {
        const LoadedFunction& function = module.functions[index];
        const std::string context = "module " + std::to_string(module.module_id) +
                                    " function " + std::to_string(index);
        if (function.hidden_init || function.hidden_teardown) {
            if (function_has_symbol[index]) {
                return fail(context + ": a hidden init/teardown function must not "
                            "have a D39 symbol");
            }
            if (function.symbol_id != 0) {
                return fail(context + ": hidden init/teardown function has nonzero "
                            "symbol_id");
            }
            continue;
        }
        if (!function_has_symbol[index]) {
            return fail(context + ": no D39 Func symbol points at this function");
        }
    }
    return true;
}

bool Loader::load_module(const RcsContainerModule& container_module,
                         const RcsContainerImage& image,
                         std::uint32_t container_index, std::uint32_t module_index,
                         LoadedModule& out) {
    RcsModuleImage module_image;
    try {
        module_image = rc::format::decodeRcsModule(container_module.blob);
    } catch (const RcsError& error) {
        return fail("module " + std::to_string(container_module.entry.module_id) +
                    ": RCSM1 decode failed: " + error.what());
    } catch (const std::exception& error) {
        return fail("module " + std::to_string(container_module.entry.module_id) +
                    ": RCSM1 decode failed: " + error.what());
    }

    const rc::format::RcsModuleHeader& header = module_image.header;
    const std::uint32_t module_id = header.module_id;
    const std::string context = "module " + std::to_string(module_id);
    if (header.flags != 0) {
        return fail(context + " has unsupported module flags " +
                    std::to_string(header.flags));
    }
    if (header.reserved2 != 0) {
        return fail(context + " has a nonzero reserved2 header field");
    }
    if (header.isa_version != container_isa_version_) {
        return fail(context + " isa_version " + std::to_string(header.isa_version) +
                    " does not match the container isa_version " +
                    std::to_string(container_isa_version_));
    }
    if (header.reloc_count != 0 ||
        !module_section(module_image, RcsModuleSectionId::Relocs).empty()) {
        return fail(context + " has a non-empty RELOCS table; stage 1 emits and "
                    "supports no relocations");
    }
    if (header.target_id != 0 && header.target_id != options_.target_id) {
        return fail(context + " target_id " + std::to_string(header.target_id) +
                    " is not selected");
    }
    for (std::size_t index = 0; index < module_image.section_table.size(); ++index) {
        if (module_image.section_table[index].flags != 0) {
            return fail(context + " section " + std::to_string(index + 1) +
                        " has unsupported flags " +
                        std::to_string(module_image.section_table[index].flags));
        }
    }

    out = LoadedModule{};
    out.module_index = module_index;
    out.container_index = container_index;
    out.module_id = module_id;
    out.target_id = header.target_id;
    out.init_rank = header.init_rank;
    out.flags = header.flags;
    out.isa_version = header.isa_version;
    out.symbol_count = header.symbol_count;
    out.reloc_count = header.reloc_count;

    if (!decode_metadata(module_image, module_id, out)) return false;

    rcif::GlobalTable globals;
    try {
        globals = rcif::decode_globals(
            module_section(module_image, RcsModuleSectionId::Globals));
    } catch (const rcif::Error& error) {
        return fail(context + ": D17 GLOBALS section rejected: " + error.what());
    } catch (const std::exception& error) {
        return fail(context + ": D17 GLOBALS section rejected: " + error.what());
    }

    // CODE parsing needs the constant/global/import counts for verification.
    std::uint32_t hidden_index = kLoadedNoIndex;
    std::uint32_t hidden_teardown_index = kLoadedNoIndex;
    if (!parse_code(module_section(module_image, RcsModuleSectionId::Code), module_id,
                    header.target_id, out.constants.constants.size(),
                    globals.globals.size(), out.imports.size(), module_index,
                    out.functions, hidden_index, hidden_teardown_index)) {
        return false;
    }
    out.hidden_init_function = hidden_index;
    out.hidden_teardown_function = hidden_teardown_index;

    if (!validate_globals(out, globals, out)) return false;
    if (!validate_symbols(out)) return false;
    return true;
}

bool Loader::build_global_symbol_table() {
    built_.global_symbols.clear();
    std::unordered_map<std::string, std::size_t> positions;
    for (const LoadedModule& module : built_.modules) {
        for (const LoadedSymbol& symbol : module.symbols) {
            if (symbol.binding == RcsSymbolBinding::Local) continue;
            LoadedGlobalSymbol entry;
            entry.name = symbol.name;
            entry.module_index = symbol.module_index;
            entry.module_id = module.module_id;
            entry.symbol_index = symbol.symbol_index;
            entry.kind = symbol.kind;
            entry.binding = symbol.binding;
            entry.type_id = symbol.type_id;
            entry.has_definition = symbol.has_definition;
            entry.definition_index = symbol.definition_index;

            auto found = positions.find(symbol.name);
            if (found == positions.end()) {
                positions.emplace(symbol.name, built_.global_symbols.size());
                built_.global_symbols.push_back(std::move(entry));
                continue;
            }
            LoadedGlobalSymbol& existing = built_.global_symbols[found->second];
            if (existing.binding == RcsSymbolBinding::Global &&
                symbol.binding == RcsSymbolBinding::Global) {
                return fail("duplicate strong global symbol '" + symbol.name +
                            "' in module " + std::to_string(existing.module_id) +
                            " and module " + std::to_string(module.module_id));
            }
            if (existing.binding == RcsSymbolBinding::Weak &&
                symbol.binding == RcsSymbolBinding::Weak) {
                return fail("duplicate weak global symbol '" + symbol.name +
                            "' in module " + std::to_string(existing.module_id) +
                            " and module " + std::to_string(module.module_id));
            }
            if (existing.binding == RcsSymbolBinding::Weak &&
                symbol.binding == RcsSymbolBinding::Global) {
                existing = std::move(entry); // strong definition wins over weak
            }
            // A strong existing definition wins over the incoming weak symbol.
        }
    }
    std::sort(built_.global_symbols.begin(), built_.global_symbols.end(),
              [](const LoadedGlobalSymbol& left, const LoadedGlobalSymbol& right) {
                  return left.name < right.name;
              });
    return true;
}

bool Loader::resolve_imports() {
    for (LoadedModule& module : built_.modules) {
        for (LoadedImport& import : module.imports) {
            const std::string context = "module " + std::to_string(module.module_id) +
                                        " import " + std::to_string(import.import_index) +
                                        " ('" + import.name + "')";
            if (import.name.empty()) {
                return fail(context + " has an empty name");
            }

            FunctionTypeShape expected_shape;
            rcif::TypeKind expected_global_kind = rcif::TypeKind::Void;
            bool expected_is_function = false;
            if (import.kind == RcsImportKind::Func) {
                expected_is_function = true;
                std::string why;
                if (!function_type_shape(module.types, import.expected_type,
                                         expected_shape, why)) {
                    return fail(context + ": expected_type " +
                                std::to_string(import.expected_type) + " is not a "
                                "usable function type: " + why);
                }
            } else if (import.kind == RcsImportKind::Global) {
                const rcif::TypeRecord* expected =
                    find_type(module.types, import.expected_type);
                if (import.expected_type == 0 || expected == nullptr) {
                    return fail(context + ": expected_type " +
                                std::to_string(import.expected_type) +
                                " is not in TYPES");
                }
                expected_global_kind = expected->kind;
            } else {
                return fail(context + " has unsupported import kind " +
                            std::to_string(static_cast<std::uint32_t>(import.kind)) +
                            " (stage 1 supports Func and Global imports)");
            }

            auto lower = std::lower_bound(
                built_.global_symbols.begin(), built_.global_symbols.end(),
                import.name,
                [](const LoadedGlobalSymbol& symbol, const std::string& name) {
                    return symbol.name < name;
                });
            const LoadedGlobalSymbol* provider =
                (lower != built_.global_symbols.end() && lower->name == import.name)
                    ? &*lower
                    : nullptr;

            if (provider == nullptr) {
                if (is_host_import_name(import.name)) {
                    if (!options_.allow_unresolved_host_imports) {
                        return fail(context + ": unresolved host import '" +
                                    import.name + "' (allow_unresolved_host_imports "
                                    "is false)");
                    }
                    import.resolution = LoadedImportResolution::UnresolvedHost;
                    LoadedUnresolvedImport unresolved;
                    unresolved.module_index = module.module_index;
                    unresolved.module_id = module.module_id;
                    unresolved.import_index = import.import_index;
                    unresolved.name = import.name;
                    unresolved.host = true;
                    built_.unresolved_imports.push_back(std::move(unresolved));
                    continue;
                }
                return fail(context + ": unresolved import (no global symbol '" +
                            import.name + "')");
            }

            if (import.kind == RcsImportKind::Func) {
                if (provider->kind != RcsSymbolKind::Func ||
                    !provider->has_definition) {
                    return fail(context + ": provider symbol '" + provider->name +
                                "' is not a defined function");
                }
                if (provider->module_index >= built_.modules.size()) {
                    return fail(context + ": provider module index is out of range");
                }
                const LoadedModule& provider_module =
                    built_.modules[provider->module_index];
                if (provider->definition_index >= provider_module.functions.size()) {
                    return fail(context + ": provider function index is out of range");
                }
                const LoadedFunction& provider_function =
                    provider_module.functions[provider->definition_index];
                if (provider_function.parameter_count !=
                    expected_shape.parameter_kinds.size()) {
                    return fail(context + ": arity mismatch (import expects " +
                                std::to_string(expected_shape.parameter_kinds.size()) +
                                ", provider has " +
                                std::to_string(provider_function.parameter_count) + ")");
                }
                FunctionTypeShape provider_shape;
                std::string why;
                if (!function_type_shape(provider_module.types, provider->type_id,
                                         provider_shape, why)) {
                    return fail(context + ": provider symbol type is invalid: " + why);
                }
                if (provider_shape.parameter_kinds != expected_shape.parameter_kinds) {
                    return fail(context + ": parameter type kinds differ from the "
                                "provider function type");
                }
                if (provider_shape.return_kind != expected_shape.return_kind) {
                    return fail(context + ": return type kind differs from the "
                                "provider function type");
                }
                import.resolution = LoadedImportResolution::ResolvedSymbol;
                import.provider_module_index = provider->module_index;
                import.provider_module_id = provider->module_id;
                import.provider_symbol_index = provider->symbol_index;
                import.provider_binding = provider->binding;
                import.provider_function = provider->definition_index;
            } else {
                if (provider->kind != RcsSymbolKind::Global ||
                    !provider->has_definition) {
                    return fail(context + ": provider symbol '" + provider->name +
                                "' is not a defined global");
                }
                if (provider->module_index >= built_.modules.size()) {
                    return fail(context + ": provider module index is out of range");
                }
                const LoadedModule& provider_module =
                    built_.modules[provider->module_index];
                if (provider->definition_index >= provider_module.globals.size()) {
                    return fail(context + ": provider global index is out of range");
                }
                const LoadedGlobal& provider_global =
                    provider_module.globals[provider->definition_index];
                const rcif::TypeRecord* provider_type =
                    find_type(provider_module.types, provider_global.type_id);
                if (provider_type == nullptr) {
                    return fail(context + ": provider global type is not in TYPES");
                }
                if (provider_type->kind != expected_global_kind) {
                    return fail(context + ": global type kind differs from the "
                                "provider global type");
                }
                import.resolution = LoadedImportResolution::ResolvedSymbol;
                import.provider_module_index = provider->module_index;
                import.provider_module_id = provider->module_id;
                import.provider_symbol_index = provider->symbol_index;
                import.provider_binding = provider->binding;
                import.provider_global = provider->definition_index;
            }
        }
    }
    return true;
}

bool Loader::build_init_order() {
    const std::size_t count = built_.modules.size();
    std::unordered_map<std::uint32_t, std::uint32_t> selected_by_id;
    for (std::size_t index = 0; index < count; ++index) {
        selected_by_id.emplace(built_.modules[index].module_id,
                               static_cast<std::uint32_t>(index));
    }

    std::vector<std::vector<std::uint32_t>> dependents(count);
    std::vector<std::uint32_t> indegree(count, 0);
    for (const rc::format::RcsDependency& dependency : dependencies_) {
        auto from = selected_by_id.find(dependency.from_module);
        auto to = selected_by_id.find(dependency.to_module);
        if (from == selected_by_id.end() || to == selected_by_id.end()) {
            // The dependency touches an unselected module; that module is not
            // initialized in this selection.  Unknown endpoints were rejected
            // by validate_manifest.
            continue;
        }
        // "from depends on to": to must initialize before from.
        ++indegree[from->second];
        dependents[to->second].push_back(from->second);
    }

    std::vector<bool> done(count, false);
    built_.init_order.clear();
    built_.init_order.reserve(count);
    for (std::size_t step = 0; step < count; ++step) {
        std::size_t best = count;
        for (std::size_t index = 0; index < count; ++index) {
            if (done[index] || indegree[index] != 0) continue;
            if (best == count ||
                built_.modules[index].init_rank < built_.modules[best].init_rank ||
                (built_.modules[index].init_rank ==
                     built_.modules[best].init_rank &&
                 built_.modules[index].module_id <
                     built_.modules[best].module_id)) {
                best = index;
            }
        }
        if (best == count) {
            return fail("module initialization dependency cycle among the selected "
                        "modules");
        }
        done[best] = true;
        built_.init_order.push_back(static_cast<std::uint32_t>(best));
        for (std::uint32_t dependent : dependents[best]) {
            if (!done[dependent] && indegree[dependent] > 0) {
                --indegree[dependent];
            }
        }
    }
    return true;
}

bool Loader::run() {
    output_ = LoadedProgram{};
    if (options_.target_id >= rc::format::kRcsTargetCount) {
        return fail("LoaderOptions::target_id " + std::to_string(options_.target_id) +
                    " is outside the D39 target range 0..4");
    }

    RcsContainerImage image;
    try {
        image = rc::format::decodeRcsContainer(container_);
    } catch (const RcsError& error) {
        return fail("RCS1 container rejected: " + std::string(error.what()));
    } catch (const std::exception& error) {
        return fail("RCS1 container rejected: " + std::string(error.what()));
    }

    container_isa_version_ = image.header.isa_version;
    if (!validate_header(image)) return false;
    if (!validate_container_sections(image)) return false;
    if (!validate_targets(image)) return false;
    if (!validate_manifest(image)) return false;
    dependencies_ = image.manifest.dependencies;

    built_ = LoadedProgram{};
    built_.options = options_;
    built_.abi_major = image.header.abi_major;
    built_.abi_minor = image.header.abi_minor;
    built_.compiler_version = image.header.compiler_version;
    built_.isa_version = image.header.isa_version;

    std::unordered_set<std::uint32_t> selected_module_ids;
    for (std::size_t index = 0; index < image.modules.size(); ++index) {
        const RcsContainerModule& container_module = image.modules[index];
        const bool selected =
            container_module.entry.target_id == 0 ||
            (options_.target_id != 0 &&
             container_module.entry.target_id == options_.target_id);
        if (!selected) {
            LoadedExcludedModule excluded;
            excluded.container_index = static_cast<std::uint32_t>(index);
            excluded.module_id = container_module.entry.module_id;
            excluded.target_id = container_module.entry.target_id;
            excluded.init_rank = container_module.entry.init_rank;
            built_.excluded_modules.push_back(excluded);
            continue;
        }
        if (container_module.entry.codec != rc::format::kRcsCodecNone) {
            return fail("module " +
                        std::to_string(container_module.entry.module_id) +
                        " uses codec " +
                        std::to_string(container_module.entry.codec) +
                        "; the stage-1 loader has no decompressor and supports "
                        "codec 0 only");
        }
        if (!selected_module_ids.insert(container_module.entry.module_id).second) {
            return fail("duplicate selected module_id " +
                        std::to_string(container_module.entry.module_id));
        }
        LoadedModule module;
        if (!load_module(container_module, image,
                         static_cast<std::uint32_t>(index),
                         static_cast<std::uint32_t>(built_.modules.size()),
                         module)) {
            return false;
        }
        built_.modules.push_back(std::move(module));
    }

    if (built_.modules.empty()) {
        return fail("no modules selected for target_id " +
                    std::to_string(options_.target_id));
    }

    if (!build_global_symbol_table()) return false;
    if (!resolve_imports()) return false;
    if (!build_init_order()) return false;

    output_ = std::move(built_);
    return true;
}

} // namespace

bool load_and_link_rcs(const rc::format::Bytes& container, LoadedProgram& program,
                       rc::Diagnostics& diagnostics, const LoaderOptions& options) {
    program = LoadedProgram{};
    try {
        Loader loader(container, program, diagnostics, options);
        if (!loader.run()) {
            program = LoadedProgram{};
            return false;
        }
        return true;
    } catch (const std::exception& error) {
        diagnostics.error("E_BACKEND_UNSUPPORTED", rc::SourceLocation{},
                          "RCS1 loader: " + std::string(error.what()));
        program = LoadedProgram{};
        return false;
    } catch (...) {
        diagnostics.error("E_BACKEND_UNSUPPORTED", rc::SourceLocation{},
                          "RCS1 loader: unknown failure");
        program = LoadedProgram{};
        return false;
    }
}

} // namespace rc::backend
