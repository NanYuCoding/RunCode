#ifndef RC_RUNNER_D37_VM_HPP
#define RC_RUNNER_D37_VM_HPP

// D37 stage-2 bytecode VM (M0 execution surface plus the M1D-B2a class-object
// heap surface).
//
// This executes the D37 instruction streams of a program produced by the RCS1
// loader/linker (rc::backend::load_and_link_rcs).  It is a plain interpreter:
// there is no JIT, no AOT and no code rewriting.  Stage 2 covers the complete
// M0 positive execution surface and the M1D-B2a class-object heap surface:
//
//   * stack / locals / globals: NOP, PUSH_NULL, PUSH_CONST, LOAD_LOCAL,
//     STORE_LOCAL, LOAD_GLOBAL, STORE_GLOBAL, DUP, POP, SWAP, LOAD_FUNC.
//     Values are typed scalars, 8-byte pointer/reference/function handles, or
//     packed aggregates.
//   * arithmetic / bit / compare / logic: ADD SUB MUL DIV MOD NEG BAND BOR
//     BXOR BNOT SHL SHR USHR EQ NE LT GT LE GE NOT; equality also covers
//     pointer and function handles.
//   * control: JMP JZ JNZ RET RET_VOID EXIT.  RET accepts the header return
//     type, or the target value type for an rvalue-reference return.
//   * calls: CALL (direct D37 function id), CALL_EXT for unresolved
//     "host::print" and for resolved cross-module function imports, and
//     CALL_INDIRECT.  CALL_INDIRECT uses the D37 stage-1 convention: `a` is
//     the 0-based evaluation-stack slot (in 8-byte slots) of the function
//     value and `b` is the number of argument values; the stack is
//     [function, args...] with aggregate arguments counted in 8-byte slots.
//   * aggregates: LOAD_LOCAL/STORE_LOCAL/LOAD_GLOBAL/STORE_GLOBAL/
//     LOAD_IND/STORE_IND/RET copy whole aggregates.  The D17/D37 TypeTable
//     layout is implemented: scalar sizes/alignment (bool/char 1, short 2,
//     int/float 4, long/double 8), pointer/reference/function 8, fixed arrays
//     (element count * element size), structs (aligned field offsets, size
//     rounded to alignment, empty struct size/align 1), and enum/nominal
//     underlying types.  Aggregate bytes hold scalars at their declared
//     widths and pointer/function handles as 8-byte values.
//   * addresses: LOCAL_ADDR/GLOBAL_ADDR produce VM-owned cell addresses;
//     FIELD_ADDR/ELEM_ADDR compute offsets from the TypeTable using the D37
//     operands (field id + owner type; stride + element type).  Every address
//     carries a cell id and byte offset; dereferencing validates the tag, the
//     cell and the whole accessed span against the cell's current root size.
//     Array/pointer indexing is therefore bounds-checked against the root
//     cell; null, non-cell/foreign and out-of-range addresses fail cleanly
//     (E_D37_VM_BAD_ADDRESS).  No host pointers are ever exposed.
//   * pointer/reference values: null/nullptr, &, *, ->, p[i], pointer casts
//     (including T* -> void* -> T* round trips), pointer equality and
//     reference params/locals/returns are address-valued 8-byte handles.
//     Addresses to locals/globals are backed by heap cells retained for the
//     whole run, matching the M0 interpreter's shared_ptr-cell lifetime, so
//     an address or reference returned from a callee stays valid instead of
//     dangling.  Unknown handles and out-of-range spans fail.
//   * function values: LOAD_FUNC produces a module+function handle (8 bytes).
//     Function-value and function-pointer locals/params/returns/globals/
//     struct fields/arrays, null, equality, casts (including Function <->
//     pointer reinterpretation), aggregate arguments/returns through
//     CALL_INDIRECT, nested returns and function values initialized by hidden
//     module init functions are supported.
//   * global initialization: Zero and Const globals/aggregates are built
//     before execution; D37 GlobalInitKind::Function runs the hidden init
//     functions in LoadedProgram::init_order (init_functions, first-seen
//     order) before the entry.  Runtime init may initialize function values,
//     pointers/addresses and struct/array initializers.  All runtime init
//     completes before `entry` starts.
//
// Stage-2 limits (rejected with E_D37_VM_UNSUPPORTED or a stable specific
// error, never a crash):
//   * M1D-B2a adds NEW_OBJECT/DELETE for class/struct objects (heap-owned
//     cells); M1D-B2b extends NEW_OBJECT to scalar/pointer objects and adds
//     NEW_ARRAY (a = element type id, b = 0, count on the stack) for arrays of
//     scalar/struct/class elements; class elements use the physical class
//     record (including the hidden virtual class-id). ARRAY_LENGTH
//     (a = b = 0) pops a live allocation-start pointer and pushes its 64-bit
//     element count (NEW_OBJECT length 1, NEW_ARRAY its runtime count); null,
//     local, stale, interior and foreign pointers fail with
//     E_RUNTIME_BAD_DELETE.  DESTROY, COPY, MOVE, CHECK_NULL, SIZE_OF,
//     static locals/globals and the direct
//     LOAD_FIELD/STORE_FIELD/LOAD_ELEM/STORE_ELEM/TEMP_ADDR forms are not
//     implemented.  The M0 D17 lowering uses field/element *addresses* plus
//     LOAD_IND/STORE_IND, which are implemented; the direct forms are not
//     emitted by it.
//   * CALL_METHOD/CALL_VIRTUAL, checked arithmetic (flags bit 1), nonzero aux
//     operands, exceptions, D37 DESTROY, templates and other non-M0
//     instructions remain rejected.  M1D source-level methods, constructors/
//     destructors and virtual dispatch execute through lowered hidden member
//     functions and generated class-id dispatchers, not through CALL_METHOD/
//     CALL_VIRTUAL or the D37 DESTROY opcode.
//   * Type/Const/Global imports remain rejected before execution; only
//     function imports (resolved cross-module, or the unresolved host::print)
//     are executed.  host::print is the only bound host function.
//   * array bounds are the root cell's layout size; there is no pointer
//     arithmetic beyond ELEM_ADDR/field indexing.  Heap allocation exists only
//     as the NEW_OBJECT object path and the NEW_ARRAY array path; both share
//     the same live-cell registry and DELETE ownership check.
//   * address encoding limits: 32-bit cell id and 24-bit byte offset (a cell
//     larger than 16 MiB cannot be field/element addressed); a function
//     handle has a 24-bit module index and a 32-bit function index.
//   * floats are rounded F32 values stored as their double representation in
//     scalar registers and as packed 4-byte F32 values in aggregates,
//     matching the M0 interpreter.
//
// Execution sequence
// ------------------
//   run(entry):
//     1. initialize every selected module's globals (Zero/Const/Function);
//     2. for each module in LoadedProgram::init_order, run every function in
//        LoadedModule::init_functions (the hidden module global-init
//        functions) in first-seen order;
//     3. find `entry` (default "main") among the selected modules' function
//        symbols and run it.
//   EXIT in any function terminates the run successfully with the (low 8-bit)
//   exit code.  A normal entry return must be an integer; its value is
//   converted to int and masked to the low 8 bits exactly like the M0
//   interpreter's main.  Module init functions and the entry function take no
//   parameters.
//
// Runtime failures return ok=false with a stable error code.  Arithmetic
// failures reuse the M0 interpreter codes (E_RUNTIME_DIV_ZERO,
// E_RUNTIME_OVERFLOW, E_RUNTIME_SHIFT, E_RUNTIME_FLOAT_TO_INT,
// E_RUNTIME_CONVERT, E_RUNTIME_TYPE, E_RUNTIME_COMPARE, E_RUNTIME_RECURSION,
// E_RUNTIME_STEP_LIMIT, E_RUNTIME_MAIN_RETURN, E_RUNTIME_NO_RETURN).  VM-specific failures use
// E_D37_VM_* codes: UNSUPPORTED, BAD_STATE, BAD_TYPE, BAD_JUMP, BAD_LOCAL,
// BAD_GLOBAL, BAD_CONSTANT, BAD_FUNCTION, BAD_IMPORT, CALL_ARITY,
// BAD_ADDRESS, STACK_UNDERFLOW, STACK_OVERFLOW, HOST_UNBOUND, HOST_ARGS,
// MODULE_INIT, NO_ENTRY, ENTRY_AMBIGUOUS, ENTRY_ARGUMENTS, BAD_RETURN and
// GLOBAL_INIT.  Null/out-of-range data addresses and failed bounds checks use
// E_D37_VM_BAD_ADDRESS; null or non-function handles called indirectly use
// E_D37_VM_BAD_FUNCTION.  Loader diagnostics remain the caller's
// responsibility; they are never turned into ExecutionResult failures here.
//
// A D37VM holds a reference to the LoadedProgram: the program must outlive the
// VM.  The VM is not thread-safe.  run() may be called more than once; each
// call starts from a fresh execution state (globals, address cells and module
// init functions are re-created) and reuses the print callback.

#include "rc/backend/rcs_loader.hpp"
#include "rc/runner/interpreter.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace rc {

class D37VM {
public:
    using PrintFunction = std::function<void(int64_t)>;

    // `program` must outlive this object.  `print` is invoked by the unresolved
    // host import "host::print" with the already converted int argument.
    D37VM(const backend::LoadedProgram& program, PrintFunction print = nullptr);
    ~D37VM();

    D37VM(const D37VM&) = delete;
    D37VM& operator=(const D37VM&) = delete;

    // Runs module initialization and then `entry`.  The returned result is
    // always fully initialized.
    ExecutionResult run(const std::string& entry = "main");

    // M0 interpreter limits, reused for stable cross-VM behaviour.
    static constexpr std::size_t kMaxCallDepth = 1024;
    static constexpr std::size_t kMaxSteps = 10000000;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rc

namespace rc {
namespace runner {
// The runner directory also exposes the class under rc::runner for callers
// that namespace runner components by directory.
using D37VM = ::rc::D37VM;
} // namespace runner
} // namespace rc

#endif
