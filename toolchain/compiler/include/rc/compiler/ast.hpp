#pragma once

#include "rc/common/diagnostic.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace rc {

struct FunctionDecl;
using FunctionDeclPtr = std::shared_ptr<FunctionDecl>;
struct Expr;
using ExprPtr = std::shared_ptr<Expr>;

enum class TypeKind {
    Void,
    Bool,
    Char,
    Short,
    Int,
    Long,
    Float,
    Double,
    Pointer,
    Reference,
    Array,
    Struct,
    Enum,
    Class,
    Null,
    Named,
    Nominal,
    Auto,
    Function,
};

struct Type {
    TypeKind kind = TypeKind::Void;
    bool is_unsigned = false;
    bool is_const = false;
    bool is_complete = false;
    bool is_rvalue = false;
    int64_t array_size = -1;
    // RC-TYP-10: a non-literal array bound is parsed into this constant
    // expression and evaluated by the checker (resolve_type). Resolved array
    // types never carry it: array_size is the fixed result.
    ExprPtr array_bound;
    std::shared_ptr<Type> element;
    // Function types only: element is the return type, params are the parameter types.
    std::vector<std::shared_ptr<Type>> params;
    std::string name;
};

using TypePtr = std::shared_ptr<Type>;

inline TypePtr makeScalar(TypeKind kind, bool is_unsigned = false) {
    auto type = std::make_shared<Type>();
    type->kind = kind;
    type->is_unsigned = is_unsigned;
    type->is_complete = kind != TypeKind::Void;
    return type;
}

inline TypePtr makePointer(TypePtr element) {
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Pointer;
    type->element = std::move(element);
    type->is_complete = true;
    return type;
}

inline TypePtr makeReference(TypePtr element, bool is_rvalue) {
    if (element && element->kind == TypeKind::Reference) {
        auto type = std::make_shared<Type>();
        type->kind = TypeKind::Reference;
        type->element = element->element;
        type->is_rvalue = element->is_rvalue && is_rvalue;
        type->is_complete = element->element && element->element->is_complete;
        return type;
    }
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Reference;
    type->element = std::move(element);
    type->is_rvalue = is_rvalue;
    type->is_complete = type->element && type->element->is_complete;
    return type;
}

inline TypePtr makeArray(TypePtr element, int64_t size) {
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Array;
    type->element = std::move(element);
    type->array_size = size;
    type->is_complete = size >= 0;
    return type;
}

inline TypePtr makeStructType(const std::string& name) {
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Struct;
    type->name = name;
    type->is_complete = false;
    return type;
}

inline TypePtr makeEnumType(const std::string& name) {
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Enum;
    type->name = name;
    type->is_complete = true;
    return type;
}

inline TypePtr makeClassType(const std::string& name) {
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Class;
    type->name = name;
    type->is_complete = true;
    return type;
}

inline TypePtr makeNullType() {
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Null;
    type->is_complete = false;
    return type;
}

inline TypePtr makeNamedType(const std::string& name) {
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Named;
    type->name = name;
    type->is_complete = false;
    return type;
}

inline TypePtr makeNominalType(const std::string& name, TypePtr underlying, bool complete) {
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Nominal;
    type->name = name;
    type->element = std::move(underlying);
    type->is_complete = complete;
    return type;
}

inline TypePtr makeAutoType() {
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Auto;
    type->is_complete = false;
    return type;
}

inline TypePtr makeFunctionType(TypePtr result, std::vector<TypePtr> params) {
    auto type = std::make_shared<Type>();
    type->kind = TypeKind::Function;
    type->element = std::move(result);
    type->params = std::move(params);
    type->is_complete = true;
    return type;
}

struct HostFunction {
    std::string name;
    TypePtr return_type;
    std::vector<TypePtr> param_types;
};

using HostTable = std::vector<HostFunction>;

inline HostTable defaultHostTable() {
    HostTable table;
    table.push_back(HostFunction{
        "print",
        makeScalar(TypeKind::Int),
        {makeScalar(TypeKind::Int)},
    });
    return table;
}

enum class ExprKind {
    IntLiteral,
    FloatLiteral,
    BoolLiteral,
    CharLiteral,
    // M1E: a double-quoted string literal, concatenated with adjacent string
    // literals. Its checker type is const char[N] where N is the decoded byte
    // count plus the terminating NUL; string_value holds those bytes (embedded
    // NUL included). The literal is a static, read-only array lvalue.
    StringLiteral,
    NullLiteral,
    Name,
    Unary,
    Binary,
    Assign,
    Ternary,
    Call,
    Index,
    Member,
    Cast,
    Sizeof,
    // RC-TYP-10: countof(expr|type) and alignof(type|expr) are compile-time
    // unsigned long constants for the currently implemented (fixed) forms.
    // The operand is held exactly like Sizeof: target_type for a type operand,
    // lhs for an expression operand; it is never evaluated.
    Countof,
    Alignof,
    IncDec,
    This,
    InitList,
    // M1D-B2a: heap object allocation `new Class(args)` / `new Class` and
    // `delete pointer`. M1D-B2b extends new to non-class objects and `new T[n]`.
    // A new expression reuses target_type (the allocated object/element type),
    // args/arg_present (constructor arguments) and callee (the checker-selected
    // constructor; null for the implicit default-construction path). For an
    // array new, is_array_new is true and array_count holds the element-count
    // expression. A delete expression stores its pointer operand in lhs and
    // has type void.
    New,
    Delete,
};

struct Expr;

// M1D-B3 aggregate initializer designator (`{ .field = value }` /
// `{ [index] = value }`). One entry is stored per initializer-list element,
// aligned with Expr::args. The checker fills target_index (the field/element
// index selected by positional progression or the explicit designator) and,
// for an index designator, index_value after constant evaluation.
struct InitDesignator {
    enum class Kind { Positional, Field, Index };
    Kind kind = Kind::Positional;
    std::string field;
    std::shared_ptr<Expr> index;
    int64_t index_value = 0;
    bool index_resolved = false;
    int64_t target_index = -1;
    SourceLocation location;
};

// RC-DEC-08: `using` declarations. Two surface forms share one node:
//   using <name> <type>;   is_alias_form = true, target_type set
//   using <qualified>;     is_alias_form = false, target_name set
// `name` is the declared alias name (qualified for namespace scope, plain for
// block/class scope).
struct UsingDecl {
    bool is_alias_form = false;
    std::string name;
    TypePtr target_type;
    std::string target_name;
    std::string namespace_prefix;
    SourceLocation location;
    // Set once the checker has processed this declaration in its scope.
    bool checked = false;
};

using UsingDeclPtr = std::shared_ptr<UsingDecl>;

// RC-DEC-08 signature part of an `alias` declaration. The signature is only
// parameter types plus the optional method `const`; return types and calling
// conventions are not part of it. C-style trailing `...` is staged (the
// parser rejects it explicitly).
struct AliasSignature {
    std::vector<TypePtr> params;
    bool is_const = false;
};

struct AliasDecl {
    std::string name;
    std::string target;
    bool has_signature = false;
    AliasSignature signature;
    std::string namespace_prefix;
    SourceLocation location;
    // Set once the checker has processed this declaration in its scope.
    bool checked = false;
};

using AliasDeclPtr = std::shared_ptr<AliasDecl>;

struct Expr {
    ExprKind kind = ExprKind::IntLiteral;
    SourceLocation location;
    TypePtr type;

    int64_t int_value = 0;
    double float_value = 0.0;
    bool bool_value = false;
    bool is_unsigned_literal = false;
    bool is_float_literal = false;
    // `null` (true) is the ordinary zero value; `nullptr` (false) is the
    // pointer-only null literal.
    bool null_value = false;
    // Integer literal whose magnitude is 2^63 (9223372036854775808): it can
    // only be used directly after unary '-' for the long minimum, or as a
    // positive value with an unsigned long target.
    bool is_int64_min_magnitude = false;
    // Integer literal whose magnitude is above INT64_MAX (up to UINT64_MAX);
    // int_value holds the unsigned bit pattern. It is only representable when
    // the unique target is unsigned long.
    bool is_uint64_literal = false;
    // True for a unary '-' immediately followed by an integer literal token,
    // as opposed to `-(literal)`.  Only the direct spelling may obtain the
    // target integer's minimum value.
    bool direct_negative_literal = false;

    std::string name;
    std::string resolved_name;
    // StringLiteral only: decoded bytes (escapes resolved, UTF-8 encoded,
    // embedded NUL included, no implicit terminator).
    std::string string_value;
    std::string op;
    bool arrow = false;
    bool prefix = false;

    std::shared_ptr<Expr> lhs;
    std::shared_ptr<Expr> rhs;
    std::shared_ptr<Expr> third;
    std::vector<std::shared_ptr<Expr>> args;
    // InitList only: one designator per element of args, in source order.
    std::vector<InitDesignator> designators;
    TypePtr target_type;
    // M1D-B2b: `new T[n]` stores its element-count expression here and marks
    // is_array_new; the element type is target_type.
    std::shared_ptr<Expr> array_count;
    bool is_array_new = false;
    FunctionDeclPtr callee;
    std::vector<unsigned char> arg_present;
    // Name expression that denotes a function (yields a function value or, under
    // unary '&', a function pointer) rather than a variable.
    bool function_ref = false;
    // Call expression that invokes a function value/pointer expression instead
    // of a directly named function.
    bool indirect_call = false;
    // RC-EXP-06 phase 2b: a checker-synthesized conversion-constructor
    // temporary. The call has no receiver: it constructs a fresh object of
    // `type` by invoking the selected constructor `callee` with `args`. The
    // interpreter and every lowering path materialize it as an ordinary
    // class temporary (destructor registered in the current scope).
    bool ctor_call = false;
    // M1A class support: a call of a member function. The receiver is the base
    // of the Member lhs, or the implicit `this` when implicit_this is set.
    bool method_call = false;
    bool implicit_this = false;

    // M1D-B2b: by-value class copy construction selected for an argument or
    // return expression. class_copy_checked is set once the checker has
    // validated the copy; class_copy_ctor is the user copy constructor selected
    // for the source (C(const C&)/C(C&)), or null for the implicit memberwise
    // copy. class_copy_source_const records the source constness used for the
    // implicit memberwise copy or move; only a const rvalue takes the copy path.
    bool class_copy_checked = false;
    FunctionDeclPtr class_copy_ctor;
    bool class_copy_source_const = false;
    // M1D-B2b move construction: the source is classified as a class rvalue
    // (a class-by-value call result, a synthesized class rvalue, or a return
    // statement value in an implicit-move context). A null class_copy_ctor
    // with class_copy_rvalue means the implicit memberwise move; const rvalue
    // sources stay on the copy path and therefore also record rvalue=true.
    bool class_copy_rvalue = false;
    // M1D-B2b: `new C(make())` implicitly move-constructs the heap object from
    // its single same-type class argument when the class declares no user move
    // constructor. The checker clears callee; the expression's args[0] is the
    // source.
    bool new_move_init = false;
    // M1D-B2b: class assignment. `class_assign_op` is the selected user
    // copy/move assignment operator (`operator=`) for a same-type class
    // source, or null for the default memberwise assignment. The source
    // classification is recorded like copy construction: `class_assign_rvalue`
    // marks an rvalue source (a non-const rvalue selects the default move
    // assignment when no user move assignment applies), and
    // `class_assign_source_const` records constness. A selected user operator
    // is a member taking one reference parameter; the assignment expression
    // evaluates to the receiver lvalue.
    FunctionDeclPtr class_assign_op;
    bool class_assign_rvalue = false;
    bool class_assign_source_const = false;
    bool class_assign_moving = false;

    // M1D-B2b: source classification for a struct copy/copy-assignment and for
    // a class-typed field value supplied to a struct initializer. The checker
    // records whether the source is an rvalue (a call result, an implicit
    // return-move local, a temporary) and whether it is const, so the AST
    // interpreter and every lowering path select the same nested class
    // copy/move constructors and assignment operators. `value_copy_source_checked`
    // distinguishes "source is a const lvalue" from "not analyzed yet".
    bool value_copy_source_checked = false;
    bool value_copy_source_const = false;
    bool value_copy_source_rvalue = false;
};

struct VariableDecl {
    TypePtr type;
    std::string name;
    ExprPtr init;
    bool is_const = false;
    std::string namespace_prefix;
    SourceLocation location;
    // M1A class-object local declarations:
    //   Counter c(1, 2);  -> has_ctor_init = true, ctor_args = {1, 2}
    //   Counter c;        -> has_ctor_init = false, ctor_args empty
    // The checker selects the constructor and stores it in constructor
    // (null means the implicit default constructor of a class without
    // user-declared constructors).
    std::vector<ExprPtr> ctor_args;
    std::vector<unsigned char> ctor_arg_present;
    bool has_ctor_init = false;
    FunctionDeclPtr constructor;
    // M1D-B2b class copy initialization (local, same-type class source):
    //   C b = a;      -> copy_init = true, copy_source = a
    //   C b(a);       -> copy_init = true, copy_source = a
    // A non-null constructor selects a user copy constructor C(const C&) /
    // C(C&) through the existing constructor overload rules. A null
    // constructor means the implicit memberwise copy (base fields, fields and
    // the hidden class id; no default constructor is run). Sources are class
    // lvalues, so const class objects and class-array elements are allowed.
    bool copy_init = false;
    ExprPtr copy_source;
    // M1D-B2b: the copy-initialization source is a class rvalue, so a null
    // constructor selects the implicit memberwise move instead of the copy.
    bool copy_rvalue = false;
    // Checker-computed constness of the copy-initialization source; an rvalue
    // source is not automatically const (a non-const rvalue takes the move
    // path while a const one stays on the copy path).
    bool copy_source_const = false;
};

using VariableDeclPtr = std::shared_ptr<VariableDecl>;

enum class StmtKind {
    Block,
    VarDecl,
    Expr,
    If,
    While,
    DoWhile,
    For,
    Switch,
    Break,
    Continue,
    Return,
    Exit,
    Empty,
    // RC-DEC-08: scope-local using/alias declarations are declaration-only
    // statements; they produce no code.
    Using,
    Alias,
};

struct SwitchCase {
    SourceLocation location;
    bool is_default = false;
    int64_t constant_value = 0;
    ExprPtr label;
    std::vector<std::shared_ptr<struct Stmt>> statements;
};

struct Stmt {
    StmtKind kind = StmtKind::Empty;
    SourceLocation location;

    std::vector<std::shared_ptr<Stmt>> statements;
    VariableDeclPtr var;
    ExprPtr expr;
    ExprPtr cond;
    ExprPtr step;
    std::shared_ptr<Stmt> init;
    std::shared_ptr<Stmt> then_branch;
    std::shared_ptr<Stmt> else_branch;
    std::shared_ptr<Stmt> body;
    std::vector<SwitchCase> cases;
    UsingDeclPtr using_decl;
    AliasDeclPtr alias_decl;
    // M1D-B2b: `return local;` where local is a non-parameter automatic class
    // object of the return type is an implicit-move context (the C++ return
    // rule; NRVO is not performed by RC, so the local is moved into the
    // return object).
    bool return_move = false;
};

using StmtPtr = std::shared_ptr<Stmt>;

struct Param {
    TypePtr type;
    std::string name;
    ExprPtr default_value;
    SourceLocation location;
};

enum class Access {
    Public,
    Protected,
    Private,
};

// Constructor member initializer: `field(expr)` (direct fields) or
// `Base(args...)` (M1C base-class construction).
struct MemberInit {
    std::string field;
    ExprPtr value;
    SourceLocation location;
    // M1C base-class initializer.
    bool is_base = false;
    std::vector<ExprPtr> args;
    std::vector<unsigned char> arg_present;
    // Checker-selected base constructor (null means the base's implicit
    // default construction path).
    FunctionDeclPtr constructor;
    // M1D-B2b: a class-field initializer `c(other)` whose field class declares
    // no user copy constructor denotes implicit memberwise copy construction
    // (constructor stays null; args[0] is the same-type class lvalue source).
    bool implicit_copy = false;
    // M1D-B2b: a class-field initializer `c(make())` whose field class
    // declares no user move constructor denotes implicit memberwise move
    // construction from a non-const class rvalue source.
    bool implicit_move = false;
    // Checker-computed absolute field index in the flattened class layout;
    // -1 for a base initializer.
    int64_t field_index = -1;
};

struct FunctionDecl {
    TypePtr return_type;
    std::string name;
    std::string namespace_prefix;
    std::vector<Param> params;
    std::vector<StmtPtr> body;
    bool has_body = false;
    bool is_host = false;
    SourceLocation location;

    // M1A class members. `owner_class` is the qualified class name.
    bool is_method = false;
    bool is_const_method = false;
    bool is_constructor = false;
    bool is_destructor = false;
    Access access = Access::Public;
    std::string owner_class;
    std::vector<MemberInit> member_inits;

    // M1C member function specifiers and the override identity used for
    // virtual dispatch (name + const + parameter types, return type excluded).
    bool is_virtual = false;
    bool is_override = false;
    bool is_final = false;
    bool is_pure = false;
    // M1D-B2b: `= delete` on one of the four special members (copy/move
    // constructor, copy/move assignment operator). A deleted function has no
    // body and is never lowered; selecting it for a use is a compile error.
    bool is_deleted = false;
    // M1D-B2b: a member declaration spelled `operator=`. Only this operator
    // overload spelling is parsed; the checker validates that it is the
    // special copy/move assignment signature.
    bool is_operator_assign = false;
    // RC-EXP-06 phase 1: every declaration spelled `operator@` (member or
    // free) carries its operator symbol in operator_name ("+", "+=", "++",
    // "&", "=" ...). `is_operator` distinguishes operator declarations from
    // ordinary functions for declaration validation and overload lookup.
    bool is_operator = false;
    std::string operator_name;
    std::string signature_key;
    // RC-EXP-06 phase 2b: conversion functions. A member conversion is written
    // `R operator() const` (no parameter list after operator()); a free
    // conversion is `R operator(S)` (one source parameter). `is_conversion`
    // marks both forms; the target type is return_type. `explicit` on a
    // conversion function or a constructor excludes it from implicit
    // conversion sequences while direct initialization and explicit casts
    // still accept it. `explicit` is not part of the signature.
    bool is_conversion = false;
    bool is_explicit = false;
    // RC-DEC-01/RC-CLS-04: a qualified definition written after the complete
    // class (`R C::f(...) { ... }`). It is a TopKind::Function declaration that
    // the checker matches against the existing class member declaration and
    // attaches the body to; it is not a free function and is never lowered as
    // an independent function entry.
    bool is_out_of_line = false;
};

struct Field {
    TypePtr type;
    std::string name;
    int64_t offset = 0;
    bool is_const = false;
    Access access = Access::Public;
    SourceLocation location;
    // M1C: qualified name of the class that declared this field.
    std::string owner_class;
    // M1D-B2b: for a class-typed field, the copy constructor selected by the
    // checker for an implicit copy of the containing class. `copy_ctor` is the
    // best candidate for a non-const source (a non-const reference parameter
    // beats a const one), `const_copy_ctor` is the candidate for a const
    // source. A null pointer means no viable user copy constructor exists; the
    // implicit memberwise copy is used when the field's class declares none.
    FunctionDeclPtr copy_ctor;
    FunctionDeclPtr const_copy_ctor;
    // M1D-B2b: for a class-typed field (or the element class of a class-array
    // field), the user move constructor selected for an implicit move from a
    // non-const rvalue source and from a const rvalue source. A null pointer
    // means no viable user move constructor: the implicit memberwise move (for
    // non-const sources) or the copy path (for const sources) is used.
    FunctionDeclPtr move_ctor;
    FunctionDeclPtr const_move_ctor;
    // M1D-B2b: for a class-typed field (or the element class of a class-array
    // field), the user copy/move assignment operators selected for the
    // containing class's default assignment. The four pointers mirror the
    // constructor selection: non-const and const sources for lvalue (copy)
    // and rvalue (move) sources. `has_copy_assign`/`has_move_assign` record
    // whether the field class declares any assignment operator of that kind
    // (even if no overload binds the source constness, or the selected
    // overload is deleted): a declared-but-unusable operator is an error for
    // the default assignment instead of a silent memberwise fallback.
    FunctionDeclPtr copy_assign;
    FunctionDeclPtr const_copy_assign;
    FunctionDeclPtr move_assign;
    FunctionDeclPtr const_move_assign;
    bool has_copy_assign = false;
    bool has_move_assign = false;
};

struct StructDecl {
    std::string name;
    // Fields declared by this struct only (parser). Once the checker has
    // resolved a base, `fields` is flattened base-first: the base struct's
    // fields precede the fields declared here, which is the layout and
    // aggregate-initializer order for the whole chain.
    std::vector<Field> fields;
    // Struct inheritance (RC-CLS-05): a struct has at most one base and the
    // base is always another struct; inheritance is implicitly public.
    bool has_base = false;
    std::string base_name;  // qualified base struct name
    bool complete = false;
    int64_t size = 0;
    int64_t align = 1;
    SourceLocation location;
};

using StructDeclPtr = std::shared_ptr<StructDecl>;

// Class declaration. M1C adds single inheritance and virtual dispatch.
struct ClassDecl {
    std::string name;        // qualified name
    std::string short_name;  // unqualified name (constructor/destructor spelling)
    std::vector<Field> fields;      // fields declared by this class only
    std::vector<Field> all_fields;  // base fields first, then own fields (checker)
    std::vector<FunctionDeclPtr> methods;  // ordinary methods declared here only
    std::vector<FunctionDeclPtr> ctors;
    FunctionDeclPtr dtor;
    // RC-DEC-08: class-scope using/alias declarations. They are checked after
    // the visible method set is built so method aliases can resolve to the
    // whole current overload set.
    std::vector<UsingDeclPtr> usings;
    std::vector<AliasDeclPtr> aliases;
    // M1C inheritance and class specifiers.
    bool has_base = false;
    std::string base_name;        // qualified base class name
    std::string base_short_name;  // unqualified base name (initializer spelling)
    Access base_access = Access::Public;
    bool is_final = false;
    bool is_abstract = false;
    bool complete = false;
    int64_t size = 0;
    int64_t align = 1;
    SourceLocation location;
};

using ClassDeclPtr = std::shared_ptr<ClassDecl>;

struct EnumMember {
    std::string name;
    int64_t value = 0;
    // Set by the parser when an omitted (auto-incremented) value no longer
    // fits int64_t, so the checker can diagnose it without overflowing.
    bool value_overflow = false;
    SourceLocation location;
};

struct EnumDecl {
    std::string name;
    std::vector<EnumMember> members;
    bool complete = false;
    SourceLocation location;
};

using EnumDeclPtr = std::shared_ptr<EnumDecl>;

struct TypeDecl {
    std::string name;
    TypePtr underlying;
    bool complete = false;
    SourceLocation location;
};

using TypeDeclPtr = std::shared_ptr<TypeDecl>;

enum class TopKind {
    Struct,
    Enum,
    Type,
    Class,
    Function,
    Variable,
    // RC-DEC-08: declaration-only top-level forms.
    Using,
    Alias,
};

struct TopDecl {
    TopKind kind = TopKind::Variable;
    SourceLocation location;
    StructDeclPtr struct_decl;
    EnumDeclPtr enum_decl;
    TypeDeclPtr type_decl;
    ClassDeclPtr class_decl;
    FunctionDeclPtr function;
    VariableDeclPtr variable;
    UsingDeclPtr using_decl;
    AliasDeclPtr alias_decl;
};

struct Program {
    std::vector<TopDecl> declarations;
    // RC-DEC-08: the set of declared namespace paths, so `using A;` can name
    // an existing (even empty) namespace without relying on members.
    std::unordered_set<std::string> namespaces;
};

} // namespace rc
