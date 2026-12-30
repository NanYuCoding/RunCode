#ifndef RC_AOT_AOT_X64_HPP
#define RC_AOT_AOT_X64_HPP

#include "rc/common/diagnostic.hpp"
#include "rc/format/rcif.hpp"

#include <string>

// D17 RCIF1 -> native Windows x64 AOT code generator, stage 2B.
//
// The input is the D17 RCIF1 file produced by Compiler ->
// lower_to_rcif (format::rcif::RcifFile), never an RCS1/D37 image.  The output
// is standalone GNU-as (Intel syntax) assembly for Windows x64 which is meant
// to be assembled and linked by the system w64devkit (or any Windows
// mingw-w64) gcc driver.  The generated executable calls only libc for printf,
// exit and abort; it embeds no bytecode, no dispatch loop, no JIT and no VM.
//
// Stage-2B coverage (on top of the stage-1 integer and stage-2A scalar
// float/double subset):
//   * D17 TypeTable layout for bool/char/short/int/long, float (4-byte IEEE
//     single), double (8 bytes), pointers/references/rvalue-references (8-byte
//     addresses), fixed 1D arrays, structs/classes (field offsets, natural
//     alignment and padding; an empty struct is size 1, alignment 1), enums
//     and nominal types over scalar, pointer or aggregate underlying types;
//   * aggregate zero initialization and bytewise value copies for locals,
//     parameters, returns, globals and struct fields/array elements; nested
//     struct/array values;
//   * globals with Zero, Const and hidden-init Function initialization,
//     including aggregate/pointer/function-call initializers and the C main
//     wrapper that runs the hidden init function before the user main;
//   * language pointers and references as real 8-byte native addresses in
//     locals, parameters, returns, globals, struct fields and arrays:
//     null/nullptr, &, *, ->, p[i], pointer/reference casts (including void*
//     round trips), pointer equality, reference parameters/locals/returns and
//     rvalue-reference return-by-value RET;
//   * direct calls (including recursion) with arbitrary numbers of scalar,
//     float/double, aggregate, pointer and reference arguments and with
//     scalar/address/aggregate results;
//   * internal local/global addresses and FIELD_ADDR/ELEM_ADDR offsets
//     (LOAD_FIELD/STORE_FIELD/LOAD_ELEM/STORE_ELEM are not emitted by the
//     current D17 lowering and remain rejected).
//
// Float/double semantics match the D37 VM/JIT and the M0 interpreter:
//   * the evaluation stack keeps the canonical 8-byte slot form the D37
//     VM/JIT use for a float/double scalar: the IEEE-754 double bit pattern of
//     the value rounded to single precision for float, the exact double for
//     double.  Every F32 producer rounds to single precision through SSE2
//     (cvtsd2ss/cvtss2sd), comparisons use IEEE-754 unordered semantics and
//     float/double -> integer rejects NaN/infinity/out-of-range values by
//     trapping;
//   * memory (locals, globals, struct fields, array elements) instead uses the
//     D17 native layout: float is a 4-byte IEEE single and double 8 bytes, so
//     pointers to float/double and aggregate layouts agree with the D37 VM's
//     cell bytes and with M0.  LOAD/STORE convert between the two forms.
//
// D17 memory and aggregate ABI:
//   * locals/globals/fields/array elements use natural D17 layout; local
//     storage is zeroed at function entry (including aggregate padding);
//   * generated functions use a private internal ABI.  Arguments are pushed
//     right-to-left on the machine stack (any number of them, no 4-register
//     limit).  A scalar/float/pointer/reference argument occupies an 8-byte
//     canonical slot; an aggregate argument occupies roundUp(size, 8) inline
//     bytes.  The callee reads them at [rbp+16+offset].  A scalar/address/
//     float return travels in RAX; an aggregate return is written by the callee
//     through a hidden caller-provided destination pointer pushed after (below)
//     the arguments, so it is the first incoming slot at [rbp+16] for an
//     aggregate-returning function.  Every generated call reserves the 32-byte
//     Windows x64 shadow space and keeps RSP 16-byte aligned.  Only the C main
//     entry follows the Windows x64 ABI so the CRT can call it; its wrapper
//     preserves RDI/RSI (used by aggregate copies) and all generated functions
//     use only volatile scratch registers;
//   * return types are the declared D17 types except that an
//     rvalue-reference return is a by-value return of its target type (RET and
//     CALL carry the target type, matching the D37 VM/M0), while a
//     reference-returning function returns the 8-byte address in RAX;
//   * a reference parameter is bound to the incoming 8-byte target address;
//     its local slot stores that address (a Pointer(target) value), and the
//     lowering's pointer/LOAD/STORE shapes see the referenced object.
//
// Null, pointer, reference and bounds checks:
//   * LOAD, STORE, ADDR_FIELD, ADDR_ELEM and the aggregate-return destination
//     trap on a null address (the target of the access is tested against 0);
//   * ADDR_ELEM traps on a negative signed index and, when the base address's
//     pointee is a fixed array type, on indices outside [0, count).  The array
//     extent comes from the D17 TypeTable (including arrays inside structs,
//     nominal arrays and reference-to-array parameters);
//   * indexing through a raw pointer (p[i]) has no object-extent metadata:
//     only the null and negative-index checks are possible, so an index beyond
//     the underlying object is not trapped.  The D37 VM's cell-span check can
//     also see bounds of an enclosing struct cell; the native AOT check uses
//     the statically known array extent, which is the stricter check for
//     array-typed bases.  Pointer casts do not carry provenance.
//
// Lifetime and semantic differences from the M0 interpreter/VM (stage 2B):
//   * the AOT uses native stack addresses for locals and caller-provided
//     destinations for aggregate returns.  A reference or pointer to a
//     caller's local (for example `int& get(int& x) { return x; }`) stays
//     valid because that frame is still alive; this is the M0 pattern the
//     compiler emits.
//   * a pointer/reference to a *callee's own* local returned to its caller is
//     undefined after the frame is popped.  The native code leaves a dangling
//     stack address (a later access may read stale/garbage memory or trap);
//     the D37 VM rejects such a stale cell address at use and the M0
//     interpreter's shared array storage may keep it alive longer.  The AOT
//     does not hide this: no heap-allocated locals, no fat pointers and no
//     fallback path are generated.  M0 conformance fixtures only return
//     references/pointers to caller locals or globals.
//   * pointer values are raw native addresses, so comparison is address
//     equality, as in the VM; ordering comparisons of pointers are rejected.
//
// Stage-2B rejects (E_AOT_UNSUPPORTED, whole program, no fallback):
//   * function values, function pointers and pointers/references/arrays/struct
//     fields carrying function values, LOAD_FUNC, CALL_INDIRECT, CALL_METHOD,
//     methods/constructors/destructors/nested-type members and indirect calls
//     (AOT stage 2C);
//   * virtual/override/final/vtable types, inheritance/base types and
//     multiple inheritance record layouts;
//   * heap allocation (NEW/DELETE/CONSTRUCT/DESTRUCT), exceptions
//     (THROW/TRY_BEGIN/TRY_END/CATCH/CLEANUP), SWITCH, COPY/MOVE,
//     MAKE_RECORD/EXTRACT/MAKE_ARRAY, BITCAST, FIELD/ELEM, LAND/LOR and every
//     other D17 opcode not listed as covered above;
//   * static-local/thread-local/guarded globals, function flags/template
//     bodies, instruction flags (checked/other semantics), templates,
//     aliases/target segments, non-print host imports and DEPENDS/cross-module
//     linking; host::print remains integer-only;
//   * multi-dimensional/zero-length arrays, arrays of arrays, arrays of
//     references and arrays of function values (the M0 lowering emits fixed
//     1D arrays only).
//
// Note on type/ABI shapes beyond today's M0 source lowering: the internal ABI
// is by-value for any aggregate (struct, class or fixed array) parameter and
// return, and TypeKind::Class is laid out like Struct.  The current M0
// lowerer only emits struct values for signature positions and does not emit
// array parameters/returns, but the AOT handles the D17 tables when a producer
// does.  Class layout is covered by a hand-built D17 type-table test; array
// signature shapes use the same aggregate ABI code path as structs and are not
// reachable from the current M0 source lowering.
//
// Robustness and diagnostics:
//   * every supported instruction/access validates type ids, operand kinds,
//     local slots, field indices, array extents and type compatibility; a
//     mismatch is E_AOT_MALFORMED, a valid-but-unsupported feature is
//     E_AOT_UNSUPPORTED.  Every rejection returns false, appends at least one
//     diagnostic and clears out_assembly;
//   * the frame limit (locals + evaluation stack) is enforced and every
//     generated memory access stays inside the laid-out frame.  Local slots
//     have no RCIF declaration table, so their types are recovered from
//     ADDR_LOCAL/LOCAL/ARG shapes exactly like the D37 JIT recovers D37 local
//     types; conflicting slot types are rejected.
//
// The driver/assembler invocation is deliberately not part of this library:
// RunCodeCompiler's `aot` command writes the emitted assembly to a temporary
// file under the system TEMP directory, invokes the system compiler driver
// (w64devkit gcc, or $RC_AOT_CC) and cleans up.  `emit-aot-asm` only writes
// the assembly text.  Neither command links RunCodeRunner/JIT/VM artifacts.

namespace rc::aot {

inline constexpr const char* kAotUnsupportedCode = "E_AOT_UNSUPPORTED";
inline constexpr const char* kAotMalformedCode = "E_AOT_MALFORMED";

// Compiles an RCIF1 file to standalone Windows x64 assembly.
//
// Returns true and assigns the complete assembly text to out_assembly on
// success.  Returns false after recording clear diagnostics in `diagnostics`
// and clearing out_assembly when the program contains an unsupported D17
// feature or malformed IR.  The function never touches the filesystem.
bool emit_aot_x64_assembly(const format::rcif::RcifFile& file,
                           std::string& out_assembly,
                           Diagnostics& diagnostics);

} // namespace rc::aot

#endif // RC_AOT_AOT_X64_HPP
