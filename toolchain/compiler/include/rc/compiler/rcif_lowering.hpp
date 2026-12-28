#pragma once

#include "rc/common/diagnostic.hpp"
#include "rc/compiler/ast.hpp"
#include "rc/format/rcif.hpp"

// M0 AST -> RCIF1 lowering, first straight-line scalar subset.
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
//     (IMPORTS/DEPENDS/GLOBALS are empty). EXPORTS, DOCS and all optional
//     segments are absent.
//   * false: the output is reset to an empty RcifFile and Diagnostics receives
//     at least one E_LOWER_UNSUPPORTED diagnostic with a source location.
//     Every rejection caused by this pass uses exactly that code.
//
// Supported M0 subset (straight-line scalar only):
//   * function definitions whose return and parameters are scalar (void is
//     allowed as the return type only), including signed/unsigned char/short/
//     int/long, bool, float and double and const-qualified scalars;
//   * scalar local declarations, with an initializer or zero-initialized;
//   * integer, char, bool and floating literals;
//   * names of local variables;
//   * unary +, -, ! and ~;
//   * binary +, -, *, /, %, &, |, ^, <<, >>, ==, !=, <, <=, >, >=;
//   * simple "=" assignment to a local, both as a statement and as an
//     expression;
//   * direct calls to functions defined in this Program (including recursion
//     and overloads already selected by the checker), including missing
//     arguments that have scalar default expressions;
//   * return statements, blocks, empty statements and expression statements.
//
// Explicitly rejected with E_LOWER_UNSUPPORTED:
//   * if/while/do/for/switch, break/continue and exit;
//   * global variables and top-level struct/enum/type declarations;
//   * host calls (for example print) and calls that do not resolve to a
//     definition in this Program;
//   * pointer, reference, array, struct, enum, nominal, function and null
//     types/values, and member/index/address-of/dereference expressions;
//   * explicit cast expressions ((T)x), sizeof, null, ternary, && and ||,
//     compound assignment, ++ and --, initializer lists, and indirect calls
//     through function values/pointers.
//
// A function declared without a body is skipped. Calls to such a function fail
// because CALL must name a function defined in this pass. The first top-level
// declaration with a body for a given name+parameter-signature pair wins, so a
// forward declaration followed by its definition produces one entry.
//
// IR / stack / ABI conventions
// ----------------------------
// D17 instructions are 3-address-ish records with a value stack. type_ref is
// the result/value type where applicable. type_ref 0 means "no type" and is
// used where an instruction has no result/value type (STORE, POP, a void CALL
// and a void RET); their stack inputs, if any, are described below.
//
//   CONST        pushes const_id; type_ref is the constant's type.
//   ARG          pushes argument operand index; type_ref is the parameter type.
//   LOCAL        pushes the value of immediate local slot; type_ref is the
//                local's (declared) type.
//   ADDR_LOCAL   pushes the address of immediate local slot; type_ref is a
//                Pointer type whose base_type_id is the local's type.
//   STORE        pops address then value, stack [value, address]; type_ref 0.
//   POP          discards the top stack value; type_ref 0.
//   CAST         pops one value, converts it to type_ref and pushes it. This
//                pass emits CAST only for implicit scalar conversions that the
//                checker already allowed. Explicit cast expressions are
//                rejected.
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
//
// A function has exactly one block, block id 0, and every function ends in RET.
// There is no control flow in this pass. A return terminates the lowering of
// the current function; statements after it are ignored (they consume no
// slots, types or constants). A non-void "main" that reaches the end of its
// body gets an implicit zero return, matching the M0 interpreter. Any other
// non-void function that reaches its end without a return is rejected because
// the M0 interpreter raises E_RUNTIME_NO_RETURN there and RCIF1 has no matching
// fallthrough form in this subset.
//
// Parameters are copied into local slots at entry with ARG + ADDR_LOCAL +
// STORE, so parameters are assignable locals. Local slots start at 0 and
// parameters occupy slots 0..parameter_count-1. local_count includes the
// parameter copies and every reachable local. An assignment evaluates the RHS
// first, then ADDR_LOCAL for the left-hand side, then STORE (D05 F62).
// Assignment used as an expression stores and then reloads the local with
// LOCAL to produce its value. POP is emitted only when a non-void expression
// statement's value has to be discarded.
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
//   3. during body lowering, any additional scalar type first needed by a
//      local/expression, and Pointer types for ADDR_LOCAL.
// Scalar records carry the const and unsigned flags of the resolved checker
// types; the Void record has no flags. No canonical TypeId bytes are used for
// local IR references.
//
// STRINGS contains the distinct function symbol names in function order. String
// index 0 may be a real name. SYMBOLS contains one Function symbol per defined
// function, in function order: flags 0, name_ref -> function name,
// signature_ref -> Function type id, definition_ref -> function id. Function
// ids and symbol ids both start at 1.
//
// CONST contains literals and zero initializers, deduplicated and numbered
// from 0 in first-use order. Signed integer/bool/char constants are I64,
// unsigned integer constants are U64 and float/double constants are F64; no
// string, bytes, type-ref or null constants are produced. type_ref points at
// the constant's type. Zero initialization of a local uses a zero constant of
// the local's type.
//
// This pass never emits NOP, LOAD, GLOBAL, ADDR_GLOBAL, field/element ops,
// LAND/LOR, function-value ops, size pseudo ops, control flow, exception ops or
// TYPEID. The only D17 opcodes it emits are:
// CONST, ARG, LOCAL, STORE, ADDR_LOCAL, ADD, SUB, MUL, DIV, MOD, NEG, AND, OR,
// XOR, NOT, SHL, SHR, EQ, NE, LT, LE, GT, GE, LNOT, CAST, CALL, RET and the
// D05-permitted pseudo opcode POP (0x3C).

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
