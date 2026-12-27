#pragma once

#include "rc/common/diagnostic.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rc {

struct FunctionDecl;
using FunctionDeclPtr = std::shared_ptr<FunctionDecl>;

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
    IncDec,
    InitList,
};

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
    // True for a unary '-' immediately followed by an integer literal token,
    // as opposed to `-(literal)`.  Only the direct spelling may obtain the
    // target integer's minimum value.
    bool direct_negative_literal = false;

    std::string name;
    std::string resolved_name;
    std::string op;
    bool arrow = false;
    bool prefix = false;

    std::shared_ptr<Expr> lhs;
    std::shared_ptr<Expr> rhs;
    std::shared_ptr<Expr> third;
    std::vector<std::shared_ptr<Expr>> args;
    TypePtr target_type;
    FunctionDeclPtr callee;
    std::vector<unsigned char> arg_present;
    // Name expression that denotes a function (yields a function value or, under
    // unary '&', a function pointer) rather than a variable.
    bool function_ref = false;
    // Call expression that invokes a function value/pointer expression instead
    // of a directly named function.
    bool indirect_call = false;
};

using ExprPtr = std::shared_ptr<Expr>;

struct VariableDecl {
    TypePtr type;
    std::string name;
    ExprPtr init;
    bool is_const = false;
    std::string namespace_prefix;
    SourceLocation location;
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
};

using StmtPtr = std::shared_ptr<Stmt>;

struct Param {
    TypePtr type;
    std::string name;
    ExprPtr default_value;
    SourceLocation location;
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
};

struct Field {
    TypePtr type;
    std::string name;
    int64_t offset = 0;
    bool is_const = false;
    SourceLocation location;
};

struct StructDecl {
    std::string name;
    std::vector<Field> fields;
    bool complete = false;
    int64_t size = 0;
    int64_t align = 1;
    SourceLocation location;
};

using StructDeclPtr = std::shared_ptr<StructDecl>;

struct EnumMember {
    std::string name;
    int64_t value = 0;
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
    Function,
    Variable,
};

struct TopDecl {
    TopKind kind = TopKind::Variable;
    SourceLocation location;
    StructDeclPtr struct_decl;
    EnumDeclPtr enum_decl;
    TypeDeclPtr type_decl;
    FunctionDeclPtr function;
    VariableDeclPtr variable;
};

struct Program {
    std::vector<TopDecl> declarations;
};

} // namespace rc
