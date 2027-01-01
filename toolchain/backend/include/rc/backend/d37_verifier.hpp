#ifndef RC_BACKEND_D37_VERIFIER_HPP
#define RC_BACKEND_D37_VERIFIER_HPP

// D37 pre-execution verifier for loaded M0 programs and the M1D class-object
// surface (D17 New/NewArray/Delete -> D37 NEW_OBJECT/NEW_ARRAY/DELETE).
//
// This pass consumes the result of load_and_link_rcs() and verifies the D37
// instruction streams against the loaded type/constant/global/import metadata
// before any code is executed.  It is a verifier only: it does not load,
// relocate, rewrite, JIT, interpret, or otherwise change the LoadedProgram,
// and it does not run code.  The loader's structural RCS1 checks and its
// E_BACKEND_* diagnostics are untouched.
//
// Public entry point
// ------------------
//   bool verify_loaded_program(const rc::backend::LoadedProgram& program,
//                              rc::Diagnostics& diagnostics);
//
// On success returns true and appends no diagnostics.  On failure returns
// false and appends at least one diagnostic with the stable code
// E_D37_VERIFY.  Diagnostics name the module, type/function and instruction
// index involved.  The input is never modified.  A LoadedProgram is expected
// to be loader-shaped (the function/parameter signatures come from the D39
// Func symbols, globals and imports are resolved); a value that was not
// produced or shaped like the loader's result is rejected with
// E_D37_VERIFY rather than guessed at.
//
// Verification scope (independently of the VM/JIT analyses)
// ---------------------------------------------------------
// * Per selected module: type-table layout (scalars, enums, nominals,
//   pointers/references, arrays, structs, function/method signatures),
//   constants (I64/U64/F64/Null only), globals and global initialization
//   (Zero/Const/Function, range/kind checks, hidden init function),
//   function headers, D39 Func signatures and the hidden symbol-less
//   init/teardown functions, imports (function imports only; resolved cross-module providers
//   and the unresolved host::print binding), and the module init list.
// * Global init order must be a permutation of the selected modules.
// * Per function: the whole instruction stream must be reachable from
//   instruction 0; all jump targets are instruction boundaries inside the
//   stream; conditional branches must have a fallthrough; no path may fall
//   off the end.  The instruction stream is abstractly interpreted over
//   typed evaluation-stack values (scalars, handles with their statically
//   known pointee/function signature, and aggregates with their slot size)
//   and all joins must agree in depth and type.  Stack underflow/overflow
//   against the header's max_locals/max_stack is rejected.
// * Instruction rules mirror D37's M0 semantics: integer width/signedness,
//   signed/checked/reserved flags and aux, arithmetic/bit/shift/compare
//   operands and results, bool branch conditions, CONVERT source/target,
//   RET/RET_VOID conversions, EXIT, LOCAL/GLOBAL/LOAD_IND/STORE_IND pointee
//   agreement, LOCAL_ADDR/GLOBAL_ADDR storage types, FIELD_ADDR owner/field
//   layout, ELEM_ADDR stride/element/array shape, DUP/SWAP/POP, PUSH_NULL and
//   PUSH_CONST (including constant/type agreement), and LOAD_FUNC /
//   CALL_INDIRECT / CALL / CALL_EXT signature, arity, argument and return
//   types.  NEW_OBJECT validates an allocatable object type (class/struct,
//   scalar, pointer or enum) and pushes its address; NEW_ARRAY takes the
//   element type in `a` (b = 0), pops the integral runtime element count and
//   pushes the first-element address (a class element type uses its physical
//   class record, including the hidden virtual class-id, as the element);
//   ARRAY_LENGTH (a = b = 0) pops a pointer to a statically known non-void,
//   non-function pointee and pushes the 64-bit element count; DELETE validates
//   a pointer/reference with a statically known non-void, non-function pointee
//   (a statically null operand is a no-op).  The engines' allocation registries
//   decide at run time whether an ARRAY_LENGTH/DELETE pointer is a live
//   allocation start (NEW_OBJECT length 1, NEW_ARRAY its runtime count),
//   rejecting null/local/stale/interior/foreign pointers with
//   E_RUNTIME_BAD_DELETE.  A statically known null address/function value used
//   for a dereference, field/element address or indirect call is rejected.
//   UNREACHABLE (the M0 F1 additive trap) has a=b=0 and requires an empty
//   evaluation stack; it ends its path with no successor and is a valid
//   terminator (E_RUNTIME_NO_RETURN at run time).
// * Function values carry their Function/Method signature through locals,
//   stack values, conversions and calls.  Function-typed parameters, returns,
//   stores and indirect calls require a matching signature.
// * Hidden init and module-teardown functions must be symbol-less, take no
//   parameters and return nothing (the two kinds are exclusive, at most one of
//   each per module, and no D39 Func symbol may point at either); the module
//   init list must match the Function-initialized globals.  A `main` entry
//   candidate (when present) must take no parameters and return an integer.
// * Unsupported features are rejected with clear diagnostics rather than
//   accepted: CALL_METHOD/CALL_VIRTUAL (NEW_OBJECT/NEW_ARRAY/DELETE are
//   supported; DELETE accepts a statically null operand),
//   LOAD_FIELD/STORE_FIELD/LOAD_ELEM/STORE_ELEM, TEMP_ADDR, all
//   STATIC instructions, COPY/MOVE/DESTROY/CHECK_NULL/SIZE_OF, inheritance
//   carried in a D17 base type id, method/nested type items inside struct/class
//   records, virtual/override/vtable/thread-local type flags, generic/group/pack
//   type kinds, non-function imports, unbound host imports other than
//   host::print, non-M0 constant kinds, and unknown opcodes.  D17 Method type
//   records may still appear as function-value signatures, but CALL_METHOD/
//   CALL_VIRTUAL remain rejected; M1D source-level methods lower to hidden
//   free functions and are covered.  Dynamic bounds checks (the runtime
//   address-width limits of ELEM_ADDR and aggregate spans) remain the VM/JIT's
//   responsibility; the verifier checks every statically known
//   layout/stride/field/pointee fact.
//
// The verifier does not reuse or call the VM/JIT type analyses; it derives
// the checks above directly from the D37 instruction stream and the loaded
// metadata.

#include "rc/backend/rcs_loader.hpp"
#include "rc/common/diagnostic.hpp"

namespace rc::backend {

// Verifies every selected module and function of a loaded M0 program.
//
// Returns true with no diagnostics appended when the program is valid;
// returns false with at least one E_D37_VERIFY diagnostic otherwise.  The
// loader's E_BACKEND_* diagnostics are never produced or rewritten here.
bool verify_loaded_program(const LoadedProgram& program,
                           rc::Diagnostics& diagnostics);

} // namespace rc::backend

#endif
