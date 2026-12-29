#ifndef RC_AOT_AOT_X64_HPP
#define RC_AOT_AOT_X64_HPP

#include "rc/common/diagnostic.hpp"
#include "rc/format/rcif.hpp"

#include <string>

// D17 RCIF1 -> native Windows x64 AOT code generator, stage 1.
//
// The input is the D17 RCIF1 file produced by Compiler ->
// lower_to_rcif (format::rcif::RcifFile), never an RCS1/D37 image.  The output
// is standalone GNU-as (Intel syntax) assembly for Windows x64 which is meant
// to be assembled and linked by the system w64devkit (or any Windows
// mingw-w64) gcc driver.  The generated executable calls only libc for printf,
// exit and abort; it embeds no bytecode, no dispatch loop, no JIT and no VM.
//
// Stage-1 coverage (everything else is rejected with E_AOT_UNSUPPORTED):
//   * functions whose parameters and return are stage-1 scalars: bool and
//     signed/unsigned char/short/int/long, enum and nominal-scalar types
//     (resolved through the D17 TYPES table); void returns;
//   * local/global scalar storage and the module-hidden global-init function
//     (Zero/Const/Function global initialization);
//   * internal local/global addresses: Nop, Const, Arg, Local, Global, Load,
//     Store, AddrLocal, AddrGlobal, Add, Sub, Mul, Div, Mod, Neg, And, Or, Xor,
//     Not, Shl, Shr, Eq, Ne, Lt, Le, Gt, Ge, Lnot, Cast, Call, CallNative
//     (host::print only), Ret, Br, CondBr, Pop, Exit and Unreachable;
//   * direct calls (including recursion) with any number of scalar arguments,
//     and global initialization that calls user functions or print.
//
// Stage-1 rejections include float/double, aggregates/arrays, pointers and
// references in function signatures and globals, function values and function
// pointers, indirect calls, CallNative imports other than host::print,
// exception regions, templates, thread-local/static-local/guarded globals and
// every other D17 opcode.
//
// Internal address storage: RCIF1 has no local declaration table, so the
// pointer-typed local slots D17 creates for ++/-- and compound-assignment
// address temporaries cannot be distinguished from source-level local pointer
// or reference variables.  Stage 1 therefore carries pointer-typed local slots
// and their 8-byte address values through AddrLocal/Local/Store/Load/Pop (the
// operations those temporaries need).  A local pointer/reference variable that
// only uses address-chain operations is consequently also accepted and gets
// correct native code; pointer/reference types in signatures and globals,
// pointer constants, pointer casts/comparisons, function values, indirect
// calls and all aggregate accesses still fail with E_AOT_UNSUPPORTED.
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
//     [rbp+16+8*i], the scalar result is returned in RAX, and a call site
//     reserves the 32-byte Windows x64 shadow space in its frame.  Only the C
//     main entry follows the Windows x64 ABI so the CRT can call it.
//   * arrays/structs, pointers-as-values and floating point are absent, so
//     their layouts and ABI are not emitted.
//
// Diagnostics:
//   * E_AOT_UNSUPPORTED: a valid D17 feature outside stage 1 (the whole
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
