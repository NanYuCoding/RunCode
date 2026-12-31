#ifndef RC_BACKEND_D37_BACKEND_HPP
#define RC_BACKEND_D37_BACKEND_HPP

// D37 backend, stage 1: D17 RCIF1 IR -> D37 instructions.
//
// This is a vertical slice only: it decodes a D17 RCIF1 module, maps every
// reachable D17 IR instruction of the M0 lowering set to the frozen D37
// instruction set (rc/format/isa.hpp), and exposes the result as an internal
// D37Function/D37Module object.  It does NOT emit an RCS1 container, an RCSM1
// D39 module, debug data, relocations or any executable image.  Container
// emission and D39 module/link layout belong to later stages.
//
// D37 fixes the 12-byte instruction encoding and most operand roles, but the
// function-header/code-section binary layout and a few operand roles are not
// specified.  The conventions below are this stage's coherent, deterministic
// choices.  A later stage may serialize them, but must serialize what is
// documented here.
//
// ---------------------------------------------------------------------------
// ID spaces
// ---------------------------------------------------------------------------
// D37 module-local identifiers are dense 0-based positions in the matching
// D37Module vector; the original D17 identifiers are kept on each record for
// traceability.  One exception is type ids: D17 TypeRecords reference each
// other by D17 type id, so this stage preserves D17 type ids verbatim.  That
// keeps TypeRecord::base_type_id / TypeItem::type_id / Symbol::signature_ref
// coherent without rewriting the type graph.  Type id 0 stays "no type".
//
//   functions  D37 function id = index in D37Module::functions.
//              D37Function::func_id == that index;
//              D37Function::d17_func_id keeps the D17 Function::func_id.
//              Direct CALL and LOAD_FUNC `a` use the D37 function id.
//   constants  D37 constant index = index in D37Module::constants (D17
//              ConstPool order).  rcif::Constant::id keeps the D17 constant
//              id; PUSH_CONST `a` uses the D37 index.
//   globals    D37 global index = index in D37Module::globals (D17
//              GlobalTable order).  D37Global::global_id keeps the D17 id.
//              LOAD_GLOBAL/STORE_GLOBAL/GLOBAL_ADDR `a` use the D37 index.
//   imports    D37 import id = index in D37Module::imports (D17 ImportTable
//              order).  D37Import::import_id keeps the D17 id.  CALL_EXT `a`
//              uses the D37 import id.
//   symbols    D17 symbol ids are preserved in D37Module::symbols
//              (Symbol::symbol_id) and D37Function::symbol_id.
//              Symbol::definition_ref is remapped: Function symbols point at
//              the D37 function id, Global symbols at the D37 global index.
//   types      D17 type ids are preserved in D37Module::types; every type id
//              operand is a D17 type id.  D37Module::types is the decoded D17
//              TypeTable (look records up by TypeRecord::type_id, not by
//              vector index).
//
// ---------------------------------------------------------------------------
// Instruction conventions
// ---------------------------------------------------------------------------
// Flags: only D37's signed bit (0x01) is ever set, and only on integer
// arithmetic/bit/compare instructions whose D17 operand/result type is a
// signed integer (Char/Short/Int/Long/Enum/Nominal over those, unsigned flag
// clear).  The checked bit is never set: D17 lowering carries no checkedness,
// and D04 runtime errors (divide by zero, INT_MIN/-1) are semantics of DIV/MOD
// rather than an encoding flag.  Aux is always 0 in this stage.
//
// Value-producing stack instructions use `b` for the D17 type id:
//   PUSH_CONST   a = D37 constant index, b = value type id.
//   PUSH_NULL    a = 0, b = value type id.  D37 section 6 does not define
//                PUSH_NULL's roles; this stage records the D17 null constant's
//                type (pointer/function) in b.
//   LOAD_LOCAL   a = local slot, b = type id.
//   LOAD_GLOBAL  a = D37 global index, b = type id.
//   GLOBAL_ADDR  a = D37 global index, b = result pointer type id.
//   LOCAL_ADDR   a = local slot, b = result pointer type id.
//   LOAD_IND     a = 0, b = loaded value type id.  Stack [address] -> [value].
//   STORE_IND    a = 0, b = stored value type id (the pointed-to type of the
//                address).  Stack [value, address] -> [].  D17 STORE has no
//                type_ref; the stored type is recovered from the address's
//                D17 type.
//   POP          a = 0, b = discarded value type id.  D04 E15 says POP carries
//                a type id and D37 section 6 leaves it open.
//   NOP/EXIT     a = b = 0 (EXIT pops the D17 integer exit code).
//   CONVERT      a = target type id, b = source type id; source is read from
//                the D17 value stack.  Every D17 CAST with an inferable source
//                type maps here, including a no-op pointer/function-value
//                cast (D17 CAST is a value conversion, never a memory load).
//   RET          a = return type id, b = 0.  D17 RET with type_ref 0 (void)
//                maps to RET_VOID instead.  EXIT is only emitted for D17 EXIT;
//                an ordinary return never emits EXIT.
//
// Addresses:
//   FIELD_ADDR   a = field id, b = owner type id.  The owner is inferred from
//                the D17 address value on the stack (the base type of its
//                Pointer/Reference type).  Field ids are 0-based indexes among
//                the owner TypeRecord's Field-role items in stored order
//                (declaration order for the D17 lowering); the D17 ADDR_FIELD
//                immediate is that same index.
//   ELEM_ADDR    a = element stride in bytes, b = element type id.  The element
//                type is the base of the D17 ADDR_ELEM result pointer type; the
//                stride is the element's D17 layout size (M0 array stride, not
//                rounded to an 8-byte slot).
//
// Control flow:
//   JMP/JZ/JNZ   a = absolute target instruction index, b = 0.  D37 section 6
//                (and the frozen stream verifier) fixes `a` as the jump target.
//                D04 E48's "b = target" is NOT used; this stage never mixes the
//                two conventions.
//   D17 BR       -> JMP.
//   D17 COND_BR  -> JZ <false target>; JMP <true target>.  The bool condition
//                is popped by JZ; both branch targets are reachable.
//   A branch target is always the first D37 instruction of a reachable D17
//   block, i.e. an instruction boundary.
//
// Calls:
//   CALL        a = callee D37 function id, b = argc (the callee's number of
//               D17 Parameter items in its Function signature).  D17 CALL has
//               only a SymbolId operand; argc comes from the callee signature
//               (defaults are already materialized by the D17 lowering).
//   CALL_EXT    a = D37 import id, b = argc (the import signature's Parameter
//               count).  D17 CALL_NATIVE's ImportId is mapped to the D37 id.
//   CALL_INDIRECT
//               a = 0-based evaluation-stack 8-byte slot index at which the
//               function value sits, b = argc.  Stack [func, arg0..argN-1] ->
//               [result].  D37 section 6 calls `a` a "function value slot" but
//               leaves its index space open; this stage uses the operand-stack
//               slot index counted from the current function's stack base.
//               D04 E34's "a = signature" convention is NOT used.  Since the
//               D17 lowering keeps the stack empty across block boundaries, the
//               slot index is deterministic.  No hidden local is allocated.
//   LOAD_FUNC   a = D37 function id, b = function-signature type id (the
//               Function TypeRecord referenced by the function symbol's
//               signature_ref).  D17's Function and Pointer(Function) result
//               types both push the same 8-byte code address; the D17 result
//               type id is not encoded in the instruction.
//
// ---------------------------------------------------------------------------
// Locals, stack model and function header (this stage's layout)
// ---------------------------------------------------------------------------
// Local slots are the D17 local slots verbatim.  D17 ARG i and LOCAL i map to
// LOAD_LOCAL i (parameters occupy local slots 0..parameter_count-1); D17
// ADDR_LOCAL i maps to LOCAL_ADDR i.  max_locals is
//   max(D17 Function::local_count, parameter_count,
//       1 + highest local slot referenced by ARG/LOCAL/ADDR_LOCAL),
// so the D17 local_count and the parameter slots are preserved.  No hidden
// locals are allocated by this stage.
//
// max_stack is the maximum evaluation-stack depth in 8-byte slots, counted
// over the reachable blocks.  Scalar/pointer/reference/function values occupy
// one slot; a record/class/fixed-array value occupies
// align_up(D17 layout size, 8) / 8 slots (D37 section 4).  D17 blocks are
// required to have an empty stack on entry and at their terminator (the D17
// lowering guarantees this); the type stack is therefore simulated per block
// and a block that leaves values on the stack is rejected rather than guessed.
//
// The internal function header is D37Function: func_id/d17_func_id/symbol_id,
// return_type_id (the declared return type from the function signature; a Void
// type id for a void function, 0 for a symbol-less hidden init function),
// parameter_count, max_locals, max_stack, target_id (copied from D17),
// code (the flattened instruction stream) and blocks (the reachable D17 block
// id -> D37 start/count map).  The entry is the first D17 block; its D37 start
// is 0.  REACHABLE blocks are concatenated in D17 Function::blocks order.
// D17 Function::unit_id and the template-body fields are not carried;
// template function flags and exception records are rejected (see below).
//
// ---------------------------------------------------------------------------
// Globals and global initialization
// ---------------------------------------------------------------------------
// Globals are mapped to the D37 GLOBALS table; LOAD_GLOBAL/STORE_GLOBAL and
// GLOBAL_ADDR take the D37 global index.  GlobalInitKind is preserved:
//   Zero       init_ref = 0.
//   Const      init_ref = D37 constant index of the D17 init constant.
//   Function   init_ref = D37 function id of the D17 hidden global-init
//              function.  The hidden init function is an ordinary D17 Function
//              (it is emitted last by the D17 lowering, has symbol_id 0 and a
//              void return); it is mapped like every other function, with
//              return_type_id 0 and parameter_count 0. The additive hidden
//              module-teardown function is likewise symbol-less, void and
//              parameterless, but carries D17 Function::flags bit 2
//              (kFunctionFlagModuleTeardown); the D37Function records it as
//              hidden_teardown. No GLOBALS record references it.
// This stage does not synthesize init code; the consumer can run the hidden
// init function through its D37 function id.  D17 Global::flags must be 0
// (the D17 lowering never sets static/thread-local/guard flags); a nonzero
// value is rejected because no STATIC/thread-local D37 mapping exists here.
//
// ---------------------------------------------------------------------------
// Control-flow flattening and reachability
// ---------------------------------------------------------------------------
// The entry block is Function::blocks[0].  Reachability is computed from D17
// terminators (BR/COND_BR targets; RET/UNREACHABLE end a path).  Genuinely
// unreachable blocks are skipped entirely: their instructions (even
// unsupported ones) are not translated.  A reachable block ending in D17
// UNREACHABLE is accepted in both forms: the UNREACHABLE immediately after
// EXIT is structural and is dropped because D37 EXIT already ends the path;
// any other reachable UNREACHABLE is the M0 F1 fallthrough trap and maps to
// the additive D37 UNREACHABLE opcode (runtime error E_RUNTIME_NO_RETURN).  A
// reachable block with an unsupported instruction or a mid-block terminator is
// rejected.
//
// Every reachable D17 block maps to a D37 instruction range recorded in
// D37Function::blocks.  A branch to a block id that does not exist, or that is
// not reachable, is rejected.
//
// ---------------------------------------------------------------------------
// Supported D17 instructions (M0 lowering set)
// ---------------------------------------------------------------------------
//   Nop -> NOP
//   Const -> PUSH_CONST / PUSH_NULL
//   Arg, Local -> LOAD_LOCAL
//   Global -> LOAD_GLOBAL
//   Load -> LOAD_IND; Store -> STORE_IND
//   AddrLocal -> LOCAL_ADDR; AddrGlobal -> GLOBAL_ADDR
//   AddrField -> FIELD_ADDR; AddrElem -> ELEM_ADDR
//   Add/Sub/Mul/Div/Mod/Neg -> ADD/SUB/MUL/DIV/MOD/NEG
//   And/Or/Xor/Not -> BAND/BOR/BXOR/BNOT
//   Shl/Shr -> SHL/SHR (SHR + signed flag when the D17 type is signed)
//   Eq/Ne/Lt/Le/Gt/Ge -> EQ/NE/LT/LE/GT/GE
//   Lnot -> NOT
//   Cast -> CONVERT
//   Call -> CALL; CallIndirect -> CALL_INDIRECT; CallNative -> CALL_EXT
//   Ret -> RET / RET_VOID
//   Br -> JMP; CondBr -> JZ + JMP
//   Unreachable -> (structural form after EXIT dropped; otherwise the
//                   additive D37 UNREACHABLE runtime trap)
//   Pop -> POP; Exit -> EXIT; LoadFunc -> LOAD_FUNC
//
// Explicitly rejected when reachable (E_BACKEND_UNSUPPORTED):
//   Field, Elem, Land, Lor, Bitcast, CallMethod, Switch, New, Delete,
//   Construct, Destruct, Copy, Move, MakeRecord, Extract, MakeArray, Throw,
//   TryBegin, TryEnd, Catch, Cleanup, TypeId, and any unknown opcode.
// Also rejected: D17 function flags other than the additive module-teardown
// marker (template bodies/specializations and unknown bits), a module-teardown
// flag on a function with a nonzero symbol id,
// non-empty exception records, non-Function/non-Global symbols, Function/
// Global symbols whose definition_ref cannot be resolved, malformed operand
// kinds/counts, unresolved symbol/global/constant/import references, type
// layouts that cannot be computed, a non-empty value stack at a block
// terminator, indices that do not fit a 32-bit D37 operand, and a global whose
// init_ref does not resolve.
//
// ---------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------
// Input that cannot be mapped (or is malformed) fails with
// E_BACKEND_UNSUPPORTED.  A failure of the internal round-trip/stream check is
// reported as E_BACKEND_VERIFY.  On failure the output module is left empty
// and the diagnostics object is appended to.  On success no diagnostics are
// added.  Each function's final instruction vector is round-tripped through
// rcs_encode_stream/rcs_decode_stream and checked with rcs_verify_stream using
// the module's constant/global/function/import counts and the function's
// max_locals.

#include "rc/common/diagnostic.hpp"
#include "rc/format/isa.hpp"
#include "rc/format/rcif.hpp"

#include <cstdint>
#include <vector>

namespace rc::backend {

// One reachable D17 block's image in D37Function::code.  `start` is an
// instruction index, not a byte offset.  All branch targets equal the start of
// a D37Block in the same vector.
struct D37Block {
    std::uint64_t d17_block_id = 0;
    std::uint32_t start = 0;
    std::uint32_t count = 0;
};

// Internal D37 function header plus instruction stream (see the file header for
// the field semantics).
struct D37Function {
    std::uint64_t func_id = 0;        // D37 function id = index in D37Module::functions
    std::uint64_t d17_func_id = 0;    // original D17 Function::func_id
    std::uint64_t symbol_id = 0;      // D17 symbol id (0 for the hidden init function)
    std::uint64_t return_type_id = 0; // D17 type id; 0 only for a symbol-less function
    std::uint32_t parameter_count = 0;
    std::uint32_t max_locals = 0;
    std::uint32_t max_stack = 0;      // maximum evaluation-stack depth in 8-byte slots
    std::uint16_t target_id = 0;      // copied from D17 Function::target_id
    // M1D-B2b: the hidden module-teardown function. True only for the
    // symbol-less D17 Function whose flags carry
    // rcif::kFunctionFlagModuleTeardown. The hidden init function keeps
    // hidden_teardown == false. RCS1 stores this in the CODE FunctionHeader
    // flags bit 0 (kRcsFunctionFlagHiddenTeardown).
    bool hidden_teardown = false;
    std::vector<rc::format::RCSInstr> code;
    std::vector<D37Block> blocks;
};

// One D37 global.  `index` is the D37 global index == position in
// D37Module::globals.
struct D37Global {
    std::uint32_t index = 0;
    std::uint64_t global_id = 0; // original D17 Global::global_id
    std::uint64_t symbol_id = 0;
    std::uint64_t type_id = 0; // D17 type id
    rc::format::rcif::GlobalInitKind init_kind =
        rc::format::rcif::GlobalInitKind::Zero;
    std::uint64_t init_ref = 0; // D37 constant index (Const) or D37 function id (Function)
    std::uint16_t flags = 0;
};

// One D37 import.  `index` is the D37 import id == position in
// D37Module::imports.
struct D37Import {
    std::uint32_t index = 0;
    std::uint64_t import_id = 0; // original D17 Import::import_id
    std::uint64_t name_ref = 0;  // D17 string index
    std::uint64_t provider_ref = 0;
    std::uint64_t signature_ref = 0; // D17 type id (a Function TypeRecord)
    std::uint8_t kind = 0;
    std::uint16_t flags = 0;
};

// Decoded D17 metadata needed by the D37 stage plus the mapped functions.
struct D37Module {
    std::vector<D37Function> functions;
    std::vector<rc::format::rcif::Constant> constants;
    rc::format::rcif::TypeTable types;
    rc::format::rcif::SymbolTable symbols;
    rc::format::rcif::StringTable strings;
    std::vector<D37Global> globals;
    std::vector<D37Import> imports;
};

// Lowers `file` to the internal D37 stage.  Returns true on success and fills
// `module`.  On any unsupported or malformed input returns false, appends an
// E_BACKEND_UNSUPPORTED diagnostic, and leaves `module` empty.  A failed
// internal stream verification is reported as E_BACKEND_VERIFY.
bool lower_to_d37(const rc::format::rcif::RcifFile& file, D37Module& module,
                  rc::Diagnostics& diagnostics);

} // namespace rc::backend

#endif
