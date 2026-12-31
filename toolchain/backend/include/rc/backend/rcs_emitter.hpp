#ifndef RC_BACKEND_RCS_EMITTER_HPP
#define RC_BACKEND_RCS_EMITTER_HPP

// RCS1 stage 1: serialize one D37Module into one RCSM1 module and into one
// RCS1 container holding that module.
//
// Scope
// -----
// Serialization only.  This file does NOT implement a loader, linker, target
// selector, relocation engine, debug-info producer or JIT.  D37 stage 1 only
// produces a single portable (common-target) module, so there is no reason to
// emit more than one module.
//
// D39 fixes the RCS1/RCSM1 headers, section tables, symbol/import/reloc record
// shapes and hashes, but it deliberately leaves the CODE/CONST/TYPES/GLOBALS/
// NAMES payload layouts and several identifier spaces under-specified.  The
// choices below are the stage-1 conventions.  They are deterministic and are
// documented here so that a later loader/linker can consume them without
// guessing.  The format library (rc/format/rcs.hpp) remains the authority for
// the bytes it defines; this emitter calls encodeRcsModule/encodeRcsContainer
// and never hand-rolls checksums or section hashes.
//
// Container and module identity
// -----------------------------
// The whole D37Module becomes one module in one container:
//   container abi_major    = kRcsEmitterAbiMajor (1)
//   container abi_minor    = kRcsEmitterAbiMinor (0)
//   container compiler_ver = kRcsEmitterCompilerVersion (1)
//   container isa_version  = rc::format::kRcsIsaVersion (0x00010000)
//   container flags        = 0, fingerprint = 16 zero bytes
//   MANIFEST               = version 1, link_flags 0, no dependencies
//   TARGETS                = one common target entry:
//                            target_id 0, pointer_size 8, os/arch/abi 0,
//                            feature_bits 0, reserved 0
//   MODULES                = one entry for the module below
//   EXTINFO/EMBED/DEBUG    = empty (zero-size sections)
//
// The child module is:
//   target_id  = 0 (common)
//   module_id  = 1
//   init_rank  = 0
//   flags      = 0
//   isa_version = container isa_version
//   section flags = 0 for all nine sections
//
// Sections (module section ids from D39 7.2)
// ------------------------------------------
//   0x01 CODE     stage-1 function table + headers + instruction streams (below)
//   0x02 CONST    rcif::encode_consts of D37Module::constants
//   0x03 TYPES    rcif::encode_types of D37Module::types
//   0x04 GLOBALS  rcif::encode_globals of a D17 GlobalTable built from
//                 D37Module::globals
//   0x05 NAMES    raw byte pool (below)
//   0x06 SYMBOLS  rcif/format symbol table built from D37Module::symbols
//   0x07 IMPORTS  rcif/format import table built from D37Module::imports
//   0x08 RELOCS   empty (no relocations in stage 1)
//   0x09 DEBUG    empty
//
// CODE payload
// ------------
// Every offset in this layout is relative to the start of the CODE payload.
// All fields are little-endian u32.  N is D37Module::functions.size().
//
//   +0  u32 code_version          = kRcsCodeSectionVersion (1)
//   +4  u32 function_count        = N
//   +8  FunctionTableEntry[N], 16 bytes each, in D37 function order:
//         +0  u32 func_id          D37Function::func_id (must equal its index)
//         +4  u32 header_offset    offset of this function's FunctionHeader
//         +8  u32 code_offset      offset of this function's instruction stream
//         +12 u32 instruction_count = D37Function::code.size()
//   +8 + 16*N  FunctionHeader[N], 48 bytes each, in D37 function order:
//         +0  u32 func_id
//         +4  u32 symbol_id        D17 symbol id (0 for the hidden init function)
//         +8  u32 return_type_id   D17 type id (0 for the hidden init function)
//         +12 u32 parameter_count
//         +16 u32 max_locals
//         +20 u32 max_stack
//         +24 u32 target_id        (0, common)
//         +28 u32 instruction_count
//         +32 u32 code_offset
//         +36 u32 exception_count  (0)
//         +40 u32 flags            (0, or kRcsFunctionFlagHiddenTeardown for
//                                  the hidden module-teardown function)
//         +44 u32 reserved         (0)
//   instruction streams in function order, each at its code_offset:
//         rcs_encode_stream(D37Function::code), exactly 12*instruction_count
//         bytes (the D37 12-byte instruction encoding).  Every code_offset is a
//         multiple of 12 relative to the CODE payload start.  The first stream
//         starts at align_up(8 + 16*N + 48*N, 12).  Padding bytes are zero.
//         Instruction streams are consecutive in function order and never
//         overlap.
//
// Consequences:
//   * Function headers are contiguous, at 8 + 16*N + 48*i for function i.
//   * A D39 symbol for a function uses def_section = 1 (CODE) and def_offset =
//     that function's header_offset (not its code_offset).
//   * D37Function::d17_func_id and ::blocks are analysis/construction metadata
//     and are not serialized.  No exception table payload is emitted in stage 1;
//     the header only records exception_count = 0.
//   * N = 0 is valid: the CODE payload is then the 8-byte version/count header
//     and contains no headers or instruction streams.
//
// Conventions for ids and fields
// ------------------------------
// All D37/D17 ids that cross into a D39/CODE field are u32.  A value that does
// not fit u32 is rejected (failure, not truncation).
//
// CONST
//   The payload is exactly rcif::encode_consts over a ConstPool holding
//   D37Module::constants in vector order.  Record position = D37 constant index
//   (the index used by PUSH_CONST `a`).  The D17 Constant::id field inside each
//   record is preserved verbatim (it is the original D17 id); it is not a D37
//   index.  In the current D17 lowering constant ids are dense and equal to
//   their positions, so the two coincide there.
//
// TYPES
//   The payload is exactly rcif::encode_types(D37Module::types).  D17 type ids
//   are preserved, so every type-id operand in CODE, function headers, SYMBOLS
//   and IMPORTS uses the D17 type id space.
//
// GLOBALS
//   The payload is exactly rcif::encode_globals over a GlobalTable whose entry
//   i is D37Module::globals[i] with fields global_id, symbol_id, type_id,
//   init_kind, init_ref and flags copied.  Record position = D37 global index;
//   global_id/symbol_id/type_id stay D17 ids.  init_ref keeps its D37 meaning:
//   D37 constant index for Const, D37 function id for Function, 0 for Zero.
//
// NAMES
//   Raw pool: the bytes of every D37Module::strings entry, in index order,
//   concatenated with no separators or terminators.  Then, in import order,
//   each distinct qualified import name (below) that is not already present in
//   the D17 string table is appended; a qualified name already present in the
//   D17 table reuses the first such D17 string's offset.  A name range is
//   simply [name_off, name_off+name_len) into this payload.  D17 string index ->
//   offset is the prefix sum of the D17 entries.
//
// SYMBOLS
//   One D39 SymbolEntry per D17 symbol, in D17 symbol order.  No symbol is
//   fabricated for the hidden global-init function or the hidden
//   module-teardown function (both have symbol_id 0); they appear only in the
//   CODE function table/headers, distinguished there by FunctionHeader flags
//   bit 0.  D17 symbol ids are not stored in
//   D39 (D39 symbols are implicit by position).
//     kind:  Function -> FUNC, Type -> TYPE, Global -> GLOBAL,
//            Constant -> CONST.  TemplateGroup/TemplateMember are unsupported.
//     binding: GLOBAL when D17 kSymbolFlagExported is set, otherwise LOCAL.
//              (D17 has no weak flag; WEAK is never emitted in stage 1.)
//     type_id: D17 Symbol::signature_ref verbatim (function signature type id
//              or global/other declared type id).
//     flags:  D17 Symbol::flags verbatim (stage-1 carry-through; D39 does not
//             assign flag bits yet).  A symbol with symbol_id 0 is rejected, so
//             the hidden init function can never gain a symbol.
//     name_off/name_len: the symbol's D17 name_ref mapped through NAMES.
//     def_section/def_offset:
//       Function: section 0x01 (CODE), def_offset = function header offset.
//       Global:   section 0x04 (GLOBALS), def_offset = 0.  The globals payload
//                 is D17 varuint-encoded by rcif::encode_globals and the format
//                 crate exposes no per-record byte offset; 0 means "not
//                 computed in stage 1", not "first record".
//       Type:     section 0x03 (TYPES), def_offset = 0 (same reason).
//       Constant: section 0x02 (CONST), def_offset = 0 (same reason).
//   For Function/Global symbols, definition_ref must name a D37 function/global
//   whose symbol_id agrees with the symbol.
//
// IMPORTS
//   One D39 ImportEntry per D37 import, in D37 import order, kind = FUNC.
//   expected_type = D17 signature_ref (D17 type id) verbatim.  D17 import_id is
//   not stored in D39 (imports are implicit by position); CALL_EXT `a` already
//   uses the D37 import id, which is the D37Module::imports position.
//   Import name = provider string + "::" + name string, or just the name string
//   when the provider is empty.  Example: provider "host", name "print" ->
//   "host::print".  Only D17 Import.kind == 0 (function import) is supported;
//   any other kind is rejected.  ImportEntry::flags carries D37Import::flags
//   verbatim (the current lowering writes 0).
//
// RELOCS / DEBUG
//   RELOCS is empty and reloc_count is 0.  Stage 1 is a single common module
//   with all D37 operand indices already module-local and dense; no cross-module
//   binding or relocation is emitted.  Relocation is future work.
//   DEBUG is empty; no line table/source map is produced.
//
// Failure behaviour
// -----------------
// Both entry points append at least one E_BACKEND_UNSUPPORTED diagnostic on
// failure and reset their output (an empty RcsModule / an empty Bytes) before
// returning false.  Success adds no diagnostics.  RCIF1 encoder errors
// (malformed constants/types/globals/symbol tables) are reported through the
// same code.  No failure path partially fills an output.

#include "rc/backend/d37_backend.hpp"
#include "rc/common/diagnostic.hpp"
#include "rc/format/rcs.hpp"

#include <cstddef>
#include <cstdint>

namespace rc::backend {

// Container/module identity used by every stage-1 emission.
inline constexpr std::uint16_t kRcsEmitterAbiMajor = 1;
inline constexpr std::uint16_t kRcsEmitterAbiMinor = 0;
inline constexpr std::uint32_t kRcsEmitterCompilerVersion = 1;
inline constexpr std::uint16_t kRcsEmitterTargetId = 0; // common
inline constexpr std::uint32_t kRcsEmitterModuleId = 1;
inline constexpr std::uint32_t kRcsEmitterInitRank = 0;
inline constexpr std::uint16_t kRcsEmitterPointerSize = 8;

// CODE payload layout (see the file header).  These constants are public so
// tests and a later loader can parse the stage-1 convention without embedding
// magic numbers.
inline constexpr std::uint32_t kRcsCodeSectionVersion = 1;
inline constexpr std::size_t kRcsCodeHeaderSize = 8; // version + function count
inline constexpr std::size_t kRcsCodeFunctionTableOffset = kRcsCodeHeaderSize;
inline constexpr std::size_t kRcsCodeFunctionTableEntrySize = 16;
inline constexpr std::size_t kRcsCodeFunctionHeaderSize = 48;

inline constexpr std::size_t kRcsFunctionTableFuncIdOffset = 0;
inline constexpr std::size_t kRcsFunctionTableHeaderOffset = 4;
inline constexpr std::size_t kRcsFunctionTableCodeOffset = 8;
inline constexpr std::size_t kRcsFunctionTableInstructionCountOffset = 12;

inline constexpr std::size_t kRcsFunctionHeaderFuncIdOffset = 0;
inline constexpr std::size_t kRcsFunctionHeaderSymbolIdOffset = 4;
inline constexpr std::size_t kRcsFunctionHeaderReturnTypeIdOffset = 8;
inline constexpr std::size_t kRcsFunctionHeaderParameterCountOffset = 12;
inline constexpr std::size_t kRcsFunctionHeaderMaxLocalsOffset = 16;
inline constexpr std::size_t kRcsFunctionHeaderMaxStackOffset = 20;
inline constexpr std::size_t kRcsFunctionHeaderTargetIdOffset = 24;
inline constexpr std::size_t kRcsFunctionHeaderInstructionCountOffset = 28;
inline constexpr std::size_t kRcsFunctionHeaderCodeOffsetOffset = 32;
inline constexpr std::size_t kRcsFunctionHeaderExceptionCountOffset = 36;
inline constexpr std::size_t kRcsFunctionHeaderFlagsOffset = 40;
inline constexpr std::size_t kRcsFunctionHeaderReservedOffset = 44;

// FunctionHeader flags (additive M1D-B2b extension). Bit 0 marks the hidden
// module-teardown function: symbol_id 0, return_type_id 0, parameter_count 0.
// All other bits and all other functions use flags 0, so every pre-teardown
// RCS1 module is byte-for-byte unchanged.
inline constexpr std::uint32_t kRcsFunctionFlagHiddenTeardown = 0x00000001u;
inline constexpr std::uint32_t kRcsFunctionFlagsMask =
    kRcsFunctionFlagHiddenTeardown;

static_assert(kRcsCodeHeaderSize == 8, "stage-1 CODE header is version + count");
static_assert(kRcsCodeFunctionTableEntrySize == 16,
              "stage-1 function table entry must stay 16 bytes");
static_assert(kRcsCodeFunctionHeaderSize == 48,
              "stage-1 function header must stay 48 bytes");

// Emits the single RCSM1 module image for `module` into `module_out`.
// On success returns true and leaves `module_out` with all nine sections filled
// (Relocs and Debug are empty Bytes).  On failure returns false, appends
// E_BACKEND_UNSUPPORTED diagnostics and resets `module_out` to a default
// (empty) RcsModule.  The output is deterministic for a given input.
bool emit_rcs_module(const D37Module& module, rc::format::RcsModule& module_out,
                     rc::Diagnostics& diagnostics);

// Emits a complete RCS1 container holding exactly the module produced by
// emit_rcs_module.  Hashes and checksums are computed by encodeRcsModule /
// encodeRcsContainer.  On success returns true and fills `container_out`; on
// failure returns false, appends E_BACKEND_UNSUPPORTED diagnostics and clears
// `container_out`.
bool emit_rcs_container(const D37Module& module, rc::format::Bytes& container_out,
                        rc::Diagnostics& diagnostics);

} // namespace rc::backend

#endif
