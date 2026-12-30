#ifndef RC_AOT_AOT_X64_HPP
#define RC_AOT_AOT_X64_HPP

#include "rc/common/diagnostic.hpp"
#include "rc/format/rcif.hpp"

#include <string>

// D17 RCIF1 -> native Windows x64 AOT code generator, stage 2A.
//
// The input is the D17 RCIF1 file produced by Compiler ->
// lower_to_rcif (format::rcif::RcifFile), never an RCS1/D37 image.  The output
// is standalone GNU-as (Intel syntax) assembly for Windows x64 which is meant
// to be assembled and linked by the system w64devkit (or any Windows
// mingw-w64) gcc driver.  The generated executable calls only libc for printf,
// exit and abort; it embeds no bytecode, no dispatch loop, no JIT and no VM.
//
// Stage-2A coverage (everything else is rejected with E_AOT_UNSUPPORTED):
//   * functions whose parameters and return are stage-1/2A scalars: bool,
//     signed/unsigned char/short/int/long, float and double, enum and
//     nominal-scalar types (resolved through the D17 TYPES table); void
//     returns;
//   * local/global scalar storage (including float/double) and the
//     module-hidden global-init function (Zero/Const/Function global
//     initialization, F64 constants for float/double globals);
//   * internal local/global addresses: Nop, Const, Arg, Local, Global, Load,
//     Store, AddrLocal, AddrGlobal, Add, Sub, Mul, Div, Mod, Neg, And, Or, Xor,
//     Not, Shl, Shr, Eq, Ne, Lt, Le, Gt, Ge, Lnot, Cast, Call, CallNative
//     (host::print only), Ret, Br, CondBr, Pop, Exit and Unreachable;
//   * direct calls (including recursion) with any number of int/bool/float/
//     double arguments and results, and global initialization that calls user
//     functions or print.
//
// Float/double semantics match the D37 VM/JIT and the M0 interpreter:
//   * a scalar float value occupies the same 8-byte canonical slot form the
//     D37 VM/JIT use: the IEEE-754 bit pattern of the double representation of
//     the value rounded to single precision (F32).  Every F32 producer (F64
//     constant/global, cast, +/-/*/ division, negation, int/bool conversion)
//     rounds to single precision (compile-time constants through the host
//     float conversion, generated code through cvtsd2ss/cvtss2sd), so
//     arithmetic is never carried out in float precision and fast-math is
//     never assumed;
//   * comparisons use IEEE-754 unordered semantics (NaN is unequal to
//     everything, including itself, and is not ordered), signed zeros compare
//     equal, and negation flips the sign bit (so -0.0 and NaN signs survive);
//   * float/double -> bool tests the value against 0.0 (-0.0 is false, NaN is
//     true); float/double -> integer rejects NaN, infinities and values
//     outside [-2^63, 2^63), then truncates toward zero and normalizes to the
//     target width/signedness, trapping with abort on failure (the native
//     result has no error surface, and no fallback path is generated);
//   * integer/bool -> float/double interprets the stored 64-bit integer bit
//     pattern as signed (matching the D37 VM's convert_scalar, even for
//     unsigned source types), then rounds to F32 for a float target.
//
// Stage-2A rejections include aggregates/arrays, pointers and references in
// function signatures and globals, pointer/function constants and casts,
// function values and function pointers, indirect calls, CallNative imports
// other than host::print, exception regions, templates, thread-local/
// static-local/guarded globals and every other D17 opcode.  Host::print
// remains integer-only (a floating-point print signature is rejected) and the
// user entry function remains integer-returning.
//
// Internal address storage: RCIF1 has no local declaration table, so the
// pointer-typed local slots D17 creates for ++/-- and compound-assignment
// address temporaries cannot be distinguished from source-level local pointer
// or reference variables.  The generator therefore carries pointer-typed
// local slots and their 8-byte address values through
// AddrLocal/Local/Store/Load/Pop (the operations those temporaries need),
// including pointers to scalar float/double locals and globals.  A local
// pointer/reference variable that only uses address-chain operations is
// consequently also accepted and gets correct native code; pointer/reference
// types in signatures and globals, pointer constants, pointer casts/
// comparisons, function values, indirect calls and all aggregate accesses
// still fail with E_AOT_UNSUPPORTED.
//
// Generated program ABI:
//   * the exported C symbol main runs the hidden init function (when one
//     exists) and then the user "main" function, returning
//     (int)(result & 0xFF), which matches the M0/D37 low-byte exit convention;
//   * EXIT calls libc exit((code & 0xFF)) when executed;
//   * host::print is printed as a signed 32-bit int followed by a newline;
//   * generated functions use a private internal ABI: scalar arguments are
//     pushed right-to-left on the machine stack as 8-byte slots (any number of
//     arguments, so there is no 4-register limit), the callee reads them at
//     [rbp+16+8*i], and the scalar result is returned in RAX.  Float/double
//     arguments and results travel as their canonical 8-byte slot bits (the
//     double bit pattern above), NOT in XMM registers; only the C main entry
//     follows the Windows x64 ABI so the CRT can call it, and every call site
//     reserves the 32-byte Windows x64 shadow space in its frame;
//   * arrays/structs and pointers-as-values are still absent, so their
//     layouts and ABI are not emitted (AOT stage 2B).
//
// Diagnostics:
//   * E_AOT_UNSUPPORTED: a valid D17 feature outside stage 2A (the whole
//     program fails; there is no fallback);
//   * E_AOT_MALFORMED: the RCIF1 tables/IR are structurally inconsistent
//     (duplicate ids, missing references, stack underflow, type mismatch, ...).
// Every rejection returns false, appends at least one diagnostic, and clears
// out_assembly.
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
