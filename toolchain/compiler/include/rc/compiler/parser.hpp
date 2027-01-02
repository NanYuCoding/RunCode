#pragma once

#include "rc/common/diagnostic.hpp"
#include "rc/compiler/ast.hpp"
#include "rc/compiler/lexer.hpp"

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rc {

class Parser {
public:
    Parser(std::vector<Token> tokens, Diagnostics& diagnostics, Program& program);

    bool parse();

private:
    struct Abort {};

    const Token& current() const;
    const Token& peek(std::size_t offset) const;
    bool check(TokenKind kind) const;
    bool match(TokenKind kind);
    const Token& consume();
    const Token& expect(TokenKind kind, const std::string& message);
    [[noreturn]] void fail(const SourceLocation& location, const std::string& code,
                           const std::string& message);

    bool is_type_start(TokenKind kind) const;
    bool is_type_token(const Token& token) const;
    bool is_type_token_at(std::size_t index) const;
    bool is_current_type_start() const;
    bool parenthesized_type_declaration_ahead() const;

    void parse_top_level();
    void parse_namespace();
    // RC-DEC-08: declaration forms. `qualify_alias` is true at top level and
    // namespace scope (the alias name becomes a namespace member name) and
    // false in class and block scopes (plain local/member names).
    void parse_using(bool qualify_alias);
    void parse_alias(bool qualify_alias);
    StmtPtr parse_using_statement();
    StmtPtr parse_alias_statement();
    UsingDeclPtr parse_using_decl(bool qualify_alias);
    AliasDeclPtr parse_alias_decl(bool qualify_alias);
    // Record the local spelling of a type alias/import so later declarations
    // parse the name as a type. Namespace-scope names are qualified; block and
    // class names are plain and shadow through preferred_type_names_.
    void record_alias_type_name(const std::string& alias_name, bool qualify_alias,
                                bool prefer_plain, bool class_target);
    bool target_is_type_name(const std::string& target) const;
    bool type_expression_is_class(const TypePtr& type) const;
    void record_namespace_type_imports(const std::string& target_namespace,
                                       bool prefer_plain);
    void parse_struct();
    void parse_enum();
    void parse_type_decl();
    void parse_class();
    // Out-of-line member definitions (`R C::f(...) { ... }`, `C::C(...)`,
    // `C::~C()`, `R C::operator@(...)`, `C::operator R()`). The parser builds
    // the definition and leaves signature matching to the checker.
    void parse_out_of_line_definition();
    void parse_out_of_line_return_definition(TypePtr return_type,
                                             const std::string& first_name,
                                             const SourceLocation& location);
    ClassDeclPtr resolve_out_of_line_class(const std::string& class_path,
                                           const SourceLocation& location,
                                           bool& is_struct);
    void validate_constructor_member_inits(const ClassDeclPtr& decl,
                                           const FunctionDeclPtr& ctor);
    void parse_class_members(ClassDeclPtr decl, Access access, bool allow_access_blocks);
    void parse_class_member(ClassDeclPtr decl, Access access);
    void parse_parameter_list(const FunctionDeclPtr& function);
    // RC-EXP-06: parse the operator symbol after the `operator` keyword.
    // Phase 1 symbols return their text ("+", "+=", "++" ...); phase 2a adds
    // "[]", "()" and "->". Still-staged/forbidden spellings (conversion
    // operators, `&&`, `||`, `,`, `new`, `delete`) are rejected here with a
    // stable diagnostic; the member-only rule for `[]`, `()`, `->` and the
    // call-vs-conversion distinction for `()` are enforced by the callers.
    // `operator&` is accepted here; the checker rejects its unary-use
    // spelling.
    std::string parse_operator_name();
    void parse_member_init_list(const FunctionDeclPtr& function,
                                const ClassDeclPtr& decl);
    bool out_of_line_definition_ahead() const;
    void parse_function_or_variable();
    FunctionDeclPtr parse_function(TypePtr return_type, const std::string& name,
                                   const SourceLocation& location,
                                   const std::string& operator_name = "");
    VariableDeclPtr parse_variable(TypePtr type, const std::string& name,
                                   const SourceLocation& location, bool expect_semicolon,
                                   bool qualify_name, bool allow_direct_init);
    ExprPtr parse_initializer();

    StmtPtr parse_statement();
    StmtPtr parse_block();
    StmtPtr parse_if();
    StmtPtr parse_while();
    StmtPtr parse_do_while();
    StmtPtr parse_for();
    StmtPtr parse_switch();
    StmtPtr parse_variable_statement();
    StmtPtr parse_return();
    StmtPtr parse_exit();

    TypePtr parse_type();
    TypePtr parse_type_head();
    TypePtr parse_base_type();
    TypePtr parse_type_suffix(TypePtr base);
    // M1D-B2b: C-style array suffix on a declared name (`C a[2]`). Applied
    // after the identifier is consumed, before an initializer or constructor
    // argument list. Only `[...]` declarator suffixes are accepted here; the
    // existing type suffixes (pointer/reference/function) stay prefix-only.
    TypePtr parse_declarator_array_suffix(TypePtr base);
    TypePtr parse_new_type();
    TypePtr parse_new_type_suffix(TypePtr base);

    ExprPtr parse_expression();
    ExprPtr parse_assignment();
    ExprPtr parse_ternary();
    ExprPtr parse_logical_or();
    ExprPtr parse_logical_and();
    ExprPtr parse_bitwise_or();
    ExprPtr parse_bitwise_xor();
    ExprPtr parse_bitwise_and();
    ExprPtr parse_equality();
    ExprPtr parse_relational();
    ExprPtr parse_shift();
    ExprPtr parse_additive();
    ExprPtr parse_multiplicative();
    ExprPtr parse_unary();
    ExprPtr parse_postfix();
    ExprPtr parse_primary();

    ExprPtr make_binary(const std::string& op, ExprPtr left, ExprPtr right,
                        const SourceLocation& location);

    std::string current_namespace() const;
    std::string qualify_name(const std::string& name) const;
    std::string lookup_type_name(const std::string& name) const;
    bool qualified_name_ahead(std::size_t start, std::string& name,
                              std::size_t& end_index) const;

    std::vector<Token> tokens_;
    Diagnostics& diagnostics_;
    Program& program_;
    std::size_t index_ = 0;
    std::unordered_set<std::string> type_names_;
    // M1D-B2b: class names need a separate set at top level so `C g(args);`
    // is parsed as a direct-initialized global object rather than a function
    // declaration (`C g(int)` still parses as a function).
    std::unordered_set<std::string> class_names_;
    // Complete class/struct definitions parsed so far: an out-of-line member
    // definition may only follow the complete class definition that declares
    // the member.
    std::unordered_map<std::string, ClassDeclPtr> complete_classes_;
    std::unordered_set<std::string> complete_structs_;
    std::vector<std::string> namespace_stack_;
    // RC-DEC-08: local type-alias spellings whose parser lookup must prefer
    // the plain spelling over a same-named namespace-qualified type.
    std::unordered_map<std::string, std::string> preferred_type_names_;
};

} // namespace rc
