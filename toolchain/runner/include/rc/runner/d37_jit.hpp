#ifndef RC_RUNNER_D37_JIT_HPP
#define RC_RUNNER_D37_JIT_HPP

// D37 JIT stage 1 + stage 2A + stage 2B + stage 2C (self-developed x86-64
// backend).
//
// D37JIT compiles the D37 instruction streams of a LoadedProgram (produced by
// rc::backend::load_and_link_rcs, or a hand-built LoadedProgram) to x86-64
// machine code and executes that code through a small runtime in this
// translation unit.  It uses no external JIT/LLVM library, never invokes a C++
// compiler at run time and never falls back to the D37 bytecode VM: a program
// outside the supported subset is rejected and no code runs.
//
// ---------------------------------------------------------------------------
// Supported subset
// ---------------------------------------------------------------------------
// Stages 2B and 2C add the D37/D17 aggregate, array, pointer and reference
// model plus function values and indirect calls on top of the stage-1
// integer/bool and stage-2A float/double scalars:
//
//   * TypeTable layout: scalar sizes/alignment (bool/char 1, short 2, int/float
//     4, long/double 8), pointer/reference/rvalue-reference 8 bytes, fixed
//     arrays (element size * element count), structs/classes (aligned field
//     offsets, size rounded to the struct alignment, empty struct
//     size/alignment 1), and enum/nominal underlying types.  Function records
//     are function signatures and Function/Method value types and
//     pointer/reference-to-function types are 8-byte function values; a
//     nominal over a function pointer keeps that value type.  Recursive
//     by-value layouts, zero-sized array values and inheritance carried in a
//     D17 base type id are rejected; the M1D lowering flattens single
//     inheritance into base-first fields, which the JIT accepts.
//   * Aggregate values: struct/array locals, parameters, returns, globals and
//     whole-value copies (LOAD_LOCAL/STORE_LOCAL/LOAD_GLOBAL/STORE_GLOBAL/
//     LOAD_IND/STORE_IND/RET/CALL), nested struct/array values, aggregate
//     assignment and zeroing, and the aggregate argument/return ABI described
//     below.
//   * Addresses: LOCAL_ADDR/GLOBAL_ADDR produce 8-byte address handles in the
//     same tag/cell/offset form as the D37 VM.  FIELD_ADDR/ELEM_ADDR compute
//     field offsets and element strides from the TypeTable layout and return
//     bounds-checked handles.  LOAD_IND/STORE_IND dereference handles for
//     scalar, address and aggregate values.
//   * Pointer/reference values as first-class 8-byte values in locals,
//     parameters, returns, globals, struct fields and arrays: null/nullptr,
//     &, *, ->, p[i], pointer casts (including void* round trips), pointer
//     equality, reference parameters/locals/returns, and rvalue-reference
//     returns as value returns (the RET type is the target value type, as in
//     the D37 VM). Object pointer arithmetic (`+`, `-`, pointer difference,
//     relational ordering) uses the physical pointee stride; void* and
//     function pointers stay rejected.
//   * Function values (stage 2C): Function/Method types and
//     Pointer/Reference/RvalueReference-to-Function types are 8-byte values
//     (native code addresses), including a nominal over a function pointer.
//     They live in locals, parameters, returns, globals, struct fields and
//     arrays, use the aggregate parameter/return ABI when their signature has
//     aggregate/float/reference parameters or results, support default/null
//     values, equality and casts (including void* round trips), and may be
//     produced by LOAD_FUNC.  LOAD_FUNC names a D37 function id and its
//     signature type; the value is the native address of the selected function
//     in this program, patched after code allocation.  CALL_INDIRECT follows
//     the D37 backend/VM convention: `a` is the 0-based evaluation-stack slot
//     of the function value and `b` is the argument-value count; the return and
//     parameter types come from the function value's static signature and the
//     argument conversions/aggregate slots are emitted exactly like a direct
//     CALL.  A null function value, a data address or any other address that
//     is not a compiled function address traps with E_D37_JIT_BAD_FUNCTION.
//   * Local/global storage is runtime-owned cell storage with M0 cell
//     lifetime: the address of an addressed local is a heap cell retained for
//     the whole run, so pointers/references that escape a frame stay valid.
//     Unaddressed locals live in the frame and are released on return.  Cell
//     ids and byte offsets are validated on every dereference; null, foreign,
//     stale and out-of-range handles fail with E_D37_JIT_BAD_ADDRESS.
//
// Still rejected (E_D37_JIT_UNSUPPORTED): CALL_METHOD/CALL_VIRTUAL and
// COPY/MOVE/DESTROY/TEMP_ADDR/CHECK_NULL/SIZE_OF; M1D-B2a adds NEW_OBJECT/
// DELETE for class/struct objects, M1D-B2b extends NEW_OBJECT to scalar/pointer
// objects and adds NEW_ARRAY (a = element type id, b = 0, count on the stack)
// plus ARRAY_LENGTH (a = b = 0, live-allocation element count as a 64-bit
// integer), including class element arrays; and M1D source-level methods,
// constructors/destructors and virtual dispatch execute through hidden member
// functions and generated class-id dispatchers.
// Static/TLS storage, exceptions, checked arithmetic, unresolved host imports
// other than host::print and resolved cross-module function imports also
// remain rejected.
// LOAD_FUNC reads the current module's function table; the D37 instruction/
// loader supplies no cross-module provider, so only functions selected in the
// program can be named by LOAD_FUNC.  Function handles are native addresses
// valid across the whole selected program, but resolved
// cross-module function imports are still rejected, so the current surface
// cannot obtain a cross-module handle.  LOAD_FIELD/STORE_FIELD/LOAD_ELEM/
// STORE_ELEM are rejected: the
// D17/D37 lowering always emits field/element addresses plus LOAD_IND/
// STORE_IND and never the direct forms.  Global cell ids are unique across all
// selected modules, so GLOBAL_ADDR handles from different modules cannot
// collide; the cross-module operations that consume them (imports) remain
// rejected.
//
// Scalar integer/bool and floating-point behaviour is unchanged.  Floating
// values use the D37 VM's canonical 8-byte slot form (the IEEE-754 double bit
// pattern); F32 values are rounded to float and stored as the double
// representation of that rounded value.  Inside aggregate bytes a float is
// the packed 4-byte IEEE F32 value and a pointer/reference is an 8-byte handle,
// exactly as in the D37 VM's TypeTable layout.  F64 constants are accepted
// when the instruction's result type is float or double; F64 for another
// result type is rejected.
//
// Instructions: NOP, PUSH_NULL (any value type; scalar/address/function null is
// zero, aggregate null is the all-zero aggregate), PUSH_CONST (I64/U64 scalar
// constants, Null for any value type, F64 for float/double), LOAD_LOCAL,
// STORE_LOCAL, LOAD_GLOBAL, STORE_GLOBAL, DUP, POP, SWAP (single-slot values),
// LOCAL_ADDR, GLOBAL_ADDR, FIELD_ADDR, ELEM_ADDR, NEW_OBJECT, NEW_ARRAY,
// ARRAY_LENGTH, DELETE,
// LOAD_IND, STORE_IND, ADD,
// SUB, MUL, DIV, MOD, NEG, BAND, BOR, BXOR, BNOT, SHL, SHR, USHR, EQ, NE, LT,
// GT, LE, GE, NOT, CONVERT (scalar conversions and pointer/function/aggregate
// identity conversions), JMP, JZ, JNZ, RET, RET_VOID, EXIT, CALL (direct
// same-module function id), LOAD_FUNC (D37 function id + signature type),
// CALL_INDIRECT (function value at evaluation-stack slot a, b argument values)
// and CALL_EXT of the unresolved host import "host::print".  Arithmetic on
// aggregate values is rejected except for pointer/function equality;
// host::print accepts one integer/bool argument.
//
// Rejected with a compile error (never miscompiled, never VM-fallback):
//   * CALL_METHOD/CALL_VIRTUAL, LOAD_FIELD/STORE_FIELD/LOAD_ELEM/
//     STORE_ELEM/TEMP_ADDR, static/TLS instructions, COPY/MOVE/DESTROY/
//     CHECK_NULL/SIZE_OF, and every other opcode not listed above; NEW_OBJECT/
//     NEW_ARRAY/DELETE are supported (M1D-B2a/B2b);
//   * imports other than an unresolved "host::print"; resolved cross-module
//     imports are rejected; host::print must be called with one integer/bool
//     argument (float/double/pointer/aggregate arguments are rejected);
//   * global initializers other than Zero, a scalar I64/U64/Null Const, an
//     F64 Const for a float/double global, a Null Const for a pointer/function/
//     aggregate global, or a Function initializer whose hidden init function
//     is compiled and run; a non-null constant initializer for a pointer,
//     function or aggregate global is rejected;
//   * locals/parameters whose accesses disagree on the scalar type (address
//     and function values are interchangeable handles as in the VM; aggregates
//     agree by size);
//   * RET/RET_VOID type mismatches (an rvalue-reference return accepts the
//     target value type at RET), branch merges whose stacks disagree, stack
//     underflow/overflow, jumps outside the stream, code that falls off the
//     end, unreachable instructions, unsupported arithmetic on non-scalars,
//     SWAP involving an aggregate, and CONVERT between incompatible value
//     classes;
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
//   * EQ/NE accept two bools, two numerics, or two address/function handles
//     (pointer/function equality); relational comparisons require numeric
//     operands; NOT and branch conditions require bool (branches also accept
//     integers, as the VM does); aggregates are not comparable;
//   * a forward dataflow over the instruction graph assigns each reachable
//     instruction its incoming value-stack types.  Every jump target and
//     fall-through must be an instruction boundary; a merge whose stack depth
//     or any value type differs is a compile error.  The JIT requires every
//     instruction to be reachable (the D37 backend already emits only reachable
//     blocks).  The evaluation stack is counted in 8-byte slots (ceil(size/8)
//     for an aggregate, one per scalar/address), exactly like the VM's
//     value_slot_count and the D37 backend's max_stack.
//   * every local slot has one storage type recovered from
//     LOAD_LOCAL/STORE_LOCAL/LOCAL_ADDR (and signature parameter types); all
//     accesses to a slot must agree (scalar types exactly, addresses as
//     addresses, aggregates by byte size).  A value loaded through an address
//     produced by LOCAL_ADDR/GLOBAL_ADDR/FIELD_ADDR/ELEM_ADDR must match the
//     statically known pointee type; addresses loaded from pointer values are
//     checked by their cell span at run time only, as in the VM.  Local and
//     global storage is a typed-width runtime cell like the VM's cell model;
//     locals are zero-initialized per call, so an uninitialized read yields
//     zero exactly as in the VM.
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
//   * a function value's static type carries the Function/Method record that
//     supplies its signature.  CALL_INDIRECT derives the result type and the
//     parameter types from that record (an rvalue-reference result becomes a
//     value result, exactly like a direct call), validates the argument count
//     and assignability, and converts scalar arguments to the parameter types
//     at the call site.  Function handles are an interchangeable 8-byte class
//     with pointers/references, as in the VM; the call target itself is
//     validated at run time against the compiled function address table.
//
// Runtime failures reuse the M0/D37 VM arithmetic codes: E_RUNTIME_DIV_ZERO,
// E_RUNTIME_OVERFLOW (signed INT_MIN / -1), E_RUNTIME_SHIFT, E_RUNTIME_TYPE,
// E_RUNTIME_FLOAT_TO_INT, E_RUNTIME_STEP_LIMIT, E_RUNTIME_RECURSION,
// E_RUNTIME_MAIN_RETURN, E_RUNTIME_NO_RETURN (the D37 UNREACHABLE trap) and
// E_RUNTIME_INTERNAL.  Invalid/null/stale/out-of-
// bounds address handles fail with the JIT's own runtime code
// E_D37_JIT_BAD_ADDRESS (the VM analog is E_D37_VM_BAD_ADDRESS).  A
// CALL_INDIRECT target that is null, a data address or otherwise not a
// compiled function address fails with E_D37_JIT_BAD_FUNCTION (the VM analog
// is E_D37_VM_BAD_FUNCTION).
//
// ---------------------------------------------------------------------------
// Compile errors (stable E_D37_JIT_* codes)
// ---------------------------------------------------------------------------
// Compilation happens in the constructor.  If it fails, every run() call
// returns ok=false with the stored compile error and executes nothing.
//   E_D37_JIT_UNSUPPORTED     program uses a construct outside the supported
//                             stage-1/2A/2B/2C subset
//   E_D37_JIT_BAD_TYPE        malformed/conflicting type information
//   E_D37_JIT_BAD_STATE       malformed instruction stream/control flow/stack
//   E_D37_JIT_BAD_CONSTANT    bad constant index
//   E_D37_JIT_BAD_LOCAL       bad local index
//   E_D37_JIT_BAD_GLOBAL      bad global index/type
//   E_D37_JIT_BAD_FUNCTION    bad function index in CALL/LOAD_FUNC, bad
//                             function signature, or a null/non-function
//                             CALL_INDIRECT target at run time
//   E_D37_JIT_BAD_IMPORT      bad import index / unresolved import record
//   E_D37_JIT_BAD_RETURN      RET/RET_VOID does not match the function header
//   E_D37_JIT_CALL_ARITY      CALL/CALL_INDIRECT argument count differs from
//                             the callee/signature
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
//                    std::uint64_t argc, std::uint8_t* retbuf);
//
// Windows x64: rt in RCX, argv in RDX, argc in R8, retbuf in R9, result in RAX
// (System V x64 on POSIX: RDI, RSI, RDX, RCX, result in RAX).  The generated
// prologue pushes RBP and RBX, keeps the frame pointer in RBP, uses RBX for
// the runtime, and allocates a 16-byte-aligned frame with the 32-byte Windows
// x64 shadow space available at every call site.  Only RBP/RBX are used as
// callee-saved registers and both are restored.  XMM0-XMM3 are used as scratch
// by the SSE2 floating-point sequences and are never live across a helper or
// compiled-function call; every XMM register is caller-saved under both ABIs,
// so all helper/callee calls still see the standard ABI.
//
// Arguments are passed in a contiguous array of 8-byte slots.  A scalar or
// address parameter occupies one slot holding the canonical value (integers
// normalized to their type, bool as 0/1, float/double as their 8-byte double
// bit pattern, pointers as their 8-byte address handle, function values as
// their 8-byte native code address).  An aggregate
// parameter occupies ceil(size/8) consecutive slots holding the packed
// TypeTable bytes (little-endian scalars, 4-byte packed floats, 8-byte pointer
// handles), which is exactly the D37 evaluation-stack slot layout.  The
// callee's prologue copies each parameter from argv into its local cell; the
// slot offset of a parameter is the sum of the slot counts of the preceding
// declared parameter types.  argc is the number of parameter VALUES (not
// slots).  A non-void aggregate result is written to the caller-provided
// retbuf (the caller passes the address of the result's evaluation-stack
// slots); scalar and address results are returned in RAX.  Both the prologue
// and the caller-side patches use the same convention for every function,
// including recursion.  Locals and globals are represented as runtime cells:
// the frame holds an array of cell data pointers, and an addressed local's
// cell is retained in the run-scoped cell store so an escaping pointer or
// reference stays valid.  Unaddressed locals live in a per-call frame buffer
// and are released when the function returns.
//
// The JIT runtime is private to this translation unit.  Calls from generated
// code to the print callback and to JIT-internal trap helpers obey the host
// ABI.  The runtime helpers implement only memory/address/aggregate services
// for the supported instruction set: frame and cell allocation, cell/address
// validation, bounds checks, TypeTable byte copies and zeroing, parameter
// slot copying, and validation of a CALL_INDIRECT function target against the
// compiled function-address table.  Function addresses themselves are patched
// into LOAD_FUNC immediates by the same post-allocation relocation pass as
// direct CALL targets.  They never interpret D37 opcodes and never dispatch back into
// the bytecode VM; all supported scalar/control/address/aggregate operations
// are emitted as native x86-64 code.  Executable memory is allocated writable, filled, and then made
// execute-only (VirtualAlloc/VirtualProtect/FlushInstructionCache on Windows,
// mmap/mprotect on POSIX); the destructor releases it.  Allocation and
// protection failures are checked and reported, never asserted.
//
// ---------------------------------------------------------------------------
// Run sequence and limits
// ---------------------------------------------------------------------------
// run(entry):
//   1. re-initialize every selected module's globals (Zero / scalar Const /
//      Null Const / Function => zero/initial bytes before the init functions
//      run; every global has its own run-scoped cell);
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
    // M0 F1: a non-void function reached its implicit end (D37 UNREACHABLE).
    static constexpr const char* kErrNoReturn = "E_RUNTIME_NO_RETURN";
    static constexpr const char* kErrRuntimeInternal = "E_RUNTIME_INTERNAL";
    // JIT runtime code for null/foreign/stale/out-of-bounds address handles.
    static constexpr const char* kErrBadAddress = "E_D37_JIT_BAD_ADDRESS";

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

namespace runner {
using D37JIT = ::rc::D37JIT;
} // namespace runner

} // namespace rc

#endif
