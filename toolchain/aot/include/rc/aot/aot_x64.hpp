#ifndef RC_AOT_AOT_X64_HPP
#define RC_AOT_AOT_X64_HPP

#include "rc/common/diagnostic.hpp"
#include "rc/format/rcif.hpp"

#include <string>

// D17 RCIF1 -> native Windows x64 AOT code generator, stage 2C plus the M0.1
// addressable-local lifetime and structured runtime-error surfaces, and the
// M1D class-object surface (M1D-B2a heap new/delete; see below).
//
// The input is the D17 RCIF1 file produced by Compiler ->
// lower_to_rcif (format::rcif::RcifFile), never an RCS1/D37 image.  The output
// is standalone GNU-as (Intel syntax) assembly for Windows x64 which is meant
// to be assembled and linked by the system w64devkit (or any Windows
// mingw-w64) gcc driver.  The generated executable calls only libc (printf,
// exit, write, calloc, free); it embeds no bytecode, no dispatch loop, no JIT
// and no VM, and it does not call abort() for an M0 runtime error.
//
// Stage-2C coverage (on top of the stage-1 integer/scalar-float subset and the
// stage-2A/2B aggregate, pointer/reference, enumeration and hidden-init work):
//   * D17 TypeTable layout for bool/char/short/int/long, float (4-byte IEEE
//     single), double (8 bytes), pointers/references/rvalue-references (8-byte
//     addresses), fixed 1D arrays, structs/classes (field offsets, natural
//     alignment and padding; an empty struct is size 1, alignment 1), enums
//     and nominal types over scalar, pointer or aggregate underlying types;
//   * aggregate zero initialization and bytewise value copies for locals,
//     parameters, returns, globals and struct fields/array elements; nested
//     struct/array values;
//   * globals with Zero, Const and hidden-init Function initialization,
//     including aggregate/pointer/function-call/function-value initializers
//     and the C main wrapper that runs the hidden init function before the
//     user main; M1D-B2b adds the hidden module-teardown function (D17
//     Function flags bit 2): the wrapper calls it once after the user main
//     returns normally and before it returns to the C runtime, preserving the
//     entry's return code. An EXIT in the entry or a destructor calls libc
//     exit directly, and runtime-error stubs also call exit(1), so teardown is
//     never run on those paths;
//   * language pointers and references as real 8-byte native addresses in
//     locals, parameters, returns, globals, struct fields and arrays:
//     null/nullptr, &, *, ->, p[i], pointer/reference casts (including void*
//     round trips), pointer equality, reference parameters/locals/returns and
//     rvalue-reference return-by-value RET;
//   * function values and function pointers as 8-byte native function-code
//     addresses: D17 Function records and Pointer/Reference/RvalueReference
//     types whose target chain reaches a Function record, and nominal aliases
//     over them.  Values live in locals, parameters, returns, globals (Zero,
//     Const and hidden-init Function initializers, including aggregate
//     initializers), struct fields and fixed arrays; the empty (null) value is
//     the default; equality is address equality; casts move the address
//     unchanged (Function <-> Pointer(Function), function pointer <-> void*,
//     nominal aliases); direct calls can pass and return function values.
//     Method records and anything reaching one stay rejected;
//   * LOAD_FUNC maps a function symbol to its generated native label
//     (forward references and recursion are label references, not data
//     relocations); the loaded value's static Function/Pointer(Function) type
//     must have the signature of the named function;
//   * CALL_INDIRECT has the D17 shape: the function value is evaluated first,
//     then the arguments, then CALL_INDIRECT carries the result type and an
//     argc immediate.  The static signature comes from the function-value type
//     (the Function record reached through the pointer/reference/nominal
//     type); argc, every argument type and the result type are validated
//     against it.  The call uses the internal ABI below (the function value
//     itself is an 8-byte slot), supports scalar, float/double, pointer,
//     reference, function-value and aggregate arguments/returns, arbitrary
//     argc and nested function-value returns.  At run time the target must be
//     non-null and equal to the entry address of a generated function; a null
//     value, a data address or an interior address is rejected with a runtime
//     error instead of being called;
//   * direct calls (including recursion) with arbitrary numbers of scalar,
//     float/double, aggregate, pointer and reference arguments and with
//     scalar/address/aggregate results;
//   * M1D class-object surface: D17 Class/Struct aggregates with the flattened
//     field layout produced by the current lowerer (including single
//     inheritance lowered to base-first flattened fields plus padding), hidden
//     member functions called as ordinary functions, generated class-id
//     virtual dispatchers, and D17 New/Delete (D37 NEW_OBJECT/DELETE) plus D17
//     NewArray (D37 NEW_ARRAY: element type id, count on the stack) backed by
//     libc calloc/free and a generated live-heap registry.  NewArray accepts
//     scalar/pointer/struct/nominal and class element types; class elements
//     use the physical D17 class record.  The registry stores one length per
//     allocation (NEW_OBJECT 1, NEW_ARRAY the runtime count) and D17
//     ArrayLength lowers to D37 ARRAY_LENGTH, which reads that length only for
//     a live allocation start and otherwise reports E_RUNTIME_BAD_DELETE.
//     Source-level
//     methods, constructors/destructors, single inheritance and virtual
//     dispatch are therefore covered through the lowered form; a materialized
//     vtable/typeinfo slot and D17 Method records are still rejected.  Class
//     arrays as parameters/returns remain checker rejections; single-class
//     values passed/returned by value use the existing aggregate ABI
//     (M1D-B2b); class-object globals by value are constructed by the hidden
//     module init function;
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
//     float/double -> integer rejects NaN/infinity/out-of-range values with
//     E_RUNTIME_FLOAT_TO_INT;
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
//     limit).  A scalar/float/pointer/reference/function-value argument
//     occupies an 8-byte canonical slot; an aggregate argument occupies
//     roundUp(size, 8) inline bytes.  The callee reads them at [rbp+16+offset].
//     A scalar/address/float/function-value return travels in RAX; an aggregate
//     return is written by the callee through a hidden caller-provided
//     destination pointer pushed after (below) the arguments, so it is the
//     first incoming slot at [rbp+16] for an aggregate-returning function.
//     Every generated call reserves the 32-byte Windows x64 shadow space and
//     keeps RSP 16-byte aligned.  Only the C main entry follows the Windows x64
//     ABI so the CRT can call it; its wrapper preserves RDI/RSI (used by
//     aggregate copies) and all generated functions use only volatile scratch
//     registers;
//   * return types are the declared D17 types except that an
//     rvalue-reference return is a by-value return of its target type (RET and
//     CALL carry the target type, matching the D37 VM/M0), while a
//     reference-returning function returns the 8-byte address in RAX;
//   * a reference parameter is bound to the incoming 8-byte target address;
//     its local slot stores that address (a Pointer(target) value), and the
//     lowering's pointer/LOAD/STORE shapes see the referenced object;
//   * function values are ordinary 8-byte slots in this ABI: LOAD_FUNC emits
//     the address of the generated function label; a function-value argument
//     is one pushed 8-byte slot; a function-value return is RAX; a function
//     value local/global/field/array element is an 8-byte memory slot.  No
//     descriptor, signature object or separate indirect-call path is
//     materialized; CALL_INDIRECT reuses the direct-call argument pushes, the
//     hidden aggregate-return destination and the RAX result convention, with
//     the callee address loaded into R11.
//
// Null, pointer, reference and bounds checks:
//   * LOAD, STORE, ADDR_FIELD, ADDR_ELEM and the aggregate-return destination
//     reject a null address (the target of the access is tested against 0) with
//     E_RUNTIME_NULL;
//   * ADDR_ELEM rejects a negative signed index and, when the base address's
//     pointee is a fixed array type, indices outside [0, count).  The array
//     extent comes from the D17 TypeTable (including arrays inside structs,
//     nominal arrays and reference-to-array parameters).  An array-typed base
//     reports E_RUNTIME_BOUNDS with the canonical "array index out of bounds"
//     message; a raw pointer base reports E_RUNTIME_BOUNDS with the canonical
//     "pointer index out of bounds" message;
//   * indexing through a raw pointer (p[i]) has no object-extent metadata:
//     only the null and negative-index checks are possible, so an index beyond
//     the underlying object is not rejected.  The D37 VM's cell-span check can
//     also see bounds of an enclosing struct cell; the native AOT check uses
//     the statically known array extent, which is the stricter check for
//     array-typed bases.  Pointer casts do not carry provenance;
//   * CALL_INDIRECT first rejects the empty/null function value (0) with
//     E_RUNTIME_NULL_FUNCTION, then calls a generated admission helper that
//     compares the target with every generated function entry address.  A
//     data address, an interior address or any other non-entry address is
//     rejected with E_RUNTIME_BAD_FUNCTION instead of being called, so an
//     unsafe explicit cast cannot reach an invalid target.  The comparison
//     chain is RIP-relative (no absolute address table).  The target's actual
//     signature is still the static signature of the function-value type: a
//     cast that reinterprets a function pointer as a different function type
//     is not detectable at run time and follows the D37 JIT's static-signature
//     rule;
//   * integer divide/modulo by zero reports E_RUNTIME_DIV_ZERO, signed
//     MIN / -1 (and MIN % -1) reports E_RUNTIME_OVERFLOW, a shift count outside
//     [0, bit width) reports E_RUNTIME_SHIFT, and a float/double to integer
//     conversion that is out of range or NaN reports E_RUNTIME_FLOAT_TO_INT.
//
// Structured runtime-error surface (M0.1):
//   * every runtime failure writes one canonical diagnostic line to stderr and
//     exits with status 1.  The format is exactly the line the M0 CLI prints:
//       runtime error[<CODE>]: <message>\n
//     The generated code uses only libc write(2, ...) and exit(1); abort() is
//     never used for an M0 runtime error.  On Windows the C runtime's text
//     mode turns the line's LF into CRLF, exactly as the M0 CLI's std::cerr
//     does.  A normal user main return and an explicit `exit(N)` keep their
//     low-byte semantics (main's C return value is masked to 8 bits; exit(N)
//     masks N to 8 bits too).
//   * stable codes: E_RUNTIME_DIV_ZERO, E_RUNTIME_OVERFLOW, E_RUNTIME_SHIFT,
//     E_RUNTIME_FLOAT_TO_INT, E_RUNTIME_NULL, E_RUNTIME_BOUNDS,
//     E_RUNTIME_NULL_FUNCTION, E_RUNTIME_BAD_FUNCTION, E_RUNTIME_NO_RETURN
//     (a D17 UNREACHABLE point was reached at the implicit end of a non-void
//     function), E_RUNTIME_BAD_DELETE (M1D-B2a/B2b delete of a non-live-heap
//     pointer), E_RUNTIME_INTERNAL (retained in the table for compatibility;
//     the M0 lowering no longer routes to it) and E_RUNTIME_OUT_OF_MEMORY (the
//     per-activation addressable-local block or a new[] array allocation could
//     not be allocated).
//     DIV_ZERO/OVERFLOW/SHIFT/FLOAT_TO_INT/NULL/BOUNDS/NO_RETURN and
//     BAD_DELETE use the interpreter/VM/JIT codes and messages (D37 spells the
//     null/bad-address cases E_D37_VM_BAD_ADDRESS and a null function value
//     E_D37_VM_BAD_FUNCTION).  E_RUNTIME_NULL_FUNCTION is the interpreter's
//     code for an uninitialized function *value*, but a null function *pointer*
//     is reported by the interpreter at its dereference as E_RUNTIME_NULL,
//     while the AOT reports E_RUNTIME_NULL_FUNCTION for both the empty value
//     and the null pointer (it has a single zero representation).  This
//     engine-specific code/text difference (F4) is documented, not unified.
//     E_RUNTIME_BAD_FUNCTION is the AOT-only admission failure for a non-entry
//     (data/interior) function target.
//     E_RUNTIME_NO_RETURN is the M0 F1 fallthrough trap (the AST interpreter
//     and the D37 VM/JIT use the same code);
//     E_RUNTIME_OUT_OF_MEMORY is the AOT-local heap-block allocation failure
//     (M0's interpreter has no separate code).  M0 and D37 differ for
//     `nullptr[0]`: M0 reports E_RUNTIME_BOUNDS ("pointer indexing out of
//     bounds") while D37 reports a null address; the AOT reports
//     E_RUNTIME_NULL because its null check precedes the extent check.
//   * a trap site jumps to a per-code stub with RSP 16-byte aligned (the
//     generated frame keeps it so), which passes the diagnostic address and
//     byte length and stderr's descriptor 2 to a shared write/exit handler.
//     The diagnostic strings live in .rodata; no format string is used, so a
//     diagnostic cannot be affected by user data.
//
// Addressable-local lifetime (M0.1) and differences from the M0 interpreter:
//   * M0 stores every local in a shared cell that is never freed, so a
//     pointer/reference to a callee's own local remains valid after the callee
//     returns.  The AOT now matches that: a local whose address is taken by
//     ADDR_LOCAL, and every aggregate local, lives in a per-activation heap
//     block allocated with calloc at function entry.  The local's native stack
//     slot only holds the object's address (ADDR_LOCAL loads it; LOCAL reads
//     through it; STORE, ADDR_FIELD, ADDR_ELEM and aggregate copies therefore
//     address the stable object).  The block is zeroed at entry like the old
//     inline locals, and it is deliberately never freed: a frame-exit free
//     would invalidate escaped pointers.  Retention until process exit is the
//     documented M0.1 memory rule (MVP.md §7, F5); recursive activations each get
//     their own block, and M0's shared cells accumulate in the same way.
//     Consequently a program that repeatedly calls a function with addressable
//     or aggregate locals grows memory until the process exits; there is no
//     reclamation and no leak check (F5).
//   * locals whose address is never taken and that are not aggregates stay
//     inline in the native frame (the stage-2C fast path), so scalar locals
//     and incoming references/pointers keep the old stack-slot layout.
//     Note that the M0 RCIF lowerer's only local-write path is ADDR_LOCAL +
//     STORE, so every assigned source local is address-taken and therefore
//     heap-backed; the inline case is reached by IR locals that are only read
//     through LOCAL (hand-built/read-only slots).  Globals are unchanged.
//   * because the heap block is allocated per activation, a function with
//     addressable or aggregate locals now depends on malloc/calloc in addition
//     to printf/exit/write; the generated executable still links only libc.
//   * pointer values are raw native addresses, so comparison is address
//     equality, as in the VM; ordering comparisons of pointers are rejected.
//     Function values use the same raw address semantics: LOAD_FUNC produces
//     the generated function label, two loads of the same function compare
//     equal, null is 0, and a void* round trip preserves the bits.  Unlike the
//     D37 VM/JIT there is no handle tag/provenance bit on the value; instead
//     every CALL_INDIRECT validates the target against the generated function
//     entries at run time (see above), which catches data and interior
//     addresses without changing the 8-byte representation.
//
// AOT rejects (E_AOT_UNSUPPORTED, whole program, no fallback):
//   * D17 Method-type records and anything reaching one, and CALL_METHOD; the
//     M1D source-level methods/constructors/destructors are lowered to hidden
//     free functions and are covered above.  virtual/override/final/vtable type
//     flags and inheritance carried in a D17 base type id are rejected; the
//     current M1D lowerer flattens single inheritance instead, so source-level
//     inheritance is covered.  Multiple-inheritance record layouts stay
//     rejected.  D17 has no CALL_VIRTUAL opcode, and M1D virtual dispatch is
//     lowered to generated class-id dispatchers rather than a CALL_VIRTUAL
//     opcode;
//   * CONSTRUCT/DESTRUCT and the other heap forms; D17 New/Delete are supported
//     for class/struct/scalar/pointer objects (M1D-B2a/B2b) and D17 NewArray
//     is supported for non-class arrays (M1D-B2b).  M1D constructors and
//     destructors lower to hidden ordinary calls, not to these opcodes.
//     Exceptions
//     (THROW/TRY_BEGIN/TRY_END/CATCH/CLEANUP), SWITCH, COPY/MOVE,
//     MAKE_RECORD/EXTRACT/MAKE_ARRAY, BITCAST, FIELD/ELEM, LAND/LOR and every
//     other D17 opcode not listed as covered above;
//   * static-local/thread-local/guarded globals, function flags/template
//     bodies, instruction flags (checked/other semantics), templates,
//     aliases/target segments, non-print host imports and DEPENDS/cross-module
//     linking; host::print remains integer-only;
//   * multi-dimensional/zero-length arrays, arrays of arrays and arrays of
//     references (the M0 lowering emits fixed 1D arrays only).  Class arrays
//     as parameters/returns remain checker rejections (M1D-B2b); single-class
//     values passed/returned by value use the aggregate ABI and are part of
//     the AOT surface.  Arrays of
//     function values are laid out as 8-byte elements by
//     the D17 type table (the M0 checker rejects such source declarations, so
//     this is only reachable through hand-built IR).
//
// Note on type/ABI shapes beyond today's M0 source lowering: the internal ABI
// is by-value for any aggregate (struct, class or fixed array) parameter and
// return, and TypeKind::Class is laid out like Struct.  The current M0
// lowerer only emits struct values for signature positions and does not emit
// array parameters/returns, but the AOT handles the D17 tables when a producer
// does.  Class/struct layout now also comes from the M1D lowerer (flattened
// single-inheritance fields) and its class tests; a hand-built D17 type-table
// test covers Class layout independently.  Array signature shapes use the same
// aggregate ABI code path as structs and are not reachable from the current M0
// source lowering.  The M0 lowerer rejects indirect calls whose return type is
// a nominal struct or an array, but plain struct aggregate arguments/returns
// (and float/double, reference and function-value signatures) are reachable
// through CALL_INDIRECT and use the same aggregate ABI code path as direct
// calls.
//
// Robustness and diagnostics:
//   * every supported instruction/access validates type ids, operand kinds,
//     local slots, field indices, array extents and type compatibility; a
//     mismatch is E_AOT_MALFORMED, a valid-but-unsupported feature is
//     E_AOT_UNSUPPORTED.  Every rejection returns false, appends at least one
//     diagnostic and clears out_assembly;
//   * the frame limit (inline local slots + evaluation stack) and the
//     per-activation heap-block limit are enforced, and every generated frame
//     access stays inside the laid-out frame; heap accesses go through the
//     checked, dynamically allocated block.  Local slots have no RCIF
//     declaration table, so their types are recovered from ADDR_LOCAL/LOCAL/ARG
//     shapes exactly like the D37 JIT recovers D37 local types; conflicting
//     slot types are rejected;
//   * LOAD_FUNC's symbol must name a defined Function symbol and its
//     Function/Pointer(Function) result type must have the function's
//     signature; CALL_INDIRECT's argc, argument types and result type must
//     match the signature reached through the function-value type, and the
//     target must be a Function value or a pointer/reference reaching one.
//     A mismatch is E_AOT_MALFORMED; the generated code never emits a call
//     through a value that failed these checks.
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
