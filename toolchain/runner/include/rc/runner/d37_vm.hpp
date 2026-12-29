#ifndef RC_RUNNER_D37_VM_HPP
#define RC_RUNNER_D37_VM_HPP

// D37 stage-1 bytecode VM.
//
// This executes the D37 instruction streams of a program produced by the RCS1
// loader/linker (rc::backend::load_and_link_rcs).  It is a plain interpreter:
// there is no JIT, no AOT and no code rewriting.  Stage 1 covers the scalar and
// control-flow slice of D37 (see the D37 ISA document) plus direct calls:
//
//   * stack / locals / globals: NOP, PUSH_NULL, PUSH_CONST, LOAD_LOCAL,
//     STORE_LOCAL, LOAD_GLOBAL, STORE_GLOBAL, DUP, POP, SWAP;
//   * arithmetic / bit / compare / logic: ADD SUB MUL DIV MOD NEG BAND BOR
//     BXOR BNOT SHL SHR USHR EQ NE LT GT LE GE NOT;
//   * control: JMP JZ JNZ RET RET_VOID EXIT;
//   * calls: CALL (direct D37 function id), CALL_EXT for unresolved
//     "host::print" and for resolved cross-module function imports;
//   * addresses: LOCAL_ADDR, GLOBAL_ADDR, LOAD_IND, STORE_IND for scalar
//     storage.  An address is an 8-byte value owned by this VM and is only
//     valid for the frame/module that created it; dereferencing anything else
//     (for example a zero/null value) is a runtime error.
//
// Everything else is stage 2 and is rejected with a clear
// E_D37_VM_UNSUPPORTED error when it executes: structs, arrays, pointers used
// as language values (pointer arithmetic/comparison, pointer-typed locals,
// returns and arguments), function values, indirect/method/virtual calls,
// field/element/static addresses, aggregate copying/destruction, checked
// arithmetic, and the full host-value ABI.  Global/Type/Const imports are
// stage 2 as well; a selected module that carries a non-function import is
// rejected before any code runs.  Values are 8-byte slots carrying
// type metadata; bool/char/short/int/long (signed and unsigned), enum and
// nominal scalar types, float and double are handled with their D37 semantics.
// A float value is stored as the double representation of the rounded F32
// value, matching the M0 interpreter.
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
// E_RUNTIME_STEP_LIMIT, E_RUNTIME_MAIN_RETURN).  VM-specific failures use
// E_D37_VM_* codes: UNSUPPORTED, BAD_STATE, BAD_TYPE, BAD_JUMP, BAD_LOCAL,
// BAD_GLOBAL, BAD_CONSTANT, BAD_FUNCTION, BAD_IMPORT, CALL_ARITY,
// BAD_ADDRESS, STACK_UNDERFLOW, STACK_OVERFLOW, HOST_UNBOUND, HOST_ARGS,
// MODULE_INIT, NO_ENTRY, ENTRY_AMBIGUOUS, ENTRY_ARGUMENTS, BAD_RETURN and
// GLOBAL_INIT.
// Loader diagnostics remain the caller's responsibility; they are never turned
// into ExecutionResult failures here.
//
// A D37VM holds a reference to the LoadedProgram: the program must outlive the
// VM.  The VM is not thread-safe.  run() may be called more than once; each
// call starts from a fresh execution state (globals and module init functions
// are re-initialized) and reuses the print callback.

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
