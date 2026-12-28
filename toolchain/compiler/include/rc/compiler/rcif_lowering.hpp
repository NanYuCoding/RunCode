#pragma once

#include "rc/common/diagnostic.hpp"
#include "rc/compiler/ast.hpp"
#include "rc/format/rcif.hpp"

// M0 AST -> RCIF1 lowering: straight-line scalar subset, scalar global
// variables plus structured control flow.
//
// Entry point:
//   bool lower_to_rcif(const Program&, const HostTable&, RcifFile&, Diagnostics&);
//
// Preconditions:
//   * the Program was produced by a successful Compiler::compile call and has
//     already been type-checked (the checker's resolved types, resolved call
//     targets and selected overloads are used);
//   * the HostTable is the same table that was used to compile the Program.
//
// Result:
//   * true: the output RcifFile holds the complete .rci image description with
//     header required_features = kFeatureCore, target_id = Portable, and the
//     IR/STRINGS/CONST/TYPES/SYMBOLS/IMPORTS/DEPENDS/GLOBALS segments set
//     (IMPORTS/DEPENDS are empty; GLOBALS holds the supported scalar global
//     variables). EXPORTS, DOCS and all optional segments are absent.
//   * false: the output is reset to an empty RcifFile and Diagnostics receives
//     at least one E_LOWER_UNSUPPORTED diagnostic with a source location.
//     Every rejection caused by this pass uses exactly that code.
//
// Supported M0 subset:
//   * function definitions whose return and parameters are scalar (void is
//     allowed as the return type only), including signed/unsigned char/short/
//     int/long, bool, float and double and const-qualified scalars;
//   * scalar local declarations, with an initializer or zero-initialized;
//   * top-level scalar global variable definitions, zero-initialized or with
//     a supported constant initializer (see "Global variables" below);
//   * integer, char, bool and floating literals;
//   * names of local and global variables;
//   * unary +, -, ! and ~;
//   * binary +, -, *, /, %, &, |, ^, <<, >>, ==, !=, <, <=, >, >=;
//   * simple "=" assignment to a local, both as a statement and as an
//     expression;
//   * direct calls to functions defined in this Program (including recursion
//     and overloads already selected by the checker), including missing
//     arguments that have scalar default expressions;
//   * if/else, while, do/while, for, switch, break, continue and return;
//   * statements, blocks, empty statements and expression statements.
//
// Explicitly rejected with E_LOWER_UNSUPPORTED:
//   * top-level struct/enum/type declarations;
//   * pointer, reference, array, struct, enum, nominal and function-valued
//     global variables, and global initializers outside the constant subset
//     described under "Global variables";
//   * host calls (for example print), calls that do not resolve to a
//     definition in this Program, and calls to declarations without a body;
//   * pointer, reference, array, struct, enum, nominal, function and null
//     types/values, and member/index/address-of/dereference expressions;
//   * explicit cast expressions ((T)x), sizeof, null, ternary, && and ||,
//     compound assignment, ++ and --, initializer lists, exit and indirect
//     calls through function values/pointers.
//
// A function declared without a body is skipped. Calls to such a function fail
// because CALL must name a function defined in this pass. The first top-level
// declaration with a body for a given name+parameter-signature pair wins, so a
// forward declaration followed by its definition produces one entry.
//
// Global variables
// ----------------
// Top-level Program Variable declarations whose checked type is a supported
// scalar become globals. The parser has already qualified a global name with
// its namespace, and namespaces are flattened into the Program, so "all
// functions and namespaces can see a global" means the checker resolved the
// name to that fully qualified global; name resolution inside a function body
// is: local scopes first (innermost to outermost), then the global resolved by
// the checker (Expr::resolved_name). A local with the same name shadows the
// global. Globals never denote functions or enum constants.
//
// Globals are processed in top-level declaration order (the Program order,
// which is source order with namespace bodies flattened). Global ids start at
// 1 in that order. Only a supported scalar type is accepted; pointer,
// reference, array, struct, enum, nominal and function-valued globals are
// rejected with E_LOWER_UNSUPPORTED at the declaration location. (Top-level
// struct/enum/type declarations are still rejected on their own, as before.)
//
// Initializers:
//   * an absent initializer is GlobalInitKind::Zero with init_ref 0;
//   * a scalar literal (integer, char, bool, float, double) or a unary +, -,
//     !, ~ applied to such a constant is folded at compile time and becomes
//     GlobalInitKind::Const with init_ref equal to the constant pool id of a
//     constant typed as the global's declared type. Nested unary operators are
//     allowed;
//   * anything else (binary operators, names, calls, casts, sizeof, null,
//     initializer lists, assignments, ...) is rejected with
//     E_LOWER_UNSUPPORTED at that initializer's source location. No runtime
//     initialization is emitted, and GlobalInitKind::Function is never
//     produced.
// The folded value is converted to the global's declared type with the same
// scalar conversions the checker already allowed (for example an integer
// literal to an unsigned/char target or an integer literal to Float/Double).
//
// Symbols, strings, types and constants:
//   * symbol ids are unique across functions and globals. Function symbols
//     keep their previous ids 1..Nf (also equal to the function ids) in
//     function order. Global symbols follow in global declaration order, so
//     the symbol id of the global with global id k is Nf + k. Global symbol
//     flags are 0, or kSymbolFlagConst when the global's type is const;
//     signature_ref is the global's type id and definition_ref is its
//     global_id.
//   * STRINGS lists function symbol names in function order first (unchanged),
//     then global symbol names in global declaration order, deduplicated.
//   * global scalar types are interned after all function signature and
//     function types, in global declaration order; a Pointer type used by
//     ADDR_GLOBAL is interned only when a function body actually takes the
//     address of that global.
//   * global initializer constants are interned in global declaration order
//     before any function-body constant.
//   * the GLOBALS table holds one entry per global, in global id order.
//
// CFG / block conventions
// -----------------------
// A Function now has one or more Blocks. Block ids are unique within the
// function and start at 0; new blocks are allocated deterministically in the
// order this pass creates them. Blocks may be emitted in creation/lowering
// order; IR only requires unique ids and valid targets, so a block may target
// a block id that has not been emitted yet.
//
// Every block ends with exactly one terminator from the RCIF1 set {RET, BR,
// COND_BR, SWITCH, UNREACHABLE, THROW}. This pass emits only RET, BR, COND_BR
// and UNREACHABLE: switch is lowered with comparisons (no SWITCH opcode) and
// no exception forms are produced.
//
//   BR           operands [BlockId target]; type_ref 0. Unconditional branch.
//   COND_BR      operands [BlockId true_target, BlockId false_target]; the
//                bool condition is on top of the stack and is popped; type_ref
//                0. Conditions are bool (the checker already required bool for
//                if/while/do/for conditions, and the switch dispatch compares
//                with EQ, which produces bool).
//   UNREACHABLE  no operands; type_ref 0. Terminates a structurally
//                unreachable block (see the if rules below).
//
// The pass tracks one current block plus a terminated state. Once a block has
// a terminator, no further instruction is appended to it, and statements after
// a terminated block in the same statement list are ignored: they are
// unreachable and consume no slots, types or constants. A return, break or
// continue terminates the current block.
//
// Block lowering rules:
//   * if without else: the condition is evaluated in the current block and
//     COND_BR branches to the then block and to the join block. If the then
//     branch falls through it branches to join; join is reachable and open.
//   * if with else: COND_BR branches to the then block and the else block.
//     Each branch that falls through branches to join. If both branches
//     terminate, join is created unreachable, terminated with UNREACHABLE, and
//     following statements in that path are ignored. If at least one branch
//     falls through, join is reachable and open.
//   * while: the current (preheader) block branches to cond; cond lowers the
//     condition and emits COND_BR body/end; the body branches back to cond
//     when it falls through; end is open. continue targets cond, break targets
//     end.
//   * do/while: the current block branches to body. The body runs first and
//     continue targets the condition block. The condition block lowers the
//     condition and emits COND_BR body/end; break targets end; end is open.
//   * for: the init runs in the current block and in the for statement's
//     lexical scope (its local stays visible through cond, body and step) and
//     the block branches to cond. cond lowers the condition, or the constant
//     true when the condition is absent, and emits COND_BR body/end. The body
//     branches to step only when it falls through. step runs and branches
//     back to cond. end is open. continue targets step, break targets end.
//   * break/continue use a control-context stack. break targets the end of
//     the nearest enclosing loop or switch. continue targets the continue
//     target of the nearest enclosing loop and skips switch contexts.
//   * switch: the switch expression is evaluated once and its value is stored
//     in a hidden scalar temp local (no user-visible name; it still counts in
//     local_count and uses the normal scalar local type). Dispatch is a
//     comparison chain in source order using EQ + COND_BR. A matching case
//     reaches its case block; no match goes to the default block when present,
//     otherwise to the switch end. Case blocks are created in source order and
//     fall through to the next case block (including default) unless the path
//     is terminated by break/return/continue/etc.; the last case falls through
//     to the switch end. break targets the switch end; continue uses the
//     normal loop-context search. No SWITCH opcode is emitted.
//   * return: a non-void return pops the value and keeps the existing RET; a
//     void return emits RET with no value. A return inside any branch
//     terminates that block while other paths continue.
//   * Function end: if the current block is open, the straight-line
//     fallthrough rules apply (void RET, int main implicit zero + RET, other
//     non-void functions are rejected). A block that has no terminator because
//     it was created unreachable gets UNREACHABLE. This pass never emits a
//     block without a terminator.
//
// Locals are allocated slots in declaration order. The hidden switch temp
// counts as a local slot and has no name entry. Scopes follow the checker: a
// for-init local lives in the for statement's scope, and a switch shares one
// lexical scope across all of its case labels.
//
// IR / stack / ABI conventions
// ----------------------------
// D17 instructions are 3-address-ish records with a value stack. type_ref is
// the result/value type where applicable. type_ref 0 means "no type" and is
// used where an instruction has no result/value type (STORE, POP, a void CALL,
// a void RET, and the control-flow terminators BR/COND_BR/UNREACHABLE); their
// stack inputs, if any, are described below.
//
//   CONST        pushes const_id; type_ref is the constant's type.
//   ARG          pushes argument operand index; type_ref is the parameter type.
//   LOCAL        pushes the value of immediate local slot; type_ref is the
//                local's (declared) type.
//   GLOBAL       has one SymbolId operand naming a Global symbol; pushes the
//                global's current value. type_ref is the global's declared
//                type (including its const flag, if any).
//   ADDR_LOCAL   pushes the address of immediate local slot; type_ref is a
//                Pointer type whose base_type_id is the local's type.
//   ADDR_GLOBAL  has one SymbolId operand naming a Global symbol; pushes the
//                global's address. type_ref is a Pointer type whose
//                base_type_id is the global's declared type.
//   STORE        pops address then value, stack [value, address]; type_ref 0.
//   POP          discards the top stack value; type_ref 0.
//   CAST         pops one value, converts it to type_ref and pushes it. This
//                pass emits CAST only for implicit scalar conversions that the
//                checker already allowed (including conversions used while
//                building a switch dispatch comparison). Explicit cast
//                expressions are rejected.
//   binary       pops rhs then lhs; type_ref is the result type (comparisons
//                produce bool). Both operands are converted to the operation's
//                common type first.
//   unary NEG/NOT/LNOT
//                pop one value; type_ref is the result type.
//   CALL         has one SymbolId operand (no argc operand; the callee's
//                signature lives in Symbols). Arguments are pushed left to
//                right, then CALL is emitted. A non-void return is pushed;
//                type_ref is the return type, or 0 for a void return.
//   RET          pops the return value when the function is non-void (no value
//                for void); type_ref is the return type, or 0 for void.
//   BR/COND_BR   branch to block ids as described above; the stack is empty
//                across block boundaries.
//   UNREACHABLE  no stack effect; terminates an unreachable block.
//
// Parameters are copied into local slots at entry with ARG + ADDR_LOCAL +
// STORE, so parameters are assignable locals. Local slots start at 0 and
// parameters occupy slots 0..parameter_count-1. local_count includes the
// parameter copies, every reachable local and hidden switch temps. An
// assignment evaluates the RHS first, then ADDR_LOCAL (local target) or
// ADDR_GLOBAL (global target) for the left-hand side, then STORE (D05 F62).
// Assignment used as an expression stores and then reloads the target with
// LOCAL or GLOBAL to produce its value. POP is emitted only when a
// non-void expression statement's value has to be discarded (this includes for
// step expressions).
//
// Types, symbols and constants
// ----------------------------
// TYPES is built with local type IDs starting at 1 (0 is reserved as
// no-type/none). Type records are interned deterministically in this order:
//   1. the scalar/void types used by function signatures, in function order
//      (return type first, then parameters, in declaration order);
//   2. one Function type per defined function, in function order. The Function
//      record has a Return item followed by Parameter items in declaration
//      order; all TypeItem flags and default metadata are zero. Parameter
//      names are not recorded (name_ref is 0) in this pass;
//   3. the scalar types of global variables, in global declaration order
//      (types already interned by 1 or 2 are reused);
//   4. during body lowering, any additional scalar type first needed by a
//      local/expression/control-flow comparison, and Pointer types for
//      ADDR_LOCAL/ADDR_GLOBAL.
// Scalar records carry the const and unsigned flags of the resolved checker
// types; the Void record has no flags. No canonical TypeId bytes are used for
// local IR references.
//
// STRINGS contains the distinct function symbol names in function order, then
// the distinct global symbol names in global declaration order. String index 0
// may be a real name. SYMBOLS contains one Function symbol per defined
// function first (in function order), then one Global symbol per global (in
// global declaration order). Function symbols have flags 0, name_ref -> function
// name, signature_ref -> Function type id and definition_ref -> function id;
// their symbol ids are 1..Nf, equal to the function ids, exactly as before.
// Global symbols have flags 0 or kSymbolFlagConst, name_ref -> global name,
// signature_ref -> the global's type id and definition_ref -> global id.
// Symbol ids are unique: the global with global id k has symbol id Nf + k.
//
// CONST contains the global initializer constants first (in global
// declaration order), then literals and zero initializers from function bodies,
// deduplicated and numbered from 0 in first-use order. Signed integer/bool/char
// constants are I64, unsigned integer constants are U64 and float/double
// constants are F64; no string, bytes, type-ref or null constants are produced.
// type_ref points at the constant's type. A zero-initialized global uses
// GlobalInitKind::Zero and no constant; an explicitly initialized global uses
// GlobalInitKind::Const with a constant typed as the global. Zero
// initialization of a local uses a zero constant of the local's type. A switch
// case constant is produced in the case label's resolved type and converted to
// the comparison type when needed.
//
// This pass never emits NOP, LOAD, field/element ops, LAND/LOR, function-value
// ops, size pseudo ops, SWITCH, exception ops or TYPEID. The only D17 opcodes
// it emits are:
// CONST, ARG, LOCAL, GLOBAL, STORE, ADDR_LOCAL, ADDR_GLOBAL, ADD, SUB, MUL,
// DIV, MOD, NEG, AND, OR, XOR, NOT, SHL, SHR, EQ, NE, LT, LE, GT, GE, LNOT,
// CAST, CALL, RET, BR, COND_BR, UNREACHABLE and the D05-permitted pseudo opcode
// POP (0x3C).

namespace rc {

// Code of every diagnostic produced by this lowering pass.
inline constexpr const char* kLowerUnsupportedCode = "E_LOWER_UNSUPPORTED";

// Lower a type-checked M0 Program to RCIF1.
//
// On success the RcifFile is fully populated and true is returned. On failure
// false is returned, `out` is an empty RcifFile and `diagnostics` contains at
// least one E_LOWER_UNSUPPORTED diagnostic. Diagnostics that already exist in
// `diagnostics` are preserved.
bool lower_to_rcif(const Program& program, const HostTable& hosts,
                   format::rcif::RcifFile& out, Diagnostics& diagnostics);

} // namespace rc
