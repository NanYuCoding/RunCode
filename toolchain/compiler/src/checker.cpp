#include "rc/compiler/checker.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_set>

namespace rc {

namespace {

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

bool is_floating(TypePtr type) {
    return type && (type->kind == TypeKind::Float || type->kind == TypeKind::Double);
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

    for (const TopDecl& top : program_.declarations) {
        check_top(top);
    }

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
    case TopKind::Function: {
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
    }
}

void Checker::check_struct(StructDeclPtr decl) {
    if (!decl) return;
    const std::string& name = decl->name;

    if (enums_.count(name) || type_decls_.count(name)) {
        error("E_SEMA_TYPE_CONFLICT", decl->location,
              "type name '" + name + "' is already an enum or type");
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
        error("E_SEMA_STRUCT_REDEFINITION", decl->location,
              "duplicate struct definition: " + name);
        return;
    }

    structs_[name] = decl;
    decl->complete = false;

    std::unordered_set<std::string> field_names;
    for (Field& field : decl->fields) {
        if (contains_auto(field.type)) {
            error("E_SEMA_AUTO_SCOPE", field.location,
                  "auto is not allowed in field types");
            return;
        }
        TypePtr resolved = resolve_type(field.type, true);
        field.type = resolved;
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
                  "duplicate field '" + field.name + "'");
        }
    }

    compute_struct_layout(decl);
    decl->complete = true;
}

void Checker::check_enum(EnumDeclPtr decl) {
    if (!decl) return;
    const std::string& name = decl->name;

    if (structs_.count(name) || type_decls_.count(name)) {
        error("E_SEMA_TYPE_CONFLICT", decl->location,
              "type name '" + name + "' is already a struct or type");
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
        TypePtr resolved = resolve_type(param.type, true);
        param.type = resolved;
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
        if (!same_signature_list(existing.param_types, param_types)) continue;

        if (!same_type(existing.return_type, return_type)) {
            error("E_SEMA_OVERLOAD_RETURN", decl->location,
                  "overloads cannot differ only by return type: " + decl->name);
            return;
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
        if (!variable->init || variable->init->kind != ExprKind::InitList) {
            error("E_SEMA_ARRAY_SIZE", variable->location,
                  "array type requires a known size or an initializer list");
            return;
        }
        type->array_size = static_cast<int64_t>(variable->init->args.size());
        type->is_complete = true;
    }

    type = resolve_type(type, true);
    variable->type = type;
    variable->is_const = type->is_const;

    if (is_reference(type)) {
        if (is_rvalue_reference(type)) {
            error("E_SEMA_REFERENCE_RVALUE", variable->location,
                  "rvalue reference variables are not supported in M0");
        } else {
            error("E_SEMA_REFERENCE_SCOPE", variable->location,
                  "global reference variables are not supported in M0");
        }
        return;
    }

    if (functions_.count(variable->name) || globals_.count(variable->name) ||
        enum_constants_.count(variable->name)) {
        error("E_SEMA_GLOBAL_NAME_CONFLICT", variable->location,
              "global name conflicts with another symbol: " + variable->name);
        return;
    }

    if (variable->init) {
        check_initializer(type, variable->init);
    }
    globals_[variable->name] = variable;
}

void Checker::check_type_decl(TypeDeclPtr decl) {
    if (!decl) return;
    const std::string& name = decl->name;

    if (structs_.count(name) || enums_.count(name)) {
        error("E_SEMA_TYPE_CONFLICT", decl->location,
              "type name '" + name + "' is already a struct or enum");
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
    case TypeKind::Null:
    case TypeKind::Auto:
    case TypeKind::Reference:
    case TypeKind::Function:
        return false;
    case TypeKind::Array:
        return type->array_size >= 0 && valid_array_element(type->element);
    case TypeKind::Pointer:
    case TypeKind::Nominal:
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
        TypePtr target = resolve_type(type->element, true);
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
        if (require_complete && type->array_size < 0) {
            error("E_SEMA_INCOMPLETE_ARRAY", SourceLocation{},
                  "array element count is unknown");
        }
        // Remember the parsed element shape: a second resolve_type() call on
        // the already-resolved result must not repeat the same diagnostic.
        const bool fresh_element =
            type->element &&
            (type->element->kind == TypeKind::Named ||
             type->element->kind == TypeKind::Array);
        TypePtr element = resolve_type(type->element, require_complete);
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
        TypePtr result = makeArray(element, type->array_size);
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
            TypePtr resolved = resolve_type(param, true);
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
        auto struct_it = structs_.find(type->name);
        if (struct_it != structs_.end()) {
            TypePtr result = resolve_struct(struct_it->second, require_complete);
            result->is_const = type->is_const;
            return result;
        }
        auto enum_it = enums_.find(type->name);
        if (enum_it != enums_.end()) {
            TypePtr result = resolve_enum(enum_it->second.decl, require_complete);
            result->is_const = type->is_const;
            return result;
        }
        auto nominal_it = type_decls_.find(type->name);
        if (nominal_it != type_decls_.end()) {
            if (require_complete && !nominal_it->second->complete) {
                error("E_SEMA_INCOMPLETE_TYPE", SourceLocation{},
                      "type '" + type->name + "' is incomplete");
            }
            TypePtr result = makeNominalType(type->name, nominal_it->second->underlying,
                                             nominal_it->second->complete);
            result->is_const = type->is_const;
            return result;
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
    case TypeKind::Enum: return 4;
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
    push_scope();
    for (const Param& param : decl->params) {
        TypePtr target = strip_reference(param.type);
        declare_local(param.name, param.type, target ? target->is_const : false,
                      param.location);
    }
    current_return_type_ = decl->return_type;
    loop_depth_ = 0;
    switch_depth_ = 0;

    for (const StmtPtr& stmt : decl->body) {
        check_stmt(stmt);
    }

    pop_scope();
    scopes_.clear();
    current_return_type_.reset();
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
        if (!is_integer_or_bool(condition_type) || is_bool(condition_type)) {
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
                TypePtr label_type = check_expr(entry.label);
                if (!is_integer(label_type) || is_bool(label_type)) {
                    error("E_SEMA_CASE_TYPE", entry.location,
                          "case label must be an integer constant");
                }
                int64_t value = 0;
                if (!const_int_value(entry.label, value)) {
                    error("E_SEMA_CASE_CONSTANT", entry.location,
                          "case label must be a constant expression");
                } else {
                    entry.constant_value = value;
                    if (!values.insert(value).second) {
                        error("E_SEMA_CASE_DUPLICATE", entry.location,
                              "duplicate case value");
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
                    if (!same_type(strip_reference(actual), target)) {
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
                    if (!same_type(strip_reference(actual), target)) {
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
        if (!decl->init || decl->init->kind != ExprKind::InitList) {
            error("E_SEMA_ARRAY_SIZE", decl->location,
                  "array type requires a known size or an initializer list");
            return;
        }
        type->array_size = static_cast<int64_t>(decl->init->args.size());
        type->is_complete = true;
    }

    type = resolve_type(type, true);
    decl->type = type;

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
    if (type && type->kind == TypeKind::Reference) {
        error("E_SEMA_REFERENCE_INIT", init->location,
              "a reference cannot be initialized by value");
        return;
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
            if (static_cast<int64_t>(init->args.size()) >
                array_type->array_size) {
                error("E_SEMA_INIT_TOO_MANY", init->location,
                      "too many elements in array initializer");
            }
            for (const ExprPtr& element : init->args) {
                check_initializer(array_type->element, element);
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
            if (init->args.size() > fields.size()) {
                error("E_SEMA_INIT_TOO_MANY", init->location,
                      "too many fields in struct initializer");
            }
            for (std::size_t i = 0; i < init->args.size(); ++i) {
                check_initializer(fields[i].type, init->args[i]);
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
        }
        return;
    }

    TypePtr actual = check_expr(init, type);
    if (type->kind == TypeKind::Struct) {
        if (!same_type(type, actual) && !null_zero) {
            error("E_SEMA_STRUCT_INIT_TYPE", init->location,
                  "struct initializer must have the same type");
        }
        return;
    }

    if (!can_implicit(init, type)) {
        error("E_SEMA_INITIALIZER_TYPE", init->location,
              "cannot initialize " + type_name(type) + " with " +
                  type_name(actual));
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
        // target decides their type, otherwise they are double.
        if (target && (target->kind == TypeKind::Float || target->kind == TypeKind::Double)) {
            expr->type = makeScalar(target->kind);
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
    case ExprKind::NullLiteral:
        expr->type = makeNullType();
        return expr->type;
    case ExprKind::Name: {
        LocalInfo local;
        if (lookup_local(expr->name, local)) {
            expr->type = strip_reference(local.type);
            return expr->type;
        }
        std::vector<std::string> candidates;
        for (const std::string& prefix : namespace_prefixes()) {
            candidates.push_back(prefix.empty() ? expr->name : prefix + "::" + expr->name);
        }
        for (const std::string& candidate : candidates) {
            auto global = globals_.find(candidate);
            if (global != globals_.end()) {
                expr->resolved_name = candidate;
                expr->type = strip_reference(global->second->type);
                return expr->type;
            }
            int64_t value = 0;
            TypePtr enum_type = enum_constant_type(candidate, &value);
            if (enum_type) {
                expr->resolved_name = candidate;
                expr->type = enum_type;
                return expr->type;
            }
            auto function_it = functions_.find(candidate);
            if (function_it != functions_.end()) {
                TypePtr function_target = target_function_type(target);
                const FunctionInfo* chosen = select_function(
                    candidate, function_it->second, function_target, expr->location);
                expr->resolved_name = candidate;
                expr->function_ref = true;
                if (!chosen) {
                    expr->type = makeScalar(TypeKind::Int);
                    return expr->type;
                }
                expr->callee = chosen->decl;
                expr->type = function_type_of(*chosen);
                return expr->type;
            }
        }
        error("E_SEMA_UNDECLARED_NAME", expr->location,
              "use of undeclared name '" + expr->name + "'");
        expr->type = makeScalar(TypeKind::Int);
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
    case ExprKind::IncDec:
        expr->type = check_incdec(expr);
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
    case ExprKind::NullLiteral:
    case ExprKind::Sizeof:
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

int Checker::conversion_rank(const ExprPtr& expr, TypePtr param) const {
    if (!expr || !param || !expr->type) return 0;
    if (is_reference(param)) {
        TypePtr target = param->element;
        if (!target) return 0;
        if (is_rvalue_reference(param)) {
            if (is_lvalue(expr)) return 0;
        } else {
            if (!is_lvalue(expr)) return 0;
        }
        TypePtr from = strip_reference(expr->type);
        if (!same_type(from, target)) return 0;
        if (!target->is_const && from->is_const) return 0;
        return (target->is_const && !from->is_const) ? 2 : 3;
    }
    if (same_type(expr->type, param)) return 3;
    if (can_implicit(expr, param)) return 2;
    return 0;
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
    for (const std::string& prefix : namespace_prefixes()) {
        const std::string candidate = prefix.empty() ? name : prefix + "::" + name;
        auto it = functions_.find(candidate);
        if (it != functions_.end()) return &it->second;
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
    if (is_reference(param)) {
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
            can_bind_reference(arg, param->element);
        }
        return;
    }
    if (!can_implicit(arg, param)) {
        error("E_SEMA_ARGUMENT_TYPE", arg->location,
              "argument " + std::to_string(index + 1) + " of '" + name + "' expects " +
                  type_name(param) + ", got " + type_name(argument_type));
    }
}

TypePtr Checker::check_call(const ExprPtr& expr) {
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
                for (const std::string& prefix : namespace_prefixes()) {
                    const std::string candidate =
                        prefix.empty() ? lhs_name : prefix + "::" + lhs_name;
                    if (globals_.count(candidate) || enum_constants_.count(candidate)) {
                        resolvable_value = true;
                        break;
                    }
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

TypePtr Checker::check_member(const ExprPtr& expr) {
    TypePtr base = check_expr(expr->lhs);
    TypePtr struct_type;
    if (expr->arrow) {
        if (!is_pointer(base)) {
            error("E_SEMA_MEMBER_POINTER", expr->location,
                  "'->' requires a pointer to struct");
            return makeScalar(TypeKind::Int);
        }
        struct_type = base->element;
        if (!struct_type || struct_type->kind != TypeKind::Struct) {
            error("E_SEMA_MEMBER_POINTER", expr->location,
                  "'->' requires a pointer to struct");
            return makeScalar(TypeKind::Int);
        }
    } else {
        struct_type = base;
        if (!struct_type || struct_type->kind != TypeKind::Struct) {
            error("E_SEMA_MEMBER_STRUCT", expr->location,
                  "'.' requires a struct value");
            return makeScalar(TypeKind::Int);
        }
    }

    auto it = structs_.find(struct_type->name);
    if (it == structs_.end() || !it->second->complete) {
        error("E_SEMA_INCOMPLETE_TYPE", expr->location,
              "member access on incomplete struct");
        return makeScalar(TypeKind::Int);
    }
    for (const Field& field : it->second->fields) {
        if (field.name == expr->name) {
            return field.type;
        }
    }
    error("E_SEMA_UNKNOWN_MEMBER", expr->location,
          "struct '" + struct_type->name + "' has no member '" + expr->name + "'");
    return makeScalar(TypeKind::Int);
}

TypePtr Checker::check_index(const ExprPtr& expr) {
    TypePtr base = check_expr(expr->lhs);
    TypePtr index = check_expr(expr->rhs);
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
        return base->element;
    }
    error("E_SEMA_INDEX_BASE", expr->location,
          "indexing requires an array or pointer");
    return makeScalar(TypeKind::Int);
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
    TypePtr left = check_expr(expr->lhs);
    TypePtr right = check_expr(expr->rhs);

    if (expr->op == "&&" || expr->op == "||") {
        const bool left_null_zero = expr->lhs && expr->lhs->kind == ExprKind::NullLiteral &&
                                    expr->lhs->null_value;
        const bool right_null_zero = expr->rhs && expr->rhs->kind == ExprKind::NullLiteral &&
                                     expr->rhs->null_value;
        if ((!is_bool(left) && !left_null_zero) ||
            (!is_bool(right) && !right_null_zero)) {
            error("E_SEMA_LOGICAL_TYPE", expr->location,
                  "logical operators require bool operands");
        }
        if (left_null_zero) expr->lhs->type = makeScalar(TypeKind::Bool);
        if (right_null_zero) expr->rhs->type = makeScalar(TypeKind::Bool);
        return makeScalar(TypeKind::Bool);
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
        if ((left_nullptr && is_pointer(right)) ||
            (right_nullptr && is_pointer(left))) {
            return makeScalar(TypeKind::Bool);
        }
        if (is_pointer(left) && is_pointer(right)) {
            return makeScalar(TypeKind::Bool);
        }
        error("E_SEMA_COMPARE_TYPE", expr->location,
              "operands are not comparable");
        return makeScalar(TypeKind::Bool);
    }

    if (expr->op == "<" || expr->op == "<=" || expr->op == ">" || expr->op == ">=") {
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
    if (is_const_lvalue(expr->lhs)) {
        error("E_SEMA_ASSIGN_CONST", expr->location,
              "cannot assign to a const object");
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
    if (expr->op == "=") {
        if (!can_implicit(expr->rhs, target)) {
            error("E_SEMA_ASSIGN_TYPE", expr->location,
                  "cannot assign " + type_name(source) + " to " +
                      type_name(target));
        }
    } else {
        if (!is_numeric(target)) {
            error("E_SEMA_COMPOUND_TYPE", expr->location,
                  "compound assignment requires a numeric target");
        } else if (!can_implicit(expr->rhs, target)) {
            error("E_SEMA_COMPOUND_TYPE", expr->location,
                  "compound assignment right operand has incompatible type");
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
    if (!can_explicit_cast(from, to) || null_zero_to_pointer) {
        error("E_SEMA_CAST", expr->location,
              "cannot cast " + type_name(from) + " to " + type_name(to));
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
    if (!is_numeric(type)) {
        error("E_SEMA_INCDEC_TYPE", expr->location,
              "increment/decrement requires a numeric operand");
    }
    return type;
}

bool Checker::is_lvalue(const ExprPtr& expr) const {
    if (!expr) return false;
    switch (expr->kind) {
    case ExprKind::Name: {
        LocalInfo local;
        if (lookup_local(expr->name, local)) return true;
        return globals_.count(expr->name) != 0;
    }
    case ExprKind::Index:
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
    default:
        return false;
    }
}

bool Checker::is_const_lvalue(const ExprPtr& expr) const {
    if (!expr) return false;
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
        auto global = globals_.find(expr->name);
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
}

void Checker::pop_scope() {
    if (!scopes_.empty()) scopes_.pop_back();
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
    case TypeKind::Enum:
        return true;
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
        TypePtr result = makeArray(element, static_cast<int64_t>(initializer->args.size()));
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
    if (!same_type(strip_reference(expr->type), target)) {
        error("E_SEMA_REFERENCE_BIND", expr->location,
              "reference target type does not match");
        return false;
    }
    if (!target->is_const && is_const_lvalue(expr)) {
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

bool Checker::can_implicit(const ExprPtr& expr, TypePtr to) const {
    if (!expr || !expr->type || !to) return false;
    TypePtr from = expr->type;

    if (same_type(from, to)) return true;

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
            // enum values degrade to their integer representation
            return to->kind == TypeKind::Int || to->kind == TypeKind::Long;
        }
        if (!is_integer(from)) return false;

        if (is_integer_literal(expr) && fits_integer(expr->int_value, to)) {
            return true;
        }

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

    if (is_pointer(to)) {
        if (from->kind == TypeKind::Null) return !null_zero;
        if (is_pointer(from)) {
            if (same_type(from, to)) return true;
            // Function pointers only convert to/from void* explicitly.
            if (from->element && from->element->kind == TypeKind::Function) return false;
            // Non-const T* -> void* is allowed; const T* -> void* drops const.
            if (to->element && to->element->kind == TypeKind::Void) {
                return from->element && !from->element->is_const;
            }
            // T* -> const T* adds const; dropping const or changing the
            // pointee type is not an implicit conversion.
            return from->element && to->element && !from->element->is_const &&
                   to->element->is_const && same_type(from->element, to->element);
        }
        return false;
    }

    if (is_struct(to)) {
        return is_struct(from) && same_type(from, to);
    }

    return false;
}

bool Checker::can_explicit_cast(TypePtr from, TypePtr to) const {
    if (!from || !to) return false;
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
    if (is_pointer(from) && is_pointer(to)) return true;
    if (is_enum(from) && is_integer(to)) return true;
    if (is_integer(from) && is_enum(to)) return true;
    if (is_struct(from) && is_struct(to) && same_type(from, to)) return true;
    return false;
}

bool Checker::require_bool(const ExprPtr& expr, const std::string& context) {
    TypePtr type = check_expr(expr);
    if (is_bool(type)) return true;
    if (expr && expr->kind == ExprKind::NullLiteral && expr->null_value) {
        expr->type = makeScalar(TypeKind::Bool);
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
        if (expr->op == "-") { value = -operand; return true; }
        if (expr->op == "~") { value = ~operand; return true; }
        if (expr->op == "!") { value = operand == 0 ? 1 : 0; return true; }
        return false;
    }
    case ExprKind::Binary: {
        int64_t left = 0;
        int64_t right = 0;
        if (!const_int_value(expr->lhs, left) ||
            !const_int_value(expr->rhs, right)) return false;
        if (expr->op == "+") { value = left + right; return true; }
        if (expr->op == "-") { value = left - right; return true; }
        if (expr->op == "*") { value = left * right; return true; }
        if (expr->op == "/" && right != 0) { value = left / right; return true; }
        if (expr->op == "%" && right != 0) { value = left % right; return true; }
        if (expr->op == "&") { value = left & right; return true; }
        if (expr->op == "|") { value = left | right; return true; }
        if (expr->op == "^") { value = left ^ right; return true; }
        if (expr->op == "<<") { value = left << right; return true; }
        if (expr->op == ">>") { value = left >> right; return true; }
        if (expr->op == "==") { value = left == right ? 1 : 0; return true; }
        if (expr->op == "!=") { value = left != right ? 1 : 0; return true; }
        if (expr->op == "<") { value = left < right ? 1 : 0; return true; }
        if (expr->op == "<=") { value = left <= right ? 1 : 0; return true; }
        if (expr->op == ">") { value = left > right ? 1 : 0; return true; }
        if (expr->op == ">=") { value = left >= right ? 1 : 0; return true; }
        return false;
    }
    case ExprKind::Ternary: {
        int64_t condition = 0;
        if (!const_int_value(expr->lhs, condition)) return false;
        return const_int_value(condition ? expr->rhs : expr->third, value);
    }
    case ExprKind::Cast:
        return const_int_value(expr->lhs, value);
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
