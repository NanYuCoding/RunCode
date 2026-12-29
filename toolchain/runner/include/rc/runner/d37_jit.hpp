#ifndef RC_RUNNER_D37_JIT_HPP
#define RC_RUNNER_D37_JIT_HPP

// D37 JIT stage 1 + stage 2A (self-developed x86-64 backend).
//
// D37JIT compiles the D37 instruction streams of a LoadedProgram (produced by
// rc::backend::load_and_link_rcs, or a hand-built LoadedProgram) to x86-64
// machine code and executes that code through a small runtime in this
// translation unit.  It uses no external JIT/LLVM library, never invokes a C++
// compiler at run time and never falls back to the D37 bytecode VM: a program
// outside the supported subset is rejected and no code runs.
//
// ---------------------------------------------------------------------------
// Supported subset (stage 1 integer/bool + stage 2A floating-point scalars)
// ---------------------------------------------------------------------------
// Functions: scalar integer/bool/float/double parameters and returns
// (signed/unsigned char/short/int/long, bool, float, double, and
// Enum/Nominal records that resolve to one of those), local and global
// storage, module-hidden global init functions, and internal local/global
// addresses used by the D17 scalar lowering (LOCAL_ADDR/GLOBAL_ADDR followed
// by LOAD_IND/STORE_IND).
//
// Floating-point scalar values use the D37 VM's canonical 8-byte slot form:
// the IEEE-754 double bit pattern.  A float value is rounded to F32
// (cvtss2sd(cvtsd2ss(...))) and stored as the double representation of that
// rounded value, exactly like the VM's make_float_value().  F64 constants are
// accepted when the instruction's result type is float or double; an F64
// constant for another result type is rejected (the D37 lowering never emits
// that hand-built combination).
//
// Instructions: NOP, PUSH_NULL (scalar types only; the null value is the
// scalar zero, as in the D37 VM), PUSH_CONST (I64/U64/Null scalar constants,
// and F64 for float/double result types), LOAD_LOCAL, STORE_LOCAL,
// LOAD_GLOBAL, STORE_GLOBAL, DUP, POP, SWAP, LOCAL_ADDR, GLOBAL_ADDR,
// LOAD_IND, STORE_IND, ADD, SUB, MUL, DIV, MOD, NEG, BAND, BOR, BXOR, BNOT,
// SHL, SHR, USHR, EQ, NE, LT, GT, LE, GE, NOT, CONVERT (scalar
// integer/bool/float/double), JMP, JZ, JNZ, RET, RET_VOID, EXIT, CALL (direct
// same-module function id), CALL_EXT of the unresolved host import
// "host::print".  Floating ADD/SUB/MUL/DIV/NEG and comparisons are emitted as
// SSE2 double-precision operations; F32 results are rounded after every
// operation and comparisons follow IEEE NaN/signed-zero rules.  Floating MOD
// is rejected (the VM reports E_RUNTIME_TYPE for it).
//
// Rejected with a compile error (never miscompiled, never VM-fallback):
//   * floating-point aggregates/arrays/pointers/references/function values,
//     floating MOD, and F64 constants with a non-float/double result type;
//   * aggregates: structs/classes, arrays, pointer/reference/function values
//     stored in locals, globals, parameters, returns or stack locations, and
//     pointer arithmetic / FIELD/ELEM addresses;
//   * function values: LOAD_FUNC, CALL_INDIRECT, non-scalar CALL_EXT results;
//   * LOAD_FUNC, FIELD_ADDR, ELEM_ADDR, LOAD_FIELD/STORE_FIELD/LOAD_ELEM/
//     STORE_ELEM, NEW_*/TEMP_ADDR/static/COPY/MOVE/DESTROY/CHECK_NULL/DELETE/
//     SIZE_OF, CALL_METHOD/CALL_VIRTUAL, and every other opcode;
//   * imports other than an unresolved "host::print"; resolved cross-module
//     imports are stage 2B; host::print must be called with one
//     integer/bool argument (float/double arguments are rejected);
//   * global initializers other than Zero, a scalar I64/U64/Null Const, an
//     F64 Const for a float/double global, or a Function initializer whose
//     hidden init function is compiled and run;
//   * locals/parameters whose accesses disagree on the scalar type;
//   * non-scalar function signatures, RET/RET_VOID type mismatches, branch
//     merges whose stacks disagree, stack underflow/overflow, jumps outside the
//     stream, code that falls off the end, and unreachable instructions.
//
// All selected functions of all selected modules are compiled; there is no
// per-function fallback.  An instruction count / frame-size cap keeps hostile
// programs from exhausting host memory or the native stack.
//
// ---------------------------------------------------------------------------
// Static type and stack analysis
// ---------------------------------------------------------------------------
// D37 arithmetic instructions carry no type operand, so the JIT recovers the
// type of every value the same way the D37 VM does:
//   * types come from the instructions that carry a type id (PUSH_CONST,
//     LOAD_LOCAL, LOAD_GLOBAL, LOCAL_ADDR/GLOBAL_ADDR, LOAD_IND/STORE_IND,
//     CONVERT, RET, function signatures);
//   * ADD/SUB/MUL/DIV/MOD/BAND/BOR/BXOR/SHL/SHR/USHR/compare operands are
//     converted to the VM's common numeric type before the operation (double
//     wins, then float, then char/short integer operands are widened to a
//     32-bit integer, then the wider integer type wins and an unsigned type
//     wins at equal width).  The JIT uses the same rule, including the VM's
//     signed-flag (0x01) semantics for DIV/MOD, signed/unsigned comparisons
//     and shift direction; the checked flag, reserved flag bits and any
//     non-zero aux operand are rejected;
//   * EQ/NE require both operands to be bool or both to be numeric;
//     relational comparisons require numeric operands; NOT and branch
//     conditions require bool (branches also accept integers, as the VM does);
//   * a forward dataflow over the instruction graph assigns each reachable
//     instruction its incoming value-stack types.  Every jump target and
//     fall-through must be an instruction boundary; a merge whose stack depth
//     or any slot type differs is a compile error.  The JIT requires every
//     instruction to be reachable (the D37 backend already emits only reachable
//     blocks).
//   * every local slot has one scalar storage type recovered from
//     LOAD_LOCAL/STORE_LOCAL/LOCAL_ADDR (and signature parameter types); all
//     accesses to a slot must agree.  A value loaded through a pointer must
//     have exactly the pointed-to scalar type.  Local memory is a typed-width
//     cell like the VM's cell model; locals are zero-initialized per call, so
//     an uninitialized read yields zero exactly as in the VM.
//   * argument values are converted to the callee's declared parameter types
//     at the call site; function results are canonical values of the declared
//     return type.  The VM's integer normalization (truncate to the type
//     width, then sign-extend for signed types, zero-extend for unsigned
//     types, bool values as 0/1) is reproduced after every operation, store,
//     load, conversion and return.  Floating values are kept in the VM's
//     double-bit slot form; float results and conversions to float are rounded
//     to F32, integer/float conversions follow the VM's truncation and range
//     rules (signed 64-bit integer bit pattern for integer-to-float, finite
//     and -2^63 <= x < 2^63 for float-to-integer, otherwise
//     E_RUNTIME_FLOAT_TO_INT), and comparisons follow IEEE rules.
//
// Runtime failures reuse the M0/D37 VM arithmetic codes: E_RUNTIME_DIV_ZERO,
// E_RUNTIME_OVERFLOW (signed INT_MIN / -1), E_RUNTIME_SHIFT, E_RUNTIME_TYPE,
// E_RUNTIME_FLOAT_TO_INT, E_RUNTIME_STEP_LIMIT, E_RUNTIME_RECURSION,
// E_RUNTIME_MAIN_RETURN and E_RUNTIME_INTERNAL.
//
// ---------------------------------------------------------------------------
// Compile errors (stable E_D37_JIT_* codes)
// ---------------------------------------------------------------------------
// Compilation happens in the constructor.  If it fails, every run() call
// returns ok=false with the stored compile error and executes nothing.
//   E_D37_JIT_UNSUPPORTED     program uses a construct outside the supported
//                             stage-1 integer/bool + stage-2A float subset
//   E_D37_JIT_BAD_TYPE        malformed/conflicting type information
//   E_D37_JIT_BAD_STATE       malformed instruction stream/control flow/stack
//   E_D37_JIT_BAD_CONSTANT    bad constant index
//   E_D37_JIT_BAD_LOCAL       bad local index
//   E_D37_JIT_BAD_GLOBAL      bad global index/type
//   E_D37_JIT_BAD_FUNCTION    bad function index in CALL
//   E_D37_JIT_BAD_IMPORT      bad import index / unresolved import record
//   E_D37_JIT_BAD_RETURN      RET/RET_VOID does not match the function header
//   E_D37_JIT_CALL_ARITY      CALL argument count differs from the callee
//   E_D37_JIT_HOST_UNBOUND    unresolved host import other than host::print
//   E_D37_JIT_HOST_ARGS       host::print called with other than one argument
//   E_D37_JIT_GLOBAL_INIT     unsupported/malformed global initializer
//   E_D37_JIT_MODULE_INIT     init function takes parameters / is invalid
//   E_D37_JIT_NO_ENTRY        entry function not found
//   E_D37_JIT_ENTRY_AMBIGUOUS entry name defined by several local symbols
//   E_D37_JIT_ENTRY_ARGUMENTS entry function takes parameters
//   E_D37_JIT_STACK_OVERFLOW  evaluation stack / frame size cap exceeded, or
//                             the native stack guard fired
//   E_D37_JIT_ALLOC           executable-memory allocation/protection failed
//   E_D37_JIT_INTERNAL        internal code-generation error
// Entry lookup happens at run time after module initialization, exactly like
// the D37 VM (global symbols first, then unique local symbols).
//
// ---------------------------------------------------------------------------
// Native ABI and calling convention
// ---------------------------------------------------------------------------
// Every compiled function has the custom signature
//
//   std::uint64_t fn(JitRuntime* rt, const std::uint64_t* argv,
//                    std::uint64_t argc);
//
// Windows x64: rt in RCX, argv in RDX, argc in R8, result in RAX (System V
// x64 on POSIX: RDI, RSI, RDX, result in RAX).  The generated prologue pushes
// RBP and RBX, keeps the frame pointer in RBP, uses RBX for the runtime, and
// allocates a 16-byte-aligned frame with the 32-byte Windows x64 shadow space
// available at every call site.  Only RBP/RBX are used as callee-saved
// registers and both are restored.  XMM0-XMM3 are used as scratch by the SSE2
// floating-point sequences and are never live across a helper or compiled-
// function call; every XMM register is caller-saved under both ABIs, so all
// helper/callee calls still see the standard ABI.  Arguments are passed in a
// contiguous array of canonical 8-byte values (argv[0] = first parameter,
// float/double as their 8-byte double bit patterns); the callee copies them
// into its typed local cells.  Both the prologue and the caller-side patches
// use the same convention for every function, including recursion.
//
// The JIT runtime is private to this translation unit.  Calls from generated
// code to the print callback and to JIT-internal trap helpers obey the host
// ABI.  Executable memory is allocated writable, filled, and then made
// execute-only (VirtualAlloc/VirtualProtect/FlushInstructionCache on Windows,
// mmap/mprotect on POSIX); the destructor releases it.  Allocation and
// protection failures are checked and reported, never asserted.
//
// ---------------------------------------------------------------------------
// Run sequence and limits
// ---------------------------------------------------------------------------
// run(entry):
//   1. re-initialize every selected module's globals (Zero / scalar Const /
//      Function => zero before the init functions run);
//   2. for each module in LoadedProgram::init_order, call every function in
//      LoadedModule::init_functions (hidden scalar global-init functions) in
//      first-seen order;
//   3. look up `entry` (default "main") exactly like the D37 VM and require
//      no parameters;
//   4. call the entry function.  EXIT terminates the run successfully with the
//      low 8-bit exit code.  A normal entry return is accepted only when the
//      entry's declared return type is an integer (bool, void, float and
//      double are rejected with E_RUNTIME_MAIN_RETURN, matching the VM; M0
//      main is an integer function); the value's low 8 bits are the exit code.
// Globals are reset and init functions are re-run on every call; the compiled
// code is reused.  A run is not re-entrant and D37JIT is not thread-safe.
//
// Limits (documented, enforced by generated code):
//   * kMaxSteps (10,000,000) executed D37 instructions per run; exceeding it
//     raises E_RUNTIME_STEP_LIMIT.  A counter is incremented and checked
//     before every instruction, matching the VM's per-instruction accounting;
//   * kMaxCallDepth (1024) active calls; exceeding it raises
//     E_RUNTIME_RECURSION;
//   * a native stack guard (256 KiB below run()) raises
//     E_D37_JIT_STACK_OVERFLOW if a frame cannot be allocated safely; the
//     compile-time caps below bound a single frame to 64 KiB;
//   * compile-time caps: at most 4096 locals and 4096 evaluation-stack slots
//     per function, 65536 functions, 1,048,576 globals and 1,048,576
//     instructions in one program (hostile/malformed programs are rejected,
//     never overrun).
// The VM's `max_stack` header is validated against the recovered stack depth.
//
// The LoadedProgram is only read while the D37JIT object is being
// constructed: the compiled image and the metadata needed by run() are copies,
// so the program may be destroyed before run() is called.

#include "rc/backend/rcs_loader.hpp"
#include "rc/runner/interpreter.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace rc {

class D37JIT {
public:
    using PrintFunction = std::function<void(int64_t)>;

    // Compiles `program` immediately.  A compile failure is stored and
    // returned by every subsequent run(); no machine code is allocated in
    // that case.  `print` is used by the unresolved host import
    // "host::print" and is reused by every run().
    D37JIT(const backend::LoadedProgram& program, PrintFunction print = nullptr);
    ~D37JIT();

    D37JIT(const D37JIT&) = delete;
    D37JIT& operator=(const D37JIT&) = delete;

    // Executes initialization and then `entry`.  The returned result is fully
    // initialized.  Repeated calls reinitialize globals and re-run the init
    // functions.
    ExecutionResult run(const std::string& entry = "main");

    static constexpr std::size_t kMaxCallDepth = 1024;
    static constexpr std::size_t kMaxSteps = 10000000;

    // Stable error codes (see the file header).
    static constexpr const char* kErrUnsupported = "E_D37_JIT_UNSUPPORTED";
    static constexpr const char* kErrBadType = "E_D37_JIT_BAD_TYPE";
    static constexpr const char* kErrBadState = "E_D37_JIT_BAD_STATE";
    static constexpr const char* kErrBadConstant = "E_D37_JIT_BAD_CONSTANT";
    static constexpr const char* kErrBadLocal = "E_D37_JIT_BAD_LOCAL";
    static constexpr const char* kErrBadGlobal = "E_D37_JIT_BAD_GLOBAL";
    static constexpr const char* kErrBadFunction = "E_D37_JIT_BAD_FUNCTION";
    static constexpr const char* kErrBadImport = "E_D37_JIT_BAD_IMPORT";
    static constexpr const char* kErrBadReturn = "E_D37_JIT_BAD_RETURN";
    static constexpr const char* kErrCallArity = "E_D37_JIT_CALL_ARITY";
    static constexpr const char* kErrHostUnbound = "E_D37_JIT_HOST_UNBOUND";
    static constexpr const char* kErrHostArgs = "E_D37_JIT_HOST_ARGS";
    static constexpr const char* kErrGlobalInit = "E_D37_JIT_GLOBAL_INIT";
    static constexpr const char* kErrModuleInit = "E_D37_JIT_MODULE_INIT";
    static constexpr const char* kErrNoEntry = "E_D37_JIT_NO_ENTRY";
    static constexpr const char* kErrEntryAmbiguous =
        "E_D37_JIT_ENTRY_AMBIGUOUS";
    static constexpr const char* kErrEntryArguments =
        "E_D37_JIT_ENTRY_ARGUMENTS";
    static constexpr const char* kErrStackOverflow = "E_D37_JIT_STACK_OVERFLOW";
    static constexpr const char* kErrAlloc = "E_D37_JIT_ALLOC";
    static constexpr const char* kErrInternal = "E_D37_JIT_INTERNAL";

    // Runtime (M0/D37 VM) codes produced by generated code.
    static constexpr const char* kErrDivZero = "E_RUNTIME_DIV_ZERO";
    static constexpr const char* kErrOverflow = "E_RUNTIME_OVERFLOW";
    static constexpr const char* kErrShift = "E_RUNTIME_SHIFT";
    static constexpr const char* kErrFloatToInt = "E_RUNTIME_FLOAT_TO_INT";
    static constexpr const char* kErrRuntimeType = "E_RUNTIME_TYPE";
    static constexpr const char* kErrStepLimit = "E_RUNTIME_STEP_LIMIT";
    static constexpr const char* kErrRecursion = "E_RUNTIME_RECURSION";
    static constexpr const char* kErrMainReturn = "E_RUNTIME_MAIN_RETURN";
    static constexpr const char* kErrRuntimeInternal = "E_RUNTIME_INTERNAL";

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

namespace runner {
using D37JIT = ::rc::D37JIT;
} // namespace runner

} // namespace rc

#endif
