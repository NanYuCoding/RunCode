#include "rc/compiler/checker.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_set>

namespace rc {

namespace {

// RC-EXP-06 phase 1 operator surface. These helpers classify the source
// symbols that may be overloaded; declaration validation and expression
// checking share them so an operator is accepted by exactly the same set of
// paths everywhere.
bool is_overloadable_binary_operator_symbol(const std::string& op) {
    return op == "+" || op == "-" || op == "*" || op == "/" || op == "%" ||
           op == "<<" || op == ">>" || op == "<" || op == "<=" || op == ">" ||
           op == ">=" || op == "==" || op == "!=" || op == "&" || op == "|" ||
           op == "^";
}

bool is_overloadable_unary_operator_symbol(const std::string& op) {
    return op == "+" || op == "-" || op == "!" || op == "~";
}

bool is_compound_assignment_operator_symbol(const std::string& op) {
    return op == "+=" || op == "-=" || op == "*=" || op == "/=" || op == "%=" ||
           op == "<<=" || op == ">>=" || op == "&=" || op == "|=" || op == "^=";
}

bool is_increment_operator_symbol(const std::string& op) {
    return op == "++" || op == "--";
}

// The postfix operator++/operator-- dummy parameter is `int` by value.
bool is_plain_int_parameter(const TypePtr& type) {
    return type && type->kind == TypeKind::Int && !type->is_unsigned &&
           !type->is_const;
}

// M1D-B2b: a fixed-size array whose elements are class objects. Such arrays
// are supported as local and module-scope variables and as class-array fields
// of classes and structs; class arrays as parameters and returns stay rejected
// through contains_class_value and the explicit new/assignment checks.
bool is_class_object_array(const TypePtr& type) {
    return type && type->kind == TypeKind::Array && type->element &&
           type->element->kind == TypeKind::Class;
}

// M1D-B2b class-array fields: the element class of `C[N]` for a class C.
// Returns nullptr for any other field type.
TypePtr class_array_element(const TypePtr& type) {
    if (!is_class_object_array(type)) return nullptr;
    return type->element;
}

// M1E: a string literal initializes a char array when the element type is
// (signed) char. RC has no `text` element type here and no unsigned-char
// string initialization: the literal's element type is char.
bool is_char_string_array_element(const TypePtr& element) {
    return element && element->kind == TypeKind::Char && !element->is_unsigned;
}

// M1E: rewrite `char[N] x = "bytes"` (and the same form in aggregate/field
// initializers) into the ordinary aggregate initializer the rest of the
// front end, interpreter and lowering already understand. The decoded bytes
// are the leading elements; the remaining elements (including the required
// terminating NUL) stay zero because omitted aggregate elements are
// zero-initialized. Each byte is written as its signed char value, matching
// the literal's char element type (01 §1.6: numeric escapes use the one-byte
// bit pattern and char is signed).
void rewrite_string_literal_initializer(const ExprPtr& init) {
    auto list = std::make_shared<Expr>();
    list->kind = ExprKind::InitList;
    list->location = init->location;
    for (unsigned char byte : init->string_value) {
        auto item = std::make_shared<Expr>();
        item->kind = ExprKind::IntLiteral;
        item->location = init->location;
        item->int_value = byte >= 0x80u
                              ? static_cast<int64_t>(byte) - 256
                              : static_cast<int64_t>(byte);
        list->args.push_back(std::move(item));
    }
    *init = *list;
}

// True when a class-array field element (or the field itself) is const for
// implicit copy construction: `const C a[N]` makes every element a const
// source, and so does a const containing object.
bool class_array_source_is_const(const Field& field, bool source_const) {
    return source_const || field.is_const || field.type->is_const ||
           (field.type->element && field.type->element->is_const);
}

int64_t bits_for(TypePtr type) {
    if (!type) return 0;
    switch (type->kind) {
    case TypeKind::Bool: return 1;
    case TypeKind::Char: return 8;
    case TypeKind::Short: return 16;
    case TypeKind::Int: return 32;
    case TypeKind::Long: return 64;
    case TypeKind::Enum: return 32;
    default: return 0;
    }
}

// Apply the target integer width/signedness to a constant value, mirroring the
// interpreter's integer conversion (truncate to the target width, then
// interpret the result with the target signedness). M0's enum representation
// is a signed 32-bit int.
int64_t truncate_integer_constant(int64_t value, TypePtr type) {
    if (!type) return value;
    const int64_t bits = bits_for(type);
    if (bits <= 0 || bits >= 64) return value;
    const uint64_t mask = (uint64_t{1} << bits) - 1;
    const uint64_t masked = static_cast<uint64_t>(value) & mask;
    if (type->is_unsigned) return static_cast<int64_t>(masked);
    const uint64_t sign = uint64_t{1} << (bits - 1);
    if (masked & sign) return static_cast<int64_t>(masked | ~mask);
    return static_cast<int64_t>(masked);
}

bool is_floating(TypePtr type) {
    return type && (type->kind == TypeKind::Float || type->kind == TypeKind::Double);
}

// A floating literal has no inherent width. It is accepted for a float target
// only when the value survives the f32 conversion: overflow to infinity and a
// nonzero value that underflows all the way to zero are compile errors.
bool float_literal_fits_target(double value, TypePtr target) {
    if (!target) return false;
    if (!std::isfinite(value)) return false;
    if (target->kind == TypeKind::Double) return true;
    if (target->kind != TypeKind::Float) return false;
    const double rounded = static_cast<double>(static_cast<float>(value));
    if (!std::isfinite(rounded)) return false;
    if (value != 0.0 && rounded == 0.0) return false;
    return true;
}

// Explicit float-to-integer conversion: the truncated value must fit the
// target integer type exactly (signed or unsigned, including unsigned long).
bool float_fits_integer_target(double value, TypePtr target) {
    if (!target || !std::isfinite(value)) return false;
    const int64_t bits = bits_for(target);
    if (bits <= 0) return false;
    if (target->is_unsigned) {
        const double upper = std::ldexp(1.0, static_cast<int>(bits));
        return value >= 0.0 && value < upper;
    }
    const double bound = std::ldexp(1.0, static_cast<int>(bits - 1));
    return value >= -bound && value < bound;
}

// Direct floating-literal operand (possibly through unary +/-). An explicit
// cast target is a unique target for this form, so an unrepresentable literal
// is diagnosed even when the cast itself is explicit.
bool const_literal_float_value(const ExprPtr& expr, double& value) {
    if (!expr) return false;
    if (expr->kind == ExprKind::FloatLiteral) {
        value = expr->float_value;
        return true;
    }
    if (expr->kind == ExprKind::Unary &&
        (expr->op == "+" || expr->op == "-")) {
        double operand = 0.0;
        if (!const_literal_float_value(expr->lhs, operand)) return false;
        value = expr->op == "-" ? -operand : operand;
        return true;
    }
    return false;
}

// Compile-time float value of the literal forms whose conversion to an integer
// target can be diagnosed immediately. Binary/unary integer folding is not
// needed here: only a known floating constant can be out of the integer range
// before execution.
bool const_float_value(const ExprPtr& expr, double& value) {
    if (!expr) return false;
    switch (expr->kind) {
    case ExprKind::FloatLiteral:
        value = expr->float_value;
        return true;
    case ExprKind::Unary: {
        if (expr->op != "+" && expr->op != "-") return false;
        double operand = 0.0;
        if (!const_float_value(expr->lhs, operand)) return false;
        value = expr->op == "-" ? -operand : operand;
        return true;
    }
    case ExprKind::Cast: {
        if (!expr->type ||
            (expr->type->kind != TypeKind::Float &&
             expr->type->kind != TypeKind::Double)) {
            return false;
        }
        double operand = 0.0;
        if (!const_float_value(expr->lhs, operand)) return false;
        value = expr->type->kind == TypeKind::Float
                    ? static_cast<double>(static_cast<float>(operand))
                    : operand;
        return true;
    }
    default:
        return false;
    }
}

// For a nominal whose base chain ends at a fixed array, returns that backing
// array type; otherwise nullptr. The checker always passes resolved types, so
// the base chain is available through Type::element.
TypePtr nominal_array_base(TypePtr type) {
    if (!type || type->kind != TypeKind::Nominal) return nullptr;
    TypePtr current = type;
    int guard = 0;
    while (current && current->kind == TypeKind::Nominal) {
        if (++guard > 64) return nullptr;
        current = current->element;
    }
    if (current && current->kind == TypeKind::Array) return current;
    return nullptr;
}

// Plain arrays have no value ABI in M0, so no array rvalue can exist. A T&&
// whose target is a plain array (rather than a nominal-over-array value) has
// no representable callable surface and must be rejected at the front end.
bool is_plain_array_rvalue_reference(TypePtr type) {
    return type && type->kind == TypeKind::Reference && type->is_rvalue &&
           type->element && type->element->kind == TypeKind::Array;
}

// RC-TYP-02 array decay: `T[N]` becomes `T*` (one outer layer only). It is
// used for value/expression contexts and for adjusting an array-typed
// function parameter to a pointer, so `f(T[N] a)` and `f(T* a)` have the
// same effective signature. A const array decays to a pointer to const T.
// Nominal arrays (`type Buf T[N]`) are aggregate value types and do not
// decay.
TypePtr decay_array_type(TypePtr type) {
    if (!type || type->kind != TypeKind::Array || !type->element) return type;
    TypePtr element = type->element;
    if (type->is_const && !element->is_const) {
        element = std::make_shared<Type>(*element);
        element->is_const = true;
    }
    return makePointer(element);
}

} // namespace

Checker::Checker(Program& program, Diagnostics& diagnostics, HostTable hosts)
    : program_(program), diagnostics_(diagnostics), hosts_(std::move(hosts)) {}

bool Checker::check(bool require_main) {
    require_main_ = require_main;

    for (const HostFunction& host : hosts_) {
        auto& list = functions_[host.name];
        if (!list.empty()) {
            error("E_SEMA_DUPLICATE_HOST", SourceLocation{},
                  "duplicate host function '" + host.name + "'");
            continue;
        }
        if (host.return_type && host.return_type->kind == TypeKind::Reference) {
            // Host functions are external ABI boundaries. M0 has no way to
            // represent a host reference return in the RCIF import record
            // (ensure_host_import rejects it as well), so reject it here
            // instead of letting the checker accept a Program the lowerer
            // cannot emit. Host reference parameters remain allowed.
            error("E_SEMA_HOST_REFERENCE_RETURN", SourceLocation{},
                  "host function '" + host.name +
                      "' cannot return a reference in M0");
        }
        FunctionInfo info;
        info.host = true;
        info.defined = true;
        info.return_type = host.return_type;
        info.param_types = host.param_types;
        list.push_back(std::move(info));
    }

    // RC-DEC-01: register every class declaration (complete definition
    // preferred) so a class base clause may name a class defined later without
    // an earlier forward declaration. `classes_` is deliberately NOT filled
    // here: it is the source-order view, so a forward declaration stays
    // incomplete until its complete definition is checked.
    for (const TopDecl& top : program_.declarations) {
        if (top.kind != TopKind::Class || !top.class_decl) continue;
        auto& slot = class_decls_[top.class_decl->name];
        if (!slot || (top.class_decl->complete && !slot->complete)) {
            slot = top.class_decl;
        }
    }

    // RC-CLS-05: register every struct declaration so a struct base clause may
    // name a struct defined later. A complete definition wins over a forward
    // declaration of the same name; the declaration order itself is still
    // validated when each top-level declaration is checked.
    for (const TopDecl& top : program_.declarations) {
        if (top.kind != TopKind::Struct || !top.struct_decl) continue;
        auto& slot = struct_decls_[top.struct_decl->name];
        if (!slot || (top.struct_decl->complete && !slot->complete)) {
            slot = top.struct_decl;
        }
    }

    for (const TopDecl& top : program_.declarations) {
        check_top(top);
    }

    // M1D-B2b: by-value class parameters/returns are copied with a user copy
    // constructor when one is viable, otherwise memberwise. The selection is
    // recorded on the argument/return expression after the whole program has
    // been type-checked so the interpreter and every lowering path agree.
    check_class_value_copies();

    // RC-EXP-06: the same effective operator signature may not be declared in
    // both the member and the free form (declaration-time prohibition).
    check_duplicate_operator_signatures();

    // RC-EXP-06 phase 2b: conversion identity is source + target. The same
    // source/target may not be declared as both a member and a free conversion
    // function, and a free conversion may not repeat a normalized identity.
    check_duplicate_conversion_signatures();

    auto main_it = functions_.find("main");
    if (main_it != functions_.end() && !main_it->second.empty()) {
        if (main_it->second.size() > 1) {
            error("E_SEMA_MAIN_OVERLOAD", SourceLocation{},
                  "main cannot be overloaded");
        }
        const FunctionInfo& main_info = main_it->second.front();
        if (main_info.host) {
            error("E_SEMA_MAIN_HOST", SourceLocation{}, "main cannot be a host function");
        } else {
            if (!main_info.defined) {
                error("E_SEMA_MAIN_UNDEFINED", SourceLocation{},
                      "main must have a definition");
            }
            if (!main_info.return_type ||
                main_info.return_type->kind != TypeKind::Int ||
                main_info.return_type->is_unsigned) {
                error("E_SEMA_MAIN_RETURN", SourceLocation{},
                      "main must return signed int");
            }
            if (!main_info.param_types.empty()) {
                error("E_SEMA_MAIN_PARAMS", SourceLocation{},
                      "main does not take parameters in M0");
            }
        }
    } else if (require_main_) {
        error("E_SEMA_NO_MAIN", SourceLocation{}, "no main function found");
    }

    return !diagnostics_.has_errors();
}

void Checker::check_top(const TopDecl& top) {
    switch (top.kind) {
    case TopKind::Struct:
        check_struct(top.struct_decl);
        break;
    case TopKind::Enum:
        check_enum(top.enum_decl);
        break;
    case TopKind::Type:
        check_type_decl(top.type_decl);
        break;
    case TopKind::Class:
        check_class(top.class_decl);
        break;
    case TopKind::Function: {
        if (top.function && top.function->is_out_of_line) {
            check_out_of_line_definition(top.function);
            break;
        }
        std::string previous = current_namespace_;
        if (top.function) current_namespace_ = top.function->namespace_prefix;
        check_function(top.function);
        current_namespace_ = previous;
        break;
    }
    case TopKind::Variable: {
        std::string previous = current_namespace_;
        if (top.variable) current_namespace_ = top.variable->namespace_prefix;
        check_global_variable(top.variable);
        current_namespace_ = previous;
        break;
    }
    case TopKind::Using: {
        std::string previous = current_namespace_;
        if (top.using_decl)
            current_namespace_ = top.using_decl->namespace_prefix;
        if (top.using_decl) {
            LookupScope& scope = namespace_scopes_[top.using_decl->namespace_prefix];
            const std::string local = last_component(top.using_decl->name);
            check_using_decl(top.using_decl, scope, local);
            top.using_decl->checked = true;
        }
        current_namespace_ = previous;
        break;
    }
    case TopKind::Alias: {
        std::string previous = current_namespace_;
        if (top.alias_decl) current_namespace_ = top.alias_decl->namespace_prefix;
        if (top.alias_decl) {
            LookupScope& scope = namespace_scopes_[top.alias_decl->namespace_prefix];
            const std::string local = last_component(top.alias_decl->name);
            check_alias_decl(top.alias_decl, scope, local);
            top.alias_decl->checked = true;
        }
        current_namespace_ = previous;
        break;
    }
    }
}

void Checker::check_struct(StructDeclPtr decl) {
    if (!decl) return;
    const std::string& name = decl->name;

    if (enums_.count(name) || type_decls_.count(name) || classes_.count(name)) {
        error("E_SEMA_TYPE_CONFLICT", decl->location,
              "type name '" + name + "' is already an enum, type or class");
        return;
    }

    auto existing = structs_.find(name);
    if (!decl->complete) {
        if (existing != structs_.end()) {
            if (existing->second->complete) {
                error("E_SEMA_STRUCT_REDECLARATION", decl->location,
                      "forward declaration after struct definition: " + name);
            }
        } else {
            structs_[name] = decl;
        }
        return;
    }

    if (existing != structs_.end() && existing->second->complete) {
        // The same definition may have been completed on demand while a
        // derived struct (or another declaration) was checked first.
        if (existing->second.get() == decl.get()) return;
        error("E_SEMA_STRUCT_REDEFINITION", decl->location,
              "duplicate struct definition: " + name);
        return;
    }

    if (structs_checking_.count(name)) {
        error("E_SEMA_INHERITANCE_CYCLE", decl->location,
              "struct inheritance cycle involving '" + name + "'");
        return;
    }

    struct StructCheckGuard {
        std::unordered_set<std::string>* checking;
        std::string name;
        ~StructCheckGuard() { checking->erase(name); }
    } struct_check_guard{&structs_checking_, name};
    structs_checking_.insert(name);

    structs_[name] = decl;
    decl->complete = false;

    // RC-CLS-05: a struct base must resolve to another complete struct. The
    // base is checked first so its fields are already resolved and flattened.
    StructDeclPtr base_decl;
    if (decl->has_base) {
        if (decl->base_name == name) {
            error("E_SEMA_INHERITANCE_CYCLE", decl->location,
                  "struct '" + name + "' cannot derive from itself");
            return;
        }
        if (structs_checking_.count(decl->base_name)) {
            error("E_SEMA_INHERITANCE_CYCLE", decl->location,
                  "struct inheritance cycle involving '" + name + "'");
            return;
        }
        // The base must be a complete struct when the base clause is checked.
        // A forward declaration seen earlier is incomplete even if a complete
        // definition follows later. A struct whose full definition appears
        // later without an earlier forward declaration is resolved on demand
        // (the same out-of-order rule classes use).
        StructDeclPtr candidate;
        auto base_it = structs_.find(decl->base_name);
        if (base_it != structs_.end()) {
            if (base_it->second->complete) {
                candidate = base_it->second;
            } else if (!structs_checking_.count(decl->base_name)) {
                error("E_SEMA_INHERITANCE_BASE", decl->location,
                      "base struct '" + decl->base_name + "' is incomplete");
                return;
            }
        }
        if (!candidate) {
            auto declaration_it = struct_decls_.find(decl->base_name);
            if (declaration_it != struct_decls_.end() &&
                declaration_it->second && declaration_it->second->complete) {
                candidate = declaration_it->second;
            }
        }
        if (!candidate) {
            if (classes_.count(decl->base_name) ||
                class_decls_.count(decl->base_name) ||
                struct_decls_.count(decl->base_name) ||
                enums_.count(decl->base_name) ||
                type_decls_.count(decl->base_name)) {
                error("E_SEMA_INHERITANCE_BASE", decl->location,
                      "base '" + decl->base_name +
                          "' is not a struct; a struct base must be a struct");
            } else {
                error("E_SEMA_INHERITANCE_BASE", decl->location,
                      "unknown base struct '" + decl->base_name + "'");
            }
            return;
        }
        if (!candidate->complete) {
            error("E_SEMA_INHERITANCE_BASE", decl->location,
                  "base struct '" + decl->base_name + "' is incomplete");
            return;
        }
        if (!structs_checked_.count(decl->base_name)) {
            check_struct(candidate);
        }
        if (!candidate->complete ||
            !structs_checked_.count(decl->base_name)) {
            error("E_SEMA_INHERITANCE_BASE", decl->location,
                  "base struct '" + decl->base_name + "' is incomplete");
            return;
        }
        base_decl = candidate;
    }

    std::unordered_set<std::string> field_names;
    // RC-CLS-01: field names are unique across the whole inheritance chain;
    // a derived field may not hide a base field.
    if (base_decl) {
        for (const Field& field : base_decl->fields) {
            field_names.insert(field.name);
        }
    }
    for (Field& field : decl->fields) {
        if (contains_auto(field.type)) {
            error("E_SEMA_AUTO_SCOPE", field.location,
                  "auto is not allowed in field types");
            return;
        }
        TypePtr resolved = resolve_type(field.type, true);
        field.type = resolved;
        // M1D-B2b: a struct may store a single non-array, non-reference class
        // object or a fixed array of class objects by value. Any other
        // class-containing shape stays rejected, as do class references in
        // structs.
        const bool class_field = resolved && resolved->kind == TypeKind::Class;
        const bool class_array_field = is_class_object_array(resolved);
        if (!class_field && !class_array_field &&
            contains_class_value(resolved)) {
            error("E_SEMA_CLASS_FIELD", field.location,
                  "class objects cannot be stored by value in this struct field: " +
                      field.name + " (use a single class field, a class array "
                      "field, a class pointer or a class reference)");
        }
        if (class_field || class_array_field) {
            const TypePtr element = class_field
                                        ? resolved
                                        : class_array_element(resolved);
            auto field_class_it = classes_.find(element->name);
            const std::string subject =
                (class_array_field ? "class array field '" : "class field '") +
                field.name + "'";
            if (field_class_it == classes_.end() ||
                !field_class_it->second.decl) {
                error("E_SEMA_INCOMPLETE_TYPE", field.location,
                      subject + " has an unknown class type '" + element->name +
                          "'");
            } else {
                if (!field_class_it->second.decl->complete ||
                    !field_class_it->second.checked) {
                    error("E_SEMA_INCOMPLETE_TYPE", field.location,
                          subject + " has an incomplete class type '" +
                              element->name + "'");
                }
                if (field_class_it->second.decl->is_abstract) {
                    error("E_SEMA_ABSTRACT_CLASS", field.location,
                          subject + " cannot have abstract class type '" +
                              field_class_it->second.decl->short_name + "'");
                }
                fill_class_field_specials(field);
            }
        }
        if (resolved->kind == TypeKind::Reference) {
            error("E_SEMA_REFERENCE_FIELD", field.location,
                  "reference fields are not supported in M0");
        }
        if (field.type->kind == TypeKind::Void) {
            error("E_SEMA_FIELD_VOID", field.location,
                  "a field cannot have type void");
        }
        if (!field_names.insert(field.name).second) {
            error("E_SEMA_FIELD_DUPLICATE", field.location,
                  "duplicate field '" + field.name +
                      "' in the struct inheritance chain");
        }
    }

    // Base fields first, derived fields after (RC-CLS-01). An empty base
    // contributes no fields, which gives the empty-base layout for free.
    if (base_decl) {
        const std::size_t base_field_count = base_decl->fields.size();
        std::vector<Field> flattened = base_decl->fields;
        flattened.insert(flattened.end(), decl->fields.begin(),
                         decl->fields.end());
        decl->fields = std::move(flattened);

        // The non-empty base subobject keeps its full size (base fields, the
        // base's own inherited layout and its trailing padding), so a derived
        // field starts at the base's complete size. An empty base contributes
        // nothing: the EBO rule of RC-CLS-01.
        const bool base_empty = base_decl->fields.empty();
        int64_t offset = base_empty ? 0 : base_decl->size;
        int64_t alignment = base_empty ? 1 : base_decl->align;
        for (std::size_t i = base_field_count; i < decl->fields.size(); ++i) {
            Field& field = decl->fields[i];
            const int64_t field_size = size_of(field.type);
            const int64_t field_align = align_of(field.type);
            offset = align_to(offset, field_align);
            field.offset = offset;
            offset += field_size;
            alignment = std::max(alignment, field_align);
        }
        decl->align = alignment;
        decl->size = decl->fields.empty() ? 1 : align_to(offset, alignment);
    } else {
        compute_struct_layout(decl);
    }
    decl->complete = true;
    structs_checked_.insert(name);
}

void Checker::check_enum(EnumDeclPtr decl) {
    if (!decl) return;
    const std::string& name = decl->name;

    if (structs_.count(name) || type_decls_.count(name) || classes_.count(name)) {
        error("E_SEMA_TYPE_CONFLICT", decl->location,
              "type name '" + name + "' is already a struct, type or class");
        return;
    }

    auto existing = enums_.find(name);
    if (!decl->complete) {
        if (existing != enums_.end()) {
            if (existing->second.complete) {
                error("E_SEMA_ENUM_REDECLARATION", decl->location,
                      "forward declaration after enum definition: " + name);
            }
        } else {
            enums_[name] = EnumInfo{decl, false};
        }
        return;
    }

    if (existing != enums_.end() && existing->second.complete) {
        error("E_SEMA_ENUM_REDEFINITION", decl->location,
              "duplicate enum definition: " + name);
        return;
    }

    enums_[name] = EnumInfo{decl, false};

    std::unordered_set<std::string> member_names;
    for (const EnumMember& member : decl->members) {
        if (!member_names.insert(member.name).second) {
            error("E_SEMA_ENUM_MEMBER_DUPLICATE", member.location,
                  "duplicate enum member '" + member.name + "'");
        }
        // M6: every enumerator, including an auto-incremented one, must be
        // representable by the enum's underlying integer representation
        // (M0's enum representation is a signed 32-bit int). An explicit
        // value can be outside that range even when it fits int64_t; a
        // parser-detected auto-increment overflow sets value_overflow.
        if (member.value_overflow ||
            !fits_integer(member.value, makeScalar(TypeKind::Int))) {
            error("E_SEMA_INTEGER_RANGE", member.location,
                  "enum member '" + member.name +
                      "' value is out of range for the underlying int type");
        }
        enum_constants_[name + "::" + member.name] = {decl, member.value};
    }
    enums_[name].complete = true;
}

void Checker::check_function(FunctionDeclPtr decl) {
    if (!decl) return;

    if (contains_auto(decl->return_type)) {
        error("E_SEMA_AUTO_SCOPE", decl->location,
              "auto is not allowed in function return types");
        return;
    }
    TypePtr return_type = resolve_type(decl->return_type, true);
    if (!return_type) {
        return;
    }
    // M1D-B2b: a single class object may be returned by value. Class arrays
    // still have no value ABI and keep the M1C rejection.
    if (contains_class_value(return_type) &&
        return_type->kind != TypeKind::Class) {
        error("E_SEMA_CLASS_RETURN", decl->location,
              "class arrays cannot be returned by value in M1C: " + decl->name +
                  " (return a class pointer, reference or single class object)");
    }
    if (return_type->kind == TypeKind::Array) {
        // The function-type path (resolve_type TypeKind::Function) already
        // reports this; a top-level declaration must not slip a plain array
        // return type through to the lowerer (arrays have no value ABI).
        error("E_SEMA_FUNCTION_RETURN_ARRAY", decl->location,
              "function '" + decl->name +
                  "' cannot return an array; return a pointer or a struct instead");
    } else if (is_plain_array_rvalue_reference(return_type)) {
        error("E_SEMA_FUNCTION_RETURN_ARRAY", decl->location,
              "function '" + decl->name +
                  "' cannot return an array rvalue reference; arrays have no "
                  "value ABI in M0");
    }
    decl->return_type = return_type;

    std::vector<TypePtr> param_types;
    std::unordered_set<std::string> param_names;
    for (Param& param : decl->params) {
        if (contains_auto(param.type)) {
            error("E_SEMA_AUTO_SCOPE", param.location,
                  "auto is not allowed in parameter types");
        }
        TypePtr resolved;
        if (param.type && param.type->kind == TypeKind::Array) {
            // RC-TYP-02: an array-typed parameter is adjusted to a pointer
            // before signature matching, so `f(T[N] a)` and `f(T* a)` are the
            // same function. The array bound is not part of the parameter
            // type; `T[]` is accepted through the same adjustment.
            resolved = decay_array_type(resolve_type(param.type, false));
        } else {
            resolved = resolve_type(param.type, true);
        }
        param.type = resolved;
        // M1D-B2b: a single class object may be passed by value; class arrays
        // and other class-containing parameter shapes stay rejected.
        if (contains_class_value(resolved) &&
            resolved->kind != TypeKind::Class) {
            error("E_SEMA_CLASS_PARAM", param.location,
                  "class arrays cannot be passed by value in M1C: " + decl->name +
                      " (pass a class pointer or reference)");
        }
        if (resolved->kind == TypeKind::Void) {
            error("E_SEMA_PARAM_VOID", param.location,
                  "a parameter cannot have type void");
        }
        if (resolved->kind == TypeKind::Array) {
            error("E_SEMA_PARAM_ARRAY", param.location,
                  "array parameters are not supported in M0; use a pointer");
        } else if (is_plain_array_rvalue_reference(resolved)) {
            error("E_SEMA_PARAM_ARRAY", param.location,
                  "plain-array rvalue-reference parameters are not supported "
                  "in M0; arrays have no value ABI");
        }
        if (!param_names.insert(param.name).second) {
            error("E_SEMA_PARAM_DUPLICATE", param.location,
                  "duplicate parameter '" + param.name + "'");
        }
        param_types.push_back(resolved);
    }

    for (Param& param : decl->params) {
        if (!param.default_value) continue;
        if (is_reference(param.type)) {
            error("E_SEMA_DEFAULT_REFERENCE", param.location,
                  "reference parameters cannot have default arguments in M0");
            continue;
        }
        check_expr(param.default_value, param.type);
        if (!is_constant_expression(param.default_value)) {
            error("E_SEMA_DEFAULT_NOT_CONSTANT", param.location,
                  "a default argument must be a compile-time constant");
        }
        if (!can_implicit(param.default_value, param.type)) {
            error("E_SEMA_DEFAULT_TYPE", param.location,
                  "default argument type does not match parameter type");
        }
    }

    // RC-EXP-06 phase 1: free operator declarations are checked here (member
    // operators are checked in check_class once their signature is resolved).
    // Phase 2b: free conversion functions `R operator(S)` have their own
    // source/target identity rules.
    if (decl->is_conversion) {
        validate_conversion_declaration(decl, param_types, false);
    } else {
        validate_operator_declaration(decl, param_types, false);
    }

    auto& list = functions_[decl->name];
    for (const FunctionInfo& info : list) {
        if (info.host) {
            error("E_SEMA_FUNCTION_HOST_CONFLICT", decl->location,
                  "function '" + decl->name + "' conflicts with a host symbol");
            return;
        }
    }
    if (list.empty() && (globals_.count(decl->name) || enum_constants_.count(decl->name))) {
        error("E_SEMA_FUNCTION_NAME_CONFLICT", decl->location,
              "function name conflicts with another symbol: " + decl->name);
        return;
    }

    for (FunctionInfo& existing : list) {
        if (decl->is_conversion && existing.decl &&
            existing.decl->is_conversion) {
            // The target of a conversion function is part of its identity:
            // two conversions with the same source and different targets are
            // distinct; `explicit` is not part of the identity.
            if (decl->params.empty() || existing.decl->params.empty()) continue;
            if (conversion_identity_key(existing.decl->params[0].type,
                                        existing.decl->return_type) !=
                conversion_identity_key(decl->params[0].type, return_type)) {
                continue;
            }
        } else {
            if (!same_signature_list(existing.param_types, param_types)) continue;

            if (!same_type(existing.return_type, return_type)) {
                error("E_SEMA_OVERLOAD_RETURN", decl->location,
                      "overloads cannot differ only by return type: " + decl->name);
                return;
            }
        }

        for (std::size_t i = 0; i < decl->params.size(); ++i) {
            Param& old_param = existing.decl->params[i];
            Param& new_param = decl->params[i];
            if (old_param.default_value && new_param.default_value) {
                error("E_SEMA_DEFAULT_REDEFINITION", decl->location,
                      "default argument for parameter " + std::to_string(i + 1) +
                          " is specified more than once");
                return;
            }
            if (old_param.default_value && !new_param.default_value) {
                new_param.default_value = old_param.default_value;
            } else if (!old_param.default_value && new_param.default_value) {
                old_param.default_value = new_param.default_value;
            }
        }

        if (existing.defined && decl->has_body) {
            error("E_SEMA_FUNCTION_REDEFINITION", decl->location,
                  "duplicate definition of function '" + decl->name + "'");
            return;
        }
        if (existing.defined && !decl->has_body) {
            error("E_SEMA_DECL_AFTER_DEFINITION", decl->location,
                  "declaration after definition of function '" + decl->name + "'");
            return;
        }
        if (decl->has_body) {
            // Keep the declaration object identity so expressions that already
            // took the function's value/address see the definition too.
            *existing.decl = *decl;
            existing.defined = true;
            check_function_body(existing.decl);
        }
        return;
    }

    FunctionInfo info;
    info.decl = decl;
    info.defined = decl->has_body;
    info.host = false;
    info.return_type = return_type;
    info.param_types = param_types;
    list.push_back(std::move(info));

    if (decl->has_body) {
        check_function_body(decl);
    }
}

const Checker::ClassInfo* Checker::find_class(const std::string& name) const {
    auto it = classes_.find(name);
    return it == classes_.end() ? nullptr : &it->second;
}

std::string Checker::last_component(const std::string& name) const {
    const std::size_t separator = name.rfind("::");
    return separator == std::string::npos ? name : name.substr(separator + 2);
}

std::string Checker::active_class_scope() const {
    if (!current_class_.empty()) return current_class_;
    return class_scope_name_;
}

Checker::LookupScope* Checker::active_class_scope_tables() {
    const std::string name = active_class_scope();
    if (name.empty()) return nullptr;
    auto it = classes_.find(name);
    if (it == classes_.end()) return nullptr;
    return &it->second.scope;
}

const Checker::LookupScope* Checker::active_class_scope_tables() const {
    const std::string name = active_class_scope();
    if (name.empty()) return nullptr;
    auto it = classes_.find(name);
    if (it == classes_.end()) return nullptr;
    return &it->second.scope;
}

void Checker::add_name_binding(LookupScope& scope, const std::string& name,
                               NameBinding binding) {
    scope.names[name] = std::move(binding);
}

const std::vector<Checker::FunctionInfo>* Checker::find_direct_functions(
    const std::string& name) const {
    auto it = functions_.find(name);
    if (it == functions_.end() || it->second.empty()) return nullptr;
    return &it->second;
}

bool Checker::find_direct_type(const std::string& name) const {
    return structs_.count(name) || enums_.count(name) ||
           type_decls_.count(name) || classes_.count(name) ||
           class_decls_.count(name);
}

bool Checker::lookup_type_binding(const std::string& name, TypeBinding& out) const {
    for (auto it = block_scopes_.rbegin(); it != block_scopes_.rend(); ++it) {
        auto found = it->types.find(name);
        if (found != it->types.end()) {
            out = found->second;
            return true;
        }
    }
    if (const LookupScope* scope = active_class_scope_tables()) {
        auto found = scope->types.find(name);
        if (found != scope->types.end()) {
            out = found->second;
            return true;
        }
    }
    for (const std::string& prefix : namespace_prefixes()) {
        auto scope = namespace_scopes_.find(prefix);
        if (scope == namespace_scopes_.end()) continue;
        auto found = scope->second.types.find(name);
        if (found != scope->second.types.end()) {
            out = found->second;
            return true;
        }
    }
    return false;
}

const Checker::NameBinding* Checker::find_name_binding_ptr(
    const std::string& name) const {
    for (auto it = block_scopes_.rbegin(); it != block_scopes_.rend(); ++it) {
        auto found = it->names.find(name);
        if (found != it->names.end()) return &found->second;
    }
    if (const LookupScope* scope = active_class_scope_tables()) {
        auto found = scope->names.find(name);
        if (found != scope->names.end()) return &found->second;
    }
    for (const std::string& prefix : namespace_prefixes()) {
        auto scope = namespace_scopes_.find(prefix);
        if (scope == namespace_scopes_.end()) continue;
        auto found = scope->second.names.find(name);
        if (found != scope->second.names.end()) return &found->second;
    }
    return nullptr;
}

bool Checker::lookup_name_binding(const std::string& name,
                                  NameBinding& out) const {
    const NameBinding* binding = find_name_binding_ptr(name);
    if (!binding) return false;
    out = *binding;
    return true;
}

void Checker::append_namespace_import_targets(std::vector<std::string>* out) const {
    for (auto it = block_scopes_.rbegin(); it != block_scopes_.rend(); ++it) {
        out->insert(out->end(), it->namespace_imports.begin(),
                    it->namespace_imports.end());
    }
    if (const LookupScope* scope = active_class_scope_tables()) {
        out->insert(out->end(), scope->namespace_imports.begin(),
                    scope->namespace_imports.end());
    }
    for (const std::string& prefix : namespace_prefixes()) {
        auto scope = namespace_scopes_.find(prefix);
        if (scope == namespace_scopes_.end()) continue;
        out->insert(out->end(), scope->second.namespace_imports.begin(),
                    scope->second.namespace_imports.end());
    }
}

std::vector<Checker::NameCandidate> Checker::name_candidates(
    const std::string& name) const {
    std::vector<NameCandidate> out;
    auto push_imports = [&](const std::vector<std::string>& targets) {
        for (const std::string& target : targets) {
            // A name that the target namespace itself imports/aliases is part
            // of the names the directive exposes.
            auto scope = namespace_scopes_.find(target);
            if (scope != namespace_scopes_.end()) {
                auto found = scope->second.names.find(name);
                if (found != scope->second.names.end()) {
                    NameCandidate bound;
                    bound.name = found->second.target.empty()
                                     ? name
                                     : found->second.target;
                    bound.binding = &found->second;
                    bound.terminal = true;
                    out.push_back(std::move(bound));
                    continue;
                }
            }
            NameCandidate candidate;
            candidate.name = target + "::" + name;
            out.push_back(std::move(candidate));
        }
    };
    auto push_binding = [&](const NameBinding& binding) {
        NameCandidate candidate;
        candidate.name = binding.target.empty() ? name : binding.target;
        if (binding.kind == NameBinding::Kind::SingletonFunction &&
            !binding.functions.empty() && binding.functions.front().decl) {
            candidate.name = binding.functions.front().decl->name;
        }
        candidate.binding = &binding;
        candidate.terminal = true;
        out.push_back(std::move(candidate));
    };
    // A namespace alias used as a qualifier: `M::f` where M aliases a
    // namespace resolves the whole qualified name under the alias target.
    const std::size_t separator = name.find("::");
    if (separator != std::string::npos) {
        const std::string first = name.substr(0, separator);
        NameBinding binding;
        if (lookup_name_binding(first, binding) &&
            binding.kind == NameBinding::Kind::NamespaceImport) {
            NameCandidate candidate;
            candidate.name = binding.target + "::" + name.substr(separator + 2);
            candidate.terminal = true;
            out.push_back(std::move(candidate));
            return out;
        }
    }
    for (auto it = block_scopes_.rbegin(); it != block_scopes_.rend(); ++it) {
        auto found = it->names.find(name);
        if (found != it->names.end()) {
            push_binding(found->second);
            return out;
        }
        push_imports(it->namespace_imports);
    }
    if (const LookupScope* scope = active_class_scope_tables()) {
        auto found = scope->names.find(name);
        if (found != scope->names.end()) {
            push_binding(found->second);
            return out;
        }
        push_imports(scope->namespace_imports);
    }
    for (const std::string& prefix : namespace_prefixes()) {
        auto scope = namespace_scopes_.find(prefix);
        if (scope != namespace_scopes_.end()) {
            auto found = scope->second.names.find(name);
            if (found != scope->second.names.end()) {
                push_binding(found->second);
                return out;
            }
        }
        NameCandidate direct;
        direct.name = prefix.empty() ? name : prefix + "::" + name;
        out.push_back(std::move(direct));
        if (scope != namespace_scopes_.end()) {
            push_imports(scope->second.namespace_imports);
        }
    }
    return out;
}

TypePtr Checker::resolve_type_binding(const TypeBinding& binding,
                                      bool require_complete, bool is_const,
                                      const SourceLocation& location) {
    if (type_alias_depth_ > 64) {
        error("E_SEMA_ALIAS_TYPE_CYCLE", location,
              "type alias chain is cyclic or too deep");
        return makeScalar(TypeKind::Int);
    }
    ++type_alias_depth_;
    TypePtr result;
    if (binding.target_type) {
        result = resolve_type(binding.target_type, require_complete);
    } else if (!binding.target_name.empty()) {
        result = resolve_type(makeNamedType(binding.target_name),
                              require_complete);
    } else {
        error("E_SEMA_UNKNOWN_TYPE", location, "unknown type");
        result = makeScalar(TypeKind::Int);
    }
    --type_alias_depth_;
    if (!result) return makeScalar(TypeKind::Int);
    // A transparent alias must not share the alias target's top-level Type
    // object: array-bound inference and const qualification mutate the use
    // site, not the alias declaration.
    result = std::make_shared<Type>(*result);
    if (is_const) result->is_const = true;
    return result;
}

bool Checker::resolve_signature_params(const AliasSignature& signature,
                                       std::vector<TypePtr>* out,
                                       const SourceLocation&) {
    out->clear();
    for (const TypePtr& param : signature.params) {
        TypePtr resolved;
        if (param && param->kind == TypeKind::Array) {
            resolved = decay_array_type(resolve_type(param, false));
        } else {
            resolved = resolve_type(param, true);
        }
        out->push_back(resolved);
    }
    return true;
}

bool Checker::enum_constant_through_type(const std::string& name,
                                          TypePtr* type,
                                          std::string* resolved) const {
    const std::size_t separator = name.rfind("::");
    if (separator == std::string::npos) return false;
    const std::string qualifier = name.substr(0, separator);
    const std::string member = name.substr(separator + 2);
    std::vector<std::string> enum_names;
    auto collect_binding = [&](const TypeBinding& binding) {
        if (!binding.target_name.empty()) enum_names.push_back(binding.target_name);
        if (binding.target_type) {
            if (binding.target_type->kind == TypeKind::Named) {
                enum_names.push_back(binding.target_type->name);
            } else if (!binding.target_type->name.empty()) {
                enum_names.push_back(binding.target_type->name);
            }
        }
    };
    TypeBinding binding;
    if (lookup_type_binding(qualifier, binding)) {
        collect_binding(binding);
        // Follow a chain of named type aliases without emitting diagnostics.
        std::string next = binding.target_name;
        for (int depth = 0; depth < 16 && !next.empty(); ++depth) {
            TypeBinding step;
            if (!lookup_type_binding(next, step)) break;
            collect_binding(step);
            next = step.target_name;
        }
    }
    for (const std::string& prefix : namespace_prefixes()) {
        const std::string candidate =
            prefix.empty() ? qualifier : prefix + "::" + qualifier;
        if (enums_.count(candidate)) enum_names.push_back(candidate);
    }
    std::vector<std::string> imports;
    append_namespace_import_targets(&imports);
    for (const std::string& target : imports) {
        const std::string candidate = target + "::" + qualifier;
        if (enums_.count(candidate)) enum_names.push_back(candidate);
    }
    for (const std::string& enum_name : enum_names) {
        auto found = enum_constants_.find(enum_name + "::" + member);
        if (found == enum_constants_.end()) continue;
        *type = makeEnumType(enum_name);
        if (resolved) *resolved = enum_name + "::" + member;
        return true;
    }
    return false;
}

bool Checker::resolve_alias_target(const std::string& target,
                                   const std::string& declared_namespace,
                                   TargetInfo& out) const {
    out = TargetInfo{};
    if (target.empty()) return false;
    {
        const std::string tail = last_component(target);
        const bool operator_spelling =
            tail == "operator" ||
            (tail.compare(0, 8, "operator") == 0 &&
             (tail.size() == 8 ||
              !((tail[8] >= 'a' && tail[8] <= 'z') ||
                (tail[8] >= 'A' && tail[8] <= 'Z') ||
                (tail[8] >= '0' && tail[8] <= '9') || tail[8] == '_')));
        if ((!tail.empty() && tail.front() == '~') || operator_spelling) {
            out.kind = TargetInfo::Kind::Special;
            return true;
        }
    }

    auto prefixes_of = [](const std::string& ns) {
        std::vector<std::string> result;
        if (ns.empty()) {
            result.push_back("");
            return result;
        }
        std::vector<std::string> parts;
        std::size_t start = 0;
        while (start <= ns.size()) {
            const std::size_t end = ns.find("::", start);
            parts.push_back(ns.substr(
                start, end == std::string::npos ? std::string::npos : end - start));
            if (end == std::string::npos) break;
            start = end + 2;
        }
        std::vector<std::string> full;
        std::string prefix;
        for (const std::string& part : parts) {
            if (!prefix.empty()) prefix += "::";
            prefix += part;
            full.push_back(prefix);
        }
        for (auto it = full.rbegin(); it != full.rend(); ++it) {
            result.push_back(*it);
        }
        result.push_back("");
        return result;
    };

    auto classify_name_binding = [&](const NameBinding& binding,
                                     TargetInfo& dst) -> bool {
        switch (binding.kind) {
        case NameBinding::Kind::Symbol:
            dst.kind = TargetInfo::Kind::Symbol;
            dst.target_name = binding.target;
            return true;
        case NameBinding::Kind::FunctionSet:
            dst.kind = TargetInfo::Kind::Function;
            dst.target_name = binding.target;
            if (const auto* list = find_direct_functions(binding.target)) {
                dst.functions = *list;
            }
            return true;
        case NameBinding::Kind::SingletonFunction:
            dst.kind = TargetInfo::Kind::SingletonFunction;
            dst.functions = binding.functions;
            dst.target_name = binding.target;
            if (!dst.functions.empty() && dst.functions.front().decl) {
                dst.target_name = dst.functions.front().decl->name;
            }
            return true;
        case NameBinding::Kind::NamespaceImport:
            dst.kind = TargetInfo::Kind::Namespace;
            dst.target_name = binding.target;
            return true;
        case NameBinding::Kind::MethodSet:
            dst.kind = TargetInfo::Kind::Method;
            dst.methods = binding.methods;
            dst.owner_class = binding.owner_class;
            dst.target_name = binding.target;
            if (!binding.methods.empty() && binding.methods.front().decl &&
                (binding.methods.front().decl->is_operator ||
                 binding.methods.front().decl->is_constructor ||
                 binding.methods.front().decl->is_destructor)) {
                dst.kind = TargetInfo::Kind::Special;
            }
            return true;
        case NameBinding::Kind::SingletonMethod:
            dst.kind = TargetInfo::Kind::SingletonMethod;
            dst.methods = binding.methods;
            dst.owner_class = binding.owner_class;
            dst.target_name = binding.target;
            return true;
        case NameBinding::Kind::Field:
            dst.kind = TargetInfo::Kind::Field;
            dst.field = binding.field;
            dst.owner_class = binding.owner_class;
            dst.target_name = binding.target;
            return true;
        }
        return false;
    };

    auto classify_type_binding = [&](const TypeBinding& binding,
                                     TargetInfo& dst) -> bool {
        dst.kind = TargetInfo::Kind::Type;
        dst.alias_type = binding.target_type;
        dst.type_target = binding.target_name;
        return true;
    };

    auto namespace_exists = [&](const std::string& candidate) -> bool {
        if (candidate.empty()) return false;
        if (program_.namespaces.count(candidate)) return true;
        const std::string prefix = candidate + "::";
        auto has_prefix = [&](const auto& table) {
            for (const auto& entry : table) {
                if (entry.first.compare(0, prefix.size(), prefix) == 0) return true;
            }
            return false;
        };
        if (has_prefix(functions_) || has_prefix(globals_) ||
            has_prefix(enum_constants_) || has_prefix(structs_) ||
            has_prefix(enums_) || has_prefix(type_decls_) ||
            has_prefix(classes_)) {
            return true;
        }
        for (const auto& entry : namespace_scopes_) {
            if (entry.first == candidate ||
                entry.first.compare(0, prefix.size(), prefix) == 0) {
                return true;
            }
        }
        return false;
    };

    // A visible alias/using binding (or a type alias) shadows outer names.
    {
        TypeBinding type_binding;
        if (lookup_type_binding(target, type_binding)) {
            return classify_type_binding(type_binding, out);
        }
        if (const NameBinding* binding = find_name_binding_ptr(target)) {
            return classify_name_binding(*binding, out);
        }
    }

    const std::vector<std::string> prefixes = prefixes_of(declared_namespace);
    const std::size_t separator = target.rfind("::");
    if (separator != std::string::npos) {
        const std::string owner = target.substr(0, separator);
        const std::string member = target.substr(separator + 2);
        // A namespace-scope alias/using member named with a qualifier.
        for (const std::string& prefix : prefixes) {
            const std::string owner_candidate =
                prefix.empty() ? owner : prefix + "::" + owner;
            auto scope = namespace_scopes_.find(owner_candidate);
            if (scope == namespace_scopes_.end()) continue;
            auto type_found = scope->second.types.find(member);
            if (type_found != scope->second.types.end()) {
                return classify_type_binding(type_found->second, out);
            }
            auto name_found = scope->second.names.find(member);
            if (name_found != scope->second.names.end()) {
                return classify_name_binding(name_found->second, out);
            }
        }
        // A class-qualified member target.
        bool class_found = false;
        for (const std::string& prefix : prefixes) {
            const std::string owner_candidate =
                prefix.empty() ? owner : prefix + "::" + owner;
            auto class_it = classes_.find(owner_candidate);
            if (class_it == classes_.end()) continue;
            class_found = true;
            const ClassInfo& info = class_it->second;
            if (member == info.decl->short_name || !member.empty() &&
                member.front() == '~') {
                out.kind = TargetInfo::Kind::Special;
                return true;
            }
            if (member == "operator" ||
                member.compare(0, 8, "operator") == 0) {
                out.kind = TargetInfo::Kind::Special;
                return true;
            }
            if (const auto* methods = find_class_methods(info, member)) {
                out.kind = TargetInfo::Kind::Method;
                out.methods = *methods;
                out.owner_class = owner_candidate;
                out.target_name = owner_candidate + "::" + member;
                if (!out.methods.empty() && out.methods.front().decl &&
                    (out.methods.front().decl->is_operator ||
                     out.methods.front().decl->is_constructor ||
                     out.methods.front().decl->is_destructor)) {
                    out.kind = TargetInfo::Kind::Special;
                }
                return true;
            }
            if (const Field* field = find_class_field(info, member)) {
                out.kind = TargetInfo::Kind::Field;
                out.field = *field;
                out.owner_class = owner_candidate;
                out.target_name = owner_candidate + "::" + member;
                return true;
            }
            break;
        }
        if (class_found) return false;
    }

    // Unqualified target inside a class: own method/field, constructor name.
    if (separator == std::string::npos) {
        const std::string active_class = active_class_scope();
        if (!active_class.empty()) {
            auto class_it = classes_.find(active_class);
            if (class_it != classes_.end()) {
                const ClassInfo& info = class_it->second;
                if (target == info.decl->short_name) {
                    // The injected class name denotes the type itself; a
                    // constructor is only reachable through the qualified
                    // `C::C` spelling and is rejected there.
                    out.kind = TargetInfo::Kind::Type;
                    out.type_target = active_class;
                    return true;
                }
                if (target == "operator" ||
                    target.compare(0, 8, "operator") == 0) {
                    out.kind = TargetInfo::Kind::Special;
                    return true;
                }
                if (const auto* methods = find_class_methods(info, target)) {
                    out.kind = TargetInfo::Kind::Method;
                    out.methods = *methods;
                    out.owner_class = active_class;
                    out.target_name = active_class + "::" + target;
                    if (!out.methods.empty() && out.methods.front().decl &&
                        (out.methods.front().decl->is_operator ||
                         out.methods.front().decl->is_constructor ||
                         out.methods.front().decl->is_destructor)) {
                        out.kind = TargetInfo::Kind::Special;
                    }
                    return true;
                }
                if (const Field* field = find_class_field(info, target)) {
                    out.kind = TargetInfo::Kind::Field;
                    out.field = *field;
                    out.owner_class = active_class;
                    out.target_name = active_class + "::" + target;
                    return true;
                }
            }
        }
    }

    // Ordinary qualified-name lookup relative to the declaration namespace.
    for (const std::string& prefix : prefixes) {
        const std::string candidate =
            prefix.empty() ? target : prefix + "::" + target;
        if (find_direct_type(candidate)) {
            out.kind = TargetInfo::Kind::Type;
            out.type_target = candidate;
            return true;
        }
        if (const auto* functions = find_direct_functions(candidate)) {
            out.kind = TargetInfo::Kind::Function;
            out.target_name = candidate;
            out.functions = *functions;
            return true;
        }
        if (globals_.count(candidate)) {
            out.kind = TargetInfo::Kind::Symbol;
            out.target_name = candidate;
            return true;
        }
        if (enum_constants_.count(candidate)) {
            out.kind = TargetInfo::Kind::EnumConstant;
            out.target_name = candidate;
            return true;
        }
        if (namespace_exists(candidate)) {
            out.kind = TargetInfo::Kind::Namespace;
            out.target_name = candidate;
            return true;
        }
    }
    return false;
}

void Checker::check_using_decl(const UsingDeclPtr& decl, LookupScope& scope,
                               const std::string& local_name) {
    if (!decl) return;
    if (decl->is_alias_form) {
        // Validate the alias target at the declaration point (no forward
        // promotion); the parsed type expression is re-resolved at each use so
        // incomplete targets may complete later.
        resolve_type(decl->target_type, false);
        TypeBinding binding;
        binding.target_type = decl->target_type;
        scope.types[local_name] = std::move(binding);
        return;
    }
    TargetInfo info;
    if (!resolve_alias_target(decl->target_name, decl->namespace_prefix, info) ||
        info.kind == TargetInfo::Kind::None) {
        error("E_SEMA_USING_TARGET", decl->location,
              "using target '" + decl->target_name + "' was not found");
        return;
    }
    switch (info.kind) {
    case TargetInfo::Kind::Type: {
        TypeBinding binding;
        binding.target_type = info.alias_type;
        binding.target_name = info.type_target;
        scope.types[local_name] = std::move(binding);
        return;
    }
    case TargetInfo::Kind::Namespace: {
        if (decl->target_name == local_name) {
            // `using A;` is a namespace import: names of A become visible
            // unqualified in this scope.
            scope.namespace_imports.push_back(info.target_name);
        } else {
            NameBinding binding;
            binding.kind = NameBinding::Kind::NamespaceImport;
            binding.target = info.target_name;
            binding.declared_namespace = decl->namespace_prefix;
            add_name_binding(scope, local_name, std::move(binding));
        }
        return;
    }
    case TargetInfo::Kind::EnumConstant:
        error("E_SEMA_USING_ENUM_MEMBER", decl->location,
              "using cannot introduce the enum member '" + decl->target_name +
                  "'; use 'Enum::member'");
        return;
    case TargetInfo::Kind::Special:
        error("E_SEMA_USING_TARGET", decl->location,
              "using cannot target a constructor, destructor or operator");
        return;
    case TargetInfo::Kind::Symbol:
    case TargetInfo::Kind::Function: {
        NameBinding binding;
        binding.kind = info.kind == TargetInfo::Kind::Function
                           ? NameBinding::Kind::FunctionSet
                           : NameBinding::Kind::Symbol;
        binding.target = info.target_name;
        binding.declared_namespace = decl->namespace_prefix;
        add_name_binding(scope, local_name, std::move(binding));
        return;
    }
    case TargetInfo::Kind::SingletonFunction: {
        NameBinding binding;
        binding.kind = NameBinding::Kind::SingletonFunction;
        binding.target = info.target_name;
        binding.functions = info.functions;
        binding.declared_namespace = decl->namespace_prefix;
        add_name_binding(scope, local_name, std::move(binding));
        return;
    }
    case TargetInfo::Kind::Method:
    case TargetInfo::Kind::SingletonMethod: {
        NameBinding binding;
        binding.kind = info.kind == TargetInfo::Kind::Method
                           ? NameBinding::Kind::MethodSet
                           : NameBinding::Kind::SingletonMethod;
        binding.target = info.target_name;
        binding.owner_class = info.owner_class;
        binding.methods = info.methods;
        binding.declared_namespace = decl->namespace_prefix;
        add_name_binding(scope, local_name, std::move(binding));
        return;
    }
    case TargetInfo::Kind::Field: {
        NameBinding binding;
        binding.kind = NameBinding::Kind::Field;
        binding.target = info.target_name;
        binding.owner_class = info.owner_class;
        binding.field = info.field;
        binding.declared_namespace = decl->namespace_prefix;
        add_name_binding(scope, local_name, std::move(binding));
        return;
    }
    case TargetInfo::Kind::None:
        break;
    }
}

void Checker::check_alias_decl(const AliasDeclPtr& decl, LookupScope& scope,
                               const std::string& local_name) {
    if (!decl) return;
    if (scope.alias_names.count(local_name)) {
        error("E_SEMA_ALIAS_REDEFINITION", decl->location,
              "alias name '" + local_name +
                  "' is already declared in this scope; an alias name cannot "
                  "be overloaded or declared twice");
        return;
    }
    // Mark the name before resolving the target so a second declaration is
    // still a duplicate even when this one's target is invalid.
    scope.alias_names.insert(local_name);
    TargetInfo info;
    if (!resolve_alias_target(decl->target, decl->namespace_prefix, info) ||
        info.kind == TargetInfo::Kind::None) {
        error("E_SEMA_ALIAS_TARGET", decl->location,
              "alias target '" + decl->target + "' was not found");
        return;
    }
    if (info.kind == TargetInfo::Kind::Special) {
        error("E_SEMA_ALIAS_CTOR_DTOR_OPERATOR", decl->location,
              "alias cannot target a constructor, destructor or operator");
        return;
    }
    if (decl->has_signature) {
        if (info.kind != TargetInfo::Kind::Function &&
            info.kind != TargetInfo::Kind::SingletonFunction &&
            info.kind != TargetInfo::Kind::Method &&
            info.kind != TargetInfo::Kind::SingletonMethod) {
            error("E_SEMA_ALIAS_SIGNATURE", decl->location,
                  "an alias signature is only allowed for a function or method "
                  "overload set; '" + decl->target +
                      "' is not an overloadable target");
            return;
        }
        std::vector<TypePtr> params;
        resolve_signature_params(decl->signature, &params, decl->location);
        if (info.kind == TargetInfo::Kind::Function ||
            info.kind == TargetInfo::Kind::SingletonFunction) {
            if (decl->signature.is_const) {
                error("E_SEMA_ALIAS_NO_MATCH", decl->location,
                      "no overload of '" + decl->target +
                          "' matches the alias signature (a free function has "
                          "no const receiver)");
                return;
            }
            std::vector<FunctionInfo> matches;
            for (const FunctionInfo& function : info.functions) {
                if (same_signature_list(function.param_types, params)) {
                    matches.push_back(function);
                }
            }
            if (matches.empty()) {
                error("E_SEMA_ALIAS_NO_MATCH", decl->location,
                      "no overload of '" + decl->target +
                          "' matches the alias signature");
                return;
            }
            if (matches.size() > 1) {
                error("E_SEMA_ALIAS_AMBIGUOUS", decl->location,
                      "the alias signature matches more than one overload of '" +
                          decl->target + "'");
                return;
            }
            NameBinding binding;
            binding.kind = NameBinding::Kind::SingletonFunction;
            binding.functions = std::move(matches);
            binding.target = binding.functions.front().decl
                                 ? binding.functions.front().decl->name
                                 : decl->target;
            binding.from_alias = true;
            binding.declared_namespace = decl->namespace_prefix;
            add_name_binding(scope, local_name, std::move(binding));
            return;
        }
        std::vector<MethodInfo> matches;
        for (const MethodInfo& method : info.methods) {
            if (method.is_const != decl->signature.is_const) continue;
            if (same_signature_list(method.param_types, params)) {
                matches.push_back(method);
            }
        }
        if (matches.empty()) {
            error("E_SEMA_ALIAS_NO_MATCH", decl->location,
                  "no overload of '" + decl->target +
                      "' matches the alias signature");
            return;
        }
        if (matches.size() > 1) {
            error("E_SEMA_ALIAS_AMBIGUOUS", decl->location,
                  "the alias signature matches more than one method overload of '" +
                      decl->target + "'");
            return;
        }
        NameBinding binding;
        binding.kind = NameBinding::Kind::SingletonMethod;
        binding.methods = std::move(matches);
        binding.owner_class = info.owner_class;
        binding.target = info.target_name;
        binding.from_alias = true;
        binding.declared_namespace = decl->namespace_prefix;
        add_name_binding(scope, local_name, std::move(binding));
        return;
    }

    NameBinding binding;
    binding.from_alias = true;
    binding.declared_namespace = decl->namespace_prefix;
    binding.target = info.target_name;
    switch (info.kind) {
    case TargetInfo::Kind::Type: {
        TypeBinding type_binding;
        type_binding.target_type = info.alias_type;
        type_binding.target_name = info.type_target;
        scope.types[local_name] = std::move(type_binding);
        return;
    }
    case TargetInfo::Kind::Namespace:
        binding.kind = NameBinding::Kind::NamespaceImport;
        break;
    case TargetInfo::Kind::EnumConstant:
    case TargetInfo::Kind::Symbol:
        binding.kind = NameBinding::Kind::Symbol;
        break;
    case TargetInfo::Kind::Function:
        binding.kind = NameBinding::Kind::FunctionSet;
        break;
    case TargetInfo::Kind::SingletonFunction:
        binding.kind = NameBinding::Kind::SingletonFunction;
        binding.functions = info.functions;
        break;
    case TargetInfo::Kind::Method:
        binding.kind = NameBinding::Kind::MethodSet;
        binding.owner_class = info.owner_class;
        binding.methods = info.methods;
        break;
    case TargetInfo::Kind::SingletonMethod:
        binding.kind = NameBinding::Kind::SingletonMethod;
        binding.owner_class = info.owner_class;
        binding.methods = info.methods;
        break;
    case TargetInfo::Kind::Field:
        binding.kind = NameBinding::Kind::Field;
        binding.owner_class = info.owner_class;
        binding.field = info.field;
        break;
    case TargetInfo::Kind::Special:
    case TargetInfo::Kind::None:
        return;
    }
    add_name_binding(scope, local_name, std::move(binding));
}

void Checker::process_class_declaration_scope(ClassInfo& info, bool type_pass) {
    if (!info.decl) return;
    const auto& usings = info.decl->usings;
    const auto& aliases = info.decl->aliases;
    auto before = [](const SourceLocation& a, const SourceLocation& b) {
        if (a.line != b.line) return a.line < b.line;
        return a.column < b.column;
    };
    std::size_t using_index = 0;
    std::size_t alias_index = 0;
    while (using_index < usings.size() || alias_index < aliases.size()) {
        const bool take_using =
            alias_index >= aliases.size() ||
            (using_index < usings.size() &&
             !before(aliases[alias_index]->location,
                     usings[using_index]->location));
        if (take_using) {
            const UsingDeclPtr& decl = usings[using_index++];
            if (!decl || decl->checked) continue;
            bool process = !type_pass;
            if (type_pass) {
                if (decl->is_alias_form) {
                    process = true;
                } else {
                    TargetInfo target_info;
                    if (resolve_alias_target(decl->target_name,
                                             decl->namespace_prefix,
                                             target_info) &&
                        (target_info.kind == TargetInfo::Kind::Type ||
                         target_info.kind == TargetInfo::Kind::Namespace)) {
                        process = true;
                    }
                }
            }
            if (!process) continue;
            check_using_decl(decl, info.scope, last_component(decl->name));
            decl->checked = true;
        } else {
            const AliasDeclPtr& decl = aliases[alias_index++];
            if (!decl || decl->checked) continue;
            bool process = !type_pass;
            if (type_pass && !decl->has_signature) {
                TargetInfo target_info;
                if (resolve_alias_target(decl->target, decl->namespace_prefix,
                                         target_info) &&
                    (target_info.kind == TargetInfo::Kind::Type ||
                     target_info.kind == TargetInfo::Kind::Namespace)) {
                    process = true;
                }
            }
            if (!process) continue;
            check_alias_decl(decl, info.scope, last_component(decl->name));
            decl->checked = true;
        }
    }
}

const Field* Checker::find_class_field(const ClassInfo& info,
                                       const std::string& name) const {
    const std::vector<Field>& fields =
        info.decl->all_fields.empty() ? info.decl->fields : info.decl->all_fields;
    for (const Field& field : fields) {
        if (field.name == name) return &field;
    }
    // RC-DEC-08: a class-scope field alias, or a using/alias that targets this
    // class's field, is a transparent member name. A field alias targeting a
    // base-class field is inherited like the field itself.
    auto owner_ok = [&](const std::string& owner) {
        return owner == info.decl->name ||
               class_derives_from(info.decl->name, owner);
    };
    auto own = info.scope.names.find(name);
    if (own != info.scope.names.end() &&
        own->second.kind == NameBinding::Kind::Field &&
        owner_ok(own->second.owner_class)) {
        return &own->second.field;
    }
    const NameBinding* binding = find_name_binding_ptr(name);
    if (binding && binding->kind == NameBinding::Kind::Field &&
        owner_ok(binding->owner_class)) {
        return &binding->field;
    }
    return nullptr;
}

const Field* Checker::find_own_class_field(const ClassInfo& info,
                                           const std::string& name) const {
    for (const Field& field : info.decl->fields) {
        if (field.name == name) return &field;
    }
    return nullptr;
}

const std::vector<Checker::MethodInfo>* Checker::find_class_methods(
    const ClassInfo& info, const std::string& name) const {
    auto it = info.methods.find(name);
    if (it != info.methods.end() && !it->second.empty()) return &it->second;
    // RC-DEC-08: class-scope method aliases (or a using/alias targeting this
    // class's method) resolve to the target overload set. A base-class method
    // alias is inherited by derived receivers.
    auto owner_ok = [&](const std::string& owner) {
        return owner == info.decl->name ||
               class_derives_from(info.decl->name, owner);
    };
    auto own = info.scope.names.find(name);
    if (own != info.scope.names.end() &&
        (own->second.kind == NameBinding::Kind::MethodSet ||
         own->second.kind == NameBinding::Kind::SingletonMethod) &&
        owner_ok(own->second.owner_class)) {
        return &own->second.methods;
    }
    const NameBinding* binding = find_name_binding_ptr(name);
    if (binding &&
        (binding->kind == NameBinding::Kind::MethodSet ||
         binding->kind == NameBinding::Kind::SingletonMethod) &&
        owner_ok(binding->owner_class)) {
        return &binding->methods;
    }
    return nullptr;
}

bool Checker::class_has_method_named(const ClassInfo& info, const std::string& name) const {
    return find_class_methods(info, name) != nullptr;
}

bool Checker::access_allowed(Access access, const std::string& owner) const {
    if (access == Access::Public) return true;
    if (current_class_.empty()) return false;
    if (current_class_ == owner) return true;
    if (access == Access::Protected) return class_derives_from(current_class_, owner);
    return false;
}

bool Checker::class_derives_from(const std::string& derived,
                                 const std::string& base) const {
    if (derived == base) return true;
    std::string current = derived;
    for (int guard = 0; guard < 64; ++guard) {
        auto it = classes_.find(current);
        if (it == classes_.end() || !it->second.decl) return false;
        if (!it->second.decl->has_base) return false;
        current = it->second.decl->base_name;
        if (current == base) return true;
    }
    return false;
}

bool Checker::struct_derives_from(const std::string& derived,
                                  const std::string& base) const {
    if (derived == base) return true;
    std::string current = derived;
    for (int guard = 0; guard < 64; ++guard) {
        auto it = structs_.find(current);
        if (it == structs_.end() || !it->second) {
            auto declaration_it = struct_decls_.find(current);
            if (declaration_it == struct_decls_.end() ||
                !declaration_it->second) {
                return false;
            }
            it = struct_decls_.find(current);
        }
        if (!it->second->has_base) return false;
        current = it->second->base_name;
        if (current == base) return true;
    }
    return false;
}

bool Checker::struct_base_relationship(const TypePtr& from,
                                       const TypePtr& to) const {
    if (!from || !to || from->kind != TypeKind::Struct ||
        to->kind != TypeKind::Struct) {
        return false;
    }
    if (from->name == to->name) return false;
    return struct_derives_from(from->name, to->name);
}

bool Checker::class_path(const std::string& derived, const std::string& base,
                         std::vector<const ClassInfo*>* path) const {
    if (path) path->clear();
    std::string current = derived;
    for (int guard = 0; guard < 64; ++guard) {
        auto it = classes_.find(current);
        if (it == classes_.end() || !it->second.decl) return false;
        if (path) path->push_back(&it->second);
        if (current == base) return true;
        if (!it->second.decl->has_base) return false;
        current = it->second.decl->base_name;
    }
    return false;
}

bool Checker::member_access_allowed(Access access, const std::string& owner,
                                    const std::string& object_class) const {
    if (current_class_ == owner) return true;
    std::vector<const ClassInfo*> path;
    if (!class_path(object_class, owner, &path)) return false;
    const bool in_derived_context =
        !current_class_.empty() &&
        (current_class_ == object_class ||
         class_derives_from(current_class_, object_class));
    if (in_derived_context) {
        if (access == Access::Private) return false;
        if (current_class_ == object_class) return true;
        for (std::size_t i = 0; i + 1 < path.size(); ++i) {
            if (path[i]->decl->base_access == Access::Private) return false;
        }
        return true;
    }
    if (access != Access::Public) return false;
    for (std::size_t i = 0; i + 1 < path.size(); ++i) {
        if (path[i]->decl->base_access != Access::Public) return false;
    }
    return true;
}

bool Checker::base_conversion_allowed(const std::string& derived,
                                      const std::string& base) const {
    if (derived == base) return true;
    if (!class_derives_from(derived, base)) return false;
    std::vector<const ClassInfo*> path;
    if (!class_path(derived, base, &path) || path.size() < 2) return false;
    if (current_class_ == derived) return true;
    const bool further_derived =
        !current_class_.empty() && class_derives_from(current_class_, derived);
    if (further_derived) {
        for (std::size_t i = 0; i + 1 < path.size(); ++i) {
            if (path[i]->decl->base_access == Access::Private) return false;
        }
        return true;
    }
    for (std::size_t i = 0; i + 1 < path.size(); ++i) {
        if (path[i]->decl->base_access != Access::Public) return false;
    }
    return true;
}

bool Checker::class_base_relationship(const TypePtr& from, const TypePtr& to,
                                      bool explicit_cast) const {
    if (!from || !to || from->kind != TypeKind::Class ||
        to->kind != TypeKind::Class) {
        return false;
    }
    if (from->name == to->name) return true;
    if (class_derives_from(from->name, to->name)) {
        return base_conversion_allowed(from->name, to->name);
    }
    if (explicit_cast && class_derives_from(to->name, from->name)) {
        return base_conversion_allowed(to->name, from->name);
    }
    return false;
}

std::string Checker::signature_type_key(const TypePtr& type) const {
    if (!type) return "?";
    std::string text = type->is_const ? "const " : "";
    switch (type->kind) {
    case TypeKind::Pointer:
        return text + "ptr(" + signature_type_key(type->element) + ")";
    case TypeKind::Reference:
        return text + (type->is_rvalue ? "rref(" : "ref(") +
               signature_type_key(type->element) + ")";
    case TypeKind::Array:
        return text + "arr[" + std::to_string(type->array_size) + "](" +
               signature_type_key(type->element) + ")";
    case TypeKind::Function: {
        text += "fn(" + signature_type_key(type->element) + ")->(";
        for (const TypePtr& param : type->params) {
            text += signature_type_key(param) + ",";
        }
        return text + ")";
    }
    case TypeKind::Class: return text + "class:" + type->name;
    case TypeKind::Struct: return text + "struct:" + type->name;
    case TypeKind::Enum: return text + "enum:" + type->name;
    case TypeKind::Named: return text + "named:" + type->name;
    case TypeKind::Nominal: return text + "nominal:" + type->name;
    case TypeKind::Void: return text + "void";
    case TypeKind::Bool: return text + "bool";
    case TypeKind::Char: return text + (type->is_unsigned ? "uchar" : "char");
    case TypeKind::Short: return text + (type->is_unsigned ? "ushort" : "short");
    case TypeKind::Int: return text + (type->is_unsigned ? "uint" : "int");
    case TypeKind::Long: return text + (type->is_unsigned ? "ulong" : "long");
    case TypeKind::Float: return text + "float";
    case TypeKind::Double: return text + "double";
    case TypeKind::Null: return text + "null";
    case TypeKind::Auto: return text + "auto";
    }
    return text + "?";
}

std::string Checker::method_signature_key(const std::vector<TypePtr>& params,
                                          bool is_const) const {
    std::string key = is_const ? "const|" : "|";
    for (const TypePtr& param : params) {
        key += signature_type_key(param);
        key += ";";
    }
    return key;
}

bool Checker::class_default_constructible(const ClassInfo& info) const {
    if (!info.decl) return false;
    if (!info.ctors.empty()) {
        for (const MethodInfo& ctor : info.ctors) {
            if (ctor.param_types.empty()) return true;
        }
        return false;
    }
    for (const Field& field : info.decl->fields) {
        if (field.is_const || field.type->kind == TypeKind::Reference) return false;
        // M1D-B2b: a by-value class field must itself be default
        // constructible for the implicit default constructor to exist. The
        // same rule applies to every element of a class-array field (each
        // element is default-constructed).
        if (field.type &&
            (field.type->kind == TypeKind::Class ||
             is_class_object_array(field.type))) {
            const TypePtr element = field.type->kind == TypeKind::Class
                                        ? field.type
                                        : class_array_element(field.type);
            if (!element) return false;
            auto field_class_it = classes_.find(element->name);
            if (field_class_it == classes_.end() ||
                field_class_it->second.decl == info.decl ||
                !field_class_it->second.checked ||
                !class_default_constructible(field_class_it->second)) {
                return false;
            }
        }
        // M1D-B2b: a struct field that stores class objects by value needs
        // every contained class field to be default constructible for the
        // containing class's implicit default constructor to exist.
        if (field.type && field.type->kind != TypeKind::Class &&
            !is_class_object_array(field.type) &&
            type_contains_class_field(field.type) &&
            !struct_default_constructible(field.type)) {
            return false;
        }
    }
    if (info.decl->has_base) {
        const ClassInfo* base = find_class(info.decl->base_name);
        return base && class_default_constructible(*base);
    }
    return true;
}

bool Checker::type_contains_class_field(const TypePtr& type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Class:
        return true;
    case TypeKind::Array:
        return type_contains_class_field(type->element);
    case TypeKind::Nominal:
        return type->element && type_contains_class_field(type->element);
    case TypeKind::Struct: {
        auto it = structs_.find(type->name);
        if (it == structs_.end() || !it->second) return false;
        for (const Field& field : it->second->fields) {
            if (type_contains_class_field(field.type)) return true;
        }
        return false;
    }
    default:
        // Pointers, references, function values and scalars do not store a
        // class object by value.
        return false;
    }
}

bool Checker::class_default_ctor_accessible(const ClassInfo& info) const {
    if (!info.decl) return false;
    if (!class_default_constructible(info)) return false;
    if (!info.ctors.empty()) {
        for (const MethodInfo& ctor : info.ctors) {
            if (!ctor.param_types.empty()) continue;
            if (ctor.decl && ctor.decl->is_deleted) return false;
            return access_allowed(ctor.access, info.decl->name);
        }
        return false;
    }
    if (info.decl->has_base) {
        const ClassInfo* base = find_class(info.decl->base_name);
        if (!base || !class_default_ctor_accessible(*base)) return false;
    }
    for (const Field& field : info.decl->fields) {
        if (!field.type) continue;
        if (field.type->kind == TypeKind::Class ||
            is_class_object_array(field.type)) {
            const TypePtr element = field.type->kind == TypeKind::Class
                                        ? field.type
                                        : class_array_element(field.type);
            if (!element) return false;
            auto it = classes_.find(element->name);
            if (it == classes_.end() || !it->second.decl ||
                !class_default_ctor_accessible(it->second)) {
                return false;
            }
        } else if (field.type->kind != TypeKind::Reference &&
                   type_contains_class_field(field.type)) {
            if (!struct_default_constructible(field.type)) return false;
        }
    }
    return true;
}

bool Checker::struct_default_constructible(const TypePtr& type) const {
    if (!type) return true;
    std::unordered_set<std::string> visiting;
    std::function<bool(const TypePtr&)> check =
        [&](const TypePtr& current) -> bool {
        if (!current) return true;
        switch (current->kind) {
        case TypeKind::Array:
            return check(current->element);
        case TypeKind::Nominal:
            return check(current->element);
        case TypeKind::Class: {
            auto it = classes_.find(current->name);
            if (it == classes_.end() || !it->second.decl ||
                !it->second.decl->complete || !it->second.checked) {
                return false;
            }
            if (it->second.decl->is_abstract) return false;
            return class_default_ctor_accessible(it->second);
        }
        case TypeKind::Struct: {
            auto it = structs_.find(current->name);
            if (it == structs_.end() || !it->second ||
                !it->second->complete) {
                return false;
            }
            if (!visiting.insert(current->name).second) return false;
            for (const Field& field : it->second->fields) {
                if (!type_contains_class_field(field.type)) continue;
                if (!check(field.type)) {
                    visiting.erase(current->name);
                    return false;
                }
            }
            visiting.erase(current->name);
            return true;
        }
        default:
            return true;
        }
    };
    return check(type);
}

bool Checker::check_default_construction(const TypePtr& type,
                                         const SourceLocation& location,
                                         const std::string& context) {
    if (!type_contains_class_field(type)) return true;
    if (struct_default_constructible(type)) return true;
    error("E_SEMA_CLASS_DEFAULT_CTOR", location,
          "default construction of " + context +
              " requires every class field to have an accessible default "
              "constructor");
    return false;
}

void Checker::fill_class_field_specials(Field& field) {
    if (!field.type) return;
    const bool class_field = field.type->kind == TypeKind::Class;
    const bool class_array_field = is_class_object_array(field.type);
    if (!class_field && !class_array_field) return;
    const TypePtr element =
        class_field ? field.type : class_array_element(field.type);
    if (!element) return;
    auto field_class_it = classes_.find(element->name);
    if (field_class_it == classes_.end() || !field_class_it->second.decl ||
        !field_class_it->second.checked) {
        return;
    }
    const ClassInfo& field_class = field_class_it->second;
    field.copy_ctor = select_field_copy_constructor(field_class, false);
    field.const_copy_ctor = select_field_copy_constructor(field_class, true);
    field.move_ctor = select_field_move_constructor(field_class, false);
    field.const_move_ctor =
        select_field_move_constructor(field_class, true);
    std::vector<const MethodInfo*> copies;
    std::vector<const MethodInfo*> moves;
    collect_assignment_operators(field_class, &copies, &moves);
    field.has_copy_assign = !copies.empty();
    field.has_move_assign = !moves.empty();
    const MethodInfo* copy_assign =
        select_assignment_operator(copies, false);
    const MethodInfo* const_copy_assign =
        select_assignment_operator(copies, true);
    const MethodInfo* move_assign = select_assignment_operator(moves, false);
    const MethodInfo* const_move_assign =
        select_assignment_operator(moves, true);
    field.copy_assign = copy_assign ? copy_assign->decl : nullptr;
    field.const_copy_assign =
        const_copy_assign ? const_copy_assign->decl : nullptr;
    field.move_assign = move_assign ? move_assign->decl : nullptr;
    field.const_move_assign =
        const_move_assign ? const_move_assign->decl : nullptr;
}

bool Checker::check_class_field_initializer(const Field& field,
                                            const ExprPtr& value,
                                            const SourceLocation& location) {
    if (!value) return true;
    if (!field.type || field.type->kind != TypeKind::Class) return true;
    if (value->kind == ExprKind::InitList) {
        error("E_SEMA_CLASS_INIT", location,
              "class field '" + field.name +
                  "' cannot be initialized from an initializer list");
        return false;
    }
    TypePtr actual = check_expr(value, field.type);
    auto class_it = classes_.find(field.type->name);
    if (class_it == classes_.end() || !class_it->second.decl ||
        !class_it->second.checked) {
        error("E_SEMA_INCOMPLETE_TYPE", location,
              "class '" + field.type->name + "' is incomplete");
        return false;
    }
    TypePtr source = strip_reference(actual);
    if (!source || source->kind != TypeKind::Class ||
        source->name != field.type->name) {
        // RC-EXP-06 phase 2b: aggregate/member copy-initialization uses one
        // non-explicit user-defined conversion.
        if (apply_user_conversion(value, field.type, false, location)) {
            actual = value->type;
            source = strip_reference(actual);
        }
    }
    if (!source || source->kind != TypeKind::Class ||
        source->name != field.type->name) {
        error("E_SEMA_INITIALIZER_TYPE", location,
              "class field '" + field.name + "' requires a class '" +
                  field.type->name + "' value");
        return false;
    }
    if (!choose_class_copy_constructor(class_it->second, value,
                                       field.type->name, location, nullptr,
                                       nullptr, nullptr)) {
        return false;
    }
    const bool lvalue = is_lvalue(value);
    value->value_copy_source_checked = true;
    value->value_copy_source_const =
        lvalue ? is_const_lvalue(value)
               : (value->type && value->type->is_const);
    value->value_copy_source_rvalue = !lvalue;
    return true;
}

bool Checker::check_class_array_field_initializer(
    const Field& field, const ExprPtr& value, const SourceLocation& location) {
    if (!value || !field.type || !is_class_object_array(field.type)) return true;
    const TypePtr element = field.type->element;
    auto class_it = classes_.find(element->name);
    if (class_it == classes_.end() || !class_it->second.decl ||
        !class_it->second.checked) {
        error("E_SEMA_INCOMPLETE_TYPE", location,
              "class array field '" + field.name +
                  "' has an incomplete class type '" + element->name + "'");
        return false;
    }
    const ClassInfo& field_class = class_it->second;
    if (value->kind != ExprKind::InitList) {
        error("E_SEMA_CLASS_INIT", location,
              "class array field '" + field.name +
                  "' must be initialized with an initializer list of class "
                  "values");
        return false;
    }
    std::vector<bool> supplied;
    int64_t required = 0;
    if (!resolve_array_initializer_designators(
            value, field.type->array_size,
            "class array field '" + field.name + "'", &supplied, &required)) {
        return false;
    }
    for (std::size_t i = 0; i < value->args.size(); ++i) {
        const ExprPtr& item = value->args[i];
        if (!item ||
            (item->kind == ExprKind::NullLiteral && item->null_value)) {
            error("E_SEMA_INITIALIZER_TYPE",
                  item ? item->location : location,
                  "class array field '" + field.name +
                      "' element requires a class '" + element->name +
                      "' value");
            return false;
        }
        if (item->kind == ExprKind::InitList) {
            error("E_SEMA_CLASS_INIT", item->location,
                  "class array field '" + field.name +
                      "' element cannot be initialized from an initializer "
                      "list");
            return false;
        }
        TypePtr actual = check_expr(item, element);
        TypePtr source = strip_reference(actual);
        if (!source || source->kind != TypeKind::Class ||
            source->name != element->name) {
            if (apply_user_conversion(item, element, false,
                                      item->location)) {
                actual = item->type;
                source = strip_reference(actual);
            }
        }
        if (!source || source->kind != TypeKind::Class ||
            source->name != element->name) {
            error("E_SEMA_INITIALIZER_TYPE", item->location,
                  "class array field '" + field.name +
                      "' requires a class '" + element->name + "' value");
            return false;
        }
        const bool lvalue = is_lvalue(item);
        const bool source_const =
            lvalue ? is_const_lvalue(item)
                   : (item->type && item->type->is_const);
        const bool source_rvalue = !lvalue;
        const bool field_source_const =
            source_const || field.type->is_const || field.is_const ||
            element->is_const;
        const bool field_moving = source_rvalue && !field_source_const;
        FunctionDeclPtr selected;
        if (field_moving) {
            selected = field.move_ctor;
        } else if (source_rvalue) {
            selected = field.const_move_ctor;
            if (!selected) selected = field.const_copy_ctor;
        } else {
            selected = field_source_const ? field.const_copy_ctor
                                          : field.copy_ctor;
        }
        if (selected) {
            if (selected->is_deleted) {
                error("E_SEMA_DELETED_FUNCTION", item->location,
                      "use of deleted copy/move constructor of class '" +
                          element->name + "' for class array field '" +
                          field.name + "'");
                return false;
            }
            if (!access_allowed(selected->access, field_class.decl->name)) {
                error("E_SEMA_ACCESS", item->location,
                      "copy/move constructor of class '" + element->name +
                          "' for class array field '" + field.name +
                          "' is not accessible here");
                return false;
            }
        } else {
            const bool has_user_copy =
                field.copy_ctor || field.const_copy_ctor;
            if (!field_moving && has_user_copy) {
                error("E_SEMA_OVERLOAD_UNRESOLVED", item->location,
                      "no usable copy constructor of class '" +
                          element->name + "' for class array field '" +
                          field.name + "'");
                return false;
            }
            if (field_moving) {
                if (!implicit_field_move_constructible(field_class, false)) {
                    error("E_SEMA_CLASS_INIT", item->location,
                          "implicit move of class array field '" +
                              field.name +
                              "' cannot move one of its element class's "
                              "fields");
                    return false;
                }
            } else if (!implicit_field_copy_constructible(
                           field_class, field_source_const)) {
                error("E_SEMA_CLASS_INIT", item->location,
                      "implicit copy of class array field '" + field.name +
                          "' cannot copy one of its element class's fields");
                return false;
            }
        }
        item->value_copy_source_checked = true;
        item->value_copy_source_const = source_const;
        item->value_copy_source_rvalue = source_rvalue;
    }
    for (int64_t k = 0; k < field.type->array_size; ++k) {
        if (k < static_cast<int64_t>(supplied.size()) && supplied[k]) continue;
        if (!check_default_construction(
                element, value->location,
                "omitted element of class array field '" + field.name + "'")) {
            return false;
        }
    }
    return true;
}

bool Checker::resolve_array_initializer_designators(
    const ExprPtr& init, int64_t element_count, const std::string& label,
    std::vector<bool>* supplied, int64_t* required_size) {
    if (required_size) *required_size = 0;
    if (!init || init->kind != ExprKind::InitList) return false;
    while (init->designators.size() < init->args.size()) {
        init->designators.push_back(InitDesignator{});
    }
    if (init->designators.size() > init->args.size()) {
        init->designators.resize(init->args.size());
    }
    std::vector<bool> selected;
    int64_t next_positional = 0;
    int64_t max_target = -1;
    bool seen_designator = false;
    for (std::size_t i = 0; i < init->args.size(); ++i) {
        InitDesignator& designator = init->designators[i];
        int64_t target = -1;
        switch (designator.kind) {
        case InitDesignator::Kind::Positional:
            if (seen_designator) {
                error("E_SEMA_DESIGNATOR_MIX", designator.location,
                      "positional initializer elements cannot follow a "
                      "designated element in " + label);
                return false;
            }
            target = next_positional++;
            break;
        case InitDesignator::Kind::Field:
            error("E_SEMA_DESIGNATOR_TARGET", designator.location,
                  "field designator '." + designator.field +
                      "' cannot initialize an array element in " + label);
            return false;
        case InitDesignator::Kind::Index: {
            seen_designator = true;
            if (!designator.index_resolved) {
                TypePtr index_type = check_expr(designator.index);
                if (!index_type || !is_integer(index_type) ||
                    is_bool(index_type)) {
                    error("E_SEMA_DESIGNATOR_INDEX", designator.location,
                          "array designator index must be an integer "
                          "constant expression in " + label);
                    return false;
                }
                int64_t value = 0;
                if (!const_int_value(designator.index, value)) {
                    error("E_SEMA_DESIGNATOR_INDEX", designator.location,
                          "array designator index is not a compile-time "
                          "constant expression in " + label);
                    return false;
                }
                designator.index_value = value;
                designator.index_resolved = true;
            }
            target = designator.index_value;
            if (target < 0) {
                error("E_SEMA_DESIGNATOR_RANGE", designator.location,
                      "negative array designator index " +
                          std::to_string(target) + " in " + label);
                return false;
            }
            break;
        }
        }
        if (target < 0) {
            error("E_SEMA_DESIGNATOR_RANGE", designator.location,
                  "invalid array designator in " + label);
            return false;
        }
        if (element_count >= 0 && target >= element_count) {
            if (designator.kind == InitDesignator::Kind::Positional) {
                error("E_SEMA_INIT_TOO_MANY", init->location,
                      "too many elements in " + label);
            } else {
                error("E_SEMA_DESIGNATOR_RANGE", designator.location,
                      "array designator index " + std::to_string(target) +
                          " is out of range for " + label);
            }
            return false;
        }
        if (static_cast<int64_t>(selected.size()) <= target) {
            selected.resize(static_cast<std::size_t>(target) + 1, false);
        }
        if (selected[static_cast<std::size_t>(target)]) {
            error("E_SEMA_DESIGNATOR_DUPLICATE", designator.location,
                  "duplicate array designator index " +
                      std::to_string(target) + " in " + label);
            return false;
        }
        selected[static_cast<std::size_t>(target)] = true;
        designator.target_index = target;
        if (target > max_target) max_target = target;
    }
    if (element_count >= 0) {
        selected.resize(static_cast<std::size_t>(element_count), false);
    }
    if (supplied) *supplied = selected;
    if (required_size) *required_size = max_target + 1;
    return true;
}

bool Checker::initializer_array_bound(const ExprPtr& init, int64_t& bound) {
    bool ok = resolve_array_initializer_designators(
        init, -1, "array initializer", nullptr, &bound);
    return ok;
}

bool Checker::resolve_struct_initializer_designators(
    const TypePtr& struct_type, const ExprPtr& init,
    const std::vector<Field>& fields) {
    if (!init || init->kind != ExprKind::InitList) return false;
    const std::string label =
        "struct '" + (struct_type ? struct_type->name : std::string("?")) + "'";
    while (init->designators.size() < init->args.size()) {
        init->designators.push_back(InitDesignator{});
    }
    if (init->designators.size() > init->args.size()) {
        init->designators.resize(init->args.size());
    }
    std::vector<bool> selected(fields.size(), false);
    int64_t next_positional = 0;
    bool seen_designator = false;
    for (std::size_t i = 0; i < init->args.size(); ++i) {
        InitDesignator& designator = init->designators[i];
        int64_t target = -1;
        switch (designator.kind) {
        case InitDesignator::Kind::Positional:
            if (seen_designator) {
                error("E_SEMA_DESIGNATOR_MIX", designator.location,
                      "positional initializer elements cannot follow a "
                      "designated element in " + label);
                return false;
            }
            target = next_positional++;
            break;
        case InitDesignator::Kind::Index:
            error("E_SEMA_DESIGNATOR_TARGET", designator.location,
                  "array index designator cannot initialize a field of " +
                      label);
            return false;
        case InitDesignator::Kind::Field: {
            seen_designator = true;
            for (std::size_t j = 0; j < fields.size(); ++j) {
                if (fields[j].name == designator.field) {
                    target = static_cast<int64_t>(j);
                    break;
                }
            }
            if (target < 0) {
                if (designator.field == "base") {
                    error("E_SEMA_DESIGNATOR_BASE", designator.location,
                          "designated initialization of a base subobject "
                          "('.base = ...') is not supported in " + label);
                } else {
                    error("E_SEMA_DESIGNATOR_UNKNOWN", designator.location,
                          "unknown field '." + designator.field +
                              "' in " + label);
                }
                return false;
            }
            break;
        }
        }
        if (target < 0 || target >= static_cast<int64_t>(fields.size())) {
            if (designator.kind == InitDesignator::Kind::Positional) {
                error("E_SEMA_INIT_TOO_MANY", init->location,
                      "too many fields in initializer for " + label);
            } else {
                error("E_SEMA_DESIGNATOR_RANGE", designator.location,
                      "designated field index is out of range in " + label);
            }
            return false;
        }
        if (selected[static_cast<std::size_t>(target)]) {
            error("E_SEMA_DESIGNATOR_DUPLICATE", designator.location,
                  "duplicate initializer for field '" +
                      fields[static_cast<std::size_t>(target)].name + "' in " +
                      label);
            return false;
        }
        selected[static_cast<std::size_t>(target)] = true;
        designator.target_index = target;
    }
    return true;
}

bool Checker::check_class_array_variable_initializer(
    const TypePtr& type, const ExprPtr& init, const std::string& label,
    bool global, ClassInfo& info) {
    if (!init || init->kind != ExprKind::InitList) {
        error("E_SEMA_CLASS_INIT", init ? init->location : SourceLocation{},
              "class array '" + label +
                  "' must be initialized with an initializer list or "
                  "default-constructed without an initializer");
        return false;
    }
    if (!is_class_object_array(type) || !type->element) {
        error("E_SEMA_CLASS_INIT", init->location,
              "class array '" + label + "' has no class element type");
        return false;
    }
    if (!resolve_array_initializer_designators(init, type->array_size, label,
                                              nullptr, nullptr)) {
        return false;
    }
    const TypePtr& element = type->element;
    for (std::size_t i = 0; i < init->args.size(); ++i) {
        const ExprPtr& item = init->args[i];
        if (!item ||
            (item->kind == ExprKind::NullLiteral && item->null_value) ||
            item->kind == ExprKind::InitList) {
            error("E_SEMA_CLASS_INIT",
                  item ? item->location : init->location,
                  "class array '" + label +
                      "' element requires a class '" + element->name +
                      "' value");
            return false;
        }
        TypePtr actual = check_expr(item, element);
        TypePtr source = strip_reference(actual);
        if (!source || source->kind != TypeKind::Class ||
            source->name != element->name) {
            if (apply_user_conversion(item, element, false,
                                      item->location)) {
                actual = item->type;
                source = strip_reference(actual);
            }
        }
        if (!source || source->kind != TypeKind::Class ||
            source->name != element->name) {
            error("E_SEMA_INITIALIZER_TYPE", item->location,
                  "class array '" + label + "' requires a class '" +
                      element->name + "' value");
            return false;
        }
        if (global && !global_copy_source_constructed(item)) {
            error("E_SEMA_CLASS_INIT", item->location,
                  "global class array '" + label +
                      "' requires every supplied element source to be already "
                      "constructed: a previously declared module-scope class "
                      "object, its field or class-array element, or a "
                      "class-returning call temporary");
            return false;
        }
        FunctionDeclPtr selected;
        bool source_const = false;
        bool source_rvalue = false;
        if (!choose_class_copy_constructor(info, item, label, item->location,
                                           &selected, &source_const,
                                           &source_rvalue)) {
            return false;
        }
        item->class_copy_checked = true;
        item->class_copy_ctor = selected;
        item->class_copy_source_const = source_const;
        item->class_copy_rvalue = source_rvalue;
        item->value_copy_source_checked = true;
        item->value_copy_source_const = source_const;
        item->value_copy_source_rvalue = source_rvalue;
    }
    return true;
}

bool Checker::check_class_construction_preconditions(
    const ClassInfo& info, const SourceLocation& location,
    const std::string& label) {
    if (info.decl && info.decl->is_abstract) {
        error("E_SEMA_ABSTRACT_CLASS", location,
              "cannot instantiate abstract class '" + label + "'");
        return false;
    }
    if (info.decl && info.decl->has_base) {
        if (!base_destructors_accessible_from_derived(info)) {
            error("E_SEMA_ACCESS", location,
                  "a base destructor of class '" + label +
                      "' is not accessible from the derived class");
            return false;
        }
        if (info.decl->dtor &&
            !access_allowed(info.decl->dtor->access, info.decl->name)) {
            error("E_SEMA_ACCESS", location,
                  "destructor of class '" + label +
                      "' is not accessible here");
            return false;
        }
        return true;
    }
    if (info.has_dtor &&
        !access_allowed(info.dtor.access, info.decl->name)) {
        error("E_SEMA_ACCESS", location,
              "destructor of class '" + label + "' is not accessible here");
        return false;
    }
    return true;
}

bool Checker::check_struct_value_copy(const TypePtr& type, bool source_const,
                                      bool source_rvalue, bool moving,
                                      const SourceLocation& location,
                                      const std::string& context) {
    if (!type_contains_class_field(type)) return true;
    std::function<bool(const TypePtr&, bool, bool, bool)> check =
        [&](const TypePtr& current, bool sc, bool rv, bool mv) -> bool {
        if (!current) return true;
        if (current->kind == TypeKind::Array) {
            const bool element_const =
                current->element && current->element->is_const;
            return check(current->element, sc || element_const, rv, mv);
        }
        if (current->kind == TypeKind::Nominal) {
            return check(current->element, sc, rv, mv);
        }
        if (current->kind != TypeKind::Struct) return true;
        auto struct_it = structs_.find(current->name);
        if (struct_it == structs_.end() || !struct_it->second ||
            !struct_it->second->complete) {
            error("E_SEMA_INCOMPLETE_TYPE", location,
                  "cannot copy incomplete struct '" + current->name + "'");
            return false;
        }
        for (const Field& field : struct_it->second->fields) {
            if (!field.type || !type_contains_class_field(field.type)) {
                continue;
            }
            const bool field_source_const =
                sc || field.type->is_const || field.is_const;
            const bool field_moving = mv && !field_source_const;
            const bool field_rvalue = rv || field_moving;
            if (field.type->kind == TypeKind::Class) {
                auto field_class_it = classes_.find(field.type->name);
                if (field_class_it == classes_.end() ||
                    !field_class_it->second.decl ||
                    !field_class_it->second.checked) {
                    error("E_SEMA_INCOMPLETE_TYPE", location,
                          "class field '" + field.name +
                              "' has an incomplete class type");
                    return false;
                }
                const ClassInfo& field_info = field_class_it->second;
                const FunctionDeclPtr selected =
                    field_moving ? field.move_ctor
                                 : (field_rvalue
                                        ? (field.const_move_ctor
                                               ? field.const_move_ctor
                                               : field.const_copy_ctor)
                                        : (field_source_const
                                               ? field.const_copy_ctor
                                               : field.copy_ctor));
                if (selected) {
                    if (selected->is_deleted) {
                        error("E_SEMA_DELETED_FUNCTION", location,
                              "use of deleted copy/move constructor of class '" +
                                  field.type->name + "' for field '" +
                                  field.name + "' of " + context);
                        return false;
                    }
                    if (!access_allowed(selected->access,
                                        field_info.decl->name)) {
                        error("E_SEMA_ACCESS", location,
                              "copy/move constructor of class '" +
                                  field.type->name + "' for field '" +
                                  field.name + "' is not accessible here");
                        return false;
                    }
                    continue;
                }
                const bool has_user_copy = field.copy_ctor ||
                                           field.const_copy_ctor;
                if (!field_moving && has_user_copy) {
                    error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                          "no usable copy constructor of class '" +
                              field.type->name + "' for field '" +
                              field.name + "' of " + context);
                    return false;
                }
                if (field_moving) {
                    if (!implicit_field_move_constructible(field_info, false)) {
                        error("E_SEMA_CLASS_INIT", location,
                              "implicit move of field '" + field.name +
                                  "' of " + context +
                                  " cannot move one of its class fields");
                        return false;
                    }
                } else if (!implicit_field_copy_constructible(
                               field_info, field_source_const)) {
                    error("E_SEMA_CLASS_INIT", location,
                          "implicit copy of field '" + field.name + "' of " +
                              context +
                              " cannot copy one of its class fields");
                    return false;
                }
                continue;
            }
            if (is_class_object_array(field.type)) {
                const TypePtr element = class_array_element(field.type);
                auto field_class_it = classes_.find(element->name);
                if (field_class_it == classes_.end() ||
                    !field_class_it->second.decl ||
                    !field_class_it->second.checked) {
                    error("E_SEMA_INCOMPLETE_TYPE", location,
                          "class array field '" + field.name +
                              "' has an incomplete class type");
                    return false;
                }
                const ClassInfo& field_info = field_class_it->second;
                const bool element_source_const =
                    field_source_const || (element && element->is_const);
                const bool element_moving = mv && !element_source_const;
                const bool element_rvalue = rv || element_moving;
                const FunctionDeclPtr selected =
                    element_moving
                        ? field.move_ctor
                        : (element_rvalue
                               ? (field.const_move_ctor
                                      ? field.const_move_ctor
                                      : field.const_copy_ctor)
                               : (element_source_const
                                      ? field.const_copy_ctor
                                      : field.copy_ctor));
                if (selected) {
                    if (selected->is_deleted) {
                        error("E_SEMA_DELETED_FUNCTION", location,
                              "use of deleted copy/move constructor of class '" +
                                  element->name + "' for class array field '" +
                                  field.name + "' of " + context);
                        return false;
                    }
                    if (!access_allowed(selected->access,
                                        field_info.decl->name)) {
                        error("E_SEMA_ACCESS", location,
                              "copy/move constructor of class '" +
                                  element->name +
                                  "' for class array field '" + field.name +
                                  "' is not accessible here");
                        return false;
                    }
                    continue;
                }
                const bool has_user_copy = field.copy_ctor ||
                                           field.const_copy_ctor;
                if (!element_moving && has_user_copy) {
                    error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                          "no usable copy constructor of class '" +
                              element->name + "' for class array field '" +
                              field.name + "' of " + context);
                    return false;
                }
                if (element_moving) {
                    if (!implicit_field_move_constructible(field_info, false)) {
                        error("E_SEMA_CLASS_INIT", location,
                              "implicit move of class array field '" +
                                  field.name + "' of " + context +
                                  " cannot move one of its element class's "
                                  "fields");
                        return false;
                    }
                } else if (!implicit_field_copy_constructible(
                               field_info, element_source_const)) {
                    error("E_SEMA_CLASS_INIT", location,
                          "implicit copy of class array field '" +
                              field.name + "' of " + context +
                              " cannot copy one of its element class's fields");
                    return false;
                }
                continue;
            }
            if (!check(field.type, field_source_const, field_rvalue,
                       field_moving)) {
                return false;
            }
        }
        return true;
    };
    return check(type, source_const, source_rvalue, moving);
}

bool Checker::check_struct_value_assign(const TypePtr& type, bool source_const,
                                        bool source_rvalue, bool moving,
                                        const SourceLocation& location,
                                        const std::string& context) {
    if (!type_contains_class_field(type)) return true;
    std::function<bool(const TypePtr&, bool, bool, bool)> check =
        [&](const TypePtr& current, bool sc, bool rv, bool mv) -> bool {
        if (!current) return true;
        if (current->kind == TypeKind::Array) {
            const bool element_const =
                current->element && current->element->is_const;
            return check(current->element, sc || element_const, rv, mv);
        }
        if (current->kind == TypeKind::Nominal) {
            return check(current->element, sc, rv, mv);
        }
        if (current->kind != TypeKind::Struct) return true;
        auto struct_it = structs_.find(current->name);
        if (struct_it == structs_.end() || !struct_it->second ||
            !struct_it->second->complete) {
            error("E_SEMA_INCOMPLETE_TYPE", location,
                  "cannot assign incomplete struct '" + current->name + "'");
            return false;
        }
        for (const Field& field : struct_it->second->fields) {
            if (!field.type || !type_contains_class_field(field.type)) {
                continue;
            }
            const bool field_source_const =
                sc || field.type->is_const || field.is_const;
            const bool field_moving = mv && !field_source_const;
            const bool field_rvalue = rv || field_moving;
            if (field.type->kind == TypeKind::Class) {
                auto field_class_it = classes_.find(field.type->name);
                if (field_class_it == classes_.end() ||
                    !field_class_it->second.decl ||
                    !field_class_it->second.checked) {
                    error("E_SEMA_INCOMPLETE_TYPE", location,
                          "class field '" + field.name +
                              "' has an incomplete class type");
                    return false;
                }
                const ClassInfo& field_info = field_class_it->second;
                FunctionDeclPtr selected;
                bool has_user = false;
                if (field_moving) {
                    selected = field.move_assign;
                    has_user = field.has_move_assign;
                } else {
                    selected = field_source_const ? field.const_copy_assign
                                                  : field.copy_assign;
                    has_user = field.has_copy_assign;
                }
                if (selected) {
                    if (selected->is_deleted) {
                        error("E_SEMA_DELETED_FUNCTION", location,
                              "use of deleted assignment operator of class '" +
                                  field.type->name + "' for field '" +
                                  field.name + "' of " + context);
                        return false;
                    }
                    if (!access_allowed(selected->access,
                                        field_info.decl->name)) {
                        error("E_SEMA_ACCESS", location,
                              "assignment operator of class '" +
                                  field.type->name + "' for field '" +
                                  field.name + "' is not accessible here");
                        return false;
                    }
                    continue;
                }
                if (has_user) {
                    error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                          "no usable assignment operator of class '" +
                              field.type->name + "' for field '" +
                              field.name + "' of " + context);
                    return false;
                }
                if (!implicit_class_assignment_ok(field_info, field_moving,
                                                  field_source_const,
                                                  location)) {
                    return false;
                }
                continue;
            }
            if (is_class_object_array(field.type)) {
                const TypePtr element = class_array_element(field.type);
                auto field_class_it = classes_.find(element->name);
                if (field_class_it == classes_.end() ||
                    !field_class_it->second.decl ||
                    !field_class_it->second.checked) {
                    error("E_SEMA_INCOMPLETE_TYPE", location,
                          "class array field '" + field.name +
                              "' has an incomplete class type");
                    return false;
                }
                const ClassInfo& field_info = field_class_it->second;
                const bool element_source_const =
                    field_source_const || (element && element->is_const);
                const bool element_moving = mv && !element_source_const;
                FunctionDeclPtr selected;
                bool has_user = false;
                if (element_moving) {
                    selected = field.move_assign;
                    has_user = field.has_move_assign;
                } else {
                    selected = element_source_const
                                   ? field.const_copy_assign
                                   : field.copy_assign;
                    has_user = field.has_copy_assign;
                }
                if (selected) {
                    if (selected->is_deleted) {
                        error("E_SEMA_DELETED_FUNCTION", location,
                              "use of deleted assignment operator of class '" +
                                  element->name +
                                  "' for class array field '" + field.name +
                                  "' of " + context);
                        return false;
                    }
                    if (!access_allowed(selected->access,
                                        field_info.decl->name)) {
                        error("E_SEMA_ACCESS", location,
                              "assignment operator of class '" +
                                  element->name +
                                  "' for class array field '" + field.name +
                                  "' is not accessible here");
                        return false;
                    }
                    continue;
                }
                if (has_user) {
                    error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                          "no usable assignment operator of class '" +
                              element->name + "' for class array field '" +
                              field.name + "' of " + context);
                    return false;
                }
                if (!implicit_class_assignment_ok(field_info, element_moving,
                                                  element_source_const,
                                                  location)) {
                    return false;
                }
                continue;
            }
            if (!check(field.type, field_source_const, field_rvalue,
                       field_moving)) {
                return false;
            }
        }
        return true;
    };
    return check(type, source_const, source_rvalue, moving);
}

FunctionDeclPtr Checker::select_field_copy_constructor(const ClassInfo& info,
                                                      bool source_const) const {
    if (!info.decl) return nullptr;
    FunctionDeclPtr best;
    int best_rank = 0;
    for (const MethodInfo& ctor : info.ctors) {
        if (!ctor.decl || ctor.param_types.size() != 1) continue;
        TypePtr param = ctor.param_types[0];
        if (!param || param->kind != TypeKind::Reference || param->is_rvalue ||
            !param->element) {
            continue;
        }
        if (param->element->kind != TypeKind::Class ||
            param->element->name != info.decl->name) {
            continue;
        }
        const bool param_const = param->element->is_const;
        if (source_const && !param_const) continue;
        // A non-const source prefers the non-const reference parameter (rank
        // 3) over the const one (rank 2); a const source can only bind the
        // const parameter. This mirrors conversion_rank for reference params.
        const int rank = source_const ? 3 : (param_const ? 2 : 3);
        if (rank > best_rank) {
            best = ctor.decl;
            best_rank = rank;
        }
    }
    return best;
}

bool Checker::class_has_user_move_constructor(const ClassInfo& info) const {
    if (!info.decl) return false;
    for (const MethodInfo& ctor : info.ctors) {
        if (!ctor.decl || ctor.param_types.size() != 1) continue;
        TypePtr param = ctor.param_types[0];
        if (!param || param->kind != TypeKind::Reference || !param->is_rvalue ||
            !param->element) {
            continue;
        }
        if (param->element->kind == TypeKind::Class &&
            param->element->name == info.decl->name) {
            return true;
        }
    }
    return false;
}

FunctionDeclPtr Checker::select_field_move_constructor(const ClassInfo& info,
                                                       bool source_const) const {
    if (!info.decl) return nullptr;
    FunctionDeclPtr best;
    int best_rank = 0;
    for (const MethodInfo& ctor : info.ctors) {
        if (!ctor.decl || ctor.param_types.size() != 1) continue;
        TypePtr param = ctor.param_types[0];
        if (!param || param->kind != TypeKind::Reference || !param->is_rvalue ||
            !param->element) {
            continue;
        }
        if (param->element->kind != TypeKind::Class ||
            param->element->name != info.decl->name) {
            continue;
        }
        const bool param_const = param->element->is_const;
        if (source_const && !param_const) continue;
        // Mirror reference binding: a non-const rvalue prefers C(C&&) (rank 3)
        // over C(const C&&) (rank 2); a const rvalue can bind only the const
        // rvalue-reference parameter.
        const int rank = source_const ? 3 : (param_const ? 2 : 3);
        if (rank > best_rank) {
            best = ctor.decl;
            best_rank = rank;
        }
    }
    return best;
}

bool Checker::struct_value_copy_constructible(const TypePtr& type,
                                              bool source_const) const {
    if (!type) return true;
    if (type->kind == TypeKind::Array) {
        return struct_value_copy_constructible(
            type->element,
            source_const || (type->element && type->element->is_const));
    }
    if (type->kind == TypeKind::Nominal) {
        return struct_value_copy_constructible(type->element, source_const);
    }
    if (type->kind != TypeKind::Struct) return true;
    auto struct_it = structs_.find(type->name);
    if (struct_it == structs_.end() || !struct_it->second ||
        !struct_it->second->complete) {
        return false;
    }
    for (const Field& field : struct_it->second->fields) {
        if (!field.type || !type_contains_class_field(field.type)) continue;
        const bool field_source_const =
            source_const || field.type->is_const || field.is_const;
        if (field.type->kind == TypeKind::Class) {
            auto field_class_it = classes_.find(field.type->name);
            if (field_class_it == classes_.end() ||
                !field_class_it->second.decl ||
                !field_class_it->second.checked) {
                return false;
            }
            const ClassInfo& field_info = field_class_it->second;
            const FunctionDeclPtr selected =
                field_source_const ? field.const_copy_ctor : field.copy_ctor;
            if (selected) {
                if (selected->is_deleted ||
                    !access_allowed(selected->access,
                                    field_info.decl->name)) {
                    return false;
                }
                continue;
            }
            bool has_user_copy = false;
            for (const MethodInfo& ctor : field_info.ctors) {
                if (!ctor.decl || ctor.param_types.size() != 1) continue;
                TypePtr param = ctor.param_types[0];
                if (!param || param->kind != TypeKind::Reference ||
                    param->is_rvalue || !param->element) {
                    continue;
                }
                if (param->element->kind == TypeKind::Class &&
                    param->element->name == field_info.decl->name) {
                    has_user_copy = true;
                    break;
                }
            }
            if (has_user_copy) return false;
            if (!implicit_field_copy_constructible(field_info,
                                                   field_source_const)) {
                return false;
            }
            continue;
        }
        if (is_class_object_array(field.type)) {
            const TypePtr element = class_array_element(field.type);
            auto field_class_it = classes_.find(element->name);
            if (field_class_it == classes_.end() ||
                !field_class_it->second.decl ||
                !field_class_it->second.checked) {
                return false;
            }
            const ClassInfo& field_info = field_class_it->second;
            const bool element_source_const =
                field_source_const || (element && element->is_const);
            const FunctionDeclPtr selected =
                element_source_const ? field.const_copy_ctor
                                     : field.copy_ctor;
            if (selected) {
                if (selected->is_deleted ||
                    !access_allowed(selected->access,
                                    field_info.decl->name)) {
                    return false;
                }
                continue;
            }
            bool has_user_copy = false;
            for (const MethodInfo& ctor : field_info.ctors) {
                if (!ctor.decl || ctor.param_types.size() != 1) continue;
                TypePtr param = ctor.param_types[0];
                if (!param || param->kind != TypeKind::Reference ||
                    param->is_rvalue || !param->element) {
                    continue;
                }
                if (param->element->kind == TypeKind::Class &&
                    param->element->name == field_info.decl->name) {
                    has_user_copy = true;
                    break;
                }
            }
            if (has_user_copy) return false;
            if (!implicit_field_copy_constructible(field_info,
                                                   element_source_const)) {
                return false;
            }
            continue;
        }
        if (!struct_value_copy_constructible(field.type,
                                             field_source_const)) {
            return false;
        }
    }
    return true;
}

bool Checker::struct_value_move_constructible(const TypePtr& type,
                                              bool source_const) const {
    if (!type) return true;
    if (type->kind == TypeKind::Array) {
        return struct_value_move_constructible(
            type->element,
            source_const || (type->element && type->element->is_const));
    }
    if (type->kind == TypeKind::Nominal) {
        return struct_value_move_constructible(type->element, source_const);
    }
    if (type->kind != TypeKind::Struct) return true;
    auto struct_it = structs_.find(type->name);
    if (struct_it == structs_.end() || !struct_it->second ||
        !struct_it->second->complete) {
        return false;
    }
    for (const Field& field : struct_it->second->fields) {
        if (!field.type || !type_contains_class_field(field.type)) continue;
        const bool field_source_const =
            source_const || field.type->is_const || field.is_const;
        if (field.type->kind == TypeKind::Class) {
            auto field_class_it = classes_.find(field.type->name);
            if (field_class_it == classes_.end() ||
                !field_class_it->second.decl ||
                !field_class_it->second.checked) {
                return false;
            }
            const ClassInfo& field_info = field_class_it->second;
            if (field_source_const) {
                FunctionDeclPtr selected = field.const_move_ctor;
                if (!selected) selected = field.const_copy_ctor;
                if (selected) {
                    if (selected->is_deleted ||
                        !access_allowed(selected->access,
                                        field_info.decl->name)) {
                        return false;
                    }
                    continue;
                }
                bool has_user_copy = false;
                for (const MethodInfo& ctor : field_info.ctors) {
                    if (!ctor.decl || ctor.param_types.size() != 1) continue;
                    TypePtr param = ctor.param_types[0];
                    if (!param || param->kind != TypeKind::Reference ||
                        param->is_rvalue || !param->element) {
                        continue;
                    }
                    if (param->element->kind == TypeKind::Class &&
                        param->element->name == field_info.decl->name) {
                        has_user_copy = true;
                        break;
                    }
                }
                if (has_user_copy) return false;
                if (!implicit_field_copy_constructible(field_info, true)) {
                    return false;
                }
                continue;
            }
            if (field.move_ctor) {
                if (field.move_ctor->is_deleted ||
                    !access_allowed(field.move_ctor->access,
                                    field_info.decl->name)) {
                    return false;
                }
                continue;
            }
            if (class_has_user_move_constructor(field_info)) return false;
            if (!implicit_field_move_constructible(field_info, false)) {
                return false;
            }
            continue;
        }
        if (is_class_object_array(field.type)) {
            const TypePtr element = class_array_element(field.type);
            auto field_class_it = classes_.find(element->name);
            if (field_class_it == classes_.end() ||
                !field_class_it->second.decl ||
                !field_class_it->second.checked) {
                return false;
            }
            const ClassInfo& field_info = field_class_it->second;
            const bool element_source_const =
                field_source_const || (element && element->is_const);
            if (element_source_const) {
                FunctionDeclPtr selected = field.const_move_ctor;
                if (!selected) selected = field.const_copy_ctor;
                if (selected) {
                    if (selected->is_deleted ||
                        !access_allowed(selected->access,
                                        field_info.decl->name)) {
                        return false;
                    }
                    continue;
                }
                bool has_user_copy = false;
                for (const MethodInfo& ctor : field_info.ctors) {
                    if (!ctor.decl || ctor.param_types.size() != 1) continue;
                    TypePtr param = ctor.param_types[0];
                    if (!param || param->kind != TypeKind::Reference ||
                        param->is_rvalue || !param->element) {
                        continue;
                    }
                    if (param->element->kind == TypeKind::Class &&
                        param->element->name == field_info.decl->name) {
                        has_user_copy = true;
                        break;
                    }
                }
                if (has_user_copy) return false;
                if (!implicit_field_copy_constructible(field_info, true)) {
                    return false;
                }
                continue;
            }
            if (field.move_ctor) {
                if (field.move_ctor->is_deleted ||
                    !access_allowed(field.move_ctor->access,
                                    field_info.decl->name)) {
                    return false;
                }
                continue;
            }
            if (class_has_user_move_constructor(field_info)) return false;
            if (!implicit_field_move_constructible(field_info, false)) {
                return false;
            }
            continue;
        }
        if (!struct_value_move_constructible(field.type,
                                             field_source_const)) {
            return false;
        }
    }
    return true;
}

bool Checker::struct_value_assignable(const TypePtr& type, bool moving,
                                      bool source_const) {
    if (!type) return true;
    if (type->kind == TypeKind::Array) {
        return struct_value_assignable(
            type->element, moving,
            source_const || (type->element && type->element->is_const));
    }
    if (type->kind == TypeKind::Nominal) {
        return struct_value_assignable(type->element, moving, source_const);
    }
    if (type->kind != TypeKind::Struct) return true;
    auto struct_it = structs_.find(type->name);
    if (struct_it == structs_.end() || !struct_it->second ||
        !struct_it->second->complete) {
        return false;
    }
    for (const Field& field : struct_it->second->fields) {
        if (!field.type || !type_contains_class_field(field.type)) continue;
        const bool field_source_const =
            source_const || field.type->is_const || field.is_const;
        const bool field_moving = moving && !field_source_const;
        if (field.type->kind == TypeKind::Class) {
            auto field_class_it = classes_.find(field.type->name);
            if (field_class_it == classes_.end() ||
                !field_class_it->second.decl ||
                !field_class_it->second.checked) {
                return false;
            }
            const ClassInfo& field_info = field_class_it->second;
            FunctionDeclPtr selected;
            bool has_user = false;
            if (field_moving) {
                selected = field.move_assign;
                has_user = field.has_move_assign;
            } else {
                selected = field_source_const ? field.const_copy_assign
                                              : field.copy_assign;
                has_user = field.has_copy_assign;
            }
            if (selected) {
                if (selected->is_deleted ||
                    !access_allowed(selected->access,
                                    field_info.decl->name)) {
                    return false;
                }
                continue;
            }
            if (has_user) return false;
            if (!implicit_class_assignment_ok(field_info, field_moving,
                                              field_source_const,
                                              SourceLocation{})) {
                return false;
            }
            continue;
        }
        if (is_class_object_array(field.type)) {
            const TypePtr element = class_array_element(field.type);
            auto field_class_it = classes_.find(element->name);
            if (field_class_it == classes_.end() ||
                !field_class_it->second.decl ||
                !field_class_it->second.checked) {
                return false;
            }
            const ClassInfo& field_info = field_class_it->second;
            const bool element_source_const =
                field_source_const || (element && element->is_const);
            const bool element_moving = moving && !element_source_const;
            FunctionDeclPtr selected;
            bool has_user = false;
            if (element_moving) {
                selected = field.move_assign;
                has_user = field.has_move_assign;
            } else {
                selected = element_source_const ? field.const_copy_assign
                                                : field.copy_assign;
                has_user = field.has_copy_assign;
            }
            if (selected) {
                if (selected->is_deleted ||
                    !access_allowed(selected->access,
                                    field_info.decl->name)) {
                    return false;
                }
                continue;
            }
            if (has_user) return false;
            if (!implicit_class_assignment_ok(field_info, element_moving,
                                              element_source_const,
                                              SourceLocation{})) {
                return false;
            }
            continue;
        }
        if (!struct_value_assignable(field.type, field_moving,
                                     field_source_const)) {
            return false;
        }
    }
    return true;
}

bool Checker::implicit_field_move_constructible(const ClassInfo& info,
                                                bool source_const) const {
    if (!info.decl) return false;
    const std::vector<Field>& fields = info.decl->all_fields.empty()
                                           ? info.decl->fields
                                           : info.decl->all_fields;
    for (const Field& field : fields) {
        if (!field.type) continue;
        const bool class_field = field.type->kind == TypeKind::Class;
        const bool class_array_field = is_class_object_array(field.type);
        if (!class_field && !class_array_field) {
            // M1D-B2b: a struct field that stores class objects by value
            // recursively participates in the implicit move.
            if (type_contains_class_field(field.type) &&
                !struct_value_move_constructible(field.type, source_const)) {
                return false;
            }
            continue;
        }
        const TypePtr element = class_field ? field.type
                                            : class_array_element(field.type);
        if (!element) return false;
        const ClassInfo* field_class = find_class(element->name);
        if (!field_class || field_class->decl == info.decl) return false;
        const bool field_source_const =
            class_array_source_is_const(field, source_const);
        if (!field_source_const) {
            // Non-const rvalue: a user move constructor is selected when the
            // field class declares one; otherwise recurse into the implicit
            // memberwise move. A private move constructor makes the implicit
            // move ill-formed (access checks participate like copy).
            if (field.move_ctor) {
                if (field.move_ctor->is_deleted) return false;
                if (!access_allowed(field.move_ctor->access,
                                    field_class->decl->name)) {
                    return false;
                }
                continue;
            }
            if (!implicit_field_move_constructible(*field_class, false)) {
                return false;
            }
            continue;
        }
        // Const rvalue/const field: a const rvalue-reference move constructor
        // wins; otherwise the copy path applies.
        if (field.const_move_ctor) {
            if (field.const_move_ctor->is_deleted) return false;
            if (!access_allowed(field.const_move_ctor->access,
                                field_class->decl->name)) {
                return false;
            }
            continue;
        }
        if (field.const_copy_ctor) {
            if (field.const_copy_ctor->is_deleted) return false;
            if (!access_allowed(field.const_copy_ctor->access,
                                field_class->decl->name)) {
                return false;
            }
            continue;
        }
        bool has_copy_ctor = false;
        for (const MethodInfo& ctor : field_class->ctors) {
            if (!ctor.decl || ctor.param_types.size() != 1) continue;
            TypePtr param = ctor.param_types[0];
            if (!param || param->kind != TypeKind::Reference ||
                param->is_rvalue || !param->element) {
                continue;
            }
            if (param->element->kind == TypeKind::Class &&
                param->element->name == field_class->decl->name) {
                has_copy_ctor = true;
                break;
            }
        }
        if (has_copy_ctor) return false;
        if (!implicit_field_copy_constructible(*field_class,
                                               field_source_const)) {
            return false;
        }
    }
    return true;
}

bool Checker::implicit_field_copy_constructible(const ClassInfo& info,
                                                bool source_const) const {
    if (!info.decl) return false;
    const std::vector<Field>& fields = info.decl->all_fields.empty()
                                           ? info.decl->fields
                                           : info.decl->all_fields;
    for (const Field& field : fields) {
        if (!field.type) continue;
        const bool class_field = field.type->kind == TypeKind::Class;
        const bool class_array_field = is_class_object_array(field.type);
        if (!class_field && !class_array_field) {
            // M1D-B2b: a struct field that stores class objects by value
            // recursively participates in the implicit copy.
            if (type_contains_class_field(field.type) &&
                !struct_value_copy_constructible(field.type, source_const)) {
                return false;
            }
            continue;
        }
        const TypePtr element = class_field ? field.type
                                            : class_array_element(field.type);
        if (!element) return false;
        const ClassInfo* field_class = find_class(element->name);
        if (!field_class || field_class->decl == info.decl) return false;
        // M1D-B2b: a class-array field's copy construction element-wise uses
        // the element class's own copy constructor when it declares one; the
        // same constness rules as a single class field apply to every element.
        const bool field_source_const =
            class_array_source_is_const(field, source_const);
        const FunctionDeclPtr selected =
            field_source_const ? field.const_copy_ctor : field.copy_ctor;
        if (selected) {
            if (selected->is_deleted) return false;
            if (!access_allowed(selected->access,
                                field_class->decl->name)) {
                return false;
            }
            continue;
        }
        bool has_copy_ctor = false;
        for (const MethodInfo& ctor : field_class->ctors) {
            if (!ctor.decl || ctor.param_types.size() != 1) continue;
            TypePtr param = ctor.param_types[0];
            if (!param || param->kind != TypeKind::Reference ||
                param->is_rvalue || !param->element) {
                continue;
            }
            if (param->element->kind == TypeKind::Class &&
                param->element->name == field_class->decl->name) {
                has_copy_ctor = true;
                break;
            }
        }
        if (has_copy_ctor) return false;
        if (!implicit_field_copy_constructible(*field_class,
                                               field_source_const)) {
            return false;
        }
    }
    return true;
}

bool Checker::base_destructors_accessible_from_derived(const ClassInfo& info) const {
    if (!info.decl || !info.decl->has_base) return true;
    std::string current = info.decl->base_name;
    for (int guard = 0; guard < 64; ++guard) {
        const ClassInfo* ancestor = find_class(current);
        if (!ancestor || !ancestor->decl) return false;
        if (ancestor->decl->dtor && ancestor->decl->dtor->access == Access::Private) {
            return false;
        }
        if (!ancestor->decl->has_base) return true;
        current = ancestor->decl->base_name;
    }
    return false;
}

TypePtr Checker::this_type() const {
    auto it = classes_.find(current_class_);
    if (it == classes_.end()) return nullptr;
    TypePtr class_type = makeClassType(current_class_);
    class_type->is_const = current_method_is_const_;
    return makePointer(class_type);
}

bool Checker::type_mentions_class(TypePtr type) const {
    if (!type) return false;
    if (type->kind == TypeKind::Class) return true;
    if (type->element && type_mentions_class(type->element)) return true;
    for (const TypePtr& param : type->params) {
        if (type_mentions_class(param)) return true;
    }
    return false;
}

// True when a class object would have to be stored/copied by value. A class
// behind any pointer or reference is the allowed M1C polymorphic surface.
bool Checker::contains_class_value(TypePtr type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Class:
        return true;
    case TypeKind::Pointer:
    case TypeKind::Reference:
        return false;
    case TypeKind::Array:
        return contains_class_value(type->element);
    case TypeKind::Function:
        // M1D-B2b: a function value is an 8-byte handle. A class-by-value
        // parameter or return in its signature does not store a class object
        // in the value itself, so function values and function pointers with
        // class-by-value signatures remain storable locals/params/fields.
        return false;
    default:
        return false;
    }
}

// Source-level use of a class pointer/reference anywhere inside a type. Used
// by the M1D lowering guard (M1B can lower the implicit `this` only).
bool Checker::type_uses_class_pointer_or_reference(TypePtr type) const {
    if (!type) return false;
    if (type->kind == TypeKind::Pointer || type->kind == TypeKind::Reference) {
        return type_mentions_class(type->element);
    }
    if (type->kind == TypeKind::Array) {
        return type_uses_class_pointer_or_reference(type->element);
    }
    if (type->kind == TypeKind::Function) {
        if (type_uses_class_pointer_or_reference(type->element)) return true;
        for (const TypePtr& param : type->params) {
            if (type_uses_class_pointer_or_reference(param)) return true;
        }
    }
    return false;
}

bool Checker::is_class(TypePtr type) const {
    return type && type->kind == TypeKind::Class;
}

const Checker::MethodInfo* Checker::resolve_method_call(
    const std::vector<MethodInfo>& list, const ExprPtr& call, bool receiver_const,
    const std::string& label, const SourceLocation& location) {
    if (list.empty()) {
        error("E_SEMA_OVERLOAD_UNRESOLVED", location,
              "no member function named '" + label + "'");
        return nullptr;
    }

    if (list.size() == 1) {
        const MethodInfo& method = list.front();
        if (receiver_const && !method.is_const) {
            error("E_SEMA_CONST_METHOD", location,
                  "cannot call non-const member function '" + label + "' on a const object");
            return nullptr;
        }
        if (call->args.size() > method.param_types.size()) {
            error("E_SEMA_ARGUMENT_COUNT", location,
                  "member function '" + label + "' expects at most " +
                      std::to_string(method.param_types.size()) + " arguments, got " +
                      std::to_string(call->args.size()));
        }
        for (std::size_t i = 0; i < method.param_types.size(); ++i) {
            if (i < call->args.size() && call_argument_present(call, i)) {
                check_single_call_argument(call->args[i], method.param_types[i], i, label);
            } else {
                error("E_SEMA_MISSING_ARGUMENT", location,
                      "missing argument " + std::to_string(i + 1) + " of '" + label + "'");
            }
        }
        return &method;
    }

    // Pre-check arguments with a target type when every overload agrees on the
    // parameter type at that position.
    for (std::size_t i = 0; i < call->args.size(); ++i) {
        if (!call_argument_present(call, i)) continue;
        TypePtr target;
        bool same_target = true;
        for (const MethodInfo& method : list) {
            if (i >= method.param_types.size()) {
                same_target = false;
                break;
            }
            if (!target) {
                target = method.param_types[i];
            } else if (!same_signature_type(target, method.param_types[i])) {
                same_target = false;
                break;
            }
        }
        if (!same_target) target.reset();
        check_expr(call->args[i], target);
    }

    struct Candidate {
        std::size_t index = 0;
        std::vector<int> ranks;
    };
    std::vector<Candidate> feasible;
    bool const_blocked = false;

    auto check_candidate = [&](std::size_t index, std::vector<int>& ranks) {
        const MethodInfo& method = list[index];
        if (call->args.size() != method.param_types.size()) return false;
        ranks.assign(call->args.size(), 0);
        for (std::size_t i = 0; i < call->args.size(); ++i) {
            if (!call_argument_present(call, i)) return false;
            const int rank = conversion_rank(call->args[i], method.param_types[i]);
            if (rank == 0) return false;
            ranks[i] = rank;
        }
        return true;
    };

    for (std::size_t index = 0; index < list.size(); ++index) {
        std::vector<int> ranks;
        if (!check_candidate(index, ranks)) continue;
        if (receiver_const && !list[index].is_const) {
            const_blocked = true;
            continue;
        }
        Candidate candidate;
        candidate.index = index;
        candidate.ranks = std::move(ranks);
        feasible.push_back(std::move(candidate));
    }

    if (feasible.empty()) {
        if (receiver_const && const_blocked) {
            error("E_SEMA_CONST_METHOD", location,
                  "cannot call non-const member function '" + label + "' on a const object");
        } else {
            error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                  "no matching member function overload for '" + label + "'");
        }
        return nullptr;
    }

    auto better = [&](const Candidate& a, const Candidate& b) {
        bool any_better = false;
        for (std::size_t i = 0; i < a.ranks.size(); ++i) {
            if (a.ranks[i] < b.ranks[i]) return false;
            if (a.ranks[i] > b.ranks[i]) any_better = true;
        }
        return any_better;
    };

    std::size_t best = 0;
    bool ambiguous = false;
    for (std::size_t i = 1; i < feasible.size(); ++i) {
        if (better(feasible[i], feasible[best])) {
            best = i;
            ambiguous = false;
        } else if (!better(feasible[best], feasible[i])) {
            ambiguous = true;
        }
    }
    if (ambiguous) {
        // Non-const overloads are preferred for a non-const receiver when the
        // argument ranks are identical (C++ const-overload preference).
        if (!receiver_const) {
            std::size_t non_const_index = 0;
            bool found_non_const = false;
            for (const Candidate& candidate : feasible) {
                if (better(feasible[best], candidate) || better(candidate, feasible[best])) {
                    continue;
                }
                if (!list[candidate.index].is_const) {
                    if (found_non_const) {
                        found_non_const = false;
                        break;
                    }
                    found_non_const = true;
                    non_const_index = candidate.index;
                }
            }
            if (found_non_const) return &list[non_const_index];
        }
        error("E_SEMA_AMBIGUOUS_OVERLOAD", location,
              "ambiguous member function overload for '" + label + "'");
        return nullptr;
    }
    return &list[feasible[best].index];
}

const Checker::MethodInfo* Checker::select_constructor(
    const std::vector<MethodInfo>& list, const ExprPtr& call, const std::string& label,
    const SourceLocation& location) {
    const MethodInfo* selected =
        resolve_method_call(list, call, false, label, location);
    if (selected && selected->decl && selected->decl->is_deleted) {
        error("E_SEMA_DELETED_FUNCTION", location,
              "use of deleted constructor of class '" + label + "'");
        return nullptr;
    }
    return selected;
}

bool Checker::check_constructor_call(ClassInfo& info, const VariableDeclPtr& variable,
                                     const std::string& label) {
    FunctionDeclPtr selected;
    if (!check_class_construction(info, variable->location, variable->ctor_args,
                                  variable->ctor_arg_present, label,
                                  variable->has_ctor_init, &selected)) {
        return false;
    }
    variable->constructor = selected;
    return true;
}

bool Checker::check_class_construction(ClassInfo& info,
                                       const SourceLocation& location,
                                       const std::vector<ExprPtr>& args,
                                       const std::vector<unsigned char>& arg_present,
                                       const std::string& label, bool has_ctor_init,
                                       FunctionDeclPtr* selected_out) {
    auto call = std::make_shared<Expr>();
    call->location = location;
    call->args = args;
    call->arg_present = arg_present;

    if (info.decl && info.decl->is_abstract) {
        error("E_SEMA_ABSTRACT_CLASS", location,
              "cannot instantiate abstract class '" + label + "'");
        return false;
    }

    auto destructor_ok = [&]() -> bool {
        if (info.decl && info.decl->has_base) {
            if (!base_destructors_accessible_from_derived(info)) {
                error("E_SEMA_ACCESS", location,
                      "a base destructor of class '" + label +
                          "' is not accessible from the derived class");
                return false;
            }
            if (info.decl->dtor &&
                !access_allowed(info.decl->dtor->access, info.decl->name)) {
                error("E_SEMA_ACCESS", location,
                      "destructor of class '" + label + "' is not accessible here");
                return false;
            }
            return true;
        }
        if (info.has_dtor && !access_allowed(info.dtor.access, info.decl->name)) {
            error("E_SEMA_ACCESS", location,
                  "destructor of class '" + label + "' is not accessible here");
            return false;
        }
        return true;
    };

    auto base_default_ok = [&]() -> bool {
        if (!info.decl || !info.decl->has_base) return true;
        const ClassInfo* base = find_class(info.decl->base_name);
        if (!base || !base->decl) return true;
        if (base->ctors.empty()) {
            if (!class_default_constructible(*base)) {
                error("E_SEMA_CLASS_DEFAULT_CTOR", location,
                      "base class '" + base->decl->short_name +
                          "' has no usable default constructor");
                return false;
            }
            return true;
        }
        auto base_call = std::make_shared<Expr>();
        base_call->location = location;
        const MethodInfo* selected = select_constructor(
            base->ctors, base_call, base->decl->short_name, location);
        if (!selected) return false;
        if (selected->access == Access::Private) {
            error("E_SEMA_ACCESS", location,
                  "default constructor of base class '" +
                      base->decl->short_name + "' is not accessible");
            return false;
        }
        return true;
    };

    if (info.ctors.empty()) {
        if (has_ctor_init) {
            error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                  "class '" + label +
                      "' has no user-declared constructor; use '" + label + " name;'");
            return false;
        }
        bool has_const_field = false;
        for (const Field& field : info.decl->fields) {
            if (field.is_const || field.type->kind == TypeKind::Reference) {
                has_const_field = true;
            }
        }
        if (has_const_field) {
            error("E_SEMA_CLASS_DEFAULT_CTOR", location,
                  "class '" + label +
                      "' has const or reference fields and no constructor to "
                      "initialize them");
            return false;
        }
        // M1D-B2b: the implicit default constructor default-constructs every
        // class-typed field (and every element of a class-array field), so
        // each element class needs a usable default constructor.
        for (const Field& field : info.decl->fields) {
            if (!field.type) continue;
            const bool class_field = field.type->kind == TypeKind::Class;
            const bool class_array_field = is_class_object_array(field.type);
            if (!class_field && !class_array_field) continue;
            const TypePtr element = class_field ? field.type
                                                : class_array_element(field.type);
            if (!element) continue;
            auto field_class_it = classes_.find(element->name);
            if (field_class_it == classes_.end() ||
                !class_default_constructible(field_class_it->second)) {
                error("E_SEMA_CLASS_DEFAULT_CTOR", location,
                      "class field '" + field.name + "' of class '" + label +
                          "' has no usable default constructor");
                return false;
            }
            if (!field_class_it->second.ctors.empty()) {
                const MethodInfo* zero = nullptr;
                for (const MethodInfo& ctor : field_class_it->second.ctors) {
                    if (ctor.param_types.empty()) {
                        zero = &ctor;
                        break;
                    }
                }
                if (!zero) {
                    error("E_SEMA_CLASS_DEFAULT_CTOR", location,
                          "class field '" + field.name + "' of class '" +
                              label + "' has no usable default constructor");
                    return false;
                }
                if (!access_allowed(zero->access,
                                    field_class_it->second.decl->name)) {
                    error("E_SEMA_ACCESS", location,
                          "default constructor of class field '" + field.name +
                              "' is not accessible");
                    return false;
                }
            }
        }
        if (!base_default_ok()) return false;
        if (!destructor_ok()) return false;
        if (selected_out) selected_out->reset();
        return true;
    }

    const MethodInfo* selected =
        select_constructor(info.ctors, call, label, location);
    if (!selected) return false;
    if (!access_allowed(selected->access, info.decl->name)) {
        error("E_SEMA_ACCESS", location,
              "constructor of class '" + label + "' is not accessible here");
        return false;
    }
    if (selected_out) *selected_out = selected->decl;
    if (!destructor_ok()) return false;
    return true;
}

void Checker::collect_assignment_operators(
    const ClassInfo& info, std::vector<const MethodInfo*>* copies,
    std::vector<const MethodInfo*>* moves) const {
    if (copies) copies->clear();
    if (moves) moves->clear();
    if (!info.decl) return;
    auto found = info.own_methods.find("operator=");
    if (found == info.own_methods.end()) return;
    for (const MethodInfo& entry : found->second) {
        if (!entry.decl || !entry.decl->is_operator_assign) continue;
        if (entry.param_types.size() != 1) continue;
        TypePtr param = entry.param_types[0];
        if (!param || param->kind != TypeKind::Reference || !param->element) {
            continue;
        }
        if (param->element->kind != TypeKind::Class ||
            param->element->name != info.decl->name) {
            continue;
        }
        if (param->is_rvalue) {
            if (moves) moves->push_back(&entry);
        } else {
            if (copies) copies->push_back(&entry);
        }
    }
}

const Checker::MethodInfo* Checker::select_assignment_operator(
    const std::vector<const MethodInfo*>& candidates,
    bool source_const) const {
    const MethodInfo* best = nullptr;
    int best_rank = 0;
    for (const MethodInfo* entry : candidates) {
        if (!entry || entry->param_types.empty()) continue;
        TypePtr param = entry->param_types[0];
        const bool param_const =
            param && param->element && param->element->is_const;
        if (source_const && !param_const) continue;
        // A non-const source prefers the non-const reference parameter (rank
        // 3) over the const one (rank 2); a const source can bind only the
        // const parameter (rank 3). Duplicate signatures are rejected by the
        // class checker, so equal ranks cannot occur.
        const int rank = source_const ? 3 : (param_const ? 2 : 3);
        if (!best || rank > best_rank) {
            best = entry;
            best_rank = rank;
        }
    }
    return best;
}

bool Checker::implicit_class_assignment_ok(const ClassInfo& info, bool moving,
                                           bool source_const,
                                           const SourceLocation& location) {
    if (!info.decl) return false;
    const std::vector<Field>& fields =
        info.decl->all_fields.empty() ? info.decl->fields
                                      : info.decl->all_fields;
    for (const Field& field : fields) {
        if (!field.type) continue;
        const bool class_field = field.type->kind == TypeKind::Class;
        const bool class_array_field = is_class_object_array(field.type);
        if (!class_field && !class_array_field) {
            if (type_contains_class_field(field.type)) {
                const bool field_source_const = source_const ||
                                                field.type->is_const ||
                                                field.is_const;
                if (!struct_value_assignable(field.type,
                                             moving && !field_source_const,
                                             field_source_const)) {
                    return false;
                }
            }
            continue;
        }
        const TypePtr element = class_field ? field.type
                                            : class_array_element(field.type);
        if (!element) return false;
        auto field_class_it = classes_.find(element->name);
        if (field_class_it == classes_.end() || !field_class_it->second.decl) {
            continue;
        }
        const ClassInfo& field_info = field_class_it->second;
        const bool field_source_const =
            source_const || field.type->is_const || field.is_const ||
            (class_array_field && element->is_const);
        const bool field_moving = moving && !field_source_const;
        std::vector<const MethodInfo*> copies;
        std::vector<const MethodInfo*> moves;
        collect_assignment_operators(field_info, &copies, &moves);
        const MethodInfo* chosen = nullptr;
        if (field_moving) {
            if (moves.empty()) {
                if (!implicit_class_assignment_ok(field_info, true, false,
                                                  location)) {
                    return false;
                }
                continue;
            }
            chosen = select_assignment_operator(moves, false);
            if (!chosen) {
                error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                      "default move assignment of class '" +
                          info.decl->short_name +
                          "' cannot move field '" + field.name +
                          "': no matching move assignment operator");
                return false;
            }
        } else {
            if (copies.empty()) {
                if (!implicit_class_assignment_ok(field_info, false,
                                                  field_source_const,
                                                  location)) {
                    return false;
                }
                continue;
            }
            chosen = select_assignment_operator(copies, field_source_const);
            if (!chosen) {
                error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                      "default copy assignment of class '" +
                          info.decl->short_name +
                          "' cannot copy field '" + field.name +
                          "': no matching copy assignment operator");
                return false;
            }
        }
        if (chosen->decl && chosen->decl->is_deleted) {
            error("E_SEMA_DELETED_FUNCTION", location,
                  "use of deleted assignment operator of class '" +
                      field_info.decl->short_name + "' for field '" +
                      field.name + "'");
            return false;
        }
        if (!access_allowed(chosen->access, field_info.decl->name)) {
            error("E_SEMA_ACCESS", location,
                  "assignment operator of class '" +
                      field_info.decl->short_name + "' for field '" +
                      field.name + "' is not accessible here");
            return false;
        }
    }
    return true;
}

bool Checker::choose_class_assignment(const ClassInfo& info,
                                      const ExprPtr& source,
                                      const std::string& label,
                                      const SourceLocation& location,
                                      FunctionDeclPtr* selected,
                                      bool* source_const, bool* rvalue,
                                      bool* moving) {
    if (selected) selected->reset();
    if (source_const) *source_const = false;
    if (rvalue) *rvalue = false;
    if (moving) *moving = false;
    if (!info.decl || !source || !source->type) return false;

    const bool source_is_rvalue = !is_class_copy_lvalue(source);
    bool source_is_const = source->type->is_const;
    if (source->type->kind == TypeKind::Reference &&
        source->type->element) {
        source_is_const = source->type->element->is_const;
    }
    if (source_const) *source_const = source_is_const;
    if (rvalue) *rvalue = source_is_rvalue;

    std::vector<const MethodInfo*> copies;
    std::vector<const MethodInfo*> moves;
    collect_assignment_operators(info, &copies, &moves);

    auto accept = [&](const MethodInfo* choice) -> bool {
        if (!choice || !choice->decl) return false;
        if (choice->decl->is_deleted) {
            error("E_SEMA_DELETED_FUNCTION", location,
                  "use of deleted operator= of class '" + label + "'");
            return false;
        }
        if (!access_allowed(choice->access, info.decl->name)) {
            error("E_SEMA_ACCESS", location,
                  "assignment operator of class '" + label +
                      "' is not accessible here");
            return false;
        }
        if (selected) *selected = choice->decl;
        return true;
    };

    if (source_is_rvalue) {
        if (!moves.empty()) {
            const MethodInfo* move_choice =
                select_assignment_operator(moves, source_is_const);
            if (move_choice) return accept(move_choice);
            // A const rvalue with only non-const move assignments falls
            // through to the copy path, mirroring copy construction.
            if (!source_is_const) {
                error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                      "no matching move assignment operator for class '" +
                          label + "'");
                return false;
            }
        } else if (!source_is_const) {
            // No user move assignment: a non-const rvalue uses the default
            // memberwise move assignment.
            if (!implicit_class_assignment_ok(info, true, false, location)) {
                return false;
            }
            if (moving) *moving = true;
            return true;
        }
    }

    if (!copies.empty()) {
        const MethodInfo* copy_choice =
            select_assignment_operator(copies, source_is_const);
        if (!copy_choice) {
            error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                  "no matching copy assignment operator for class '" + label +
                      "'");
            return false;
        }
        return accept(copy_choice);
    }
    if (!implicit_class_assignment_ok(info, false, source_is_const, location)) {
        return false;
    }
    return true;
}

bool Checker::choose_class_copy_constructor(const ClassInfo& info,
                                            const ExprPtr& source,
                                            const std::string& label,
                                            const SourceLocation& location,
                                            FunctionDeclPtr* selected,
                                            bool* source_const,
                                            bool* rvalue,
                                            bool forced_rvalue,
                                            bool allow_explicit) {
    if (selected) selected->reset();
    if (source_const) *source_const = false;
    if (rvalue) *rvalue = false;
    if (!info.decl || !source || !source->type) return false;

    const bool was_lvalue = is_class_copy_lvalue(source);
    const bool is_rvalue_source = forced_rvalue || !was_lvalue;
    // An rvalue class source binds only const rvalue/const lvalue references.
    // The implicit memberwise copy/move treats an rvalue source as a const
    // source for field-copy selection; the implicit *move* path is chosen for
    // non-const rvalues.
    const bool source_is_const =
        source->type->is_const || !is_rvalue_source;
    if (source_const) *source_const = source_is_const;
    if (rvalue) *rvalue = is_rvalue_source;

    // A copy constructor is a single-parameter constructor whose parameter is
    // an lvalue reference to exactly this class (const or non-const). A move
    // constructor is the same with an rvalue-reference parameter. Other
    // converting constructors are not special members.
    std::vector<MethodInfo> copy_ctors;
    std::vector<MethodInfo> move_ctors;
    bool explicit_copy_declared = false;
    bool explicit_move_declared = false;
    for (const MethodInfo& ctor : info.ctors) {
        if (!ctor.decl || ctor.param_types.size() != 1) continue;
        TypePtr param = ctor.param_types[0];
        if (!param || param->kind != TypeKind::Reference || !param->element) {
            continue;
        }
        if (param->element->kind != TypeKind::Class ||
            param->element->name != info.decl->name) {
            continue;
        }
        // RC-EXP-06 phase 2b: an explicit copy/move constructor is excluded
        // from copy-initialization (arguments, returns, `C b = a;`), but
        // direct-initialization (`C b(a);`) reaches this helper with
        // allow_explicit set. A user-declared explicit copy constructor still
        // suppresses the implicit copy fallback, so copy-initialization fails
        // rather than silently copying memberwise.
        if (ctor.decl->is_explicit && !allow_explicit) {
            if (param->is_rvalue) {
                explicit_move_declared = true;
            } else {
                explicit_copy_declared = true;
            }
            continue;
        }
        if (param->is_rvalue) {
            move_ctors.push_back(ctor);
        } else {
            copy_ctors.push_back(ctor);
        }
    }

    if (is_rvalue_source) {
        // M1D-B2b: an rvalue class source selects a user move constructor when
        // one is declared and viable; the non-const C(C&&) beats the const
        // C(const C&&). A class with no user move constructor uses the
        // implicit memberwise move (fields/class-array fields are moved, scalar
        // and pointer fields are copied). A const rvalue source that cannot
        // bind any move constructor falls through to the copy path.
        if (!move_ctors.empty()) {
            const MethodInfo* best = nullptr;
            int best_rank = 0;
            bool ambiguous = false;
            for (const MethodInfo& ctor : move_ctors) {
                TypePtr param = ctor.param_types[0];
                const bool param_const = param->element->is_const;
                if (source_is_const && !param_const) continue;
                const int rank =
                    source_is_const ? 3 : (param_const ? 2 : 3);
                if (!best || rank > best_rank) {
                    best = &ctor;
                    best_rank = rank;
                    ambiguous = false;
                } else if (rank == best_rank) {
                    ambiguous = true;
                }
            }
            if (best) {
                if (ambiguous) {
                    error("E_SEMA_AMBIGUOUS_OVERLOAD", location,
                          "ambiguous move constructor for class '" + label +
                              "'");
                    return false;
                }
                if (!access_allowed(best->access, info.decl->name)) {
                    error("E_SEMA_ACCESS", location,
                          "move constructor of class '" + label +
                              "' is not accessible here");
                    return false;
                }
                if (best->decl && best->decl->is_deleted) {
                    error("E_SEMA_DELETED_FUNCTION", location,
                          "use of deleted move constructor of class '" + label +
                              "'");
                    return false;
                }
                if (selected) *selected = best->decl;
                return true;
            }
            // No viable move constructor (a const rvalue source with only a
            // non-const C(C&&)): fall through to the copy rules below.
        } else if (!source_is_const && !explicit_move_declared) {
            // No user (non-explicit) move constructor: implicit memberwise
            // move. Every class/class-array field is moved with the field
            // class's viable move constructor or recursively; scalars/pointers
            // are copied. An explicit move constructor is not available to
            // copy-initialization; the copy path decides instead.
            if (!implicit_field_move_constructible(info, false)) {
                error("E_SEMA_CLASS_INIT", location,
                      "implicit move of class '" + label +
                          "' cannot move a class field: no usable move "
                          "constructor for this source");
                return false;
            }
            return true;
        }
    }

    if (copy_ctors.empty()) {
        if (explicit_copy_declared) {
            error("E_SEMA_CLASS_INIT", location,
                  "explicit copy constructor of class '" + label +
                      "' is not usable in copy-initialization");
            return false;
        }
        // No user copy constructor: implicit memberwise copy. No default
        // constructor is selected or run. Every class-typed field is copied
        // through its own copy constructor when it has a viable one for this
        // source constness; a field whose user copy constructor cannot bind
        // the source makes the implicit copy ill-formed.
        if (!implicit_field_copy_constructible(info, source_is_const)) {
            error("E_SEMA_CLASS_INIT", location,
                  "implicit copy of class '" + label +
                      "' cannot copy a class field: no usable copy constructor "
                      "for a const source");
            return false;
        }
        return true;
    }

    if (is_rvalue_source) {
        // A class rvalue that reaches the copy path can bind only C(const C&).
        // A user C(const C&) is viable and selected; if the class only
        // declares a non-const reference copy constructor it is not viable
        // and the value is copied memberwise.
        const MethodInfo* best = nullptr;
        bool ambiguous = false;
        for (const MethodInfo& ctor : copy_ctors) {
            TypePtr param = ctor.param_types[0];
            if (!param->element->is_const) continue;
            if (!best) {
                best = &ctor;
            } else {
                ambiguous = true;
            }
        }
        if (ambiguous) {
            error("E_SEMA_AMBIGUOUS_OVERLOAD", location,
                  "ambiguous copy constructor for class '" + label + "'");
            return false;
        }
        if (best) {
            if (!access_allowed(best->access, info.decl->name)) {
                error("E_SEMA_ACCESS", location,
                      "copy constructor of class '" + label +
                          "' is not accessible here");
                return false;
            }
            if (best->decl && best->decl->is_deleted) {
                error("E_SEMA_DELETED_FUNCTION", location,
                      "use of deleted copy constructor of class '" + label + "'");
                return false;
            }
            if (selected) *selected = best->decl;
            return true;
        }
        if (explicit_copy_declared) {
            error("E_SEMA_CLASS_INIT", location,
                  "explicit copy constructor of class '" + label +
                      "' is not usable in copy-initialization");
            return false;
        }
        if (!implicit_field_copy_constructible(info, true)) {
            error("E_SEMA_CLASS_INIT", location,
                  "implicit copy of class '" + label +
                      "' cannot copy a class field: no usable copy constructor "
                      "for a const source");
            return false;
        }
        return true;
    }

    const MethodInfo* best = nullptr;
    int best_rank = 0;
    bool ambiguous = false;
    for (const MethodInfo& ctor : copy_ctors) {
        const bool param_const =
            ctor.param_types[0]->element &&
            ctor.param_types[0]->element->is_const;
        if (source->type->is_const && !param_const) continue;
        // A non-const source prefers C(C&) (rank 3) over C(const C&) (rank 2);
        // a const or rvalue source can only bind C(const C&). This mirrors the
        // existing reference conversion_rank without relying on the local
        // scopes that the post-check pass no longer has.
        const int rank = source->type->is_const ? 3 : (param_const ? 2 : 3);
        if (!best || rank > best_rank) {
            best = &ctor;
            best_rank = rank;
            ambiguous = false;
        } else if (rank == best_rank) {
            ambiguous = true;
        }
    }
    if (!best) {
        error("E_SEMA_OVERLOAD_UNRESOLVED", location,
              "no matching copy constructor for class '" + label + "'");
        return false;
    }
    if (ambiguous) {
        error("E_SEMA_AMBIGUOUS_OVERLOAD", location,
              "ambiguous copy constructor for class '" + label + "'");
        return false;
    }
    if (!access_allowed(best->access, info.decl->name)) {
        error("E_SEMA_ACCESS", location,
              "copy constructor of class '" + label + "' is not accessible here");
        return false;
    }
    if (best->decl && best->decl->is_deleted) {
        error("E_SEMA_DELETED_FUNCTION", location,
              "use of deleted copy constructor of class '" + label + "'");
        return false;
    }
    if (selected) *selected = best->decl;
    return true;
}

bool Checker::check_class_copy_init(ClassInfo& info,
                                    const VariableDeclPtr& variable,
                                    const ExprPtr& source,
                                    const std::string& label,
                                    bool allow_explicit) {
    if (!info.decl) return false;
    if (!info.decl->complete) {
        error("E_SEMA_INCOMPLETE_TYPE", variable->location,
              "class '" + label + "' is incomplete");
        return false;
    }
    if (info.decl->is_abstract) {
        error("E_SEMA_ABSTRACT_CLASS", variable->location,
              "cannot instantiate abstract class '" + label + "'");
        return false;
    }
    // Local objects must still have an accessible destructor; copy
    // initialization is object construction even though no default
    // constructor is run.
    if (info.decl->has_base) {
        if (!base_destructors_accessible_from_derived(info)) {
            error("E_SEMA_ACCESS", variable->location,
                  "a base destructor of class '" + label +
                      "' is not accessible from the derived class");
            return false;
        }
        if (info.decl->dtor &&
            !access_allowed(info.decl->dtor->access, info.decl->name)) {
            error("E_SEMA_ACCESS", variable->location,
                  "destructor of class '" + label + "' is not accessible here");
            return false;
        }
    } else if (info.has_dtor &&
               !access_allowed(info.dtor.access, info.decl->name)) {
        error("E_SEMA_ACCESS", variable->location,
              "destructor of class '" + label + "' is not accessible here");
        return false;
    }

    TypePtr source_type = source ? strip_reference(source->type) : nullptr;
    if (!source || !source_type || source_type->kind != TypeKind::Class ||
        source_type->name != info.decl->name) {
        error("E_SEMA_CLASS_INIT", variable->location,
              "class copy initialization of '" + variable->name +
                  "' requires a same-type class source (class '" + label +
                  "'); use '" + label + " name;' for default construction");
        return false;
    }

    variable->copy_init = true;
    variable->copy_source = source;
    variable->constructor.reset();
    FunctionDeclPtr selected;
    bool source_is_const = false;
    bool source_rvalue = false;
    if (!choose_class_copy_constructor(info, source, label, variable->location,
                                       &selected, &source_is_const,
                                       &source_rvalue, false,
                                       allow_explicit)) {
        return false;
    }
    variable->constructor = selected;
    variable->copy_rvalue = source_rvalue;
    variable->copy_source_const = source_is_const;
    if (selected && (is_class_copy_lvalue(source) ||
                     (selected->params[0].type &&
                      selected->params[0].type->is_rvalue))) {
        // Re-run the standard reference-binding checks for the selected copy
        // or move constructor (the conversion rank already proved it feasible).
        check_single_call_argument(source, selected->params[0].type, 0, label);
    }
    return true;
}

void Checker::check_class_copy_arguments(
    const std::vector<ExprPtr>& args,
    const std::vector<unsigned char>& arg_present,
    const std::vector<TypePtr>& param_types,
    const std::string& label) {
    for (std::size_t i = 0; i < args.size() && i < param_types.size(); ++i) {
        const ExprPtr& arg = args[i];
        if (!arg) continue;
        if (i < arg_present.size() && arg_present[i] == 0) continue;
        const TypePtr& param = param_types[i];
        if (!param || param->kind != TypeKind::Class) continue;
        if (!arg->type || arg->type->kind != TypeKind::Class ||
            arg->type->name != param->name) {
            // The ordinary conversion check already diagnosed every other
            // argument shape; only same-type class values reach the copy.
            continue;
        }
        if (arg->class_copy_checked) continue;
        auto class_it = classes_.find(param->name);
        if (class_it == classes_.end() || !class_it->second.decl) {
            arg->class_copy_checked = true;
            continue;
        }
        FunctionDeclPtr selected;
        bool source_const = false;
        bool source_rvalue = false;
        if (choose_class_copy_constructor(class_it->second, arg, param->name,
                                          arg->location, &selected,
                                          &source_const, &source_rvalue)) {
            arg->class_copy_ctor = selected;
            arg->class_copy_source_const = source_const;
            arg->class_copy_rvalue = source_rvalue;
        }
        arg->class_copy_checked = true;
    }
}

void Checker::check_class_copy_expr(const ExprPtr& expr) {
    if (!expr) return;
    switch (expr->kind) {
    case ExprKind::IntLiteral:
    case ExprKind::FloatLiteral:
    case ExprKind::BoolLiteral:
    case ExprKind::CharLiteral:
    case ExprKind::StringLiteral:
    case ExprKind::NullLiteral:
    case ExprKind::Name:
    case ExprKind::This:
    case ExprKind::Sizeof:
    case ExprKind::Countof:
    case ExprKind::Alignof:
        break;
    case ExprKind::InitList:
        for (const ExprPtr& arg : expr->args) check_class_copy_expr(arg);
        break;
    case ExprKind::Unary:
    case ExprKind::Cast:
    case ExprKind::IncDec:
    case ExprKind::Delete:
        check_class_copy_expr(expr->lhs);
        break;
    case ExprKind::Binary:
    case ExprKind::Assign:
    case ExprKind::Index:
        check_class_copy_expr(expr->lhs);
        check_class_copy_expr(expr->rhs);
        break;
    case ExprKind::Ternary:
        check_class_copy_expr(expr->lhs);
        check_class_copy_expr(expr->rhs);
        check_class_copy_expr(expr->third);
        break;
    case ExprKind::Member:
        check_class_copy_expr(expr->lhs);
        break;
    case ExprKind::Call: {
        check_class_copy_expr(expr->lhs);
        for (const ExprPtr& arg : expr->args) check_class_copy_expr(arg);
        if (expr->indirect_call) {
            TypePtr function_type = expr->lhs ? expr->lhs->type : nullptr;
            if (function_type &&
                function_type->kind == TypeKind::Function) {
                check_class_copy_arguments(expr->args, expr->arg_present,
                                           function_type->params,
                                           "<function value>");
            }
        } else if (expr->callee) {
            std::vector<TypePtr> param_types;
            param_types.reserve(expr->callee->params.size());
            for (const Param& param : expr->callee->params) {
                param_types.push_back(param.type);
            }
            check_class_copy_arguments(expr->args, expr->arg_present,
                                       param_types, expr->callee->name);
        }
        break;
    }
    case ExprKind::New: {
        check_class_copy_expr(expr->lhs);
        check_class_copy_expr(expr->array_count);
        for (const ExprPtr& arg : expr->args) check_class_copy_expr(arg);
        if (expr->callee) {
            std::vector<TypePtr> param_types;
            param_types.reserve(expr->callee->params.size());
            for (const Param& param : expr->callee->params) {
                param_types.push_back(param.type);
            }
            check_class_copy_arguments(expr->args, expr->arg_present,
                                       param_types, expr->callee->name);
        }
        break;
    }
    }
}

void Checker::check_class_copy_stmt(const StmtPtr& stmt,
                                    const TypePtr& return_type) {
    if (!stmt) return;
    switch (stmt->kind) {
    case StmtKind::Block:
        for (const StmtPtr& child : stmt->statements) {
            check_class_copy_stmt(child, return_type);
        }
        break;
    case StmtKind::VarDecl: {
        const VariableDeclPtr& var = stmt->var;
        if (!var) break;
        check_class_copy_expr(var->init);
        check_class_copy_expr(var->copy_source);
        for (const ExprPtr& arg : var->ctor_args) {
            check_class_copy_expr(arg);
        }
        if (var->constructor) {
            std::vector<TypePtr> param_types;
            param_types.reserve(var->constructor->params.size());
            for (const Param& param : var->constructor->params) {
                param_types.push_back(param.type);
            }
            check_class_copy_arguments(var->ctor_args, var->ctor_arg_present,
                                       param_types, var->constructor->name);
        }
        break;
    }
    case StmtKind::Expr:
        check_class_copy_expr(stmt->expr);
        break;
    case StmtKind::If:
        check_class_copy_expr(stmt->cond);
        check_class_copy_stmt(stmt->then_branch, return_type);
        check_class_copy_stmt(stmt->else_branch, return_type);
        break;
    case StmtKind::While:
        check_class_copy_expr(stmt->cond);
        check_class_copy_stmt(stmt->body, return_type);
        break;
    case StmtKind::DoWhile:
        check_class_copy_stmt(stmt->body, return_type);
        check_class_copy_expr(stmt->cond);
        break;
    case StmtKind::For:
        check_class_copy_stmt(stmt->init, return_type);
        check_class_copy_expr(stmt->cond);
        check_class_copy_expr(stmt->step);
        check_class_copy_stmt(stmt->body, return_type);
        break;
    case StmtKind::Switch:
        check_class_copy_expr(stmt->expr);
        for (SwitchCase& entry : stmt->cases) {
            check_class_copy_expr(entry.label);
            for (const StmtPtr& child : entry.statements) {
                check_class_copy_stmt(child, return_type);
            }
        }
        break;
    case StmtKind::Return:
        check_class_copy_expr(stmt->expr);
        if (return_type && return_type->kind == TypeKind::Class &&
            stmt->expr && stmt->expr->type &&
            stmt->expr->type->kind == TypeKind::Class &&
            stmt->expr->type->name == return_type->name &&
            !stmt->expr->class_copy_checked) {
            auto class_it = classes_.find(return_type->name);
            if (class_it != classes_.end() && class_it->second.decl) {
                FunctionDeclPtr selected;
                bool source_const = false;
                bool source_rvalue = false;
                if (choose_class_copy_constructor(class_it->second,
                                                  stmt->expr,
                                                  return_type->name,
                                                  stmt->expr->location,
                                                  &selected, &source_const,
                                                  &source_rvalue,
                                                  stmt->return_move)) {
                    stmt->expr->class_copy_ctor = selected;
                    stmt->expr->class_copy_source_const = source_const;
                    stmt->expr->class_copy_rvalue = source_rvalue;
                }
            }
            stmt->expr->class_copy_checked = true;
        }
        break;
    case StmtKind::Exit:
        check_class_copy_expr(stmt->expr);
        break;
    case StmtKind::Break:
    case StmtKind::Continue:
    case StmtKind::Empty:
    case StmtKind::Using:
    case StmtKind::Alias:
        break;
    }
}

void Checker::check_class_copy_function(const FunctionDeclPtr& decl) {
    if (!decl) return;
    for (const Param& param : decl->params) {
        check_class_copy_expr(param.default_value);
    }
    for (const StmtPtr& stmt : decl->body) {
        check_class_copy_stmt(stmt, decl->return_type);
    }
    for (const MemberInit& init : decl->member_inits) {
        check_class_copy_expr(init.value);
        for (const ExprPtr& arg : init.args) {
            check_class_copy_expr(arg);
        }
        if (init.constructor) {
            std::vector<TypePtr> param_types;
            param_types.reserve(init.constructor->params.size());
            for (const Param& param : init.constructor->params) {
                param_types.push_back(param.type);
            }
            check_class_copy_arguments(init.args, init.arg_present,
                                       param_types, init.constructor->name);
        }
    }
}

void Checker::check_class_copy_class(const ClassDeclPtr& decl) {
    if (!decl) return;
    const std::string saved_class = current_class_;
    const bool saved_const = current_method_is_const_;
    current_class_ = decl->name;
    for (const FunctionDeclPtr& method : decl->methods) {
        current_method_is_const_ = method && method->is_const_method;
        check_class_copy_function(method);
    }
    for (const FunctionDeclPtr& ctor : decl->ctors) {
        current_method_is_const_ = false;
        check_class_copy_function(ctor);
    }
    current_method_is_const_ = false;
    check_class_copy_function(decl->dtor);
    current_class_ = saved_class;
    current_method_is_const_ = saved_const;
}

void Checker::refresh_class_field_specials() {
    for (const TopDecl& top : program_.declarations) {
        if (top.kind == TopKind::Struct && top.struct_decl) {
            for (Field& field : top.struct_decl->fields) {
                fill_class_field_specials(field);
            }
            continue;
        }
        if (top.kind != TopKind::Class || !top.class_decl) continue;
        for (Field& field : top.class_decl->fields) {
            fill_class_field_specials(field);
        }
        for (Field& field : top.class_decl->all_fields) {
            fill_class_field_specials(field);
        }
    }
}

void Checker::check_class_value_copies() {
    if (diagnostics_.has_errors()) return;
    refresh_class_field_specials();
    const std::string saved_class = current_class_;
    const bool saved_const = current_method_is_const_;
    for (const TopDecl& top : program_.declarations) {
        switch (top.kind) {
        case TopKind::Class:
            check_class_copy_class(top.class_decl);
            break;
        case TopKind::Function:
            if (top.function && top.function->is_out_of_line) {
                // The definition's body was attached to the in-class
                // declaration and is walked through its TopKind::Class entry.
                break;
            }
            current_class_.clear();
            current_method_is_const_ = false;
            check_class_copy_function(top.function);
            break;
        case TopKind::Variable: {
            const VariableDeclPtr& var = top.variable;
            if (!var) break;
            current_class_.clear();
            current_method_is_const_ = false;
            check_class_copy_expr(var->init);
            check_class_copy_expr(var->copy_source);
            for (const ExprPtr& arg : var->ctor_args) {
                check_class_copy_expr(arg);
            }
            if (var->constructor) {
                std::vector<TypePtr> param_types;
                param_types.reserve(var->constructor->params.size());
                for (const Param& param : var->constructor->params) {
                    param_types.push_back(param.type);
                }
                check_class_copy_arguments(var->ctor_args,
                                           var->ctor_arg_present,
                                           param_types,
                                           var->constructor->name);
            }
            break;
        }
        default:
            break;
        }
    }
    current_class_ = saved_class;
    current_method_is_const_ = saved_const;
}

void Checker::check_member_function(const FunctionDeclPtr& decl, ClassInfo& info,
                                    const std::string& previous_class) {
    if (!decl || !decl->has_body) return;
    const std::string saved_class = previous_class;
    const bool saved_const = current_method_is_const_;

    current_class_ = info.decl->name;
    current_method_is_const_ = decl->is_const_method;
    scopes_.clear();
    block_scopes_.clear();
    push_scope();
    for (const Param& param : decl->params) {
        TypePtr target = strip_reference(param.type);
        declare_local(param.name, param.type, target ? target->is_const : false,
                      param.location);
        if (LocalInfo* binding = lookup_local_mutable(param.name)) {
            binding->is_parameter = true;
        }
    }
    current_return_type_ = decl->return_type;
    loop_depth_ = 0;
    switch_depth_ = 0;

    if (decl->is_constructor) {
        std::unordered_set<std::string> seen;
        bool seen_base = false;
        const ClassInfo* base =
            info.decl->has_base ? find_class(info.decl->base_name) : nullptr;
        // M1D-B2b: validate default construction of a class-typed field
        // (including the accessibility of a user-declared zero-argument
        // constructor) from the containing constructor's context.
        auto field_default_constructible =
            [&](const ClassInfo* field_class, const SourceLocation& field_loc,
                const std::string& field_name) -> bool {
            if (!field_class ||
                !class_default_constructible(*field_class)) {
                error("E_SEMA_CLASS_DEFAULT_CTOR", field_loc,
                      "class field '" + field_name + "' of class '" +
                          info.decl->name +
                          "' has no usable default constructor");
                return false;
            }
            if (!field_class->ctors.empty()) {
                const MethodInfo* zero = nullptr;
                for (const MethodInfo& ctor : field_class->ctors) {
                    if (ctor.param_types.empty()) {
                        zero = &ctor;
                        break;
                    }
                }
                if (!zero) {
                    error("E_SEMA_CLASS_DEFAULT_CTOR", field_loc,
                          "class field '" + field_name + "' of class '" +
                              info.decl->name +
                              "' has no usable default constructor");
                    return false;
                }
                if (!access_allowed(zero->access, field_class->decl->name)) {
                    error("E_SEMA_ACCESS", field_loc,
                          "default constructor of class field '" + field_name +
                              "' is not accessible");
                    return false;
                }
            }
            return true;
        };
        for (MemberInit& init : decl->member_inits) {
            if (init.is_base) {
                if (!base) {
                    error("E_SEMA_MEMBER_INIT_UNKNOWN", init.location,
                          "class '" + info.decl->name + "' has no base class to initialize");
                    continue;
                }
                if (seen_base) {
                    error("E_SEMA_MEMBER_INIT_DUPLICATE", init.location,
                          "base class '" + base->decl->short_name +
                              "' is initialized more than once in the constructor");
                    continue;
                }
                seen_base = true;
                init.constructor.reset();
                init.implicit_move = false;
                // M1D-B2b: a single same-type non-const base rvalue argument
                // uses the implicit memberwise move when the base class
                // declares no user move constructor.
                if (init.args.size() == 1 && init.args[0] &&
                    (init.arg_present.empty() || init.arg_present[0] != 0) &&
                    !class_has_user_move_constructor(*base)) {
                    TypePtr arg_type = check_expr(init.args[0]);
                    TypePtr arg_value = strip_reference(arg_type);
                    if (arg_value && arg_value->kind == TypeKind::Class &&
                        arg_value->name == base->decl->name &&
                        !is_lvalue(init.args[0]) && !arg_value->is_const) {
                        if (!implicit_field_move_constructible(*base, false)) {
                            error("E_SEMA_CLASS_INIT", init.location,
                                  "implicit move initialization of base class '" +
                                      base->decl->short_name +
                                      "' cannot move a class field for this "
                                      "source");
                        } else {
                            init.implicit_move = true;
                        }
                    }
                }
                if (init.implicit_move) {
                    continue;
                }
                auto call = std::make_shared<Expr>();
                call->location = init.location;
                call->args = init.args;
                call->arg_present = init.arg_present;
                if (base->ctors.empty()) {
                    if (!init.args.empty()) {
                        error("E_SEMA_OVERLOAD_UNRESOLVED", init.location,
                              "base class '" + base->decl->short_name +
                                  "' has no user-declared constructor to call");
                    } else if (!class_default_constructible(*base)) {
                        error("E_SEMA_CLASS_DEFAULT_CTOR", init.location,
                              "base class '" + base->decl->short_name +
                                  "' has no usable default constructor");
                    }
                    init.constructor.reset();
                } else {
                    const MethodInfo* selected = select_constructor(
                        base->ctors, call, base->decl->short_name, init.location);
                    if (selected) {
                        if (selected->access == Access::Private) {
                            error("E_SEMA_ACCESS", init.location,
                                  "constructor of base class '" +
                                      base->decl->short_name + "' is not accessible");
                        }
                        init.constructor = selected->decl;
                    }
                }
                continue;
            }
            if (!seen.insert(init.field).second) {
                error("E_SEMA_MEMBER_INIT_DUPLICATE", init.location,
                      "field '" + init.field +
                          "' is initialized more than once in the constructor");
                continue;
            }
            const Field* field = find_own_class_field(info, init.field);
            if (!field) {
                error("E_SEMA_MEMBER_INIT_UNKNOWN", init.location,
                      "class '" + info.decl->name + "' has no direct field '" +
                          init.field + "' (base fields are initialized through the "
                                      "base constructor)");
                continue;
            }
            if (field->type->kind == TypeKind::Reference) {
                TypePtr target = field->type->element;
                if (init.value) {
                    check_expr(init.value, target);
                    can_bind_reference(init.value, target);
                }
            } else if (is_class_object_array(field->type)) {
                // M1D-B2b: class-array fields have no member initializer
                // form; every element is default-constructed in place.
                error("E_SEMA_CLASS_INIT", init.location,
                      "class array field '" + field->name +
                          "' cannot be initialized in a constructor member "
                          "initializer list; its elements are default-constructed");
                continue;
            } else if (field->type->kind == TypeKind::Class) {
                // M1D-B2b: a class field is initialized by a constructor call
                // `c(args...)`. Zero arguments request default construction
                // through the field class's own constructor/default chain; a
                // non-empty list selects a constructor with the ordinary
                // overload rules, except that a single same-type class lvalue
                // with no user-declared copy constructor is implicit
                // memberwise copy construction (mirroring `C b = a;`).
                auto field_class_it = classes_.find(field->type->name);
                const ClassInfo* field_class =
                    field_class_it == classes_.end() ? nullptr
                                                     : &field_class_it->second;
                init.constructor.reset();
                init.implicit_copy = false;
                init.implicit_move = false;
                if (init.args.empty()) {
                    field_default_constructible(field_class, init.location,
                                                field->name);
                } else {
                    // `c(other)` with a same-type class lvalue and no
                    // user-declared copy constructor is implicit memberwise
                    // copy construction (the same rule as `C b = a;`). A user
                    // copy constructor takes part in the ordinary overload
                    // selection below like every other constructor.
                    bool implicit_copy = false;
                    bool implicit_move = false;
                    bool implicit_source_const = false;
                    if (field_class && init.args.size() == 1 &&
                        init.args[0] != nullptr &&
                        !(init.arg_present.size() == 1 &&
                          init.arg_present[0] == 0)) {
                        bool has_user_copy_ctor = false;
                        for (const MethodInfo& ctor : field_class->ctors) {
                            if (!ctor.decl || ctor.param_types.size() != 1) {
                                continue;
                            }
                            TypePtr param = ctor.param_types[0];
                            if (!param || param->kind != TypeKind::Reference ||
                                param->is_rvalue || !param->element) {
                                continue;
                            }
                            if (param->element->kind == TypeKind::Class &&
                                param->element->name == field->type->name) {
                                has_user_copy_ctor = true;
                                break;
                            }
                        }
                        const bool has_user_move_ctor =
                            class_has_user_move_constructor(*field_class);
                        TypePtr arg_type = check_expr(init.args[0]);
                        TypePtr arg_value = strip_reference(arg_type);
                        if (arg_value && arg_value->kind == TypeKind::Class &&
                            arg_value->name == field->type->name) {
                            if (!is_lvalue(init.args[0]) &&
                                !arg_value->is_const &&
                                !has_user_move_ctor) {
                                // M1D-B2b: rvalue class field initializer with
                                // no user move constructor uses the implicit
                                // memberwise move (even when a user copy
                                // constructor is declared).
                                implicit_move = true;
                            } else if (!has_user_copy_ctor &&
                                       is_lvalue(init.args[0])) {
                                implicit_copy = true;
                                implicit_source_const = arg_value->is_const;
                            }
                        }
                    }
                    if (implicit_move) {
                        if (field_class &&
                            !implicit_field_move_constructible(*field_class,
                                                               false)) {
                            error("E_SEMA_CLASS_INIT", init.location,
                                  "implicit move initialization of class field '" +
                                      field->name +
                                      "' cannot move one of its class fields for "
                                      "this source");
                        } else {
                            init.implicit_move = true;
                        }
                    } else if (implicit_copy) {
                        if (field_class &&
                            !implicit_field_copy_constructible(
                                *field_class, implicit_source_const)) {
                            error("E_SEMA_CLASS_INIT", init.location,
                                  "implicit copy initialization of class field '" +
                                      field->name +
                                      "' cannot copy one of its class fields for "
                                      "this source");
                        } else {
                            init.implicit_copy = true;
                        }
                    } else if (!field_class || field_class->ctors.empty()) {
                        error("E_SEMA_OVERLOAD_UNRESOLVED", init.location,
                              "class field '" + field->name +
                                  "' has no user-declared constructor to call");
                    } else {
                        auto call = std::make_shared<Expr>();
                        call->location = init.location;
                        call->args = init.args;
                        call->arg_present = init.arg_present;
                        const MethodInfo* selected = select_constructor(
                            field_class->ctors, call,
                            field_class->decl->short_name, init.location);
                        if (selected) {
                            if (selected->access == Access::Private) {
                                error("E_SEMA_ACCESS", init.location,
                                      "constructor of class field '" +
                                          field->name + "' is not accessible");
                            }
                            init.constructor = selected->decl;
                        }
                    }
                }
            } else if (init.args.size() != 1) {
                error("E_SEMA_OVERLOAD_UNRESOLVED", init.location,
                      "field '" + init.field +
                          "' takes exactly one initializer expression");
            } else if (init.value) {
                check_initializer(field->type, init.value);
            }
            const std::vector<Field>& fields = info.decl->all_fields.empty()
                                                   ? info.decl->fields
                                                   : info.decl->all_fields;
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (fields[i].name == init.field) {
                    init.field_index = static_cast<int64_t>(i);
                    break;
                }
            }
        }
        if (base && !seen_base) {
            if (base->ctors.empty()) {
                if (!class_default_constructible(*base)) {
                    error("E_SEMA_CLASS_DEFAULT_CTOR", decl->location,
                          "base class '" + base->decl->short_name +
                              "' has no usable default constructor");
                }
            } else {
                auto call = std::make_shared<Expr>();
                call->location = decl->location;
                const MethodInfo* selected = select_constructor(
                    base->ctors, call, base->decl->short_name, decl->location);
                if (selected && selected->access == Access::Private) {
                    error("E_SEMA_ACCESS", decl->location,
                          "default constructor of base class '" +
                              base->decl->short_name + "' is not accessible");
                }
            }
        }
        // M1D-B2b: every class-typed field must either be named in this
        // constructor's initializer list or be default-constructible. Const
        // class fields keep the existing rule below (E_SEMA_CONST_FIELD_INIT).
        // Class-array fields cannot be named in the list, so every element is
        // always default-constructed at the field's declaration point.
        for (const Field& field : info.decl->fields) {
            if (!field.type) continue;
            const bool class_field = field.type->kind == TypeKind::Class;
            const bool class_array_field = is_class_object_array(field.type);
            if (!class_field && !class_array_field) continue;
            if (class_field && (field.is_const || field.type->is_const)) {
                continue;
            }
            if (class_field) {
                bool initialized = false;
                for (const MemberInit& init : decl->member_inits) {
                    if (!init.is_base && init.field == field.name) {
                        initialized = true;
                        break;
                    }
                }
                if (initialized) continue;
            }
            const TypePtr element = class_field ? field.type
                                                : class_array_element(field.type);
            auto field_class_it =
                element ? classes_.find(element->name) : classes_.end();
            const ClassInfo* field_class =
                field_class_it == classes_.end() ? nullptr
                                                 : &field_class_it->second;
            field_default_constructible(field_class, decl->location,
                                        field.name);
        }
        // M1D-B2b: an omitted struct field that stores class objects by value
        // needs its contained class default constructors. A member
        // initializer supplying the struct field initializes it instead.
        for (const Field& field : info.decl->fields) {
            if (!field.type || field.type->kind == TypeKind::Class ||
                is_class_object_array(field.type) ||
                !type_contains_class_field(field.type)) {
                continue;
            }
            bool initialized = false;
            for (const MemberInit& init : decl->member_inits) {
                if (!init.is_base && init.field == field.name) {
                    initialized = true;
                    break;
                }
            }
            if (initialized) continue;
            if (!struct_default_constructible(field.type)) {
                error("E_SEMA_CLASS_DEFAULT_CTOR", decl->location,
                      "struct field '" + field.name + "' of class '" +
                          info.decl->name +
                          "' has a class field with no usable default "
                          "constructor");
            }
        }
    }

    for (const StmtPtr& stmt : decl->body) {
        check_stmt(stmt);
    }

    pop_scope();
    scopes_.clear();
    block_scopes_.clear();
    current_return_type_.reset();
    current_class_ = saved_class;
    current_method_is_const_ = saved_const;
}

bool Checker::merge_member_declaration(FunctionDecl& target, FunctionDecl& source,
                                       bool adopt_definition) {
    if (target.params.size() != source.params.size()) {
        error("E_SEMA_FUNCTION_REDEFINITION", source.location,
              "member declaration parameters do not match the earlier declaration");
        return false;
    }
    for (std::size_t i = 0; i < target.params.size(); ++i) {
        Param& old_param = target.params[i];
        Param& new_param = source.params[i];
        if (old_param.default_value && new_param.default_value) {
            error("E_SEMA_DEFAULT_REDEFINITION", new_param.location,
                  "default argument for parameter " + std::to_string(i + 1) +
                      " is specified more than once");
            return false;
        }
        // A later declaration may add a default the earlier one did not have;
        // both forms then carry the same default (the free-function rule).
        if (old_param.default_value && !new_param.default_value) {
            new_param.default_value = old_param.default_value;
        } else if (!old_param.default_value && new_param.default_value) {
            old_param.default_value = new_param.default_value;
        }
    }
    target.is_virtual = target.is_virtual || source.is_virtual;
    target.is_override = target.is_override || source.is_override;
    target.is_final = target.is_final || source.is_final;
    target.is_explicit = target.is_explicit || source.is_explicit;
    if (adopt_definition) {
        // Keep the declaration object identity (and its access/location), but
        // adopt the definition's parameter names, body and constructor
        // initializer list so the body is checked and lowered against the
        // declaration that introduced the member.
        target.params = source.params;
        target.body = source.body;
        target.has_body = source.has_body;
        target.member_inits = source.member_inits;
        target.is_deleted = source.is_deleted;
    }
    return true;
}

void Checker::check_constructor_const_field_inits(const FunctionDeclPtr& ctor,
                                                  const ClassInfo& info) {
    if (!ctor) return;
    for (const Field& field : info.decl->fields) {
        if (!field.is_const && field.type->kind != TypeKind::Reference) continue;
        bool initialized = false;
        for (const MemberInit& init : ctor->member_inits) {
            if (!init.is_base && init.field == field.name) {
                initialized = true;
                break;
            }
        }
        if (!initialized) {
            error("E_SEMA_CONST_FIELD_INIT", ctor->location,
                  "const field '" + field.name +
                      "' must be initialized in the constructor initializer list");
        }
    }
}

void Checker::check_out_of_line_definition(FunctionDeclPtr decl) {
    if (!decl) return;
    const std::string owner = decl->owner_class;
    auto class_it = classes_.find(owner);
    if (class_it == classes_.end() || !class_it->second.checked ||
        !class_it->second.decl || !class_it->second.decl->complete) {
        error("E_SEMA_INCOMPLETE_TYPE", decl->location,
              "out-of-line definition of class '" + owner +
                  "' requires the complete class definition first");
        return;
    }
    ClassInfo& info = class_it->second;

    const std::string saved_namespace = current_namespace_;
    const std::string saved_class = current_class_;
    const bool saved_const = current_method_is_const_;
    const std::string saved_class_scope = class_scope_name_;
    struct DefinitionScopeGuard {
        std::string* namespace_slot;
        std::string* class_slot;
        std::string* class_scope_slot;
        bool* const_slot;
        std::string saved_namespace;
        std::string saved_class;
        std::string saved_class_scope;
        bool saved_const;
        ~DefinitionScopeGuard() {
            *namespace_slot = saved_namespace;
            *class_slot = saved_class;
            *class_scope_slot = saved_class_scope;
            *const_slot = saved_const;
        }
    } guard{&current_namespace_, &current_class_, &class_scope_name_,
            &current_method_is_const_, saved_namespace, saved_class,
            saved_class_scope, saved_const};
    const std::size_t namespace_separator = owner.rfind("::");
    current_namespace_ = namespace_separator == std::string::npos
                             ? ""
                             : owner.substr(0, namespace_separator);
    class_scope_name_ = owner;

    TypePtr return_type;
    if (decl->is_constructor || decl->is_destructor) {
        decl->return_type = makeScalar(TypeKind::Void);
        return_type = decl->return_type;
    } else {
        if (contains_auto(decl->return_type)) {
            error("E_SEMA_AUTO_SCOPE", decl->location,
                  "auto is not allowed in member function return types");
            return;
        }
        return_type = resolve_type(decl->return_type, true);
        if (!return_type) return;
        decl->return_type = return_type;
        if (contains_class_value(return_type) &&
            return_type->kind != TypeKind::Class) {
            error("E_SEMA_CLASS_RETURN", decl->location,
                  "class arrays cannot be returned by value in M1C: " +
                      decl->name + " (return a class pointer, reference or single class object)");
            return;
        }
        if (return_type->kind == TypeKind::Array) {
            error("E_SEMA_FUNCTION_RETURN_ARRAY", decl->location,
                  "member function '" + decl->name +
                      "' cannot return an array; return a pointer or a struct instead");
            return;
        }
    }

    std::vector<TypePtr> param_types;
    std::unordered_set<std::string> param_names;
    for (Param& param : decl->params) {
        if (contains_auto(param.type)) {
            error("E_SEMA_AUTO_SCOPE", param.location,
                  "auto is not allowed in parameter types");
        }
        TypePtr resolved;
        if (param.type && param.type->kind == TypeKind::Array) {
            resolved = decay_array_type(resolve_type(param.type, false));
        } else {
            resolved = resolve_type(param.type, true);
        }
        if (!resolved) return;
        param.type = resolved;
        if (contains_class_value(resolved) &&
            resolved->kind != TypeKind::Class) {
            error("E_SEMA_CLASS_PARAM", param.location,
                  "class arrays cannot be passed by value in M1C: " + decl->name +
                      " (pass a class pointer or reference)");
        }
        if (resolved->kind == TypeKind::Void) {
            error("E_SEMA_PARAM_VOID", param.location,
                  "a parameter cannot have type void");
        }
        if (resolved->kind == TypeKind::Array) {
            error("E_SEMA_PARAM_ARRAY", param.location,
                  "array parameters are not supported in M0; use a pointer");
        } else if (is_plain_array_rvalue_reference(resolved)) {
            error("E_SEMA_PARAM_ARRAY", param.location,
                  "plain-array rvalue-reference parameters are not supported in M0; "
                  "arrays have no value ABI");
        }
        if (!param_names.insert(param.name).second) {
            error("E_SEMA_PARAM_DUPLICATE", param.location,
                  "duplicate parameter '" + param.name + "'");
        }
        if (param.default_value) {
            // The in-class declaration owns default arguments; an out-of-line
            // definition is a later declaration and must not repeat or add
            // them beyond the staged member-default surface.
            error("E_SEMA_METHOD_DEFAULT", param.location,
                  "default arguments cannot be given on an out-of-line member "
                  "definition");
        }
        param_types.push_back(resolved);
    }

    if (decl->is_constructor) {
        for (const MethodInfo& ctor : info.ctors) {
            if (!ctor.decl) continue;
            if (!same_signature_list(ctor.param_types, param_types)) continue;
            FunctionDeclPtr target = ctor.decl;
            if (target->is_deleted) {
                error("E_SEMA_DELETED_FUNCTION", decl->location,
                      "cannot define deleted constructor of class '" + owner + "'");
                return;
            }
            if (target->has_body) {
                error("E_SEMA_FUNCTION_REDEFINITION", decl->location,
                      "duplicate definition of constructor of class '" + owner + "'");
                return;
            }
            if (!merge_member_declaration(*target, *decl, true)) return;
            check_constructor_const_field_inits(target, info);
            check_member_function(target, info, saved_class);
            return;
        }
        error("E_SEMA_UNKNOWN_MEMBER", decl->location,
              "class '" + owner +
                  "' has no constructor matching this out-of-line definition");
        return;
    }

    if (decl->is_destructor) {
        FunctionDeclPtr target = info.decl->dtor;
        if (!target) {
            error("E_SEMA_UNKNOWN_MEMBER", decl->location,
                  "class '" + owner + "' has no destructor declaration");
            return;
        }
        if (target->is_deleted) {
            error("E_SEMA_DELETED_FUNCTION", decl->location,
                  "cannot define deleted destructor of class '" + owner + "'");
            return;
        }
        if (target->is_pure) {
            error("E_SEMA_PURE_WITH_BODY", decl->location,
                  "a pure virtual destructor cannot have an out-of-line definition");
            return;
        }
        if (target->has_body) {
            error("E_SEMA_FUNCTION_REDEFINITION", decl->location,
                  "duplicate definition of destructor of class '" + owner + "'");
            return;
        }
        if (!param_types.empty()) {
            error("E_SEMA_ARGUMENT_COUNT", decl->location,
                  "a destructor definition takes no parameters");
            return;
        }
        if (!merge_member_declaration(*target, *decl, true)) return;
        check_member_function(target, info, saved_class);
        return;
    }

    std::string key;
    if (decl->is_conversion) {
        TypePtr conversion_target = strip_reference(return_type);
        if (conversion_target && conversion_target->is_const) {
            conversion_target = std::make_shared<Type>(*conversion_target);
            conversion_target->is_const = false;
        }
        key = "conv|" + signature_type_key(conversion_target);
    } else {
        key = method_signature_key(param_types, decl->is_const_method);
    }
    auto own_it = info.own_methods.find(decl->name);
    if (own_it == info.own_methods.end()) {
        error("E_SEMA_UNKNOWN_MEMBER", decl->location,
              "class '" + owner + "' has no member function '" + decl->name +
                  "' to define out of line");
        return;
    }
    const MethodInfo* matched = nullptr;
    for (const MethodInfo& method : own_it->second) {
        if (method.decl && method.decl->signature_key == key) {
            matched = &method;
            break;
        }
    }
    if (!matched) {
        error("E_SEMA_FUNCTION_REDEFINITION", decl->location,
              "out-of-line definition of '" + owner + "::" + decl->name +
                  "' does not match any declaration in the class");
        return;
    }
    FunctionDeclPtr target = matched->decl;
    const bool same_kind =
        target->is_operator == decl->is_operator &&
        target->is_conversion == decl->is_conversion &&
        target->operator_name == decl->operator_name &&
        target->is_operator_assign == decl->is_operator_assign;
    if (!same_kind) {
        error("E_SEMA_FUNCTION_REDEFINITION", decl->location,
              "out-of-line definition of '" + owner + "::" + decl->name +
                  "' changes the declared member kind");
        return;
    }
    if (target->is_conversion &&
        target->is_const_method != decl->is_const_method) {
        error("E_SEMA_FUNCTION_REDEFINITION", decl->location,
              "out-of-line definition of conversion function of class '" + owner +
                  "' does not match the declared const qualifier");
        return;
    }
    if (!same_type(target->return_type, return_type)) {
        error("E_SEMA_OVERLOAD_RETURN", decl->location,
              "out-of-line definition of '" + owner + "::" + decl->name +
                  "' must keep the declared return type");
        return;
    }
    if (target->is_deleted) {
        error("E_SEMA_DELETED_FUNCTION", decl->location,
              "cannot define deleted member function '" + owner + "::" +
                  decl->name + "'");
        return;
    }
    if (target->is_pure) {
        error("E_SEMA_PURE_WITH_BODY", decl->location,
              "a pure virtual member function cannot have an out-of-line "
              "definition: " + owner + "::" + decl->name);
        return;
    }
    if (target->has_body) {
        error("E_SEMA_FUNCTION_REDEFINITION", decl->location,
              "duplicate definition of member function '" + owner + "::" +
                  decl->name + "'");
        return;
    }
    if (!merge_member_declaration(*target, *decl, true)) return;
    check_member_function(target, info, saved_class);
}

void Checker::check_class(ClassDeclPtr decl) {
    if (!decl) return;
    const std::string& name = decl->name;

    if (structs_.count(name) || enums_.count(name) || type_decls_.count(name)) {
        error("E_SEMA_TYPE_CONFLICT", decl->location,
              "type name '" + name + "' is already a struct, enum or type");
        return;
    }

    auto existing = classes_.find(name);
    if (!decl->complete) {
        // RC-DEC-01: `class C;` is a forward declaration. Repeated forward
        // declarations are allowed; a forward declaration after the complete
        // definition is not. The entry stays incomplete until the one complete
        // definition is checked at its own source position.
        if (existing != classes_.end()) {
            if (existing->second.checked) {
                error("E_SEMA_CLASS_REDEFINITION", decl->location,
                      "forward declaration after class definition: " + name);
                return;
            }
            if (!existing->second.decl) existing->second.decl = decl;
        } else {
            ClassInfo& info = classes_[name];
            info.decl = decl;
        }
        return;
    }

    if (existing != classes_.end() && existing->second.checked) {
        if (existing->second.decl.get() == decl.get()) return;
        error("E_SEMA_CLASS_REDEFINITION", decl->location,
              "duplicate class definition: " + name);
        return;
    }

    ClassInfo& info = classes_[name];
    if (info.checking) {
        error("E_SEMA_INHERITANCE_CYCLE", decl->location,
              "class inheritance cycle involving '" + name + "'");
        return;
    }
    if (info.decl && info.decl->complete && info.decl.get() != decl.get()) {
        error("E_SEMA_CLASS_REDEFINITION", decl->location,
              "duplicate class definition: " + name);
        return;
    }
    // Replace a previously checked forward declaration with the complete
    // definition at this point.
    info.decl = decl;
    info.checking = true;

    const ClassInfo* base_info = nullptr;
    if (decl->has_base) {
        ClassInfo* base_ptr = nullptr;
        auto base_it = classes_.find(decl->base_name);
        if (base_it != classes_.end()) {
            base_ptr = &base_it->second;
            if (base_ptr == &info || decl->base_name == name) {
                error("E_SEMA_INHERITANCE_CYCLE", decl->location,
                      "class '" + name + "' cannot derive from itself");
                info.checking = false;
                return;
            }
            if (!base_ptr->decl || !base_ptr->decl->complete) {
                // A forward declaration was already checked: the base is
                // incomplete at this definition point even if the complete
                // definition follows later.
                error("E_SEMA_INHERITANCE_BASE", decl->location,
                      "base class '" + decl->base_name + "' is incomplete");
                info.checking = false;
                return;
            }
            if (!base_ptr->checked) {
                if (base_ptr->checking) {
                    error("E_SEMA_INHERITANCE_CYCLE", decl->location,
                          "class inheritance cycle involving '" + name + "'");
                    info.checking = false;
                    return;
                }
                check_class(base_ptr->decl);
            }
        } else {
            // No declaration checked yet: a class whose complete definition
            // appears later without an earlier forward declaration resolves on
            // demand (the pre-existing out-of-order class rule). A forward
            // declaration seen earlier would have created the classes_ entry.
            auto declaration_it = class_decls_.find(decl->base_name);
            if (declaration_it == class_decls_.end() ||
                !declaration_it->second || !declaration_it->second->complete) {
                if (structs_.count(decl->base_name) ||
                    struct_decls_.count(decl->base_name) ||
                    enums_.count(decl->base_name) ||
                    type_decls_.count(decl->base_name)) {
                    error("E_SEMA_INHERITANCE_BASE", decl->location,
                          "struct/enum/type inheritance is not supported; base '" +
                              decl->base_name + "' is not a class");
                } else {
                    error("E_SEMA_INHERITANCE_BASE", decl->location,
                          "unknown base class '" + decl->base_name + "'");
                }
                info.checking = false;
                return;
            }
            check_class(declaration_it->second);
            auto resolved_it = classes_.find(decl->base_name);
            if (resolved_it != classes_.end()) base_ptr = &resolved_it->second;
        }
        if (!base_ptr || !base_ptr->checked || !base_ptr->decl ||
            !base_ptr->decl->complete) {
            if (!diagnostics_.has_errors()) {
                error("E_SEMA_INHERITANCE_BASE", decl->location,
                      "base class '" + decl->base_name + "' is incomplete");
            }
            info.checking = false;
            return;
        }
        if (base_ptr->decl->is_final) {
            error("E_SEMA_FINAL_CLASS", decl->location,
                  "cannot derive from final class '" + decl->base_name + "'");
            info.checking = false;
            return;
        }
        base_info = base_ptr;
    }

    // RC-DEC-08: class-scope using/alias declarations are visible while the
    // fields and member signatures are checked. Set up the class scope for
    // the remainder of this call (restored on every exit path by the guard).
    struct ClassScopeGuard {
        std::string* namespace_slot;
        std::string* class_slot;
        std::string saved_namespace;
        std::string saved_class;
        ~ClassScopeGuard() {
            *namespace_slot = saved_namespace;
            *class_slot = saved_class;
        }
    } class_scope_guard{&current_namespace_, &class_scope_name_,
                        current_namespace_, class_scope_name_};
    {
        const std::size_t namespace_separator = name.rfind("::");
        current_namespace_ = namespace_separator == std::string::npos
                                 ? ""
                                 : name.substr(0, namespace_separator);
    }
    class_scope_name_ = name;
    process_class_declaration_scope(info, true);

    // Fields and layout: base fields come first, then fields declared here.
    std::unordered_set<std::string> field_names;
    for (Field& field : decl->fields) {
        if (contains_auto(field.type)) {
            error("E_SEMA_AUTO_SCOPE", field.location,
                  "auto is not allowed in class fields");
            info.checking = false;
            return;
        }
        TypePtr resolved = resolve_type(field.type, true);
        field.type = resolved;
        // M1D-B2b: a single non-array class object, or a fixed-size array of
        // class objects (`C a[N]` / `C[N] a`), may be stored by value in a
        // class field. Other class-containing field shapes stay rejected, as
        // do struct class fields and class references.
        const bool class_field = resolved && resolved->kind == TypeKind::Class;
        const bool class_array_field = is_class_object_array(resolved);
        if (contains_class_value(resolved) && !class_field &&
            !class_array_field) {
            error("E_SEMA_CLASS_FIELD", field.location,
                  "class objects cannot be stored by value here: " + field.name +
                      " (only a single class field or a fixed class-array field "
                      "is supported in M1D-B2b; use a pointer or reference "
                      "otherwise)");
        }
        if (class_field || class_array_field) {
            const TypePtr element = class_field ? resolved
                                                : class_array_element(resolved);
            auto field_class_it =
                element ? classes_.find(element->name) : classes_.end();
            if (element && field_class_it != classes_.end() &&
                field_class_it->second.decl &&
                field_class_it->second.decl->is_abstract) {
                error("E_SEMA_ABSTRACT_CLASS", field.location,
                      (class_array_field ? "class array field '"
                                         : "class field '") +
                          field.name + "' cannot have abstract class type '" +
                          field_class_it->second.decl->short_name + "'");
            }
            if (element && field_class_it != classes_.end() &&
                field_class_it->second.checked) {
                field.copy_ctor =
                    select_field_copy_constructor(field_class_it->second, false);
                field.const_copy_ctor =
                    select_field_copy_constructor(field_class_it->second, true);
                field.move_ctor =
                    select_field_move_constructor(field_class_it->second, false);
                field.const_move_ctor =
                    select_field_move_constructor(field_class_it->second, true);
                std::vector<const MethodInfo*> assignment_copies;
                std::vector<const MethodInfo*> assignment_moves;
                collect_assignment_operators(field_class_it->second,
                                             &assignment_copies,
                                             &assignment_moves);
                field.has_copy_assign = !assignment_copies.empty();
                field.has_move_assign = !assignment_moves.empty();
                const MethodInfo* copy_assign =
                    select_assignment_operator(assignment_copies, false);
                const MethodInfo* const_copy_assign =
                    select_assignment_operator(assignment_copies, true);
                const MethodInfo* move_assign =
                    select_assignment_operator(assignment_moves, false);
                const MethodInfo* const_move_assign =
                    select_assignment_operator(assignment_moves, true);
                field.copy_assign =
                    copy_assign ? copy_assign->decl : nullptr;
                field.const_copy_assign =
                    const_copy_assign ? const_copy_assign->decl : nullptr;
                field.move_assign =
                    move_assign ? move_assign->decl : nullptr;
                field.const_move_assign =
                    const_move_assign ? const_move_assign->decl : nullptr;
            }
        }
        if (resolved->kind == TypeKind::Reference &&
            !(resolved->element && resolved->element->kind == TypeKind::Class)) {
            error("E_SEMA_REFERENCE_FIELD", field.location,
                  "only class reference fields are supported in M1C");
        }
        if (resolved->kind == TypeKind::Void) {
            error("E_SEMA_FIELD_VOID", field.location,
                  "a field cannot have type void");
        }
        if (!field_names.insert(field.name).second) {
            error("E_SEMA_FIELD_DUPLICATE", field.location,
                  "duplicate field '" + field.name + "'");
        }
        if (base_info && find_class_field(*base_info, field.name)) {
            error("E_SEMA_FIELD_DUPLICATE", field.location,
                  "field '" + field.name + "' hides an inherited field; field "
                  "hiding is not supported in M1C");
        }
        if (field.name == decl->short_name) {
            error("E_SEMA_MEMBER_NAME_CONFLICT", field.location,
                  "field name '" + field.name + "' conflicts with the class name");
        }
        field.owner_class = name;
    }
    // M1D-B2b: a class without user constructors gets the implicit default
    // constructor, which must be able to default-construct every class-typed
    // field. Reject the declaration when such a field has no usable default
    // constructor (a class with user constructors is validated per
    // constructor in check_member_function).
    if (decl->ctors.empty()) {
        for (const Field& field : decl->fields) {
            if (!field.type) continue;
            const bool class_field = field.type->kind == TypeKind::Class;
            const bool class_array_field = is_class_object_array(field.type);
            if (!class_field && !class_array_field) {
                if (type_contains_class_field(field.type) &&
                    !struct_default_constructible(field.type)) {
                    error("E_SEMA_CLASS_DEFAULT_CTOR", field.location,
                          "struct field '" + field.name + "' of class '" +
                              name + "' has a class field with no usable "
                              "default constructor");
                }
                continue;
            }
            const TypePtr element = class_field ? field.type
                                                : class_array_element(field.type);
            if (!element) continue;
            auto field_class_it = classes_.find(element->name);
            if (field_class_it == classes_.end() ||
                field_class_it->second.decl == decl ||
                !class_default_constructible(field_class_it->second)) {
                error("E_SEMA_CLASS_DEFAULT_CTOR", field.location,
                      "class field '" + field.name + "' of class '" + name +
                          "' has no usable default constructor");
            }
        }
    }
    {
        decl->all_fields.clear();
        int64_t offset = 0;
        int64_t alignment = 1;
        if (base_info) {
            decl->all_fields = base_info->decl->all_fields.empty()
                                   ? base_info->decl->fields
                                   : base_info->decl->all_fields;
            offset = base_info->decl->size;
            alignment = base_info->decl->align;
        }
        for (Field& field : decl->fields) {
            const int64_t field_size = size_of(field.type);
            const int64_t field_align = align_of(field.type);
            offset = align_to(offset, field_align);
            field.offset = offset;
            offset += field_size;
            alignment = std::max(alignment, field_align);
            decl->all_fields.push_back(field);
        }
        decl->align = alignment;
        if (decl->fields.empty() && base_info) {
            decl->size = base_info->decl->size;
        } else {
            decl->size = decl->all_fields.empty() ? 1 : align_to(offset, alignment);
        }
    }

    auto prepare_signature = [&](const FunctionDeclPtr& member, MethodInfo& out,
                                 bool is_ctor, bool is_dtor) {
        out.decl = member;
        out.is_ctor = is_ctor;
        out.is_dtor = is_dtor;
        out.is_const = member->is_const_method;
        out.access = member->access;
        out.owner_class = member->owner_class;

        if (is_ctor || is_dtor) {
            member->return_type = makeScalar(TypeKind::Void);
            out.return_type = member->return_type;
        } else {
            if (contains_auto(member->return_type)) {
                error("E_SEMA_AUTO_SCOPE", member->location,
                      "auto is not allowed in member function return types");
            }
            TypePtr return_type = resolve_type(member->return_type, true);
            member->return_type = return_type;
            out.return_type = return_type;
            if (contains_class_value(return_type) &&
                return_type->kind != TypeKind::Class) {
                error("E_SEMA_CLASS_RETURN", member->location,
                      "class arrays cannot be returned by value in M1C: " +
                          member->name +
                          " (return a class pointer, reference or single class object)");
            }
            if (return_type->kind == TypeKind::Array) {
                error("E_SEMA_FUNCTION_RETURN_ARRAY", member->location,
                      "member function '" + member->name +
                          "' cannot return an array; return a pointer or a struct instead");
            }
        }

        std::vector<TypePtr> param_types;
        std::unordered_set<std::string> param_names;
        for (Param& param : member->params) {
            if (contains_auto(param.type)) {
                error("E_SEMA_AUTO_SCOPE", param.location,
                      "auto is not allowed in parameter types");
            }
            TypePtr resolved;
            if (param.type && param.type->kind == TypeKind::Array) {
                // RC-TYP-02: array-typed parameters (including class arrays)
                // are adjusted to pointers, so a method signature uses the
                // same effective parameter type as the equivalent T* spelling.
                resolved = decay_array_type(resolve_type(param.type, false));
            } else {
                resolved = resolve_type(param.type, true);
            }
            param.type = resolved;
            if (contains_class_value(resolved) &&
                resolved->kind != TypeKind::Class) {
                error("E_SEMA_CLASS_PARAM", param.location,
                      "class arrays cannot be passed by value in M1C: " +
                          member->name +
                          " (pass a class pointer or reference)");
            }
            if (resolved->kind == TypeKind::Void) {
                error("E_SEMA_PARAM_VOID", param.location,
                      "a parameter cannot have type void");
            }
            if (resolved->kind == TypeKind::Array) {
                error("E_SEMA_PARAM_ARRAY", param.location,
                      "array parameters are not supported in M0; use a pointer");
            } else if (is_plain_array_rvalue_reference(resolved)) {
                error("E_SEMA_PARAM_ARRAY", param.location,
                      "plain-array rvalue-reference parameters are not supported "
                      "in M0; arrays have no value ABI");
            }
            if (param.default_value) {
                // RC-EXP-06 phase 2a: the call operator is the only member
                // function that may declare default arguments. They follow the
                // free-function rules and are materialized into every call
                // site by resolve_call_operator.
                if (!(member->is_operator && member->operator_name == "()")) {
                    error("E_SEMA_METHOD_DEFAULT", param.location,
                          "default arguments on member functions are not supported in M1C");
                } else if (resolved->kind == TypeKind::Reference) {
                    error("E_SEMA_DEFAULT_REFERENCE", param.location,
                          "reference parameters cannot have default arguments in M0");
                } else {
                    // Resolve bare names in the default expression from the
                    // class's own namespace (signature preparation runs before
                    // check_class enters the class scope).
                    const std::string saved_namespace = current_namespace_;
                    const std::size_t separator = name.rfind("::");
                    current_namespace_ =
                        separator == std::string::npos
                            ? ""
                            : name.substr(0, separator);
                    check_expr(param.default_value, resolved);
                    current_namespace_ = saved_namespace;
                    if (!is_constant_expression(param.default_value)) {
                        error("E_SEMA_DEFAULT_NOT_CONSTANT", param.location,
                              "a default argument must be a compile-time constant");
                    }
                    if (!can_implicit(param.default_value, resolved)) {
                        error("E_SEMA_DEFAULT_TYPE", param.location,
                              "default argument type does not match parameter type");
                    }
                }
            }
            if (!param_names.insert(param.name).second) {
                error("E_SEMA_PARAM_DUPLICATE", param.location,
                      "duplicate parameter '" + param.name + "'");
            }
            param_types.push_back(resolved);
        }
        out.param_types = std::move(param_types);
    };

    // Ordinary methods, including overloads and overrides.
    std::unordered_map<std::string, std::vector<MethodInfo>> own_methods;
    // RC-DEC-01: a repeated member declaration before the one definition is
    // merged into the first declaration object; the dropped declaration stays
    // out of the class's lowered member list.
    std::unordered_set<const FunctionDecl*> dropped_methods;
    for (const FunctionDeclPtr& method : decl->methods) {
        if (!method) continue;
        method->owner_class = name;
        if (method->name == decl->short_name) {
            error("E_SEMA_MEMBER_NAME_CONFLICT", method->location,
                  "member function '" + method->name +
                      "' conflicts with the class (constructor) name");
        }
        if (field_names.count(method->name)) {
            error("E_SEMA_MEMBER_NAME_CONFLICT", method->location,
                  "member function '" + method->name +
                      "' conflicts with a field of the same name");
        }
        MethodInfo info_entry;
        prepare_signature(method, info_entry, false, false);
        info_entry.owner_class = name;
        method->signature_key =
            method_signature_key(info_entry.param_types, info_entry.is_const);

        // RC-EXP-06 phase 1: member operator signatures (arity, forbidden
        // unary spellings, postfix int parameter). operator= has its own
        // special-member rules below. Phase 2b: a conversion function's
        // target (return type) is part of its identity, so the signature key
        // carries it; two conversions with different targets may coexist.
        if (method->is_conversion) {
            // The normalized target (references stripped, top-level const
            // removed) is the conversion identity. The source is the class
            // that declares the member, so it is not part of the key: a
            // derived override must match its base conversion.
            TypePtr conversion_target =
                strip_reference(info_entry.return_type);
            if (conversion_target && conversion_target->is_const) {
                conversion_target = std::make_shared<Type>(*conversion_target);
                conversion_target->is_const = false;
            }
            method->signature_key =
                "conv|" + signature_type_key(conversion_target);
            validate_conversion_declaration(method, info_entry.param_types,
                                            true);
        } else if (method->is_operator) {
            validate_operator_declaration(method, info_entry.param_types, true);
        }

        if (method->is_operator_assign) {
            // M1D-B2b: the special assignment operator must be a non-const
            // member returning C& and taking exactly one reference to C:
            // C& / const C& (copy assignment) or C&& / const C&& (move
            // assignment). Any other operator= spelling stays rejected.
            bool valid = !method->is_const_method &&
                         info_entry.param_types.size() == 1;
            if (valid) {
                const TypePtr& ret = info_entry.return_type;
                if (!ret || ret->kind != TypeKind::Reference ||
                    ret->is_rvalue || !ret->element ||
                    ret->element->kind != TypeKind::Class ||
                    ret->element->name != name || ret->element->is_const) {
                    valid = false;
                }
            }
            if (valid) {
                const TypePtr& param = info_entry.param_types[0];
                if (!param || param->kind != TypeKind::Reference ||
                    !param->element ||
                    param->element->kind != TypeKind::Class ||
                    param->element->name != name) {
                    valid = false;
                }
            }
            if (!valid) {
                error("E_SEMA_CLASS_ASSIGN", method->location,
                      "operator= must be declared as 'C& operator=("
                      "C&|const C&|C&&|const C&&)' with no const qualifier");
                continue;
            }
        }

        const MethodInfo* inherited = nullptr;
        if (base_info) {
            auto base_methods = base_info->methods.find(method->name);
            if (base_methods != base_info->methods.end()) {
                for (const MethodInfo& entry : base_methods->second) {
                    if (entry.decl && entry.decl->signature_key == method->signature_key) {
                        inherited = &entry;
                        break;
                    }
                }
            }
        }

        bool bad_return = false;
        if (inherited) {
            if (!same_type(inherited->return_type, info_entry.return_type)) {
                error("E_SEMA_OVERRIDE_RETURN", method->location,
                      "overriding member function '" + method->name +
                          "' must keep the base return type");
                bad_return = true;
            }
            if (inherited->decl && inherited->decl->is_virtual) {
                if (inherited->decl->is_final) {
                    error("E_SEMA_FINAL_OVERRIDE", method->location,
                          "member function '" + method->name +
                              "' is final in the base class and cannot be overridden");
                }
                method->is_virtual = true;
            } else if (method->is_override) {
                error("E_SEMA_OVERRIDE", method->location,
                      "'override' on '" + method->name +
                          "' does not override a virtual base function");
            }
        } else if (method->is_override) {
            error("E_SEMA_OVERRIDE", method->location,
                  "'override' on '" + method->name +
                      "' does not override a virtual base function");
        }

        if (method->is_final && !method->is_virtual) {
            error("E_SEMA_FINAL_NONVIRTUAL", method->location,
                  "'final' on '" + method->name +
                      "' requires a virtual member function");
        }
        if (method->is_pure) {
            if (!method->is_virtual && !method->is_override) {
                error("E_SEMA_PURE_NOT_VIRTUAL", method->location,
                      "pure virtual member function '" + method->name +
                          "' must be declared virtual");
            }
            if (method->has_body) {
                error("E_SEMA_PURE_WITH_BODY", method->location,
                      "a pure virtual member function cannot have a body in M1C");
            }
        }

        auto& overloads = own_methods[method->name];
        bool duplicate = false;
        for (MethodInfo& previous : overloads) {
            if (!previous.decl || previous.decl->signature_key != method->signature_key) {
                continue;
            }
            duplicate = true;
            dropped_methods.insert(method.get());
            if (bad_return) break;
            if (!same_type(previous.return_type, info_entry.return_type)) {
                error("E_SEMA_OVERLOAD_RETURN", method->location,
                      "overloads cannot differ only by return type: " + method->name);
                break;
            }
            FunctionDecl& old_decl = *previous.decl;
            const bool same_kind =
                old_decl.is_operator == method->is_operator &&
                old_decl.is_conversion == method->is_conversion &&
                old_decl.operator_name == method->operator_name &&
                old_decl.is_operator_assign == method->is_operator_assign &&
                old_decl.is_const_method == method->is_const_method &&
                old_decl.is_pure == method->is_pure;
            if (!same_kind) {
                error("E_SEMA_FUNCTION_REDEFINITION", method->location,
                      "repeated member declaration of '" + method->name +
                          "' disagrees with the earlier declaration");
                break;
            }
            const bool old_defined = old_decl.has_body || old_decl.is_deleted;
            const bool new_defined = method->has_body || method->is_deleted;
            if (old_defined && new_defined) {
                error("E_SEMA_FUNCTION_REDEFINITION", method->location,
                      "duplicate member function definition: " + method->name);
                break;
            }
            if (old_defined && !new_defined) {
                error("E_SEMA_DECL_AFTER_DEFINITION", method->location,
                      "declaration after definition of member function '" +
                          method->name + "'");
                break;
            }
            if (!merge_member_declaration(old_decl, *method, new_defined)) break;
            break;
        }
        if (!duplicate && !bad_return) overloads.push_back(std::move(info_entry));
    }
    if (!dropped_methods.empty()) {
        std::vector<FunctionDeclPtr> kept;
        kept.reserve(decl->methods.size());
        for (const FunctionDeclPtr& method : decl->methods) {
            if (!method || dropped_methods.count(method.get()) == 0) {
                kept.push_back(method);
            }
        }
        decl->methods = std::move(kept);
    }

    // Constructors, including overloads (constructors are not inherited).
    {
        std::unordered_set<const FunctionDecl*> dropped_ctors;
        for (const FunctionDeclPtr& ctor : decl->ctors) {
            if (!ctor) continue;
            ctor->owner_class = name;
            MethodInfo info_entry;
            prepare_signature(ctor, info_entry, true, false);
            info_entry.owner_class = name;
            const std::string key =
                method_signature_key(info_entry.param_types, false);
            MethodInfo* previous_match = nullptr;
            for (MethodInfo& previous : info.ctors) {
                if (previous.decl &&
                    method_signature_key(previous.param_types, false) == key) {
                    previous_match = &previous;
                    break;
                }
            }
            if (previous_match) {
                FunctionDecl& old_decl = *previous_match->decl;
                dropped_ctors.insert(ctor.get());
                const bool old_defined = old_decl.has_body || old_decl.is_deleted;
                const bool new_defined = ctor->has_body || ctor->is_deleted;
                if (old_defined && new_defined) {
                    error("E_SEMA_FUNCTION_REDEFINITION", ctor->location,
                          "duplicate constructor definition in class '" + name + "'");
                } else if (old_defined && !new_defined) {
                    error("E_SEMA_DECL_AFTER_DEFINITION", ctor->location,
                          "constructor declaration after definition in class '" +
                              name + "'");
                } else if (!merge_member_declaration(old_decl, *ctor, new_defined)) {
                    // Diagnostic already emitted.
                }
                continue;
            }
            info.ctors.push_back(std::move(info_entry));
        }
        if (!dropped_ctors.empty()) {
            std::vector<FunctionDeclPtr> kept;
            kept.reserve(decl->ctors.size());
            for (const FunctionDeclPtr& ctor : decl->ctors) {
                if (!ctor || dropped_ctors.count(ctor.get()) == 0) kept.push_back(ctor);
            }
            decl->ctors = std::move(kept);
        }
    }

    // Destructor.
    if (decl->dtor) {
        decl->dtor->owner_class = name;
        if (decl->dtor->is_pure && !decl->dtor->is_virtual && !decl->dtor->is_override) {
            error("E_SEMA_PURE_NOT_VIRTUAL", decl->dtor->location,
                  "a pure virtual destructor must be declared virtual");
        }
        MethodInfo info_entry;
        prepare_signature(decl->dtor, info_entry, false, true);
        info_entry.owner_class = name;
        if (base_info && base_info->has_dtor && base_info->dtor.decl &&
            !base_info->dtor.decl->is_virtual && decl->dtor->is_override) {
            error("E_SEMA_OVERRIDE", decl->dtor->location,
                  "'override' on a destructor requires a virtual base destructor");
        }
        if (decl->dtor->is_override) {
            if (!base_info || !base_info->has_dtor) {
                error("E_SEMA_OVERRIDE", decl->dtor->location,
                      "'override' on a destructor requires a virtual base destructor");
            }
        }
        if (base_info && base_info->has_dtor) {
            if (base_info->dtor.decl && base_info->dtor.decl->is_final) {
                error("E_SEMA_FINAL_OVERRIDE", decl->dtor->location,
                      "base destructor is final and cannot be overridden");
            }
            if (base_info->dtor.decl && base_info->dtor.decl->is_virtual) {
                decl->dtor->is_virtual = true;
            }
        }
        if (decl->dtor->is_final && !decl->dtor->is_virtual) {
            error("E_SEMA_FINAL_NONVIRTUAL", decl->dtor->location,
                  "'final' on a destructor requires a virtual destructor");
        }
        info.dtor = info_entry;
        info.has_dtor = true;
    } else if (base_info && base_info->has_dtor) {
        info.dtor = base_info->dtor;
        info.has_dtor = true;
    }

    // Const fields must be initialized by every constructor. A deleted copy or
    // move constructor has no body and cannot initialize anything. A
    // declaration-only constructor is checked when its out-of-line definition
    // supplies the initializer list (check_out_of_line_definition).
    for (const MethodInfo& ctor : info.ctors) {
        if (!ctor.decl || ctor.decl->is_deleted || !ctor.decl->has_body) continue;
        check_constructor_const_field_inits(ctor.decl, info);
    }

    // Merge own methods into the inherited visible set.
    std::unordered_map<std::string, std::vector<MethodInfo>> merged;
    if (base_info) merged = base_info->methods;
    for (auto& entry : own_methods) {
        auto& target = merged[entry.first];
        for (MethodInfo& own : entry.second) {
            bool replaced = false;
            for (MethodInfo& inherited : target) {
                if (inherited.decl && own.decl &&
                    inherited.decl->signature_key == own.decl->signature_key) {
                    inherited = own;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) target.push_back(own);
        }
    }
    info.methods = std::move(merged);
    info.own_methods = std::move(own_methods);

    // RC-DEC-08: the visible method set is now built; finish the class-scope
    // using/alias declarations (method/field/function bindings).
    process_class_declaration_scope(info, false);

    bool has_pure = false;
    for (const auto& entry : info.methods) {
        for (const MethodInfo& method : entry.second) {
            if (method.decl && method.decl->is_pure) has_pure = true;
        }
    }
    if (info.has_dtor && info.dtor.decl && info.dtor.decl->is_pure) has_pure = true;
    decl->is_abstract = has_pure;

    decl->complete = true;
    info.checked = true;
    info.checking = false;

    std::string previous_class = current_class_;
    bool previous_const = current_method_is_const_;
    std::string previous_namespace = current_namespace_;
    const std::size_t separator = name.rfind("::");
    current_namespace_ = separator == std::string::npos ? "" : name.substr(0, separator);
    for (auto& entry : info.own_methods) {
        for (MethodInfo& method : entry.second) {
            check_member_function(method.decl, info, previous_class);
        }
    }
    for (MethodInfo& ctor : info.ctors) {
        check_member_function(ctor.decl, info, previous_class);
    }
    if (decl->dtor) {
        check_member_function(decl->dtor, info, previous_class);
    }
    current_namespace_ = previous_namespace;
    current_class_ = previous_class;
    current_method_is_const_ = previous_const;
}

void Checker::check_global_variable(VariableDeclPtr variable) {
    if (!variable) return;

    if (contains_auto(variable->type)) {
        error("E_SEMA_AUTO_SCOPE", variable->location,
              "auto is only allowed in local variable declarations");
        return;
    }

    TypePtr type = resolve_type(variable->type, false);
    if (type->kind == TypeKind::Void) {
        error("E_SEMA_VARIABLE_VOID", variable->location,
              "a variable cannot have type void");
        return;
    }

    if (type->kind == TypeKind::Array && type->array_size < 0) {
        if (variable->init &&
            variable->init->kind == ExprKind::StringLiteral &&
            is_char_string_array_element(type->element)) {
            // M1E: global `const char[] s = "..."` infers N from the decoded
            // bytes plus the terminating NUL, exactly like a local declaration.
            type->array_size =
                static_cast<int64_t>(variable->init->string_value.size()) + 1;
            type->is_complete = true;
        } else {
            if (!variable->init ||
                variable->init->kind != ExprKind::InitList) {
                error("E_SEMA_ARRAY_SIZE", variable->location,
                      "array type requires a known size or an initializer list");
                return;
            }
            int64_t bound = 0;
            if (!initializer_array_bound(variable->init, bound)) return;
            type->array_size = bound;
            type->is_complete = true;
        }
    }

    type = resolve_type(type, true);
    variable->type = type;
    variable->is_const = type->is_const;

    if (type->kind == TypeKind::Class) {
        auto class_it = classes_.find(type->name);
        if (class_it == classes_.end() || !class_it->second.checked) {
            error("E_SEMA_INCOMPLETE_TYPE", variable->location,
                  "class '" + type->name + "' is incomplete");
            return;
        }
        if (functions_.count(variable->name) || globals_.count(variable->name) ||
            enum_constants_.count(variable->name)) {
            error("E_SEMA_GLOBAL_NAME_CONFLICT", variable->location,
                  "global name conflicts with another symbol: " + variable->name);
            return;
        }
        // M1D-B2b: module-scope class copy initialization. `C g = a;` and
        // `C g(a);` are accepted for a same-type class lvalue that is already
        // constructed at this point in the hidden module init function (a
        // previously declared module-scope class object, or a field/array
        // element of one), and for a same-type class rvalue returned by a
        // function/method call (a temporary materialized at the declaration
        // point). A user move/copy constructor is selected when declared;
        // otherwise the implicit memberwise move/copy is used, exactly as for
        // local copy initialization. Different-type/slicing copies, initializer
        // lists, class arrays and non-class values stay rejected.
        if (variable->init) {
            if (variable->init->kind == ExprKind::InitList) {
                error("E_SEMA_CLASS_INIT", variable->location,
                      "class objects cannot be initialized from an initializer "
                      "list: " + variable->name);
                return;
            }
            TypePtr source_type = check_expr(variable->init);
            if (!source_type || source_type->kind != TypeKind::Class ||
                source_type->name != type->name) {
                // RC-EXP-06 phase 2b: module-scope copy initialization from
                // another type uses one non-explicit user-defined conversion.
                if (!apply_user_conversion(variable->init, type, false,
                                           variable->location)) {
                    error("E_SEMA_CLASS_INIT", variable->location,
                          "global class copy initialization of '" +
                              variable->name +
                              "' requires a same-type class source or a "
                              "user-defined conversion");
                    return;
                }
                if (variable->init->kind == ExprKind::Call &&
                    variable->init->ctor_call && variable->init->callee) {
                    const ExprPtr ctor_call = variable->init;
                    const FunctionDeclPtr selected = ctor_call->callee;
                    if (!check_class_construction_preconditions(
                            class_it->second, variable->location, type->name)) {
                        return;
                    }
                    if (!access_allowed(selected->access,
                                        class_it->second.decl->name)) {
                        error("E_SEMA_ACCESS", variable->location,
                              "constructor of class '" + type->name +
                                  "' is not accessible here");
                        return;
                    }
                    std::vector<TypePtr> ctor_params;
                    for (const Param& param : selected->params) {
                        ctor_params.push_back(param.type);
                    }
                    for (std::size_t i = 0; i < ctor_call->args.size() &&
                                            i < ctor_params.size();
                         ++i) {
                        check_single_call_argument(ctor_call->args[i],
                                                   ctor_params[i], i,
                                                   type->name);
                    }
                    variable->has_ctor_init = true;
                    variable->ctor_args = ctor_call->args;
                    variable->ctor_arg_present = ctor_call->arg_present;
                    variable->constructor = selected;
                    variable->init.reset();
                    globals_[variable->name] = variable;
                    return;
                }
                source_type = variable->init->type;
            }
            if (!source_type || source_type->kind != TypeKind::Class ||
                source_type->name != type->name) {
                error("E_SEMA_CLASS_INIT", variable->location,
                      "global class copy initialization of '" + variable->name +
                          "' requires a same-type class source");
                return;
            }
            if (!global_copy_source_constructed(variable->init)) {
                error("E_SEMA_CLASS_INIT", variable->location,
                      "global class copy initialization of '" + variable->name +
                          "' requires a source object that is already "
                          "constructed: a previously declared module-scope "
                          "class object, its field or class-array element, or "
                          "a class-returning call temporary; "
                          "pointer/reference-rooted sources are not supported");
                return;
            }
            if (!check_class_copy_init(class_it->second, variable,
                                       variable->init, type->name)) {
                return;
            }
            globals_[variable->name] = variable;
            return;
        }
        TypePtr single_ctor_arg_type;
        if (variable->has_ctor_init && variable->ctor_args.size() == 1 &&
            variable->ctor_args[0] &&
            (variable->ctor_arg_present.empty() ||
             variable->ctor_arg_present[0] != 0)) {
            const ExprPtr& copy_arg = variable->ctor_args[0];
            single_ctor_arg_type = check_expr(copy_arg);
            if (single_ctor_arg_type &&
                single_ctor_arg_type->kind == TypeKind::Class &&
                single_ctor_arg_type->name == type->name) {
                if (!global_copy_source_constructed(copy_arg)) {
                    error("E_SEMA_CLASS_INIT", variable->location,
                          "global class copy initialization of '" +
                              variable->name +
                              "' requires a source object that is already "
                              "constructed: a previously declared module-scope "
                              "class object, its field or class-array element, "
                              "or a class-returning call temporary; "
                              "pointer/reference-rooted sources are not "
                              "supported");
                    return;
                }
                if (!check_class_copy_init(class_it->second, variable,
                                           copy_arg, type->name, true)) {
                    return;
                }
                // Direct-initialization copy: the copy path owns the selected
                // copy constructor and source; no ordinary ctor argument list
                // remains (the lowerer and interpreter dispatch on copy_init).
                variable->has_ctor_init = false;
                variable->ctor_args.clear();
                variable->ctor_arg_present.clear();
                globals_[variable->name] = variable;
                return;
            }
            // RC-EXP-06 phase 2b: direct-initialization `C g(src)` where no
            // constructor accepts the argument but a conversion function of
            // the source produces C: construct the temporary and copy/move it
            // into the global through the ordinary copy-initialization path.
            bool viable_ctor = false;
            for (const MethodInfo& ctor : class_it->second.ctors) {
                if (!ctor.decl || ctor.decl->is_deleted) continue;
                if (ctor.param_types.size() != 1) continue;
                if (conversion_rank(copy_arg, ctor.param_types[0]) > 0) {
                    viable_ctor = true;
                    break;
                }
            }
            if (!viable_ctor &&
                apply_user_conversion(copy_arg, type, true,
                                      variable->location)) {
                if (!global_copy_source_constructed(copy_arg)) {
                    error("E_SEMA_CLASS_INIT", variable->location,
                          "global class initialization of '" + variable->name +
                              "' requires a source object that is already "
                              "constructed or a class-returning call "
                              "temporary");
                    return;
                }
                if (!check_class_copy_init(class_it->second, variable,
                                           copy_arg, type->name, true)) {
                    return;
                }
                variable->has_ctor_init = false;
                variable->ctor_args.clear();
                variable->ctor_arg_present.clear();
                globals_[variable->name] = variable;
                return;
            }
        }
        if (!check_constructor_call(class_it->second, variable, type->name)) return;
        if (single_ctor_arg_type &&
            single_ctor_arg_type->kind == TypeKind::Class &&
            single_ctor_arg_type->name != type->name &&
            variable->constructor &&
            variable->constructor->params.size() == 1 &&
            variable->constructor->params[0].type &&
            variable->constructor->params[0].type->kind == TypeKind::Reference &&
            !variable->constructor->params[0].type->is_rvalue &&
            variable->constructor->params[0].type->element &&
            variable->constructor->params[0].type->element->kind ==
                TypeKind::Class &&
            variable->constructor->params[0].type->element->name ==
                type->name) {
            error("E_SEMA_CLASS_COPY", variable->location,
                  "class copy initialization from a different class type "
                  "(slicing) is not supported: " + variable->name);
            return;
        }
        globals_[variable->name] = variable;
        return;
    }

    if (is_class_object_array(type)) {
        // M1D-B2b class arrays: each element is default-constructed. There is
        // no array constructor argument list and no copy initialization, and
        // the whole-array value never escapes (no array ABI).
        if (variable->has_ctor_init || !variable->ctor_args.empty()) {
            error("E_SEMA_CLASS_INIT", variable->location,
                  "class arrays do not take constructor arguments: " +
                      variable->name);
            return;
        }
        auto class_it = classes_.find(type->element->name);
        if (class_it == classes_.end() || !class_it->second.checked) {
            error("E_SEMA_INCOMPLETE_TYPE", variable->location,
                  "class '" + type->element->name + "' is incomplete");
            return;
        }
        if (functions_.count(variable->name) || globals_.count(variable->name) ||
            enum_constants_.count(variable->name)) {
            error("E_SEMA_GLOBAL_NAME_CONFLICT", variable->location,
                  "global name conflicts with another symbol: " + variable->name);
            return;
        }
        if (variable->init) {
            if (variable->init->kind != ExprKind::InitList) {
                error("E_SEMA_CLASS_INIT", variable->location,
                      "class array '" + variable->name +
                          "' must be initialized with an aggregate "
                          "initializer list");
                return;
            }
            const bool has_omitted =
                static_cast<int64_t>(variable->init->args.size()) <
                type->array_size;
            if (has_omitted) {
                if (!check_constructor_call(class_it->second, variable,
                                            type->element->name)) {
                    return;
                }
            } else {
                if (!check_class_construction_preconditions(
                        class_it->second, variable->location,
                        type->element->name)) {
                    return;
                }
                variable->constructor.reset();
            }
            if (!check_class_array_variable_initializer(
                    type, variable->init, variable->name, true,
                    class_it->second)) {
                return;
            }
        } else if (!check_constructor_call(class_it->second, variable,
                                            type->element->name)) {
            return;
        }
        variable->is_const =
            type->is_const || (type->element && type->element->is_const);
        globals_[variable->name] = variable;
        return;
    }

    if (contains_class_value(type)) {
        error("E_SEMA_CLASS_GLOBAL", variable->location,
              "class objects cannot be stored by value in this global declaration: " +
                  variable->name + " (only a single class object, a class pointer "
                  "or a class reference is allowed)");
        return;
    }

    if (is_reference(type)) {
        if (is_rvalue_reference(type)) {
            error("E_SEMA_REFERENCE_RVALUE", variable->location,
                  "rvalue reference variables are not supported in M0");
            return;
        }
        if (!(type->element && type->element->kind == TypeKind::Class)) {
            error("E_SEMA_REFERENCE_SCOPE", variable->location,
                  "only class reference globals are supported in M1C");
            return;
        }
        if (!variable->init) {
            error("E_SEMA_REFERENCE_INIT", variable->location,
                  "a reference variable must be initialized");
            return;
        }
        if (variable->init->kind == ExprKind::InitList) {
            error("E_SEMA_REFERENCE_INIT", variable->location,
                  "a reference cannot be initialized by an initializer list");
            return;
        }
        if (functions_.count(variable->name) || globals_.count(variable->name) ||
            enum_constants_.count(variable->name)) {
            error("E_SEMA_GLOBAL_NAME_CONFLICT", variable->location,
                  "global name conflicts with another symbol: " + variable->name);
            return;
        }
        TypePtr target = type->element;
        check_expr(variable->init, target);
        if (!can_bind_reference(variable->init, target)) return;
        globals_[variable->name] = variable;
        return;
    }

    if (functions_.count(variable->name) || globals_.count(variable->name) ||
        enum_constants_.count(variable->name)) {
        error("E_SEMA_GLOBAL_NAME_CONFLICT", variable->location,
              "global name conflicts with another symbol: " + variable->name);
        return;
    }

    if (!variable->init) {
        if (type->kind == TypeKind::Struct &&
            type_contains_class_field(type)) {
            check_default_construction(type, variable->location,
                                       "struct '" + type->name + "'");
        } else if (type->kind == TypeKind::Array && type->element &&
                   type->element->kind != TypeKind::Class &&
                   type_contains_class_field(type->element)) {
            check_default_construction(
                type->element, variable->location,
                "array of struct type '" + type->element->name + "'");
        }
    }
    if (variable->init) {
        check_initializer(type, variable->init);
    }
    globals_[variable->name] = variable;
}

void Checker::check_type_decl(TypeDeclPtr decl) {
    if (!decl) return;
    const std::string& name = decl->name;

    if (structs_.count(name) || enums_.count(name) || classes_.count(name)) {
        error("E_SEMA_TYPE_CONFLICT", decl->location,
              "type name '" + name + "' is already a struct, enum or class");
        return;
    }

    auto existing = type_decls_.find(name);
    if (!decl->complete) {
        if (existing != type_decls_.end()) {
            if (existing->second->complete) {
                error("E_SEMA_TYPE_REDECLARATION", decl->location,
                      "forward declaration after type definition: " + name);
            }
        } else {
            type_decls_[name] = decl;
        }
        return;
    }

    if (existing != type_decls_.end() && existing->second->complete) {
        error("E_SEMA_TYPE_REDEFINITION", decl->location,
              "duplicate type definition: " + name);
        return;
    }

    TypePtr base = resolve_type(decl->underlying, true);
    if (contains_auto(base) || !valid_type_base(base)) {
        error("E_SEMA_TYPE_BASE", decl->location,
              "type base must be a complete scalar, pointer, fixed array, or existing type");
        return;
    }

    decl->underlying = base;
    type_decls_[name] = decl;
}

bool Checker::valid_type_base(TypePtr type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Void:
    case TypeKind::Struct:
    case TypeKind::Enum:
    case TypeKind::Class:
    case TypeKind::Null:
    case TypeKind::Auto:
    case TypeKind::Reference:
    case TypeKind::Function:
        return false;
    case TypeKind::Array:
        return type->array_size >= 0 && valid_array_element(type->element);
    case TypeKind::Nominal:
        // RC-TYP-06: a type Base must be complete; a forward-declared type
        // (or a nominal whose own base is invalid) cannot be a base.
        return type->is_complete && valid_type_base(type->element);
    case TypeKind::Pointer:
    case TypeKind::Bool:
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
    case TypeKind::Float:
    case TypeKind::Double:
        return true;
    case TypeKind::Named:
        return false;
    }
    return false;
}

bool Checker::valid_array_element(TypePtr type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Struct:
    case TypeKind::Enum:
    case TypeKind::Class:
    case TypeKind::Void:
    case TypeKind::Null:
    case TypeKind::Named:
    case TypeKind::Auto:
    case TypeKind::Reference:
    case TypeKind::Function:
        return false;
    case TypeKind::Array:
        return type->array_size >= 0 && valid_array_element(type->element);
    default:
        return true;
    }
}

bool Checker::type_has_const_field(TypePtr type) const {
    if (!type) return false;
    if (type->is_const) return true;
    if (type->kind == TypeKind::Nominal) {
        int guard = 0;
        TypePtr current = type;
        while (current && current->kind == TypeKind::Nominal) {
            if (++guard > 64) return false;
            if (current->is_const) return true;
            current = current->element;
        }
        return type_has_const_field(current);
    }
    if (type->kind == TypeKind::Array) {
        // A const element makes the array field const as a whole. For a
        // nested aggregate, keep walking down to the struct fields.
        if (type->element && type->element->is_const) return true;
        return type_has_const_field(type->element);
    }
    if (type->kind == TypeKind::Struct) {
        auto it = structs_.find(type->name);
        if (it == structs_.end() || !it->second) return false;
        for (const Field& field : it->second->fields) {
            if (field.is_const) return true;
            if (field.type && type_has_const_field(field.type)) return true;
        }
        return false;
    }
    if (type->kind == TypeKind::Class) {
        // M1D-B2b: a class field with a const member makes the containing
        // class non-assignable (implicit copy assignment would write it).
        auto it = classes_.find(type->name);
        if (it == classes_.end() || !it->second.decl) return false;
        const std::vector<Field>& fields =
            it->second.decl->all_fields.empty() ? it->second.decl->fields
                                                : it->second.decl->all_fields;
        for (const Field& field : fields) {
            if (field.is_const) return true;
            if (field.type && field.type->kind == TypeKind::Class &&
                field.type->name == type->name) {
                continue;
            }
            if (field.type && type_has_const_field(field.type)) return true;
        }
        return false;
    }
    return false;
}

bool Checker::type_has_reference_field(TypePtr type) const {
    if (!type) return false;
    if (type->kind == TypeKind::Reference) return true;
    if (type->kind == TypeKind::Nominal) {
        return type_has_reference_field(type->element);
    }
    if (type->kind == TypeKind::Array) {
        return type_has_reference_field(type->element);
    }
    if (type->kind == TypeKind::Struct) {
        auto it = structs_.find(type->name);
        if (it == structs_.end() || !it->second) return false;
        for (const Field& field : it->second->fields) {
            if (type_has_reference_field(field.type)) return true;
        }
        return false;
    }
    if (type->kind == TypeKind::Class) {
        auto it = classes_.find(type->name);
        if (it == classes_.end() || !it->second.decl) return false;
        const std::vector<Field>& fields =
            it->second.decl->all_fields.empty() ? it->second.decl->fields
                                                : it->second.decl->all_fields;
        for (const Field& field : fields) {
            if (!field.type) continue;
            if (field.type->kind == TypeKind::Class &&
                field.type->name == type->name) {
                continue;
            }
            if (type_has_reference_field(field.type)) return true;
        }
        return false;
    }
    return false;
}

bool Checker::pointer_equality_compatible(const TypePtr& a,
                                         const TypePtr& b) const {
    if (!a || !b || a->kind != TypeKind::Pointer || b->kind != TypeKind::Pointer)
        return false;
    TypePtr pa = a->element;
    TypePtr pb = b->element;
    if (!pa || !pb) return false;

    // Function pointers compare only with the same function type. An object
    // pointer never compares with a function pointer, even through void*.
    const bool a_function = pa->kind == TypeKind::Function;
    const bool b_function = pb->kind == TypeKind::Function;
    if (a_function || b_function) {
        return a_function && b_function && same_type(a, b);
    }

    if (same_type(a, b)) return true;

    // void* is the common object pointer type. A pointer to a const object
    // also compares with it: M0 cannot spell `const void*`, but the comparison
    // itself is symmetric and does not drop or add an object type.
    if (pa->kind == TypeKind::Void || pb->kind == TypeKind::Void) return true;

    // T* and const T* compare through the implicit qualification. Strip only
    // the first pointee level's const: deeper qualifiers must already match,
    // so int** and const int** are still rejected.
    {
        TypePtr ua = std::make_shared<Type>(*pa);
        TypePtr ub = std::make_shared<Type>(*pb);
        ua->is_const = false;
        ub->is_const = false;
        if (same_type(ua, ub)) return true;
    }

    // Derived* and base* compare through the accessible base edge, with the
    // same const-drop rule as the implicit pointer conversion.
    if (is_class(pa) && is_class(pb)) {
        if (class_base_relationship(pa, pb, false) &&
            !(pa->is_const && !pb->is_const)) {
            return true;
        }
        if (class_base_relationship(pb, pa, false) &&
            !(pb->is_const && !pa->is_const)) {
            return true;
        }
    }
    return false;
}

void Checker::compute_struct_layout(StructDeclPtr decl) {
    int64_t offset = 0;
    int64_t alignment = 1;
    for (Field& field : decl->fields) {
        const int64_t field_size = size_of(field.type);
        const int64_t field_align = align_of(field.type);
        offset = align_to(offset, field_align);
        field.offset = offset;
        offset += field_size;
        alignment = std::max(alignment, field_align);
    }
    decl->align = alignment;
    // M0 empty-record layout: an empty struct has size 1 and alignment 1.
    // Non-empty structs keep the existing field-aligned layout.
    decl->size = decl->fields.empty() ? 1 : align_to(offset, alignment);
}

TypePtr Checker::resolve_struct(const StructDeclPtr& decl, bool require_complete) {
    if (!decl) {
        return makeScalar(TypeKind::Int);
    }
    if (require_complete && !decl->complete) {
        error("E_SEMA_INCOMPLETE_TYPE", decl->location,
              "struct '" + decl->name + "' is incomplete");
    }
    TypePtr type = makeStructType(decl->name);
    type->is_complete = decl->complete;
    return type;
}

TypePtr Checker::resolve_enum(const EnumDeclPtr& decl, bool require_complete) {
    if (!decl) {
        return makeScalar(TypeKind::Int);
    }
    if (require_complete && !decl->complete) {
        error("E_SEMA_INCOMPLETE_TYPE", decl->location,
              "enum '" + decl->name + "' is incomplete");
    }
    TypePtr type = makeEnumType(decl->name);
    type->is_complete = decl->complete;
    return type;
}

TypePtr Checker::resolve_type(TypePtr type, bool require_complete) {
    if (!type) return makeScalar(TypeKind::Int);

    if (type->kind == TypeKind::Void && type->is_const) {
        error("E_SEMA_CONST_VOID", SourceLocation{},
              "const void is not a valid type");
        return makeScalar(TypeKind::Void);
    }

    if (type->kind == TypeKind::Pointer) {
        if (type->element && type->element->kind == TypeKind::Reference) {
            error("E_SEMA_REFERENCE_COMPOSITE", SourceLocation{},
                  "a pointer to a reference is not allowed");
        }
        TypePtr element = resolve_type(type->element, false);
        TypePtr result = makePointer(element);
        result->is_const = type->is_const;
        return result;
    }
    if (type->kind == TypeKind::Reference) {
        // A reference target is not required to be complete. Like a pointer,
        // a reference does not need the target layout; only by-value or array
        // use does. Resolving the target must not impose completeness.
        TypePtr target = resolve_type(type->element, false);
        if (target && target->kind == TypeKind::Void) {
            error("E_SEMA_REFERENCE_TO_VOID", SourceLocation{},
                  "a reference cannot refer to void");
            return makeScalar(TypeKind::Int);
        }
        if (target && target->kind == TypeKind::Function) {
            error("E_SEMA_FUNCTION_REFERENCE", SourceLocation{},
                  "a reference to a function type is not allowed; use a function pointer");
        }
        TypePtr result = makeReference(target, type->is_rvalue);
        result->is_const = type->is_const;
        return result;
    }
    if (type->kind == TypeKind::Array) {
        if (type->element && type->element->kind == TypeKind::Reference) {
            error("E_SEMA_REFERENCE_COMPOSITE", SourceLocation{},
                  "an array of references is not allowed");
        }
        if (type->element && type->element->kind == TypeKind::Function) {
            error("E_SEMA_FUNCTION_ARRAY", SourceLocation{},
                  "an array of function values is not allowed; use an array of function pointers");
        }
        // RC-TYP-10: an array bound parsed as a constant expression (e.g.
        // sizeof/countof/alignof, or arithmetic over them) is evaluated here,
        // where the checker knows the complete type table and the scope. The
        // resolved array type carries only the fixed size, so a second
        // resolve_type() call does not re-evaluate the expression.
        std::int64_t resolved_size = type->array_size;
        if (type->array_bound) {
            TypePtr bound_type = check_expr(type->array_bound);
            if (!bound_type || !is_integer(bound_type) || is_bool(bound_type)) {
                error("E_SEMA_ARRAY_SIZE", type->array_bound->location,
                      "array length must be an integer constant expression");
                resolved_size = 1;
            } else {
                std::int64_t bound = 0;
                if (!const_int_value(type->array_bound, bound)) {
                    error("E_SEMA_ARRAY_SIZE", type->array_bound->location,
                          "array length must be a compile-time constant expression");
                    resolved_size = 1;
                } else if (bound <= 0) {
                    error("E_SEMA_ARRAY_SIZE", type->array_bound->location,
                          "array length must be a positive integer constant");
                    resolved_size = 1;
                } else {
                    resolved_size = bound;
                }
            }
        }
        // M17: M0 only supports auto[] inference. An explicit auto[N] bound
        // must be rejected rather than silently replaced by the initializer
        // count during auto deduction.
        if (type->element && type->element->kind == TypeKind::Auto &&
            resolved_size >= 0) {
            error("E_SEMA_AUTO_DEDUCTION", SourceLocation{},
                  "auto[] does not take an explicit array bound; use auto[]");
            return makeScalar(TypeKind::Int);
        }
        if (resolved_size == 0) {
            // M8: zero-length arrays have no M0 object representation. Return
            // a harmless one-element placeholder array so a second
            // resolve_type() call on the same declaration does not repeat the
            // diagnostic or cascade into initializer checking.
            error("E_SEMA_ARRAY_SIZE", SourceLocation{},
                  "array must have a positive element count");
            return makeArray(makeScalar(TypeKind::Int), 1);
        }
        if (require_complete && resolved_size < 0) {
            error("E_SEMA_INCOMPLETE_ARRAY", SourceLocation{},
                  "array element count is unknown");
        }
        // Remember the parsed element shape: a second resolve_type() call on
        // the already-resolved result must not repeat the same diagnostic.
        const bool fresh_element =
            type->element &&
            (type->element->kind == TypeKind::Named ||
             type->element->kind == TypeKind::Array);
        // Every array type needs its element layout, even when the array
        // itself only appears behind a pointer (S[3]*). Pointers to the
        // element (S*[3]) remain valid because the pointer type is complete.
        TypePtr element = resolve_type(type->element, true);
        // M8: void has no object representation, so it cannot be an array
        // element. `void*` elements are pointers and remain valid.
        if (element && element->kind == TypeKind::Void) {
            error("E_SEMA_ARRAY_ELEMENT", SourceLocation{},
                  "array element type cannot be void");
            return makeArray(makeScalar(TypeKind::Int), 1);
        }
        // M0 arrays are strictly one-dimensional. A plain array element is
        // already rejected by the parser, but a nominal over a fixed array is
        // syntactically a one-dimensional element that would still introduce a
        // second array dimension. Reject it consistently here (the lowerer has
        // the matching guard) instead of accepting in the checker and failing
        // during lowering. `auto[]` produces an already-resolved element type
        // and is guarded in infer_auto().
        if (fresh_element && element &&
            (element->kind == TypeKind::Array ||
             (element->kind == TypeKind::Nominal &&
              nominal_array_base(element) != nullptr))) {
            error("E_SEMA_ARRAY_ELEMENT", SourceLocation{},
                  "array element type " + type_name(element) +
                      " is itself an array; M0 supports only one-dimensional "
                      "arrays (arrays of arrays and arrays of nominal arrays "
                      "are not supported)");
        }
        TypePtr result = makeArray(element, resolved_size);
        result->is_const = type->is_const;
        return result;
    }
    if (type->kind == TypeKind::Function) {
        TypePtr result = resolve_type(type->element, true);
        if (result && result->kind == TypeKind::Array) {
            error("E_SEMA_FUNCTION_RETURN_ARRAY", SourceLocation{},
                  "a function type cannot return an array");
        } else if (result && is_plain_array_rvalue_reference(result)) {
            error("E_SEMA_FUNCTION_RETURN_ARRAY", SourceLocation{},
                  "a function type cannot return an array rvalue reference; "
                  "arrays have no value ABI in M0");
        }
        std::vector<TypePtr> params;
        for (const TypePtr& param : type->params) {
            TypePtr resolved;
            if (param && param->kind == TypeKind::Array) {
                // RC-TYP-02: a function type's array parameter is adjusted to
                // a pointer exactly like a declared function parameter, so
                // `R(T[N])` and `R(T*)` are the same function type.
                resolved = decay_array_type(resolve_type(param, false));
            } else {
                resolved = resolve_type(param, true);
            }
            if (resolved && resolved->kind == TypeKind::Void) {
                error("E_SEMA_FUNCTION_PARAM_VOID", SourceLocation{},
                      "a function type parameter cannot have type void");
            } else if (resolved && resolved->kind == TypeKind::Array) {
                error("E_SEMA_FUNCTION_PARAM_ARRAY", SourceLocation{},
                      "a function type parameter cannot be an array in M0; use a pointer");
            } else if (resolved && is_plain_array_rvalue_reference(resolved)) {
                error("E_SEMA_FUNCTION_PARAM_ARRAY", SourceLocation{},
                      "a function type parameter cannot be a plain-array "
                      "rvalue reference in M0; arrays have no value ABI");
            }
            params.push_back(resolved);
        }
        TypePtr out = makeFunctionType(result, params);
        out->is_const = type->is_const;
        return out;
    }
    if (type->kind == TypeKind::Named) {
        // RC-DEC-08: transparent `using`/`alias` type names and using-namespace
        // type imports redirect to the target type. The lookup is scope
        // ordered: block bindings, class bindings, then each enclosing
        // namespace's bindings -> imports -> direct members.
        // A namespace alias used as a type qualifier (`B::T` where B aliases a
        // namespace) resolves the qualified type under the alias target.
        {
            const std::size_t separator = type->name.find("::");
            if (separator != std::string::npos) {
                const std::string first = type->name.substr(0, separator);
                NameBinding binding;
                if (lookup_name_binding(first, binding) &&
                    binding.kind == NameBinding::Kind::NamespaceImport) {
                    if (type_alias_depth_ > 64) {
                        error("E_SEMA_ALIAS_TYPE_CYCLE", SourceLocation{},
                              "namespace alias chain is cyclic or too deep");
                        return makeScalar(TypeKind::Int);
                    }
                    TypePtr target = makeNamedType(
                        binding.target + "::" + type->name.substr(separator + 2));
                    target->is_const = type->is_const;
                    ++type_alias_depth_;
                    TypePtr result = resolve_type(target, require_complete);
                    --type_alias_depth_;
                    return result;
                }
                // A namespace-scope type alias reached through the parser's
                // qualified spelling (e.g. an unqualified use inside `A`
                // resolves to `A::N`). A using alias is a current-scope name,
                // so it is only reachable from its own namespace or a nested
                // one; `A::N` from an unrelated namespace stays invalid.
                const std::size_t last = type->name.rfind("::");
                const std::string namespace_part = type->name.substr(0, last);
                const std::string local = type->name.substr(last + 2);
                auto scope = namespace_scopes_.find(namespace_part);
                const bool namespace_visible =
                    namespace_part.empty() || current_namespace_ == namespace_part ||
                    (current_namespace_.size() > namespace_part.size() &&
                     current_namespace_.compare(0, namespace_part.size(),
                                                namespace_part) == 0 &&
                     current_namespace_.compare(namespace_part.size(), 2, "::") == 0);
                if (scope != namespace_scopes_.end() && namespace_visible) {
                    auto binding = scope->second.types.find(local);
                    if (binding != scope->second.types.end()) {
                        return resolve_type_binding(binding->second,
                                                    require_complete, type->is_const,
                                                    SourceLocation{});
                    }
                }
            }
        }
        auto with_const = [&](TypePtr result) {
            if (!result) return result;
            if (type->is_const) {
                result = std::make_shared<Type>(*result);
                result->is_const = true;
            }
            return result;
        };
        auto resolve_direct_named = [&](const std::string& candidate,
                                        TypePtr* out) -> bool {
            auto struct_it = structs_.find(candidate);
            if (struct_it != structs_.end()) {
                *out = resolve_struct(struct_it->second, require_complete);
                return true;
            }
            auto enum_it = enums_.find(candidate);
            if (enum_it != enums_.end()) {
                *out = resolve_enum(enum_it->second.decl, require_complete);
                return true;
            }
            auto nominal_it = type_decls_.find(candidate);
            if (nominal_it != type_decls_.end()) {
                if (require_complete && !nominal_it->second->complete) {
                    error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                          "type '" + candidate + "' is incomplete");
                }
                *out = makeNominalType(candidate, nominal_it->second->underlying,
                                       nominal_it->second->complete);
                return true;
            }
            auto class_it = classes_.find(candidate);
            if (class_it != classes_.end()) {
                // A class's own member signatures may use the class by value
                // (operator+, C f(C), ...) while its body is still being
                // checked. The class is incomplete only to unrelated code;
                // inside its own check_class pass it is usable in signatures.
                if (require_complete && !class_it->second.decl->complete &&
                    !class_it->second.checking) {
                    error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                          "class '" + candidate + "' is incomplete");
                }
                TypePtr result = makeClassType(candidate);
                result->is_complete = class_it->second.decl->complete;
                *out = result;
                return true;
            }
            // A class declaration found before its source position was
            // checked (out-of-order base resolution) still names the type.
            auto class_decl_it = class_decls_.find(candidate);
            if (class_decl_it != class_decls_.end() && class_decl_it->second) {
                if (require_complete && !class_decl_it->second->complete) {
                    error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                          "class '" + candidate + "' is incomplete");
                }
                TypePtr result = makeClassType(candidate);
                result->is_complete = class_decl_it->second->complete;
                *out = result;
                return true;
            }
            return false;
        };
        auto resolve_imported_type = [&](const std::string& import_target,
                                         TypePtr* out) -> bool {
            auto scope = namespace_scopes_.find(import_target);
            if (scope != namespace_scopes_.end()) {
                auto binding = scope->second.types.find(type->name);
                if (binding != scope->second.types.end()) {
                    *out = resolve_type_binding(binding->second, require_complete,
                                                type->is_const, SourceLocation{});
                    return true;
                }
            }
            const std::string candidate =
                type->name.empty() ? import_target
                                   : import_target + "::" + type->name;
            if (find_direct_type(candidate)) {
                return resolve_direct_named(candidate, out);
            }
            return false;
        };

        for (auto it = block_scopes_.rbegin(); it != block_scopes_.rend(); ++it) {
            auto binding = it->types.find(type->name);
            if (binding != it->types.end()) {
                return resolve_type_binding(binding->second, require_complete,
                                            type->is_const, SourceLocation{});
            }
            for (const std::string& import_target : it->namespace_imports) {
                TypePtr imported;
                if (resolve_imported_type(import_target, &imported)) {
                    return with_const(imported);
                }
            }
        }
        if (const LookupScope* scope = active_class_scope_tables()) {
            auto binding = scope->types.find(type->name);
            if (binding != scope->types.end()) {
                return resolve_type_binding(binding->second, require_complete,
                                            type->is_const, SourceLocation{});
            }
            for (const std::string& import_target : scope->namespace_imports) {
                TypePtr imported;
                if (resolve_imported_type(import_target, &imported)) {
                    return with_const(imported);
                }
            }
        }
        for (const std::string& prefix : namespace_prefixes()) {
            auto scope = namespace_scopes_.find(prefix);
            if (scope != namespace_scopes_.end()) {
                auto binding = scope->second.types.find(type->name);
                if (binding != scope->second.types.end()) {
                    return resolve_type_binding(binding->second, require_complete,
                                                type->is_const, SourceLocation{});
                }
                for (const std::string& import_target :
                     scope->second.namespace_imports) {
                    TypePtr imported;
                    if (resolve_imported_type(import_target, &imported)) {
                        return with_const(imported);
                    }
                }
            }
            const std::string candidate =
                prefix.empty() ? type->name : prefix + "::" + type->name;
            if (find_direct_type(candidate)) {
                TypePtr result;
                if (resolve_direct_named(candidate, &result)) {
                    return with_const(result);
                }
            }
        }
        error("E_SEMA_UNKNOWN_TYPE", SourceLocation{},
              "unknown type '" + type->name + "'");
        return makeScalar(TypeKind::Int);
    }

    if (type->kind == TypeKind::Nominal) {
        if (require_complete && !type->is_complete) {
            error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                  "type '" + type->name + "' is incomplete");
        }
        return type;
    }

    if (type->kind == TypeKind::Auto) {
        return type;
    }

    if (type->kind == TypeKind::Class) {
        auto it = classes_.find(type->name);
        if (it != classes_.end()) {
            if (require_complete && !it->second.decl->complete &&
                !it->second.checking) {
                error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                      "class '" + type->name + "' is incomplete");
            }
            TypePtr result = makeClassType(type->name);
            result->is_const = type->is_const;
            result->is_complete = it->second.decl->complete;
            return result;
        }
        auto declaration_it = class_decls_.find(type->name);
        if (declaration_it == class_decls_.end() || !declaration_it->second) {
            error("E_SEMA_UNKNOWN_TYPE", SourceLocation{},
                  "unknown class '" + type->name + "'");
            return makeScalar(TypeKind::Int);
        }
        if (require_complete && !declaration_it->second->complete) {
            error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                  "class '" + type->name + "' is incomplete");
        }
        TypePtr result = makeClassType(type->name);
        result->is_const = type->is_const;
        result->is_complete = declaration_it->second->complete;
        return result;
    }

    if (type->kind == TypeKind::Struct) {
        auto it = structs_.find(type->name);
        if (it == structs_.end()) {
            error("E_SEMA_UNKNOWN_STRUCT", SourceLocation{},
                  "unknown struct '" + type->name + "'");
            return makeScalar(TypeKind::Int);
        }
        TypePtr result = resolve_struct(it->second, require_complete);
        result->is_const = type->is_const;
        return result;
    }
    if (type->kind == TypeKind::Enum) {
        auto it = enums_.find(type->name);
        if (it == enums_.end()) {
            error("E_SEMA_UNKNOWN_ENUM", SourceLocation{},
                  "unknown enum '" + type->name + "'");
            return makeScalar(TypeKind::Int);
        }
        TypePtr result = resolve_enum(it->second.decl, require_complete);
        result->is_const = type->is_const;
        return result;
    }

    TypePtr result = makeScalar(type->kind, type->is_unsigned);
    result->is_const = type->is_const;
    result->is_complete = type->kind != TypeKind::Void;
    return result;
}

int64_t Checker::align_to(int64_t value, int64_t alignment) const {
    if (alignment <= 1) return value;
    const int64_t remainder = value % alignment;
    return remainder == 0 ? value : value + (alignment - remainder);
}

int64_t Checker::size_of(TypePtr type) {
    if (!type) return 1;
    switch (type->kind) {
    case TypeKind::Void: return 0;
    case TypeKind::Bool: return 1;
    case TypeKind::Char: return 1;
    case TypeKind::Short: return 2;
    case TypeKind::Int: return 4;
    case TypeKind::Long: return 8;
    case TypeKind::Float: return 4;
    case TypeKind::Double: return 8;
    case TypeKind::Enum: {
        auto it = enums_.find(type->name);
        if (it == enums_.end() || !it->second.complete) {
            error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                  "cannot take the size of incomplete enum '" + type->name + "'");
            return 0;
        }
        return 4;
    }
    case TypeKind::Pointer: return 8;
    case TypeKind::Reference: return 8;
    case TypeKind::Array:
        if (type->array_size < 0) {
            error("E_SEMA_INCOMPLETE_ARRAY", SourceLocation{},
                  "cannot take the size of an array with unknown length");
            return 0;
        }
        return type->array_size * size_of(type->element);
    case TypeKind::Struct: {
        auto it = structs_.find(type->name);
        if (it == structs_.end() || !it->second->complete) {
            error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                  "cannot take the size of incomplete struct '" + type->name + "'");
            return 0;
        }
        return it->second->size;
    }
    case TypeKind::Class: {
        ClassDeclPtr decl;
        auto it = classes_.find(type->name);
        if (it != classes_.end()) {
            decl = it->second.decl;
        } else {
            auto declaration_it = class_decls_.find(type->name);
            if (declaration_it != class_decls_.end()) decl = declaration_it->second;
        }
        if (!decl || !decl->complete) {
            error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                  "cannot take the size of incomplete class '" + type->name + "'");
            return 0;
        }
        return decl->size;
    }
    case TypeKind::Named:
        return 0;
    case TypeKind::Nominal:
        if (!type->is_complete || !type->element) {
            error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                  "cannot take the size of incomplete type '" + type->name + "'");
            return 0;
        }
        return size_of(type->element);
    case TypeKind::Function:
        // Function values are first-class objects internally. user-visible
        // sizeof(function value) is rejected by check_sizeof, but struct
        // layout still needs a concrete slot for a function-valued field.
        return 8;
    case TypeKind::Null:
        return 0;
    }
    return 0;
}

int64_t Checker::align_of(TypePtr type) {
    if (!type) return 1;
    switch (type->kind) {
    case TypeKind::Bool:
    case TypeKind::Char: return 1;
    case TypeKind::Short: return 2;
    case TypeKind::Int:
    case TypeKind::Float:
    case TypeKind::Enum: return 4;
    case TypeKind::Long:
    case TypeKind::Double:
    case TypeKind::Pointer:
    case TypeKind::Reference:
    case TypeKind::Function: return 8;
    case TypeKind::Array: return align_of(type->element);
    case TypeKind::Struct: {
        auto it = structs_.find(type->name);
        if (it == structs_.end() || !it->second->complete) {
            return 1;
        }
        return it->second->align;
    }
    case TypeKind::Class: {
        ClassDeclPtr decl;
        auto it = classes_.find(type->name);
        if (it != classes_.end()) {
            decl = it->second.decl;
        } else {
            auto declaration_it = class_decls_.find(type->name);
            if (declaration_it != class_decls_.end()) decl = declaration_it->second;
        }
        if (!decl || !decl->complete) {
            return 1;
        }
        return decl->align;
    }
    case TypeKind::Named:
        return 1;
    case TypeKind::Nominal:
        if (!type->element) return 1;
        return align_of(type->element);
    default: return 1;
    }
}

void Checker::check_function_body(FunctionDeclPtr decl) {
    scopes_.clear();
    block_scopes_.clear();
    push_scope();
    for (const Param& param : decl->params) {
        TypePtr target = strip_reference(param.type);
        declare_local(param.name, param.type, target ? target->is_const : false,
                      param.location);
        if (LocalInfo* binding = lookup_local_mutable(param.name)) {
            binding->is_parameter = true;
        }
    }
    const std::string saved_class = current_class_;
    const bool saved_const = current_method_is_const_;
    current_class_.clear();
    current_method_is_const_ = false;
    current_return_type_ = decl->return_type;
    loop_depth_ = 0;
    switch_depth_ = 0;

    for (const StmtPtr& stmt : decl->body) {
        check_stmt(stmt);
    }

    pop_scope();
    scopes_.clear();
    block_scopes_.clear();
    current_return_type_.reset();
    current_class_ = saved_class;
    current_method_is_const_ = saved_const;
}

void Checker::check_stmt(const StmtPtr& stmt) {
    if (!stmt) return;
    switch (stmt->kind) {
    case StmtKind::Block:
        check_block(stmt);
        break;
    case StmtKind::VarDecl:
        check_variable_declaration(stmt->var, false);
        break;
    case StmtKind::Expr:
        check_expr(stmt->expr);
        break;
    case StmtKind::If: {
        require_bool(stmt->cond, "if condition");
        check_stmt(stmt->then_branch);
        if (stmt->else_branch) check_stmt(stmt->else_branch);
        break;
    }
    case StmtKind::While: {
        require_bool(stmt->cond, "while condition");
        ++loop_depth_;
        check_stmt(stmt->body);
        --loop_depth_;
        break;
    }
    case StmtKind::DoWhile: {
        ++loop_depth_;
        check_stmt(stmt->body);
        --loop_depth_;
        require_bool(stmt->cond, "do-while condition");
        break;
    }
    case StmtKind::For: {
        push_scope();
        if (stmt->init) check_stmt(stmt->init);
        if (stmt->cond) require_bool(stmt->cond, "for condition");
        if (stmt->step) check_expr(stmt->step);
        ++loop_depth_;
        check_stmt(stmt->body);
        --loop_depth_;
        pop_scope();
        break;
    }
    case StmtKind::Switch: {
        TypePtr condition_type = check_expr(stmt->cond);
        const bool valid_switch_type =
            is_integer(condition_type) && !is_bool(condition_type);
        if (!valid_switch_type) {
            error("E_SEMA_SWITCH_TYPE", stmt->location,
                  "switch condition must be an integer or enum");
        }
        push_scope();
        ++switch_depth_;
        std::unordered_set<int64_t> values;
        bool seen_default = false;
        for (SwitchCase& entry : stmt->cases) {
            if (entry.is_default) {
                if (seen_default) {
                    error("E_SEMA_DUPLICATE_DEFAULT", entry.location,
                          "duplicate default label");
                }
                seen_default = true;
            } else {
                // A case label that is itself a large unsigned literal needs
                // the switch's contextual type as its unique target; other
                // labels keep their existing checking path.
                TypePtr label_target = nullptr;
                if (valid_switch_type && condition_type->kind == TypeKind::Long &&
                    condition_type->is_unsigned && entry.label &&
                    entry.label->kind == ExprKind::IntLiteral &&
                    entry.label->is_uint64_literal) {
                    label_target = condition_type;
                }
                TypePtr label_type = check_expr(entry.label, label_target);
                if (!is_integer(label_type) || is_bool(label_type)) {
                    error("E_SEMA_CASE_TYPE", entry.location,
                          "case label must be an integer constant");
                } else {
                    int64_t value = 0;
                    if (!const_int_value(entry.label, value)) {
                        error("E_SEMA_CASE_CONSTANT", entry.location,
                              "case label must be a constant expression");
                    } else if (valid_switch_type) {
                        // M13: a case label is a converted constant in the
                        // switch's contextual type. The label value (with any
                        // explicit casts already applied by const_int_value)
                        // must be implicitly convertible to the switch type
                        // and representable there. Detect duplicates after
                        // that conversion, not on the unconverted spelling.
                        if (!can_implicit(entry.label, condition_type)) {
                            error("E_SEMA_CASE_TYPE", entry.location,
                                  "case label of type " +
                                      type_name(label_type) +
                                      " cannot be converted to the switch type " +
                                      type_name(condition_type));
                        } else if (!(condition_type->is_unsigned &&
                                     bits_for(condition_type) >= 64) &&
                                   !fits_integer(value, condition_type)) {
                            // An unsigned 64-bit switch type represents
                            // every 64-bit pattern; a large unsigned
                            // case literal reaches here as negative bits.
                            error("E_SEMA_CASE_TYPE", entry.location,
                                  "case label value is out of range for the "
                                  "switch type " +
                                      type_name(condition_type));
                        } else {
                            const int64_t converted =
                                truncate_integer_constant(value, condition_type);
                            entry.constant_value = converted;
                            if (!values.insert(converted).second) {
                                error("E_SEMA_CASE_DUPLICATE", entry.location,
                                      "duplicate case value");
                            }
                        }
                    }
                }
            }
            for (const StmtPtr& body : entry.statements) {
                check_stmt(body);
            }
        }
        --switch_depth_;
        pop_scope();
        break;
    }
    case StmtKind::Break:
        if (loop_depth_ == 0 && switch_depth_ == 0) {
            error("E_SEMA_BREAK_OUTSIDE", stmt->location,
                  "break is only valid inside a loop or switch");
        }
        break;
    case StmtKind::Continue:
        if (loop_depth_ == 0) {
            error("E_SEMA_CONTINUE_OUTSIDE", stmt->location,
                  "continue is only valid inside a loop");
        }
        break;
    case StmtKind::Return: {
        if (!current_return_type_) {
            error("E_SEMA_RETURN_OUTSIDE", stmt->location,
                  "return is not inside a function");
            break;
        }
        if (current_return_type_->kind == TypeKind::Void) {
            if (stmt->expr) {
                error("E_SEMA_RETURN_VALUE_IN_VOID", stmt->location,
                      "void function cannot return a value");
            }
        } else if (is_reference(current_return_type_)) {
            if (!stmt->expr) {
                error("E_SEMA_RETURN_VALUE_MISSING", stmt->location,
                      "non-void function must return a value");
            } else {
                TypePtr target = current_return_type_->element;
                TypePtr actual = check_expr(stmt->expr, current_return_type_);
                if (is_rvalue_reference(current_return_type_)) {
                    if (is_lvalue(stmt->expr)) {
                        error("E_SEMA_REFERENCE_RVALUE", stmt->location,
                              "an rvalue reference return must bind to an rvalue");
                    }
                    TypePtr source = strip_reference(actual);
                    if (!same_type(source, target) &&
                        !(source && target && source->kind == TypeKind::Class &&
                          target->kind == TypeKind::Class &&
                          class_base_relationship(source, target, false))) {
                        error("E_SEMA_RETURN_TYPE", stmt->location,
                              "return type mismatch: expected " + type_name(target) +
                                  ", got " + type_name(actual));
                    }
                    if (target && !target->is_const && actual && actual->is_const) {
                        error("E_SEMA_REFERENCE_CONST", stmt->location,
                              "a non-const rvalue reference cannot bind to a const object");
                    }
                } else {
                    if (!is_lvalue(stmt->expr)) {
                        error("E_SEMA_RETURN_REFERENCE_LVALUE", stmt->location,
                              "a reference return must bind to an lvalue");
                    }
                    TypePtr source = strip_reference(actual);
                    if (!same_type(source, target) &&
                        !(source && target && source->kind == TypeKind::Class &&
                          target->kind == TypeKind::Class &&
                          class_base_relationship(source, target, false))) {
                        error("E_SEMA_RETURN_TYPE", stmt->location,
                              "return type mismatch: expected " + type_name(target) +
                                  ", got " + type_name(actual));
                    }
                    if (target && !target->is_const && is_const_lvalue(stmt->expr)) {
                        error("E_SEMA_RETURN_REFERENCE_CONST", stmt->location,
                              "a non-const reference return cannot bind to a const object");
                    }
                }
            }
        } else {
            if (!stmt->expr) {
                error("E_SEMA_RETURN_VALUE_MISSING", stmt->location,
                      "non-void function must return a value");
            } else {
                TypePtr actual = check_expr(stmt->expr, current_return_type_);
                if (!can_implicit(stmt->expr, current_return_type_)) {
                    error("E_SEMA_RETURN_TYPE", stmt->location,
                          "return type mismatch: expected " +
                              type_name(current_return_type_) + ", got " +
                              type_name(actual));
                } else if (!can_standard_implicit(stmt->expr,
                                                  current_return_type_)) {
                    // RC-EXP-06 phase 2b: a return is a copy-initialization
                    // context; the conversion must not be explicit.
                    apply_user_conversion(stmt->expr, current_return_type_,
                                          false, stmt->expr->location);
                }
                // M1D-B2b: returning a non-parameter automatic class local of
                // the return type is an implicit move context. RC performs no
                // NRVO, so the local is moved into the return object.
                if (current_return_type_ &&
                    (current_return_type_->kind == TypeKind::Class ||
                     current_return_type_->kind == TypeKind::Struct) &&
                    stmt->expr->kind == ExprKind::Name) {
                    LocalInfo local;
                    if (lookup_local(stmt->expr->name, local) &&
                        !local.is_parameter && local.type &&
                        local.type->kind == current_return_type_->kind &&
                        local.type->name == current_return_type_->name) {
                        stmt->return_move = true;
                    }
                }
                // M1D-B2b: a struct return constructs the return object from
                // the returned expression; validate the class fields' copy or
                // move constructor selection. A non-parameter local of the
                // return type is an implicit move context.
                if (current_return_type_ &&
                    current_return_type_->kind == TypeKind::Struct &&
                    type_contains_class_field(current_return_type_)) {
                    const bool lvalue = is_lvalue(stmt->expr);
                    const bool source_rvalue = stmt->return_move || !lvalue;
                    const bool source_const =
                        lvalue ? is_const_lvalue(stmt->expr)
                               : (stmt->expr->type &&
                                  stmt->expr->type->is_const);
                    stmt->expr->value_copy_source_checked = true;
                    stmt->expr->value_copy_source_const = source_const;
                    stmt->expr->value_copy_source_rvalue = source_rvalue;
                    check_struct_value_copy(
                        current_return_type_, source_const, source_rvalue,
                        source_rvalue && !source_const, stmt->expr->location,
                        "return of struct '" + current_return_type_->name +
                            "'");
                }
            }
        }
        break;
    }
    case StmtKind::Exit: {
        TypePtr type = check_expr(stmt->expr);
        if (!is_integer(type) || is_bool(type)) {
            error("E_SEMA_EXIT_TYPE", stmt->location,
                  "exit code must be an integer");
        }
        break;
    }
    case StmtKind::Empty:
        break;
    case StmtKind::Using: {
        if (!stmt->using_decl) break;
        if (block_scopes_.empty()) block_scopes_.emplace_back();
        LookupScope& scope = block_scopes_.back();
        const std::string local = last_component(stmt->using_decl->name);
        check_using_decl(stmt->using_decl, scope, local);
        stmt->using_decl->checked = true;
        break;
    }
    case StmtKind::Alias: {
        if (!stmt->alias_decl) break;
        if (block_scopes_.empty()) block_scopes_.emplace_back();
        LookupScope& scope = block_scopes_.back();
        const std::string local = last_component(stmt->alias_decl->name);
        check_alias_decl(stmt->alias_decl, scope, local);
        stmt->alias_decl->checked = true;
        break;
    }
    }
}

void Checker::check_block(const StmtPtr& stmt) {
    push_scope();
    for (const StmtPtr& child : stmt->statements) {
        check_stmt(child);
    }
    pop_scope();
}

void Checker::check_variable_declaration(VariableDeclPtr decl, bool global) {
    if (!decl) return;

    if (contains_auto(decl->type)) {
        if (global) {
            error("E_SEMA_AUTO_SCOPE", decl->location,
                  "auto is only allowed in local variable declarations");
            return;
        }
        TypePtr inferred;
        if (!infer_auto(decl->type, decl->init, inferred, decl->location)) return;
        decl->type = inferred;
    }

    TypePtr type = resolve_type(decl->type, false);
    if (type->kind == TypeKind::Void) {
        error("E_SEMA_VARIABLE_VOID", decl->location,
              "a variable cannot have type void");
        return;
    }

    if (type->kind == TypeKind::Array && type->array_size < 0) {
        if (decl->init && decl->init->kind == ExprKind::StringLiteral &&
            is_char_string_array_element(type->element)) {
            // M1E: `const char[] s = "..."` infers N from the decoded bytes
            // plus the terminating NUL (01 §1.6).
            type->array_size =
                static_cast<int64_t>(decl->init->string_value.size()) + 1;
            type->is_complete = true;
        } else {
            if (!decl->init || decl->init->kind != ExprKind::InitList) {
                error("E_SEMA_ARRAY_SIZE", decl->location,
                      "array type requires a known size or an initializer list");
                return;
            }
            int64_t bound = 0;
            if (!initializer_array_bound(decl->init, bound)) return;
            type->array_size = bound;
            type->is_complete = true;
        }
    }

    type = resolve_type(type, true);
    decl->type = type;

    if (type->kind == TypeKind::Class) {
        auto class_it = classes_.find(type->name);
        const bool class_ready =
            class_it != classes_.end() && class_it->second.checked;
        auto is_copy_constructor_decl = [&](const FunctionDeclPtr& ctor) {
            if (!ctor || ctor->params.size() != 1) return false;
            TypePtr param = ctor->params[0].type;
            return param && param->kind == TypeKind::Reference &&
                   !param->is_rvalue && param->element &&
                   param->element->kind == TypeKind::Class &&
                   param->element->name == type->name;
        };
        // M1D-B2b: local class copy initialization. `C b = a;` and `C b(a);`
        // are accepted for a same-type class lvalue source (local object,
        // dereferenced class pointer/reference or class array element). A user
        // copy constructor is selected when declared; otherwise the copy is
        // implicit and memberwise. Global class copy initialization and
        // different-type/slicing copies stay rejected.
        if (decl->init) {
            if (global) {
                error("E_SEMA_CLASS_INIT", decl->location,
                      "class copy initialization is only supported for local "
                      "class objects: " + decl->name);
                return;
            }
            if (!class_ready) {
                error("E_SEMA_INCOMPLETE_TYPE", decl->location,
                      "class '" + type->name + "' is incomplete");
                return;
            }
            if (decl->init->kind == ExprKind::InitList) {
                error("E_SEMA_CLASS_INIT", decl->location,
                      "class objects cannot be initialized from an initializer "
                      "list: " + decl->name);
                return;
            }
            TypePtr source_type = check_expr(decl->init);
            if (!source_type || source_type->kind != TypeKind::Class ||
                source_type->name != type->name) {
                // RC-EXP-06 phase 2b: copy-initialization from another type
                // uses one non-explicit user-defined conversion. A converting
                // constructor is materialized as a constructed temporary; it
                // is promoted to direct constructor initialization below so
                // no extra copy/move is required. A conversion function
                // returning the class leaves a class temporary for the normal
                // copy-initialization path.
                const bool converted = apply_user_conversion(
                    decl->init, type, false, decl->location);
                if (!converted) {
                    error("E_SEMA_CLASS_INIT", decl->location,
                          "class copy initialization of '" + decl->name +
                              "' requires a same-type class source (class '" +
                              type->name + "') or a user-defined conversion");
                    return;
                }
                source_type = decl->init->type;
            }
            if (decl->init && decl->init->kind == ExprKind::Call &&
                decl->init->ctor_call && decl->init->callee) {
                // Lift the synthesized constructor temporary into direct
                // constructor initialization of this local.
                const ExprPtr ctor_call = decl->init;
                const FunctionDeclPtr selected = ctor_call->callee;
                if (!check_class_construction_preconditions(
                        class_it->second, decl->location, type->name)) {
                    return;
                }
                if (!access_allowed(selected->access,
                                    class_it->second.decl->name)) {
                    error("E_SEMA_ACCESS", decl->location,
                          "constructor of class '" + type->name +
                              "' is not accessible here");
                    return;
                }
                std::vector<TypePtr> ctor_params;
                for (const Param& param : selected->params) {
                    ctor_params.push_back(param.type);
                }
                for (std::size_t i = 0; i < ctor_call->args.size() &&
                                        i < ctor_params.size();
                     ++i) {
                    check_single_call_argument(ctor_call->args[i],
                                               ctor_params[i], i,
                                               type->name);
                }
                decl->has_ctor_init = true;
                decl->ctor_args = ctor_call->args;
                decl->ctor_arg_present = ctor_call->arg_present;
                decl->constructor = selected;
                decl->init.reset();
                decl->is_const = type->is_const;
                if (!global) {
                    declare_local(decl->name, type, decl->is_const,
                                  decl->location);
                } else {
                    globals_[decl->name] = decl;
                }
                return;
            }
            if (!source_type || source_type->kind != TypeKind::Class ||
                source_type->name != type->name) {
                error("E_SEMA_CLASS_INIT", decl->location,
                      "class copy initialization of '" + decl->name +
                          "' requires a same-type class source (class '" +
                          type->name + "')");
                return;
            }
            if (!check_class_copy_init(class_it->second, decl, decl->init,
                                       type->name)) {
                return;
            }
            decl->is_const = type->is_const;
            declare_local(decl->name, type, decl->is_const, decl->location);
            return;
        }
        TypePtr single_ctor_arg_type;
        if (decl->has_ctor_init && decl->ctor_args.size() == 1 &&
            decl->ctor_args[0] &&
            (decl->ctor_arg_present.empty() ||
             decl->ctor_arg_present[0] != 0)) {
            const ExprPtr& copy_arg = decl->ctor_args[0];
            TypePtr arg_type = check_expr(copy_arg);
            single_ctor_arg_type = arg_type;
            if (arg_type && arg_type->kind == TypeKind::Class &&
                arg_type->name == type->name) {
                if (global) {
                    error("E_SEMA_CLASS_INIT", decl->location,
                          "class copy initialization is only supported for "
                          "local class objects: " + decl->name);
                    return;
                }
                if (!class_ready) {
                    error("E_SEMA_INCOMPLETE_TYPE", decl->location,
                          "class '" + type->name + "' is incomplete");
                    return;
                }
                if (!check_class_copy_init(class_it->second, decl, copy_arg,
                                           type->name, true)) {
                    return;
                }
                // A direct-initialization copy no longer needs the constructor
                // argument list: the copy path owns the selected copy
                // constructor and source.
                decl->has_ctor_init = false;
                decl->ctor_args.clear();
                decl->ctor_arg_present.clear();
                decl->is_const = type->is_const;
                declare_local(decl->name, type, decl->is_const,
                              decl->location);
                return;
            }
            // RC-EXP-06 phase 2b: direct-initialization `C c(src)` where no
            // constructor accepts the argument but a conversion function of
            // the source produces C: construct the temporary and copy/move it
            // into the local through the ordinary copy-initialization path.
            if (!global && class_ready) {
                bool viable_ctor = false;
                for (const MethodInfo& ctor : class_it->second.ctors) {
                    if (!ctor.decl || ctor.decl->is_deleted) continue;
                    if (ctor.param_types.size() != 1) continue;
                    if (conversion_rank(copy_arg, ctor.param_types[0]) > 0) {
                        viable_ctor = true;
                        break;
                    }
                }
                if (!viable_ctor &&
                    apply_user_conversion(copy_arg, type, true,
                                          decl->location)) {
                    if (!check_class_copy_init(class_it->second, decl,
                                               copy_arg, type->name, true)) {
                        return;
                    }
                    decl->has_ctor_init = false;
                    decl->ctor_args.clear();
                    decl->ctor_arg_present.clear();
                    decl->is_const = type->is_const;
                    declare_local(decl->name, type, decl->is_const,
                                  decl->location);
                    return;
                }
            }
        }
        if (global) {
            error("E_SEMA_CLASS_GLOBAL", decl->location,
                  "class objects cannot be global variables in M1A: " + decl->name);
            return;
        }
        if (!class_ready) {
            error("E_SEMA_INCOMPLETE_TYPE", decl->location,
                  "class '" + type->name + "' is incomplete");
            return;
        }
        if (!check_constructor_call(class_it->second, decl, type->name)) return;
        // Slicing through a declared copy constructor: a derived-class
        // argument bound to C's C(const C&) parameter would copy only the
        // base subobject. Same-type copy initialization is handled above and
        // different-type copies stay rejected.
        if (single_ctor_arg_type &&
            single_ctor_arg_type->kind == TypeKind::Class &&
            single_ctor_arg_type->name != type->name &&
            is_copy_constructor_decl(decl->constructor)) {
            error("E_SEMA_CLASS_COPY", decl->location,
                  "class copy initialization from a different class type "
                  "(slicing) is not supported: " + decl->name);
            return;
        }
        decl->is_const = type->is_const;
        declare_local(decl->name, type, decl->is_const, decl->location);
        return;
    }

    if (is_class_object_array(type)) {
        // M1D-B2b class arrays: default-construct every element at the
        // declaration. No array constructor arguments and no '=' copy
        // initialization (there is no whole-array value ABI).
        if (global) {
            error("E_SEMA_CLASS_GLOBAL", decl->location,
                  "class arrays are not supported as global variables in this "
                  "declaration: " + decl->name);
            return;
        }
        if (decl->has_ctor_init || !decl->ctor_args.empty()) {
            error("E_SEMA_CLASS_INIT", decl->location,
                  "class arrays do not take constructor arguments: " + decl->name);
            return;
        }
        auto class_it = classes_.find(type->element->name);
        if (class_it == classes_.end() || !class_it->second.checked) {
            error("E_SEMA_INCOMPLETE_TYPE", decl->location,
                  "class '" + type->element->name + "' is incomplete");
            return;
        }
        if (decl->init) {
            if (decl->init->kind != ExprKind::InitList) {
                error("E_SEMA_CLASS_INIT", decl->location,
                      "class array '" + decl->name +
                          "' must be initialized with an aggregate "
                          "initializer list");
                return;
            }
            const bool has_omitted =
                static_cast<int64_t>(decl->init->args.size()) <
                type->array_size;
            if (has_omitted) {
                if (!check_constructor_call(class_it->second, decl,
                                            type->element->name)) {
                    return;
                }
            } else {
                if (!check_class_construction_preconditions(
                        class_it->second, decl->location,
                        type->element->name)) {
                    return;
                }
                decl->constructor.reset();
            }
            if (!check_class_array_variable_initializer(
                    type, decl->init, decl->name, false,
                    class_it->second)) {
                return;
            }
        } else if (!check_constructor_call(class_it->second, decl,
                                            type->element->name)) {
            return;
        }
        decl->is_const =
            type->is_const || (type->element && type->element->is_const);
        declare_local(decl->name, type, decl->is_const, decl->location);
        return;
    }

    if (contains_class_value(type)) {
        error("E_SEMA_CLASS_TYPE", decl->location,
              "class objects cannot be stored by value in this declaration in M1C: " +
                  decl->name + " (use a class pointer or reference)");
        return;
    }

    // M1D-B2b: a struct (or struct array) declaration without an initializer
    // default-constructs every class-typed subobject.
    if (!decl->init) {
        if (type->kind == TypeKind::Struct &&
            type_contains_class_field(type)) {
            check_default_construction(type, decl->location,
                                       "struct '" + type->name + "'");
        } else if (type->kind == TypeKind::Array && type->element &&
                   type->element->kind != TypeKind::Class &&
                   type_contains_class_field(type->element)) {
            check_default_construction(
                type->element, decl->location,
                "array of struct type '" + type->element->name + "'");
        }
    }

    if (decl->has_ctor_init) {
        error("E_SEMA_INITIALIZER_TYPE", decl->location,
              "direct initialization with parentheses is only supported for class "
              "objects in M1A");
        return;
    }

    if (type->kind == TypeKind::Reference) {
        if (is_rvalue_reference(type)) {
            error("E_SEMA_REFERENCE_RVALUE", decl->location,
                  "rvalue reference variables are not supported in M0");
            return;
        }
        if (global) {
            error("E_SEMA_REFERENCE_SCOPE", decl->location,
                  "global reference variables are not supported in M0");
            return;
        }
        if (!decl->init) {
            error("E_SEMA_REFERENCE_INIT", decl->location,
                  "a reference variable must be initialized");
            return;
        }
        if (decl->init->kind == ExprKind::InitList) {
            error("E_SEMA_REFERENCE_INIT", decl->location,
                  "a reference cannot be initialized by an initializer list");
            return;
        }
        TypePtr target = type->element;
        check_expr(decl->init, target);
        if (!can_bind_reference(decl->init, target)) return;
        decl->is_const = target && target->is_const;
        declare_local(decl->name, type, decl->is_const, decl->location);
        return;
    }

    decl->is_const = type->is_const;
    if (decl->init) {
        check_initializer(type, decl->init);
    }

    if (global) {
        globals_[decl->name] = decl;
    } else {
        declare_local(decl->name, type, decl->is_const, decl->location);
    }
}

void Checker::check_initializer(TypePtr type, ExprPtr init) {
    if (!init) return;
    if (type && type->kind == TypeKind::Class) {
        error("E_SEMA_CLASS_INIT", init->location,
              "class objects cannot be initialized from an expression in M1A; use the "
              "constructor syntax");
        return;
    }
    if (type && type->kind == TypeKind::Reference) {
        error("E_SEMA_REFERENCE_INIT", init->location,
              "a reference cannot be initialized by value");
        return;
    }
    if (init->kind == ExprKind::StringLiteral) {
        // M1E: a string literal initializes a char array without decaying
        // (RC-TYP-02). The array's size must hold every decoded byte plus the
        // terminating NUL; larger fixed arrays are zero-filled by the ordinary
        // aggregate initializer. A shorter array would have to drop bytes
        // (including the NUL), so it is rejected rather than inventing a
        // C++-only truncation rule.
        TypePtr array_type = type;
        if (type && type->kind == TypeKind::Nominal) {
            array_type = nominal_array_base(type);
        }
        if (array_type && array_type->kind == TypeKind::Array) {
            if (!is_char_string_array_element(array_type->element)) {
                error("E_SEMA_INITIALIZER_TYPE", init->location,
                      "a string literal can only initialize a char array");
                return;
            }
            const int64_t needed =
                static_cast<int64_t>(init->string_value.size()) + 1;
            if (array_type->array_size < 0) {
                error("E_SEMA_ARRAY_SIZE", init->location,
                      "array size is unknown");
                return;
            }
            if (array_type->array_size < needed) {
                error("E_SEMA_STRING_INIT", init->location,
                      "string literal needs " + std::to_string(needed) +
                          " array elements including the terminating NUL, but "
                          "the target array has " +
                          std::to_string(array_type->array_size));
                return;
            }
            rewrite_string_literal_initializer(init);
            // Fall through: the rewritten initializer is an ordinary
            // positional aggregate initializer list, validated by the array
            // path below.
        }
        // Any other target type keeps the literal as an expression: pointer
        // targets reach the ordinary array-to-pointer decay path.
    }

    if (init->kind == ExprKind::InitList) {
        // A nominal over a fixed array shares the array's layout and supports
        // aggregate initialization; validate the list against the backing
        // array element type/count exactly like a plain array.
        TypePtr array_type = type;
        if (type && type->kind == TypeKind::Nominal) {
            array_type = nominal_array_base(type);
        }
        if (array_type && array_type->kind == TypeKind::Array) {
            if (array_type->array_size < 0) {
                error("E_SEMA_ARRAY_SIZE", init->location,
                      "array size is unknown");
                return;
            }
            std::vector<bool> supplied;
            int64_t required = 0;
            if (!resolve_array_initializer_designators(
                    init, array_type->array_size, "array initializer",
                    &supplied, &required)) {
                return;
            }
            const TypePtr& element_type = array_type->element;
            for (std::size_t i = 0; i < init->args.size(); ++i) {
                const ExprPtr& item = init->args[i];
                if (element_type &&
                    element_type->kind == TypeKind::Class) {
                    if (!item ||
                        (item->kind == ExprKind::NullLiteral &&
                         item->null_value) ||
                        item->kind == ExprKind::InitList) {
                        error("E_SEMA_CLASS_INIT",
                              item ? item->location : init->location,
                              "class array element requires a class '" +
                                  element_type->name + "' value");
                        return;
                    }
                    TypePtr actual = check_expr(item, element_type);
                    TypePtr source = strip_reference(actual);
                    if (!source || source->kind != TypeKind::Class ||
                        source->name != element_type->name) {
                        if (apply_user_conversion(item, element_type, false,
                                                  item->location)) {
                            actual = item->type;
                            source = strip_reference(actual);
                        }
                    }
                    if (!source || source->kind != TypeKind::Class ||
                        source->name != element_type->name) {
                        error("E_SEMA_INITIALIZER_TYPE", item->location,
                              "class array element requires a class '" +
                                  element_type->name + "' value");
                        return;
                    }
                    auto class_it = classes_.find(element_type->name);
                    if (class_it == classes_.end() ||
                        !class_it->second.decl ||
                        !class_it->second.checked) {
                        error("E_SEMA_INCOMPLETE_TYPE", item->location,
                              "class array element has an incomplete class "
                              "type '" + element_type->name + "'");
                        return;
                    }
                    FunctionDeclPtr selected;
                    bool source_const = false;
                    bool source_rvalue = false;
                    if (!choose_class_copy_constructor(
                            class_it->second, item, element_type->name,
                            item->location, &selected, &source_const,
                            &source_rvalue)) {
                        return;
                    }
                    item->class_copy_checked = true;
                    item->class_copy_ctor = selected;
                    item->class_copy_source_const = source_const;
                    item->class_copy_rvalue = source_rvalue;
                    item->value_copy_source_checked = true;
                    item->value_copy_source_const = source_const;
                    item->value_copy_source_rvalue = source_rvalue;
                } else {
                    check_initializer(element_type, item);
                }
            }
            // M1D-B2b: omitted array elements of a struct type that stores
            // class objects by value are default-constructed; every omitted
            // element needs the accessible class default constructor.
            for (int64_t k = 0; k < array_type->array_size; ++k) {
                if (k < static_cast<int64_t>(supplied.size()) && supplied[k]) {
                    continue;
                }
                if (element_type && element_type->kind == TypeKind::Class) {
                    if (!check_default_construction(
                            element_type, init->location,
                            "omitted class array element of type '" +
                                element_type->name + "'")) {
                        return;
                    }
                } else if (element_type &&
                           element_type->kind != TypeKind::Array &&
                           type_contains_class_field(element_type)) {
                    if (!check_default_construction(
                            element_type, init->location,
                            "omitted array element of struct type '" +
                                element_type->name + "'")) {
                        return;
                    }
                }
            }
            return;
        }
        if (type->kind == TypeKind::Struct) {
            auto it = structs_.find(type->name);
            if (it == structs_.end() || !it->second->complete) {
                error("E_SEMA_INCOMPLETE_TYPE", init->location,
                      "cannot initialize an incomplete struct");
                return;
            }
            const std::vector<Field>& fields = it->second->fields;
            if (!resolve_struct_initializer_designators(type, init, fields)) {
                return;
            }
            std::vector<bool> supplied(fields.size(), false);
            for (std::size_t i = 0; i < init->args.size(); ++i) {
                const int64_t target = init->designators[i].target_index;
                if (target < 0 ||
                    target >= static_cast<int64_t>(fields.size())) {
                    error("E_SEMA_DESIGNATOR_RANGE", init->location,
                          "initializer target is out of range for struct '" +
                              type->name + "'");
                    return;
                }
                const std::size_t index = static_cast<std::size_t>(target);
                supplied[index] = true;
                if (fields[index].type &&
                    fields[index].type->kind == TypeKind::Class) {
                    // M1D-B2b: a supplied class field is copy/move-constructed
                    // from the same-type value; no default constructor runs.
                    if (!check_class_field_initializer(
                            fields[index], init->args[i], init->location)) {
                        return;
                    }
                } else if (fields[index].type &&
                           is_class_object_array(fields[index].type)) {
                    // M1D-B2b: a supplied class-array field is a nested
                    // initializer list whose elements copy/move-construct;
                    // omitted elements default-construct.
                    if (!check_class_array_field_initializer(
                            fields[index], init->args[i], init->location)) {
                        return;
                    }
                } else {
                    check_initializer(fields[index].type, init->args[i]);
                }
            }
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (supplied[i]) continue;
                if (fields[i].type &&
                    type_contains_class_field(fields[i].type)) {
                    if (!check_default_construction(
                            fields[i].type, init->location,
                            "omitted field '" + fields[i].name +
                                "' of struct '" + type->name + "'")) {
                        return;
                    }
                }
            }
            return;
        }
        error("E_SEMA_INIT_LIST_SCALAR", init->location,
              "initializer list is only valid for arrays and structs");
        return;
    }

    const bool null_zero = init->kind == ExprKind::NullLiteral && init->null_value;
    if (type->kind == TypeKind::Array) {
        if (!null_zero) {
            error("E_SEMA_ARRAY_INIT", init->location,
                  "an array must be initialized with an initializer list");
        } else {
            check_expr(init, type);
            if (type->element && type->element->kind != TypeKind::Class &&
                type_contains_class_field(type->element)) {
                check_default_construction(
                    type->element, init->location,
                    "array of struct type '" + type->element->name + "'");
            }
        }
        return;
    }

    TypePtr actual = check_expr(init, type);
    // RC-EXP-06 phase 2b: copy-initialization from an expression uses at most
    // one user-defined conversion (non-explicit conversion function or
    // converting constructor, whichever the target allows).
    if (!null_zero && !same_type(type, actual) &&
        !can_standard_implicit(init, type)) {
        if (apply_user_conversion(init, type, false, init->location)) {
            actual = init->type;
        }
    }
    if (type->kind == TypeKind::Struct) {
        // RC-CLS-05: a derived struct value slices to its struct base.
        const bool struct_slice = struct_base_relationship(actual, type);
        if (!same_type(type, actual) && !struct_slice && !null_zero) {
            error("E_SEMA_STRUCT_INIT_TYPE", init->location,
                  "struct initializer must have the same type or a struct "
                  "derived from it");
        }
        if (type_contains_class_field(type)) {
            if (null_zero) {
                // `null` is the aggregate zero value; with class fields it
                // still default-constructs every class subobject.
                check_default_construction(type, init->location,
                                           "struct '" + type->name + "'");
            } else if (same_type(type, actual) || struct_slice) {
                const bool lvalue = is_lvalue(init);
                const bool source_const =
                    lvalue ? is_const_lvalue(init)
                           : (init->type && init->type->is_const);
                const bool source_rvalue = !lvalue;
                init->value_copy_source_checked = true;
                init->value_copy_source_const = source_const;
                init->value_copy_source_rvalue = source_rvalue;
                if (!check_struct_value_copy(
                        type, source_const, source_rvalue,
                        source_rvalue && !source_const, init->location,
                        "copy initialization of struct '" + type->name +
                            "'")) {
                    return;
                }
            }
        }
        return;
    }

    if (!can_implicit(init, type)) {
        error("E_SEMA_INITIALIZER_TYPE", init->location,
              "cannot initialize " + type_name(type) + " with " +
                  type_name(actual));
    } else if (!can_standard_implicit(init, type)) {
        apply_user_conversion(init, type, false, init->location);
    }
}

TypePtr Checker::check_expr(const ExprPtr& expr, TypePtr target) {
    if (!expr) {
        return makeScalar(TypeKind::Int);
    }
    if (expr->type) return expr->type;

    switch (expr->kind) {
    case ExprKind::IntLiteral: {
        if (expr->is_int64_min_magnitude) {
            if (target && target->kind == TypeKind::Long && target->is_unsigned) {
                expr->type = makeScalar(TypeKind::Long, true);
                return expr->type;
            }
            error("E_SEMA_INTEGER_RANGE", expr->location,
                  "integer constant is out of range");
            expr->type = makeScalar(TypeKind::Long);
            return expr->type;
        }
        if (expr->is_uint64_literal) {
            // Values above INT64_MAX (2^63..2^64-1) are only representable
            // by an unsigned 64-bit target.  Signed targets and narrower
            // unsigned targets keep rejecting them with the same range
            // diagnostic as the 2^63 spelling.
            if (target &&
                fits_unsigned_integer(static_cast<uint64_t>(expr->int_value),
                                      target)) {
                expr->type = makeScalar(TypeKind::Long, true);
                return expr->type;
            }
            error("E_SEMA_INTEGER_RANGE", expr->location,
                  "integer constant is out of range");
            expr->type = makeScalar(TypeKind::Long);
            return expr->type;
        }
        if (expr->is_unsigned_literal) {
            if (expr->int_value <= static_cast<int64_t>(0xFFFFFFFFULL)) {
                expr->type = makeScalar(TypeKind::Int, true);
            } else {
                expr->type = makeScalar(TypeKind::Long, true);
            }
        } else if (expr->int_value >= std::numeric_limits<int32_t>::min() &&
                   expr->int_value <= std::numeric_limits<int32_t>::max()) {
            expr->type = makeScalar(TypeKind::Int);
        } else {
            expr->type = makeScalar(TypeKind::Long);
        }
        return expr->type;
    }
    case ExprKind::FloatLiteral:
        // Floating literals have no inherent width; a unique float/double
        // target decides their type, otherwise they are double. A float
        // target that would overflow to infinity or underflow a nonzero value
        // to zero is not adopted: the literal keeps its double type so the
        // enclosing initializer/assignment/return/argument conversion rejects
        // it with the normal context diagnostic.
        if (target && target->kind == TypeKind::Double) {
            expr->type = makeScalar(TypeKind::Double);
        } else if (target && target->kind == TypeKind::Float &&
                   float_literal_fits_target(expr->float_value, target)) {
            expr->type = makeScalar(TypeKind::Float);
        } else {
            expr->type = makeScalar(TypeKind::Double);
        }
        return expr->type;
    case ExprKind::BoolLiteral:
        expr->type = makeScalar(TypeKind::Bool);
        return expr->type;
    case ExprKind::CharLiteral:
        expr->type = makeScalar(TypeKind::Char);
        return expr->type;
    case ExprKind::StringLiteral: {
        // RC-LEX-06: a string literal has type const char[N], where N is the
        // decoded byte count plus the terminating NUL. The array is a static,
        // read-only object; embedded NUL bytes count toward N.
        TypePtr element = makeScalar(TypeKind::Char);
        element->is_const = true;
        expr->type = makeArray(
            std::move(element),
            static_cast<int64_t>(expr->string_value.size()) + 1);
        return expr->type;
    }
    case ExprKind::NullLiteral:
        expr->type = makeNullType();
        return expr->type;
    case ExprKind::Name: {
        LocalInfo local;
        if (lookup_local(expr->name, local)) {
            expr->type = strip_reference(local.type);
            return expr->type;
        }
        if (!current_class_.empty()) {
            auto class_it = classes_.find(current_class_);
            if (class_it != classes_.end()) {
                const Field* field = find_class_field(class_it->second, expr->name);
                if (field) {
                    if (!field->owner_class.empty() &&
                        !member_access_allowed(field->access, field->owner_class,
                                               current_class_)) {
                        error("E_SEMA_ACCESS", expr->location,
                              "field '" + expr->name + "' of class '" +
                                  field->owner_class + "' is not accessible here");
                    }
                    // Bare member name inside a member function is this->member.
                    auto self = std::make_shared<Expr>();
                    self->kind = ExprKind::This;
                    self->location = expr->location;
                    self->type = this_type();
                    auto member = std::make_shared<Expr>();
                    member->kind = ExprKind::Member;
                    member->location = expr->location;
                    member->lhs = self;
                    member->name = field->name;
                    member->arrow = true;
                    member->type = (field->type && field->type->kind == TypeKind::Reference)
                                       ? (field->type->element ? field->type->element
                                                               : field->type)
                                       : field->type;
                    *expr = *member;
                    return expr->type;
                }
                if (class_has_method_named(class_it->second, expr->name)) {
                    error("E_SEMA_METHOD_VALUE", expr->location,
                          "member function '" + expr->name +
                              "' must be called in M1A");
                    expr->type = makeScalar(TypeKind::Int);
                    return expr->type;
                }
            }
        }
        for (const NameCandidate& candidate : name_candidates(expr->name)) {
            const bool singleton_function =
                candidate.binding &&
                candidate.binding->kind == NameBinding::Kind::SingletonFunction;
            const std::vector<FunctionInfo>* function_list = nullptr;
            if (singleton_function) {
                function_list = &candidate.binding->functions;
            } else {
                auto global = globals_.find(candidate.name);
                if (global != globals_.end()) {
                    expr->resolved_name = candidate.name;
                    expr->type = strip_reference(global->second->type);
                    return expr->type;
                }
                int64_t value = 0;
                TypePtr enum_type = enum_constant_type(candidate.name, &value);
                if (enum_type) {
                    expr->resolved_name = candidate.name;
                    expr->type = enum_type;
                    return expr->type;
                }
                function_list = find_direct_functions(candidate.name);
            }
            if (function_list && !function_list->empty()) {
                TypePtr function_target = target_function_type(target);
                const FunctionInfo* chosen = select_function(
                    candidate.name, *function_list, function_target,
                    expr->location);
                expr->resolved_name = candidate.name;
                expr->function_ref = true;
                if (!chosen) {
                    expr->type = makeScalar(TypeKind::Int);
                    return expr->type;
                }
                expr->callee = chosen->decl;
                expr->type = function_type_of(*chosen);
                return expr->type;
            }
            if (candidate.terminal) break;
        }
        // RC-DEC-08: an enum type reached through a using/alias type name
        // still reaches that enum's members (`E::Red`).
        if (expr->name.find("::") != std::string::npos) {
            TypePtr enum_type;
            std::string resolved;
            if (enum_constant_through_type(expr->name, &enum_type, &resolved)) {
                expr->resolved_name = resolved;
                expr->type = enum_type;
                return expr->type;
            }
        }
        error("E_SEMA_UNDECLARED_NAME", expr->location,
              "use of undeclared name '" + expr->name + "'");
        expr->type = makeScalar(TypeKind::Int);
        return expr->type;
    }
    case ExprKind::This: {
        if (current_class_.empty()) {
            error("E_SEMA_THIS_OUTSIDE", expr->location,
                  "'this' is only valid inside a class member function in M1A");
            expr->type = makeScalar(TypeKind::Int);
            return expr->type;
        }
        expr->type = this_type();
        return expr->type;
    }
    case ExprKind::Call:
        expr->type = check_call(expr);
        return expr->type;
    case ExprKind::Member:
        expr->type = check_member(expr);
        return expr->type;
    case ExprKind::Index:
        expr->type = check_index(expr);
        return expr->type;
    case ExprKind::Unary:
        expr->type = check_unary(expr, target);
        return expr->type;
    case ExprKind::Binary:
        expr->type = check_binary(expr);
        return expr->type;
    case ExprKind::Assign:
        expr->type = check_assignment(expr);
        return expr->type;
    case ExprKind::Ternary: {
        require_bool(expr->lhs, "ternary condition");
        TypePtr yes = check_expr(expr->rhs);
        TypePtr no = check_expr(expr->third);
        // RC-TYP-02 / 04 conditional-operator rules: an array branch decays
        // to a pointer to its first element before the branches are merged.
        yes = decay_array_type(yes);
        no = decay_array_type(no);
        const bool yes_nullptr = expr->rhs && expr->rhs->kind == ExprKind::NullLiteral &&
                                 !expr->rhs->null_value;
        const bool no_nullptr = expr->third && expr->third->kind == ExprKind::NullLiteral &&
                                !expr->third->null_value;
        if (same_type(yes, no)) {
            expr->type = yes;
        } else if (is_numeric(yes) && is_numeric(no)) {
            expr->type = common_type(yes, no);
        } else if ((yes_nullptr && is_pointer(no)) ||
                   (no_nullptr && is_pointer(yes))) {
            expr->type = yes->kind == TypeKind::Null ? no : yes;
        } else if (is_pointer(yes) && is_pointer(no) && yes->element && no->element &&
                   same_type(yes->element, no->element)) {
            // Composite pointer type: adding const on one branch is allowed.
            if (yes->element->is_const || no->element->is_const) {
                TypePtr element = std::make_shared<Type>(
                    *(yes->element->is_const ? yes->element : no->element));
                element->is_const = true;
                expr->type = makePointer(element);
            } else {
                expr->type = yes;
            }
        } else {
            error("E_SEMA_TERNARY_TYPE", expr->location,
                  "ternary branches have incompatible types");
            expr->type = makeScalar(TypeKind::Int);
        }
        return expr->type;
    }
    case ExprKind::Cast:
        expr->type = check_cast(expr);
        return expr->type;
    case ExprKind::Sizeof:
        expr->type = check_sizeof(expr);
        return expr->type;
    case ExprKind::Countof:
        expr->type = check_countof(expr);
        return expr->type;
    case ExprKind::Alignof:
        expr->type = check_alignof(expr);
        return expr->type;
    case ExprKind::IncDec:
        expr->type = check_incdec(expr);
        return expr->type;
    case ExprKind::New:
        expr->type = check_new(expr);
        return expr->type;
    case ExprKind::Delete:
        expr->type = check_delete(expr);
        return expr->type;
    case ExprKind::InitList:
        error("E_SEMA_INIT_LIST_EXPR", expr->location,
              "initializer list is only valid in a declaration");
        expr->type = makeScalar(TypeKind::Int);
        return expr->type;
    }

    expr->type = makeScalar(TypeKind::Int);
    return expr->type;
}

bool Checker::is_constant_expression(const ExprPtr& expr) const {
    if (!expr) return false;
    switch (expr->kind) {
    case ExprKind::IntLiteral:
    case ExprKind::FloatLiteral:
    case ExprKind::BoolLiteral:
    case ExprKind::CharLiteral:
    case ExprKind::StringLiteral:
    case ExprKind::NullLiteral:
    case ExprKind::Sizeof:
    case ExprKind::Countof:
    case ExprKind::Alignof:
        // M1E: a string literal is a compile-time constant (its static storage
        // is materialized by the module init function); this lets it be a
        // default argument value. It still has no integer value, so it can
        // never be an array length or case label.
        return true;
    case ExprKind::Name:
        return enum_constants_.count(expr->resolved_name.empty() ? expr->name
                                                                 : expr->resolved_name) != 0;
    case ExprKind::Unary:
        if (expr->op == "&" || expr->op == "*") return false;
        return is_constant_expression(expr->lhs);
    case ExprKind::Binary:
        return is_constant_expression(expr->lhs) && is_constant_expression(expr->rhs);
    case ExprKind::Ternary:
        return is_constant_expression(expr->lhs) && is_constant_expression(expr->rhs) &&
               is_constant_expression(expr->third);
    case ExprKind::Cast:
        return is_constant_expression(expr->lhs);
    default:
        return false;
    }
}

int Checker::standard_conversion_rank(const ExprPtr& expr, TypePtr param) const {
    if (!expr || !param || !expr->type) return 0;
    if (is_reference(param)) {
        TypePtr target = param->element;
        if (!target) return 0;
        TypePtr from = strip_reference(expr->type);
        const bool exact = same_type(from, target);
        const bool class_base =
            !exact && from && target && from->kind == TypeKind::Class &&
            target->kind == TypeKind::Class &&
            class_base_relationship(from, target, false);
        if (is_rvalue_reference(param)) {
            if (is_lvalue(expr)) return 0;
        } else if (!is_lvalue(expr)) {
            // RC-EXP-06: a class/struct temporary (for example an operator
            // result) may bind to a const reference parameter. The temporary is
            // materialized at the call site; scalars and non-const references
            // keep the M0 lvalue-only rule.
            const bool class_or_struct =
                from && target &&
                (from->kind == TypeKind::Class ||
                 from->kind == TypeKind::Struct) &&
                (target->kind == TypeKind::Class ||
                 target->kind == TypeKind::Struct);
            if (!target->is_const || !class_or_struct ||
                (!exact && !class_base)) {
                return 0;
            }
            // Same rank as adding const to an lvalue binds the rvalue to the
            // const reference; by-value and rvalue-reference candidates keep
            // their existing ranks.
            return class_base ? 1 : 2;
        }
        if (!exact && !class_base) return 0;
        if (!target->is_const && from->is_const) return 0;
        if (!exact) return 1;
        return (target->is_const && !from->is_const) ? 2 : 3;
    }
    if (same_type(expr->type, param)) return 3;
    // RC-TYP-02: array-to-pointer decay is an exact match when the decayed
    // pointer type equals the parameter type (so `f(int*)` beats
    // `f(const int*)` for an int-array argument); other pointer conversions
    // keep the ordinary qualification/base ranking.
    if (expr->type && expr->type->kind == TypeKind::Array &&
        expr->type->element && is_pointer(param)) {
        TypePtr decayed = decay_array_type(expr->type);
        if (same_type(decayed, param)) return 3;
        if (can_standard_implicit(expr, param)) {
            if (decayed && decayed->element && param->element &&
                decayed->element->kind == TypeKind::Class &&
                param->element->kind == TypeKind::Class &&
                decayed->element->name != param->element->name) {
                return 1;
            }
            return 2;
        }
        return 0;
    }
    if (can_standard_implicit(expr, param)) {
        if (is_pointer(expr->type) && is_pointer(param) && expr->type->element &&
            param->element && expr->type->element->kind == TypeKind::Class &&
            param->element->kind == TypeKind::Class &&
            expr->type->element->name != param->element->name) {
            return 1;
        }
        // RC-CLS-05 struct value slicing is the Slicing rank, below exact
        // (identity) and widening but above user-defined conversions.
        if (expr->type && expr->type->kind == TypeKind::Struct &&
            param->kind == TypeKind::Struct &&
            struct_base_relationship(expr->type, param)) {
            return 1;
        }
        return 2;
    }
    return 0;
}

// RC-EXP-06 phase 2b: full implicit conversion rank. Standard conversions
// keep their positive ranks; user-defined conversions are negative so every
// standard conversion outranks every user-defined one.
int Checker::conversion_rank(const ExprPtr& expr, TypePtr param) const {
    if (!expr || !param || !expr->type) return 0;
    const int standard = standard_conversion_rank(expr, param);
    if (standard > 0) return standard;
    if (is_reference(param)) {
        // A user-defined conversion produces a temporary. It can bind only a
        // const lvalue reference (or an rvalue reference); class/struct
        // temporaries are the supported shapes.
        TypePtr target = param->element;
        if (!target) return 0;
        if (!is_rvalue_reference(param) && !target->is_const) return 0;
        TypePtr value_target = target;
        if (value_target->kind == TypeKind::Class ||
            value_target->kind == TypeKind::Struct) {
            if (value_target->is_const) {
                value_target = std::make_shared<Type>(*value_target);
                value_target->is_const = false;
            }
        } else {
            return 0;
        }
        return user_conversion_rank(expr, value_target);
    }
    return user_conversion_rank(expr, param);
}

bool Checker::same_signature_type(const TypePtr& a, const TypePtr& b) const {
    if (!a || !b || a->kind != b->kind) return false;
    switch (a->kind) {
    case TypeKind::Function:
        if (!same_signature_type(a->element, b->element)) return false;
        if (a->params.size() != b->params.size()) return false;
        for (std::size_t i = 0; i < a->params.size(); ++i) {
            if (!same_signature_type(a->params[i], b->params[i])) return false;
        }
        return true;
    case TypeKind::Reference:
        return a->is_rvalue == b->is_rvalue && a->element && b->element &&
               a->element->is_const == b->element->is_const &&
               same_signature_type(a->element, b->element);
    case TypeKind::Pointer:
        return a->element && b->element &&
               a->element->is_const == b->element->is_const &&
               same_signature_type(a->element, b->element);
    case TypeKind::Array:
        return a->array_size == b->array_size &&
               same_signature_type(a->element, b->element);
    case TypeKind::Struct:
    case TypeKind::Enum:
    case TypeKind::Class:
    case TypeKind::Named:
    case TypeKind::Nominal:
        return a->name == b->name;
    case TypeKind::Bool:
    case TypeKind::Void:
    case TypeKind::Null:
        return true;
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
    case TypeKind::Float:
    case TypeKind::Double:
        return a->is_unsigned == b->is_unsigned;
    default:
        return same_type(a, b);
    }
}

bool Checker::same_signature_list(const std::vector<TypePtr>& a,
                                  const std::vector<TypePtr>& b) const {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!same_signature_type(a[i], b[i])) return false;
    }
    return true;
}

std::vector<std::string> Checker::namespace_prefixes() const {
    std::vector<std::string> result;
    if (current_namespace_.empty()) {
        result.push_back("");
        return result;
    }
    std::string prefix;
    std::size_t start = 0;
    while (start <= current_namespace_.size()) {
        const std::size_t end = current_namespace_.find("::", start);
        const std::string part = current_namespace_.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!prefix.empty()) prefix += "::";
        prefix += part;
        result.push_back(prefix);
        if (end == std::string::npos) break;
        start = end + 2;
    }
    std::reverse(result.begin(), result.end());
    result.push_back("");
    return result;
}

std::string Checker::resolve_global_name(const std::string& name) const {
    for (const std::string& prefix : namespace_prefixes()) {
        const std::string candidate = prefix.empty() ? name : prefix + "::" + name;
        if (globals_.count(candidate)) return candidate;
    }
    return "";
}

std::string Checker::resolve_enum_name(const std::string& name) const {
    for (const std::string& prefix : namespace_prefixes()) {
        const std::string candidate = prefix.empty() ? name : prefix + "::" + name;
        if (enum_constants_.count(candidate)) return candidate;
    }
    return "";
}

const std::vector<Checker::FunctionInfo>* Checker::find_functions(
    const std::string& name) const {
    for (const NameCandidate& candidate : name_candidates(name)) {
        if (candidate.binding) {
            switch (candidate.binding->kind) {
            case NameBinding::Kind::SingletonFunction:
                if (!candidate.binding->functions.empty()) {
                    return &candidate.binding->functions;
                }
                return nullptr;
            case NameBinding::Kind::FunctionSet:
                return find_direct_functions(candidate.name);
            case NameBinding::Kind::Symbol:
            case NameBinding::Kind::NamespaceImport:
            case NameBinding::Kind::MethodSet:
            case NameBinding::Kind::SingletonMethod:
            case NameBinding::Kind::Field:
                return nullptr;
            }
            return nullptr;
        }
        if (const auto* list = find_direct_functions(candidate.name)) {
            return list;
        }
        if (candidate.terminal) return nullptr;
    }
    return nullptr;
}

bool Checker::call_argument_present(const ExprPtr& call, std::size_t index) const {
    if (!call || index >= call->args.size()) return false;
    if (index < call->arg_present.size() && call->arg_present[index] == 0) return false;
    return call->args[index] != nullptr;
}

void Checker::check_single_call_argument(const ExprPtr& arg, TypePtr param,
                                         std::size_t index, const std::string& name) {
    if (!arg || !param) return;
    TypePtr argument_type = check_expr(arg, param);
    // RC-TYP-02: a class array passed to a pointer parameter is an ordinary
    // decayed-pointer argument; an incompatible pointer type is reported by
    // the normal argument-type check below, not as a by-value class copy.
    const bool class_array_to_pointer =
        argument_type && argument_type->kind == TypeKind::Array &&
        is_pointer(param);
    if (!is_reference(param) && param->kind != TypeKind::Class &&
        contains_class_value(argument_type) && !can_implicit(arg, param) &&
        !class_array_to_pointer) {
        // M1D-B2b keeps rejecting class objects passed by value to a
        // non-class parameter (the parameter itself would have to be a class
        // object of the same type). Phase 2b: a user-defined conversion that
        // turns the class value into the parameter type is allowed; when only
        // an explicit conversion exists, report the type mismatch (the
        // conversion is excluded from this implicit-argument context).
        ConversionCandidate probe;
        bool probe_ambiguous = false;
        if (select_user_conversion(arg, param, true, &probe,
                                   &probe_ambiguous)) {
            error("E_SEMA_ARGUMENT_TYPE", arg->location,
                  "argument " + std::to_string(index + 1) + " of '" + name +
                      "' expects " + type_name(param) + ", got " +
                      type_name(argument_type));
            return;
        }
        error("E_SEMA_CLASS_COPY", arg->location,
              "class objects cannot be passed by value to a non-class parameter");
        return;
    }
    if (is_reference(param)) {
        // RC-EXP-06 phase 2b: a user-defined conversion may produce a class or
        // struct temporary that binds to a const lvalue reference (or an
        // rvalue reference). Non-const lvalue references keep requiring the
        // source object itself.
        TypePtr reference_target =
            param->element ? strip_reference(param->element) : nullptr;
        if (reference_target &&
            (reference_target->kind == TypeKind::Class ||
             reference_target->kind == TypeKind::Struct) &&
            standard_conversion_rank(arg, param) == 0) {
            const bool bindable_reference =
                is_rvalue_reference(param) || reference_target->is_const;
            if (bindable_reference) {
                TypePtr value_target = reference_target;
                if (value_target->is_const) {
                    value_target = std::make_shared<Type>(*value_target);
                    value_target->is_const = false;
                }
                if (apply_user_conversion(arg, value_target, false,
                                          arg->location)) {
                    argument_type = arg->type;
                }
            }
        }
        if (is_rvalue_reference(param)) {
            if (is_lvalue(arg)) {
                error("E_SEMA_REFERENCE_RVALUE", arg->location,
                      "an rvalue reference parameter requires an rvalue argument");
            }
            if (!same_type(strip_reference(argument_type), param->element)) {
                error("E_SEMA_ARGUMENT_TYPE", arg->location,
                      "argument " + std::to_string(index + 1) + " of '" + name +
                          "' expects " + type_name(param) + ", got " +
                          type_name(argument_type));
            }
            if (param->element && !param->element->is_const &&
                argument_type && argument_type->is_const) {
                error("E_SEMA_REFERENCE_CONST", arg->location,
                      "a non-const rvalue reference cannot bind to a const object");
            }
        } else {
            const TypePtr target = param->element;
            TypePtr source = strip_reference(argument_type);
            bool const_class_temporary = false;
            if (target && target->is_const && source && !is_lvalue(arg)) {
                if (source->kind == TypeKind::Struct &&
                    target->kind == TypeKind::Struct &&
                    source->name == target->name) {
                    const_class_temporary = true;
                } else if (source->kind == TypeKind::Class &&
                           target->kind == TypeKind::Class &&
                           (source->name == target->name ||
                            class_base_relationship(source, target, false))) {
                    const_class_temporary = true;
                }
            }
            if (!const_class_temporary) can_bind_reference(arg, target);
        }
        return;
    }
    if (!can_implicit(arg, param)) {
        error("E_SEMA_ARGUMENT_TYPE", arg->location,
              "argument " + std::to_string(index + 1) + " of '" + name + "' expects " +
                  type_name(param) + ", got " + type_name(argument_type));
        return;
    }
    // RC-EXP-06 phase 2b: rewrite the argument through the selected
    // user-defined conversion before the by-value copy construction runs.
    if (!can_standard_implicit(arg, param)) {
        if (!apply_user_conversion(arg, param, false, arg->location)) {
            return;
        }
        argument_type = arg->type;
    }
    // M1D-B2b: a same-type struct argument is copy/move-constructed into the
    // by-value parameter; record the source classification for the interpreter
    // and every lowering path and validate the contained class fields' copy or
    // move constructor selection.
    if (param->kind == TypeKind::Struct && argument_type &&
        argument_type->kind == TypeKind::Struct &&
        (argument_type->name == param->name ||
         struct_base_relationship(argument_type, param)) &&
        type_contains_class_field(param)) {
        const bool lvalue = is_lvalue(arg);
        const bool source_const =
            lvalue ? is_const_lvalue(arg)
                   : (argument_type->is_const != false);
        const bool source_rvalue = !lvalue;
        arg->value_copy_source_checked = true;
        arg->value_copy_source_const = source_const;
        arg->value_copy_source_rvalue = source_rvalue;
        check_struct_value_copy(
            param, source_const, source_rvalue,
            source_rvalue && !source_const, arg->location,
            "argument " + std::to_string(index + 1) + " of '" + name + "'");
    }
}

TypePtr Checker::check_call(const ExprPtr& expr) {
    // M1A: unqualified member function call inside a member function.
    if (expr->lhs && expr->lhs->kind == ExprKind::Name && !current_class_.empty()) {
        const std::string bare = expr->lhs->name;
        LocalInfo local;
        if (!lookup_local(bare, local)) {
            auto class_it = classes_.find(current_class_);
            if (class_it != classes_.end()) {
                const std::vector<MethodInfo>* methods =
                    find_class_methods(class_it->second, bare);
                if (methods) {
                    const MethodInfo* chosen = resolve_method_call(
                        *methods, expr, current_method_is_const_,
                        current_class_ + "::" + bare, expr->location);
                    if (!chosen) return makeScalar(TypeKind::Int);
                    if (!member_access_allowed(chosen->access, chosen->owner_class,
                                               current_class_)) {
                        error("E_SEMA_ACCESS", expr->location,
                              "member function '" + bare + "' of class '" +
                                  chosen->owner_class + "' is not accessible here");
                    }
                    expr->method_call = true;
                    expr->implicit_this = true;
                    expr->callee = chosen->decl;
                    return strip_reference(chosen->return_type);
                }
                if (find_class_field(class_it->second, bare)) {
                    // A class field hides namespace functions; the field may be
                    // a function value and is called through it.
                    return check_indirect_call(expr);
                }
            }
        }
    }

    // M1A: member function call through obj.f(...) / ptr->f(...) / this->f(...).
    if (expr->lhs && expr->lhs->kind == ExprKind::Member) {
        const ExprPtr& member = expr->lhs;
        TypePtr base_type = check_expr(member->lhs);
        if (member->arrow) {
            // RC-EXP-06 phase 2a: `object->method()` first applies the
            // class's operator-> chain, exactly like `object->field`; the
            // rewritten receiver is an ordinary pointer for the method-call
            // path below (ordinary lowering, virtual dispatch and access
            // checks stay unchanged).
            TypePtr resolved = apply_operator_arrow_chain(
                member->lhs, nullptr, expr->location);
            if (!resolved) return makeScalar(TypeKind::Int);
            base_type = resolved;
        }
        std::string class_name;
        bool receiver_const = false;
        if (member->arrow) {
            if (is_pointer(base_type) && base_type->element &&
                base_type->element->kind == TypeKind::Class) {
                class_name = base_type->element->name;
                receiver_const = base_type->element->is_const;
            }
        } else if (base_type && base_type->kind == TypeKind::Class) {
            class_name = base_type->name;
            receiver_const = base_type->is_const;
        }
        if (!class_name.empty()) {
            auto class_it = classes_.find(class_name);
            if (class_it != classes_.end()) {
                const std::vector<MethodInfo>* methods =
                    find_class_methods(class_it->second, member->name);
                if (methods) {
                    const MethodInfo* chosen = resolve_method_call(
                        *methods, expr, receiver_const,
                        class_it->second.decl->short_name + "::" + member->name,
                        expr->location);
                    if (!chosen) return makeScalar(TypeKind::Int);
                    if (!member_access_allowed(chosen->access, chosen->owner_class,
                                               class_name)) {
                        error("E_SEMA_ACCESS", expr->location,
                              "member function '" + member->name + "' of class '" +
                                  class_name + "' is not accessible here");
                    }
                    expr->method_call = true;
                    expr->callee = chosen->decl;
                    return strip_reference(chosen->return_type);
                }
            }
        }
    }

    // A local variable or parameter shadows a same-named namespace function.
    // Resolve the call as an indirect call through that value instead of
    // selecting the function declaration by name.
    if (expr->lhs && expr->lhs->kind == ExprKind::Name) {
        LocalInfo local;
        if (lookup_local(expr->lhs->name, local)) {
            return check_indirect_call(expr);
        }
    }

    const std::vector<FunctionInfo>* function_list = nullptr;
    std::string name;
    if (expr->lhs && expr->lhs->kind == ExprKind::Name) {
        name = expr->lhs->name;
        function_list = find_functions(name);
    }
    if (!function_list || function_list->empty()) {
        if (expr->lhs && expr->lhs->kind == ExprKind::Name) {
            const std::string& lhs_name = expr->lhs->name;
            LocalInfo local;
            bool resolvable_value = lookup_local(lhs_name, local);
            if (!resolvable_value) {
                for (const NameCandidate& candidate : name_candidates(lhs_name)) {
                    if (globals_.count(candidate.name) ||
                        enum_constants_.count(candidate.name)) {
                        resolvable_value = true;
                        break;
                    }
                    if (candidate.terminal) break;
                }
            }
            if (!resolvable_value) {
                error("E_SEMA_UNDECLARED_FUNCTION", expr->location,
                      "call to undeclared function '" + lhs_name + "'");
                return makeScalar(TypeKind::Int);
            }
        }
        return check_indirect_call(expr);
    }

    for (std::size_t i = 0; i < expr->args.size(); ++i) {
        if (call_argument_present(expr, i)) {
            check_expr(expr->args[i], argument_target(*function_list, i));
        }
    }

    const std::vector<FunctionInfo>& list = *function_list;

    auto result_type = [&](const FunctionInfo& function) {
        return strip_reference(function.return_type ? function.return_type
                                                    : makeScalar(TypeKind::Int));
    };

    if (list.size() == 1) {
        const FunctionInfo& function = list.front();
        if (expr->args.size() > function.param_types.size()) {
            error("E_SEMA_ARGUMENT_COUNT", expr->location,
                  "function '" + name + "' expects at most " +
                      std::to_string(function.param_types.size()) +
                      " arguments, got " + std::to_string(expr->args.size()));
        }
        for (std::size_t i = 0; i < function.param_types.size(); ++i) {
            if (i < expr->args.size() && call_argument_present(expr, i)) {
                check_single_call_argument(expr->args[i], function.param_types[i], i, name);
                continue;
            }
            if (i >= expr->args.size() || !call_argument_present(expr, i)) {
                if (!function.decl || i >= function.decl->params.size() ||
                    !function.decl->params[i].default_value) {
                    error("E_SEMA_MISSING_ARGUMENT", expr->location,
                          "missing argument " + std::to_string(i + 1) + " of '" + name + "'");
                }
            }
        }
        expr->callee = function.decl;
        return result_type(function);
    }

    struct Candidate {
        std::size_t index = 0;
        std::vector<int> ranks;
    };
    std::vector<Candidate> feasible;
    for (std::size_t index = 0; index < list.size(); ++index) {
        const FunctionInfo& function = list[index];
        if (expr->args.size() > function.param_types.size()) continue;
        Candidate candidate;
        candidate.index = index;
        candidate.ranks.assign(expr->args.size(), 0);
        bool ok = true;
        for (std::size_t i = 0; i < function.param_types.size(); ++i) {
            if (i < expr->args.size() && call_argument_present(expr, i)) {
                const int rank = conversion_rank(expr->args[i], function.param_types[i]);
                if (rank == 0) {
                    ok = false;
                    break;
                }
                candidate.ranks[i] = rank;
            } else {
                if (!function.decl || i >= function.decl->params.size() ||
                    !function.decl->params[i].default_value) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok) feasible.push_back(std::move(candidate));
    }

    if (expr->args.empty()) {
        std::vector<std::size_t> zero_param;
        for (const Candidate& candidate : feasible) {
            if (list[candidate.index].param_types.empty()) {
                zero_param.push_back(candidate.index);
            }
        }
        if (zero_param.size() == 1) {
            const FunctionInfo& selected = list[zero_param.front()];
            expr->callee = selected.decl;
            return result_type(selected);
        }
        if (zero_param.size() > 1) {
            error("E_SEMA_AMBIGUOUS_OVERLOAD", expr->location,
                  "ambiguous overload for '" + name + "'");
            return makeScalar(TypeKind::Int);
        }
        if (feasible.size() == 1) {
            const FunctionInfo& selected = list[feasible.front().index];
            expr->callee = selected.decl;
            return result_type(selected);
        }
        if (feasible.size() > 1) {
            error("E_SEMA_AMBIGUOUS_OVERLOAD", expr->location,
                  "ambiguous overload for '" + name + "'");
            return makeScalar(TypeKind::Int);
        }
        error("E_SEMA_OVERLOAD_UNRESOLVED", expr->location,
              "no matching overload for '" + name + "'");
        return makeScalar(TypeKind::Int);
    }

    if (feasible.empty()) {
        error("E_SEMA_OVERLOAD_UNRESOLVED", expr->location,
              "no matching overload for '" + name + "'");
        return makeScalar(TypeKind::Int);
    }

    auto better = [&](const Candidate& a, const Candidate& b) {
        bool any_better = false;
        for (std::size_t i = 0; i < expr->args.size(); ++i) {
            if (!call_argument_present(expr, i)) continue;
            if (a.ranks[i] < b.ranks[i]) return false;
            if (a.ranks[i] > b.ranks[i]) any_better = true;
        }
        return any_better;
    };

    std::size_t best = 0;
    bool ambiguous = false;
    for (std::size_t i = 1; i < feasible.size(); ++i) {
        const bool candidate_better = better(feasible[i], feasible[best]);
        const bool best_better = better(feasible[best], feasible[i]);
        if (candidate_better) {
            best = i;
            ambiguous = false;
        } else if (!best_better) {
            ambiguous = true;
        }
    }

    if (ambiguous) {
        error("E_SEMA_AMBIGUOUS_OVERLOAD", expr->location,
              "ambiguous overload for '" + name + "'");
        return makeScalar(TypeKind::Int);
    }

    const FunctionInfo& selected = list[feasible[best].index];
    expr->callee = selected.decl;
    return result_type(selected);
}

TypePtr Checker::check_indirect_call(const ExprPtr& expr) {
    TypePtr callee_type = check_expr(expr->lhs);
    // RC-EXP-06 phase 2a: a class-typed call target selects the member call
    // operator, so `object(args...)` and `make()(args...)` reach the same
    // candidate/ranking/access machinery as ordinary member calls.
    TypePtr callee_value = strip_reference(callee_type);
    if (callee_value && callee_value->kind == TypeKind::Class) {
        return check_call_operator(expr, callee_value);
    }
    if (is_function_pointer(callee_type)) {
        error("E_SEMA_CALL_POINTER", expr->location,
              "a function pointer cannot be called directly; use (*fp)(...)");
        return makeScalar(TypeKind::Int);
    }
    if (!callee_type || callee_type->kind != TypeKind::Function) {
        error("E_SEMA_CALL_TARGET", expr->location,
              "call target is not a function value");
        return makeScalar(TypeKind::Int);
    }
    expr->indirect_call = true;

    TypePtr return_type = callee_type->element ? callee_type->element
                                               : makeScalar(TypeKind::Int);
    const std::vector<TypePtr>& params = callee_type->params;
    if (expr->args.size() > params.size()) {
        error("E_SEMA_ARGUMENT_COUNT", expr->location,
              "calling a function value expects " + std::to_string(params.size()) +
                  " arguments, got " + std::to_string(expr->args.size()));
    }
    for (std::size_t i = 0; i < expr->args.size(); ++i) {
        if (i < params.size()) {
            if (!call_argument_present(expr, i)) {
                error("E_SEMA_MISSING_ARGUMENT", expr->location,
                      "missing argument " + std::to_string(i + 1) +
                          " in function value call; defaults are not applied through function values");
                continue;
            }
            check_single_call_argument(expr->args[i], params[i], i, "<function value>");
        } else if (call_argument_present(expr, i)) {
            check_expr(expr->args[i]);
        }
    }
    for (std::size_t i = expr->args.size(); i < params.size(); ++i) {
        error("E_SEMA_MISSING_ARGUMENT", expr->location,
              "missing argument " + std::to_string(i + 1) +
                  " in function value call; function values require the full argument list");
    }
    return strip_reference(return_type);
}

TypePtr Checker::check_call_operator(const ExprPtr& expr,
                                     const TypePtr& class_type) {
    auto class_it = classes_.find(class_type->name);
    if (class_it == classes_.end() || !class_it->second.decl) {
        error("E_SEMA_INCOMPLETE_TYPE", expr->location,
              "cannot call an object of incomplete class type '" +
                  class_type->name + "'");
        return makeScalar(TypeKind::Int);
    }
    const std::vector<MethodInfo>* methods =
        find_class_methods(class_it->second, "operator()");
    if (!methods || methods->empty()) {
        error("E_SEMA_CALL_TARGET", expr->location,
              "class '" + class_type->name +
                  "' is not callable: no member operator() overload is "
                  "declared");
        return makeScalar(TypeKind::Int);
    }
    // Check the supplied argument expressions once before ranking; the selected
    // candidate re-checks each supplied argument against its parameter type
    // (target propagation), exactly like the other operator paths.
    for (std::size_t i = 0; i < expr->args.size(); ++i) {
        if (call_argument_present(expr, i) && expr->args[i] &&
            !expr->args[i]->type) {
            check_expr(expr->args[i]);
        }
    }
    OperatorCandidate chosen;
    TypePtr result;
    const OperatorResolve status =
        resolve_call_operator(expr, &chosen, &result);
    if (status != OperatorResolve::Selected) {
        return makeScalar(TypeKind::Int);
    }
    build_operator_call(expr, chosen, expr->args, "()", result);
    return expr->type;
}

Checker::OperatorResolve Checker::resolve_call_operator(
    const ExprPtr& call, OperatorCandidate* selected, TypePtr* result_type) {
    const ExprPtr& receiver = call ? call->lhs : nullptr;
    TypePtr lhs_type = receiver ? strip_reference(receiver->type) : nullptr;
    if (!lhs_type || lhs_type->kind != TypeKind::Class) {
        return OperatorResolve::None;
    }
    auto class_it = classes_.find(lhs_type->name);
    if (class_it == classes_.end() || !class_it->second.decl) {
        return OperatorResolve::None;
    }
    const std::vector<MethodInfo>* methods =
        find_class_methods(class_it->second, "operator()");
    if (!methods || methods->empty()) return OperatorResolve::None;

    // A missing arg_present entry means the argument is present (the parser
    // records a 0 only for an explicit blank position).
    if (call->arg_present.size() < call->args.size()) {
        call->arg_present.resize(call->args.size(), 1);
    }
    const std::size_t arg_count = call->args.size();

    std::vector<OperatorCandidate> feasible;
    bool const_blocked = false;
    bool access_blocked = false;
    for (const MethodInfo& method : *methods) {
        if (!method.decl || !method.decl->is_operator) continue;
        if (arg_count > method.param_types.size()) continue;
        bool defaults_ok = true;
        for (std::size_t i = 0; i < method.param_types.size(); ++i) {
            const bool present = i < arg_count && call_argument_present(call, i);
            if (present) continue;
            if (i >= method.decl->params.size() ||
                !method.decl->params[i].default_value) {
                defaults_ok = false;
                break;
            }
        }
        if (!defaults_ok) continue;
        const int receiver_rank = operator_receiver_rank(receiver, method);
        if (receiver_rank == 0) {
            if (!method.is_const &&
                (lhs_type->is_const || is_const_lvalue(receiver))) {
                const std::string owner = method.owner_class.empty()
                                              ? method.decl->owner_class
                                              : method.owner_class;
                if (lhs_type->name == owner ||
                    class_derives_from(lhs_type->name, owner)) {
                    const_blocked = true;
                }
            }
            continue;
        }
        // Access control filters member candidates before ranking.
        if (!member_access_allowed(method.access, method.owner_class,
                                   lhs_type->name)) {
            access_blocked = true;
            continue;
        }
        OperatorCandidate candidate;
        candidate.is_member = true;
        candidate.method = &method;
        candidate.ranks.clear();
        candidate.ranks.push_back(receiver_rank);
        bool ok = true;
        for (std::size_t i = 0; i < method.param_types.size(); ++i) {
            if (i < arg_count && call_argument_present(call, i)) {
                const int rank =
                    conversion_rank(call->args[i], method.param_types[i]);
                if (rank == 0) {
                    ok = false;
                    break;
                }
                candidate.ranks.push_back(rank);
            }
        }
        if (ok) feasible.push_back(std::move(candidate));
    }

    if (feasible.empty()) {
        if (const_blocked) {
            error("E_SEMA_CONST_METHOD", call->location,
                  "cannot call non-const member operator() on a const object");
        } else if (access_blocked) {
            error("E_SEMA_ACCESS", call->location,
                  "member operator() is not accessible here");
        } else if (methods->size() == 1) {
            // Match the ordinary single-candidate call diagnostics: an
            // explicit call shape error is reported as such, while a supplied
            // argument that simply does not convert stays an unresolved
            // overload (the phase-1 operator convention).
            const MethodInfo& only = methods->front();
            const std::size_t param_count = only.param_types.size();
            bool supplied_type_ok = true;
            for (std::size_t i = 0; i < arg_count && i < param_count; ++i) {
                if (call_argument_present(call, i) &&
                    conversion_rank(call->args[i], only.param_types[i]) == 0) {
                    supplied_type_ok = false;
                    break;
                }
            }
            if (!supplied_type_ok) {
                error("E_SEMA_OVERLOAD_UNRESOLVED", call->location,
                      "no matching overload for operator()");
            } else if (arg_count > param_count) {
                error("E_SEMA_ARGUMENT_COUNT", call->location,
                      "member operator() expects at most " +
                          std::to_string(param_count) + " arguments, got " +
                          std::to_string(arg_count));
            } else {
                std::size_t missing = param_count;
                for (std::size_t i = 0; i < param_count; ++i) {
                    if (i < arg_count && call_argument_present(call, i)) continue;
                    if (i < only.decl->params.size() &&
                        only.decl->params[i].default_value) {
                        continue;
                    }
                    missing = i;
                    break;
                }
                if (missing < param_count) {
                    error("E_SEMA_MISSING_ARGUMENT", call->location,
                          "missing argument " + std::to_string(missing + 1) +
                              " of 'operator()'");
                } else {
                    error("E_SEMA_OVERLOAD_UNRESOLVED", call->location,
                          "no matching overload for operator()");
                }
            }
        } else {
            error("E_SEMA_OVERLOAD_UNRESOLVED", call->location,
                  "no matching overload for operator()");
        }
        return OperatorResolve::Error;
    }

    std::size_t best = 0;
    if (call->args.empty()) {
        // RC default-argument rule (Y8): an exact zero-parameter overload is
        // preferred over candidates that would need defaults. If several
        // zero-parameter overloads remain (for example a const/non-const
        // pair), the ordinary ranking below still selects by the receiver.
        std::vector<OperatorCandidate> zero_param;
        for (const OperatorCandidate& candidate : feasible) {
            if (candidate.method->param_types.empty()) {
                zero_param.push_back(candidate);
            }
        }
        if (!zero_param.empty()) feasible = std::move(zero_param);
    }
    auto better = [](const OperatorCandidate& a, const OperatorCandidate& b) {
        bool any_better = false;
        for (std::size_t i = 0; i < a.ranks.size() && i < b.ranks.size(); ++i) {
            if (a.ranks[i] < b.ranks[i]) return false;
            if (a.ranks[i] > b.ranks[i]) any_better = true;
        }
        return any_better;
    };
    bool ambiguous = false;
    for (std::size_t i = 1; i < feasible.size(); ++i) {
        if (better(feasible[i], feasible[best])) {
            best = i;
            ambiguous = false;
        } else if (!better(feasible[best], feasible[i])) {
            ambiguous = true;
        }
    }
    if (ambiguous) {
        error("E_SEMA_AMBIGUOUS_OVERLOAD", call->location,
              "ambiguous overload for operator()");
        return OperatorResolve::Error;
    }

    *selected = feasible[best];
    const MethodInfo& method = *selected->method;
    for (std::size_t i = 0; i < method.param_types.size(); ++i) {
        if (i < arg_count && call_argument_present(call, i)) {
            check_single_call_argument(call->args[i], method.param_types[i], i,
                                       "operator()");
        }
    }

    // Materialize omitted/defaulted arguments so the interpreter and every
    // lowering path keep seeing a complete argument list (RC defaults are
    // completed at compile time).
    if (call->args.size() < method.param_types.size()) {
        call->args.resize(method.param_types.size(), nullptr);
        if (call->arg_present.size() < call->args.size()) {
            call->arg_present.resize(call->args.size(), 0);
        }
    }
    for (std::size_t i = 0; i < method.param_types.size(); ++i) {
        if (call_argument_present(call, i)) continue;
        if (i >= method.decl->params.size() ||
            !method.decl->params[i].default_value) {
            error("E_SEMA_MISSING_ARGUMENT", call->location,
                  "missing argument " + std::to_string(i + 1) +
                      " of 'operator()'");
            return OperatorResolve::Error;
        }
        call->args[i] = method.decl->params[i].default_value;
        if (call->arg_present.size() < call->args.size()) {
            call->arg_present.resize(call->args.size(), 1);
        }
        call->arg_present[i] = 1;
    }

    *result_type = strip_reference(method.return_type);
    if (!*result_type) *result_type = makeScalar(TypeKind::Int);
    return OperatorResolve::Selected;
}

TypePtr Checker::apply_operator_arrow_chain(ExprPtr& receiver, bool* applied,
                                            const SourceLocation& location) {
    if (applied) *applied = false;
    if (!receiver) return nullptr;
    TypePtr base = receiver->type;
    for (int guard = 0; guard < 64; ++guard) {
        TypePtr value = strip_reference(base);
        if (!value || value->kind != TypeKind::Class) break;
        const std::vector<ExprPtr> no_args;
        OperatorCandidate chosen;
        TypePtr result;
        const OperatorResolve status = resolve_operator_overload(
            receiver, no_args, "->", false, &chosen, &result, location);
        if (status == OperatorResolve::None) {
            error("E_SEMA_MEMBER_POINTER", location,
                  "class '" + value->name +
                      "' has no member operator->; '->' requires a pointer to a "
                      "class or struct, or a class with operator->");
            return nullptr;
        }
        if (status == OperatorResolve::Error) return nullptr;
        if (!chosen.is_member || !chosen.method || !chosen.method->decl ||
            !chosen.method->decl->return_type) {
            error("E_SEMA_OPERATOR_SIGNATURE", location,
                  "operator-> has no resolved member declaration");
            return nullptr;
        }
        auto member = std::make_shared<Expr>();
        member->kind = ExprKind::Member;
        member->location = location;
        member->lhs = receiver;
        member->name = "operator->";
        member->type = receiver->type;
        auto call = std::make_shared<Expr>();
        call->kind = ExprKind::Call;
        call->location = location;
        call->method_call = true;
        call->callee = chosen.method->decl;
        call->lhs = member;
        call->type = result;
        receiver = call;
        base = result;
        if (applied) *applied = true;
    }
    return base;
}

TypePtr Checker::check_member(const ExprPtr& expr) {
    TypePtr base = check_expr(expr->lhs);
    bool operator_arrow_applied = false;
    if (expr->arrow) {
        // RC-EXP-06 phase 2a: a class receiver applies its member operator->
        // repeatedly while the result stays a class type (the pointer-like
        // chaining rule). Every step is rewritten into an ordinary member
        // call, so access control, const selection, virtual dispatch and
        // lowering reuse the phase-1 paths.
        TypePtr resolved = apply_operator_arrow_chain(
            expr->lhs, &operator_arrow_applied, expr->location);
        if (!resolved) return makeScalar(TypeKind::Int);
        base = resolved;
    }
    TypePtr object_type;
    if (expr->arrow) {
        if (!is_pointer(base)) {
            error("E_SEMA_MEMBER_POINTER", expr->location,
                  operator_arrow_applied
                      ? "operator-> must return a pointer to a class or struct "
                        "or a class with a further operator->; got " +
                            type_name(base)
                      : "'->' requires a pointer to a struct or class");
            return makeScalar(TypeKind::Int);
        }
        if (operator_arrow_applied &&
            (!base->element ||
             (base->element->kind != TypeKind::Struct &&
              base->element->kind != TypeKind::Class))) {
            error("E_SEMA_MEMBER_POINTER", expr->location,
                  "operator-> returned a pointer to a non-class type (" +
                      type_name(base) +
                      "); '->' can only access a class or struct member");
            return makeScalar(TypeKind::Int);
        }
        object_type = base->element;
    } else {
        object_type = base;
    }
    if (!object_type) {
        error("E_SEMA_MEMBER_STRUCT", expr->location,
              "member access requires a struct or class");
        return makeScalar(TypeKind::Int);
    }

    if (object_type->kind == TypeKind::Struct) {
        auto it = structs_.find(object_type->name);
        if (it == structs_.end() || !it->second->complete) {
            error("E_SEMA_INCOMPLETE_TYPE", expr->location,
                  "member access on incomplete struct");
            return makeScalar(TypeKind::Int);
        }
        for (const Field& field : it->second->fields) {
            if (field.name == expr->name) return field.type;
        }
        error("E_SEMA_UNKNOWN_MEMBER", expr->location,
              "struct '" + object_type->name + "' has no member '" + expr->name + "'");
        return makeScalar(TypeKind::Int);
    }

    if (object_type->kind == TypeKind::Class) {
        auto it = classes_.find(object_type->name);
        if (it == classes_.end() || !it->second.decl->complete) {
            error("E_SEMA_INCOMPLETE_TYPE", expr->location,
                  "member access on incomplete class");
            return makeScalar(TypeKind::Int);
        }
        const Field* field = find_class_field(it->second, expr->name);
        if (field) {
            if (!member_access_allowed(field->access, field->owner_class,
                                       object_type->name)) {
                error("E_SEMA_ACCESS", expr->location,
                      "field '" + expr->name + "' of class '" + object_type->name +
                          "' is not accessible here");
            }
            // RC-DEC-08: a field alias is transparent. Rewrite the member
            // name to the target field so every downstream path (interpreter,
            // RCIF lowering, D37) sees the real member name and layout slot.
            expr->name = field->name;
            if (field->type && field->type->kind == TypeKind::Reference) {
                return field->type->element ? field->type->element : field->type;
            }
            return field->type;
        }
        if (class_has_method_named(it->second, expr->name)) {
            error("E_SEMA_METHOD_VALUE", expr->location,
                  "member function '" + expr->name + "' must be called in M1A");
            return makeScalar(TypeKind::Int);
        }
        error("E_SEMA_UNKNOWN_MEMBER", expr->location,
              "class '" + object_type->name + "' has no member '" + expr->name + "'");
        return makeScalar(TypeKind::Int);
    }

    if (expr->arrow) {
        error("E_SEMA_MEMBER_POINTER", expr->location,
              "'->' requires a pointer to a struct or class");
    } else {
        error("E_SEMA_MEMBER_STRUCT", expr->location,
              "'.' requires a struct or class value");
    }
    return makeScalar(TypeKind::Int);
}

TypePtr Checker::check_index(const ExprPtr& expr) {
    TypePtr base = check_expr(expr->lhs);
    TypePtr index = check_expr(expr->rhs);
    // RC-EXP-06 phase 2a: subscripting a class selects its member operator[].
    // The index participates in ordinary overload resolution, so the built-in
    // "index must be an integer" rule does not apply to class subscripts.
    TypePtr base_value = strip_reference(base);
    if (base_value && base_value->kind == TypeKind::Class) {
        auto class_it = classes_.find(base_value->name);
        if (class_it != classes_.end() && class_it->second.decl) {
            const std::vector<MethodInfo>* methods =
                find_class_methods(class_it->second, "operator[]");
            if (methods && !methods->empty()) {
                const std::vector<ExprPtr> args{expr->rhs};
                OperatorCandidate chosen;
                TypePtr result;
                const OperatorResolve status = resolve_operator_overload(
                    expr->lhs, args, "[]", false, &chosen, &result,
                    expr->location);
                if (status == OperatorResolve::Selected) {
                    build_operator_call(expr, chosen, args, "[]", result);
                    return expr->type;
                }
                if (status == OperatorResolve::Error) {
                    return makeScalar(TypeKind::Int);
                }
                error("E_SEMA_OVERLOAD_UNRESOLVED", expr->location,
                      "no matching overload for operator[]");
                return makeScalar(TypeKind::Int);
            }
            error("E_SEMA_INDEX_BASE", expr->location,
                  "class '" + base_value->name +
                      "' has no member operator[]; class subscripting requires "
                      "an operator[] overload");
            return makeScalar(TypeKind::Int);
        }
    }
    // RC-EXP-06 phase 2b: a class/struct index uses one user-defined
    // conversion to the integer index type.
    if (is_operator_operand_type(index) &&
        !can_standard_implicit(expr->rhs, makeScalar(TypeKind::Int))) {
        if (apply_user_conversion(expr->rhs, makeScalar(TypeKind::Int), false,
                                  expr->rhs->location)) {
            index = expr->rhs->type;
        }
    }
    if (!is_integer(index) || is_bool(index)) {
        error("E_SEMA_INDEX_TYPE", expr->rhs->location,
              "array index must be an integer");
    }
    if (base->kind == TypeKind::Function) {
        error("E_SEMA_INDEX_BASE", expr->location,
              "indexing requires an array or pointer, not a function value");
        return makeScalar(TypeKind::Int);
    }
    if (base->kind == TypeKind::Array) {
        return base->element;
    }
    if (base->kind == TypeKind::Pointer) {
        if (base->element && base->element->kind == TypeKind::Function) {
            error("E_SEMA_FUNCTION_POINTER_ARITH", expr->location,
                  "function pointers do not support indexing or arithmetic");
            return makeScalar(TypeKind::Int);
        }
        if (base->element && base->element->kind == TypeKind::Void) {
            // M0 pointer arithmetic requires a sized pointee. A void pointer
            // has no element type to index (use unsigned char* for byte
            // arithmetic), so reject it with a dedicated diagnostic instead
            // of silently producing a void value.
            error("E_SEMA_INDEX_BASE", expr->location,
                  "cannot index a void pointer; void* does not support pointer "
                  "arithmetic (use unsigned char* for byte arithmetic)");
            return makeScalar(TypeKind::Void);
        }
        if (base->element && !type_has_known_size(base->element)) {
            // RC-DEC-01: indexing a pointer is pointer arithmetic and needs a
            // complete pointee with a layout (stride). A forward-declared
            // struct/class/type/enum pointee stays rejected.
            error("E_SEMA_INDEX_BASE", expr->location,
                  "cannot index a pointer to incomplete type '" +
                      type_name(base->element) + "'; pointer arithmetic needs a "
                      "complete pointee");
            return makeScalar(TypeKind::Int);
        }
        return base->element;
    }
    error("E_SEMA_INDEX_BASE", expr->location,
          "indexing requires an array or pointer");
    return makeScalar(TypeKind::Int);
}

bool Checker::is_operator_operand_type(const TypePtr& type) const {
    TypePtr value = strip_reference(type);
    return value &&
           (value->kind == TypeKind::Class || value->kind == TypeKind::Struct);
}

int Checker::operator_receiver_rank(const ExprPtr& receiver,
                                    const MethodInfo& method) const {
    if (!receiver || !receiver->type || !method.decl) return 0;
    TypePtr from = strip_reference(receiver->type);
    if (!from || from->kind != TypeKind::Class) return 0;
    const std::string owner = method.owner_class.empty()
                                  ? method.decl->owner_class
                                  : method.owner_class;
    if (owner.empty()) return 0;
    const bool exact = from->name == owner;
    const bool base = !exact && class_derives_from(from->name, owner);
    if (!exact && !base) return 0;
    const bool source_const = from->is_const || is_const_lvalue(receiver);
    if (!method.is_const && source_const) return 0;
    if (!exact) return 1;
    if (method.is_const && !source_const) return 2;
    return 3;
}

void Checker::collect_operator_candidates(
    const ExprPtr& lhs, const std::string& op,
    const std::vector<ExprPtr>& explicit_args, bool postfix_incdec,
    std::vector<OperatorCandidate>* out) const {
    out->clear();
    const std::string name = "operator" + op;
    const std::size_t explicit_arg_count = explicit_args.size();
    TypePtr lhs_type = lhs ? strip_reference(lhs->type) : nullptr;

    // Member candidates come only from the left operand's class (structs have
    // no member functions). The arity filter distinguishes prefix/postfix
    // increment/decrement and unary/binary spellings of the same symbol.
    if (lhs_type && lhs_type->kind == TypeKind::Class) {
        auto class_it = classes_.find(lhs_type->name);
        if (class_it != classes_.end()) {
            const std::vector<MethodInfo>* methods =
                find_class_methods(class_it->second, name);
            if (methods) {
                for (const MethodInfo& method : *methods) {
                    if (!method.decl || !method.decl->is_operator) continue;
                    if (method.param_types.size() != explicit_arg_count) continue;
                    if (postfix_incdec &&
                        (method.param_types.size() != 1 ||
                         !is_plain_int_parameter(method.param_types[0]))) {
                        continue;
                    }
                    OperatorCandidate candidate;
                    candidate.is_member = true;
                    candidate.method = &method;
                    out->push_back(std::move(candidate));
                }
            }
        }
    }

    std::unordered_set<const FunctionDecl*> seen;
    auto add_free_list = [&](const std::vector<FunctionInfo>* list) {
        if (!list) return;
        for (const FunctionInfo& function : *list) {
            if (!function.decl || function.host) continue;
            if (function.param_types.size() != explicit_arg_count + 1) continue;
            if (postfix_incdec &&
                (function.param_types.size() != 2 ||
                 !is_plain_int_parameter(function.param_types[1]))) {
                continue;
            }
            if (!seen.insert(function.decl.get()).second) continue;
            OperatorCandidate candidate;
            candidate.is_member = false;
            candidate.function = &function;
            out->push_back(std::move(candidate));
        }
    };

    // Ordinary unqualified lookup of the operator name.
    add_free_list(find_functions(name));

    // Operator lookup also considers the namespaces associated with class and
    // struct operands (the nearest equivalent of ADL): a free operator
    // declared next to its class/struct is found from unrelated scopes.
    auto add_associated = [&](const TypePtr& operand_type) {
        TypePtr value = strip_reference(operand_type);
        if (!value) return;
        std::vector<std::string> type_names;
        if (value->kind == TypeKind::Class) {
            std::string current = value->name;
            for (int guard = 0; guard < 64; ++guard) {
                type_names.push_back(current);
                auto class_it = classes_.find(current);
                if (class_it == classes_.end() || !class_it->second.decl ||
                    !class_it->second.decl->has_base) {
                    break;
                }
                current = class_it->second.decl->base_name;
            }
        } else if (value->kind == TypeKind::Struct) {
            type_names.push_back(value->name);
        } else {
            return;
        }
        for (const std::string& qualified : type_names) {
            std::string current = qualified;
            std::size_t separator = current.rfind("::");
            if (separator == std::string::npos) {
                // A class/struct declared in the global namespace has the
                // global namespace as its associated namespace.
                auto found = functions_.find(name);
                if (found != functions_.end()) add_free_list(&found->second);
                continue;
            }
            while (separator != std::string::npos) {
                current = current.substr(0, separator);
                auto found = functions_.find(current + "::" + name);
                if (found != functions_.end()) add_free_list(&found->second);
                separator = current.rfind("::");
            }
        }
    };
    add_associated(lhs_type);
    for (const ExprPtr& arg : explicit_args) {
        if (arg) add_associated(arg->type);
    }
}

Checker::OperatorResolve Checker::resolve_operator_overload(
    const ExprPtr& lhs, const std::vector<ExprPtr>& explicit_args,
    const std::string& op, bool postfix_incdec, OperatorCandidate* selected,
    TypePtr* result_type, const SourceLocation& location) {
    std::vector<OperatorCandidate> candidates;
    collect_operator_candidates(lhs, op, explicit_args, postfix_incdec,
                                &candidates);
    if (candidates.empty()) return OperatorResolve::None;

    TypePtr lhs_type = lhs ? strip_reference(lhs->type) : nullptr;
    std::vector<OperatorCandidate> feasible;
    bool const_blocked = false;
    bool access_blocked = false;
    for (OperatorCandidate candidate : candidates) {
        candidate.ranks.clear();
        bool ok = true;
        if (candidate.is_member) {
            const MethodInfo& method = *candidate.method;
            const int receiver_rank = operator_receiver_rank(lhs, method);
            if (receiver_rank == 0) {
                if (!method.is_const && lhs_type &&
                    lhs_type->kind == TypeKind::Class &&
                    (lhs_type->is_const || is_const_lvalue(lhs))) {
                    const std::string owner =
                        method.owner_class.empty() ? method.decl->owner_class
                                                   : method.owner_class;
                    if (lhs_type->name == owner ||
                        class_derives_from(lhs_type->name, owner)) {
                        const_blocked = true;
                    }
                }
                continue;
            }
            candidate.ranks.push_back(receiver_rank);
            for (std::size_t i = 0; i < explicit_args.size(); ++i) {
                const int rank =
                    conversion_rank(explicit_args[i], method.param_types[i]);
                if (rank == 0) {
                    ok = false;
                    break;
                }
                candidate.ranks.push_back(rank);
            }
        } else {
            const FunctionInfo& function = *candidate.function;
            const int left_rank = conversion_rank(lhs, function.param_types[0]);
            if (left_rank == 0) continue;
            candidate.ranks.push_back(left_rank);
            for (std::size_t i = 0; i < explicit_args.size(); ++i) {
                const int rank = conversion_rank(
                    explicit_args[i], function.param_types[i + 1]);
                if (rank == 0) {
                    ok = false;
                    break;
                }
                candidate.ranks.push_back(rank);
            }
        }
        if (ok && candidate.is_member) {
            // Access control filters member candidates before ranking (the
            // spec's access-first rule); a blocked candidate never hides an
            // accessible overload. If nothing accessible remains, the blocked
            // candidate is reported as an access error rather than "no match".
            const MethodInfo& method = *candidate.method;
            const std::string object_class = lhs_type ? lhs_type->name : "";
            if (!member_access_allowed(method.access, method.owner_class,
                                       object_class)) {
                access_blocked = true;
                continue;
            }
        }
        if (ok) feasible.push_back(std::move(candidate));
    }

    if (feasible.empty()) {
        if (const_blocked) {
            error("E_SEMA_CONST_METHOD", location,
                  "cannot call non-const member operator" + op +
                      " on a const object");
        } else if (access_blocked) {
            error("E_SEMA_ACCESS", location,
                  "member operator" + op + " is not accessible here");
        } else {
            error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                  "no matching overload for operator" + op);
        }
        return OperatorResolve::Error;
    }

    auto better = [](const OperatorCandidate& a, const OperatorCandidate& b) {
        bool any_better = false;
        for (std::size_t i = 0; i < a.ranks.size() && i < b.ranks.size(); ++i) {
            if (a.ranks[i] < b.ranks[i]) return false;
            if (a.ranks[i] > b.ranks[i]) any_better = true;
        }
        return any_better;
    };

    std::size_t best = 0;
    bool ambiguous = false;
    for (std::size_t i = 1; i < feasible.size(); ++i) {
        if (better(feasible[i], feasible[best])) {
            best = i;
            ambiguous = false;
        } else if (!better(feasible[best], feasible[i])) {
            ambiguous = true;
        }
    }
    if (ambiguous) {
        error("E_SEMA_AMBIGUOUS_OVERLOAD", location,
              "ambiguous overload for operator" + op);
        return OperatorResolve::Error;
    }

    *selected = feasible[best];
    TypePtr return_type = selected->is_member
                              ? selected->method->return_type
                              : selected->function->return_type;
    *result_type = strip_reference(return_type);
    if (!*result_type) *result_type = makeScalar(TypeKind::Int);

    const std::string label = "operator" + op;
    if (selected->is_member) {
        const MethodInfo& method = *selected->method;
        for (std::size_t i = 0; i < explicit_args.size(); ++i) {
            check_single_call_argument(explicit_args[i], method.param_types[i],
                                       i, label);
        }
    } else {
        const FunctionInfo& function = *selected->function;
        check_single_call_argument(lhs, function.param_types[0], 0, label);
        for (std::size_t i = 0; i < explicit_args.size(); ++i) {
            check_single_call_argument(explicit_args[i],
                                       function.param_types[i + 1], i + 1, label);
        }
    }
    return OperatorResolve::Selected;
}

void Checker::build_operator_call(const ExprPtr& expr,
                                  const OperatorCandidate& selected,
                                  const std::vector<ExprPtr>& explicit_args,
                                  const std::string& op,
                                  const TypePtr& result_type) {
    ExprPtr receiver = expr->lhs;
    auto call = std::make_shared<Expr>();
    call->kind = ExprKind::Call;
    call->location = expr->location;
    if (selected.is_member) {
        call->method_call = true;
        call->callee = selected.method->decl;
        auto member = std::make_shared<Expr>();
        member->kind = ExprKind::Member;
        member->location = expr->location;
        member->lhs = receiver;
        member->name = "operator" + op;
        member->type = receiver ? receiver->type : nullptr;
        call->lhs = member;
        call->args = explicit_args;
    } else {
        call->callee = selected.function->decl;
        auto name = std::make_shared<Expr>();
        name->kind = ExprKind::Name;
        name->location = expr->location;
        name->name = "operator" + op;
        name->resolved_name = selected.function->decl->name;
        call->lhs = name;
        call->args.reserve(explicit_args.size() + 1);
        call->args.push_back(receiver);
        for (const ExprPtr& arg : explicit_args) call->args.push_back(arg);
    }
    call->type = result_type;
    *expr = *call;
}

void Checker::validate_operator_declaration(
    const FunctionDeclPtr& decl, const std::vector<TypePtr>& param_types,
    bool member) {
    if (!decl || !decl->is_operator) return;
    const std::string& op = decl->operator_name;
    if (op.empty() || op == "=") return;  // operator= has its own special rules
    const std::string label = "operator" + op;
    const std::size_t count = param_types.size();
    auto signature_error = [&](const std::string& message) {
        error("E_SEMA_OPERATOR_SIGNATURE", decl->location,
              label + ": " + message);
    };
    auto operand_error = [&]() {
        error("E_SEMA_OPERATOR_OPERAND", decl->location,
              label + " must have at least one class or struct operand");
    };

    // RC-EXP-06 phase 2a: operator[] / operator() / operator-> are member-only.
    if (op == "[]" || op == "()" || op == "->") {
        if (!member) {
            signature_error(label + " must be declared as a member function");
            return;
        }
        if (op == "[]" && count != 1) {
            signature_error(
                "operator[] takes exactly one parameter as a member");
            return;
        }
        if (op == "->") {
            if (count != 0) {
                signature_error("operator-> takes no parameters as a member");
                return;
            }
            // The result is applied as the pointer for the member access, so
            // it must be a pointer to a class/struct or a class type that
            // supplies another operator-> (the pointer-like chaining rule).
            TypePtr value = strip_reference(decl->return_type);
            const bool pointer_to_object =
                value && value->kind == TypeKind::Pointer && value->element &&
                (value->element->kind == TypeKind::Struct ||
                 value->element->kind == TypeKind::Class);
            if (!pointer_to_object &&
                !(value && value->kind == TypeKind::Class)) {
                signature_error(
                    "operator-> must return a pointer to a class or struct, or "
                    "a class with a further operator->");
                return;
            }
        }
        return;
    }

    if (is_compound_assignment_operator_symbol(op)) {
        const std::size_t expected = member ? 1 : 2;
        if (count != expected) {
            signature_error("a compound assignment operator takes " +
                            std::to_string(expected) + " parameter(s)");
            return;
        }
    } else if (is_increment_operator_symbol(op)) {
        if (member) {
            if (count != 0 &&
                !(count == 1 && is_plain_int_parameter(param_types[0]))) {
                signature_error(
                    "a member increment/decrement operator is either prefix "
                    "(no parameters) or postfix (one int parameter)");
                return;
            }
        } else {
            if (count != 1 &&
                !(count == 2 && is_plain_int_parameter(param_types[1]))) {
                signature_error(
                    "a free increment/decrement operator is either prefix "
                    "(one operand) or postfix (operand, int)");
                return;
            }
        }
    } else if (op == "&") {
        if (member) {
            if (count == 0) {
                error("E_SEMA_OPERATOR_FORBIDDEN", decl->location,
                      "unary operator& cannot be overloaded; address-of is "
                      "built in");
                return;
            }
            if (count != 1) {
                signature_error("binary operator& takes one parameter as a "
                                "member");
                return;
            }
        } else {
            if (count == 1) {
                error("E_SEMA_OPERATOR_FORBIDDEN", decl->location,
                      "unary operator& cannot be overloaded; address-of is "
                      "built in");
                return;
            }
            if (count != 2) {
                signature_error("binary operator& takes two parameters as a "
                                "free function");
                return;
            }
        }
    } else if (op == "*") {
        const std::size_t expected = member ? 1 : 2;
        if (count != expected) {
            signature_error("operator* can only be binary (unary * is the "
                            "built-in dereference)");
            return;
        }
    } else if (is_overloadable_unary_operator_symbol(op)) {
        if (member) {
            if (op == "+" || op == "-") {
                if (count != 0 && count != 1) {
                    signature_error("operator" + op +
                                    " takes zero parameters (unary) or one "
                                    "(binary) as a member");
                    return;
                }
            } else if (count != 0) {
                signature_error("unary operator" + op +
                                " takes no parameters as a member");
                return;
            }
        } else {
            if (op == "+" || op == "-") {
                if (count != 1 && count != 2) {
                    signature_error("operator" + op +
                                    " takes one parameter (unary) or two "
                                    "(binary) as a free function");
                    return;
                }
            } else if (count != 1) {
                signature_error("unary operator" + op +
                                " takes one parameter as a free function");
                return;
            }
        }
    } else if (is_overloadable_binary_operator_symbol(op)) {
        const std::size_t expected = member ? 1 : 2;
        if (count != expected) {
            signature_error("binary operator" + op + " takes " +
                            std::to_string(expected) + " parameter(s)");
            return;
        }
    } else {
        signature_error("unsupported operator symbol");
        return;
    }

    if (!member) {
        bool has_class_or_struct_operand = false;
        for (const TypePtr& type : param_types) {
            if (is_operator_operand_type(type)) {
                has_class_or_struct_operand = true;
                break;
            }
        }
        if (!has_class_or_struct_operand) operand_error();
    }
}

void Checker::check_duplicate_operator_signatures() {
    struct MemberOperatorSignature {
        std::string name;
        std::string owner_class;
        std::vector<TypePtr> effective_params;
    };
    std::vector<MemberOperatorSignature> member_operators;
    for (const TopDecl& top : program_.declarations) {
        if (top.kind != TopKind::Class || !top.class_decl) continue;
        for (const FunctionDeclPtr& method : top.class_decl->methods) {
            if (!method || !method->is_operator || method->is_operator_assign) {
                continue;
            }
            if (method->operator_name.empty() || method->operator_name == "=") {
                continue;
            }
            // The implicit receiver is the first effective operand: C& for a
            // non-const method, const C& for a const one. This is what makes
            // `member operator+(const C&) const` collide with the free
            // `operator+(const C&, const C&)`.
            TypePtr receiver = makeClassType(top.class_decl->name);
            receiver->is_const = method->is_const_method;
            MemberOperatorSignature entry;
            entry.name = method->operator_name;
            entry.owner_class = top.class_decl->name;
            entry.effective_params.push_back(makeReference(receiver, false));
            for (const Param& param : method->params) {
                entry.effective_params.push_back(param.type);
            }
            member_operators.push_back(std::move(entry));
        }
    }
    if (member_operators.empty()) return;

    for (const TopDecl& top : program_.declarations) {
        if (top.kind != TopKind::Function || !top.function) continue;
        const FunctionDeclPtr& function = top.function;
        if (!function->is_operator || function->is_method) continue;
        if (function->operator_name.empty() || function->operator_name == "=") {
            continue;
        }
        std::vector<TypePtr> free_params;
        free_params.reserve(function->params.size());
        for (const Param& param : function->params) {
            free_params.push_back(param.type);
        }
        for (const MemberOperatorSignature& member : member_operators) {
            if (member.name != function->operator_name) continue;
            if (member.effective_params.size() != free_params.size()) continue;
            if (!same_signature_list(member.effective_params, free_params)) {
                continue;
            }
            error("E_SEMA_FUNCTION_REDEFINITION", function->location,
                  "operator" + function->operator_name +
                      " has the same effective signature as a member operator "
                      "of class '" + member.owner_class +
                      "'; the member and free operator forms cannot both be "
                      "declared");
            break;
        }
    }
}

TypePtr Checker::check_unary(const ExprPtr& expr, TypePtr target) {
    if (expr->op == "&") {
        // The target of '&' may be a function name; propagate the target so an
        // overloaded name is selected by its function type.
        TypePtr type = check_expr(expr->lhs, target);
        if (expr->lhs && expr->lhs->kind == ExprKind::Name && expr->lhs->function_ref) {
            if (type->kind != TypeKind::Function) {
                return makeScalar(TypeKind::Int);
            }
            return makePointer(type);
        }
        if (!is_lvalue(expr->lhs)) {
            error("E_SEMA_ADDRESS_OF_RVALUE", expr->location,
                  "address-of requires an lvalue");
        }
        return makePointer(type);
    }
    if (expr->op == "*") {
        TypePtr type = check_expr(expr->lhs);
        if (!is_pointer(type)) {
            error("E_SEMA_DEREF_TYPE", expr->location,
                  "dereference requires a pointer");
            return makeScalar(TypeKind::Int);
        }
        if (type->element && type->element->kind == TypeKind::Void) {
            // void has no object representation: `*p` on a void pointer is
            // never a value or an lvalue. Keep the old void result type so
            // downstream checking does not invent an int, but report the
            // construct clearly (M0 §2: void* is not dereferenceable).
            error("E_SEMA_DEREF_TYPE", expr->location,
                  "cannot dereference a void pointer; void has no object type "
                  "(cast to a concrete pointer type first)");
            return makeScalar(TypeKind::Void);
        }
        return type->element;
    }
    if (expr->op == "!") {
        // RC-EXP-06 phase 1: a user operator! is tried before the built-in
        // bool rule, so a class/struct operand may define logical not.
        TypePtr operand_type = check_expr(expr->lhs);
        if (is_operator_operand_type(operand_type)) {
            OperatorCandidate chosen;
            TypePtr result;
            const OperatorResolve status = resolve_operator_overload(
                expr->lhs, {}, "!", false, &chosen, &result, expr->location);
            if (status == OperatorResolve::Selected) {
                build_operator_call(expr, chosen, {}, "!", result);
                return expr->type;
            }
            if (status == OperatorResolve::Error) {
                return makeScalar(TypeKind::Bool);
            }
        }
        require_bool(expr->lhs, "logical not");
        return makeScalar(TypeKind::Bool);
    }
    if (expr->op == "-" && expr->direct_negative_literal && expr->lhs &&
        expr->lhs->kind == ExprKind::IntLiteral && expr->lhs->is_int64_min_magnitude) {
        // -9223372036854775808: only the direct negative spelling may use the
        // 2^63 magnitude, and only the long minimum can represent it.
        expr->lhs->type = makeScalar(TypeKind::Long);
        if (target &&
            (target->kind == TypeKind::Char || target->kind == TypeKind::Short ||
             target->kind == TypeKind::Int || target->kind == TypeKind::Long) &&
            fits_integer(std::numeric_limits<int64_t>::min(), target)) {
            return target;
        }
        return makeScalar(TypeKind::Long);
    }

    // A unary +/- directly applied to a floating literal still gives that
    // literal its unique float/double target; other expressions do not
    // propagate the target.
    TypePtr type = check_expr(expr->lhs, ((expr->op == "+" || expr->op == "-") &&
                                         expr->lhs &&
                                         expr->lhs->kind == ExprKind::FloatLiteral)
                                            ? target
                                            : nullptr);
    // RC-EXP-06 phase 1: unary + - ~ ! may be overloaded. A class/struct
    // operand tries the user candidates first; no candidate falls through to
    // the existing built-in diagnostics.
    if (is_operator_operand_type(type)) {
        OperatorCandidate chosen;
        TypePtr result;
        const OperatorResolve status = resolve_operator_overload(
            expr->lhs, {}, expr->op, false, &chosen, &result, expr->location);
        if (status == OperatorResolve::Selected) {
            build_operator_call(expr, chosen, {}, expr->op, result);
            return expr->type;
        }
        if (status == OperatorResolve::Error) return makeScalar(TypeKind::Int);
    }
    // RC-EXP-06 phase 2b: a built-in unary operator has no contextual target,
    // so use the source's unique non-explicit scalar conversion function.
    if (is_operator_operand_type(type) &&
        (expr->op == "+" || expr->op == "-" || expr->op == "~")) {
        if (apply_unique_numeric_conversion(expr->lhs)) {
            type = expr->lhs->type;
        }
    }
    if (expr->op == "~") {
        if (!is_integer(type) || is_bool(type)) {
            error("E_SEMA_UNARY_TYPE", expr->location,
                  "bitwise not requires an integer");
        }
        return promote(type);
    }
    if (!is_numeric(type)) {
        error("E_SEMA_UNARY_TYPE", expr->location,
              "unary operator requires a numeric operand");
        return makeScalar(TypeKind::Int);
    }
    if (expr->op == "-" && expr->direct_negative_literal && expr->lhs &&
        expr->lhs->kind == ExprKind::IntLiteral) {
        const int64_t value = -expr->lhs->int_value;
        if (target &&
            (target->kind == TypeKind::Char || target->kind == TypeKind::Short ||
             target->kind == TypeKind::Int || target->kind == TypeKind::Long)) {
            if (fits_integer(value, target)) return target;
        }
        if (!target) {
            if (value >= std::numeric_limits<int32_t>::min() &&
                value <= std::numeric_limits<int32_t>::max()) {
                return makeScalar(TypeKind::Int);
            }
            return makeScalar(TypeKind::Long);
        }
    }
    return promote(type);
}

TypePtr Checker::check_binary(const ExprPtr& expr) {
    TypePtr left;
    TypePtr right;
    // RC-EXP-06: a floating literal operand of an overloaded operator keeps
    // its target-propagation rule. When the other operand is a class/struct,
    // the operator candidate set is inspected first; if every candidate agrees
    // on the literal's parameter type, the literal is checked with that target
    // (so `c + 1.5f` can select an `operator+(C, float)` overload). A
    // disagreement or no candidate leaves the literal's ordinary default type.
    const bool left_float_literal =
        expr->lhs && expr->lhs->kind == ExprKind::FloatLiteral;
    const bool right_float_literal =
        expr->rhs && expr->rhs->kind == ExprKind::FloatLiteral;
    if (is_overloadable_binary_operator_symbol(expr->op) &&
        left_float_literal != right_float_literal) {
        auto common_operand_target =
            [&](const std::vector<OperatorCandidate>& candidates,
                bool literal_is_right, const ExprPtr& non_literal) -> TypePtr {
            TypePtr target;
            for (const OperatorCandidate& candidate : candidates) {
                TypePtr current;
                if (candidate.is_member) {
                    if (!literal_is_right ||
                        candidate.method->param_types.size() != 1) {
                        continue;
                    }
                    if (operator_receiver_rank(non_literal,
                                               *candidate.method) == 0) {
                        continue;
                    }
                    current = candidate.method->param_types[0];
                } else {
                    if (candidate.function->param_types.size() != 2) {
                        continue;
                    }
                    const std::size_t other_index = literal_is_right ? 0 : 1;
                    if (conversion_rank(
                            non_literal,
                            candidate.function->param_types[other_index]) == 0) {
                        continue;
                    }
                    current = candidate.function->param_types[
                        literal_is_right ? 1 : 0];
                }
                if (!current) return nullptr;
                if (!target) {
                    target = current;
                } else if (!same_signature_type(target, current)) {
                    return nullptr;
                }
            }
            return target;
        };
        if (right_float_literal) {
            left = check_expr(expr->lhs);
            TypePtr hint;
            if (is_operator_operand_type(left)) {
                std::vector<ExprPtr> dummy_args(1);
                std::vector<OperatorCandidate> candidates;
                collect_operator_candidates(expr->lhs, expr->op, dummy_args,
                                            false, &candidates);
                hint = common_operand_target(candidates, true, expr->lhs);
            }
            right = check_expr(expr->rhs, hint);
        } else {
            right = check_expr(expr->rhs);
            TypePtr hint;
            if (is_operator_operand_type(right)) {
                auto dummy_left = std::make_shared<Expr>();
                std::vector<ExprPtr> args{expr->rhs};
                std::vector<OperatorCandidate> candidates;
                collect_operator_candidates(dummy_left, expr->op, args, false,
                                            &candidates);
                hint = common_operand_target(candidates, false, expr->rhs);
            }
            left = check_expr(expr->lhs, hint);
        }
    } else {
        left = check_expr(expr->lhs);
        right = check_expr(expr->rhs);
    }

    // RC-DEC-01: a binary operator on an incomplete value type needs its
    // layout/underlying representation (and member operators are unavailable
    // until the type is complete). Pointer operands are not affected: only
    // the pointee's completeness matters for pointer arithmetic, which the
    // pointer rules below check separately.
    if (has_incomplete_value_type(left) || has_incomplete_value_type(right)) {
        error("E_SEMA_INCOMPLETE_TYPE", expr->location,
              "operator '" + expr->op +
                  "' requires complete operand types");
        return makeScalar(TypeKind::Int);
    }

    if (expr->op == "&&" || expr->op == "||") {
        const bool left_null_zero = expr->lhs && expr->lhs->kind == ExprKind::NullLiteral &&
                                    expr->lhs->null_value;
        const bool right_null_zero = expr->rhs && expr->rhs->kind == ExprKind::NullLiteral &&
                                     expr->rhs->null_value;
        // RC-EXP-06 phase 2b: `&&`/`||` operands are bool contexts, so an
        // explicit operator bool is accepted (as in conditions).
        if (!is_bool(left) && !left_null_zero &&
            condition_bool_conversion(expr->lhs)) {
            left = expr->lhs->type;
        }
        if (!is_bool(right) && !right_null_zero &&
            condition_bool_conversion(expr->rhs)) {
            right = expr->rhs->type;
        }
        if ((!is_bool(left) && !left_null_zero) ||
            (!is_bool(right) && !right_null_zero)) {
            error("E_SEMA_LOGICAL_TYPE", expr->location,
                  "logical operators require bool operands");
        }
        if (left_null_zero) expr->lhs->type = makeScalar(TypeKind::Bool);
        if (right_null_zero) expr->rhs->type = makeScalar(TypeKind::Bool);
        return makeScalar(TypeKind::Bool);
    }

    // RC-EXP-06 phase 1: a class/struct operand tries user operator candidates
    // before the built-in rules. No candidate at all falls through to the
    // pre-existing built-in diagnostics, so scalar behavior is unchanged.
    if (is_overloadable_binary_operator_symbol(expr->op) &&
        (is_operator_operand_type(left) || is_operator_operand_type(right))) {
        const std::vector<ExprPtr> args{expr->rhs};
        OperatorCandidate chosen;
        TypePtr result;
        const OperatorResolve status = resolve_operator_overload(
            expr->lhs, args, expr->op, false, &chosen, &result, expr->location);
        if (status == OperatorResolve::Selected) {
            build_operator_call(expr, chosen, args, expr->op, result);
            return expr->type;
        }
        if (status == OperatorResolve::Error) return makeScalar(TypeKind::Int);

        // No user operator!= is declared: `a != b` is the logical negation of
        // the user operator== when one is available. A declared but unusable
        // user operator!= is an error above, never a silent fallback.
        if (expr->op == "!=") {
            const OperatorResolve equal_status = resolve_operator_overload(
                expr->lhs, args, "==", false, &chosen, &result, expr->location);
            if (equal_status == OperatorResolve::Selected) {
                auto equal = std::make_shared<Expr>();
                equal->kind = ExprKind::Binary;
                equal->location = expr->location;
                equal->op = "==";
                equal->lhs = expr->lhs;
                equal->rhs = expr->rhs;
                build_operator_call(equal, chosen, args, "==", result);
                auto negated = std::make_shared<Expr>();
                negated->kind = ExprKind::Unary;
                negated->location = expr->location;
                negated->op = "!";
                negated->lhs = equal;
                negated->type = check_unary(negated, nullptr);
                *expr = *negated;
                return expr->type;
            }
            if (equal_status == OperatorResolve::Error) {
                return makeScalar(TypeKind::Bool);
            }
        }
    }

    // RC-EXP-06 phase 2b: built-in operator operands use one user-defined
    // conversion when the other operand already has a numeric/bool/pointer
    // type. The class operand is rewritten into its conversion call (plus the
    // final standard conversion), then the ordinary built-in rules run.
    if (is_operator_operand_type(left)) {
        bool converted = false;
        if (!is_operator_operand_type(right) &&
            (is_numeric(right) || is_bool(right) || is_pointer(right))) {
            converted = apply_user_conversion(expr->lhs, right, false,
                                              expr->lhs->location);
            if (converted) left = expr->lhs->type;
        }
        if (!converted && apply_unique_numeric_conversion(expr->lhs)) {
            left = expr->lhs->type;
        }
    }
    if (is_operator_operand_type(right)) {
        bool converted = false;
        if (!is_operator_operand_type(left) &&
            (is_numeric(left) || is_bool(left) || is_pointer(left))) {
            converted = apply_user_conversion(expr->rhs, left, false,
                                              expr->rhs->location);
            if (converted) right = expr->rhs->type;
        }
        if (!converted && apply_unique_numeric_conversion(expr->rhs)) {
            right = expr->rhs->type;
        }
    }

    if (expr->op == "==" || expr->op == "!=") {
        if (expr->lhs && expr->lhs->kind == ExprKind::NullLiteral &&
            expr->lhs->null_value && is_bool(right)) {
            expr->lhs->type = makeScalar(TypeKind::Bool);
            left = expr->lhs->type;
        }
        if (expr->rhs && expr->rhs->kind == ExprKind::NullLiteral &&
            expr->rhs->null_value && is_bool(left)) {
            expr->rhs->type = makeScalar(TypeKind::Bool);
            right = expr->rhs->type;
        }
        // M5: an enum compares only with the same enum. Comparing with an
        // integer or a different enum requires an explicit cast to a common
        // integer (or to the same enum) type; the implicit enum-to-integer
        // degradation used by arithmetic does not apply to comparisons.
        if (is_enum(left) || is_enum(right)) {
            if (!(is_enum(left) && is_enum(right) && same_type(left, right))) {
                error("E_SEMA_COMPARE_TYPE", expr->location,
                      "enum comparisons require both operands to have the same "
                      "enum type; cast to an integer or the same enum explicitly");
            }
            return makeScalar(TypeKind::Bool);
        }
        if (is_numeric(left) && is_numeric(right)) {
            common_type(left, right);
            return makeScalar(TypeKind::Bool);
        }
        if (is_bool(left) && is_bool(right)) {
            return makeScalar(TypeKind::Bool);
        }
        const bool left_nullptr = expr->lhs && expr->lhs->kind == ExprKind::NullLiteral &&
                                  !expr->lhs->null_value;
        const bool right_nullptr = expr->rhs && expr->rhs->kind == ExprKind::NullLiteral &&
                                   !expr->rhs->null_value;
        // RC-TYP-02: pointer equality operands that are plain arrays decay to
        // element pointers before the object-pointer compatibility rules.
        TypePtr left_cmp = decay_array_type(left);
        TypePtr right_cmp = decay_array_type(right);
        if ((left_nullptr && is_pointer(right_cmp)) ||
            (right_nullptr && is_pointer(left_cmp))) {
            return makeScalar(TypeKind::Bool);
        }
        if (is_pointer(left_cmp) && is_pointer(right_cmp)) {
            if (pointer_equality_compatible(left_cmp, right_cmp)) {
                return makeScalar(TypeKind::Bool);
            }
            error("E_SEMA_COMPARE_TYPE", expr->location,
                  "pointer operands are not comparable; == / != require "
                  "compatible object pointer types, nullptr, or the same "
                  "function pointer type");
            return makeScalar(TypeKind::Bool);
        }
        error("E_SEMA_COMPARE_TYPE", expr->location,
              "operands are not comparable");
        return makeScalar(TypeKind::Bool);
    }

    if (expr->op == "<" || expr->op == "<=" || expr->op == ">" || expr->op == ">=") {
        // M5: relational enum comparisons follow the same rule as equality:
        // only the same enum type, and never an implicit enum/integer mix.
        if (is_enum(left) || is_enum(right)) {
            if (!(is_enum(left) && is_enum(right) && same_type(left, right))) {
                error("E_SEMA_RELATIONAL_TYPE", expr->location,
                      "enum relational comparisons require both operands to have "
                      "the same enum type; cast to an integer or the same enum "
                      "explicitly");
            }
            return makeScalar(TypeKind::Bool);
        }
        // RC-TYP-02 / RC-EXP-04: plain array operands decay to element
        // pointers before the pointer ordering rules. Pointer ordering is
        // defined for compatible object pointer types only (the same
        // compatibility as ==/!=); function pointers, void* arithmetic and
        // mixed pointer/non-pointer orderings stay rejected.
        TypePtr left_order = decay_array_type(left);
        TypePtr right_order = decay_array_type(right);
        if (is_pointer(left_order) || is_pointer(right_order)) {
            if (is_pointer(left_order) && is_pointer(right_order) &&
                pointer_ordering_compatible(left_order, right_order)) {
                return makeScalar(TypeKind::Bool);
            }
            error("E_SEMA_RELATIONAL_TYPE", expr->location,
                  "relational comparison requires compatible object pointer "
                  "operands; function pointers and incompatible pointer types "
                  "are rejected");
            return makeScalar(TypeKind::Bool);
        }
        if (!is_numeric(left) || !is_numeric(right)) {
            error("E_SEMA_RELATIONAL_TYPE", expr->location,
                  "relational operators require numeric operands");
        } else {
            common_type(left, right);
        }
        return makeScalar(TypeKind::Bool);
    }

    if (expr->op == "<<" || expr->op == ">>" || expr->op == "%" ||
        expr->op == "&" || expr->op == "|" || expr->op == "^") {
        if (!is_integer(left) || !is_integer(right)) {
            error("E_SEMA_BITWISE_TYPE", expr->location,
                  "integer operator requires integer operands");
            return makeScalar(TypeKind::Int);
        }
        TypePtr result = common_type(left, right);
        if (expr->op == "%") check_constant_division(expr, result);
        return result;
    }

    if (expr->op == "+" || expr->op == "-" || expr->op == "*" || expr->op == "/") {
        // RC-TYP-02 / RC-EXP-04: built-in object pointer arithmetic. Plain
        // arrays decay to element pointers first. The pointee must be a
        // complete, sized object type; void*, function pointers, incomplete
        // pointees and non-integral offsets fall through to the ordinary
        // numeric diagnostic below (E_SEMA_ARITHMETIC_TYPE). The result of
        // p +/- n is the same pointer type (const pointee preserved), and
        // p1 - p2 is a signed long element difference of similar pointers.
        TypePtr left_arith = decay_array_type(left);
        TypePtr right_arith = decay_array_type(right);
        const bool left_pointer = is_pointer(left_arith);
        const bool right_pointer = is_pointer(right_arith);
        if ((expr->op == "+" || expr->op == "-") &&
            (left_pointer || right_pointer)) {
            if (expr->op == "+" && left_pointer && !right_pointer &&
                is_integer(right_arith) &&
                pointer_arithmetic_allowed(left_arith)) {
                return makePointer(left_arith->element);
            }
            if (expr->op == "+" && right_pointer && !left_pointer &&
                is_integer(left_arith) &&
                pointer_arithmetic_allowed(right_arith)) {
                return makePointer(right_arith->element);
            }
            if (expr->op == "-" && left_pointer && !right_pointer &&
                is_integer(right_arith) &&
                pointer_arithmetic_allowed(left_arith)) {
                return makePointer(left_arith->element);
            }
            if (expr->op == "-" && left_pointer && right_pointer &&
                pointer_difference_compatible(left_arith, right_arith)) {
                return makeScalar(TypeKind::Long);
            }
            // Not a valid pointer arithmetic shape. Class operands that have
            // already been rewritten by the operator/conversion pass do not
            // reach here; everything else keeps the existing diagnostic.
        }
        if (!is_numeric(left) || !is_numeric(right)) {
            error("E_SEMA_ARITHMETIC_TYPE", expr->location,
                  "arithmetic operator requires numeric operands");
            return makeScalar(TypeKind::Int);
        }
        TypePtr result = common_type(left, right);
        if (expr->op == "/" && is_integer(result)) check_constant_division(expr, result);
        return result;
    }

    error("E_SEMA_BINARY_OPERATOR", expr->location,
          "unsupported binary operator '" + expr->op + "'");
    return makeScalar(TypeKind::Int);
}

TypePtr Checker::check_assignment(const ExprPtr& expr) {
    TypePtr target = check_expr(expr->lhs);
    if (!is_lvalue(expr->lhs)) {
        error("E_SEMA_ASSIGN_LVALUE", expr->location,
              "assignment target must be an lvalue");
    }
    const bool const_target = is_const_lvalue(expr->lhs);
    if (const_target) {
        error("E_SEMA_ASSIGN_CONST", expr->location,
              "cannot assign to a const object");
    }
    // RC-DEC-01: writing an object requires its layout. A pointer/reference
    // dereference of a forward-declared type forms an lvalue, but assigning to
    // it (or from it by value) needs the complete type.
    if (has_incomplete_value_type(target)) {
        error("E_SEMA_INCOMPLETE_TYPE", expr->location,
              "assignment target has an incomplete type " +
                  type_name(target));
        check_expr(expr->rhs);
        return target;
    }
    // RC-EXP-06 phase 1: `a += b` (and the other compound assignments) uses a
    // user operator+= when a class/struct operand is involved. The right
    // operand is checked once here (without a target, exactly like the
    // built-in compound path below); no candidate falls through to the
    // existing built-in compound checks.
    if (!const_target && expr->op != "=" &&
        is_compound_assignment_operator_symbol(expr->op)) {
        TypePtr rhs_type = check_expr(expr->rhs);
        if (is_operator_operand_type(target) ||
            is_operator_operand_type(rhs_type)) {
            const std::vector<ExprPtr> args{expr->rhs};
            OperatorCandidate chosen;
            TypePtr result;
            const OperatorResolve status = resolve_operator_overload(
                expr->lhs, args, expr->op, false, &chosen, &result,
                expr->location);
            if (status == OperatorResolve::Selected) {
                build_operator_call(expr, chosen, args, expr->op, result);
                return expr->type;
            }
            if (status == OperatorResolve::Error) return target;
        }
    }
    // M1D-B2b: same-type class assignment. A user-declared copy assignment
    // operator (C& / const C& parameter) is selected for lvalue sources; a
    // user move assignment operator (C&& / const C&& parameter) for rvalue
    // sources. With no usable user operator the default memberwise copy/move
    // assignment is used. The source may be const; class-array elements are
    // ordinary lvalues here. A class rvalue is a valid source and its
    // temporary is materialized by the interpreter/lowering and destroyed at
    // its defined scope end.
    if (target && target->kind == TypeKind::Class) {
        if (expr->op != "=") {
            error("E_SEMA_COMPOUND_TYPE", expr->location,
                  "compound assignment requires a numeric target");
            return target;
        }
        TypePtr source = check_expr(expr->rhs, target);
        // RC-EXP-06 phase 2b: assignment is a copy-initialization context. A
        // non-explicit user-defined conversion may produce the target class
        // value (conversion function or converting constructor temporary).
        if ((!source || source->kind != TypeKind::Class ||
             source->name != target->name) &&
            !can_standard_implicit(expr->rhs, target)) {
            if (apply_user_conversion(expr->rhs, target, false,
                                      expr->rhs->location)) {
                source = expr->rhs->type;
            }
        }
        if (!source || source->kind != TypeKind::Class ||
            source->name != target->name) {
            if (source && source->kind == TypeKind::Class) {
                error("E_SEMA_CLASS_ASSIGN", expr->location,
                      "class assignment requires the same class type "
                      "(different-type/slicing copy is not supported)");
            } else {
                error("E_SEMA_ASSIGN_TYPE", expr->location,
                      "cannot assign " + type_name(source) + " to " +
                          type_name(target));
            }
            return target;
        }
        auto class_it = classes_.find(target->name);
        const bool have_class =
            class_it != classes_.end() && class_it->second.decl;
        FunctionDeclPtr selected;
        bool source_const = false;
        bool source_rvalue = false;
        bool moving = false;
        if (have_class) {
            if (!choose_class_assignment(class_it->second, expr->rhs,
                                         target->name, expr->location,
                                         &selected, &source_const,
                                         &source_rvalue, &moving)) {
                return target;
            }
        }
        expr->class_assign_op = selected;
        expr->class_assign_source_const = source_const;
        expr->class_assign_rvalue = source_rvalue;
        expr->class_assign_moving = moving;
        // A selected user operator owns its body and may freely skip fields.
        // Only the default memberwise forms keep the structural checks: a
        // const field (directly or nested) is not assignable, and the default
        // copy assignment keeps rejecting reference fields (the default move
        // assignment copies reference bindings instead).
        if (!selected && have_class) {
            const std::vector<Field>& fields =
                class_it->second.decl->all_fields.empty()
                    ? class_it->second.decl->fields
                    : class_it->second.decl->all_fields;
            bool has_const_field = false;
            bool has_reference_field = false;
            for (const Field& field : fields) {
                if (field.is_const ||
                    (field.type && field.type->is_const) ||
                    (field.type && type_has_const_field(field.type))) {
                    has_const_field = true;
                }
                if (field.type && type_has_reference_field(field.type)) {
                    has_reference_field = true;
                }
            }
            if (has_const_field) {
                error("E_SEMA_ASSIGN_CONST", expr->location,
                      "cannot assign to a class with const fields");
            } else if (!moving && has_reference_field) {
                error("E_SEMA_CLASS_ASSIGN", expr->location,
                      "cannot assign to a class with reference fields");
            }
        }
        return target;
    }
    // M7: a whole-struct assignment writes every field, so a struct with a
    // const field (directly, nested, or in an array field) is not assignable
    // even when the target object itself is not const. Copying *from* such a
    // struct remains valid. Unwrap nominal aliases; class assignment keeps
    // its own M1 rule below.
    TypePtr aggregate = target;
    int nominal_guard = 0;
    while (aggregate && aggregate->kind == TypeKind::Nominal &&
           ++nominal_guard <= 64) {
        aggregate = aggregate->element;
    }
    if (!const_target && aggregate && aggregate->kind == TypeKind::Struct &&
        type_has_const_field(aggregate)) {
        error("E_SEMA_ASSIGN_CONST", expr->location,
              "cannot assign to a struct with const fields");
    }
    if (contains_class_value(target)) {
        error("E_SEMA_CLASS_ASSIGN", expr->location,
              "class arrays cannot be assigned as a whole");
        return target;
    }
    if (target->kind == TypeKind::Array) {
        error("E_SEMA_ASSIGN_ARRAY", expr->location,
              "arrays are not assignable");
    }
    if (target->kind == TypeKind::Function && expr->lhs &&
        expr->lhs->kind != ExprKind::Name && expr->lhs->kind != ExprKind::Member) {
        error("E_SEMA_ASSIGN_FUNCTION", expr->location,
              "cannot assign through a function pointer; assign to a function-value object instead");
    }

    TypePtr source = check_expr(expr->rhs, expr->op == "=" ? target : nullptr);
    if (has_incomplete_value_type(source)) {
        error("E_SEMA_INCOMPLETE_TYPE", expr->rhs ? expr->rhs->location
                                                  : expr->location,
              "assignment source has an incomplete type " +
                  type_name(source));
        return target;
    }
    // RC-EXP-06 phase 2b: a conversion function/constructor may turn a class
    // or struct value into the assignment target before the store.
    if (expr->op == "=" && !can_standard_implicit(expr->rhs, target)) {
        if (apply_user_conversion(expr->rhs, target, false,
                                  expr->rhs->location)) {
            source = expr->rhs->type;
        }
    }
    // RC-EXP-06 phase 2b: a numeric compound assignment converts a class
    // right operand (for example `x += c` where C converts to int) through
    // one user-defined conversion.
    if (expr->op != "=" && contains_class_value(source) &&
        is_numeric(target) && !is_enum(target) &&
        !can_standard_implicit(expr->rhs, target)) {
        if (apply_user_conversion(expr->rhs, target, false,
                                  expr->rhs->location)) {
            source = expr->rhs->type;
        }
    }
    // RC-EXP-04: pointer compound assignment (`p += n` / `p -= n`) uses an
    // integral offset. A class right operand may supply it through its unique
    // numeric conversion function, mirroring the built-in numeric path.
    if (expr->op != "=" && contains_class_value(source) && is_pointer(target)) {
        if (apply_unique_numeric_conversion(expr->rhs)) {
            source = expr->rhs->type;
        }
    }
    // RC-TYP-02: a class array assigned to a pointer target decays to a class
    // pointer before the ordinary pointer conversion check. Any other
    // class-object value (including a whole class-array assignment target)
    // stays rejected.
    const bool array_decay_to_pointer =
        source && source->kind == TypeKind::Array && is_pointer(target);
    if (contains_class_value(source) && !array_decay_to_pointer) {
        error("E_SEMA_CLASS_ASSIGN", expr->location,
              "class objects cannot be assigned to a non-class target");
        return target;
    }
    if (expr->op == "=") {
        if (!can_implicit(expr->rhs, target)) {
            error("E_SEMA_ASSIGN_TYPE", expr->location,
                  "cannot assign " + type_name(source) + " to " +
                      type_name(target));
        }
        // M1D-B2b: a whole-struct assignment with class fields recursively
        // selects the class fields' user (or implicit) copy/move assignment.
        if (aggregate && aggregate->kind == TypeKind::Struct &&
            type_contains_class_field(aggregate)) {
            const bool lvalue = is_lvalue(expr->rhs);
            const bool source_rvalue = !lvalue;
            const bool source_const =
                lvalue ? is_const_lvalue(expr->rhs)
                       : (expr->rhs->type && expr->rhs->type->is_const);
            expr->rhs->value_copy_source_checked = true;
            expr->rhs->value_copy_source_const = source_const;
            expr->rhs->value_copy_source_rvalue = source_rvalue;
            check_struct_value_assign(
                aggregate, source_const, source_rvalue,
                source_rvalue && !source_const, expr->location,
                "assignment to struct '" + aggregate->name + "'");
        }
    } else {
        const bool rhs_null_zero =
            expr->rhs && expr->rhs->kind == ExprKind::NullLiteral &&
            expr->rhs->null_value;
        // M6: `e op= v` is equivalent to `e = e op v`; the arithmetic result is
        // an integer, so writing it back to an enum requires an explicit
        // integer-to-enum conversion. Reject compound assignment on enum
        // targets instead of silently promoting the operation.
        // M12: also check the target conversion of the binary result, not just
        // the right operand: a narrowing result (for example char += int) must
        // be rejected exactly as the equivalent explicit assignment would be.
        if (is_pointer(target)) {
            // RC-EXP-04: `p += n` / `p -= n` with an integral offset. The
            // pointee must be a complete sized object type; void* and function
            // pointers stay rejected. Other compound operators have no pointer
            // meaning.
            if (expr->op != "+=" && expr->op != "-=") {
                error("E_SEMA_COMPOUND_TYPE", expr->location,
                      "pointer compound assignment supports only += and -=");
            } else if (!pointer_arithmetic_allowed(target)) {
                error("E_SEMA_COMPOUND_TYPE", expr->location,
                      "pointer compound assignment requires a complete object "
                      "pointee type; void* and function pointers do not support "
                      "pointer arithmetic");
            } else if (!rhs_null_zero && !is_integer(source)) {
                error("E_SEMA_COMPOUND_TYPE", expr->location,
                      "pointer compound assignment requires an integral offset");
            }
        } else if (!is_numeric(target) || is_enum(target)) {
            error("E_SEMA_COMPOUND_TYPE", expr->location,
                  is_enum(target)
                      ? "compound assignment requires a numeric target; enum "
                        "values must be updated through an explicit cast"
                      : "compound assignment requires a numeric target");
        } else if (!rhs_null_zero && !is_numeric(source)) {
            error("E_SEMA_COMPOUND_TYPE", expr->location,
                  "compound assignment right operand has incompatible type");
        } else if (!rhs_null_zero) {
            TypePtr common = common_type(target, source);
            if (!common) {
                error("E_SEMA_COMPOUND_TYPE", expr->location,
                      "compound assignment right operand has incompatible type");
            } else if (!can_implicit_numeric(common, target)) {
                error("E_SEMA_COMPOUND_TYPE", expr->location,
                      "compound assignment result " + type_name(common) +
                          " narrows to " + type_name(target) +
                          "; use an explicit conversion");
            }
        }
    }
    return target;
}

TypePtr Checker::check_cast(const ExprPtr& expr) {
    if (contains_auto(expr->target_type)) {
        error("E_SEMA_AUTO_SCOPE", expr->location,
              "auto is not allowed in a cast target");
        return check_expr(expr->lhs);
    }
    TypePtr to = resolve_type(expr->target_type, true);
    expr->target_type = to;
    if (is_reference(to)) {
        error("E_SEMA_REFERENCE_TYPE", expr->location,
              "casts to reference types are not allowed");
        return check_expr(expr->lhs);
    }
    // The cast target is an explicit function-value/pointer target for its
    // direct operand.
    TypePtr from = check_expr(expr->lhs, to);
    const bool null_zero_to_pointer =
        is_pointer(to) && expr->lhs && expr->lhs->kind == ExprKind::NullLiteral &&
        expr->lhs->null_value;
    bool user_converted = false;
    if ((!can_explicit_cast(from, to) || null_zero_to_pointer) &&
        !is_reference(to) && expr->lhs) {
        // RC-EXP-06 phase 2b: explicit casts allow explicit conversion
        // functions and explicit converting constructors. The operand is
        // rewritten into the selected conversion (plus the final standard
        // conversion); the cast node then converts the already-target-typed
        // value, which is an identity cast and is collapsed below.
        if (apply_user_conversion(expr->lhs, to, true,
                                  expr->lhs->location)) {
            from = expr->lhs->type;
            user_converted = true;
        }
    }
    const bool identity_after_user_conversion =
        user_converted && from && to && same_type(strip_reference(from), to);
    if ((!can_explicit_cast(from, to) && !identity_after_user_conversion) ||
        null_zero_to_pointer) {
        error("E_SEMA_CAST", expr->location,
              "cannot cast " + type_name(from) + " to " + type_name(to));
    }
    // M9: the target of an explicit cast is still the unique target of a
    // directly written float literal, so `(float)1e100` and `(float)1e-100`
    // are compile errors even though the cast itself is explicit.
    if (to && to->kind == TypeKind::Float) {
        double literal = 0.0;
        if (const_literal_float_value(expr->lhs, literal) &&
            !float_literal_fits_target(literal, to)) {
            error("E_SEMA_CAST", expr->location,
                  "floating literal is out of range for float");
        }
    }
    // M10: a float-to-integer cast whose operand is a known floating constant
    // must fit the target integer type (signed or unsigned). Out-of-range and
    // non-finite constants are compile-time errors; the same check runs at
    // runtime for non-constant values.
    if (is_floating(from) && is_integer(to)) {
        double constant = 0.0;
        if (const_float_value(expr->lhs, constant) &&
            !float_fits_integer_target(constant, to)) {
            error("E_SEMA_INTEGER_RANGE", expr->location,
                  "floating constant is out of range for " + type_name(to));
        }
    }
    if (user_converted && expr->lhs && from && to &&
        same_type(strip_reference(from), to)) {
        // The selected user-defined conversion already produced the cast
        // target. Drop the identity cast node so every lowering path sees the
        // conversion expression itself (aggregate-to-same-aggregate casts have
        // no representation).
        ExprPtr inner = expr->lhs;
        *expr = *inner;
    }
    return to;
}

TypePtr Checker::check_sizeof(const ExprPtr& expr) {
    if (expr->target_type) {
        if (contains_auto(expr->target_type)) {
            error("E_SEMA_AUTO_SCOPE", expr->location,
                  "auto is not allowed in sizeof");
            return makeScalar(TypeKind::Long, true);
        }
        TypePtr type = resolve_type(expr->target_type, true);
        expr->target_type = type;
        if (type->kind == TypeKind::Void) {
            error("E_SEMA_SIZEOF_VOID", expr->location,
                  "sizeof(void) is not valid");
        } else if (type->kind == TypeKind::Function) {
            error("E_SEMA_SIZEOF_FUNCTION", expr->location,
                  "sizeof of a function value type is not valid (sizeof a function pointer is 8)");
        }
        size_of(type);
        return makeScalar(TypeKind::Long, true);
    }

    TypePtr type = check_expr(expr->lhs);
    if (type->kind == TypeKind::Void) {
        error("E_SEMA_SIZEOF_VOID", expr->location,
              "sizeof(void) is not valid");
    } else if (type->kind == TypeKind::Function) {
        error("E_SEMA_SIZEOF_FUNCTION", expr->location,
              "sizeof of a function value is not valid (sizeof a function pointer is 8)");
    }
    size_of(type);
    return makeScalar(TypeKind::Long, true);
}

// RC-TYP-10: countof for the currently implemented fixed forms. The operand is
// a type (target_type) or an expression (lhs) and is never expanded/evaluated:
// arrays answer their outermost fixed element count (a nominal over a fixed
// array answers the underlying array's count), and every other complete
// scalar/struct/class/pointer/reference/enum value answers 1. The result is an
// unsigned long compile-time constant, stored in the node for const_int_value
// and the interpreter.
TypePtr Checker::check_countof(const ExprPtr& expr) {
    TypePtr result = makeScalar(TypeKind::Long, true);
    TypePtr type;
    if (expr->target_type) {
        if (contains_auto(expr->target_type)) {
            error("E_SEMA_AUTO_SCOPE", expr->location,
                  "auto is not allowed in countof");
        } else {
            type = resolve_type(expr->target_type, true);
            expr->target_type = type;
        }
    } else {
        type = check_expr(expr->lhs);
    }
    std::int64_t count = 0;
    bool resolved = false;
    if (!type) {
        // Resolve/check already reported the failure.
    } else if (type->kind == TypeKind::Void) {
        error("E_SEMA_COUNTOF_VOID", expr->location,
              "countof(void) is not valid");
    } else if (type->kind == TypeKind::Function) {
        error("E_SEMA_COUNTOF_FUNCTION", expr->location,
              "countof of a function value is not valid (a function pointer counts as 1)");
    } else if (type->kind == TypeKind::Null || type->kind == TypeKind::Auto ||
               type->kind == TypeKind::Named) {
        error("E_SEMA_COUNTOF_TYPE", expr->location,
              "countof operand type " + type_name(type) + " has no count");
    } else {
        // size_of() validates completeness and reports the existing
        // incomplete-type diagnostics for structs/classes/enums/nominals and
        // unknown array lengths.
        (void)size_of(type);
        TypePtr array = type->kind == TypeKind::Array ? type : nominal_array_base(type);
        if (array) {
            if (array->array_size >= 0) {
                count = array->array_size;
                resolved = true;
            }
        } else {
            count = 1;
            resolved = true;
        }
    }
    expr->int_value = resolved ? count : 0;
    expr->type = result;
    return result;
}

// RC-TYP-10: alignof(type|expr), a compile-time unsigned long constant. The
// alignment follows the same source-visible layout convention as sizeof:
// natural scalar alignment, pointers/references 8, arrays by element,
// struct/class by their largest member (empty = 1, EBO/inheritance as laid out
// by the checker), enum/type by their underlying type. void, function values
// and incomplete (including forward-declared) types are rejected.
TypePtr Checker::check_alignof(const ExprPtr& expr) {
    TypePtr result = makeScalar(TypeKind::Long, true);
    TypePtr type;
    if (expr->target_type) {
        if (contains_auto(expr->target_type)) {
            error("E_SEMA_AUTO_SCOPE", expr->location,
                  "auto is not allowed in alignof");
        } else {
            type = resolve_type(expr->target_type, true);
            expr->target_type = type;
        }
    } else {
        type = check_expr(expr->lhs);
    }
    std::int64_t alignment = 1;
    if (!type) {
        // Resolve/check already reported the failure.
    } else if (type->kind == TypeKind::Void) {
        error("E_SEMA_ALIGNOF_VOID", expr->location,
              "alignof(void) is not valid");
    } else if (type->kind == TypeKind::Function) {
        error("E_SEMA_ALIGNOF_FUNCTION", expr->location,
              "alignof of a function value is not valid (a function pointer aligns to 8)");
    } else if (type->kind == TypeKind::Null || type->kind == TypeKind::Auto ||
               type->kind == TypeKind::Named) {
        error("E_SEMA_ALIGNOF_TYPE", expr->location,
              "alignof operand type " + type_name(type) + " has no alignment");
    } else {
        // Validate completeness with the same diagnostics sizeof uses, then
        // read the checker's source-visible alignment.
        (void)size_of(type);
        alignment = align_of(type);
        if (alignment < 1) alignment = 1;
    }
    expr->int_value = alignment;
    expr->type = result;
    return result;
}

TypePtr Checker::check_incdec(const ExprPtr& expr) {
    TypePtr type = check_expr(expr->lhs);
    if (!is_lvalue(expr->lhs)) {
        error("E_SEMA_INCDEC_LVALUE", expr->location,
              "increment/decrement requires an lvalue");
    }
    if (is_const_lvalue(expr->lhs)) {
        error("E_SEMA_INCDEC_CONST", expr->location,
              "cannot modify a const object");
    }
    // RC-EXP-06 phase 1: prefix/postfix ++ and -- may be overloaded. The
    // postfix spelling supplies the checked dummy `int` argument; it is
    // appended here so the shared candidate set and the rewritten call use
    // the same argument list.
    if (is_operator_operand_type(type)) {
        const bool postfix = !expr->prefix;
        std::vector<ExprPtr> args;
        if (postfix) {
            auto dummy = std::make_shared<Expr>();
            dummy->kind = ExprKind::IntLiteral;
            dummy->location = expr->location;
            dummy->int_value = 0;
            dummy->type = makeScalar(TypeKind::Int);
            args.push_back(dummy);
        }
        OperatorCandidate chosen;
        TypePtr result;
        const OperatorResolve status = resolve_operator_overload(
            expr->lhs, args, expr->op, postfix, &chosen, &result,
            expr->location);
        if (status == OperatorResolve::Selected) {
            build_operator_call(expr, chosen, args, expr->op, result);
            return expr->type;
        }
        if (status == OperatorResolve::Error) return type;
    }
    // RC-EXP-04: ++/-- on an object pointer lvalue moves by one element
    // (physical pointee size). void*, function pointers and incomplete
    // pointees stay rejected.
    if (is_pointer(type)) {
        if (!pointer_arithmetic_allowed(type)) {
            error("E_SEMA_INCDEC_TYPE", expr->location,
                  "increment/decrement of a pointer requires a complete object "
                  "pointee type; void* and function pointers do not support "
                  "pointer arithmetic");
        }
        return type;
    }
    // M6: ++/-- on an enum would compute an integer and write it back to the
    // enum without the explicit integer-to-enum conversion the language
    // requires. Enums are numeric for arithmetic but not for modification.
    if (!is_numeric(type) || is_enum(type)) {
        error("E_SEMA_INCDEC_TYPE", expr->location,
              is_enum(type)
                  ? "increment/decrement requires a numeric operand; enum "
                    "values must be updated through an explicit cast"
                  : "increment/decrement requires a numeric operand");
    }
    return type;
}

TypePtr Checker::check_new(const ExprPtr& expr) {
    const SourceLocation& location = expr->location;
    TypePtr target = resolve_type(expr->target_type, true);
    expr->target_type = target;
    if (!target) {
        error("E_SEMA_NEW_TYPE", location, "new has no target type");
        return makePointer(makeScalar(TypeKind::Int));
    }
    // Class targets keep the M1D-B2a object-construction surface. M1D-B2b adds
    // `new C[n]`: the count is an integral runtime expression, every element is
    // default-constructed (no constructor argument list), the class must be
    // complete, non-const, non-abstract and default-constructible, and the
    // result is a pointer to one element of the physical class record.
    if (target->kind == TypeKind::Class) {
        if (expr->is_array_new) {
            if (target->is_const) {
                error("E_SEMA_NEW_TYPE", location,
                      "new of a const class type is not supported; new returns a "
                      "non-const class pointer");
                return makePointer(makeClassType(target->name));
            }
            if (!expr->array_count) {
                error("E_SEMA_ARRAY_SIZE", location,
                      "new[] requires an element count expression");
            } else {
                TypePtr count = check_expr(expr->array_count);
                if (!is_integer(count) || is_bool(count)) {
                    error("E_SEMA_ARRAY_SIZE", expr->array_count->location,
                          "new[] element count must have an integer type, got " +
                              type_name(count));
                }
            }
            if (!expr->args.empty()) {
                error("E_SEMA_NEW_TYPE", location,
                      "new " + type_name(target) +
                          "[n] does not take constructor arguments");
            }
            auto class_it = classes_.find(target->name);
            if (class_it == classes_.end() || !class_it->second.checked) {
                error("E_SEMA_INCOMPLETE_TYPE", location,
                      "class '" + target->name + "' is incomplete");
                return makePointer(makeClassType(target->name));
            }
            // `new C[n]` default-constructs every element; a constructor that
            // is only callable with default arguments is not a default
            // constructor for class arrays (same rule as local/global class
            // arrays and the physical D17 lowering).
            if (!class_default_constructible(class_it->second)) {
                error("E_SEMA_CLASS_DEFAULT_CTOR", location,
                      "class '" + target->name +
                          "' has no usable default constructor for array "
                          "elements");
                return makePointer(makeClassType(target->name));
            }
            FunctionDeclPtr selected;
            if (!check_class_construction(class_it->second, location, {},
                                          {}, target->name, false,
                                          &selected)) {
                return makePointer(makeClassType(target->name));
            }
            expr->callee = selected;
            return makePointer(makeClassType(target->name));
        }
        if (target->is_const) {
            error("E_SEMA_NEW_TYPE", location,
                  "new of a const class type is not supported; new returns a "
                  "non-const class pointer");
            return makePointer(makeClassType(target->name));
        }
        auto class_it = classes_.find(target->name);
        if (class_it == classes_.end() || !class_it->second.checked) {
            error("E_SEMA_INCOMPLETE_TYPE", location,
                  "class '" + target->name + "' is incomplete");
            return makePointer(makeClassType(target->name));
        }
        // M1D-B2b move construction: a single same-type non-const class
        // rvalue argument to `new C(...)` uses the implicit memberwise move
        // when the class declares no user move constructor. This mirrors the
        // copy-initialization/parameter/return rule: user move constructor
        // first, then default move; a const rvalue stays on the copy path.
        if (expr->args.size() == 1 && expr->args[0] &&
            (expr->arg_present.empty() || expr->arg_present[0] != 0) &&
            !class_has_user_move_constructor(class_it->second)) {
            TypePtr arg_type = check_expr(expr->args[0]);
            TypePtr arg_value = strip_reference(arg_type);
            if (arg_value && arg_value->kind == TypeKind::Class &&
                arg_value->name == target->name && !arg_value->is_const &&
                !is_lvalue(expr->args[0])) {
                if (class_it->second.decl->is_abstract) {
                    error("E_SEMA_ABSTRACT_CLASS", location,
                          "cannot instantiate abstract class '" + target->name +
                              "'");
                    return makePointer(makeClassType(target->name));
                }
                if (class_it->second.decl->has_base) {
                    if (!base_destructors_accessible_from_derived(
                            class_it->second)) {
                        error("E_SEMA_ACCESS", location,
                              "a base destructor of class '" + target->name +
                                  "' is not accessible from the derived class");
                        return makePointer(makeClassType(target->name));
                    }
                    if (class_it->second.decl->dtor &&
                        !access_allowed(class_it->second.decl->dtor->access,
                                        class_it->second.decl->name)) {
                        error("E_SEMA_ACCESS", location,
                              "destructor of class '" + target->name +
                                  "' is not accessible here");
                        return makePointer(makeClassType(target->name));
                    }
                } else if (class_it->second.has_dtor &&
                           !access_allowed(class_it->second.dtor.access,
                                           class_it->second.decl->name)) {
                    error("E_SEMA_ACCESS", location,
                          "destructor of class '" + target->name +
                              "' is not accessible here");
                    return makePointer(makeClassType(target->name));
                }
                if (!implicit_field_move_constructible(class_it->second,
                                                       false)) {
                    error("E_SEMA_CLASS_INIT", location,
                          "implicit move of class '" + target->name +
                              "' cannot move a class field: no usable move "
                              "constructor for this source");
                    return makePointer(makeClassType(target->name));
                }
                expr->new_move_init = true;
                expr->callee.reset();
                return makePointer(makeClassType(target->name));
            }
        }
        FunctionDeclPtr selected;
        // `new C()` and `new C` both request default construction; only
        // arguments written between the parentheses count as explicit
        // constructor arguments.
        const bool has_ctor_init = !expr->args.empty();
        if (!check_class_construction(class_it->second, location, expr->args,
                                      expr->arg_present, target->name,
                                      has_ctor_init, &selected)) {
            return makePointer(makeClassType(target->name));
        }
        expr->callee = selected;
        return makePointer(makeClassType(target->name));
    }

    // M1D-B2b: non-class new. void and reference targets are rejected; an
    // array object is only spelled through the bracketed form below.
    if (target->kind == TypeKind::Void) {
        error("E_SEMA_NEW_TYPE", location, "new of void is not supported");
        return makePointer(makeScalar(TypeKind::Int));
    }
    if (target->kind == TypeKind::Reference) {
        error("E_SEMA_NEW_TYPE", location,
              "new of a reference type is not supported; new returns a "
              "pointer to the allocated object");
        return makePointer(makeScalar(TypeKind::Int));
    }
    if (target->kind == TypeKind::Function) {
        error("E_SEMA_NEW_TYPE", location,
              "new of a function type is not supported");
        return makePointer(makeScalar(TypeKind::Int));
    }
    if (target->kind == TypeKind::Array ||
        (target->kind == TypeKind::Nominal &&
         nominal_array_base(target) != nullptr)) {
        error("E_SEMA_NEW_TYPE", location,
              "new of an array object type is not supported; use new T[n]");
        return makePointer(target);
    }
    if (target->is_const) {
        error("E_SEMA_NEW_TYPE", location,
              "new of a const type is not supported; new returns a non-const "
              "object pointer");
        return makePointer(target);
    }
    if (expr->is_array_new) {
        if (!expr->array_count) {
            error("E_SEMA_ARRAY_SIZE", location,
                  "new[] requires an element count expression");
        } else {
            TypePtr count = check_expr(expr->array_count);
            if (!is_integer(count) || is_bool(count)) {
                error("E_SEMA_ARRAY_SIZE", expr->array_count->location,
                      "new[] element count must have an integer type, got " +
                          type_name(count));
            }
        }
    } else if (!expr->args.empty()) {
        error("E_SEMA_NEW_TYPE", location,
              "new of a non-class type does not take constructor arguments");
    }
    // M1D-B2b: `new S` / `new S[n]` default-constructs the struct (and every
    // array element), so each contained class field needs an accessible
    // default constructor.
    if (target->kind == TypeKind::Struct &&
        type_contains_class_field(target)) {
        check_default_construction(target, location,
                                   "heap object of struct type '" +
                                       target->name + "'");
    }
    return makePointer(target);
}

TypePtr Checker::check_delete(const ExprPtr& expr) {
    const SourceLocation& location = expr->location;
    if (!expr->lhs) {
        error("E_SEMA_DELETE_TYPE", location, "delete requires a pointer operand");
        return makeScalar(TypeKind::Void);
    }
    if (expr->lhs->kind == ExprKind::NullLiteral && !expr->lhs->null_value) {
        // `delete nullptr` is a statically null delete; lowering turns it into
        // a no-op. Checking the operand keeps the expression's type explicit.
        expr->lhs->type = makeNullType();
        return makeScalar(TypeKind::Void);
    }
    TypePtr operand = check_expr(expr->lhs);
    if (!is_pointer(operand) || !operand->element) {
        error("E_SEMA_DELETE_TYPE", location,
              "delete requires a pointer operand, got " +
                  type_name(operand));
        return makeScalar(TypeKind::Void);
    }
    TypePtr pointee = operand->element;
    if (pointee->kind != TypeKind::Class) {
        // M1D-B2b unified delete: a pointer to a scalar, enum, struct, nominal
        // alias or pointer object can name a `new` allocation. void, references,
        // functions and array objects are not deletable targets.
        if (pointee->kind == TypeKind::Void ||
            pointee->kind == TypeKind::Reference ||
            pointee->kind == TypeKind::Function ||
            pointee->kind == TypeKind::Array ||
            (pointee->kind == TypeKind::Nominal &&
             nominal_array_base(pointee) != nullptr)) {
            error("E_SEMA_DELETE_TYPE", location,
                  "delete requires a pointer to a scalar, enum, struct, "
                  "nominal alias, pointer or class object, got " +
                      type_name(operand));
            return makeScalar(TypeKind::Void);
        }
        if ((pointee->kind == TypeKind::Struct ||
             pointee->kind == TypeKind::Enum ||
             pointee->kind == TypeKind::Nominal) &&
            !pointee->is_complete) {
            error("E_SEMA_INCOMPLETE_TYPE", location,
                  "delete target '" + type_name(pointee) + "' is incomplete");
        }
        return makeScalar(TypeKind::Void);
    }
    auto class_it = classes_.find(operand->element->name);
    if (class_it == classes_.end() || !class_it->second.checked) {
        error("E_SEMA_INCOMPLETE_TYPE", location,
              "class '" + operand->element->name + "' is incomplete");
        return makeScalar(TypeKind::Void);
    }
    const ClassInfo& info = class_it->second;
    if (info.decl && info.decl->has_base &&
        !base_destructors_accessible_from_derived(info)) {
        error("E_SEMA_ACCESS", location,
              "a base destructor of class '" + operand->element->name +
                  "' is not accessible from the derived class");
        return makeScalar(TypeKind::Void);
    }
    // Deleting through a pointer requires an accessible destructor. A derived
    // class without its own destructor reports the inherited destructor's
    // access/owner here, which is the C++ rule for the implicit destructor.
    if (info.has_dtor && info.dtor.decl &&
        !access_allowed(info.dtor.access, info.dtor.owner_class)) {
        error("E_SEMA_ACCESS", location,
              "destructor of class '" + operand->element->name +
                  "' is not accessible here");
    }
    return makeScalar(TypeKind::Void);
}

bool Checker::is_lvalue(const ExprPtr& expr) const {
    if (!expr) return false;
    switch (expr->kind) {
    case ExprKind::Name: {
        LocalInfo local;
        if (lookup_local(expr->name, local)) return true;
        // A namespace-scoped global can be referenced by its unqualified
        // source name; the checker records the fully qualified binding in
        // resolved_name. Lvalue/const checks must use that binding too.
        const std::string& name =
            expr->resolved_name.empty() ? expr->name : expr->resolved_name;
        return globals_.count(name) != 0;
    }
    case ExprKind::Index:
        return true;
    case ExprKind::StringLiteral:
        // M1E: string literals name static array objects; indexing, address-of
        // and reference binding see that object (never an rvalue decay).
        return true;
    case ExprKind::Member:
        return expr->arrow || is_lvalue(expr->lhs);
    case ExprKind::Call:
        if (expr->indirect_call) {
            TypePtr function = expr->lhs ? expr->lhs->type : nullptr;
            return function && function->kind == TypeKind::Function && function->element &&
                   function->element->kind == TypeKind::Reference &&
                   !function->element->is_rvalue;
        }
        return expr->callee && expr->callee->return_type &&
               expr->callee->return_type->kind == TypeKind::Reference &&
               !expr->callee->return_type->is_rvalue;
    case ExprKind::Unary:
        return expr->op == "*";
    case ExprKind::Assign:
        // M1D-B2b: a class assignment expression evaluates to the receiver
        // lvalue, so it can be the source of another class assignment/copy.
        // Scalar assignment results keep their existing value-only status.
        return expr->lhs && expr->lhs->type &&
               expr->lhs->type->kind == TypeKind::Class;
    default:
        return false;
    }
}

bool Checker::is_class_copy_lvalue(const ExprPtr& expr) const {
    if (!expr) return false;
    switch (expr->kind) {
    case ExprKind::Name: {
        LocalInfo local;
        if (lookup_local(expr->name, local)) return true;
        if (expr->function_ref) return false;
        const std::string& name =
            expr->resolved_name.empty() ? expr->name : expr->resolved_name;
        if (globals_.count(name) != 0) return true;
        // Post-check selection has no local scopes. A class-typed Name can
        // only be an object variable (a function value has Function type and
        // an enum constant has Enum type), so it is an lvalue source.
        return expr->type && expr->type->kind == TypeKind::Class;
    }
    case ExprKind::Index:
        return true;
    case ExprKind::Member:
        return expr->arrow || is_class_copy_lvalue(expr->lhs);
    case ExprKind::Call:
        if (expr->indirect_call) {
            TypePtr function = expr->lhs ? expr->lhs->type : nullptr;
            return function && function->kind == TypeKind::Function &&
                   function->element &&
                   function->element->kind == TypeKind::Reference &&
                   !function->element->is_rvalue;
        }
        return expr->callee && expr->callee->return_type &&
               expr->callee->return_type->kind == TypeKind::Reference &&
               !expr->callee->return_type->is_rvalue;
    case ExprKind::Unary:
        return expr->op == "*";
    case ExprKind::Assign:
        return expr->lhs && expr->lhs->type &&
               expr->lhs->type->kind == TypeKind::Class;
    default:
        return false;
    }
}

bool Checker::global_copy_source_constructed(const ExprPtr& expr) const {
    if (!expr) return false;
    switch (expr->kind) {
    case ExprKind::Name: {
        // Module-scope copy initialization runs in the hidden init function in
        // source order. A name that passed type checking is a global, and only
        // globals declared earlier are in globals_ at this point, so a class
        // object named here has already been constructed. A reference global is
        // only a binding: its target's construction order is not known from
        // this declaration, so it is not an acceptable source root.
        const std::string& name =
            expr->resolved_name.empty() ? expr->name : expr->resolved_name;
        auto global = globals_.find(name);
        if (global == globals_.end() || !global->second) return false;
        const TypePtr& type = global->second->type;
        return type && type->kind != TypeKind::Reference;
    }
    case ExprKind::Member: {
        // Only `.` member access stays inside an already constructed object.
        // `->` goes through a pointer whose target is not tied to the
        // declaration order. Selecting a reference-typed field is also a
        // binding, not a constructed subobject, so it is rejected for the same
        // reason as a reference global.
        if (expr->arrow) return false;
        if (expr->lhs && expr->lhs->type &&
            expr->lhs->type->kind == TypeKind::Class) {
            auto class_it = classes_.find(expr->lhs->type->name);
            if (class_it != classes_.end()) {
                const Field* field =
                    find_class_field(class_it->second, expr->name);
                if (field && field->type &&
                    field->type->kind == TypeKind::Reference) {
                    return false;
                }
            }
        }
        return global_copy_source_constructed(expr->lhs);
    }
    case ExprKind::Index:
        // Indexing a class array (or a class-typed array field) of an earlier
        // global is safe: every element was constructed before this global.
        // Indexing a pointer is not: its target need not have been constructed.
        return expr->lhs && expr->lhs->type &&
               expr->lhs->type->kind == TypeKind::Array &&
               global_copy_source_constructed(expr->lhs);
    case ExprKind::Call: {
        // M1D-B2b: a function/method call returning a class object by value
        // materializes a fresh temporary at this point in the hidden module
        // init function, so it does not depend on declaration order. This is
        // the only acceptable call shape: a call returning a class reference
        // (`C&` or `C&&`) aliases a target whose construction order is not
        // known here, so it stays rejected like a reference global.
        // RC-EXP-06 phase 2b: a synthesized converting-constructor temporary
        // is constructed at this point as well.
        if (expr->ctor_call) return true;
        if (expr->indirect_call) {
            TypePtr function = expr->lhs ? expr->lhs->type : nullptr;
            return function && function->kind == TypeKind::Function &&
                   function->element &&
                   function->element->kind == TypeKind::Class;
        }
        return expr->callee && expr->callee->return_type &&
               expr->callee->return_type->kind == TypeKind::Class;
    }
    default:
        return false;
    }
}

bool Checker::is_const_lvalue(const ExprPtr& expr) const {
    if (!expr) return false;
    if (expr->kind == ExprKind::StringLiteral) {
        // M1E: string literal storage is read-only (static, const char[N]).
        return true;
    }
    if (expr->kind == ExprKind::Call) {
        if (expr->indirect_call) {
            TypePtr function = expr->lhs ? expr->lhs->type : nullptr;
            return function && function->kind == TypeKind::Function && function->element &&
                   function->element->kind == TypeKind::Reference &&
                   !function->element->is_rvalue && function->element->element &&
                   function->element->element->is_const;
        }
        return expr->callee && expr->callee->return_type &&
               expr->callee->return_type->kind == TypeKind::Reference &&
               !expr->callee->return_type->is_rvalue &&
               expr->callee->return_type->element &&
               expr->callee->return_type->element->is_const;
    }
    if (expr->kind == ExprKind::Name) {
        LocalInfo local;
        if (lookup_local(expr->name, local)) return local.is_const;
        const std::string& name =
            expr->resolved_name.empty() ? expr->name : expr->resolved_name;
        auto global = globals_.find(name);
        if (global != globals_.end()) return global->second->is_const;
        return false;
    }
    if (expr->kind == ExprKind::Member) {
        // Member constness comes from the field declaration, from a
        // const-qualified struct object (reached through '.'), or from a
        // pointer to a const struct (reached through '->'). The base is
        // checked recursively for '.': an object reached through a const
        // array/field chain stays const even though the member's own type
        // does not repeat the qualifier. For '->' the pointer's own
        // top-level const is deliberately ignored: `S* const p` still
        // permits `p->v = 1`, only `const S* p` forbids it.
        TypePtr base = expr->lhs ? expr->lhs->type : nullptr;
        if (expr->arrow && base && base->kind == TypeKind::Pointer) {
            base = base->element;
        }
        if (base && base->kind == TypeKind::Struct) {
            auto it = structs_.find(base->name);
            if (it != structs_.end()) {
                for (const Field& field : it->second->fields) {
                    if (field.name == expr->name && field.is_const) return true;
                }
            }
        }
        if (base && base->kind == TypeKind::Class) {
            auto it = classes_.find(base->name);
            if (it != classes_.end()) {
                const std::vector<Field>& fields =
                    it->second.decl->all_fields.empty() ? it->second.decl->fields
                                                        : it->second.decl->all_fields;
                for (const Field& field : fields) {
                    if (field.name != expr->name) continue;
                    if (field.is_const) return true;
                    if (field.type && field.type->kind == TypeKind::Reference &&
                        field.type->element && field.type->element->is_const) {
                        return true;
                    }
                }
            }
        }
        if (base && base->is_const) return true;
        if (!expr->arrow) return is_const_lvalue(expr->lhs);
        return false;
    }
    if (expr->kind == ExprKind::Index) {
        // Indexing produces an lvalue into the array/pointee storage. A
        // const array (or an array of const elements) and a pointer to a
        // const element both forbid writes to the element. An array lvalue
        // reached from a const object propagates through recursion; the
        // pointer's own top-level const does not.
        TypePtr base = expr->lhs ? expr->lhs->type : nullptr;
        if (!base) return false;
        if (base->kind == TypeKind::Array) {
            if (base->is_const) return true;
            if (base->element && base->element->is_const) return true;
            return is_const_lvalue(expr->lhs);
        }
        if (base->kind == TypeKind::Pointer) {
            return base->element && base->element->is_const;
        }
        return false;
    }
    if (expr->kind == ExprKind::Unary && expr->op == "*") {
        return expr->type && expr->type->is_const;
    }
    return false;
}

bool Checker::lookup_local(const std::string& name, LocalInfo& out) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            out = found->second;
            return true;
        }
    }
    return false;
}

Checker::LocalInfo* Checker::lookup_local_mutable(const std::string& name) {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) return &found->second;
    }
    return nullptr;
}

bool Checker::declare_local(const std::string& name, TypePtr type, bool is_const,
                            const SourceLocation& location) {
    if (scopes_.empty()) return false;
    auto& scope = scopes_.back();
    if (scope.count(name)) {
        error("E_SEMA_LOCAL_REDECLARATION", location,
              "local name '" + name + "' is already declared in this scope");
        return false;
    }
    scope[name] = LocalInfo{std::move(type), is_const};
    return true;
}

void Checker::push_scope() {
    scopes_.emplace_back();
    block_scopes_.emplace_back();
}

void Checker::pop_scope() {
    if (!scopes_.empty()) scopes_.pop_back();
    if (!block_scopes_.empty()) block_scopes_.pop_back();
}

TypePtr Checker::type_of_named(const std::string&, const SourceLocation&) {
    return nullptr;
}

TypePtr Checker::enum_constant_type(const std::string& name, int64_t* value) {
    auto it = enum_constants_.find(name);
    if (it == enum_constants_.end()) return nullptr;
    if (value) *value = it->second.second;
    return makeEnumType(it->second.first->name);
}

bool Checker::is_integer(TypePtr type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
        return true;
    case TypeKind::Enum: {
        // RC-DEC-01: a forward-declared enum has no underlying integer
        // representation yet; an incomplete enum value is not an integer.
        auto it = enums_.find(type->name);
        return it != enums_.end() && it->second.complete;
    }
    default:
        return false;
    }
}

bool Checker::is_integer_or_bool(TypePtr type) const {
    return is_integer(type) || is_bool(type);
}

bool Checker::is_numeric(TypePtr type) const {
    return is_integer(type) || is_floating(type);
}

bool Checker::is_bool(TypePtr type) const {
    return type && type->kind == TypeKind::Bool;
}

bool Checker::is_pointer(TypePtr type) const {
    return type && type->kind == TypeKind::Pointer;
}

// RC-TYP-02 / RC-EXP-04: pointer arithmetic needs a complete pointee with a
// positive byte size. This check is diagnostic-free: the caller decides which
// diagnostic to emit. A pointee may be const; arithmetic never writes through
// the pointer.
bool Checker::type_has_known_size(TypePtr type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Void:
    case TypeKind::Function:
    case TypeKind::Reference:
    case TypeKind::Auto:
    case TypeKind::Named:
    case TypeKind::Null:
        return false;
    case TypeKind::Array:
        return type->array_size >= 0 && type->element &&
               type_has_known_size(type->element);
    case TypeKind::Struct: {
        auto it = structs_.find(type->name);
        return it != structs_.end() && it->second && it->second->complete;
    }
    case TypeKind::Enum: {
        auto it = enums_.find(type->name);
        return it != enums_.end() && it->second.complete;
    }
    case TypeKind::Class: {
        auto it = classes_.find(type->name);
        if (it != classes_.end()) {
            return it->second.decl && it->second.decl->complete;
        }
        auto declaration_it = class_decls_.find(type->name);
        return declaration_it != class_decls_.end() &&
               declaration_it->second && declaration_it->second->complete;
    }
    case TypeKind::Nominal:
        return type->is_complete && type->element &&
               type_has_known_size(type->element);
    default:
        return true;
    }
}

// RC-DEC-01: a value of a forward-declared named type has no layout,
// underlying type or members yet. Pointer/reference layers are deliberately
// skipped: they never require the target representation. The lookup uses the
// source-order maps (structs_/enums_/classes_) so a type stays incomplete
// until its complete definition is checked.
bool Checker::has_incomplete_value_type(TypePtr type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Struct: {
        auto it = structs_.find(type->name);
        return it == structs_.end() || !it->second || !it->second->complete;
    }
    case TypeKind::Enum: {
        auto it = enums_.find(type->name);
        return it == enums_.end() || !it->second.complete;
    }
    case TypeKind::Class: {
        auto it = classes_.find(type->name);
        if (it != classes_.end()) {
            return !it->second.decl || !it->second.decl->complete;
        }
        auto declaration_it = class_decls_.find(type->name);
        return declaration_it == class_decls_.end() ||
               !declaration_it->second || !declaration_it->second->complete;
    }
    case TypeKind::Nominal:
        return !type->is_complete ||
               has_incomplete_value_type(type->element);
    case TypeKind::Array:
        return has_incomplete_value_type(type->element);
    default:
        return false;
    }
}

bool Checker::pointee_is_function(TypePtr pointee) const {
    TypePtr current = pointee;
    for (int guard = 0; current && guard < 64; ++guard) {
        if (current->kind == TypeKind::Function) return true;
        if (current->kind == TypeKind::Nominal && current->element) {
            current = current->element;
            continue;
        }
        if (current->kind == TypeKind::Reference && current->element) {
            current = current->element;
            continue;
        }
        break;
    }
    return false;
}

bool Checker::pointer_arithmetic_allowed(TypePtr pointer) {
    if (!pointer || pointer->kind != TypeKind::Pointer || !pointer->element) {
        return false;
    }
    TypePtr pointee = pointer->element;
    if (pointee->kind == TypeKind::Void ||
        pointee->kind == TypeKind::Function ||
        pointee->kind == TypeKind::Reference || pointee_is_function(pointee)) {
        return false;
    }
    if (!type_has_known_size(pointee)) return false;
    return size_of(pointee) > 0;
}

bool Checker::pointer_ordering_compatible(TypePtr left, TypePtr right) const {
    if (!is_pointer(left) || !is_pointer(right) || !left->element ||
        !right->element) {
        return false;
    }
    if (pointee_is_function(left->element) ||
        pointee_is_function(right->element)) {
        return false;
    }
    return pointer_equality_compatible(left, right);
}

bool Checker::pointer_difference_compatible(TypePtr left, TypePtr right) {
    if (!pointer_arithmetic_allowed(left) ||
        !pointer_arithmetic_allowed(right)) {
        return false;
    }
    TypePtr a = left->element;
    TypePtr b = right->element;
    if (!a || !b) return false;
    if (a->is_const) {
        a = std::make_shared<Type>(*a);
        a->is_const = false;
    }
    if (b->is_const) {
        b = std::make_shared<Type>(*b);
        b->is_const = false;
    }
    return same_type(a, b);
}

bool Checker::is_reference(TypePtr type) const {
    return type && type->kind == TypeKind::Reference;
}

bool Checker::is_rvalue_reference(TypePtr type) const {
    return is_reference(type) && type->is_rvalue;
}

TypePtr Checker::strip_reference(TypePtr type) const {
    while (type && type->kind == TypeKind::Reference) {
        type = type->element;
    }
    return type;
}

bool Checker::is_struct(TypePtr type) const {
    return type && type->kind == TypeKind::Struct;
}

bool Checker::is_enum(TypePtr type) const {
    return type && type->kind == TypeKind::Enum;
}

bool Checker::contains_auto(TypePtr type) const {
    if (!type) return false;
    if (type->kind == TypeKind::Auto) return true;
    for (const TypePtr& param : type->params) {
        if (contains_auto(param)) return true;
    }
    return type->element && contains_auto(type->element);
}

bool Checker::is_void(TypePtr type) const {
    return type && type->kind == TypeKind::Void;
}

bool Checker::is_function(TypePtr type) const {
    return type && type->kind == TypeKind::Function;
}

bool Checker::is_function_pointer(TypePtr type) const {
    return type && type->kind == TypeKind::Pointer && type->element &&
           type->element->kind == TypeKind::Function;
}

TypePtr Checker::function_type_of(const FunctionInfo& info) const {
    TypePtr result = info.return_type ? info.return_type : makeScalar(TypeKind::Int);
    return makeFunctionType(result, info.param_types);
}

TypePtr Checker::target_function_type(TypePtr target) const {
    if (!target) return nullptr;
    if (target->kind == TypeKind::Reference) {
        return target_function_type(target->element);
    }
    if (target->kind == TypeKind::Function) return target;
    if (target->kind == TypeKind::Pointer && target->element &&
        target->element->kind == TypeKind::Function) {
        return target->element;
    }
    return nullptr;
}

const Checker::FunctionInfo* Checker::select_function(
    const std::string& resolved_name, const std::vector<FunctionInfo>& list,
    TypePtr target_function, const SourceLocation& location) {
    if (target_function) {
        std::vector<const FunctionInfo*> matches;
        for (const FunctionInfo& info : list) {
            TypePtr function_type = function_type_of(info);
            if (same_signature_type(function_type, target_function)) {
                matches.push_back(&info);
            }
        }
        if (matches.size() == 1) return matches.front();
        if (matches.empty()) {
            error("E_SEMA_OVERLOAD_UNRESOLVED", location,
                  "no overload of '" + resolved_name +
                      "' matches target function type " + type_name(target_function));
        } else {
            error("E_SEMA_AMBIGUOUS_OVERLOAD", location,
                  "multiple overloads of '" + resolved_name +
                      "' match the target function type");
        }
        return nullptr;
    }
    if (list.size() == 1) return &list.front();
    if (list.empty()) {
        error("E_SEMA_OVERLOAD_UNRESOLVED", location,
              "no function named '" + resolved_name + "'");
        return nullptr;
    }
    error("E_SEMA_AMBIGUOUS_OVERLOAD", location,
          "ambiguous function value for '" + resolved_name +
              "'; supply a target function type or an explicit cast");
    return nullptr;
}

TypePtr Checker::argument_target(const std::vector<FunctionInfo>& list,
                                 std::size_t index) const {
    TypePtr found;
    for (const FunctionInfo& info : list) {
        if (index >= info.param_types.size()) continue;
        const TypePtr& param = info.param_types[index];
        if (!found) {
            found = param;
        } else if (!same_signature_type(found, param)) {
            return nullptr;
        }
    }
    return found;
}

bool Checker::infer_auto(TypePtr declared, ExprPtr initializer, TypePtr& inferred,
                         const SourceLocation& location) {
    if (!declared) return false;
    // M17: M0 only supports auto[] inference. An explicit bound would be
    // silently replaced by the initializer count below, so reject it first
    // (even when the initializer is missing).
    if (declared->kind == TypeKind::Array && declared->element &&
        declared->element->kind == TypeKind::Auto &&
        (declared->array_size >= 0 || declared->array_bound != nullptr)) {
        error("E_SEMA_AUTO_DEDUCTION", location,
              "auto[] does not take an explicit array bound; use auto[]");
        return false;
    }
    if (!initializer) {
        error("E_SEMA_AUTO_INIT", location, "auto requires an initializer");
        return false;
    }

    if (declared->kind == TypeKind::Reference) {
        if (declared->is_rvalue) {
            error("E_SEMA_REFERENCE_RVALUE", location,
                  "auto&& is not supported in M0");
            return false;
        }
        if (!declared->element || declared->element->kind != TypeKind::Auto) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "only auto& may deduce a reference");
            return false;
        }
        if (initializer->kind == ExprKind::InitList) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto& cannot be deduced from an initializer list");
            return false;
        }
        TypePtr type = check_expr(initializer);
        if (!type || type->kind == TypeKind::Null || type->kind == TypeKind::Void) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto& requires an lvalue initializer");
            return false;
        }
        if (!is_lvalue(initializer)) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto& requires an lvalue initializer");
            return false;
        }
        TypePtr target = std::make_shared<Type>(*type);
        if (declared->element->is_const) target->is_const = true;
        inferred = makeReference(target, false);
        return true;
    }

    if (declared->kind == TypeKind::Auto) {
        if (initializer->kind == ExprKind::InitList) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto cannot be deduced from an initializer list");
            return false;
        }
        TypePtr type = check_expr(initializer);
        if (!type || type->kind == TypeKind::Null) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto cannot be deduced from nullptr");
            return false;
        }
        if (type->kind == TypeKind::Void) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto cannot be deduced from void");
            return false;
        }
        if (type->kind == TypeKind::Array) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto cannot deduce an array; use auto[]");
            return false;
        }
        TypePtr result = std::make_shared<Type>(*type);
        result->is_const = declared->is_const;
        inferred = result;
        return true;
    }

    if (declared->kind == TypeKind::Pointer && declared->element &&
        declared->element->kind == TypeKind::Auto) {
        if (initializer->kind == ExprKind::InitList) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto* cannot be deduced from an initializer list");
            return false;
        }
        TypePtr type = check_expr(initializer);
        if (!type || type->kind == TypeKind::Null) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto* requires a pointer initializer");
            return false;
        }
        if (type->kind != TypeKind::Pointer) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto* requires a pointer initializer");
            return false;
        }
        TypePtr result = std::make_shared<Type>(*type);
        result->is_const = declared->is_const;
        if (declared->element->is_const && result->element) {
            result->element = std::make_shared<Type>(*result->element);
            result->element->is_const = true;
        }
        inferred = result;
        return true;
    }

    if (declared->kind == TypeKind::Array && declared->element &&
        declared->element->kind == TypeKind::Auto) {
        if (initializer->kind != ExprKind::InitList || initializer->args.empty()) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto[] requires a non-empty initializer list");
            return false;
        }
        const ExprPtr& first = initializer->args.front();
        if (first->kind == ExprKind::InitList) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto[] cannot infer an element type from a nested initializer list");
            return false;
        }
        TypePtr element = check_expr(first);
        if (!element || element->kind == TypeKind::Null) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto[] cannot infer an element type from nullptr");
            return false;
        }
        if (element->kind == TypeKind::Void) {
            error("E_SEMA_AUTO_DEDUCTION", location,
                  "auto[] cannot infer an element type from void");
            return false;
        }
        if (element->kind == TypeKind::Array ||
            (element->kind == TypeKind::Nominal &&
             nominal_array_base(element) != nullptr)) {
            error("E_SEMA_ARRAY_ELEMENT", location,
                  "auto[] cannot infer an array element type that is itself an "
                  "array; M0 supports only one-dimensional arrays");
            return false;
        }
        int64_t bound = 0;
        if (!initializer_array_bound(initializer, bound)) return false;
        TypePtr result = makeArray(element, bound);
        result->is_const = declared->is_const;
        if (declared->element->is_const) {
            result->element = std::make_shared<Type>(*result->element);
            result->element->is_const = true;
        }
        inferred = result;
        return true;
    }

    error("E_SEMA_AUTO_DEDUCTION", location,
          "auto may only be used as auto, auto*, or auto[] in a local variable");
    return false;
}

bool Checker::can_bind_reference(const ExprPtr& expr, TypePtr target) {
    if (!expr || !expr->type || !target) return false;
    if (is_reference(target) || is_rvalue_reference(target)) {
        error("E_SEMA_REFERENCE_TYPE", expr->location,
              "reference target cannot itself be a reference");
        return false;
    }
    if (!is_lvalue(expr)) {
        error("E_SEMA_REFERENCE_BIND", expr->location,
              "a reference must bind to an lvalue; temporaries are not supported in M0");
        return false;
    }
    TypePtr source = strip_reference(expr->type);
    if (!same_type(source, target)) {
        if (!(source && target && source->kind == TypeKind::Class &&
              target->kind == TypeKind::Class &&
              class_base_relationship(source, target, false))) {
            error("E_SEMA_REFERENCE_BIND", expr->location,
                  "reference target type does not match");
            return false;
        }
    }
    // M1E: an array whose elements are const is a const object even though
    // the array node itself carries no const flag (`const T[N]` qualifies the
    // element type). This is what makes `const char[N]& r = "..."` and a
    // const-element array parameter valid bindings.
    const bool target_const =
        target->is_const ||
        (target->kind == TypeKind::Array && target->element &&
         target->element->is_const);
    if (!target_const && is_const_lvalue(expr)) {
        error("E_SEMA_REFERENCE_CONST", expr->location,
              "a non-const reference cannot bind to a const object");
        return false;
    }
    return true;
}

bool Checker::is_nominal(TypePtr type) const {
    return type && type->kind == TypeKind::Nominal;
}

bool Checker::same_type(const TypePtr& a, const TypePtr& b) const {
    if (!a || !b) return false;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case TypeKind::Function:
        return same_signature_type(a, b);
    case TypeKind::Pointer:
        return a->element && b->element &&
               a->element->is_const == b->element->is_const &&
               same_type(a->element, b->element);
    case TypeKind::Reference:
        return a->is_rvalue == b->is_rvalue && same_type(a->element, b->element);
    case TypeKind::Array:
        return a->array_size == b->array_size && same_type(a->element, b->element);
    case TypeKind::Struct:
    case TypeKind::Enum:
    case TypeKind::Class:
    case TypeKind::Named:
    case TypeKind::Nominal:
        return a->name == b->name;
    case TypeKind::Bool:
    case TypeKind::Void:
    case TypeKind::Null:
        return true;
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
    case TypeKind::Float:
    case TypeKind::Double:
        return a->is_unsigned == b->is_unsigned;
    }
    return false;
}

bool Checker::is_integer_literal(const ExprPtr& expr) const {
    return expr && (expr->kind == ExprKind::IntLiteral ||
                    expr->kind == ExprKind::CharLiteral);
}

bool Checker::fits_integer(int64_t value, TypePtr type) const {
    if (!type) return false;
    const int64_t bits = bits_for(type);
    if (bits <= 0) return false;
    if (type->is_unsigned) {
        if (bits >= 64) return value >= 0;
        const uint64_t maximum = (uint64_t{1} << bits) - 1;
        return value >= 0 && static_cast<uint64_t>(value) <= maximum;
    }
    if (bits >= 64) return true;
    const int64_t minimum = -(int64_t{1} << (bits - 1));
    const int64_t maximum = (int64_t{1} << (bits - 1)) - 1;
    return value >= minimum && value <= maximum;
}

bool Checker::fits_unsigned_integer(uint64_t value, TypePtr type) const {
    if (!type) return false;
    const int64_t bits = bits_for(type);
    if (bits <= 0) return false;
    if (type->is_unsigned) {
        if (bits >= 64) return true;
        return value <= ((uint64_t{1} << bits) - 1);
    }
    if (bits >= 64) {
        return value <=
               static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    }
    return value <= ((uint64_t{1} << (bits - 1)) - 1);
}

TypePtr Checker::promote(TypePtr type) const {
    if (!type) return type;
    if (type->kind == TypeKind::Char || type->kind == TypeKind::Short ||
        type->kind == TypeKind::Enum) {
        return makeScalar(TypeKind::Int);
    }
    return type;
}

TypePtr Checker::common_type(TypePtr a, TypePtr b) const {
    if (!is_numeric(a) || !is_numeric(b)) return nullptr;
    if (!is_numeric(a) || !is_numeric(b)) return nullptr;

    if (a->kind == TypeKind::Double || b->kind == TypeKind::Double) {
        return makeScalar(TypeKind::Double);
    }
    if (a->kind == TypeKind::Float || b->kind == TypeKind::Float) {
        return makeScalar(TypeKind::Float);
    }

    a = promote(a);
    b = promote(b);
    if (!a || !b) return nullptr;

    if (a->is_unsigned == b->is_unsigned) {
        return (integer_rank(a) >= integer_rank(b)) ? a : b;
    }

    // One unsigned and one signed. Use the C++-style usual arithmetic
    // conversions for the small set of integer widths in M0.
    TypePtr unsigned_type = a->is_unsigned ? a : b;
    TypePtr signed_type = a->is_unsigned ? b : a;
    if (integer_rank(unsigned_type) >= integer_rank(signed_type)) {
        return unsigned_type;
    }
    // The only remaining case in M0 is signed long versus unsigned int;
    // signed long can represent all unsigned int values.
    return signed_type;
}

int Checker::integer_rank(TypePtr type) const {
    if (!type) return 0;
    switch (type->kind) {
    case TypeKind::Char:
    case TypeKind::Short: return 1;
    case TypeKind::Int:
    case TypeKind::Enum: return 2;
    case TypeKind::Long: return 3;
    default: return 0;
    }
}

bool Checker::can_implicit_numeric(TypePtr from, TypePtr to) const {
    if (!from || !to) return false;
    if (same_type(from, to)) return true;
    if (is_bool(to)) return is_bool(from);
    if (is_enum(to)) {
        return is_enum(from) && same_type(from, to);
    }
    if (is_floating(to)) {
        if (is_floating(from)) {
            return to->kind == TypeKind::Double || from->kind == TypeKind::Float;
        }
        return is_integer(from);
    }
    if (is_integer(to)) {
        if (is_bool(from)) return false;
        if (is_enum(from) && !is_enum(to)) {
            // RC-DEC-01: a forward-declared enum has no underlying integer
            // representation to degrade to until its complete definition.
            if (has_incomplete_value_type(from)) return false;
            // enum values degrade to their integer representation
            return to->kind == TypeKind::Int || to->kind == TypeKind::Long;
        }
        if (!is_integer(from)) return false;

        const int64_t from_bits = bits_for(from);
        const int64_t to_bits = bits_for(to);
        if (from->is_unsigned == to->is_unsigned) {
            return to_bits >= from_bits;
        }
        // signed -> unsigned is not widening; unsigned -> signed is allowed
        // only when the signed target is strictly wider.
        if (from->is_unsigned && !to->is_unsigned) {
            return to_bits > from_bits;
        }
        return false;
    }
    return false;
}

bool Checker::can_standard_implicit(const ExprPtr& expr, TypePtr to) const {
    if (!expr || !expr->type || !to) return false;
    TypePtr from = expr->type;

    if (same_type(from, to)) return true;

    if (is_class(from) || is_class(to)) return false;

    const bool null_zero = expr->kind == ExprKind::NullLiteral && expr->null_value;
    if (is_nominal(from) || is_nominal(to)) {
        // A nominal over a fixed array is an aggregate zero type: `null` is
        // its ordinary zero value (like a plain array/struct). Base-array
        // values still require an explicit cast, so this is the only implicit
        // conversion into a nominal array.
        if (null_zero && is_nominal(to) && nominal_array_base(to)) return true;
        return false;
    }

    if (null_zero) {
        if (is_bool(to) || is_floating(to)) return true;
        if (to->kind == TypeKind::Char || to->kind == TypeKind::Short ||
            to->kind == TypeKind::Int || to->kind == TypeKind::Long) {
            return true;
        }
        if (is_struct(to) || to->kind == TypeKind::Array) return true;
        return false;
    }

    if (expr->kind == ExprKind::NullLiteral && !expr->null_value && is_pointer(to)) {
        return true;
    }

    if (is_bool(to) || is_enum(to) || is_floating(to) || is_integer(to)) {
        // An integer constant is allowed when it fits the integer target even
        // though the constant's own type would be wider (01 §1.6). Enum
        // targets never accept integer constants.
        if (!is_enum(to) && is_integer(to) && is_integer_literal(expr)) {
            const bool literal_fits =
                expr->kind == ExprKind::IntLiteral && expr->is_uint64_literal
                    ? fits_unsigned_integer(
                          static_cast<uint64_t>(expr->int_value), to)
                    : fits_integer(expr->int_value, to);
            if (literal_fits) return true;
        }
        return can_implicit_numeric(from, to);
    }

    if (is_pointer(to)) {
        if (from->kind == TypeKind::Null) return !null_zero;
        // RC-TYP-02: a plain array decays to a pointer to its first element
        // before the ordinary pointer conversion (const / void* / class base).
        TypePtr pointer_source = decay_array_type(from);
        if (is_pointer(pointer_source)) {
            if (same_type(pointer_source, to)) return true;
            // Function pointers only convert to/from void* explicitly.
            if (pointer_source->element &&
                pointer_source->element->kind == TypeKind::Function) return false;
            // M1C derived* -> base* through an accessible base edge.
            if (pointer_source->element && to->element &&
                pointer_source->element->kind == TypeKind::Class &&
                to->element->kind == TypeKind::Class) {
                if (pointer_source->element->is_const && !to->element->is_const)
                    return false;
                return class_base_relationship(pointer_source->element,
                                               to->element, false);
            }
            // Non-const T* -> void* is allowed; const T* -> void* drops const.
            if (to->element && to->element->kind == TypeKind::Void) {
                return pointer_source->element &&
                       !pointer_source->element->is_const;
            }
            // T* -> const T* adds const; dropping const or changing the
            // pointee type is not an implicit conversion.
            return pointer_source->element && to->element &&
                   !pointer_source->element->is_const && to->element->is_const &&
                   same_type(pointer_source->element, to->element);
        }
        return false;
    }

    if (is_struct(to)) {
        // RC-CLS-05: a derived struct slices to a struct base by value. The
        // base subobject is the base-first field prefix.
        return is_struct(from) &&
               (same_type(from, to) || struct_base_relationship(from, to));
    }

    return false;
}

// RC-EXP-06 phase 2b: implicit conversion also includes one user-defined
// conversion (non-explicit conversion function or converting constructor).
// The caller applies/rewrites the selected conversion separately.
bool Checker::can_implicit(const ExprPtr& expr, TypePtr to) const {
    if (!expr || !expr->type || !to) return false;
    if (can_standard_implicit(expr, to)) return true;
    if (is_reference(to)) return false;
    TypePtr target = strip_reference(to);
    if (!target) return false;
    if (target->kind == TypeKind::Class || target->kind == TypeKind::Struct) {
        if (target->is_const) {
            target = std::make_shared<Type>(*target);
            target->is_const = false;
        }
    }
    ConversionCandidate selected;
    bool ambiguous = false;
    return select_user_conversion(expr, target, false, &selected, &ambiguous) &&
           !ambiguous;
}

bool Checker::can_explicit_cast(TypePtr from, TypePtr to) const {
    if (!from || !to) return false;
    // RC-TYP-02: an explicit cast of a plain array to an object pointer first
    // applies the array-to-pointer decay, then the ordinary explicit pointer
    // conversion rules. A pointer-to-array or function-pointer target is not a
    // decay result (those are formed by `&array` or the pointer casts), so it
    // stays outside this rule.
    if (from->kind == TypeKind::Array && is_pointer(to)) {
        if (!from->element) return false;
        if (to->element &&
            (to->element->kind == TypeKind::Array ||
             to->element->kind == TypeKind::Function)) {
            return false;
        }
        return can_explicit_cast(decay_array_type(from), to);
    }
    if (has_incomplete_value_type(from) || has_incomplete_value_type(to)) {
        // RC-DEC-01: casting a value needs its layout/underlying
        // representation; an incomplete type is only a pointer/reference
        // target.
        return false;
    }
    if (contains_class_value(from) || contains_class_value(to)) return false;
    if (same_type(from, to)) return true;

    if (is_nominal(from) || is_nominal(to)) {
        if (is_nominal(from) && is_nominal(to)) {
            return (to->element && same_type(from, to->element)) ||
                   (from->element && same_type(from->element, to));
        }
        if (is_nominal(to)) {
            return to->element && same_type(from, to->element);
        }
        return from->element && same_type(from->element, to);
    }

    if (is_numeric(from) && is_numeric(to)) return true;
    if (is_bool(from) && is_integer(to)) return true;
    if (is_integer(from) && is_bool(to)) return true;
    if (from->kind == TypeKind::Null && is_pointer(to)) return true;
    if (is_pointer(from) && is_pointer(to)) {
        if (from->element && to->element &&
            from->element->kind == TypeKind::Class &&
            to->element->kind == TypeKind::Class) {
            return class_base_relationship(from->element, to->element, true);
        }
        return true;
    }
    if (is_enum(from) && is_integer(to)) return true;
    if (is_integer(from) && is_enum(to)) return true;
    if (is_struct(from) && is_struct(to) && same_type(from, to)) return true;
    return false;
}

// RC-EXP-06 phase 2b: conversion functions and user-defined conversions.

std::string Checker::conversion_identity_key(const TypePtr& source,
                                             const TypePtr& target) const {
    auto normalized = [&](TypePtr type) {
        TypePtr value = type;
        int guard = 0;
        while (value && value->kind == TypeKind::Reference && ++guard <= 64) {
            value = value->element;
        }
        if (value && value->is_const) {
            value = std::make_shared<Type>(*value);
            value->is_const = false;
        }
        return value;
    };
    return signature_type_key(normalized(source)) + "->" +
           signature_type_key(normalized(target));
}

int Checker::standard_result_rank(const TypePtr& from,
                                  const TypePtr& target) const {
    if (!from || !target) return 0;
    TypePtr value = from;
    int guard = 0;
    while (value && value->kind == TypeKind::Reference && ++guard <= 64) {
        value = value->element;
    }
    TypePtr to = target;
    guard = 0;
    while (to && to->kind == TypeKind::Reference && ++guard <= 64) {
        to = to->element;
    }
    if (!value || !to) return 0;
    if (same_type(value, to)) return 3;
    if (is_bool(to) || is_enum(to) || is_floating(to) || is_integer(to)) {
        if (is_numeric(value) && can_implicit_numeric(value, to)) return 2;
        return 0;
    }
    if (is_pointer(to)) {
        if (value->kind == TypeKind::Null) return 2;
        if (!is_pointer(value)) return 0;
        if (value->element && to->element &&
            value->element->kind == TypeKind::Class &&
            to->element->kind == TypeKind::Class) {
            if (value->element->is_const && !to->element->is_const) return 0;
            return class_base_relationship(value->element, to->element, false)
                       ? 1
                       : 0;
        }
        if (to->element && to->element->kind == TypeKind::Void) {
            return value->element && !value->element->is_const ? 2 : 0;
        }
        return value->element && to->element && !value->element->is_const &&
                       to->element->is_const &&
                       same_type(value->element, to->element)
                   ? 2
                   : 0;
    }
    // RC-CLS-05: a derived struct value slices to its struct base (Slicing
    // rank 1). Class targets accept the same type only by value; derived-to-
    // base class slicing by value is not an RC implicit conversion.
    if (value->kind == TypeKind::Struct && to->kind == TypeKind::Struct &&
        struct_base_relationship(value, to)) {
        return 1;
    }
    return 0;
}

void Checker::collect_user_conversions(
    const ExprPtr& expr, TypePtr target, bool allow_explicit,
    std::vector<ConversionCandidate>* out) const {
    out->clear();
    if (!expr || !expr->type || !target) return;
    TypePtr source = strip_reference(expr->type);
    if (!source) return;
    TypePtr value_target = strip_reference(target);
    if (!value_target) return;
    if ((value_target->kind == TypeKind::Class ||
         value_target->kind == TypeKind::Struct) &&
        value_target->is_const) {
        value_target = std::make_shared<Type>(*value_target);
        value_target->is_const = false;
    }

    // Member conversion functions of the source class (including inherited
    // members; the merged visible method set replaces an override).
    if (source->kind == TypeKind::Class) {
        auto class_it = classes_.find(source->name);
        if (class_it != classes_.end()) {
            const std::vector<MethodInfo>* methods =
                find_class_methods(class_it->second, "operator");
            if (methods) {
                for (const MethodInfo& method : *methods) {
                    if (!method.decl || !method.decl->is_conversion) continue;
                    if (!method.decl->is_const_method) continue;
                    if (method.decl->is_deleted) continue;
                    if (method.decl->is_explicit && !allow_explicit) continue;
                    if (!method.param_types.empty()) continue;
                    const std::string owner = method.owner_class.empty()
                                                  ? method.decl->owner_class
                                                  : method.owner_class;
                    int receiver_rank = 0;
                    if (source->name == owner) {
                        receiver_rank = 3;
                    } else if (!owner.empty() &&
                               class_derives_from(source->name, owner)) {
                        receiver_rank = 2;
                    }
                    if (receiver_rank == 0) continue;
                    if (!member_access_allowed(method.access, owner,
                                               source->name)) {
                        continue;
                    }
                    TypePtr result = strip_reference(method.return_type);
                    if (!result) continue;
                    const int result_rank =
                        standard_result_rank(result, value_target);
                    if (result_rank == 0) continue;
                    ConversionCandidate candidate;
                    candidate.kind = ConversionCandidate::Kind::MemberFunction;
                    candidate.method = &method;
                    candidate.result = result;
                    candidate.is_explicit = method.decl->is_explicit;
                    candidate.rank =
                        -((3 - receiver_rank) + (3 - result_rank) + 1);
                    candidate.key = method.decl.get();
                    out->push_back(std::move(candidate));
                }
            }
        }
    }

    // Free conversion functions `R operator(S)`: ordinary lookup plus the
    // namespaces associated with the source and target class/struct types
    // (the nearest equivalent of argument-dependent lookup).
    std::unordered_set<const FunctionDecl*> seen;
    auto add_free_list = [&](const std::vector<FunctionInfo>* list) {
        if (!list) return;
        for (const FunctionInfo& function : *list) {
            if (!function.decl || function.host ||
                !function.decl->is_conversion) {
                continue;
            }
            if (function.decl->is_deleted) continue;
            if (function.decl->is_explicit && !allow_explicit) continue;
            if (function.param_types.size() != 1) continue;
            if (!seen.insert(function.decl.get()).second) continue;
            const int parameter_rank =
                standard_conversion_rank(expr, function.param_types[0]);
            if (parameter_rank == 0) continue;
            TypePtr result = strip_reference(function.return_type);
            if (!result) continue;
            const int result_rank = standard_result_rank(result, value_target);
            if (result_rank == 0) continue;
            ConversionCandidate candidate;
            candidate.kind = ConversionCandidate::Kind::FreeFunction;
            candidate.function = &function;
            candidate.result = result;
            candidate.is_explicit = function.decl->is_explicit;
            candidate.rank =
                -((3 - parameter_rank) + (3 - result_rank) + 1);
            candidate.key = function.decl.get();
            out->push_back(std::move(candidate));
        }
    };
    add_free_list(find_functions("operator"));
    auto add_associated = [&](const TypePtr& operand_type) {
        TypePtr value = strip_reference(operand_type);
        if (!value) return;
        if (value->kind != TypeKind::Class &&
            value->kind != TypeKind::Struct) {
            return;
        }
        std::vector<std::string> type_names;
        value->kind == TypeKind::Struct
            ? type_names.push_back(value->name)
            : [&] {
                  std::string current = value->name;
                  for (int guard = 0; guard < 64; ++guard) {
                      type_names.push_back(current);
                      auto class_it = classes_.find(current);
                      if (class_it == classes_.end() || !class_it->second.decl ||
                          !class_it->second.decl->has_base) {
                          break;
                      }
                      current = class_it->second.decl->base_name;
                  }
              }();
        for (const std::string& qualified : type_names) {
            std::string current = qualified;
            std::size_t separator = current.rfind("::");
            if (separator == std::string::npos) {
                auto found = functions_.find("operator");
                if (found != functions_.end()) add_free_list(&found->second);
                continue;
            }
            while (separator != std::string::npos) {
                current = current.substr(0, separator);
                auto found = functions_.find(current + "::operator");
                if (found != functions_.end()) add_free_list(&found->second);
                separator = current.rfind("::");
            }
        }
    };
    add_associated(source);
    add_associated(value_target);

    // Converting constructors of a class target: exactly one parameter, not a
    // copy/move constructor (same class parameter), non-deleted and accessible.
    if (value_target->kind == TypeKind::Class) {
        auto class_it = classes_.find(value_target->name);
        if (class_it != classes_.end() && class_it->second.decl &&
            !class_it->second.decl->is_abstract) {
            const ClassInfo& info = class_it->second;
            for (const MethodInfo& ctor : info.ctors) {
                if (!ctor.decl || ctor.decl->is_deleted) continue;
                if (ctor.param_types.size() != 1) continue;
                if (ctor.decl->is_explicit && !allow_explicit) continue;
                TypePtr parameter = ctor.param_types[0];
                TypePtr parameter_value = strip_reference(parameter);
                if (!parameter_value) continue;
                // Copy/move constructors are the ordinary same-type special
                // members, not user-defined conversion candidates.
                if (parameter_value->kind == TypeKind::Class &&
                    parameter_value->name == info.decl->name) {
                    continue;
                }
                if (!access_allowed(ctor.access, info.decl->name)) continue;
                const int parameter_rank =
                    standard_conversion_rank(expr, parameter);
                if (parameter_rank == 0) continue;
                ConversionCandidate candidate;
                candidate.kind = ConversionCandidate::Kind::Constructor;
                candidate.ctor = &ctor;
                candidate.result = value_target;
                candidate.is_explicit = ctor.decl->is_explicit;
                candidate.rank = -((3 - parameter_rank) + 1);
                candidate.key = ctor.decl.get();
                out->push_back(std::move(candidate));
            }
        }
    }
}

bool Checker::select_user_conversion(const ExprPtr& expr, TypePtr target,
                                     bool allow_explicit,
                                     ConversionCandidate* selected,
                                     bool* ambiguous) const {
    if (selected) *selected = ConversionCandidate{};
    if (ambiguous) *ambiguous = false;
    std::vector<ConversionCandidate> candidates;
    collect_user_conversions(expr, target, allow_explicit, &candidates);
    int best_rank = 0;
    bool have_best = false;
    std::vector<const ConversionCandidate*> best;
    std::unordered_set<const FunctionDecl*> best_keys;
    for (const ConversionCandidate& candidate : candidates) {
        if (!have_best || candidate.rank > best_rank) {
            have_best = true;
            best_rank = candidate.rank;
            best.clear();
            best_keys.clear();
            best.push_back(&candidate);
            best_keys.insert(candidate.key);
        } else if (candidate.rank == best_rank) {
            if (best_keys.insert(candidate.key).second) {
                best.push_back(&candidate);
            }
        }
    }
    if (!have_best) return false;
    if (best.size() > 1) {
        if (ambiguous) *ambiguous = true;
        return true;
    }
    if (selected) *selected = *best.front();
    return true;
}

int Checker::user_conversion_rank(const ExprPtr& expr, TypePtr target) const {
    ConversionCandidate selected;
    bool ambiguous = false;
    if (!select_user_conversion(expr, target, false, &selected, &ambiguous)) {
        return 0;
    }
    if (ambiguous) return 0;
    return selected.rank;
}

ExprPtr Checker::build_conversion_expression(const ConversionCandidate& selected,
                                             const ExprPtr& source) {
    ExprPtr source_copy = std::make_shared<Expr>(*source);
    auto call = std::make_shared<Expr>();
    call->kind = ExprKind::Call;
    call->location = source ? source->location : SourceLocation{};
    TypePtr result = selected.result ? strip_reference(selected.result)
                                     : selected.result;
    if (result && result->is_const) {
        result = std::make_shared<Type>(*result);
        result->is_const = false;
    }
    if (selected.kind == ConversionCandidate::Kind::MemberFunction) {
        call->method_call = true;
        call->callee = selected.method->decl;
        auto member = std::make_shared<Expr>();
        member->kind = ExprKind::Member;
        member->location = call->location;
        member->lhs = source_copy;
        member->name = "operator";
        member->type = source_copy->type;
        call->lhs = member;
        call->type = result;
        return call;
    }
    if (selected.kind == ConversionCandidate::Kind::FreeFunction) {
        call->callee = selected.function->decl;
        auto name = std::make_shared<Expr>();
        name->kind = ExprKind::Name;
        name->location = call->location;
        name->name = "operator";
        name->resolved_name = selected.function->decl->name;
        call->lhs = name;
        call->args.push_back(source_copy);
        call->arg_present.push_back(1);
        call->type = result;
        return call;
    }
    // Converting constructor: synthesize a construction temporary. The
    // interpreter and lowering materialize it like a class-by-value call
    // result whose object is built by the selected constructor.
    call->ctor_call = true;
    call->callee = selected.ctor->decl;
    call->args.push_back(source_copy);
    call->arg_present.push_back(1);
    call->type = result;
    return call;
}

bool Checker::apply_user_conversion(const ExprPtr& expr, TypePtr target,
                                    bool allow_explicit,
                                    const SourceLocation& location) {
    if (!expr || !expr->type || !target) return false;
    TypePtr value_target = strip_reference(target);
    if (!value_target) return false;
    if ((value_target->kind == TypeKind::Class ||
         value_target->kind == TypeKind::Struct) &&
        value_target->is_const) {
        value_target = std::make_shared<Type>(*value_target);
        value_target->is_const = false;
    }
    TypePtr source_value = strip_reference(expr->type);
    if (source_value && same_type(source_value, value_target)) return true;
    if (can_standard_implicit(expr, value_target)) return true;
    ConversionCandidate selected;
    bool ambiguous = false;
    if (!select_user_conversion(expr, value_target, allow_explicit, &selected,
                                &ambiguous)) {
        return false;
    }
    if (ambiguous) {
        error("E_SEMA_AMBIGUOUS_OVERLOAD", location,
              "ambiguous user-defined conversion from '" +
                  type_name(expr->type) + "' to '" +
                  type_name(value_target) + "'");
        return false;
    }
    ExprPtr call = build_conversion_expression(selected, expr);
    TypePtr result = call->type ? strip_reference(call->type) : nullptr;
    if (result && result->is_const) {
        result = std::make_shared<Type>(*result);
        result->is_const = false;
    }
    if (!result || !same_type(result, value_target)) {
        // The final standard conversion of the user-defined sequence.
        if (result && standard_result_rank(result, value_target) > 0) {
            auto cast = std::make_shared<Expr>();
            cast->kind = ExprKind::Cast;
            cast->location = location;
            cast->target_type = value_target;
            cast->lhs = call;
            cast->type = value_target;
            call = cast;
        }
    }
    *expr = *call;
    return true;
}

bool Checker::apply_unique_numeric_conversion(const ExprPtr& expr) {
    if (!expr || !expr->type) return false;
    TypePtr source = strip_reference(expr->type);
    if (!source || (source->kind != TypeKind::Class &&
                    source->kind != TypeKind::Struct)) {
        return false;
    }
    // Probe every scalar target: each conversion function that can produce an
    // arithmetic/bool result through a standard final conversion is found for
    // at least one of these targets. Exactly one distinct conversion function
    // means the built-in operator has a single user-defined candidate; more
    // than one stays a diagnostic instead of guessing.
    const std::vector<TypePtr> targets = {
        makeScalar(TypeKind::Bool),
        makeScalar(TypeKind::Char),
        makeScalar(TypeKind::Char, true),
        makeScalar(TypeKind::Short),
        makeScalar(TypeKind::Short, true),
        makeScalar(TypeKind::Int),
        makeScalar(TypeKind::Int, true),
        makeScalar(TypeKind::Long),
        makeScalar(TypeKind::Long, true),
        makeScalar(TypeKind::Float),
        makeScalar(TypeKind::Double),
    };
    const FunctionDecl* key = nullptr;
    TypePtr result_type;
    for (const TypePtr& target : targets) {
        ConversionCandidate selected;
        bool ambiguous = false;
        if (!select_user_conversion(expr, target, false, &selected,
                                    &ambiguous)) {
            continue;
        }
        if (ambiguous) return false;
        if (key && key != selected.key) return false;
        key = selected.key;
        result_type = selected.result;
    }
    if (!key || !result_type) return false;
    TypePtr value_target = strip_reference(result_type);
    if (value_target && value_target->is_const) {
        value_target = std::make_shared<Type>(*value_target);
        value_target->is_const = false;
    }
    if (!value_target) return false;
    return apply_user_conversion(expr, value_target, false, expr->location);
}

void Checker::validate_conversion_declaration(
    const FunctionDeclPtr& decl, const std::vector<TypePtr>& param_types,
    bool member) {
    if (!decl || !decl->is_conversion) return;
    const std::string label = "conversion function";
    auto signature_error = [&](const std::string& message) {
        error("E_SEMA_OPERATOR_SIGNATURE", decl->location,
              label + ": " + message);
    };
    if (member) {
        if (!decl->is_const_method) {
            signature_error(
                "a member conversion function must be declared const, as in "
                "'R operator() const'");
        }
        if (!param_types.empty()) {
            signature_error("a member conversion function takes no parameters");
        }
    } else {
        if (param_types.size() != 1) {
            signature_error(
                "a free conversion function takes exactly one source parameter, "
                "as in 'R operator(S)'");
        } else {
            TypePtr source = strip_reference(param_types[0]);
            if (!source || (source->kind != TypeKind::Class &&
                            source->kind != TypeKind::Struct)) {
                signature_error(
                    "the source parameter of a free conversion function must "
                    "be a class or struct type");
            }
            if (!decl->params.empty() && decl->params[0].default_value) {
                signature_error(
                    "a conversion function cannot declare a default argument");
            }
        }
    }
    TypePtr target = strip_reference(decl->return_type);
    if (!target || target->kind == TypeKind::Void) {
        signature_error("a conversion function cannot convert to void");
    } else if (decl->return_type &&
               decl->return_type->kind == TypeKind::Reference) {
        signature_error("a conversion function returns its target by value");
    } else if (target->kind == TypeKind::Array) {
        signature_error("a conversion function cannot convert to an array");
    } else if (target->kind == TypeKind::Function) {
        signature_error("a conversion function cannot convert to a function");
    }
}

void Checker::check_duplicate_conversion_signatures() {
    struct Entry {
        std::string key;
        const FunctionDecl* decl = nullptr;
    };
    std::vector<Entry> members;
    std::vector<Entry> frees;
    for (const TopDecl& top : program_.declarations) {
        if (top.kind == TopKind::Class && top.class_decl) {
            for (const FunctionDeclPtr& method : top.class_decl->methods) {
                if (!method || !method->is_conversion) continue;
                const std::string key =
                    conversion_identity_key(makeClassType(top.class_decl->name),
                                            method->return_type);
                bool duplicate = false;
                for (const Entry& entry : members) {
                    if (entry.key != key) continue;
                    duplicate = true;
                    break;
                }
                if (!duplicate) {
                    members.push_back(Entry{key, method.get()});
                }
            }
            continue;
        }
        if (top.kind != TopKind::Function || !top.function) continue;
        const FunctionDeclPtr& function = top.function;
        if (!function->is_conversion || function->is_method) continue;
        if (function->params.empty()) continue;
        const std::string key = conversion_identity_key(
            function->params[0].type, function->return_type);
        for (const Entry& entry : frees) {
            if (entry.key == key) {
                error("E_SEMA_FUNCTION_REDEFINITION", function->location,
                      "duplicate conversion function for the same source and "
                      "target type");
                break;
            }
        }
        for (const Entry& entry : members) {
            if (entry.key != key) continue;
            error("E_SEMA_FUNCTION_REDEFINITION", function->location,
                  "conversion function duplicates a member conversion function "
                  "for the same source and target type");
            break;
        }
        frees.push_back(Entry{key, function.get()});
    }
}

bool Checker::condition_bool_conversion(const ExprPtr& expr) {
    if (!expr || !expr->type) return false;
    if (is_bool(expr->type)) return true;
    if (expr->kind == ExprKind::NullLiteral && expr->null_value) {
        expr->type = makeScalar(TypeKind::Bool);
        return true;
    }
    TypePtr source = strip_reference(expr->type);
    if (!source || (source->kind != TypeKind::Class &&
                    source->kind != TypeKind::Struct)) {
        return false;
    }
    TypePtr bool_target = makeScalar(TypeKind::Bool);
    ConversionCandidate selected;
    bool ambiguous = false;
    // An implicit conversion to bool is preferred; otherwise conditions use
    // the contextual bool rule, which accepts an explicit operator bool.
    if (select_user_conversion(expr, bool_target, false, &selected,
                               &ambiguous)) {
        if (ambiguous) {
            error("E_SEMA_AMBIGUOUS_OVERLOAD", expr->location,
                  "ambiguous user-defined conversion to bool");
            return true;
        }
        return apply_user_conversion(expr, bool_target, false, expr->location);
    }
    if (select_user_conversion(expr, bool_target, true, &selected,
                               &ambiguous)) {
        if (ambiguous) {
            error("E_SEMA_AMBIGUOUS_OVERLOAD", expr->location,
                  "ambiguous user-defined conversion to bool");
            return true;
        }
        return apply_user_conversion(expr, bool_target, true, expr->location);
    }
    return false;
}

bool Checker::require_bool(const ExprPtr& expr, const std::string& context) {
    TypePtr type = check_expr(expr);
    if (is_bool(type)) return true;
    if (expr && expr->kind == ExprKind::NullLiteral && expr->null_value) {
        expr->type = makeScalar(TypeKind::Bool);
        return true;
    }
    // RC-EXP-06 phase 2b: conditions are a bool context. An implicit
    // user-defined conversion to bool is used when available; an explicit
    // operator bool is also accepted here (and only here).
    if (condition_bool_conversion(expr)) {
        return true;
    }
    error("E_SEMA_CONDITION_TYPE", expr->location,
          context + " requires bool, got " + type_name(type));
    return false;
}

bool Checker::require_integer(const ExprPtr& expr, const std::string& context) {
    TypePtr type = check_expr(expr);
    if (!is_integer(type) || is_bool(type)) {
        error("E_SEMA_INTEGER_REQUIRED", expr->location,
              context + " requires an integer, got " + type_name(type));
        return false;
    }
    return true;
}

bool Checker::check_return_value(TypePtr expected, TypePtr actual, bool has_value,
                                 const SourceLocation& location) {
    if (!has_value) {
        error("E_SEMA_RETURN_VALUE_MISSING", location,
              "return value is missing");
        return false;
    }
    if (!expected || !actual || !same_type(expected, actual)) {
        error("E_SEMA_RETURN_TYPE", location, "return type mismatch");
        return false;
    }
    return true;
}

void Checker::check_constant_division(const ExprPtr& expr, TypePtr result) {
    int64_t left = 0;
    int64_t right = 0;
    if (!const_int_value(expr->lhs, left) || !const_int_value(expr->rhs, right)) return;
    if (right == 0) {
        error("E_SEMA_CONST_DIV_ZERO", expr->location,
              "constant division or modulo by zero");
        return;
    }
    if (!result || result->is_unsigned) return;
    const int64_t bits = bits_for(result);
    if (bits <= 0 || bits > 64) return;
    const int64_t minimum = (bits == 64) ? std::numeric_limits<int64_t>::min()
                                         : -(int64_t{1} << (bits - 1));
    if (left == minimum && right == -1) {
        error("E_SEMA_CONST_OVERFLOW", expr->location,
              "constant signed division overflow");
    }
}

bool Checker::const_int_value(const ExprPtr& expr, int64_t& value) {
    if (!expr) return false;
    switch (expr->kind) {
    case ExprKind::IntLiteral:
    case ExprKind::CharLiteral:
        value = expr->int_value;
        return true;
    case ExprKind::BoolLiteral:
        value = expr->bool_value ? 1 : 0;
        return true;
    case ExprKind::Name: {
        const std::string& key = expr->resolved_name.empty() ? expr->name : expr->resolved_name;
        auto it = enum_constants_.find(key);
        if (it == enum_constants_.end()) return false;
        value = it->second.second;
        return true;
    }
    case ExprKind::Unary: {
        int64_t operand = 0;
        if (!const_int_value(expr->lhs, operand)) return false;
        if (expr->op == "+") { value = operand; return true; }
        if (expr->op == "-") {
            value = truncate_integer_constant(
                static_cast<int64_t>(uint64_t{0} - static_cast<uint64_t>(operand)),
                expr->type);
            return true;
        }
        if (expr->op == "~") {
            value = truncate_integer_constant(~operand, expr->type);
            return true;
        }
        if (expr->op == "!") { value = operand == 0 ? 1 : 0; return true; }
        return false;
    }
    case ExprKind::Binary: {
        int64_t left = 0;
        int64_t right = 0;
        if (!const_int_value(expr->lhs, left) ||
            !const_int_value(expr->rhs, right)) return false;
        // Arithmetic/bitwise results follow the expression's own integer type,
        // exactly like a runtime evaluation (two's-complement wrap at the
        // result width). Comparisons produce a bool 0/1 and are not wrapped.
        const auto normalize = [&](int64_t result) {
            return truncate_integer_constant(result, expr->type);
        };
        if (expr->op == "+") {
            value = normalize(static_cast<int64_t>(static_cast<uint64_t>(left) +
                                                   static_cast<uint64_t>(right)));
            return true;
        }
        if (expr->op == "-") {
            value = normalize(static_cast<int64_t>(static_cast<uint64_t>(left) -
                                                   static_cast<uint64_t>(right)));
            return true;
        }
        if (expr->op == "*") {
            value = normalize(static_cast<int64_t>(static_cast<uint64_t>(left) *
                                                   static_cast<uint64_t>(right)));
            return true;
        }
        if (expr->op == "/" || expr->op == "%") {
            // The result type is the usual arithmetic common type.  An
            // unsigned common type uses unsigned divide/modulo, including
            // values at or above 2^63 (the bit pattern is negative as int64).
            const bool unsigned_result = expr->type && expr->type->is_unsigned;
            if (unsigned_result) {
                const uint64_t l = static_cast<uint64_t>(
                    truncate_integer_constant(left, expr->type));
                const uint64_t r = static_cast<uint64_t>(
                    truncate_integer_constant(right, expr->type));
                if (r == 0) return false;
                value = normalize(static_cast<int64_t>(
                    expr->op == "/" ? l / r : l % r));
                return true;
            }
            if (right == 0) return false;
            if (left == std::numeric_limits<int64_t>::min() && right == -1) return false;
            value = normalize(expr->op == "/" ? left / right : left % right);
            return true;
        }
        if (expr->op == "&") { value = normalize(left & right); return true; }
        if (expr->op == "|") { value = normalize(left | right); return true; }
        if (expr->op == "^") { value = normalize(left ^ right); return true; }
        if (expr->op == "<<" || expr->op == ">>") {
            const int64_t shift_bits = bits_for(expr->type);
            if (shift_bits <= 0 || right < 0 || right >= shift_bits) return false;
            if (expr->op == "<<") {
                value = normalize(static_cast<int64_t>(
                    static_cast<uint64_t>(left) << static_cast<unsigned>(right)));
            } else if (expr->type && expr->type->is_unsigned) {
                // Logical right shift for unsigned results (unsigned long
                // values above INT64_MAX must stay positive).
                const uint64_t logical = static_cast<uint64_t>(
                    truncate_integer_constant(left, expr->type));
                value = normalize(static_cast<int64_t>(
                    logical >> static_cast<unsigned>(right)));
            } else {
                value = normalize(left >> static_cast<unsigned>(right));
            }
            return true;
        }
        if (expr->op == "==" || expr->op == "!=" || expr->op == "<" ||
            expr->op == "<=" || expr->op == ">" || expr->op == ">=") {
            // Compare after the usual arithmetic conversions to the common
            // type; an unsigned common type compares the 64-bit patterns as
            // unsigned (C++ usual arithmetic conversions, 02 RC-TYP).
            TypePtr compare_type =
                expr->lhs && expr->rhs ? common_type(expr->lhs->type, expr->rhs->type)
                                       : nullptr;
            int64_t l = left;
            int64_t r = right;
            bool compare_unsigned = false;
            if (compare_type && is_integer(compare_type)) {
                l = truncate_integer_constant(l, compare_type);
                r = truncate_integer_constant(r, compare_type);
                compare_unsigned = compare_type->is_unsigned;
            }
            const bool equal = l == r;
            const bool less = compare_unsigned
                                  ? static_cast<uint64_t>(l) < static_cast<uint64_t>(r)
                                  : l < r;
            const bool greater = compare_unsigned
                                     ? static_cast<uint64_t>(l) > static_cast<uint64_t>(r)
                                     : l > r;
            if (expr->op == "==") value = equal ? 1 : 0;
            else if (expr->op == "!=") value = equal ? 0 : 1;
            else if (expr->op == "<") value = less ? 1 : 0;
            else if (expr->op == "<=") value = (less || equal) ? 1 : 0;
            else if (expr->op == ">") value = greater ? 1 : 0;
            else value = (greater || equal) ? 1 : 0;
            return true;
        }
        return false;
    }
    case ExprKind::Ternary: {
        int64_t condition = 0;
        if (!const_int_value(expr->lhs, condition)) return false;
        return const_int_value(condition ? expr->rhs : expr->third, value);
    }
    case ExprKind::Cast: {
        int64_t operand = 0;
        if (!const_int_value(expr->lhs, operand)) return false;
        const TypePtr target = expr->target_type;
        if (!target) return false;
        // M13: a cast in a constant expression converts the operand to the
        // target type. Integer casts truncate to the target width and
        // reinterpret with the target signedness, matching runtime conversion.
        if (target->kind == TypeKind::Bool) {
            value = operand == 0 ? 0 : 1;
            return true;
        }
        if (is_integer(target)) {
            value = truncate_integer_constant(operand, target);
            return true;
        }
        return false;
    }
    case ExprKind::Sizeof: {
        if (expr->target_type) {
            TypePtr type = resolve_type(expr->target_type, true);
            value = size_of(type);
            return true;
        }
        if (expr->lhs && expr->lhs->type) {
            value = size_of(expr->lhs->type);
            return true;
        }
        return false;
    }
    case ExprKind::Countof:
    case ExprKind::Alignof: {
        // check_countof/check_alignof store the compile-time unsigned long
        // value in the node; a constant-expression context that reaches the
        // node before check_expr simply checks it here first.
        if (!expr->type) check_expr(expr);
        if (!expr->type) return false;
        value = expr->int_value;
        return true;
    }
    default:
        return false;
    }
}

std::string Checker::type_name(TypePtr type) const {
    if (!type) return "<unknown>";
    switch (type->kind) {
    case TypeKind::Void: return "void";
    case TypeKind::Bool: return "bool";
    case TypeKind::Char: return type->is_unsigned ? "unsigned char" : "char";
    case TypeKind::Short: return type->is_unsigned ? "unsigned short" : "short";
    case TypeKind::Int: return type->is_unsigned ? "unsigned int" : "int";
    case TypeKind::Long: return type->is_unsigned ? "unsigned long" : "long";
    case TypeKind::Float: return "float";
    case TypeKind::Double: return "double";
    case TypeKind::Function: {
        std::string text = type_name(type->element) + "(";
        for (std::size_t i = 0; i < type->params.size(); ++i) {
            if (i > 0) text += ", ";
            text += type_name(type->params[i]);
        }
        text += ")";
        return text;
    }
    case TypeKind::Pointer: return type_name(type->element) + "*";
    case TypeKind::Reference:
        return type_name(type->element) + (type->is_rvalue ? "&&" : "&");
    case TypeKind::Array: {
        std::string size = type->array_size < 0 ? "" : std::to_string(type->array_size);
        return type_name(type->element) + "[" + size + "]";
    }
    case TypeKind::Struct: return "struct " + type->name;
    case TypeKind::Enum: return "enum " + type->name;
    case TypeKind::Class: return "class " + type->name;
    case TypeKind::Named: return type->name;
    case TypeKind::Nominal: return type->name;
    case TypeKind::Auto: return "auto";
    case TypeKind::Null: return "nullptr";
    }
    return "<unknown>";
}

void Checker::error(const std::string& code, const SourceLocation& location,
                    const std::string& message) {
    diagnostics_.error(code, location, message);
}

} // namespace rc
