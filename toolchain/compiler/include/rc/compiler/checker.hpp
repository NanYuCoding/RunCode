#pragma once

#include "rc/common/diagnostic.hpp"
#include "rc/compiler/ast.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rc {

class Checker {
public:
    Checker(Program& program, Diagnostics& diagnostics, HostTable hosts);

    bool check(bool require_main);

private:
    struct LocalInfo {
        TypePtr type;
        bool is_const = false;
        // M1D-B2b: a function parameter is a local binding but is not eligible
        // for the implicit return move (C++ return semantics).
        bool is_parameter = false;
    };

    struct FunctionInfo {
        FunctionDeclPtr decl;
        bool defined = false;
        bool host = false;
        TypePtr return_type;
        std::vector<TypePtr> param_types;
    };

    struct EnumInfo {
        EnumDeclPtr decl;
        bool complete = false;
    };

    struct MethodInfo {
        FunctionDeclPtr decl;
        bool is_const = false;
        bool is_ctor = false;
        bool is_dtor = false;
        Access access = Access::Public;
        TypePtr return_type;
        std::vector<TypePtr> param_types;
        // Qualified class that declared this member (for M1C access checks).
        std::string owner_class;
    };

    // RC-DEC-08: transparent type alias / type-name import. `target_type` is
    // the parsed type expression of `using A T;`; `target_name` is the final
    // qualified name of an imported or aliased named type.
    struct TypeBinding {
        TypePtr target_type;
        std::string target_name;
    };

    // RC-DEC-08: one name binding produced by `using <name>;` or `alias`.
    // Bindings never create a symbol: they redirect lookup to the target.
    struct NameBinding {
        enum class Kind {
            Symbol,            // variable / enum constant: `target`
            FunctionSet,       // free-function overload set, resolved at use: `target`
            SingletonFunction, // one selected free-function overload
            NamespaceImport,   // namespace alias: `target`
            MethodSet,         // all method overloads: `methods`, `owner_class`
            SingletonMethod,   // one selected method overload
            Field,             // member field: `field`, `owner_class`
        };
        Kind kind = Kind::Symbol;
        std::string target;
        std::string owner_class;
        std::vector<FunctionInfo> functions;
        std::vector<MethodInfo> methods;
        Field field;
        bool from_alias = false;
        std::string declared_namespace;
    };

    struct LookupScope {
        std::unordered_map<std::string, NameBinding> names;
        std::unordered_map<std::string, TypeBinding> types;
        std::vector<std::string> namespace_imports;
        std::unordered_set<std::string> alias_names;
    };

    struct NameCandidate {
        std::string name;
        const NameBinding* binding = nullptr;
        bool terminal = false;
    };

    // Classification of one alias/using target, computed at the declaration
    // point from the declarations visible there.
    struct TargetInfo {
        enum class Kind {
            None,
            Type,
            Namespace,
            EnumConstant,
            Symbol,
            Function,
            SingletonFunction,
            Method,
            SingletonMethod,
            Field,
            Special, // constructor / destructor / operator: alias forbidden
        };
        Kind kind = Kind::None;
        TypePtr alias_type;
        std::string type_target;
        std::string target_name;
        std::string owner_class;
        std::vector<FunctionInfo> functions;
        std::vector<MethodInfo> methods;
        Field field;
    };

    struct ClassInfo {
        ClassDeclPtr decl;
        // Visible methods: inherited overloads plus this class's own methods
        // (an override replaces the matching inherited entry).
        std::unordered_map<std::string, std::vector<MethodInfo>> methods;
        // Methods declared directly by this class.
        std::unordered_map<std::string, std::vector<MethodInfo>> own_methods;
        std::vector<MethodInfo> ctors;  // own constructors only
        bool has_dtor = false;
        MethodInfo dtor;
        bool checked = false;
        bool checking = false;
        // RC-DEC-08: class-scope using/alias bindings.
        LookupScope scope;
    };

    // RC-EXP-06 phase 1 operator overload resolution. Member candidates carry
    // the implicit receiver rank first in `ranks`; free candidates rank the
    // left operand first. Both forms share one candidate list and the ordinary
    // conversion ranks (no member priority; a tie is an ambiguity error).
    struct OperatorCandidate {
        bool is_member = false;
        const MethodInfo* method = nullptr;
        const FunctionInfo* function = nullptr;
        std::vector<int> ranks;
    };

    enum class OperatorResolve { None, Selected, Error };

    void check_top(const TopDecl& top);
    // RC-DEC-08 declaration checking. `local_name` is the spelling placed in
    // the target scope (qualified for namespace scope, plain for block/class).
    void check_using_decl(const UsingDeclPtr& decl, LookupScope& scope,
                          const std::string& local_name);
    void check_alias_decl(const AliasDeclPtr& decl, LookupScope& scope,
                          const std::string& local_name);
    void process_class_declaration_scope(ClassInfo& info, bool type_pass);
    bool resolve_alias_target(const std::string& target,
                              const std::string& declared_namespace,
                              TargetInfo& out) const;
    bool resolve_signature_params(const AliasSignature& signature,
                                  std::vector<TypePtr>* out,
                                  const SourceLocation& location);
    const std::vector<FunctionInfo>* find_direct_functions(const std::string& name) const;
    bool find_direct_type(const std::string& name) const;
    TypePtr resolve_type_binding(const TypeBinding& binding, bool require_complete,
                                 bool is_const, const SourceLocation& location);
    bool lookup_type_binding(const std::string& name, TypeBinding& out) const;
    // RC-DEC-08: `Alias::member` where Alias is a transparent enum type alias
    // or an imported enum type name still reaches the enum's members.
    bool enum_constant_through_type(const std::string& name, TypePtr* type,
                                    std::string* resolved) const;
    const NameBinding* find_name_binding_ptr(const std::string& name) const;
    bool lookup_name_binding(const std::string& name, NameBinding& out) const;
    std::vector<NameCandidate> name_candidates(const std::string& name) const;
    void append_namespace_import_targets(std::vector<std::string>* out) const;
    std::string active_class_scope() const;
    LookupScope* active_class_scope_tables();
    const LookupScope* active_class_scope_tables() const;
    std::string last_component(const std::string& name) const;
    static void add_name_binding(LookupScope& scope, const std::string& name,
                                 NameBinding binding);
    void check_struct(StructDeclPtr decl);
    void check_enum(EnumDeclPtr decl);
    void check_type_decl(TypeDeclPtr decl);
    void check_class(ClassDeclPtr decl);
    void check_member_function(const FunctionDeclPtr& decl, ClassInfo& info,
                               const std::string& previous_class);
    // RC-DEC-01/RC-CLS-04: a qualified definition after the complete class
    // (`R C::f(...) { ... }`). The definition is matched against the in-class
    // declaration (name, parameter types, const, return type and kind), the
    // body is attached to that declaration, and the body is checked in the
    // class scope. It does not create a new member or a free function.
    void check_out_of_line_definition(FunctionDeclPtr decl);
    // RC-DEC-01: repeated member declarations before the one definition. The
    // declarations must agree on signature/return/kind; defaults merge with the
    // free-function rules. `adopt_definition` copies the definition (body or
    // `= delete`) into the retained declaration. Returns false after emitting
    // a diagnostic.
    bool merge_member_declaration(FunctionDecl& target, FunctionDecl& source,
                                  bool adopt_definition);
    // A constructor's const/reference fields must be initialized by its
    // initializer list. Declaration-only constructors are checked when the
    // out-of-line definition supplies the list.
    void check_constructor_const_field_inits(const FunctionDeclPtr& ctor,
                                             const ClassInfo& info);
    void check_function(FunctionDeclPtr decl);
    void check_global_variable(VariableDeclPtr variable);

    const ClassInfo* find_class(const std::string& name) const;
    const Field* find_class_field(const ClassInfo& info, const std::string& name) const;
    const Field* find_own_class_field(const ClassInfo& info, const std::string& name) const;
    const std::vector<MethodInfo>* find_class_methods(const ClassInfo& info,
                                                      const std::string& name) const;
    bool class_has_method_named(const ClassInfo& info, const std::string& name) const;
    bool access_allowed(Access access, const std::string& owner) const;
    // M1C hierarchy and access helpers.
    bool class_derives_from(const std::string& derived,
                            const std::string& base) const;
    // RC-CLS-05 struct inheritance: value slicing follows the base chain.
    bool struct_derives_from(const std::string& derived,
                             const std::string& base) const;
    bool struct_base_relationship(const TypePtr& from, const TypePtr& to) const;
    bool class_path(const std::string& derived, const std::string& base,
                    std::vector<const ClassInfo*>* path) const;
    bool member_access_allowed(Access access, const std::string& owner,
                               const std::string& object_class) const;
    bool base_conversion_allowed(const std::string& derived,
                                 const std::string& base) const;
    bool class_base_relationship(const TypePtr& from, const TypePtr& to,
                                 bool explicit_cast) const;
    std::string method_signature_key(const std::vector<TypePtr>& params,
                                     bool is_const) const;
    std::string signature_type_key(const TypePtr& type) const;
    bool class_default_constructible(const ClassInfo& info) const;
    // M1D-B2b: class-typed struct fields. True when the type stores a class
    // object by value at any nesting depth (direct class, struct field or
    // fixed array element). Pointers, references and function values do not
    // store their target by value.
    bool type_contains_class_field(const TypePtr& type) const;
    // True when the class's implicit/explicit default construction is usable
    // from the current access context (zero-argument ctor exists, is not
    // deleted and is accessible; an implicit default ctor recurses into the
    // base chain).
    bool class_default_ctor_accessible(const ClassInfo& info) const;
    // True when an omitted/default construction of the type is well-formed:
    // every contained class field has an accessible usable default constructor
    // and every nested struct/array field is recursively default constructible.
    bool struct_default_constructible(const TypePtr& type) const;
    // Emit the struct default-construction diagnostic for `type` at `location`.
    bool check_default_construction(const TypePtr& type,
                                    const SourceLocation& location,
                                    const std::string& context);
    // M1D-B2b: validate a class-typed struct field initializer (same-type
    // class lvalue/rvalue) using the ordinary copy/move constructor selection.
    bool check_class_field_initializer(const Field& field, const ExprPtr& value,
                                       const SourceLocation& location);
    // M1D-B2b: validate a struct class-array field's aggregate initializer.
    // The value must be a nested initializer list whose elements are same-type
    // class values (copy/move-constructed through the field class's selected
    // constructor); omitted elements default-construct.
    bool check_class_array_field_initializer(const Field& field,
                                             const ExprPtr& value,
                                             const SourceLocation& location);
    // M1D-B3 aggregate designators. Resolve one initializer list's `[index]`
    // designators against an array of `element_count` elements (negative means
    // "infer the bound"), filling every designator's target_index and the
    // per-element supplied flags. Positional elements are accepted only before
    // the first designated element.
    bool resolve_array_initializer_designators(
        const ExprPtr& init, int64_t element_count, const std::string& label,
        std::vector<bool>* supplied, int64_t* required_size);
    // The inferred bound of an unknown-size array initializer (the largest
    // selected element index plus one, including positional progression).
    bool initializer_array_bound(const ExprPtr& init, int64_t& bound);
    // Resolve `.field` designators against a struct's field vector. Positional
    // elements are accepted only before the first designated element; `.base`
    // and chained/invalid designators are diagnosed here.
    bool resolve_struct_initializer_designators(
        const TypePtr& struct_type, const ExprPtr& init,
        const std::vector<Field>& fields);
    // M1D-B2b/M1D-B3: validate a direct class-array variable's aggregate
    // initializer (same-type class values copy/move-construct, omitted
    // elements default-construct; global supplied sources must already be
    // constructed in module order).
    bool check_class_array_variable_initializer(
        const TypePtr& type, const ExprPtr& init, const std::string& label,
        bool global, ClassInfo& info);
    // Abstract-class and accessible-destructor preconditions for constructing
    // any object of a class (used when no default constructor is required, for
    // example a class array whose every element is supplied by copy/move).
    bool check_class_construction_preconditions(
        const ClassInfo& info, const SourceLocation& location,
        const std::string& label);
    // Validate implicit copy/move construction and assignment of a struct (or
    // a nested struct/array field) whose class fields may declare user copy,
    // move and assignment operators.
    bool check_struct_value_copy(const TypePtr& type, bool source_const,
                                 bool source_rvalue, bool moving,
                                 const SourceLocation& location,
                                 const std::string& context);
    bool check_struct_value_assign(const TypePtr& type, bool source_const,
                                   bool source_rvalue, bool moving,
                                   const SourceLocation& location,
                                   const std::string& context);
    // Quiet (diagnostic-free) structural checks used while deciding whether an
    // implicit class special member is well-formed for a struct field.
    bool struct_value_copy_constructible(const TypePtr& type,
                                         bool source_const) const;
    bool struct_value_move_constructible(const TypePtr& type,
                                         bool source_const) const;
    bool struct_value_assignable(const TypePtr& type, bool moving,
                                 bool source_const);
    // Fill the class-field copy/move/assignment selection metadata for `field`
    // (a single class object or a class-array field). Shared by class and
    // struct field checking.
    void fill_class_field_specials(Field& field);
    bool base_destructors_accessible_from_derived(const ClassInfo& info) const;
    TypePtr this_type() const;
    bool type_mentions_class(TypePtr type) const;
    bool contains_class_value(TypePtr type) const;
    bool type_uses_class_pointer_or_reference(TypePtr type) const;
    bool is_class(TypePtr type) const;
    const MethodInfo* resolve_method_call(const std::vector<MethodInfo>& list,
                                          const ExprPtr& call, bool receiver_const,
                                          const std::string& label,
                                          const SourceLocation& location);
    bool check_constructor_call(ClassInfo& info, const VariableDeclPtr& variable,
                                const std::string& label);
    // M1D-B2a: shared constructor selection/access/abstract/destructor checks
    // for local class construction and `new Class(args)`. On success
    // `selected_out` receives the selected user constructor (null for the
    // implicit default-construction path).
    bool check_class_construction(ClassInfo& info, const SourceLocation& location,
                                  const std::vector<ExprPtr>& args,
                                  const std::vector<unsigned char>& arg_present,
                                  const std::string& label, bool has_ctor_init,
                                  FunctionDeclPtr* selected_out);
    // M1D-B2b: local same-type class copy initialization. Selects a user copy
    // constructor C(const C&)/C(C&) when one is declared and bindable, or
    // records the implicit memberwise copy (constructor reset). The source
    // expression has already been type-checked and must be a class lvalue of
    // exactly this class.
    bool check_class_copy_init(ClassInfo& info,
                               const VariableDeclPtr& variable,
                               const ExprPtr& source,
                               const std::string& label,
                               bool allow_explicit = false);
    // M1D-B2b: by-value class parameters and returns. Selects the user copy
    // constructor C(const C&)/C(C&) for a class copy source (an lvalue or a
    // class rvalue expression) or records the implicit memberwise copy in sel.
    // An lvalue source keeps the existing local copy-init selection rules: a
    // class that declares user copy constructors must resolve one, while a
    // class without any copy constructor uses the implicit memberwise copy.
    // A class rvalue selects C(C&&) first; with no user move constructor it is
    // moved memberwise. A const rvalue that cannot bind a move constructor
    // falls back to the copy rules.
    // M1D-B2b move construction: a user move constructor is C(C&&) (single
    // rvalue-reference parameter to the same class). Rvalue class sources
    // select it over copy; a class with no user move constructor uses the
    // implicit memberwise move. `rvalue` reports the source classification
    // and `forced_rvalue` marks the return-local implicit-move context.
    bool choose_class_copy_constructor(const ClassInfo& info,
                                       const ExprPtr& source,
                                       const std::string& label,
                                       const SourceLocation& location,
                                       FunctionDeclPtr* selected,
                                       bool* source_const,
                                       bool* rvalue,
                                       bool forced_rvalue = false,
                                       bool allow_explicit = false);
    bool class_has_user_move_constructor(const ClassInfo& info) const;
    FunctionDeclPtr select_field_move_constructor(const ClassInfo& info,
                                                  bool source_const) const;
    bool implicit_field_move_constructible(const ClassInfo& info,
                                           bool source_const) const;
    // M1D-B2b: class assignment operators (`operator=`). Only a member taking
    // one lvalue-reference (copy) or rvalue-reference (move) parameter to the
    // same class is a special assignment operator. The copy list is used for
    // lvalue sources and the move list for rvalue sources; a rvalue source
    // does not fall back to a user copy assignment (const rvalues still use
    // the move list first and then the copy path).
    void collect_assignment_operators(
        const ClassInfo& info, std::vector<const MethodInfo*>* copies,
        std::vector<const MethodInfo*>* moves) const;
    // Best assignment candidate for the source constness (non-const
    // parameter beats const for a non-const source; a const source can bind
    // only the const parameter). Null when no candidate binds.
    const MethodInfo* select_assignment_operator(
        const std::vector<const MethodInfo*>& candidates,
        bool source_const) const;
    // Select the user copy/move assignment for a same-type class source, or
    // record the default memberwise assignment (selected null). `source_const`
    // and `rvalue` describe the source; `moving` is true when the default
    // path is the memberwise move (non-const rvalue with no user move
    // assignment).
    bool choose_class_assignment(const ClassInfo& info, const ExprPtr& source,
                                 const std::string& label,
                                 const SourceLocation& location,
                                 FunctionDeclPtr* selected, bool* source_const,
                                 bool* rvalue, bool* moving);
    // True when the default (memberwise) assignment of `info` is well-formed
    // for the given source classification. Every class/class-array field with
    // a user assignment of the selected kind must bind and must not be
    // deleted; fields without one recurse. Emits the diagnostic at `location`
    // and returns false on the first unusable field.
    bool implicit_class_assignment_ok(const ClassInfo& info, bool moving,
                                      bool source_const,
                                      const SourceLocation& location);
    // Recompute the field copy/move constructor and assignment selection after
    // every class has been checked (field classes may be declared later in the
    // file than the containing class).
    void refresh_class_field_specials();
    // M1D-B2b: after all declarations are checked, walk the AST and select the
    // copy constructor for every class-by-value argument and return. The
    // selected declaration is stored on the argument/return expression so the
    // interpreter and every lowering path agree on the same copy semantics.
    void check_class_value_copies();
    void check_class_copy_function(const FunctionDeclPtr& decl);
    void check_class_copy_class(const ClassDeclPtr& decl);
    void check_class_copy_stmt(const StmtPtr& stmt, const TypePtr& return_type);
    void check_class_copy_expr(const ExprPtr& expr);
    void check_class_copy_arguments(const std::vector<ExprPtr>& args,
                                    const std::vector<unsigned char>& arg_present,
                                    const std::vector<TypePtr>& param_types,
                                    const std::string& label);
    const MethodInfo* select_constructor(const std::vector<MethodInfo>& list,
                                         const ExprPtr& call, const std::string& label,
                                         const SourceLocation& location);

    TypePtr resolve_type(TypePtr type, bool require_complete);
    TypePtr resolve_struct(const StructDeclPtr& decl, bool complete);
    TypePtr resolve_enum(const EnumDeclPtr& decl, bool complete);
    void compute_struct_layout(StructDeclPtr decl);
    int64_t size_of(TypePtr type);
    int64_t align_of(TypePtr type);
    int64_t align_to(int64_t value, int64_t alignment) const;

    void check_function_body(FunctionDeclPtr decl);
    void check_stmt(const StmtPtr& stmt);
    void check_block(const StmtPtr& stmt);
    void check_initializer(TypePtr type, ExprPtr init);
    void check_variable_declaration(VariableDeclPtr decl, bool global);

    TypePtr function_type_of(const FunctionInfo& info) const;
    TypePtr target_function_type(TypePtr target) const;
    const FunctionInfo* select_function(const std::string& resolved_name,
                                        const std::vector<FunctionInfo>& list,
                                        TypePtr target_function,
                                        const SourceLocation& location);
    TypePtr argument_target(const std::vector<FunctionInfo>& list, std::size_t index) const;
    bool is_function(TypePtr type) const;
    bool is_function_pointer(TypePtr type) const;

    TypePtr check_expr(const ExprPtr& expr, TypePtr target = nullptr);
    TypePtr check_call(const ExprPtr& expr);
    TypePtr check_indirect_call(const ExprPtr& expr);
    TypePtr check_member(const ExprPtr& expr);
    TypePtr check_index(const ExprPtr& expr);
    // RC-EXP-06 phase 2a: a class-typed call target selects the member call
    // operator. The receiver (call->lhs) has already been checked.
    TypePtr check_call_operator(const ExprPtr& expr, const TypePtr& class_type);
    TypePtr check_unary(const ExprPtr& expr, TypePtr target = nullptr);
    TypePtr check_binary(const ExprPtr& expr);
    TypePtr check_assignment(const ExprPtr& expr);
    TypePtr check_cast(const ExprPtr& expr);
    TypePtr check_sizeof(const ExprPtr& expr);
    TypePtr check_countof(const ExprPtr& expr);
    TypePtr check_alignof(const ExprPtr& expr);
    TypePtr check_incdec(const ExprPtr& expr);
    TypePtr check_new(const ExprPtr& expr);
    TypePtr check_delete(const ExprPtr& expr);

    // RC-EXP-06 phase 1 operator overloading helpers.
    // True for a class or struct object type (references unwrapped), the
    // operand shapes that may participate in a user operator overload.
    bool is_operator_operand_type(const TypePtr& type) const;
    // Rank the implicit receiver of a member operator against the candidate
    // method (class/base identity, const addition, const receiver rule).
    int operator_receiver_rank(const ExprPtr& receiver,
                               const MethodInfo& method) const;
    // Collect member candidates from the left operand's class (classes only)
    // and free candidates visible by ordinary lookup plus the namespaces
    // associated with class/struct operands. Arity filters member to
    // explicit_arg_count parameters and free to explicit_arg_count + 1.
    void collect_operator_candidates(const ExprPtr& lhs, const std::string& op,
                                     const std::vector<ExprPtr>& explicit_args,
                                     bool postfix_incdec,
                                     std::vector<OperatorCandidate>* out) const;
    // Resolve and validate one operator use. None means no candidate was
    // declared at all (built-in handling continues); Error means candidates
    // existed but selection failed (a diagnostic was emitted); Selected means
    // the use must be rewritten through build_operator_call.
    OperatorResolve resolve_operator_overload(
        const ExprPtr& lhs, const std::vector<ExprPtr>& explicit_args,
        const std::string& op, bool postfix_incdec,
        OperatorCandidate* selected, TypePtr* result_type,
        const SourceLocation& location);
    // RC-EXP-06 phase 2a: member call operator selection. Unlike the phase-1
    // resolver, candidates may omit trailing arguments that have declared
    // defaults; missing/blank arguments are materialized into the call's
    // argument list so every downstream path still sees a full argument list.
    OperatorResolve resolve_call_operator(const ExprPtr& call,
                                          OperatorCandidate* selected,
                                          TypePtr* result_type);
    // RC-EXP-06 phase 2a: apply the member operator-> chain of a class-typed
    // arrow receiver. `receiver` is rewritten in place into ordinary member
    // calls until its type is no longer a class; the final type is returned
    // (nullptr after a diagnostic). Shared by field access (`a->field`) and
    // method calls (`a->method()`), so both reuse the same candidate, access,
    // const and virtual-dispatch machinery.
    TypePtr apply_operator_arrow_chain(ExprPtr& receiver, bool* applied,
                                       const SourceLocation& location);
    void build_operator_call(const ExprPtr& expr,
                             const OperatorCandidate& selected,
                             const std::vector<ExprPtr>& explicit_args,
                             const std::string& op, const TypePtr& result_type);
    // Declaration rules for `operator@` (arity, forbidden unary spellings,
    // class/struct operand requirement, postfix int parameter). Emits a
    // diagnostic and leaves the already-registered entry unused on failure.
    void validate_operator_declaration(const FunctionDeclPtr& decl,
                                       const std::vector<TypePtr>& param_types,
                                       bool member);
    // RC-EXP-06 forbidden duplicate: the same effective signature may not be
    // declared both as a member operator and as a free operator. The member
    // form's effective parameter list is its implicit receiver (`C&` for a
    // non-const method, `const C&` for a const one) followed by its explicit
    // parameters; the free form's list is its declared parameters. Compared
    // with the ordinary function-signature relation (same_signature_type), so
    // a member `operator+(const C&) const` collides with free
    // `operator+(const C&, const C&)` but not with `operator+(C, C)`.
    void check_duplicate_operator_signatures();

    bool is_lvalue(const ExprPtr& expr) const;
    bool is_const_lvalue(const ExprPtr& expr) const;
    // M1D-B2b class copy sources. Unlike is_lvalue(), this also recognizes a
    // class-typed Name after checking has left the local scopes (the post-pass
    // that selects copy constructors): such a name can only denote a class
    // object variable, never a function or enum constant.
    bool is_class_copy_lvalue(const ExprPtr& expr) const;
    // M1D-B2b: module-scope class copy initialization. The source object must
    // already be constructed when the hidden module init function reaches the
    // copying global: it must be a previously declared module-scope class
    // object, or a class-typed field / class-array element of one. Pointer and
    // reference roots are rejected because their target's construction order
    // is not encoded by the declaration.
    bool global_copy_source_constructed(const ExprPtr& expr) const;
    bool lookup_local(const std::string& name, LocalInfo& out) const;
    LocalInfo* lookup_local_mutable(const std::string& name);
    bool declare_local(const std::string& name, TypePtr type, bool is_const,
                       const SourceLocation& location);
    void push_scope();
    void pop_scope();
    bool is_constant_expression(const ExprPtr& expr) const;
    int conversion_rank(const ExprPtr& expr, TypePtr param) const;
    // RC-EXP-06 phase 2b: conversion functions and user-defined conversions.
    struct ConversionCandidate {
        enum class Kind { MemberFunction, FreeFunction, Constructor };
        Kind kind = Kind::FreeFunction;
        const MethodInfo* method = nullptr;
        const FunctionInfo* function = nullptr;
        const MethodInfo* ctor = nullptr;
        TypePtr result;
        bool is_explicit = false;
        int rank = 0;
        const FunctionDecl* key = nullptr;
    };
    // The pre-existing standard-conversion rank (identity 3, widening 2,
    // slicing 1); 0 when no standard conversion exists. This never consults
    // user-defined conversions.
    int standard_conversion_rank(const ExprPtr& expr, TypePtr param) const;
    // Rank the result of a conversion function against the target type for
    // the final standard conversion of a user-defined sequence.
    int standard_result_rank(const TypePtr& from, const TypePtr& target) const;
    // True when the pre-existing implicit-conversion rules accept the
    // expression (no user-defined conversions).
    bool can_standard_implicit(const ExprPtr& expr, TypePtr to) const;
    // Collect the user-defined conversion candidates that turn `expr` into
    // `target`: member/free conversion functions of the source and (for a
    // class target) single-parameter constructors. `target` is a value type.
    // Explicit candidates are collected only when allow_explicit is set.
    void collect_user_conversions(const ExprPtr& expr, TypePtr target,
                                  bool allow_explicit,
                                  std::vector<ConversionCandidate>* out) const;
    // Select the best user-defined conversion. No diagnostics are emitted;
    // `ambiguous` reports a tie. Returns false when no candidate exists.
    bool select_user_conversion(const ExprPtr& expr, TypePtr target,
                                bool allow_explicit,
                                ConversionCandidate* selected,
                                bool* ambiguous) const;
    // Rewrite `expr` in place into the selected user-defined conversion call
    // (a member/free conversion call, or a synthesized constructor temporary)
    // followed by the final standard conversion when one is needed. Returns
    // true when no user conversion is needed (standard conversion only) or the
    // rewrite succeeded. Emits a diagnostic and returns false on ambiguity.
    bool apply_user_conversion(const ExprPtr& expr, TypePtr target,
                               bool allow_explicit,
                               const SourceLocation& location);
    // RC-EXP-06 phase 2b: for a built-in operator operand with no contextual
    // target type, apply the source's conversion function when exactly one
    // distinct non-explicit conversion function produces a scalar/bool target
    // (the usual mixed arithmetic case). Returns true when rewritten.
    bool apply_unique_numeric_conversion(const ExprPtr& expr);
    // Best user-defined conversion rank for overload resolution: negative
    // (all standard ranks are positive), 0 when none/ambiguous. Implicit
    // contexts exclude explicit candidates.
    int user_conversion_rank(const ExprPtr& expr, TypePtr target) const;
    // Declaration validation for `R operator() const` (member, no parameters)
    // and `R operator(S)` (free, one class/struct parameter, no defaults).
    void validate_conversion_declaration(const FunctionDeclPtr& decl,
                                         const std::vector<TypePtr>& param_types,
                                         bool member);
    // Normalized conversion identity: source and target with references
    // stripped and top-level const removed. The target is part of a
    // conversion function's identity.
    std::string conversion_identity_key(const TypePtr& source,
                                        const TypePtr& target) const;
    void check_duplicate_conversion_signatures();
    // Build the expression for a selected conversion applied to `source`.
    ExprPtr build_conversion_expression(const ConversionCandidate& selected,
                                        const ExprPtr& source);
    // Contextual bool: try an implicit conversion to bool first, then an
    // explicit conversion function returning bool (conditions only).
    bool condition_bool_conversion(const ExprPtr& expr);
    bool same_signature_type(const TypePtr& a, const TypePtr& b) const;
    bool same_signature_list(const std::vector<TypePtr>& a,
                             const std::vector<TypePtr>& b) const;
    bool call_argument_present(const ExprPtr& call, std::size_t index) const;
    void check_single_call_argument(const ExprPtr& arg, TypePtr param,
                                    std::size_t index, const std::string& name);
    std::vector<std::string> namespace_prefixes() const;
    std::string resolve_global_name(const std::string& name) const;
    std::string resolve_enum_name(const std::string& name) const;
    const std::vector<FunctionInfo>* find_functions(const std::string& name) const;

    TypePtr type_of_named(const std::string& name, const SourceLocation& location);
    TypePtr enum_constant_type(const std::string& name, int64_t* value);
    bool is_integer(TypePtr type) const;
    bool is_integer_or_bool(TypePtr type) const;
    bool is_numeric(TypePtr type) const;
    bool is_bool(TypePtr type) const;
    bool is_pointer(TypePtr type) const;
    // RC-TYP-02 / RC-EXP-04: object pointer arithmetic. A pointer supports
    // built-in arithmetic only when its pointee is a complete, sized object
    // type (not void, a function, a reference, or an incomplete/unknown-size
    // type). The pointee may be const: arithmetic never grants write access.
    bool pointer_arithmetic_allowed(TypePtr pointer);
    // True when the pointee reaches a Function/Method record, including
    // nominal aliases. Function pointers compare only for equality.
    bool pointee_is_function(TypePtr pointee) const;
    // Two decayed object pointer types may be ordered with < <= > >= (the
    // same compatibility as pointer == / !=, minus function pointers).
    bool pointer_ordering_compatible(TypePtr left, TypePtr right) const;
    // T* - T* requires similar pointees: same type up to a first-level const
    // difference. void*/function pointers and base/derived pairs are rejected.
    bool pointer_difference_compatible(TypePtr left, TypePtr right);
    // True when a type has a known, positive byte size without emitting a
    // diagnostic. Used for pointer-stride validation.
    bool type_has_known_size(TypePtr type) const;
    // RC-DEC-01: true when a by-value object of this type would need the
    // layout/underlying representation of a forward-declared (incomplete)
    // struct, class, enum or nominal type. Pointers and references are not
    // inspected: they never need the target layout.
    bool has_incomplete_value_type(TypePtr type) const;
    bool is_struct(TypePtr type) const;
    bool is_enum(TypePtr type) const;
    bool is_void(TypePtr type) const;
    bool is_reference(TypePtr type) const;
    bool is_rvalue_reference(TypePtr type) const;
    TypePtr strip_reference(TypePtr type) const;
    bool is_nominal(TypePtr type) const;
    bool can_bind_reference(const ExprPtr& expr, TypePtr target);
    bool contains_auto(TypePtr type) const;
    bool infer_auto(TypePtr declared, ExprPtr initializer, TypePtr& inferred,
                     const SourceLocation& location);
    bool valid_type_base(TypePtr type) const;
    bool valid_array_element(TypePtr type) const;
    // True when an aggregate target cannot be assigned as a whole because a
    // (possibly nested or array-held) field is const. Pointers to such
    // aggregates are not const fields themselves: only the aggregate's own
    // object representation is inspected.
    bool type_has_const_field(TypePtr type) const;
    // M1D-B2b: true when an aggregate (possibly nested through class fields)
    // holds a reference field; such a class is not copy-assignable.
    bool type_has_reference_field(TypePtr type) const;
    // M1D-B2b: select a class's user copy constructor for an implicit copy of
    // a containing object whose source is const or non-const. Null when the
    // class declares no viable user copy constructor.
    FunctionDeclPtr select_field_copy_constructor(const ClassInfo& info,
                                                  bool source_const) const;
    // True when the implicit (memberwise) copy construction of `info` can copy
    // every class field for the given source constness. A class field with a
    // user copy constructor that cannot bind the source makes the copy
    // ill-formed; fields with no user copy constructor recurse.
    bool implicit_field_copy_constructible(const ClassInfo& info,
                                           bool source_const) const;
    // M0 pointer equality: same object type (possibly through a const
    // qualification or an accessible base edge), void* against an object
    // pointer, and same-type function pointers. nullptr is handled by the
    // caller because it is not a pointer type.
    bool pointer_equality_compatible(const TypePtr& a, const TypePtr& b) const;
    bool same_type(const TypePtr& a, const TypePtr& b) const;
    bool is_integer_literal(const ExprPtr& expr) const;
    bool fits_integer(int64_t value, TypePtr type) const;
    // Range check for an integer literal magnitude that does not fit the
    // signed 64-bit int64_t domain (2^63..2^64-1).
    bool fits_unsigned_integer(uint64_t value, TypePtr type) const;
    TypePtr promote(TypePtr type) const;
    TypePtr common_type(TypePtr a, TypePtr b) const;
    int integer_rank(TypePtr type) const;
    bool can_implicit(const ExprPtr& expr, TypePtr to) const;
    bool can_implicit_numeric(TypePtr from, TypePtr to) const;
    bool can_explicit_cast(TypePtr from, TypePtr to) const;
    bool require_bool(const ExprPtr& expr, const std::string& context);
    bool require_integer(const ExprPtr& expr, const std::string& context);
    bool check_return_value(TypePtr expected, TypePtr actual, bool has_value,
                            const SourceLocation& location);
    bool const_int_value(const ExprPtr& expr, int64_t& value);
    void check_constant_division(const ExprPtr& expr, TypePtr result);
    std::string type_name(TypePtr type) const;
    void error(const std::string& code, const SourceLocation& location,
               const std::string& message);

    Program& program_;
    Diagnostics& diagnostics_;
    HostTable hosts_;
    bool require_main_ = false;

    std::unordered_map<std::string, StructDeclPtr> structs_;
    // Every declared struct (complete definition preferred), so a struct base
    // whose full definition appears later (without an earlier forward
    // declaration) can be resolved on demand, as classes already are.
    std::unordered_map<std::string, StructDeclPtr> struct_decls_;
    // Every declared class (complete definition preferred). `classes_` is
    // populated in declaration order and is the source-order view used for
    // completeness: a forward declaration leaves the entry incomplete, a later
    // definition completes it. This pre-registered map exists only so a class
    // base whose full definition appears later (without an earlier forward
    // declaration) can be resolved on demand, mirroring struct_decls_.
    std::unordered_map<std::string, ClassDeclPtr> class_decls_;
    // Struct definitions currently being checked, for inheritance-cycle and
    // incomplete-base diagnostics.
    std::unordered_set<std::string> structs_checking_;
    // Struct definitions whose fields/layout are resolved.
    std::unordered_set<std::string> structs_checked_;
    std::unordered_map<std::string, ClassInfo> classes_;
    std::unordered_map<std::string, EnumInfo> enums_;
    std::unordered_map<std::string, TypeDeclPtr> type_decls_;
    std::unordered_map<std::string, std::pair<EnumDeclPtr, int64_t>> enum_constants_;
    std::unordered_map<std::string, std::vector<FunctionInfo>> functions_;
    std::unordered_map<std::string, VariableDeclPtr> globals_;
    std::vector<std::unordered_map<std::string, LocalInfo>> scopes_;

    // RC-DEC-08 scoped using/alias tables. Namespace scopes are keyed by the
    // namespace path ("" is the global namespace); block scope frames mirror
    // scopes_; the class scope lives in ClassInfo::scope.
    std::unordered_map<std::string, LookupScope> namespace_scopes_;
    std::vector<LookupScope> block_scopes_;
    // Set while a class body is being checked before member bodies (fields
    // and signatures still see class-scope using/alias bindings).
    std::string class_scope_name_;
    int type_alias_depth_ = 0;

    TypePtr current_return_type_;
    std::string current_namespace_;
    std::string current_class_;
    bool current_method_is_const_ = false;
    int loop_depth_ = 0;
    int switch_depth_ = 0;
};

} // namespace rc
