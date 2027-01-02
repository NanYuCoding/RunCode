#pragma once

#include "rc/common/diagnostic.hpp"
#include "rc/compiler/ast.hpp"
#include "rc/format/rcif.hpp"

// M0 AST -> RCIF1 lowering: scalar/control-flow subset extended with the first
// composite type layer (struct, enum and nominal scalar types), explicit
// scalar/nominal/enum casts, fixed one-dimensional arrays of supported scalar,
// enum, nominal-scalar, struct and pointer element types, pointer types/values
// over supported scalar, enum, nominal-scalar, struct, pointer, void,
// function and fixed-array pointee types, 8-byte function values and function
// pointers (including indirect calls and base-pointer-to-function nominals),
// lvalue reference types (T&) over every representable non-reference target
// type (scalar, enum, nominal-scalar, struct, fixed array and pointer),
// rvalue reference types (T&&) in function parameters and returns over scalar,
// enum, nominal-scalar, pointer and struct targets, host function values and
// function pointers represented by synthesized hidden wrapper functions, and
// one hidden module global-init function for globals whose initializers cannot
// be represented as Zero/Const.
//
// M1B adds the M1A class surface. A class is lowered as a D17 TypeKind::Class
// record carrying its declared fields (field items only; no Method items).
// Methods, constructors and destructors are lowered as hidden free functions
// with an explicit leading `this` parameter (Class* / const Class*), and a
// local class object is an aggregate local plus hidden constructor/destructor
// calls. Member access and `this` use the ordinary address/load/store/call
// instructions. No new D17/D37 opcode or runtime ABI is introduced.
//
// M1D-B2b adds fixed-size class-object arrays as local and module-scope
// variables (`C[N] a` / `C a[N]`). The D17 array record names the physical
// class record (the virtual hidden vptr field included) as its element, so
// ADDR_ELEM uses the physical class stride. Every element is default-
// constructed in index order (selected zero-argument constructor, otherwise
// the implicit default/base chain), and each element gets the most-derived
// vptr store for virtual dispatch. A local class array registers one
// scope-destruction entry; at scope exit its elements run the existing static
// destructor chain in reverse index order. Class arrays have no array ABI:
// no whole-array value, copy initialization/assignment, array constructor
// arguments, fields, parameters, returns or `new C[n]`.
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
//     IR/STRINGS/CONST/TYPES/SYMBOLS/IMPORTS/DEPENDS/GLOBALS segments set.
//     IMPORTS holds one record per host function directly called or reached
//     through a synthesized host-value wrapper (empty when no host is used),
//     DEPENDS is empty, and GLOBALS holds the supported globals. EXPORTS, DOCS
//     and all optional segments are absent.
//   * false: the output is reset to an empty RcifFile and Diagnostics receives
//     at least one E_LOWER_UNSUPPORTED diagnostic with a source location.
//     Every rejection caused by this pass uses exactly that code.
//
// Supported subset:
//   * function definitions whose return type and parameters are supported
//     scalar, enum, nominal-scalar, pointer, struct, nominal array, lvalue
//     reference or (for parameters and returns only) rvalue reference types
//     (void is allowed as the return type only), including signed/unsigned
//     char/short/int/long, bool, float, double, const-qualified scalars, enum
//     types, nominal-scalar types, pointer types over representable pointees,
//     struct and nominal-array types passed and returned by value, lvalue
//     references (T&) over those types plus structs, fixed arrays and pointers,
//     and rvalue references (T&&) over scalar, enum, nominal-scalar, pointer,
//     struct and nominal-array targets. A pointer value is an 8-byte
//     scalar-like value; a function value is an 8-byte function/code address
//     and a function pointer is an 8-byte Pointer(Function) value; an lvalue
//     reference is part of the Function type and Symbol signature and is passed
//     and returned as an 8-byte address; an rvalue-reference parameter is part
//     of the function signature but is passed as the address of a
//     caller-materialized temporary, and an rvalue-reference return is
//     represented as a value return (see "Rvalue references" below). Struct
//     and nominal-array values are ordinary aggregate values carried by
//     ARG/CALL/CALL_INDIRECT/RET (no 8-byte scalar convention); plain arrays
//     still have no ABI; function values/pointers may be parameters, returns
//     and arguments;
//   * scalar, enum, nominal-scalar, pointer, function-value and nominal
//     (including nominal pointer and nominal array) local declarations, with
//     an initializer or zero-initialized (a pointer with no initializer or a
//     nullptr initializer becomes a null pointer constant; an uninitialized
//     function value is the empty function value represented by Constant::Null
//     typed as the Function record; a base-pointer nominal uses its underlying
//     pointer's zero);
//   * nominal-array local declarations (`type Buffer char[16]; Buffer b;`):
//     the local occupies array storage and has a first-class aggregate value
//     ABI. It can be default-zeroed, initialized by an aggregate initializer
//     list (validated against the backing fixed array), initialized from
//     `null`, copied/assigned as a whole value, passed and returned by value,
//     used through function values and rvalue references, and cast explicitly
//     to/from its base array (same-size aggregate value cast). The checker
//     still requires nominal/base conversions to be explicit; an implicit
//     base-array -> nominal-array initialization is rejected;
//   * lvalue reference local declarations (`T& r = lvalue;`, including `auto&`
//     and checker-folded spellings such as `int& &`). A reference local must be
//     initialized and its initializer must be an lvalue; it never receives a
//     zero value. The binding stores the target address and every read,
//     write, `&r`, index, member and call use goes through that address. The
//     checker-resolved target type is used for the target value; the internal
//     local slot is a Pointer(target) binding. See "Lvalue references" below;
//   * top-level struct/class/enum/type declarations, with:
//       - struct fields that are supported scalars, enums, nominal-scalar
//         types, other structs, pointers to representable pointees (including
//         function pointers), function values, base-pointer nominals (the
//         Callback case), or fixed one-dimensional arrays of those element
//         types (now including pointer elements), in declaration order
//         (reference, void, array-of-array, unsupported-pointer,
//         array-of-function-value and nominal-struct fields are not
//         representable);
//       - complete enum definitions with all members and the underlying base
//         int;
//       - nominal `type Name Base` when Base is a supported scalar, enum,
//         nominal-scalar, struct, pointer (object or function pointer) or
//         fixed array. The Nominal record's base_type_id keeps the underlying
//         array/pointer record identity. Nominal pointer bases are 8-byte
//         pointer values; explicit casts to/from the underlying pointer are
//         no-op casts. Nominal-array bases have array storage and the
//         aggregate value ABI described above. Reference/function bases and
//         arrays whose element is itself a nominal array are rejected when
//         used (the checker rejects the latter as E_SEMA_ARRAY_ELEMENT because
//         M0 arrays are one-dimensional); nominal structs keep their value-only
//         zero/copy behavior and have no field access or ABI;
//       - forward declarations: the complete definition is used when present.
//         A never-completed struct/class/enum/type is representable only as a
//         pointer or reference target (M4): the pointer/reference keeps its
//         normal 8-byte representation and the target is interned as the
//         canonical opaque record below. Any by-value/array/sizeof use stays
//         rejected (the checker rejects it first); no layout or base is
//         invented for the opaque target. An unsupported named type is
//         rejected when used or when its table record is required;
//   * fixed one-dimensional array locals of supported scalar, enum,
//     nominal-scalar, struct, nominal-composite (a nominal whose base is a
//     struct), pointer or base-pointer nominal element types (arrays of
//     function pointers are pointer-element arrays; arrays of function values
//     are rejected; arrays whose element is a nominal array are rejected as a
//     second array dimension, see below): zero-initialized recursively (every
//     element), initialized by an initializer list (zero all elements, then
//     store the provided elements; missing elements stay zero), or
//     zero-initialized from `null`. Pointer elements (including function
//     pointers) are zeroed with a null pointer constant. A whole-array copy
//     of a plain array from another array expression is rejected;
//   * fixed one-dimensional array globals: absent, `null`, or an all-zero
//     initializer list remains GlobalInitKind::Zero; any other initializer list
//     or expression is evaluated by the hidden module global-init function
//     (see "Global variables" below);
//   * fixed one-dimensional array fields in structs: zeroed/initialized like
//     any other field (a nested initializer list or `null` for the field), and
//     read/written element by element. A whole plain-array field
//     read/assignment is rejected;
//   * arrays of structs: elements are zeroed recursively and may be initialized
//     by nested initializer lists. A struct element may be read/copied as a
//     struct value through the existing aggregate LOAD/STORE paths;
//   * struct locals: zero-initialized (recursively over every field, including
//     pointer, function-value and array fields; pointer leaves get a null
//     pointer constant and function-value leaves the empty function value),
//     initialized by an initializer list (recursively; missing fields are
//     zero), or copied from another struct expression;
//   * struct globals: absent, `null`, or an all-zero initializer list stays
//     GlobalInitKind::Zero; any other initializer list or struct copy is
//     evaluated by the hidden module global-init function;
//   * nominal structs (a nominal whose direct base is a struct) are
//     representable type records; if a Program supplies one, it follows the
//     aggregate zero/copy/assignment paths but has no field access and no ABI;
//   * whole-struct copy/assignment and nested struct field read/write via
//     address chains and LOAD/STORE (including struct values that contain
//     array fields);
//   * array element reads and simple assignment statements (`a[i] = expr;`)
//     with dynamic indices. The index is the checker-resolved integer
//     expression; no bounds check is inserted in this pass (runtime/JIT
//     responsibility). Nested lvalue paths such as `arr[i].field`,
//     `s.arr[i]` and `s.arr[i].field` are supported through address chains
//     (ADDR_LOCAL/ADDR_GLOBAL, ADDR_FIELD, ADDR_ELEM). An array element
//     assignment whose value is used is rejected: emitting it would require
//     evaluating the index expression twice;
//   * pointer values (8-byte scalar-like values) as locals, globals, parameters,
//     returns, struct fields and array elements, carried by the existing
//     ARG/CALL/RET/LOCAL/GLOBAL/CONST paths;
//   * function values (8-byte Function-typed values) and function pointers
//     (8-byte Pointer(Function) values) as locals, globals, parameters,
//     returns, struct fields and pointer-array elements, copied through the
//     existing scalar LOAD/STORE and ARG/CALL/RET/LOCAL/GLOBAL/CONST paths.
//     A function name used as a value (`f`) lowers to LoadFunc with type_ref
//     Function; `&f` lowers to LoadFunc with type_ref Pointer(Function). Both
//     push the same 8-byte function/code address. `*fp` for a function pointer
//     is that address/function-value path, never a memory LOAD, and yields a
//     Function-typed value (a no-op CAST records the Function type). `&` of a
//     function-typed lvalue object yields its stored function address with the
//     Pointer(Function) record (also a no-op CAST), so the function-pointer
//     dereference rule stays coherent. Calling through a function value uses
//     CALL_INDIRECT, not CALL; a function pointer can only be called through
//     `(*fp)(...)` because the checker rejects `fp(...)`. Function values are
//     not array elements (the checker rejects them); arrays of function
//     pointers are allowed. Functions from declarations without a body cannot
//     be used as values/addresses; a host function used as a value/address is
//     supported through a synthesized hidden wrapper function (see "Host
//     function values" below);
//   * `nullptr` (ExprKind::NullLiteral with null_value false) in pointer value
//     contexts as a Constant::Null typed as the pointer (D17 CONST). `null`
//     (null_value true) stays the ordinary zero/aggregate-zero value and is
//     never a pointer. Pointer equality/inequality (==, !=) lowers through
//     EQ/NE, including comparisons with nullptr; the operands are compared as
//     8-byte values and no pointer ordering or arithmetic is added;
//   * address-of (&) of local/global names, struct fields, array elements,
//     pointer dereferences (`&*p` is just `p`) and supported nested lvalue
//     chains. The result is a Pointer type produced by the address-chain
//     lowering. The exceptions are function names (`&f` uses LoadFunc) and
//     function-typed lvalue objects (their stored function address is kept,
//     with the Pointer(Function) record);
//   * pointer dereference (`*p`) as an lvalue read/write, pointer member access
//     (`p->field`), pointer indexing (`p[i]`) and nested paths such as
//     `p->arr[i].field`, `(&s)->field`, `(*p).field` and `p[i].field`, all
//     through address chains and LOAD/STORE. The index is the checker-resolved
//     integer expression; no bounds check is inserted;
//   * pointer assignment statements and pointer copies. A simple pointer
//     local/global assignment used as an expression keeps the existing
//     store+reload behavior. An assignment through a pointer dereference,
//     pointer index or pointer member (`*p = v`, `p[i] = v`, `p->field = v`,
//     `(*p).field = v`) is supported only as a statement: its address chain is
//     evaluated once and using the assignment as a value is rejected;
//   * implicit pointer conversions the checker permits: nullptr -> pointer,
//     T* -> const T* and T* -> void*. They emit a no-op 8-byte CAST to the
//     target pointer type whenever the source and target are not the same value
//     type; no numeric conversion is involved. Function pointers only convert
//     to/from void* explicitly. Explicit pointer casts permitted by the checker
//     (pointer <-> pointer, nullptr -> pointer, void* <-> T*, and explicit
//     function-pointer <-> void*/function-pointer casts) lower to a no-op
//     8-byte CAST to the target pointer type (nullptr casts emit a null pointer
//     constant of the target type instead);
//   * pointer zeroing inside aggregates: pointer struct fields and pointer array
//     elements are zeroed with a null pointer constant wherever scalar fields
//     and elements are zeroed (including `null`/`nullptr` aggregate zero
//     initializers);
//   * `void*` values, parameters, returns, comparisons and casts. Dereference,
//     member access and indexing through void* are rejected;
//   * pointers to structs, pointers to pointers, pointers to arrays, pointers
//     to function types (function pointers) and pointers to supported scalar,
//     enum, nominal-scalar, base-pointer nominal and array element types.
//     Complete recursive struct types are supported when a pointer breaks every
//     containment cycle (self-recursion, mutual pointers, or a by-value edge
//     combined with a pointer back-edge). Pointer-to-array values support
//     `&array`, copies, parameters/returns and dereference/indexing
//     (`(*p)[i]`, `p[i][j]`) via address chains;
//   * lvalue references (T&) over every representable scalar, enum,
//     nominal-scalar, struct, fixed-array and pointer target type. Supported
//     forms include reference locals (`int& r = x;`, `auto&`, checker-folded
//     `int& &`), reference parameters/returns (including reference-to-struct
//     and reference-to-array signatures), pass-by-reference calls, recursive
//     reference-parameter functions, reference-returning calls used as lvalues
//     (`get(x) = v;`, `get(x)[i]`, `get(x).field`, `&get(x)`) or as values
//     (`int y = get(x);` loads the target), chained reference calls
//     (`get(get(x))`) and reference calls passed to another `T&` parameter.
//     Reading a reference name yields the target value through its binding
//     address; assigning through a reference writes the target, not the
//     binding. References are also accepted to array elements and struct
//     fields (`int& r = a[i];`, `int& r = s.field;`) because those are lvalues.
//     See "Lvalue references" below for the representation and ABI rules;
//   * enum constants in expressions (Color::Green, including namespace-
//     qualified names) as typed constants; enum variables, fields, parameters
//     and returns follow the scalar instruction paths;
//   * explicit casts among scalar, enum, nominal-scalar, pointer, function and
//     nominal pointer types. Every explicit cast expression emits a D17
//     CAST (a pointer cast is a no-op 8-byte conversion that records the target
//     pointer type; a function value cast is valid only between the same
//     function type and is also a no-op 8-byte CAST to the Function record); a
//     nullptr -> pointer cast emits a null pointer constant of the target
//     pointer type instead. Nominal-scalar types have no implicit conversion to
//     or from their underlying type; enum-to-scalar implicit conversion mirrors
//     the checker (int, long, float, double). A nominal pointer (Callback) over
//     a pointer base converts explicitly to exactly its underlying pointer type
//     and back (or to the same nominal), not to an unrelated pointer type or
//     another signature;
//   * scalar and enum arithmetic/comparison where the checker permits it,
//     using checker-resolved types and enum promotion to int;
//   * top-level scalar/enum/nominal-scalar/pointer/function-value/base-pointer
//     nominal global variables: zero/Const for the existing constant subset,
//     and a hidden module global-init function (GlobalInitKind::Function) for
//     any initializer that needs run-time evaluation (see "Global variables"
//     below). Fixed one-dimensional array and struct globals use the same
//     Zero/Const/Function rules;
//   * integer, char, bool and floating literals;
//   * names of local and global variables;
//   * unary +, -, ! and ~;
//   * binary +, -, *, /, %, &, |, ^, <<, >>, ==, !=, <, <=, >, >=;
//   * simple "=" assignment to a local, global, struct field or array/pointer
//     element, through a pointer dereference or pointer member, through a
//     reference name, and through an lvalue produced by a reference-returning
//     call (`get(x) = v;`, `get(x).field = v;`, `get(x)[i] = v;`). Simple
//     local/global/plain-struct-field assignment and reference-name assignment
//     work as a statement and as an expression (the expression form stores and
//     reloads); assignments through an index, pointer dereference, pointer
//     member, or any lvalue chain containing a reference-returning call are
//     supported only as a statement (using their value is rejected because the
//     address chain would have to be evaluated twice);
//   * direct calls to functions defined in this Program (including recursion
//     and overloads already selected by the checker), including missing
//     arguments that have supported default expressions;
//   * indirect calls through function values and function pointers
//     (`(*fp)(...)`, `fv(...)`, `pick()(...)`, field/array/global function
//     values and function-returned values). The callee value is evaluated
//     first, then the arguments left to right, then CALL_INDIRECT with an
//     Immediate argc operand (the callee type provides the parameter types and
//     the return type). Function values require the full argument list (defaults
//     are never applied through function values). Reference and rvalue-
//     reference arguments use the same binding/materialization rules as direct
//     calls. `fp(...)` for a function pointer is rejected by the checker (only
//     `(*fp)(...)` is legal) and is never treated as a direct named call;
//   * direct calls to host functions from the HostTable passed to
//     lower_to_rcif (for example print). A direct host call lowers to D17
//     CALL_NATIVE with an ImportId operand. Host arguments and the result use
//     the HostFunction signature; a void result yields type_ref 0 and an
//     expression statement discards a non-void result with POP. A host function
//     used as a value or `&host` is lowered through a synthesized hidden
//     wrapper function (its body is exactly the direct CALL_NATIVE); the
//     wrapper's symbol is the code address used by LoadFunc and indirect calls
//     use the ordinary CALL_INDIRECT path. Host calls never use the
//     program-function CALL form. A host function used only for direct calls
//     adds no SYMBOLS entry; a host used as a value adds one hidden wrapper
//     Symbol;
//   * ternary `cond ? a : b` with checker-resolved condition (bool) and
//     result/common type. The condition is evaluated once, COND_BR selects
//     exactly one branch (short-circuit), each branch value is converted to
//     the checker-resolved result type, and the selected value is carried
//     through a hidden local temp across the CFG join. Scalar, enum,
//     nominal-scalar, pointer, function-value, base-pointer nominal, struct,
//     nominal-struct and nominal-array result types are representable; a plain
//     whole-array ternary result is rejected. The result value keeps the
//     checker-resolved type (including nominal-array/pointer/function/struct
//     identity where applicable; plain arrays are rejected as values);
//   * short-circuit `&&` and `||` on bool operands (including `null`, which
//     the checker resolves to bool in these contexts). They lower to a
//     COND_BR pair and a hidden bool temp: the rhs is executed only in the
//     rhs block, and no eager LAND/LOR instruction is emitted. The result is
//     bool. A non-bool, non-null operand is rejected with E_LOWER_UNSUPPORTED
//     for hand-built Programs;
//   * compound assignment `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`,
//     `<<=` and `>>=` to a numeric lvalue (scalar numeric or enum; the
//     checker permits only a numeric target, so pointers, bool and nominal
//     values are rejected). The rhs is evaluated first, the lvalue address
//     chain is evaluated exactly once, old and rhs are converted to the
//     existing binary common type, the existing arithmetic/bitwise/shift
//     semantics are used, and the result is converted back to the target type
//     and stored. Local, global, struct-member, array-element, pointer-
//     dereference, pointer-member and reference target lvalues all use the
//     existing address paths. Hidden rhs/address temps preserve values across
//     the missing DUP; the address chain is never duplicated even when the
//     target contains a side-effecting index, pointer or reference-returning
//     call. Used as an expression, the value is the stored target value;
//     statement/form-discarded use produces no result. Operators with no M0
//     floating semantics (`%=`, bitwise and shifts on a floating common type)
//     are rejected for hand-built Programs;
//   * prefix/postfix `++` and `--` on numeric lvalues (scalar numeric or enum)
//     and on object pointer lvalues (the pointer moves by one physical pointee
//     element). The lvalue address is evaluated once and preserved in a hidden
//     temp; the old value is loaded, updated in the promoted/common type (or
//     by the pointer ADDR/ADD path), converted back to the target type and
//     stored. Prefix yields the new value, postfix yields
//     the old value (a hidden old-value temp is allocated only when the
//     postfix value is actually used). Local, global, member, index, pointer-
//     dereference and reference targets are supported through the existing
//     address paths. An enum target uses the checker promotion to int and an
//     explicit target-typed CAST back;
//   * `sizeof(type)` and `sizeof(expr)` as compile-time constants of the
//     checker-resolved `sizeof` type (unsigned long in M0). The operand expr
//     is never evaluated and contributes no temporaries, side effects or
//     constants. Sizes use M0 layout: char/bool 1, short 2, int/float/enum 4,
//     long/double/pointer/reference 8, array stride = element size, struct
//     fields aligned to their own alignment with the total rounded up to the
//     maximum field alignment, and empty struct size/alignment 1/1. Pointers
//     to function types are 8 and function values themselves are rejected. A
//     nominal uses its underlying type (a nominal array/pointer base is sized
//     as that underlying type; a Callback-style nominal over pointer-to-
//     function is 8). sizeof of void, function values, incomplete or unresolved
//     types, unknown-length arrays and rvalue references is rejected with
//     E_LOWER_UNSUPPORTED (the checker also rejects several of these before
//     lowering);
//   * `null` (null_value true) as the ordinary zero value: in
//     scalar/enum/nominal-scalar/bool/numeric contexts it lowers to a zero
//     constant of the checker-resolved target type, including initializer,
//     local/global, assignment, argument, return, aggregate-zero and ternary
//     branch contexts. `null` is never a pointer value; `nullptr` remains the
//     pointer-only null literal. null for a struct/nominal-struct/nominal-array
//     value is the zero aggregate (materialized through a hidden local temp
//     where a value is needed); null for a plain array remains the existing
//     aggregate-zero initializer position, and null for a pointer is rejected;
//   * `exit(integer-expression)` as a statement. The integer expression is
//     lowered first, then the D17 pseudo opcode EXIT (0x3D) is emitted with
//     type_ref 0 and no operands, followed by UNREACHABLE to close the block
//     for the frozen D17 static terminator set. EXIT pops one integer exit
//     code; it has no result. The block is terminated exactly like
//     return/break/continue, so following statements on that path are ignored
//     and consume no slots, types or constants. exit never adds a host call or
//     import;
//   * if/else, while, do/while, for, switch, break, continue and return;
//   * statements, blocks, empty statements and expression statements;
//   * RC-EXP-04 object pointer arithmetic and relational ordering. `p + n`,
//     `n + p`, `p - n`, `p - q`, `p += n`, `p -= n`, prefix/postfix `++`/`--`
//     and `p < q` / `p <= q` / `p > q` / `p >= q` lower to the existing ADD,
//     SUB and relational opcodes with the pointer types' physical pointee
//     strides (class records include the hidden vptr field). Plain array
//     operands decay to element pointers; the result of p +/- n is the same
//     pointer type, p - q is signed long, and ordering is bool. void*,
//     function pointers, incomplete/void pointees and non-integral offsets are
//     rejected before an opcode is emitted.
//
// Explicitly rejected with E_LOWER_UNSUPPORTED:
//   * rvalue references outside function parameters and returns. Rvalue
//     reference locals, globals, struct fields, array elements and `auto&&`
//     are rejected even if a hand-built checker Program supplies them, and an
//     rvalue reference is never used as a local binding: only the hidden
//     caller temporary uses an ordinary local slot. Rvalue references whose
//     target is a plain array, nominal-composite (a nominal whose base is a
//     struct), function, another reference or void are rejected; scalar, enum,
//     nominal-scalar, pointer, true struct and nominal-array targets are
//     representable. These checks use explicit diagnostics;
//   * references whose target is void, function, another reference (an
//     unfolded `T& &`), a nominal-composite type (a nominal whose base is a
//     nominal struct), or any target the pass cannot represent. Reference
//     globals, reference struct fields, arrays of references, pointers to
//     references, casts to/from reference types and reference-parameter
//     defaults are rejected with explicit diagnostics. The checker also
//     rejects most of these; the lowerer keeps its own guards for hand-built
//     Programs;
//   * function values as array elements (the checker rejects them; arrays of
//     function pointers are allowed) and function values/addresses for
//     declarations without a body;
//   * struct fields whose type is a reference, void, an unsupported pointer
//     (pointer to reference/nominal-composite/unsupported array), an array of
//     an unsupported element type, an array of arrays, an array of function
//     values, or a nominal struct; an unrepresentable struct is skipped while
//     unused and rejected at the point of use;
//   * arrays with more than one dimension (the parser already rejects
//     multi-dimensional array syntax; this lowerer additionally guards
//     hand-built Programs), and arrays whose element type is a reference,
//     function value, void, unrepresentable named type or array; nominal
//     types whose base is a reference/function, or an array whose element is
//     a nominal array, and nominal-composite bases (a nominal whose base is a
//     nominal struct) stay unsupported when the type is used. The checker
//     rejects arrays whose element is a nominal array as E_SEMA_ARRAY_ELEMENT
//     (M0 arrays are one-dimensional); arrays of nominal composites remain
//     storage-only element values for hand-built Programs;
//   * plain arrays as function parameters, returns or arguments (no plain
//     array ABI; the checker already rejects plain array parameters/returns);
//     nominal structs as parameters/returns/arguments (no ABI); struct casts;
//     structs in arithmetic or conditions;
//   * pointers to reference, nominal-composite or otherwise unrepresentable
//     types (never-completed struct/class/enum/type targets are supported as
//     opaque pointer targets; see "Opaque never-completed types" below);
//   * dereference, member access and indexing through void* (member access is
//     rejected by the checker; the lowerer rejects dereference and indexing,
//     which the checker currently permits);
//   * whole-array value reads, whole-array copies/assignments and whole-array
//     fields used as values for a plain array. Plain array elements are
//     read/written only through address chains and LOAD/STORE; plain array
//     locals/fields may not be initialized from another array expression.
//     Nominal arrays have the aggregate value ABI and are not covered by this
//     restriction. A cast to a plain base array (or a same-type plain-array
//     cast) is a value expression that may be indexed when it is the direct
//     operand of `[]` (the lowerer materializes it in a hidden local temp);
//     using the cast value itself in a void context or casting it back to a
//     nominal array is supported;
//   * assignments through an index, pointer dereference, pointer member or
//     reference-returning call whose value is used (`*p = v`, `p[i] = v`,
//     `p->field = v`, `get(x) = v` used as an expression); the address chain
//     would have to be evaluated twice. The same assignments are supported as
//     statements;
//   * nominal types whose base is a reference or a function, nominal-composite
//     bases used where a pointer/value ABI would be required, and arrays whose
//     element is a nominal array, when the type is used as an ABI value;
//   * `null` used as a pointer value. `null` is the ordinary scalar/aggregate
//     zero value; it is never a pointer and is rejected for pointer targets
//     (hand-built Programs are guarded). `nullptr` is the pointer-only null
//     literal;
//   * host reference returns: a host import has no reference-return ABI. The
//     checker rejects such a HostTable entry and ensure_host_import keeps an
//     independent guard for hand-built Programs. Host reference parameters are
//     still representable as reference imports;
//   * calls that do not resolve to a definition in this Program or to a host
//     function in the supplied HostTable, and calls to declarations without a
//     body;
//   * unsupported sizeof types (void, function values, rvalue references,
//     incomplete/unknown/unresolved types, unknown-length arrays), unsupported
//     compound/incdec targets (non-numeric, pointer, bool, const, or a
//     floating type for `%=`/bitwise/shift compound operators), and
//     non-bool `&&`/`||` operands that the checker did not resolve through
//     null-to-bool;
//   * global variables whose type needs an unsupported ABI (references,
//     structs used other than by copy/initializer lists as described, arrays of
//     unsupported elements, ...) and runtime initializers that lower to an
//     unsupported expression/type. Simple nonconstant expressions, explicit
//     casts, address-of globals, function values/pointers, and struct/array
//     initializer lists are no longer rejected: they run in the hidden init
//     function (see "Global variables" below).
//
// A function declared without a body is skipped. Calls to such a function fail
// because CALL must name a function defined in this pass; using such a
// function as a value or address also fails because it has no code address.
// The first top-level declaration with a body for a given
// name+parameter-signature pair wins, so a forward declaration followed by its
// definition produces one entry.
//
// Global variables
// ----------------
// Top-level Program Variable declarations whose checked type is a supported
// scalar, enum, nominal-scalar, pointer, function value, base-pointer nominal,
// struct, class object, fixed one-dimensional array (including a fixed array of
// class objects) become globals. Class arrays are always runtime-initialized:
// the hidden init function default-constructs every element in index order.
// The parser has already
// qualified a global name with its namespace, and namespaces are flattened into
// the Program, so "all functions and namespaces can see a global" means the
// checker resolved the name to that fully qualified global; name resolution
// inside a function body is: local scopes first (innermost to outermost), then
// the global resolved by the checker (Expr::resolved_name). A local with the
// same name shadows the global. Globals never denote functions or enum
// constants; an enum constant is considered only after local and global lookup.
//
// Globals are processed in top-level declaration order (the Program order,
// which is source order with namespace bodies flattened). Global ids start at
// 1 in that order. Only supported value types are accepted; reference,
// unsupported array/pointer and unrepresentable named globals are rejected
// with E_LOWER_UNSUPPORTED at the declaration location. A global's initializer
// is one of three forms:
//   * GlobalInitKind::Zero (init_ref 0): no initializer, or an initializer
//     representable as zero (see "Initializers" below);
//   * GlobalInitKind::Const (init_ref = constant pool id): the existing
//     compile-time scalar/enum/sizeof constant subset;
//   * GlobalInitKind::Function (init_ref = hidden module init function id):
//     any initializer that needs run-time evaluation, including nonzero
//     function values and function pointers, struct/array initializer lists
//     (and struct copies), address-of globals, and nonconstant scalar
//     expressions. The global's type still appears in TYPES and GLOBALS.
//
// M1D-B2b class-object globals are always GlobalInitKind::Function even with
// no initializer expression: the hidden init function zeroes the aggregate and
// then runs the selected (or implicit default) constructor against the global
// address in source order, storing the most-derived vptr after the
// constructor chain. Module-scope class arrays follow the same rule with a
// per-element construction loop (index order, compile-time count); a single
// class-array destruction entry handles local reverse-index destruction, while
// global class arrays currently have construction only (no teardown registration
// in this slice). Class globals have no '=' copy initialization.
//
// M1D-B2b module teardown: when at least one class-object global has a
// destructor chain, one hidden teardown Function is emitted after the hidden
// init function and runs once after the program entry returns normally. Its
// function id is Nf + 2 when the hidden init function exists (class-object
// globals always require it), symbol_id 0, no parameters, void return
// (return_type_id 0), no SYMBOLS entry and D17 Function::flags ==
// kFunctionFlagModuleTeardown (0x0004); every other Function flags value is
// unchanged. Its body destroys each such global in reverse declaration
// (construction) order with the same static destructor chain the lowering
// uses for a class local: derived destructor bodies first, then base bodies,
// skipping classes with no concrete destructor body. Globals whose class has
// no destructor chain (including every M0/M1 global and trivial classes) emit
// no call, and a program with no destructible class global gets no hidden
// teardown function at all.
//
// Hidden module global-init function convention:
//   * at most one hidden Function is added, and only when at least one global
//     has GlobalInitKind::Function. A Program whose globals are all Zero/Const
//     gets no hidden function and its tables are unchanged;
//   * its function id is Nf + 1, where Nf is the number of user function
//     entries (the last user function id). It is emitted after every user
//     function in IR. It has symbol_id 0 and no SYMBOLS entry, no name string
//     and no user-visible symbol;
//   * target_id is Portable, unit_id 0, flags 0. It takes no arguments and
//     returns void. local_count counts its hidden temporaries only (aggregate
//     initializer temps, expression temps), allocated deterministically from
//     slot 0; the function has one or more blocks and ends with a void RET
//     (type_ref 0);
//   * Global.init_kind is Function and Global.init_ref is the hidden function
//     id for every runtime-initialized global;
//   * lowering has two passes in global declaration order: first every
//     Function-initialized global is zeroed with the existing
//     zero-initialization helpers (so all defaults exist before any initializer
//     expression runs), then every initializer is evaluated in source order.
//     Scalars/pointers/function values are evaluated and stored directly;
//     arrays, structs and nominal structs first compute the complete
//     initializer value in a hidden local temporary and then store the whole
//     aggregate into the global, matching the M0 interpreter's fresh-default-
//     value-then-write behavior. Zero/Const globals are not touched by the
//     hidden function (their Global table entries are authoritative);
//   * a runtime initializer that needs an unsupported ABI or type still fails
//     with E_LOWER_UNSUPPORTED at that initializer's source location.
//
// Initializers:
//   * an absent initializer is GlobalInitKind::Zero with init_ref 0;
//   * a pointer global with `nullptr`, a zero scalar literal or one of those
//     wrapped in pointer casts is GlobalInitKind::Zero with init_ref 0 and no
//     constant. `null` is never accepted for a pointer value;
//   * a function-pointer global with absent/nullptr/zero stays Zero (its zero
//     value is the null pointer constant); a function-value global with an
//     absent initializer or an all-zero/null initializer representable as zero
//     stays Zero (its default is the empty function value, Constant::Null typed
//     as the Function record). A nonzero function-value/pointer initializer
//     (a function name, `&f`, a function-value copy, a call, ...) runs in the
//     hidden init function via LoadFunc/LOAD/STORE;
//   * an array, struct or nominal-struct global with `null` or an initializer
//     list made entirely of literal zeros / null pointer constants stays
//     GlobalInitKind::Zero with init_ref 0. Any other initializer list, or a
//     struct copy from another expression, runs in the hidden init function;
//   * a scalar literal (integer, char, bool, float, double), an enum constant
//     name (resolved by the checker) or a unary +, -, !, ~ applied to such a
//     constant is folded at compile time and becomes GlobalInitKind::Const
//     with init_ref equal to the constant pool id of a constant typed as the
//     global's declared type. Nested unary operators are allowed;
//   * a `sizeof` initializer is folded to the compile-time M0 layout size and
//     becomes GlobalInitKind::Const with a constant of the checker-resolved
//     sizeof type, converted to the global's declared type like any other
//     folded scalar; its operand is never evaluated;
//   * a scalar global may be initialized from an enum constant where the
//     checker permits the implicit enum conversion (int, long, float, double);
//     an enum global may be initialized only from an enum constant of the same
//     enum;
//   * a nominal-scalar global initializer requiring an explicit cast, binary
//     operators, variable names, calls, explicit casts, address-of globals and
//     all other nonconstant expressions now run in the hidden init function
//     instead of being rejected;
//   * a `null` scalar initializer still becomes GlobalInitKind::Const with a
//     zero constant of the checker-resolved target type (or Zero for a struct
//     or array target).
// The folded scalar value is converted to the global's declared type with the
// same conversions the checker already allowed (for example an integer literal
// to an unsigned/char target, an integer literal to Float/Double, or an enum
// constant to an integer/floating scalar).
//
// Symbols, strings, types and constants:
//   * symbol ids are unique across functions and globals. Function symbols
//     keep their previous ids 1..Nf (also equal to the function ids) in
//     function order. Global symbols follow in global declaration order, so
//     the symbol id of the global with global id k is Nf + k. Global symbol
//     flags are 0, or kSymbolFlagConst when the global's type is const;
//     signature_ref is the global's type id and definition_ref is its
//     global_id. The hidden global-init function has symbol_id 0 and no SYMBOL
//     entry.
//   * Named types do not add SYMBOLS entries: the existing format has no
//     justification for a type symbol here, and function/global symbol id
//     ordering is unchanged.
//   * STRINGS lists function symbol names in function order first (unchanged),
//     then global symbol names in global declaration order (unchanged), then,
//     for each representable named type in Program order of complete
//     definitions, the type's (fully qualified) name followed by its field
//     names (struct) or enum member names (enum), deduplicated. Incomplete and
//     unrepresentable named types contribute no strings. String index 0 may be
//     a real name. The hidden init function contributes no string.
//   * Zero/Const global initializer constants are interned in global
//     declaration order before any function-body constant (unchanged).
//     Constants first needed by the hidden init function (runtime initializer
//     expressions, aggregate zeroing, function/pointer zero values) are interned
//     when that hidden function is lowered, after the user function bodies, in
//     deterministic lowering order.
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
//   UNREACHABLE  no operands; type_ref 0. Two meanings: it terminates a
//                structurally unreachable block (see the if rules below), or
//                it is the runtime trap closing a non-void function whose body
//                can fall through to its implicit end.  The latter is a
//                reachable UNREACHABLE that is not immediately preceded by
//                EXIT; D37 and AOT lower it to E_RUNTIME_NO_RETURN.  D17 has
//                no dedicated trap opcode, so the terminator is reused.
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
//     fallthrough rules apply (void RET; int main implicit zero + RET; other
//     non-void functions, including reference-returning ones, emit the scope
//     destructors and a reachable UNREACHABLE trap that raises
//     E_RUNTIME_NO_RETURN when execution reaches it). A block that has no
//     terminator because it was created unreachable gets UNREACHABLE. This
//     pass never emits a block without a terminator.
//
// Locals are allocated slots in declaration order. Hidden temporaries count as
// local slots and have no name entries: the switch dispatch temp, rvalue-
// reference argument temporaries, the ternary result temp, short-circuit
// logical result temps, compound-assignment rhs/address temps and
// increment/decrement address/old-value temps. Their slots are allocated
// deterministically in lowering order. Scopes follow the checker: a for-init
// local lives in the for statement's scope, and a switch shares one lexical
// scope across all of its case labels.
//
// Ternary, short-circuit `&&`/`||` and `exit` extend the CFG rules above:
//   * ternary: the condition is evaluated in the current block and COND_BR
//     branches to then/else; each branch stores its converted value into the
//     same hidden temp and branches to a join block, which loads that temp.
//     The stack is empty across these edges.
//   * `&&`/`||`: a hidden bool temp is initialized with the lhs; COND_BR
//     branches either to the rhs block (then unconditionally to the join) or
//     directly to the join. The join loads the temp. The rhs is never lowered
//     into the current block, so its side effects are short-circuited.
//   * exit: the integer expression is evaluated in the current block, EXIT is
//     emitted, and the block is closed with UNREACHABLE (the frozen D17
//     terminator set does not include the EXIT pseudo opcode). Following
//     statements on that path are ignored.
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
//                Pointer type whose base_type_id is the local's type (which may
//                be a fixed array or a pointer type). Address-of (`&x`) uses
//                this instruction for the root of an address chain.
//   ADDR_GLOBAL  has one SymbolId operand naming a Global symbol; pushes the
//                global's address. type_ref is a Pointer type whose
//                base_type_id is the global's declared type (which may be a
//                fixed array or a pointer type).
//   ADDR_FIELD   has one Immediate operand, the field index in declaration
//                order. It pops a base address and pushes the field address;
//                type_ref is a Pointer type whose base_type_id is the field
//                type (which may be a fixed array). The base address is a
//                struct address (ADDR_LOCAL/ADDR_GLOBAL/ADDR_FIELD/ADDR_ELEM)
//                or, for `p->field`, the pointer value itself. Nested fields
//                are ADDR_FIELD chains over the same base.
//   ADDR_ELEM    has no operands. Stack [base_address, index]; it pops the
//                index first and then the base address, and pushes a pointer to
//                the element. type_ref is a Pointer type whose base_type_id is
//                the element type. The base address may be a fixed-array
//                address produced by ADDR_LOCAL/ADDR_GLOBAL/ADDR_FIELD/ADDR_ELEM
//                or a pointer value (8 bytes) for `p[i]`; both use the same
//                [base, index] shape with the pointer/address value as the base.
//                The index is the checker-resolved integer expression, pushed
//                after the base. This pass never wraps ADDR_ELEM in a bounds
//                check (runtime/JIT responsibility) and never emits pointer
//                arithmetic. For constant element paths (zeroing and
//                initializer lists) the index is a CONST of Integer type.
//                ADDR_ELEM chains with ADDR_FIELD for nested paths such as
//                arr[i].field, p[i].field and p->arr[i].field.
//   LOAD         pops an address and pushes the value at that address or field/
//                element path; type_ref is the loaded field/aggregate type.
//                Struct and nominal-array reads/copies load the whole aggregate
//                with its type; array element reads load one element with the
//                element type; a pointer dereference (`*p`) and pointer
//                member/index read use the same LOAD with the pointee's type.
//                A whole plain-array value is never loaded.
//   STORE        pops address then value, stack [value, address]; type_ref 0.
//                Struct/nominal-array copies and assignments use the same
//                [value, address] order and store the aggregate with STORE.
//                Array element writes store one element (address chain ends at
//                ADDR_ELEM); pointer dereference/member/index writes use the
//                same STORE with the address chain ending at the pointer
//                value. Whole plain-array values are never stored.
//   POP          discards the top stack value; type_ref 0.
//   CAST         pops one value, converts it to type_ref and pushes it. This
//                pass emits CAST for implicit scalar conversions that the
//                checker already allowed (including enum-to-int promotion and
//                conversions used while building a switch dispatch comparison)
//                and for every explicit cast expression over supported
//                scalar/enum/nominal-scalar/pointer/function/base-pointer
//                nominal types. Pointer casts are no-op 8-byte value
//                conversions: the bits are unchanged and only the target
//                pointer type record differs. A function value cast is valid
//                only between the same function type and is the same no-op
//                8-byte conversion to the Function record. `*fp` for a
//                function pointer also emits this no-op CAST (Pointer(Function)
//                -> Function), and so do function-pointer <-> void* casts and
//                base-pointer (Callback) <-> its underlying pointer-to-function
//                casts. A null pointer constant does not need a CAST because it
//                is already emitted with the target pointer type. Structs and
//                arrays cannot be cast; no pointer <-> non-pointer cast is
//                emitted other than nullptr -> pointer (a null constant) and
//                the explicit pointer casts the checker permits.
//   binary       pops rhs then lhs; type_ref is the result type (comparisons
//                produce bool). Both operands are converted to the operation's
//                common type first. Enum operands are promoted to int by the
//                checker's rules.
//   unary NEG/NOT/LNOT
//                pop one value; type_ref is the result type.
//   CALL         has one SymbolId operand (no argc operand; the callee's
//                signature lives in Symbols). Arguments are pushed left to
//                right, then CALL is emitted. A non-void return is pushed;
//                type_ref is the return type, or 0 for a void return. For a
//                function returning an lvalue reference the type_ref is the
//                Reference record and the pushed value is the target address;
//                for a function returning an rvalue reference the type_ref is
//                the target value type and the pushed value is the target
//                value (the Function signature still records RvalueReference).
//   CALL_INDIRECT
//                stack form: the function value/pointer is evaluated first,
//                then the arguments left to right, then CALL_INDIRECT is
//                emitted with one Immediate operand = argc (the number of
//                arguments/parameters). There is no SymbolId operand: this is
//                the existing stack-IR convention (the callee is a stack
//                value, not a function symbol). type_ref is the return type,
//                or 0 for a void return; an lvalue-reference return uses the
//                Reference record (the pushed value is the target address) and
//                an rvalue-reference return uses the target value type, exactly
//                like CALL. CALL_INDIRECT consumes the function value and the
//                arguments and pushes the result. Function values require the
//                full argument list; defaults are never applied.
//   LOAD_FUNC    (D17 Opcode::LoadFunc = 0x3E) has one SymbolId operand naming
//                the function symbol and pushes the 8-byte function/code
//                address. type_ref is the Function record when the function
//                name is used as a value (`f`), or the Pointer(Function) record
//                for `&f`; the pushed bits are the same in both forms. Direct
//                named calls still use CALL; LoadFunc is emitted only when a
//                function name is used as a value or address. Host functions
//                and declarations without a body never produce LoadFunc.
//   RET          pops the return value when the function is non-void (no value
//                for void); type_ref is the return type, or 0 for void. An
//                rvalue-reference return uses the target value type, not the
//                RvalueReference signature record.
//   BR/COND_BR   branch to block ids as described above; the stack is empty
//                across block boundaries.
//   UNREACHABLE  no stack effect; terminates an unreachable block.
//
// Struct values are read and written exclusively through address chains:
// ADDR_LOCAL / ADDR_GLOBAL for the root object, then ADDR_FIELD for each
// field and ADDR_ELEM for each array element step, followed by LOAD or STORE.
// This pass never uses FIELD, EXTRACT or MAKE_RECORD for structs.
//
// A struct local with no initializer is zeroed recursively: every leaf field
// is stored in declaration order with a zero constant of that field's type (a
// pointer leaf gets a null pointer constant), and nested structs and array
// fields are traversed recursively. Struct local
// initializer lists are evaluated in field declaration order; missing fields
// are zeroed, nested initializer lists recurse, and a struct-typed field may
// also be copied from a struct expression. A struct field of array type is
// initialized from a nested initializer list or `null` (zero), never from a
// whole array expression. Struct globals with a nonzero initializer or a
// struct copy are initialized by the hidden module init function (the
// initializer is materialized in a hidden temp and the whole aggregate is then
// stored into the global); all-zero struct initializers stay Zero.
//
// Array locals are zeroed with one ADDR_ELEM + zero-constant + STORE sequence
// per element (recursively for struct elements and nested array fields; a
// pointer element gets a null pointer constant and a function-value leaf the
// empty function value). An array initializer list zeroes every element first
// and then stores the provided elements in source order. Array globals use the
// same hidden module init function for non-zero initializer lists (the list is
// materialized in a hidden aggregate temp and then stored whole); all-zero
// array initializers stay Zero. To address element j of an array rooted at an
// address chain, this pass pushes the base address, pushes the index
// expression, and emits ADDR_ELEM; the resulting element address feeds LOAD or
// STORE.
//
// Structs use a by-value ABI: a struct parameter or return is part of the
// Function type and Symbol signature, parameters are copied into local slots
// with ARG + ADDR_LOCAL + STORE, struct arguments are pushed as aggregate
// values, CALL/CALL_INDIRECT carry the struct return type, and RET returns the
// aggregate value. No 8-byte-per-value convention is applied to structs. A
// member/index chain on a returned temporary materializes the returned value
// into a hidden local temp and addresses into that temp; the call is evaluated
// exactly once and the temp's address never escapes. Nominal arrays use the
// same aggregate value ABI: a nominal-array parameter/return is a Function type
// item, arguments are pushed as aggregate values (ARG + ADDR_LOCAL + STORE),
// CALL/CALL_INDIRECT carry the nominal-array return type, and RET returns the
// aggregate value. Nominal structs keep their non-ABI value-only
// representation. Plain arrays still have no ABI: whole plain arrays are never
// values, only element addresses are manipulated. Pointer values are 8-byte
// scalar-like ABI values:
// they may be function parameters, returns and call arguments and use the
// existing ARG/CALL/RET/LOCAL/GLOBAL paths (a pointer to an array is still a
// pointer value, not an array ABI). Function values are also 8-byte scalar-like
// ABI values: they may be locals, parameters, returns, struct fields and
// arguments, use the existing scalar ARG/CALL/RET/LOCAL/GLOBAL/LOAD/STORE
// paths, and are copied through LOAD/STORE (an uninitialized/zero function
// value is Constant::Null typed as its Function record). A function pointer is
// a pointer to a Function record with the same 8-byte ABI. A function name
// used as a value/address uses LoadFunc; function-value calls use
// CALL_INDIRECT. Address-of pushes the address of the addressed object (or the
// stored function address for a function-typed lvalue); `ADDR_ELEM`/`ADDR_FIELD`
// consume pointer values as their base for pointer indexing/member access as
// described above.
//
// Lvalue references
// -----------------
// A `T&` parameter or return is part of the Function type and the Symbol
// signature: TYPES contains a Reference record (base_type_id = the target type)
// and ARG/CALL/RET use that Reference type. The ABI is an 8-byte address, not a
// copy of T: the caller passes the address of the lvalue argument (the checker
// has already verified the binding), and the callee's parameter binding stores
// that address. A call to a reference-returning function produces the target
// address; a value context LOADs the target, while an lvalue context consumes
// the address directly. A reference-returning call in a discarded expression
// statement discards the produced address with POP (no target LOAD is needed).
// A reference local's internal slot is a
// Pointer(target) binding and it is never zero-initialized; it requires an
// lvalue initializer. Reading a reference name emits LOCAL(pointer target) +
// LOAD(target); the lvalue address of a reference name is the stored target
// address, so `&r` yields that address and assignment through `r` writes the
// target. `T&` may target a scalar, enum, nominal-scalar, struct, fixed array
// or pointer type. A reference to a nominal array reads the whole aggregate
// value through its binding address; a reference to a plain array remains
// usable only through indexing, member access, address-of, assignment or
// argument/return positions (loading the whole plain array is rejected).
// References to void/function/reference, nominal-composite targets, reference
// globals/fields/arrays, pointer-to-reference, reference casts and
// reference-parameter defaults are not representable.
//
// Rvalue references
// -----------------
// D17/M0 convention: an rvalue-reference type `T&&` is kept as part of the
// Function type and Symbol signature (TYPES contains an RvalueReference record
// with base_type_id = the target type and the constness carried by the target
// record), and it is deliberately distinct from the lvalue Reference record.
// The representation of a value at run time is different, because M0 has no
// persistent temporary object model:
//   * rvalue-reference parameters: the caller evaluates the rvalue argument as
//     a value of the target type and materializes it in a hidden local
//     temporary in the caller. The hidden temporary is a real local slot
//     (local_count includes it; it has no user-visible name and its slot is
//     allocated deterministically at the call site) and the call passes that
//     temporary's address. The callee's parameter binding copies the incoming
//     address into an internal Pointer(target) binding exactly like a `T&`
//     parameter: reads and writes through the parameter affect only the
//     temporary, which is a copy and never the caller's original object.
//     Const rvalue-reference parameters are supported; constness is carried
//     by the target type and enforced by the checker/lowerer. Rvalue
//     parameters are never defaulted (the checker rejects defaults; the
//     lowerer keeps its own explicit guard). Multiple rvalue arguments are
//     evaluated left to right and each gets its own hidden temporary; nested
//     and recursive calls, checker-selected overloads and rvalue-returning
//     calls passed as rvalue arguments all use this path;
//   * rvalue-reference returns: M0 returns an rvalue by value. The return
//     expression is lowered to a value of the target type (not an address),
//     RET uses the target value type, and a caller CALL produces the target
//     value. The Function type and Symbol signature still record the
//     RvalueReference return type. No return temporary and no global is
//     created; the value simply travels on the stack. A call to an
//     rvalue-reference-returning function is therefore a value, never an
//     lvalue/address: `value() = v`, `&value()` and member/index chains that
//     would require the call itself to be an lvalue are rejected (where the
//     checker permits them at all); a call returning an lvalue reference keeps
//     the existing address-producing behavior.
//   * The target of an rvalue reference is limited to a supported scalar,
//     enum, nominal-scalar, pointer, true struct or nominal-array type. A
//     struct/nominal-array target uses the existing aggregate value path: the
//     caller materializes the aggregate into the hidden local temp (aggregate
//     STORE), the callee reads members through the bound reference address, and
//     an rvalue-reference return sends the aggregate value through RET/CALL.
//     Plain array, nominal-composite, function, reference and void targets are
//     rejected with E_LOWER_UNSUPPORTED even for hand-built Programs.
//     (Nominal-struct targets are not checker-reachable; a hand-built Program
//     still cannot represent them because nominal
//     composites have no aggregate value ABI.)
// Rvalue references are not accepted for locals, globals, struct fields,
// array elements or `auto&&`; those positions are rejected explicitly. Rvalue
// reference casts and rvalue-reference-parameter defaults remain rejected.
//
// Parameters are copied into local slots at entry with ARG + ADDR_LOCAL +
// STORE, so parameters are assignable locals. For a `T&` parameter the ARG
// value is the address and the binding slot is a Pointer(target) slot: the
// prologue stores that address into the binding (ADDR_LOCAL of
// Pointer(Pointer(target)) + STORE). Local slots start at 0 and
// parameters occupy slots 0..parameter_count-1. local_count includes the
// parameter copies, every reachable local, hidden switch temps and hidden
// rvalue-reference argument temporaries. An
// assignment evaluates the RHS first, then ADDR_LOCAL (local target),
// ADDR_GLOBAL (global target) or an address chain (field/element/pointer
// dereference/pointer member target) for the left-hand side, then STORE (D05
// F62). Simple local/global/plain-struct-field assignment used as an expression
// stores and then reloads the target with LOCAL or GLOBAL; an aggregate
// assignment reloads it with ADDR_LOCAL/ADDR_GLOBAL + LOAD using the aggregate
// type. Assignments whose address chain contains an index, pointer dereference,
// pointer member or reference-returning call are supported only as statements
// (including array element assignment and `get(x) = v;`): the chain (including
// any index/pointer/call expression) is evaluated once and no result value is
// produced. POP is emitted only when a non-void expression statement's value
// has to be discarded (this includes for step expressions), except for the
// statement-form index/dereference/member/call assignment, which produces no
// value. A reference-name assignment is a simple assignment: it stores through
// the binding address and reloads the target for its expression value.
//
// Opaque never-completed types (M4)
// --------------------------------
// A named type that was forward-declared but never completed is accepted by
// the checker as a pointer/reference target only. The lowerer represents each
// such target as a canonical opaque D17 record:
//   TypeRecord{ kind = TypeKind::Nominal, base_type_id = 0,
//               name_ref = <qualified declared name>,
//               flags = kTypeFlagConst for a const-qualified use,
//               items = empty }.
// It has no layout and no value ABI: D37 layout/verifier/VM/JIT/AOT resolve it
// to a non-value "opaque" marker, and using it by value (LOAD/STORE through a
// pointer to it, a field/element of it, a by-value parameter/return, a global
// or sizeof) is rejected. Pointers and references to it remain ordinary 8-byte
// handles; their pointee identity is the opaque record. The declared kind
// (struct/class/enum/type) is intentionally dropped because all four have
// identical opaque semantics and `type T;` has no underlying type.
// Never-completed named types are interned lazily, only when used as a
// pointer/reference target, and
// are not added to the named-type dependency order. Rvalue-reference
// parameters with opaque targets lower as addresses; an rvalue-reference
// *return* to an opaque target is rejected with E_LOWER_UNSUPPORTED because
// M0 represents rvalue-reference returns as value returns and the target has no
// layout (lvalue-reference returns lower as 8-byte addresses).
//
// Types, symbols and constants
// ----------------------------
// TYPES is built with local type IDs starting at 1 (0 is reserved as
// no-type/none). Type records are interned deterministically in this order:
//   1. the scalar/void types used by function signatures, in function order
//      (return type first, then parameters, in declaration order); enum,
//      nominal-scalar, pointer, function and Reference signature types are
//      filled in after step 2 because they can need named type records (a
//      Reference type may target a named type or array, and a function type
//      may mention named types);
//   2. named type records, for complete definitions in Program order, with
//      dependencies interned first (a struct's field types, including array,
//      pointer and function-value types, and a nominal's base type precede the
//      container record); scalar types first needed by those records are
//      interned when needed. A Function record needed by a function-valued
//      field is interned here (deduplicated by its signature); a Pointer(Function)
//      function-pointer record is interned here as well. Forward declarations
//      use the complete definition; never-completed named types are interned
//      lazily only when used as a pointer/reference target (canonical opaque
//      Nominal record with base_type_id 0), and unrepresentable named types are
//      skipped unless used. A complete named type may be reached recursively
//      while its record is being built through a dependency cycle that is broken
//      by a pointer somewhere in the cycle. In that case a placeholder record is
//      inserted before its dependencies and filled in place when the record is
//      complete (so the pointer can refer to it by local type id). This is the
//      only ordering exception and is limited to cycles that a pointer or an
//      8-byte function-value field breaks;
//   3. one Function type per user function signature, in function order. The
//      Function record has a Return item followed by Parameter items in
//      declaration order; all TypeItem flags and default metadata are zero.
//      Parameter names are not recorded (name_ref is 0) in this pass. A
//      function-value type with the same signature reaches the same
//      deduplicated Function record, and the record is also the Symbol's
//      signature_ref;
//   4. the types of global variables, in global declaration order (a
//      function-value/function-pointer global may intern its Function and
//      Pointer(Function) records here);
//   5. during body lowering, any additional type first needed by a local,
//      expression or control-flow comparison, Array types, and Pointer types
//      for ADDR_LOCAL/ADDR_GLOBAL/ADDR_FIELD/ADDR_ELEM or for declared pointer
//      values. An Array record is interned after its element type;
//      Pointer(element) and Pointer(array) are interned on first use and are
//      deduplicated deterministically by their base type id plus the pointer
//      node's own const flag. Reference(target) and RvalueReference(target)
//      records are interned when a reference signature type is resolved (or
//      for any other reference metadata); the target record is interned first.
//      Reference locals do not intern a Reference record: their internal slot
//      is a Pointer(target) record. Rvalue-reference function parameters and
//      returns do intern an RvalueReference record for the Function signature;
//      their run-time representation is the same Pointer(target) address
//      binding (parameters) or the target value (returns) described above.
// Named records:
//   * D17 named pointee const: a const-qualified Struct/Enum/Nominal target
//     interns a separate TypeRecord with the same kind/name/items and
//     kTypeFlagConst set. The non-const record keeps its historical id and is
//     still interned eagerly for every named type; the const variant is created
//     lazily on first use (in a ":c" key namespace). Programs that never mention
//     a const named target therefore keep byte-identical TYPES tables and ids.
//     Recursive const references (`struct Node { const Node* next; }`) use an
//     independent placeholder for the const variant, so both records end up
//     sharing one Pointer(const Node) field type. This makes `const S*`,
//     `const S&`, `const S&&` and the corresponding function signatures /
//     overloads IR-distinct from their non-const counterparts.
//   * Struct: kind Struct, name_ref -> fully qualified name, base_type_id 0,
//     flags 0 (non-const) or kTypeFlagConst (const variant), Field items in
//     declaration order. Each Field item has name_ref -> field name, type_id ->
//     the field's type, flags 0 and visibility 0.
//   * Enum: kind Enum, name_ref -> fully qualified name, base_type_id -> the
//     signed int type, flags 0 or kTypeFlagConst, EnumValue items in
//     declaration order. Each EnumValue item has name_ref -> member name and
//     value_bits = the member's value as a two's-complement u64.
//   * Nominal: kind Nominal, name_ref -> fully qualified name, base_type_id ->
//     the underlying scalar/enum/nominal-scalar/struct/pointer/fixed-array type
//     (or the underlying named type for a nominal chain); a nominal over a
//     pointer keeps the Pointer record (including Pointer(Function) for the
//     Callback-style nominal), and a nominal over a fixed array keeps the Array
//     record. flags 0 or kTypeFlagConst, no items.
//   * Function: kind Function, name_ref 0, base_type_id 0, flags 0, a Return
//     item followed by Parameter items in declaration order (the same item
//     shape as a symbol signature). Function value TypeRecords are 8-byte value
//     types; Pointer(Function) is the function-pointer type. Records are
//     deduplicated by their return/parameter type ids and shared between
//     signatures and function values.
//   * Array: kind Array, base_type_id -> the element type, array_bounds ->
//     {size} (one dimension outer-to-inner), name_ref 0, no items, flags
//     kTypeFlagConst when the array type node itself is const. Const on the
//     element type is carried by the element's own type record. Array elements
//     may be pointers, including function pointers, and base-pointer nominals;
//     arrays of function values and arrays of arrays cannot occur in this pass.
//   * Pointer: kind Pointer, base_type_id -> the pointee type (which may be a
//     scalar, enum, nominal-scalar, struct, pointer, void, base-pointer
//     nominal, function or fixed array record), name_ref 0, no items, flags 0 or
//     kTypeFlagConst when the pointer node itself is const. A Pointer whose
//     base is a Function record is a function pointer. Const on the pointee is
//     carried by the pointee's own type record (for example `const int*` has a
//     Pointer whose base_type_id names the const Int record, and `const S*`
//     names the const Struct S record). A pointer record's own const flag is
//     not part of its value type (object constness), matching the checker's
//     same_type rule.
//   * Reference: kind Reference, base_type_id -> the target type (scalar, enum,
//     nominal-scalar, struct, fixed array or pointer record), name_ref 0, no
//     items, flags 0 or kTypeFlagConst for the reference node's own const
//     (normally clear). Const applies to the node it directly prefixes, so
//     `const int&` is Reference(base = const Int) with the Reference flags
//     clear, matching the D17 format convention; the target's constness is
//     carried by the target record. Named targets now have a const variant
//     record, so `const S&` and `S&` are distinct Reference records.
//   * RvalueReference: kind RvalueReference, base_type_id -> the target type
//     (scalar, enum, nominal-scalar, pointer or struct record), name_ref 0, no
//     items, flags 0 or kTypeFlagConst for the node's own const (normally
//     clear). Const applies to the node it directly prefixes, so
//     `const int&&` is RvalueReference(base = const Int) with the node flags
//     clear, and `const S&&` uses the const Struct S target record; the target
//     record carries the target's constness. Like Reference, an
//     RvalueReference record is emitted only for function signatures (and any
//     other reference metadata); it is never used as the type of an ordinary
//     local slot or a value-producing CALL/RET. The record is interned
//     separately from Reference so `T&` and `T&&` function types never
//     collide.
// Named records carry flags 0 for the non-const variant and kTypeFlagConst for
// the const variant. Scalar records carry the const and unsigned flags of the
// resolved checker types; the Void record has no flags.
// No canonical TypeId bytes are used for local IR references.
//
// CONST contains the Zero/Const global initializer constants first (in global
// declaration order), then literals, enum constants, zero initializers and
// function-value zero values from function bodies, then the constants first
// needed by the hidden global-init function (runtime initializers, aggregate
// zeroing, function/pointer zeros), deduplicated and numbered from 0 in
// first-use order. Signed integer/bool/char constants, including enum constants
// and integral nominal-scalar zero values, are I64, unsigned integer constants
// are U64, float/double constants are F64 and pointer zero values (nullptr and
// zeroed pointer locals/fields/elements), empty function values and
// base-pointer nominal zeros are Null constants (Constant::Null) typed as the
// pointer/Function/nominal. Function values are 8-byte code addresses in
// LoadFunc-generated values; their zero/default value is Constant::Null typed
// as the Function record. No string, bytes or type-ref constants are produced.
// type_ref points at the constant's type (an enum, nominal, pointer or Function
// type where applicable). A zero-initialized global uses GlobalInitKind::Zero
// and no constant; an explicitly initialized global uses
// GlobalInitKind::Const with a constant typed as the global. Zero
// initialization of a scalar/enum/nominal-scalar local uses a zero constant of
// the local's type; a pointer local uses a Constant::Null typed as the pointer;
// a function-value local uses a Constant::Null typed as the Function record;
// a base-pointer nominal local uses a Constant::Null typed as the nominal;
// zeroing an array local/field uses a zero constant per element of the element
// type (a null pointer constant for pointer elements, the empty function value
// for function-value leaves, a null nominal pointer for base-pointer nominal
// leaves) and a CONST Integer index for each element path. A switch case
// constant is produced in the case label's resolved type and converted to the
// comparison type when needed.
//
// `sizeof` produces a constant of the checker-resolved sizeof type (unsigned
// long in M0) and never a runtime size computation. `null` in a scalar/enum/
// nominal-scalar context produces a zero constant of the target type; `null`
// in an aggregate-zero context produces no constant (the aggregate is zeroed
// field by field). A global initialized with `null` uses the same zero value
// (GlobalInitKind::Const for scalars/enums/nominal scalars, Zero for
// aggregates). Direct host calls add host function TypeTable records (Function
// kind, the same Return+Parameter item shape as program functions) and STRINGS
// entries for the host name and the provider string "host"; a host function
// used only as a direct call adds no SYMBOLS entry.
//
// Host function values (M0 surface): a checker-resolved host name used as a
// value (`int(int) f = print;`, `&print`, a host function passed as an argument
// or stored in a global/field/array) is lowered through a synthesized hidden
// wrapper function, one per distinct host, in first-use order. The scan runs
// before build_tables so wrapper function/symbol ids follow all user function
// ids and precede the hidden global-init function. Each wrapper has the host
// signature, name "$host$value$<host>" (a '$' cannot appear in a source
// identifier), a real Symbol (so LoadFunc takes its code address) and a body
// that is exactly a direct CALL_NATIVE to the host followed by RET. No new
// import kind, opcode or ABI is introduced: the wrapper's own body internals
// the host import at the normal first-call point for host imports, and
// indirect calls take the ordinary CALL_INDIRECT path. Programs that never use
// a host function as a value gain no wrapper, function id, symbol or import.
//
// This pass never emits NOP, FIELD, ELEM, EXTRACT, MAKE_RECORD, LAND/LOR,
// SWITCH, exception ops or TYPEID. The only D17 opcodes it emits are:
// CONST, ARG, LOCAL, GLOBAL, LOAD, STORE, ADDR_LOCAL, ADDR_GLOBAL, ADDR_FIELD,
// ADDR_ELEM, ADD, SUB, MUL, DIV, MOD, NEG, AND, OR, XOR, NOT, SHL, SHR, EQ, NE,
// LT, LE, GT, GE, LNOT, CAST, CALL, CALL_INDIRECT, CALL_NATIVE, LOAD_FUNC,
// RET, BR, COND_BR, UNREACHABLE, the D05-permitted pseudo opcode POP (0x3C) and
// the D17 pseudo extension EXIT (0x3D). LOAD_FUNC is the D17 extension
// Opcode::LoadFunc = 0x3E with one SymbolId operand; CALL_INDIRECT is the
// existing 0x25 opcode with one Immediate argc operand. EXIT pops one integer
// exit code, has type_ref 0 and no operands,
// and terminates the current path; because the static terminator set is frozen
// to RET/BR/COND_BR/SWITCH/UNREACHABLE/THROW, the block is always closed with
// UNREACHABLE immediately after EXIT. CALL_NATIVE has one ImportId operand and
// type_ref equal to the host return type (0 for void); arguments are pushed
// left to right exactly like CALL. IMPORTS records are:
//   import_id: 1, 2, ... in first direct-call order during function lowering;
//   name_ref: the host function name string;
//   provider_ref: the string "host";
//   kind: 0 (D17 leaves Import.kind unspecified; this pass reserves 0 for an
//     ordinary host/native function import);
//   signature_ref: the TypeTable id of a Function record for the host
//     signature (Return item followed by Parameter items);
//   flags: 0.
// Host function TypeTable records and the host-name/provider strings are
// interned when the first direct call is lowered (after the types/strings
// already produced by functions, globals and named types). Only called host
// functions contribute records; a Program with no host calls keeps IMPORTS
// empty and its previous type/string tables unchanged.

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
