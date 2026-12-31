#ifndef RC_BACKEND_RCS_LOADER_HPP
#define RC_BACKEND_RCS_LOADER_HPP

// RCS1 loader/linker, stage 1.
//
// This pass decodes one RCS1 container produced by rcs_emitter, selects the
// modules for one target, parses every selected RCSM1 module, validates the
// stage-1 CODE layout, resolves D39 imports against exported D39 symbols and
// computes the module initialization order.  It does NOT apply relocations,
// rewrite CODE, JIT, execute or AOT.  The resolved import table is exposed so
// that a later JIT can bind CALL_EXT sites.
//
// Public entry point
// ------------------
//   bool load_and_link_rcs(const rc::format::Bytes& container,
//                          LoadedProgram& program,
//                          rc::Diagnostics& diagnostics,
//                          const LoaderOptions& options = {});
//
// On success returns true, fills `program` with a deterministic result and
// appends no diagnostics.  On failure returns false, appends at least one
// diagnostic and resets `program` to an empty LoadedProgram.  Failures that
// are structural, unsupported or link-level use E_BACKEND_UNSUPPORTED; a D37
// instruction-stream decode/verify failure uses E_BACKEND_VERIFY.
//
// Options
// -------
//   target_id                       Exact target to link for (0..4).  Target 0
//                                   is the common target and selects only
//                                   common modules.  A nonzero target selects
//                                   every common module (target_id 0) plus every
//                                   exact module whose target_id equals it.
//   allow_unresolved_host_imports   Allow an unresolved import whose name
//                                   starts with "host::" (the D17 host import
//                                   convention, for example "host::print").  It
//                                   stays in LoadedProgram::unresolved_imports.
//                                   When false such an import is a link error.
//                                   Unresolved imports without the "host::"
//                                   prefix are always link errors.
//
// Target selection
// ----------------
// * The TARGETS section must contain an entry for LoaderOptions::target_id
//   (including 0).  A missing entry is E_BACKEND_UNSUPPORTED even when no
//   module uses it: the caller asked for that target.  Because common modules
//   (target_id 0) are always selected, a container that contains any common
//   module must also contain a target_id 0 entry.  An exact-target-only
//   container therefore needs only its own target entry.
// * Target entries used by this selection (the requested target and, when the
//   container has common modules, target 0) must have pointer_size == 8,
//   feature_bits == 0 and reserved == 0.  os/arch/abi are recorded by the
//   format and not interpreted.
// * Selected modules are kept in container order.  Every other module is
//   reported in LoadedProgram::excluded_modules and is not parsed by this
//   loader.
// * decodeRcsContainer fully validates every codec-0 module blob in the
//   container, including non-selected ones, before target selection.  A
//   malformed unselected codec-0 module therefore fails before this loader can
//   ignore it.  codec-1/2 blobs are not decompressed by the format layer; this
//   loader ignores an unselected codec-1/2 module and rejects a selected one.
//
// Container/module validation
// ---------------------------
// The format decoder validates the RCS1 header, section table, hashes, codec-0
// module blob hashes/checksums, module headers and the record tables.  This
// loader additionally requires:
//   * container abi_major == 1 (the stage-1 ABI; abi_minor and
//     compiler_version are recorded but not interpreted);
//   * container flags == 0, container reserved/reserved3 == 0, container
//     section flags == 0; container EXTINFO and EMBED must be empty (stage 1
//     defines no semantics for them); container DEBUG is ignored as opaque;
//   * manifest.link_flags == 0 (stage 1 implements neither the weak-override
//     nor the dead-code-elimination policy), and every MANIFEST dependency
//     endpoint names a module in the container; dependency edges that touch an
//     unselected module are ignored for initialization order;
//   * module flags == 0, module section flags == 0, module header reserved2 ==
//     0, module isa_version == container isa_version;
//   * selected module codec == 0 (no decompressor exists for codec 1/2);
//   * for D39 target rules, a module is either common (target 0) or exact for
//     LoaderOptions::target_id;
//   * no selected module starts with a nonzero RELOCS payload/reloc_count.  D39
//     stage 1 emits no relocations; a non-empty table is rejected instead of
//     being ignored;
//   * at least one module is selected.
// Module ids are arbitrary unique u32 values.  DEBUG payloads are opaque and
// ignored.  Names are ranges into the module NAMES payload.
//
// Stage-1 CODE layout
// -------------------
// The CODE parser consumes exactly the layout documented in rcs_emitter.hpp:
// u32 code_version (1), u32 function_count, 16-byte function table entries,
// 48-byte function headers, then 12-byte-aligned instruction streams encoded
// with rcs_encode_stream.  It validates:
//   * code_version, function_count, dense function ids (table and header equal
//     the function index), header table offsets, code offsets, instruction
//     counts, 12-byte alignment/consecutive streams, zero padding, code bounds,
//     exact CODE payload size, exception_count == 0, flags == 0, reserved == 0;
//   * header target_id is either 0 (common code) or the module target id;
//   * parameter_count <= max_locals; a symbol-less function has parameter_count
//     0 and return_type_id 0; every other function has a nonzero return type;
//   * every instruction stream decodes and passes rcs_verify_stream with the
//     module's constant/local/global/function/import bounds.
// A symbol-less function (D37 symbol_id 0) is a hidden module function: flags
// 0 is the hidden module global-init function and flags bit 0
// (kRcsFunctionFlagHiddenTeardown, the additive M1D-B2b extension) is the
// hidden module-teardown function. At most one of each is allowed. Both appear
// in CODE but have no D39 symbol; all other function flags values are rejected.
// A teardown function is not referenced by any GLOBALS record and is not part
// of init_functions; it runs after the entry returns normally.
//
// Symbols and D39 implicit ids
// ----------------------------
// D39 stores no D17 symbol id.  Function symbols are bound by their def_offset,
// which must equal the FunctionHeader they point at.  Global symbols have no
// persisted record offset in stage 1, so they are bound in D39 symbol order to
// the GLOBALS records in record order (the emitter writes D39 symbols in D17
// symbol order and the D17 lowering writes globals in GLOBALS order).  Type and
// Const symbols are bound through their type_id where possible:
//   * a D39 Func symbol must have def_section CODE and def_offset equal to a
//     FunctionHeader of this module whose symbol_id is nonzero;
//   * a D39 Global symbol must have def_section GLOBALS, def_offset 0, and its
//     type_id must equal the next GLOBALS record's type_id;
//   * a D39 Type symbol must have def_section TYPES, def_offset 0 and an
//     existing type_id; its definition_index is the TYPES vector index;
//   * a D39 Const symbol must have def_section CONST and def_offset 0.  D39
//     stage 1 does not persist a constant record id, so it has no definition
//     index; its type_id is not resolved.
// Every function with symbol_id != 0 must have exactly one D39 Func symbol,
// the hidden symbol_id 0 function must have none, and every GLOBALS record
// must have a D39 Global symbol.  Function symbol ids must be nonzero and
// unique; GLOBALS symbol_id values must be nonzero and unique.  The numeric
// symbol ids need not equal D39 positions.  D39 symbol flags are preserved
// verbatim and not interpreted.
//
// Func symbol type_id must name a Function/Method TYPES record whose Return
// item type id equals the function header's return_type_id and whose Parameter
// item count equals the header's parameter_count.  A Global symbol's type_id
// must match the GLOBALS record, which must name an existing TYPES record.
// GLOBALS flags must be 0 (stage 1 supports no static/thread-local/guard
// flags).  Zero/Const/Function init_ref values are validated against the
// CONST/function tables, and D37 stage 1 requires a Function init_ref to name
// the hidden symbol_id 0 function.
//
// Symbol binding
// --------------
// LOCAL symbols are recorded per module (LoadedModule::local_symbols) and never
// satisfy imports.  GLOBAL symbols are strong definitions.  WEAK symbols follow
// D39 9: GLOBAL + GLOBAL is a duplicate-strong error, WEAK + WEAK is a
// duplicate-weak error, and GLOBAL wins over WEAK.  A global symbol table with
// unique names is exposed in LoadedProgram::global_symbols, sorted by name.
// For a same-name GLOBAL/WEAK merge the GLOBAL entry's kind is the one kept.
// UNKNOWN binding/kind values are rejected by the format decoder.
//
// Imports
// -------
// Each selected module's D39 IMPORTS are parsed by decodeRcsImportTable.  Only
// Func and Global imports are supported; Type/Const imports are stage-1
// unsupported.  Symbol and import names must be non-empty.  An import name is
// the D39 qualified name ("provider::name", or just "name") and is matched
// literally against global symbol names.  Local symbols never satisfy imports.
// Resolution follows D39 9 (the unique GLOBAL/selected-WEAK binding from the
// global symbol table).
//   * Resolved: resolution == ResolvedSymbol, with provider module, module id,
//     symbol index, provider binding, and provider function/global definition.
//   * Unresolved and the name starts with "host::" followed by a non-empty
//     name: resolution == UnresolvedHost.  Allowed only when
//     allow_unresolved_host_imports is true, and recorded in
//     LoadedProgram::unresolved_imports.  Otherwise it is an
//     E_BACKEND_UNSUPPORTED link error.
//   * Unresolved and the name does not start with "host::": always a link
//     error.  There is no ambiguity after the global symbol table is built:
//     duplicate strong/weak names already failed there.
// For Func imports, expected_type must name a Function/Method TYPES record; the
// imported arity is checked against the provider header and the provider
// function type.  Parameter and return type kinds are compared when the type
// records are available.  For Global imports expected_type must name an existing
// type and its kind must match the provider global's type kind.  Import flags
// are preserved verbatim.  No CALL_EXT operand is rewritten; a later JIT uses
// the resolution table.
//
// Initialization
// --------------
// For each selected module the loader scans GLOBALS in record order, collects
// every init_kind == Function init_ref, deduplicates by D37 function id and
// preserves first-seen order in LoadedModule::init_functions.  The hidden
// symbol_id 0 function with flags 0, when present, is exposed as
// LoadedModule::hidden_init_function.  The additive hidden module-teardown
// function is exposed as LoadedModule::hidden_teardown_function and is never
// part of init_functions.  For a later JIT the per-module init sequence is
// init_functions; the hidden init function is normally the single entry emitted
// by the D17 lowering. Teardown is run after the entry returns, walking
// LoadedProgram::init_order in reverse (a module tear-down runs before its
// dependencies' tear-down) and calling each module's hidden teardown function
// once. It does not run when the entry exits through EXIT or fails at run time.
//
// The final module order is a topological order of the selected modules:
// MANIFEST dependencies name "from depends on to", so `to` initializes before
// `from`.  Available modules are chosen by (init_rank ascending, module_id
// ascending), matching D39 11.  Dependencies with an endpoint outside the
// selection are ignored; dependencies with an unknown endpoint are rejected.
// A cycle among selected modules (including a self-dependency) is an error.
// The result is LoadedProgram::init_order, a list of indexes into
// LoadedProgram::modules.
//
// Known stage-1 limitations
// -------------------------
// * D17 STRINGS indices are not part of an RCSM1 module; only the raw NAMES
//   pool is stored.  TYPES name_ref values therefore cannot be resolved to
//   names by this loader and are preserved as raw D17 ids.
// * TYPE layout, TYPE symbol resolution across modules and relocations are not
//   applied.  CODE is never rewritten.
// * No JIT, execution or AOT is implemented.
// * A resolved cross-module import compares arity and coarse type kinds (type
//   record kinds), not canonical type identity.

#include "rc/common/diagnostic.hpp"
#include "rc/format/isa.hpp"
#include "rc/format/rcif.hpp"
#include "rc/format/rcs.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace rc::backend {

// Sentinel for "no index/definition" used by the loaded-program structures.
inline constexpr std::uint32_t kLoadedNoIndex = 0xFFFFFFFFu;

struct LoaderOptions {
    // Exact target to link for, 0..4.  Target 0 selects only common modules;
    // a nonzero target selects common modules plus exact modules of that
    // target.  See the file header for the TARGETS requirement.
    std::uint16_t target_id = 0;
    // Allow unresolved imports whose name starts with "host::".  They remain
    // visible in LoadedProgram::unresolved_imports and in each LoadedImport's
    // resolution.  When false such an import is a link error.
    bool allow_unresolved_host_imports = true;
};

enum class LoadedImportResolution : std::uint8_t {
    Unresolved = 0,     // never present in a successful result
    ResolvedSymbol = 1, // provider module/symbol/definition fields are set
    UnresolvedHost = 2, // allowed host import, no provider
};

// One parsed function.  `function_index` is the D37 function id (its dense
// index in the module); `symbol_id` is the D17 symbol id carried by the D37
// header (0 only for the hidden global-init function).  `code` is the decoded
// D37 instruction stream; no instruction has been rewritten.
struct LoadedFunction {
    std::uint32_t module_index = 0;
    std::uint32_t function_index = 0;
    std::uint32_t module_id = 0;
    std::uint32_t target_id = 0;
    std::uint32_t symbol_id = 0;
    std::uint32_t return_type_id = 0;
    std::uint32_t parameter_count = 0;
    std::uint32_t max_locals = 0;
    std::uint32_t max_stack = 0;
    std::uint32_t header_offset = 0;
    std::uint32_t code_offset = 0;
    // Symbol-less hidden functions. Exactly one function per module may be the
    // hidden init function (CODE FunctionHeader flags 0) and at most one may
    // be the hidden module-teardown function (flags bit 0,
    // kRcsFunctionFlagHiddenTeardown). `hidden_init` is the original field;
    // `hidden_teardown` is the additive M1D-B2b field.
    bool hidden_init = false;
    bool hidden_teardown = false;
    std::vector<rc::format::RCSInstr> code;
};

// One parsed GLOBALS record.  init_ref keeps its stage-1 D37 meaning (const
// index for Const, D37 function id for Function, 0 for Zero).
struct LoadedGlobal {
    std::uint32_t module_index = 0;
    std::uint32_t global_index = 0;
    std::uint64_t global_id = 0;
    std::uint64_t symbol_id = 0;
    std::uint64_t type_id = 0;
    rc::format::rcif::GlobalInitKind init_kind =
        rc::format::rcif::GlobalInitKind::Zero;
    std::uint64_t init_ref = 0;
    std::uint16_t flags = 0;
};

// One resolved (or allowed-unresolved) D39 import.  provider_module_index is
// an index into LoadedProgram::modules and provider_symbol_index is an index
// into that module's D39 symbol table.  For a resolved Func import
// provider_function is a function index in the provider module and
// provider_global is kLoadedNoIndex; for a resolved Global import
// provider_global is a global index in the provider module and
// provider_function is kLoadedNoIndex.  provider_binding is the chosen
// provider's D39 binding (Global or Weak).  An UnresolvedHost import has no
// provider indexes.
struct LoadedImport {
    std::uint32_t module_index = 0;
    std::uint32_t import_index = 0;
    std::string name;
    rc::format::RcsImportKind kind = rc::format::RcsImportKind::Func;
    std::uint16_t flags = 0;
    std::uint32_t expected_type = 0;
    LoadedImportResolution resolution = LoadedImportResolution::Unresolved;
    std::uint32_t provider_module_index = kLoadedNoIndex;
    std::uint32_t provider_module_id = 0;
    std::uint32_t provider_symbol_index = kLoadedNoIndex;
    rc::format::RcsSymbolBinding provider_binding =
        rc::format::RcsSymbolBinding::Local;
    std::uint32_t provider_function = kLoadedNoIndex;
    std::uint32_t provider_global = kLoadedNoIndex;
};

// One D39 symbol.  `symbol_index` is its position in the module's D39 symbol
// table.  `definition_index` is the function index for Func, the global index
// for Global, and the TYPES vector index for Type.  Const symbols have no
// definition index.  `has_definition` tells whether definition_index is
// meaningful.
struct LoadedSymbol {
    std::uint32_t module_index = 0;
    std::uint32_t symbol_index = 0;
    std::string name;
    rc::format::RcsSymbolKind kind = rc::format::RcsSymbolKind::Func;
    rc::format::RcsSymbolBinding binding = rc::format::RcsSymbolBinding::Local;
    std::uint32_t type_id = 0;
    std::uint32_t def_section = 0;
    std::uint32_t def_offset = 0;
    std::uint32_t flags = 0;
    bool has_definition = false;
    std::uint32_t definition_index = kLoadedNoIndex;
};

// One selected module with its parsed sections and link-time data.
struct LoadedModule {
    std::uint32_t module_index = 0;     // index in LoadedProgram::modules
    std::uint32_t container_index = 0;  // index in the container MODULES table
    std::uint32_t module_id = 0;
    std::uint16_t target_id = 0;
    std::uint32_t init_rank = 0;
    std::uint32_t flags = 0;
    std::uint32_t isa_version = 0;
    std::uint32_t symbol_count = 0;
    std::uint32_t reloc_count = 0;
    rc::format::Bytes names;            // raw NAMES pool
    rc::format::rcif::ConstPool constants;
    rc::format::rcif::TypeTable types;
    std::vector<LoadedGlobal> globals;  // GLOBALS record order
    std::vector<LoadedFunction> functions; // D37 function id order
    std::vector<LoadedSymbol> symbols;     // D39 symbol position order
    std::vector<LoadedImport> imports;     // D39 import order
    std::vector<std::uint32_t> local_symbols; // indexes into symbols
    // Deduplicated init_kind == Function init_refs, first-seen GLOBALS order.
    std::vector<std::uint32_t> init_functions;
    // The function with D37 symbol_id 0 and CODE FunctionHeader flags 0, or
    // kLoadedNoIndex.
    std::uint32_t hidden_init_function = kLoadedNoIndex;
    // M1D-B2b additive: the function with D37 symbol_id 0 and CODE
    // FunctionHeader flags bit 0 (the hidden module-teardown function), or
    // kLoadedNoIndex. It is run once after the program entry returns normally
    // (never on exit/runtime-error paths).
    std::uint32_t hidden_teardown_function = kLoadedNoIndex;
};

struct LoadedExcludedModule {
    std::uint32_t container_index = 0;
    std::uint32_t module_id = 0;
    std::uint16_t target_id = 0;
    std::uint32_t init_rank = 0;
};

// One name in the link-time global symbol table.  `binding` is the selected
// provider's binding (Global or Weak); the table has already applied D39 9.
struct LoadedGlobalSymbol {
    std::string name;
    std::uint32_t module_index = 0;
    std::uint32_t module_id = 0;
    std::uint32_t symbol_index = 0;
    rc::format::RcsSymbolKind kind = rc::format::RcsSymbolKind::Func;
    rc::format::RcsSymbolBinding binding = rc::format::RcsSymbolBinding::Global;
    std::uint32_t type_id = 0;
    bool has_definition = false;
    std::uint32_t definition_index = kLoadedNoIndex;
};

struct LoadedUnresolvedImport {
    std::uint32_t module_index = 0;
    std::uint32_t module_id = 0;
    std::uint32_t import_index = 0;
    std::string name;
    bool host = true;
};

// The link result.  `modules` are selected modules in container order;
// `excluded_modules` are the rest.  `init_order` is a list of indexes into
// `modules`.  `global_symbols` is sorted by name.  `unresolved_imports` lists
// the allowed unresolved host imports in selected-module/import order.
struct LoadedProgram {
    LoaderOptions options;
    std::uint16_t abi_major = 0;
    std::uint16_t abi_minor = 0;
    std::uint32_t compiler_version = 0;
    std::uint32_t isa_version = 0;
    std::vector<LoadedModule> modules;
    std::vector<LoadedExcludedModule> excluded_modules;
    std::vector<std::uint32_t> init_order;
    std::vector<LoadedGlobalSymbol> global_symbols;
    std::vector<LoadedUnresolvedImport> unresolved_imports;
};

// Loads and links one RCS1 container.  See the file header for the full
// contract.  The output is cleared on failure and no partial result is
// returned.
bool load_and_link_rcs(const rc::format::Bytes& container, LoadedProgram& program,
                       rc::Diagnostics& diagnostics,
                       const LoaderOptions& options = {});

} // namespace rc::backend

#endif
