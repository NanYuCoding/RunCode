#include "rc/compiler/parser.hpp"

#include <limits>
#include <utility>

namespace rc {

namespace {

// RC-EXP-06 phase 2b: parse_operator_name returns this marker for a free
// conversion declaration `R operator(S)` (the `(` is not the call operator's
// empty pair). The marker only travels through parse_function so the
// parameter list accepts an unnamed source parameter; the FunctionDecl keeps
// is_conversion and an empty operator_name.
constexpr const char* kConversionOperatorMarker = "@conversion";

bool is_assignment_operator(TokenKind kind) {
    switch (kind) {
    case TokenKind::Assign:
    case TokenKind::PlusAssign:
    case TokenKind::MinusAssign:
    case TokenKind::StarAssign:
    case TokenKind::SlashAssign:
    case TokenKind::PercentAssign:
    case TokenKind::AmpAssign:
    case TokenKind::PipeAssign:
    case TokenKind::CaretAssign:
    case TokenKind::ShlAssign:
    case TokenKind::ShrAssign:
        return true;
    default:
        return false;
    }
}

// RC-EXP-06 phase 1: the operator symbols accepted after the `operator`
// keyword. `=` is included so `operator=` continues to reach its dedicated
// special-member path; its free spelling is rejected by the top-level parser.
bool operator_name_symbol(TokenKind kind, std::string& text) {
    switch (kind) {
    case TokenKind::Assign: text = "="; return true;
    case TokenKind::Plus: text = "+"; return true;
    case TokenKind::Minus: text = "-"; return true;
    case TokenKind::Star: text = "*"; return true;
    case TokenKind::Slash: text = "/"; return true;
    case TokenKind::Percent: text = "%"; return true;
    case TokenKind::Shl: text = "<<"; return true;
    case TokenKind::Shr: text = ">>"; return true;
    case TokenKind::Lt: text = "<"; return true;
    case TokenKind::Le: text = "<="; return true;
    case TokenKind::Gt: text = ">"; return true;
    case TokenKind::Ge: text = ">="; return true;
    case TokenKind::Eq: text = "=="; return true;
    case TokenKind::Ne: text = "!="; return true;
    case TokenKind::Amp: text = "&"; return true;
    case TokenKind::Pipe: text = "|"; return true;
    case TokenKind::Caret: text = "^"; return true;
    case TokenKind::Tilde: text = "~"; return true;
    case TokenKind::Bang: text = "!"; return true;
    case TokenKind::PlusPlus: text = "++"; return true;
    case TokenKind::MinusMinus: text = "--"; return true;
    case TokenKind::PlusAssign: text = "+="; return true;
    case TokenKind::MinusAssign: text = "-="; return true;
    case TokenKind::StarAssign: text = "*="; return true;
    case TokenKind::SlashAssign: text = "/="; return true;
    case TokenKind::PercentAssign: text = "%="; return true;
    case TokenKind::ShlAssign: text = "<<="; return true;
    case TokenKind::ShrAssign: text = ">>="; return true;
    case TokenKind::AmpAssign: text = "&="; return true;
    case TokenKind::PipeAssign: text = "|="; return true;
    case TokenKind::CaretAssign: text = "^="; return true;
    default: return false;
    }
}

std::string token_operator_text(TokenKind kind) {
    switch (kind) {
    case TokenKind::Assign: return "=";
    case TokenKind::PlusAssign: return "+=";
    case TokenKind::MinusAssign: return "-=";
    case TokenKind::StarAssign: return "*=";
    case TokenKind::SlashAssign: return "/=";
    case TokenKind::PercentAssign: return "%=";
    case TokenKind::AmpAssign: return "&=";
    case TokenKind::PipeAssign: return "|=";
    case TokenKind::CaretAssign: return "^=";
    case TokenKind::ShlAssign: return "<<=";
    case TokenKind::ShrAssign: return ">>=";
    default: return "";
    }
}

} // namespace

Parser::Parser(std::vector<Token> tokens, Diagnostics& diagnostics, Program& program)
    : tokens_(std::move(tokens)), diagnostics_(diagnostics), program_(program) {}

const Token& Parser::current() const {
    return tokens_[index_];
}

const Token& Parser::peek(std::size_t offset) const {
    const std::size_t at = index_ + offset;
    if (at >= tokens_.size()) return tokens_.back();
    return tokens_[at];
}

bool Parser::check(TokenKind kind) const {
    return current().kind == kind;
}

bool Parser::match(TokenKind kind) {
    if (!check(kind)) return false;
    ++index_;
    return true;
}

const Token& Parser::consume() {
    if (check(TokenKind::End)) {
        fail(current().location, "E_PARSE_UNEXPECTED_END", "unexpected end of file");
    }
    return tokens_[index_++];
}

const Token& Parser::expect(TokenKind kind, const std::string& message) {
    if (!check(kind)) {
        fail(current().location, "E_PARSE_EXPECTED_TOKEN",
             message + "; got " + token_name(current().kind));
    }
    return tokens_[index_++];
}

[[noreturn]] void Parser::fail(const SourceLocation& location, const std::string& code,
                               const std::string& message) {
    diagnostics_.error(code, location, message);
    throw Abort{};
}

bool Parser::parse() {
    try {
        while (!check(TokenKind::End)) {
            parse_top_level();
        }
        return !diagnostics_.has_errors();
    } catch (const Abort&) {
        return false;
    }
}

bool Parser::is_type_start(TokenKind kind) const {
    switch (kind) {
    case TokenKind::KwConst:
    case TokenKind::KwUnsigned:
    case TokenKind::KwSigned:
    case TokenKind::KwVoid:
    case TokenKind::KwBool:
    case TokenKind::KwChar:
    case TokenKind::KwShort:
    case TokenKind::KwInt:
    case TokenKind::KwLong:
    case TokenKind::KwFloat:
    case TokenKind::KwDouble:
    case TokenKind::KwAuto:
        return true;
    default:
        return false;
    }
}

bool Parser::is_type_token(const Token& token) const {
    if (is_type_start(token.kind)) return true;
    return token.kind == TokenKind::Identifier &&
           lookup_type_name(token.text) != "";
}

bool Parser::qualified_name_ahead(std::size_t start, std::string& name,
                                  std::size_t& end_index) const {
    if (start >= tokens_.size() || tokens_[start].kind != TokenKind::Identifier) return false;
    name = tokens_[start].text;
    end_index = start + 1;
    while (end_index + 1 < tokens_.size() &&
           tokens_[end_index].kind == TokenKind::Scope &&
           tokens_[end_index + 1].kind == TokenKind::Identifier) {
        name += "::";
        name += tokens_[end_index + 1].text;
        end_index += 2;
    }
    return true;
}

bool Parser::is_type_token_at(std::size_t index) const {
    if (index >= tokens_.size()) return false;
    if (is_type_start(tokens_[index].kind)) return true;
    std::string name;
    std::size_t end = 0;
    if (!qualified_name_ahead(index, name, end)) return false;
    return lookup_type_name(name) != "";
}

bool Parser::is_current_type_start() const {
    return is_type_token_at(index_);
}

bool Parser::parenthesized_type_declaration_ahead() const {
    if (index_ >= tokens_.size() || tokens_[index_].kind != TokenKind::LParen) return false;
    std::size_t i = index_;
    auto skip_group = [&](std::size_t& pos) {
        if (pos >= tokens_.size() || tokens_[pos].kind != TokenKind::LParen) return false;
        int depth = 0;
        while (pos < tokens_.size()) {
            if (tokens_[pos].kind == TokenKind::LParen) {
                ++depth;
            } else if (tokens_[pos].kind == TokenKind::RParen) {
                --depth;
                if (depth == 0) {
                    ++pos;
                    return true;
                }
            } else if (tokens_[pos].kind == TokenKind::End) {
                return false;
            }
            ++pos;
        }
        return false;
    };
    if (!skip_group(i)) return false;
    // Consume every type suffix that follows the grouped type.  The M0
    // grammar allows { type_suffix } after "(" type ")", so pointer,
    // reference and function/array suffixes all participate in the
    // declaration lookahead.
    bool parameter_or_array_suffix = false;
    while (i < tokens_.size()) {
        if (tokens_[i].kind == TokenKind::LParen) {
            if (!skip_group(i)) return false;
            parameter_or_array_suffix = true;
        } else if (tokens_[i].kind == TokenKind::LBracket) {
            int depth = 0;
            while (i < tokens_.size()) {
                if (tokens_[i].kind == TokenKind::LBracket) {
                    ++depth;
                } else if (tokens_[i].kind == TokenKind::RBracket) {
                    --depth;
                    if (depth == 0) {
                        ++i;
                        break;
                    }
                } else if (tokens_[i].kind == TokenKind::End) {
                    return false;
                }
                ++i;
            }
            if (depth != 0) return false;
            parameter_or_array_suffix = true;
        } else if (tokens_[i].kind == TokenKind::Star ||
                   tokens_[i].kind == TokenKind::Amp ||
                   tokens_[i].kind == TokenKind::AndAnd) {
            ++i;
        } else {
            break;
        }
    }
    if (i >= tokens_.size() || tokens_[i].kind != TokenKind::Identifier) {
        return false;
    }
    // A local statement like (int)x; is a cast expression, not a declaration.
    // The existing (R)(P...) and (R)[N] declaration forms are always
    // declarations.  A grouped type followed directly by a name is only a
    // declaration when an initializer follows, which keeps cast precedence
    // intact: (int) x = 3; declares x, while (int)x; stays a cast.
    if (parameter_or_array_suffix) return true;
    return i + 1 < tokens_.size() &&
           tokens_[i + 1].kind == TokenKind::Assign;
}

std::string Parser::current_namespace() const {
    std::string result;
    for (const std::string& part : namespace_stack_) {
        if (!result.empty()) result += "::";
        result += part;
    }
    return result;
}

std::string Parser::qualify_name(const std::string& name) const {
    const std::string ns = current_namespace();
    return ns.empty() ? name : ns + "::" + name;
}

std::string Parser::lookup_type_name(const std::string& name) const {
    for (std::size_t count = namespace_stack_.size(); count > 0; --count) {
        std::string prefix;
        for (std::size_t i = 0; i < count; ++i) {
            if (!prefix.empty()) prefix += "::";
            prefix += namespace_stack_[i];
        }
        const std::string candidate = prefix + "::" + name;
        if (type_names_.count(candidate)) return candidate;
    }
    if (type_names_.count(name)) return name;
    return "";
}

void Parser::parse_namespace() {
    expect(TokenKind::KwNamespace, "expected 'namespace'");
    const Token& name = expect(TokenKind::Identifier, "expected namespace name");
    expect(TokenKind::LBrace, "expected '{' after namespace name");
    namespace_stack_.push_back(name.text);
    program_.namespaces.insert(current_namespace());
    while (!check(TokenKind::RBrace) && !check(TokenKind::End)) {
        parse_top_level();
    }
    expect(TokenKind::RBrace, "expected '}' after namespace body");
    namespace_stack_.pop_back();
}

void Parser::parse_top_level() {
    if (check(TokenKind::KwNamespace)) {
        parse_namespace();
        return;
    }
    if (check(TokenKind::KwStruct)) {
        parse_struct();
        return;
    }
    if (check(TokenKind::KwEnum)) {
        parse_enum();
        return;
    }
    if (check(TokenKind::KwType)) {
        parse_type_decl();
        return;
    }
    if (check(TokenKind::KwClass)) {
        parse_class();
        return;
    }
    if (check(TokenKind::KwUsing)) {
        parse_using(true);
        return;
    }
    if (check(TokenKind::KwAlias)) {
        parse_alias(true);
        return;
    }

    // RC-EXP-06 phase 2b: `explicit` is allowed on a constructor (classes) and
    // on a conversion function. At namespace scope only a free conversion
    // `explicit R operator(S)` is supported.
    bool explicit_prefix = false;
    if (check(TokenKind::KwExplicit)) {
        explicit_prefix = true;
        consume();
    }

    if (out_of_line_definition_ahead()) {
        if (explicit_prefix) {
            fail(current().location, "E_PARSE_UNSUPPORTED_EXPLICIT",
                 "explicit is only written on the declaration inside the class; "
                 "an out-of-line member definition cannot repeat it");
        }
        parse_out_of_line_definition();
        return;
    }

    switch (current().kind) {
    case TokenKind::KwTemplate:
        fail(current().location, "E_PARSE_UNSUPPORTED_TEMPLATE",
             "templates are not supported in M0");
    case TokenKind::KwAuto:
        fail(current().location, "E_PARSE_AUTO_SCOPE",
             "auto is only allowed in local variable declarations");
    case TokenKind::KwStatic:
        fail(current().location, "E_PARSE_UNSUPPORTED_STATIC",
             "static is not supported in M0");
    case TokenKind::KwImport:
    case TokenKind::KwExport:
    case TokenKind::KwEmbed:
        fail(current().location, "E_PARSE_UNSUPPORTED_MODULE",
             "module/import directives are not supported in M0");
    case TokenKind::KwUsing:
    case TokenKind::KwAlias:
        fail(current().location, "E_PARSE_UNSUPPORTED_ALIAS",
             "alias/using is not supported in M0");
    default:
        break;
    }

    if (!is_current_type_start() && !check(TokenKind::LParen)) {
        fail(current().location, "E_PARSE_EXPECTED_DECLARATION",
             "expected a top-level declaration");
    }

    const SourceLocation location = current().location;
    TypePtr type = parse_type();
    if (check(TokenKind::KwOperator)) {
        // RC-EXP-06 phase 1: namespace-scope free operators use the usual
        // `R operator@(L, R)` form. `operator=` stays member-only, and the
        // still-staged/forbidden spellings are rejected by parse_operator_name.
        const std::string operator_name = parse_operator_name();
        if (operator_name == kConversionOperatorMarker) {
            // RC-EXP-06 phase 2b: free conversion `R operator(S)`. The target
            // is the return type R and the single parameter is the source S.
            FunctionDeclPtr function = parse_function(
                std::move(type), "operator", location,
                kConversionOperatorMarker);
            function->is_conversion = true;
            function->is_explicit = explicit_prefix;
            function->operator_name.clear();
            TopDecl top;
            top.kind = TopKind::Function;
            top.location = location;
            top.function = std::move(function);
            program_.declarations.push_back(std::move(top));
            return;
        }
        if (explicit_prefix) {
            fail(location, "E_PARSE_UNSUPPORTED_EXPLICIT",
                 "explicit is only supported on constructors and conversion "
                 "functions");
        }
        if (operator_name == "=") {
            fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
                 "operator= must be declared as a member function");
        }
        // RC-EXP-06 phase 2a: operator[] / operator() / operator-> are
        // member-only. A free declaration is rejected here instead of being
        // registered as a candidate.
        if (operator_name == "[]" || operator_name == "()" ||
            operator_name == "->") {
            fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
                 "operator" + operator_name +
                     " must be declared as a member function of a class");
        }
        FunctionDeclPtr function = parse_function(
            std::move(type), "operator" + operator_name, location, operator_name);
        TopDecl top;
        top.kind = TopKind::Function;
        top.location = location;
        top.function = std::move(function);
        program_.declarations.push_back(std::move(top));
        return;
    }
    if (explicit_prefix) {
        fail(location, "E_PARSE_UNSUPPORTED_EXPLICIT",
             "explicit is only supported on constructors and conversion "
             "functions");
    }
    const Token& name = expect(TokenKind::Identifier, "expected declaration name");
    if (check(TokenKind::Scope)) {
        parse_out_of_line_return_definition(std::move(type), name.text, location);
        return;
    }
    if (check(TokenKind::LParen)) {
        // M1D-B2b: a top-level class-name declaration followed by '(' is a
        // direct-initialized class-object global (`C g(args);`) unless the
        // parenthesized list starts like a parameter list (`C f(int v)`,
        // `C f(C v)`, `C f()`). A type name cannot start an argument
        // expression, so the first-token test is unambiguous.
        const bool class_object_global =
            type && type->kind == TypeKind::Named &&
            class_names_.count(type->name) != 0 &&
            index_ + 1 < tokens_.size() &&
            tokens_[index_ + 1].kind != TokenKind::RParen &&
            !is_type_token_at(index_ + 1);
        if (!class_object_global) {
            FunctionDeclPtr function = parse_function(std::move(type), name.text, location);
            TopDecl top;
            top.kind = TopKind::Function;
            top.location = location;
            top.function = std::move(function);
            program_.declarations.push_back(std::move(top));
            return;
        }
    }

    VariableDeclPtr variable = parse_variable(std::move(type), name.text, location, true, true,
                                              true);
    TopDecl top;
    top.kind = TopKind::Variable;
    top.location = location;
    top.variable = std::move(variable);
    program_.declarations.push_back(std::move(top));
}

void Parser::parse_struct() {
    expect(TokenKind::KwStruct, "expected 'struct'");
    const Token& name = expect(TokenKind::Identifier, "expected struct name");
    const std::string qualified = qualify_name(name.text);
    type_names_.insert(qualified);
    auto decl = std::make_shared<StructDecl>();
    decl->name = qualified;
    decl->location = name.location;

    if (match(TokenKind::Semicolon)) {
        TopDecl top;
        top.kind = TopKind::Struct;
        top.location = decl->location;
        top.struct_decl = decl;
        program_.declarations.push_back(std::move(top));
        return;
    }

    decl->complete = true;
    if (check(TokenKind::Colon)) {
        consume();
        // RC-CLS-01/RC-CLS-05: struct inheritance is implicit public; access
        // specifiers and virtual bases are not part of the form.
        if (check(TokenKind::KwPublic) || check(TokenKind::KwPrivate) ||
            check(TokenKind::KwProtected)) {
            fail(current().location, "E_PARSE_UNSUPPORTED_INHERITANCE",
                 "struct inheritance is implicitly public; do not write an "
                 "access specifier");
        }
        if (check(TokenKind::Identifier) && current().text == "virtual") {
            fail(current().location, "E_PARSE_UNSUPPORTED_INHERITANCE",
                 "virtual base classes are not supported for structs");
        }
        if (!check(TokenKind::Identifier)) {
            fail(current().location, "E_PARSE_UNSUPPORTED_INHERITANCE",
                 "expected a base struct name after ':'");
        }
        std::string base_text = consume().text;
        while (match(TokenKind::Scope)) {
            const Token& part = expect(TokenKind::Identifier,
                                       "expected base struct name after '::'");
            base_text += "::";
            base_text += part.text;
        }
        decl->has_base = true;
        decl->base_name = qualify_name(base_text);
        if (check(TokenKind::Comma)) {
            fail(current().location, "E_PARSE_UNSUPPORTED_INHERITANCE",
                 "multiple inheritance is not supported; a struct has one base");
        }
    }
    expect(TokenKind::LBrace, "expected '{' after struct name");
    while (!check(TokenKind::RBrace)) {
        Field field;
        field.location = current().location;
        if (check(TokenKind::KwOperator)) {
            fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
                 "struct '" + decl->name +
                     "' has no member operators; structs only allow free-form "
                     "operator overloads");
        }
        field.type = parse_type();
        if (check(TokenKind::KwOperator)) {
            fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
                 "struct '" + decl->name +
                     "' has no member operators; structs only allow free-form "
                     "operator overloads");
        }
        const Token& field_name = expect(TokenKind::Identifier, "expected field name");
        field.name = field_name.text;
        if (field.type && field.type->kind == TypeKind::Named &&
            class_names_.count(field.type->name) != 0) {
            field.type = parse_declarator_array_suffix(std::move(field.type));
        }
        field.is_const = field.type->is_const;
        expect(TokenKind::Semicolon, "expected ';' after field");
        decl->fields.push_back(std::move(field));
    }
    expect(TokenKind::RBrace, "expected '}' after struct body");

    if (check(TokenKind::Semicolon)) {
        fail(current().location, "E_PARSE_STRUCT_SEMICOLON",
             "struct definitions do not take a trailing semicolon");
    }

    TopDecl top;
    top.kind = TopKind::Struct;
    top.location = decl->location;
    top.struct_decl = std::move(decl);
    complete_structs_.insert(qualified);
    program_.declarations.push_back(std::move(top));
}

void Parser::parse_enum() {
    expect(TokenKind::KwEnum, "expected 'enum'");
    const Token& name = expect(TokenKind::Identifier, "expected enum name");
    const std::string qualified = qualify_name(name.text);
    type_names_.insert(qualified);
    auto decl = std::make_shared<EnumDecl>();
    decl->name = qualified;
    decl->location = name.location;

    if (match(TokenKind::Semicolon)) {
        TopDecl top;
        top.kind = TopKind::Enum;
        top.location = decl->location;
        top.enum_decl = decl;
        program_.declarations.push_back(std::move(top));
        return;
    }

    decl->complete = true;
    expect(TokenKind::LBrace, "expected '{' after enum name");
    int64_t next_value = 0;
    bool next_value_available = true;
    bool first = true;
    while (!check(TokenKind::RBrace)) {
        if (!first) {
            expect(TokenKind::Comma, "expected ',' between enum members");
            if (check(TokenKind::RBrace)) break;
        }
        first = false;

        const Token& member_name = expect(TokenKind::Identifier, "expected enum member name");
        EnumMember member;
        member.name = member_name.text;
        member.location = member_name.location;
        bool explicit_value = false;
        if (match(TokenKind::Assign)) {
            bool negative = false;
            if (match(TokenKind::Minus)) negative = true;
            const Token& value = expect(TokenKind::IntLiteral, "expected integer enum value");
            if (value.is_int64_min_magnitude || value.is_uint64_literal) {
                fail(value.location, "E_LEX_BAD_NUMBER", "invalid integer literal");
            }
            member.value = negative ? -value.int_value : value.int_value;
            explicit_value = true;
        } else if (next_value_available) {
            member.value = next_value;
        } else {
            // The previous member was already INT64_MAX (or itself an
            // overflowing auto-increment). There is no representable next
            // value; mark it for the checker instead of overflowing int64_t.
            member.value_overflow = true;
        }
        if (explicit_value || !member.value_overflow) {
            if (member.value == std::numeric_limits<int64_t>::max()) {
                next_value_available = false;
            } else {
                next_value = member.value + 1;
                next_value_available = true;
            }
        }
        decl->members.push_back(std::move(member));
    }
    expect(TokenKind::RBrace, "expected '}' after enum body");

    if (check(TokenKind::Semicolon)) {
        fail(current().location, "E_PARSE_ENUM_SEMICOLON",
             "enum definitions do not take a trailing semicolon");
    }

    TopDecl top;
    top.kind = TopKind::Enum;
    top.location = decl->location;
    top.enum_decl = std::move(decl);
    program_.declarations.push_back(std::move(top));
}

void Parser::parse_type_decl() {
    expect(TokenKind::KwType, "expected 'type'");
    const Token& name = expect(TokenKind::Identifier, "expected type name");
    const std::string qualified = qualify_name(name.text);
    type_names_.insert(qualified);

    auto decl = std::make_shared<TypeDecl>();
    decl->name = qualified;
    decl->location = name.location;

    if (match(TokenKind::Semicolon)) {
        decl->complete = false;
        TopDecl top;
        top.kind = TopKind::Type;
        top.location = decl->location;
        top.type_decl = std::move(decl);
        program_.declarations.push_back(std::move(top));
        return;
    }

    decl->underlying = parse_type();
    decl->complete = true;
    if (check(TokenKind::Semicolon)) {
        fail(current().location, "E_PARSE_TYPE_SEMICOLON",
             "type definitions do not take a trailing semicolon");
    }

    TopDecl top;
    top.kind = TopKind::Type;
    top.location = decl->location;
    top.type_decl = std::move(decl);
    program_.declarations.push_back(std::move(top));
}

bool Parser::target_is_type_name(const std::string& target) const {
    return !lookup_type_name(target).empty();
}

bool Parser::type_expression_is_class(const TypePtr& type) const {
    if (!type) return false;
    return type->kind == TypeKind::Named && class_names_.count(type->name) != 0;
}

void Parser::record_alias_type_name(const std::string& alias_name,
                                    bool qualify_alias, bool prefer_plain,
                                    bool class_target) {
    const std::string full = qualify_alias ? qualify_name(alias_name) : alias_name;
    type_names_.insert(full);
    if (prefer_plain) {
        // Block/class scope: the plain spelling must win over any same-named
        // namespace-qualified type.
        preferred_type_names_[alias_name] = alias_name;
    }
    if (class_target) {
        class_names_.insert(full);
        if (prefer_plain) class_names_.insert(alias_name);
    }
}

void Parser::record_namespace_type_imports(const std::string& target_namespace,
                                            bool prefer_plain) {
    // Candidate absolute spellings of the imported namespace, innermost first.
    std::vector<std::string> candidates;
    if (!namespace_stack_.empty()) {
        std::string prefix;
        for (std::size_t count = namespace_stack_.size(); count > 0; --count) {
            prefix.clear();
            for (std::size_t i = 0; i < count; ++i) {
                if (!prefix.empty()) prefix += "::";
                prefix += namespace_stack_[i];
            }
            candidates.push_back(prefix + "::" + target_namespace);
        }
    }
    candidates.push_back(target_namespace);
    std::vector<std::string> added;
    for (const std::string& candidate : candidates) {
        const std::string prefix = candidate + "::";
        for (const std::string& type_name : type_names_) {
            if (type_name.compare(0, prefix.size(), prefix) != 0) continue;
            const std::string remainder = type_name.substr(prefix.size());
            if (remainder.empty()) continue;
            added.push_back(remainder);
        }
    }
    // `using A::B;` also introduces the name B as a namespace alias, so
    // `B::T` must parse as a type spelling for B's members.
    const std::size_t separator = target_namespace.rfind("::");
    const std::string visible_name =
        separator == std::string::npos ? target_namespace
                                       : target_namespace.substr(separator + 2);
    std::vector<std::string> visible;
    if (!visible_name.empty()) {
        for (const std::string& remainder : added) {
            visible.push_back(visible_name + "::" + remainder);
        }
    }
    for (const std::string& remainder : added) {
        type_names_.insert(remainder);
        if (prefer_plain) preferred_type_names_[remainder] = remainder;
    }
    for (const std::string& name : visible) {
        type_names_.insert(name);
        if (prefer_plain) preferred_type_names_[name] = name;
    }
}

UsingDeclPtr Parser::parse_using_decl(bool qualify_alias) {
    expect(TokenKind::KwUsing, "expected 'using'");
    if (check(TokenKind::KwNamespace)) {
        fail(current().location, "E_PARSE_USING_NAMESPACE",
             "using namespace is not supported; write 'using <namespace>;' to "
             "bring a namespace's names into scope");
    }
    const SourceLocation location = current().location;
    std::string name;
    std::size_t end = 0;
    if (!qualified_name_ahead(index_, name, end)) {
        fail(current().location, "E_PARSE_EXPECTED_DECLARATION",
             "expected a name after 'using'");
    }
    index_ = end;
    if (check(TokenKind::Assign)) {
        fail(current().location, "E_PARSE_USING_EQUAL",
             "using does not use '='; write 'using <alias> <type>;'");
    }
    auto decl = std::make_shared<UsingDecl>();
    decl->location = location;
    decl->namespace_prefix = current_namespace();
    bool alias_form = false;
    if (!check(TokenKind::Semicolon)) {
        if (!is_current_type_start() && !check(TokenKind::LParen)) {
            fail(current().location, "E_PARSE_EXPECTED_TYPE",
                 "expected a type after the using alias name, or ';' for an "
                 "importing using-declaration");
        }
        alias_form = true;
        decl->is_alias_form = true;
        decl->target_type = parse_type();
    }
    if (!alias_form) {
        expect(TokenKind::Semicolon, "expected ';' after using declaration");
    } else {
        expect(TokenKind::Semicolon, "expected ';' after using alias");
    }
    decl->name = qualify_alias ? qualify_name(name) : name;
    if (alias_form) {
        decl->is_alias_form = true;
        record_alias_type_name(name, qualify_alias, !qualify_alias,
                               type_expression_is_class(decl->target_type));
    } else {
        decl->target_name = name;
        decl->is_alias_form = false;
        // Register the local name when the target is a type so later
        // declarations parse it. The semantic checker resolves the target.
        if (target_is_type_name(name)) {
            const std::string resolved = lookup_type_name(name);
            const std::size_t separator = name.rfind("::");
            const std::string local =
                separator == std::string::npos ? name : name.substr(separator + 2);
            record_alias_type_name(local, qualify_alias, !qualify_alias,
                                   class_names_.count(resolved) != 0);
        } else {
            record_namespace_type_imports(name, !qualify_alias);
        }
    }
    return decl;
}

AliasDeclPtr Parser::parse_alias_decl(bool qualify_alias) {
    expect(TokenKind::KwAlias, "expected 'alias'");
    const SourceLocation location = current().location;
    const Token& alias_name = expect(TokenKind::Identifier, "expected alias name");
    std::string target;
    std::size_t end = 0;
    // Destructor and operator targets are parsed so the checker can reject
    // them with a stable semantic diagnostic instead of a parse error.
    if (check(TokenKind::KwOperator)) {
        const std::string symbol = parse_operator_name();
        target = "operator" +
                 (symbol == kConversionOperatorMarker ? std::string() : symbol);
    } else if (check(TokenKind::Tilde)) {
        consume();
        const Token& name = expect(TokenKind::Identifier,
                                   "expected destructor name after '~'");
        target = "~" + name.text;
    } else {
        if (!qualified_name_ahead(index_, target, end)) {
            fail(current().location, "E_PARSE_ALIAS_TARGET",
                 "alias target must be an identifier or qualified name; type "
                 "expressions use 'using <alias> <type>;'");
        }
        index_ = end;
        if (check(TokenKind::Scope) &&
            (peek(1).kind == TokenKind::Tilde ||
             peek(1).kind == TokenKind::KwOperator)) {
            consume();  // '::'
            if (match(TokenKind::Tilde)) {
                const Token& name = expect(TokenKind::Identifier,
                                           "expected destructor name after '~'");
                target += "::~" + name.text;
            } else {
                const std::string symbol = parse_operator_name();
                target += "::operator" +
                          (symbol == kConversionOperatorMarker ? std::string()
                                                               : symbol);
            }
        }
    }
    auto decl = std::make_shared<AliasDecl>();
    decl->location = location;
    decl->name = qualify_alias ? qualify_name(alias_name.text) : alias_name.text;
    decl->namespace_prefix = current_namespace();
    decl->target = target;
    if (check(TokenKind::LParen)) {
        decl->has_signature = true;
        consume();
        if (!check(TokenKind::RParen)) {
            while (true) {
                if (check(TokenKind::Dot)) {
                    fail(current().location, "E_PARSE_ALIAS_VARIADIC",
                         "C-style variadic alias signatures ('...') are staged; "
                         "C varargs are not supported yet");
                }
                TypePtr param = parse_type();
                if (check(TokenKind::Identifier)) {
                    fail(current().location, "E_PARSE_ALIAS_SIGNATURE",
                         "an alias signature lists parameter types only; names "
                         "and defaults are not allowed");
                }
                decl->signature.params.push_back(std::move(param));
                if (!match(TokenKind::Comma)) break;
            }
        }
        expect(TokenKind::RParen, "expected ')' after alias signature");
        if (match(TokenKind::KwConst)) decl->signature.is_const = true;
    }
    expect(TokenKind::Semicolon, "expected ';' after alias declaration");
    // Alias to a type name makes the alias a type spelling for the parser.
    if (!decl->has_signature && target_is_type_name(target)) {
        record_alias_type_name(alias_name.text, qualify_alias, !qualify_alias,
                               class_names_.count(lookup_type_name(target)) != 0);
    }
    return decl;
}

void Parser::parse_using(bool qualify_alias) {
    auto decl = parse_using_decl(qualify_alias);
    TopDecl top;
    top.kind = TopKind::Using;
    top.location = decl->location;
    top.using_decl = std::move(decl);
    program_.declarations.push_back(std::move(top));
}

void Parser::parse_alias(bool qualify_alias) {
    auto decl = parse_alias_decl(qualify_alias);
    TopDecl top;
    top.kind = TopKind::Alias;
    top.location = decl->location;
    top.alias_decl = std::move(decl);
    program_.declarations.push_back(std::move(top));
}

StmtPtr Parser::parse_using_statement() {
    auto decl = parse_using_decl(false);
    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::Using;
    stmt->location = decl->location;
    stmt->using_decl = std::move(decl);
    return stmt;
}

StmtPtr Parser::parse_alias_statement() {
    auto decl = parse_alias_decl(false);
    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::Alias;
    stmt->location = decl->location;
    stmt->alias_decl = std::move(decl);
    return stmt;
}

bool Parser::out_of_line_definition_ahead() const {
    std::size_t i = index_;
    if (i >= tokens_.size() || tokens_[i].kind != TokenKind::Identifier) return false;
    std::string name = tokens_[i].text;
    ++i;
    bool destructor = false;
    while (i + 1 < tokens_.size() && tokens_[i].kind == TokenKind::Scope) {
        if (tokens_[i + 1].kind == TokenKind::Tilde) {
            destructor = true;
            i += 2;
            if (i < tokens_.size() && tokens_[i].kind == TokenKind::Identifier) {
                name += "::~";
                name += tokens_[i].text;
                ++i;
            }
            break;
        }
        if (tokens_[i + 1].kind != TokenKind::Identifier) break;
        name += "::";
        name += tokens_[i + 1].text;
        i += 2;
    }
    if (i < tokens_.size() && tokens_[i].kind == TokenKind::LParen) {
        // A qualified name with a parameter list and no return type is an
        // out-of-line constructor/destructor (or a malformed member function).
        return destructor || name.find("::") != std::string::npos;
    }
    // A further scope qualifier directly after the first name means an
    // out-of-line member definition such as `int C::f()` (detected again
    // after the return type and first name are consumed).
    return i < tokens_.size() && tokens_[i].kind == TokenKind::Scope;
}

std::string Parser::parse_operator_name() {
    expect(TokenKind::KwOperator, "expected 'operator'");
    std::string symbol;
    if (operator_name_symbol(current().kind, symbol)) {
        consume();
        return symbol;
    }
    switch (current().kind) {
    case TokenKind::LBracket:
        // RC-EXP-06 phase 2a: `operator[]`. The matching `]` is part of the
        // operator spelling, not a declarator suffix.
        if (peek(1).kind == TokenKind::RBracket) {
            consume();
            consume();
            return "[]";
        }
        fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
             "operator[] must be written as 'operator[]'");
    case TokenKind::LParen:
        // `operator()` is the call operator only when the empty pair is
        // followed by its parameter list (`operator()(Args...)`). A member
        // conversion is `R operator() const` (the caller detects the missing
        // parameter list). A non-empty parenthesized list after `operator`
        // is the free conversion spelling `R operator(S)`: the source type is
        // the one parameter and the target is the declared return type.
        if (peek(1).kind == TokenKind::RParen) {
            consume();
            consume();
            return "()";
        }
        return kConversionOperatorMarker;
    case TokenKind::Arrow:
        // RC-EXP-06 phase 2a: `operator->`.
        consume();
        return "->";
    case TokenKind::Comma:
        fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
             "operator, cannot be overloaded");
    case TokenKind::AndAnd:
        fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
             "operator&& cannot be overloaded");
    case TokenKind::OrOr:
        fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
             "operator|| cannot be overloaded");
    case TokenKind::KwNew:
        fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
             "operator new cannot be overloaded");
    case TokenKind::KwDelete:
        fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
             "operator delete cannot be overloaded");
    default:
        fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
             "a conversion function is written 'R operator() const' (member) "
             "or 'R operator(S)' (free); the target type is the return type, "
             "not a type written after 'operator'");
    }
}

void Parser::parse_parameter_list(const FunctionDeclPtr& function) {
    expect(TokenKind::LParen, "expected '(' after function name");
    if (!check(TokenKind::RParen)) {
        while (true) {
            Param param;
            param.location = current().location;
            param.type = parse_type();
            if (param.type->kind == TypeKind::Void) {
                fail(param.location, "E_PARSE_VOID_PARAMETER",
                     "a parameter cannot have type void");
            }
            // RC-EXP-06: the postfix increment/decrement dummy parameter may
            // be unnamed (`operator++(int)`), and any other parameter may omit
            // its name too, including before a default argument
            // (`operator()(int = 5)`, `C(const C&) = delete;`). Synthetic names
            // keep the rest of the compiler (duplicate checks, local binding,
            // lowering) unchanged.
            if (function && !check(TokenKind::Identifier) &&
                (check(TokenKind::Comma) || check(TokenKind::RParen) ||
                 check(TokenKind::Assign))) {
                param.name = "$param" + std::to_string(function->params.size());
            } else {
                const Token& param_name =
                    expect(TokenKind::Identifier, "expected parameter name");
                param.name = param_name.text;
            }
            if (param.type && param.type->kind == TypeKind::Named &&
                class_names_.count(param.type->name) != 0) {
                param.type = parse_declarator_array_suffix(std::move(param.type));
            }
            if (match(TokenKind::Assign)) {
                param.default_value = parse_expression();
            }
            function->params.push_back(std::move(param));
            if (!match(TokenKind::Comma)) break;
        }
    }
    expect(TokenKind::RParen, "expected ')' after parameter list");
}

void Parser::parse_member_init_list(const FunctionDeclPtr& function,
                                    const ClassDeclPtr& decl) {
    expect(TokenKind::Colon, "expected ':' before member initializer list");
    do {
        MemberInit init;
        init.location = current().location;
        const Token& field = expect(TokenKind::Identifier,
                                    "expected field name in member initializer list");
        init.field = field.text;
        if (check(TokenKind::Scope)) {
            fail(current().location, "E_PARSE_MEMBER_INIT_BASE",
                 "base-class member initializers use 'Base(args)', not 'Base::...'");
        }
        if (decl && decl->has_base && init.field == decl->base_short_name) {
            init.is_base = true;
            expect(TokenKind::LParen, "expected '(' after base class name");
            if (!check(TokenKind::RParen)) {
                do {
                    init.args.push_back(parse_expression());
                    init.arg_present.push_back(1);
                } while (match(TokenKind::Comma));
            }
            expect(TokenKind::RParen, "expected ')' after base constructor arguments");
        } else {
            expect(TokenKind::LParen, "expected '(' after field name in member initializer list");
            // M1D-B2b: a class-typed field is initialized by a constructor
            // call with any number of arguments (`c(args...)`); scalar fields
            // keep the single-expression initializer. The field's declared
            // type may be written after the constructor, so the arity rule for
            // non-class fields is enforced after the whole class body is
            // parsed (parse_class).
            if (!check(TokenKind::RParen)) {
                do {
                    init.args.push_back(parse_expression());
                    init.arg_present.push_back(1);
                } while (match(TokenKind::Comma));
            }
            expect(TokenKind::RParen, "expected ')' after member initializer");
            if (init.args.size() == 1) init.value = init.args[0];
        }
        function->member_inits.push_back(std::move(init));
    } while (match(TokenKind::Comma));
}

void Parser::parse_class() {
    expect(TokenKind::KwClass, "expected 'class'");
    const Token& name = expect(TokenKind::Identifier, "expected class name");
    const std::string qualified = qualify_name(name.text);
    auto decl = std::make_shared<ClassDecl>();
    decl->name = qualified;
    decl->short_name = name.text;
    decl->location = name.location;
    type_names_.insert(qualified);
    class_names_.insert(qualified);

    if (match(TokenKind::Semicolon)) {
        // RC-DEC-01: `class C;` is a forward declaration. It introduces an
        // incomplete type; the one complete definition (if any) may follow at
        // top level/namespace scope. The parser records the declaration in
        // Program order and the checker validates multiplicity and kind.
        TopDecl top;
        top.kind = TopKind::Class;
        top.location = decl->location;
        top.class_decl = decl;
        program_.declarations.push_back(std::move(top));
        return;
    }
    decl->complete = true;
    if (check(TokenKind::Lt)) {
        fail(current().location, "E_PARSE_UNSUPPORTED_TEMPLATE",
             "class templates are not supported in M1C");
    }
    if (check(TokenKind::Identifier) && current().text == "final") {
        consume();
        decl->is_final = true;
    }
    if (check(TokenKind::Colon)) {
        consume();
        Access base_access = Access::Public;
        if (check(TokenKind::KwPublic) || check(TokenKind::KwPrivate) ||
            check(TokenKind::KwProtected)) {
            if (check(TokenKind::KwPrivate)) base_access = Access::Private;
            if (check(TokenKind::KwProtected)) base_access = Access::Protected;
            consume();
        }
        if (check(TokenKind::Identifier) && current().text == "virtual") {
            fail(current().location, "E_PARSE_UNSUPPORTED_INHERITANCE",
                 "virtual base classes are not supported in M1C");
        }
        if (!check(TokenKind::Identifier)) {
            fail(current().location, "E_PARSE_UNSUPPORTED_INHERITANCE",
                 "expected a base class name after ':'");
        }
        std::string base_text = consume().text;
        while (match(TokenKind::Scope)) {
            const Token& part = expect(TokenKind::Identifier,
                                       "expected base class name after '::'");
            base_text += "::";
            base_text += part.text;
        }
        decl->has_base = true;
        decl->base_name = qualify_name(base_text);
        const std::size_t separator = base_text.rfind("::");
        decl->base_short_name =
            separator == std::string::npos ? base_text : base_text.substr(separator + 2);
        decl->base_access = base_access;
        if (check(TokenKind::Comma)) {
            fail(current().location, "E_PARSE_UNSUPPORTED_INHERITANCE",
                 "multiple inheritance is not supported; M1C supports one base class");
        }
    }
    expect(TokenKind::LBrace, "expected '{' after class name");
    // RC-DEC-08: class-scope using/alias type names are visible only inside
    // the class body. Snapshot the parser's type-name state around the body.
    const std::unordered_set<std::string> saved_type_names = type_names_;
    const std::unordered_map<std::string, std::string> saved_preferred_types =
        preferred_type_names_;
    const std::unordered_set<std::string> saved_class_names = class_names_;
    parse_class_members(decl, Access::Public, true);
    expect(TokenKind::RBrace, "expected '}' after class body");
    type_names_ = saved_type_names;
    preferred_type_names_ = saved_preferred_types;
    class_names_ = saved_class_names;
    // M1D-B2b: a scalar/reference field member initializer keeps the single
    // expression form; only a class-typed field parses a constructor argument
    // list. Field declarations may follow the constructor, so this is checked
    // after the whole class body is known.
    for (const FunctionDeclPtr& ctor : decl->ctors) {
        validate_constructor_member_inits(decl, ctor);
    }
    if (check(TokenKind::Semicolon)) {
        fail(current().location, "E_PARSE_CLASS_SEMICOLON",
             "class definitions do not take a trailing semicolon");
    }

    TopDecl top;
    top.kind = TopKind::Class;
    top.location = decl->location;
    top.class_decl = std::move(decl);
    complete_classes_[qualified] = top.class_decl;
    program_.declarations.push_back(std::move(top));
}

void Parser::validate_constructor_member_inits(const ClassDeclPtr& decl,
                                               const FunctionDeclPtr& ctor) {
    if (!decl || !ctor) return;
    for (const MemberInit& init : ctor->member_inits) {
        if (init.is_base) continue;
        const Field* declared = nullptr;
        for (const Field& candidate : decl->fields) {
            if (candidate.name == init.field) {
                declared = &candidate;
                break;
            }
        }
        if (!declared) continue;
        TypePtr type = declared->type;
        while (type && type->kind == TypeKind::Array) type = type->element;
        const bool class_field =
            type && type->kind == TypeKind::Named &&
            class_names_.count(type->name) != 0;
        if (class_field) continue;
        if (init.args.size() != 1) {
            fail(init.location, "E_PARSE_MEMBER_INIT_ARITY",
                 "a field member initializer must have exactly one argument in M1C");
        }
    }
}

ClassDeclPtr Parser::resolve_out_of_line_class(const std::string& class_path,
                                               const SourceLocation& location,
                                               bool& is_struct) {
    is_struct = false;
    std::vector<std::string> candidates;
    for (int count = static_cast<int>(namespace_stack_.size()); count >= 0; --count) {
        std::string prefix;
        for (int i = 0; i < count; ++i) {
            if (!prefix.empty()) prefix += "::";
            prefix += namespace_stack_[static_cast<std::size_t>(i)];
        }
        if (prefix.empty()) {
            candidates.push_back(class_path);
        } else {
            candidates.push_back(prefix + "::" + class_path);
        }
    }
    if (class_path.find("::") != std::string::npos) candidates.push_back(class_path);
    for (const std::string& candidate : candidates) {
        auto found = complete_classes_.find(candidate);
        if (found != complete_classes_.end()) return found->second;
    }
    for (const std::string& candidate : candidates) {
        if (complete_structs_.count(candidate) != 0) {
            is_struct = true;
            fail(location, "E_SEMA_MEMBER_STRUCT",
                 "struct '" + candidate +
                     "' has no member functions; structs are fields-only");
        }
    }
    for (const std::string& candidate : candidates) {
        if (type_names_.count(candidate) != 0) {
            fail(location, "E_SEMA_INCOMPLETE_TYPE",
                 "out-of-line definition of '" + candidate +
                     "' requires the complete class definition first");
        }
    }
    for (const std::string& candidate : candidates) {
        if (program_.namespaces.count(candidate) != 0) {
            fail(location, "E_PARSE_UNSUPPORTED_OUT_OF_LINE",
                 "out-of-line definitions are only supported for class members; "
                 "namespace-scope free function definitions are not supported");
        }
    }
    fail(location, "E_PARSE_UNSUPPORTED_OUT_OF_LINE",
         "out-of-line definition does not name a complete class: '" + class_path + "'");
}

void Parser::parse_out_of_line_definition() {
    const SourceLocation location = current().location;
    std::vector<std::string> parts;
    parts.push_back(expect(TokenKind::Identifier,
                           "expected class name in out-of-line definition").text);
    bool destructor = false;
    std::string destructor_name;
    bool operator_ahead = false;
    while (check(TokenKind::Scope)) {
        if (peek(1).kind == TokenKind::Tilde) {
            consume();
            consume();
            const Token& dtor_name =
                expect(TokenKind::Identifier, "expected destructor name");
            destructor = true;
            destructor_name = dtor_name.text;
            break;
        }
        if (peek(1).kind == TokenKind::KwOperator) {
            consume();
            operator_ahead = true;
            break;
        }
        if (peek(1).kind != TokenKind::Identifier) {
            fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                 "expected a class or member name after '::'");
        }
        consume();
        parts.push_back(consume().text);
    }
    auto join_parts = [](const std::vector<std::string>& values,
                         std::size_t count) {
        std::string result;
        for (std::size_t i = 0; i < count && i < values.size(); ++i) {
            if (!result.empty()) result += "::";
            result += values[i];
        }
        return result;
    };
    auto push_definition = [&](FunctionDeclPtr function) {
        TopDecl top;
        top.kind = TopKind::Function;
        top.location = function->location;
        top.function = std::move(function);
        program_.declarations.push_back(std::move(top));
    };
    auto require_body = [&](const FunctionDeclPtr& function, const std::string& what) {
        if (check(TokenKind::Assign) || check(TokenKind::Semicolon) ||
            check(TokenKind::Colon)) {
            fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                 what + " must be defined with a body; '= delete' and '= 0' belong "
                 "only on the in-class declaration");
        }
        if (!check(TokenKind::LBrace)) {
            fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                 "expected " + what + " body");
        }
        StmtPtr block = parse_block();
        function->has_body = true;
        function->body = std::move(block->statements);
    };
    auto reject_definition_specifiers = [&]() {
        if (check(TokenKind::Identifier)) {
            const std::string& text = current().text;
            if (text == "override" || text == "final" || text == "noexcept") {
                fail(current().location, "E_PARSE_UNSUPPORTED_CLASS_MEMBER",
                     "'" + text +
                         "' is written on the in-class declaration, not on the "
                         "out-of-line definition");
            }
        }
    };

    if (operator_ahead) {
        const std::string class_path = join_parts(parts, parts.size());
        bool is_struct = false;
        ClassDeclPtr decl = resolve_out_of_line_class(class_path, location, is_struct);
        consume();  // `operator`
        // The target type stops before the parameter-list `()`: parse_new_type
        // accepts pointer/reference targets without treating `()` as a
        // function-type suffix.
        TypePtr target = parse_new_type();
        expect(TokenKind::LParen, "expected '(' after conversion target");
        if (!check(TokenKind::RParen)) {
            fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                 "a conversion function definition takes no parameters");
        }
        expect(TokenKind::RParen, "expected ')' after conversion function");
        auto function = std::make_shared<FunctionDecl>();
        function->return_type = std::move(target);
        function->name = "operator";
        function->namespace_prefix = current_namespace();
        function->is_method = true;
        function->is_operator = true;
        function->is_conversion = true;
        function->is_out_of_line = true;
        function->owner_class = decl->name;
        function->location = location;
        if (match(TokenKind::KwConst)) function->is_const_method = true;
        reject_definition_specifiers();
        require_body(function, "conversion function definition");
        push_definition(std::move(function));
        return;
    }

    if (destructor) {
        const std::string class_path = join_parts(parts, parts.size());
        bool is_struct = false;
        ClassDeclPtr decl = resolve_out_of_line_class(class_path, location, is_struct);
        if (destructor_name != decl->short_name) {
            fail(location, "E_PARSE_DESTRUCTOR_NAME",
                 "destructor name must match the class name");
        }
        auto function = std::make_shared<FunctionDecl>();
        function->return_type = makeScalar(TypeKind::Void);
        function->name = "~" + destructor_name;
        function->namespace_prefix = current_namespace();
        function->is_method = true;
        function->is_destructor = true;
        function->is_out_of_line = true;
        function->owner_class = decl->name;
        function->location = location;
        expect(TokenKind::LParen, "expected '(' after destructor name");
        if (!check(TokenKind::RParen)) {
            fail(current().location, "E_PARSE_DESTRUCTOR_PARAMETERS",
                 "a destructor has no parameters in M1C");
        }
        expect(TokenKind::RParen, "expected ')' after destructor parameter list");
        reject_definition_specifiers();
        require_body(function, "destructor definition");
        push_definition(std::move(function));
        return;
    }

    if (parts.size() < 2) {
        fail(location, "E_PARSE_EXPECTED_FUNCTION_BODY",
             "expected a member name after '::' in out-of-line definition");
    }
    const std::string member_name = parts.back();
    parts.pop_back();
    const std::string class_path = join_parts(parts, parts.size());
    bool is_struct = false;
    ClassDeclPtr decl = resolve_out_of_line_class(class_path, location, is_struct);
    if (member_name != decl->short_name) {
        fail(location, "E_PARSE_EXPECTED_TYPE",
             "missing return type before out-of-line member definition '" +
                 class_path + "::" + member_name + "'");
    }
    auto function = std::make_shared<FunctionDecl>();
    function->return_type = makeScalar(TypeKind::Void);
    function->name = member_name;
    function->namespace_prefix = current_namespace();
    function->is_method = true;
    function->is_constructor = true;
    function->is_out_of_line = true;
    function->owner_class = decl->name;
    function->location = location;
    parse_parameter_list(function);
    if (check(TokenKind::KwConst)) {
        fail(current().location, "E_PARSE_CONSTRUCTOR_QUALIFIER",
             "a constructor cannot be declared const in M1A");
    }
    if (check(TokenKind::Identifier)) {
        const std::string& text = current().text;
        if (text == "override" || text == "final" || text == "noexcept") {
            fail(current().location, "E_PARSE_UNSUPPORTED_VIRTUAL",
                 "override/final/noexcept on constructors are not supported in M1A");
        }
    }
    if (check(TokenKind::Colon)) parse_member_init_list(function, decl);
    require_body(function, "constructor definition");
    validate_constructor_member_inits(decl, function);
    push_definition(std::move(function));
}

void Parser::parse_out_of_line_return_definition(TypePtr return_type,
                                                 const std::string& first_name,
                                                 const SourceLocation& location) {
    std::vector<std::string> parts;
    parts.push_back(first_name);
    bool operator_ahead = false;
    while (check(TokenKind::Scope)) {
        if (peek(1).kind == TokenKind::KwOperator) {
            consume();
            operator_ahead = true;
            break;
        }
        if (peek(1).kind == TokenKind::Tilde) {
            consume();
            fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                 "a destructor definition has no return type");
        }
        if (peek(1).kind != TokenKind::Identifier) {
            fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                 "expected a class or member name after '::'");
        }
        consume();
        parts.push_back(consume().text);
    }
    auto join_parts = [](const std::vector<std::string>& values,
                         std::size_t count) {
        std::string result;
        for (std::size_t i = 0; i < count && i < values.size(); ++i) {
            if (!result.empty()) result += "::";
            result += values[i];
        }
        return result;
    };
    auto push_definition = [&](FunctionDeclPtr function) {
        TopDecl top;
        top.kind = TopKind::Function;
        top.location = function->location;
        top.function = std::move(function);
        program_.declarations.push_back(std::move(top));
    };
    auto require_body = [&](const FunctionDeclPtr& function, const std::string& what) {
        if (check(TokenKind::Assign) || check(TokenKind::Semicolon) ||
            check(TokenKind::Colon)) {
            fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                 what + " must be defined with a body; '= delete' and '= 0' belong "
                 "only on the in-class declaration");
        }
        if (!check(TokenKind::LBrace)) {
            fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                 "expected " + what + " body");
        }
        StmtPtr block = parse_block();
        function->has_body = true;
        function->body = std::move(block->statements);
    };
    auto reject_definition_specifiers = [&]() {
        if (check(TokenKind::Identifier)) {
            const std::string& text = current().text;
            if (text == "override" || text == "final" || text == "noexcept") {
                fail(current().location, "E_PARSE_UNSUPPORTED_CLASS_MEMBER",
                     "'" + text +
                         "' is written on the in-class declaration, not on the "
                         "out-of-line definition");
            }
        }
    };

    if (operator_ahead) {
        const std::string class_path = join_parts(parts, parts.size());
        bool is_struct = false;
        ClassDeclPtr decl = resolve_out_of_line_class(class_path, location, is_struct);
        std::string operator_name = parse_operator_name();
        if (operator_name == kConversionOperatorMarker) {
            fail(location, "E_PARSE_UNSUPPORTED_OPERATOR",
                 "a member conversion definition is written 'C::operator R() const' "
                 "with no return type before the qualified name");
        }
        auto function = std::make_shared<FunctionDecl>();
        function->return_type = std::move(return_type);
        function->namespace_prefix = current_namespace();
        function->is_method = true;
        function->is_operator = true;
        function->is_out_of_line = true;
        function->owner_class = decl->name;
        function->location = location;
        if (operator_name == "()" && !check(TokenKind::LParen)) {
            // In-class-style conversion spelling after a return type:
            // `R C::operator() const`.
            function->name = "operator";
            function->operator_name.clear();
            function->is_conversion = true;
            if (match(TokenKind::KwConst)) function->is_const_method = true;
            reject_definition_specifiers();
            require_body(function, "conversion function definition");
            push_definition(std::move(function));
            return;
        }
        function->name = operator_name == "=" ? "operator=" : "operator" + operator_name;
        function->operator_name = operator_name;
        function->is_operator_assign = operator_name == "=";
        parse_parameter_list(function);
        if (match(TokenKind::KwConst)) function->is_const_method = true;
        reject_definition_specifiers();
        require_body(function, "member operator definition");
        push_definition(std::move(function));
        return;
    }

    if (parts.size() < 2) {
        fail(location, "E_PARSE_EXPECTED_FUNCTION_BODY",
             "expected a member name after '::' in out-of-line definition");
    }
    const std::string member_name = parts.back();
    parts.pop_back();
    const std::string class_path = join_parts(parts, parts.size());
    bool is_struct = false;
    ClassDeclPtr decl = resolve_out_of_line_class(class_path, location, is_struct);
    if (member_name == decl->short_name) {
        fail(location, "E_PARSE_EXPECTED_FUNCTION_BODY",
             "constructor and destructor definitions are written without a return "
             "type");
    }
    auto function = std::make_shared<FunctionDecl>();
    function->return_type = std::move(return_type);
    function->name = member_name;
    function->namespace_prefix = current_namespace();
    function->is_method = true;
    function->is_out_of_line = true;
    function->owner_class = decl->name;
    function->location = location;
    parse_parameter_list(function);
    if (match(TokenKind::KwConst)) function->is_const_method = true;
    reject_definition_specifiers();
    require_body(function, "member function definition");
    push_definition(std::move(function));
}

void Parser::parse_class_members(ClassDeclPtr decl, Access access, bool allow_access_blocks) {
    while (!check(TokenKind::RBrace) && !check(TokenKind::End)) {
        if (check(TokenKind::KwPublic) || check(TokenKind::KwPrivate) ||
            check(TokenKind::KwProtected)) {
            if (!allow_access_blocks) {
                fail(current().location, "E_PARSE_ACCESS_NESTED",
                     "access blocks cannot be nested in M1A");
            }
            Access block_access = Access::Public;
            if (check(TokenKind::KwPrivate)) block_access = Access::Private;
            if (check(TokenKind::KwProtected)) block_access = Access::Protected;
            consume();
            if (check(TokenKind::Colon)) {
                fail(current().location, "E_PARSE_ACCESS_BLOCK",
                     "RC access control uses access blocks: public { ... }, private { ... }, protected { ... }");
            }
            expect(TokenKind::LBrace, "expected '{' after access specifier");
            parse_class_members(decl, block_access, false);
            expect(TokenKind::RBrace, "expected '}' after access block");
            continue;
        }
        parse_class_member(decl, access);
    }
    if (check(TokenKind::End)) {
        fail(current().location, "E_PARSE_UNTERMINATED_BLOCK",
             "expected '}' before end of file");
    }
}

void Parser::parse_class_member(ClassDeclPtr decl, Access access) {
    const SourceLocation location = current().location;

    switch (current().kind) {
    case TokenKind::KwStatic:
        fail(location, "E_PARSE_UNSUPPORTED_STATIC",
             "static members are not supported in M1A");
    case TokenKind::KwTemplate:
        fail(location, "E_PARSE_UNSUPPORTED_TEMPLATE",
             "member templates are not supported in M1A");
    case TokenKind::KwOperator:
        if (is_type_token_at(index_ + 1)) break;  // `operator R() const`
        fail(location, "E_PARSE_UNSUPPORTED_OPERATOR",
             "operators without an explicit return type are still staged; "
             "declare an operator as 'R operator@(args)'");
    case TokenKind::KwUsing:
        decl->usings.push_back(parse_using_decl(false));
        return;
    case TokenKind::KwAlias:
        decl->aliases.push_back(parse_alias_decl(false));
        return;
    case TokenKind::KwClass:
    case TokenKind::KwStruct:
    case TokenKind::KwEnum:
    case TokenKind::KwType:
    case TokenKind::KwNamespace:
        fail(location, "E_PARSE_UNSUPPORTED_NESTED_TYPE",
             "nested type declarations are not supported in M1A");
    default:
        break;
    }
    // RC-EXP-06 phase 2b: `explicit` is accepted on constructors and
    // conversion functions only; unsupported placements are rejected below.
    bool explicit_prefix = false;
    if (check(TokenKind::KwExplicit)) {
        explicit_prefix = true;
        consume();
    }
    bool virtual_prefix = false;
    if (check(TokenKind::Identifier) && current().text == "virtual") {
        virtual_prefix = true;
        consume();
        if (check(TokenKind::KwExplicit)) {
            explicit_prefix = true;
            consume();
        }
    }
    if (check(TokenKind::Identifier)) {
        const std::string& text = current().text;
        if (text == "override" || text == "final" || text == "friend" ||
            text == "typedef" || text == "mutable") {
            fail(location, "E_PARSE_UNSUPPORTED_CLASS_MEMBER",
                 "unsupported class member specifier '" + text + "' in M1C");
        }
    }

    // RC-CLS-04: member conversion functions without a leading return type:
    // `operator R() const;` (the C++-style spelling; `R operator() const` is
    // the existing target-as-return-type spelling and keeps working). The
    // target R follows `operator`; the receiver is the class itself.
    if (check(TokenKind::KwOperator) && is_type_token_at(index_ + 1)) {
        consume();  // `operator`
        // The target type stops before the parameter-list `()`.
        TypePtr target = parse_new_type();
        expect(TokenKind::LParen, "expected '(' after conversion target");
        if (!check(TokenKind::RParen)) {
            fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                 "a conversion function takes no parameters");
        }
        expect(TokenKind::RParen, "expected ')' after conversion function");
        auto function = std::make_shared<FunctionDecl>();
        function->return_type = std::move(target);
        function->name = "operator";
        function->namespace_prefix = current_namespace();
        function->is_method = true;
        function->is_virtual = virtual_prefix;
        function->is_operator = true;
        function->is_conversion = true;
        function->is_explicit = explicit_prefix;
        function->operator_name.clear();
        function->owner_class = decl->name;
        function->access = access;
        function->location = location;
        if (match(TokenKind::KwConst)) function->is_const_method = true;
        while (check(TokenKind::Identifier)) {
            const std::string& text = current().text;
            if (text == "override") {
                function->is_override = true;
                consume();
                continue;
            }
            if (text == "final") {
                function->is_final = true;
                consume();
                continue;
            }
            if (text == "noexcept") {
                fail(current().location, "E_PARSE_UNSUPPORTED_CLASS_MEMBER",
                     "noexcept is not supported in M1C");
            }
            break;
        }
        if (check(TokenKind::Assign)) {
            if (peek(1).kind == TokenKind::IntLiteral && peek(1).text == "0") {
                consume();
                consume();
                function->is_pure = true;
                if (!match(TokenKind::Semicolon)) {
                    fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                         "a pure virtual conversion function declaration ends with ';'");
                }
            } else if (peek(1).kind == TokenKind::KwDelete) {
                consume();
                consume();
                function->is_deleted = true;
                if (!match(TokenKind::Semicolon)) {
                    fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                         "a deleted conversion function declaration ends with ';'");
                }
            } else {
                fail(current().location, "E_PARSE_DELETED_FUNCTION",
                     "a conversion function cannot be defaulted");
            }
        } else if (check(TokenKind::Semicolon)) {
            consume();
        } else {
            if (!check(TokenKind::LBrace)) {
                fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                     "expected conversion function body");
            }
            StmtPtr block = parse_block();
            function->has_body = true;
            function->body = std::move(block->statements);
        }
        decl->methods.push_back(std::move(function));
        return;
    }

    if (check(TokenKind::Tilde)) {
        if (explicit_prefix) {
            fail(location, "E_PARSE_UNSUPPORTED_EXPLICIT",
                 "explicit cannot be applied to a destructor");
        }
        consume();
        const Token& dtor_name = expect(TokenKind::Identifier, "expected destructor name");
        if (dtor_name.text != decl->short_name) {
            fail(dtor_name.location, "E_PARSE_DESTRUCTOR_NAME",
                 "destructor name must match the class name");
        }
        expect(TokenKind::LParen, "expected '(' after destructor name");
        if (!check(TokenKind::RParen)) {
            fail(current().location, "E_PARSE_DESTRUCTOR_PARAMETERS",
                 "a destructor has no parameters in M1C");
        }
        expect(TokenKind::RParen, "expected ')' after destructor parameter list");
        auto function = std::make_shared<FunctionDecl>();
        function->return_type = makeScalar(TypeKind::Void);
        function->name = "~" + dtor_name.text;
        function->namespace_prefix = current_namespace();
        function->is_method = true;
        function->is_destructor = true;
        function->is_virtual = virtual_prefix;
        function->owner_class = decl->name;
        function->access = access;
        function->location = location;
        while (check(TokenKind::Identifier)) {
            const std::string& text = current().text;
            if (text == "override") {
                function->is_override = true;
                consume();
                continue;
            }
            if (text == "final") {
                function->is_final = true;
                consume();
                continue;
            }
            if (text == "noexcept") {
                fail(current().location, "E_PARSE_UNSUPPORTED_CLASS_MEMBER",
                     "noexcept is not supported in M1C");
            }
            break;
        }
        if (check(TokenKind::Assign)) {
            if (peek(1).kind == TokenKind::IntLiteral && peek(1).text == "0") {
                consume();
                consume();
                function->is_pure = true;
                if (!match(TokenKind::Semicolon)) {
                    fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                         "a pure virtual destructor declaration ends with ';'");
                }
            } else {
                fail(current().location, "E_PARSE_DELETED_FUNCTION",
                     "= delete / = default member declarations are not supported in M1C");
            }
        } else if (check(TokenKind::Semicolon)) {
            // RC-DEC-01: declaration-only member; an out-of-line definition
            // may follow the complete class.
            consume();
        } else {
            if (!check(TokenKind::LBrace)) {
                fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                     "expected destructor body");
            }
            StmtPtr block = parse_block();
            function->has_body = true;
            function->body = std::move(block->statements);
        }
        if (decl->dtor) {
            // RC-DEC-01: declarations may repeat before the one complete
            // definition. A destructor declaration may therefore be repeated
            // while no body has been given; the first declaration keeps the
            // identity and an inline body attaches to it. A declaration after
            // an inline definition and a second definition are errors.
            FunctionDeclPtr existing = decl->dtor;
            const bool existing_defined = existing->has_body || existing->is_deleted;
            const bool incoming_defined = function->has_body || function->is_deleted;
            if (existing->is_pure != function->is_pure) {
                fail(location, "E_SEMA_FUNCTION_REDEFINITION",
                     "destructor declarations of class '" + decl->short_name +
                         "' disagree on '= 0'");
            }
            if (existing_defined && incoming_defined) {
                fail(location, "E_SEMA_FUNCTION_REDEFINITION",
                     "duplicate destructor definition in class '" +
                         decl->short_name + "'");
            }
            if (existing_defined && !incoming_defined) {
                fail(location, "E_SEMA_DECL_AFTER_DEFINITION",
                     "destructor declaration after the destructor definition in "
                     "class '" + decl->short_name + "'");
            }
            if (incoming_defined && (existing->is_pure || function->is_pure)) {
                fail(location, "E_SEMA_PURE_WITH_BODY",
                     "a pure virtual destructor cannot have a body");
            }
            if (!existing_defined && incoming_defined) {
                function->is_virtual = function->is_virtual || existing->is_virtual;
                function->is_override = function->is_override || existing->is_override;
                function->is_final = function->is_final || existing->is_final;
                function->is_pure = function->is_pure || existing->is_pure;
                decl->dtor = std::move(function);
            } else {
                existing->is_virtual = existing->is_virtual || function->is_virtual;
                existing->is_override = existing->is_override || function->is_override;
                existing->is_final = existing->is_final || function->is_final;
                existing->is_pure = existing->is_pure || function->is_pure;
            }
            return;
        }
        decl->dtor = std::move(function);
        return;
    }

    if (check(TokenKind::Identifier) && current().text == decl->short_name &&
        peek(1).kind == TokenKind::LParen) {
        if (virtual_prefix) {
            fail(location, "E_SEMA_VIRTUAL_CONSTRUCTOR",
                 "a constructor cannot be virtual in M1C");
        }
        const Token& ctor_name = consume();
        auto function = std::make_shared<FunctionDecl>();
        function->return_type = makeScalar(TypeKind::Void);
        function->name = ctor_name.text;
        function->namespace_prefix = current_namespace();
        function->is_method = true;
        function->is_constructor = true;
        function->is_explicit = explicit_prefix;
        function->owner_class = decl->name;
        function->access = access;
        function->location = location;
        parse_parameter_list(function);
        if (check(TokenKind::KwConst)) {
            fail(current().location, "E_PARSE_CONSTRUCTOR_QUALIFIER",
                 "a constructor cannot be declared const in M1A");
        }
        if (check(TokenKind::Identifier)) {
            const std::string& text = current().text;
            if (text == "override" || text == "final" || text == "noexcept") {
                fail(current().location, "E_PARSE_UNSUPPORTED_VIRTUAL",
                     "override/final/noexcept on constructors are not supported in M1A");
            }
        }
        if (check(TokenKind::Colon)) parse_member_init_list(function, decl);
        if (check(TokenKind::Assign)) {
            // M1D-B2b: only the copy and move constructors (a single
            // reference parameter to this class) may be defined `= delete`.
            // `= default` remains unsupported, as does deleting any other
            // constructor.
            if (peek(1).kind == TokenKind::KwDelete) {
                bool special = false;
                if (function->params.size() == 1 &&
                    function->params[0].type &&
                    function->params[0].type->kind == TypeKind::Reference &&
                    function->params[0].type->element &&
                    function->params[0].type->element->kind ==
                        TypeKind::Named) {
                    const std::string& name =
                        function->params[0].type->element->name;
                    special = name == decl->short_name || name == decl->name;
                }
                if (!special) {
                    fail(current().location, "E_PARSE_DELETED_FUNCTION",
                         "= delete is only supported for the copy/move "
                         "constructor, copy/move assignment operator of a "
                         "class");
                }
                consume();
                consume();
                if (!match(TokenKind::Semicolon)) {
                    fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                         "a deleted constructor declaration ends with ';'");
                }
                function->is_deleted = true;
                decl->ctors.push_back(std::move(function));
                return;
            }
            fail(current().location, "E_PARSE_DELETED_FUNCTION",
                 "= default / = 0 member declarations are not supported in M1C");
        }
        if (check(TokenKind::Semicolon)) {
            // RC-DEC-01: declaration-only constructor; its definition may be
            // written out of line after the complete class.
            consume();
            decl->ctors.push_back(std::move(function));
            return;
        }
        if (!check(TokenKind::LBrace)) {
            fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                 "expected constructor body");
        }
        StmtPtr block = parse_block();
        function->has_body = true;
        function->body = std::move(block->statements);
        decl->ctors.push_back(std::move(function));
        return;
    }

    TypePtr type = parse_type();
    bool operator_assign = false;
    bool is_operator = false;
    std::string operator_name;
    std::string member_name;
    if (check(TokenKind::KwOperator)) {
        // RC-EXP-06 phase 1: member operators use `R operator@(Arg)`. The
        // special `operator=` keeps its dedicated special-member path.
        is_operator = true;
        operator_name = parse_operator_name();
        if (operator_name == kConversionOperatorMarker) {
            fail(location, "E_PARSE_UNSUPPORTED_OPERATOR",
                 "a member conversion function is written 'R operator() const'; "
                 "the source type is the receiver class, not a parameter, and "
                 "the target is the return type");
        }
        if (operator_name == "=") {
            operator_assign = true;
            member_name = "operator=";
        } else {
            member_name = "operator" + operator_name;
        }
    } else {
        const Token& name_token =
            expect(TokenKind::Identifier, "expected member name");
        member_name = name_token.text;
    }
    // RC-EXP-06 phase 2b: `R operator() const` (no parameter list after
    // operator()) is a member conversion function. The target is the return
    // type; the source is the receiver. The call operator keeps its explicit
    // parameter list (`R operator()(Args...)`).
    const bool is_conversion =
        is_operator && operator_name == "()" && !check(TokenKind::LParen);
    if (is_operator && !is_conversion && !check(TokenKind::LParen)) {
        fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
             operator_assign ? "expected '(' after 'operator='"
                             : "expected '(' after operator name");
    }
    if (explicit_prefix && !is_conversion) {
        fail(location, "E_PARSE_UNSUPPORTED_EXPLICIT",
             "explicit is only supported on constructors and conversion "
             "functions");
    }
    if (is_conversion) {
        auto function = std::make_shared<FunctionDecl>();
        function->return_type = std::move(type);
        function->name = "operator";
        function->namespace_prefix = current_namespace();
        function->is_method = true;
        function->is_virtual = virtual_prefix;
        function->is_operator = true;
        function->is_conversion = true;
        function->is_explicit = explicit_prefix;
        function->operator_name.clear();
        function->owner_class = decl->name;
        function->access = access;
        function->location = location;
        if (match(TokenKind::KwConst)) function->is_const_method = true;
        while (check(TokenKind::Identifier)) {
            const std::string& text = current().text;
            if (text == "override") {
                function->is_override = true;
                consume();
                continue;
            }
            if (text == "final") {
                function->is_final = true;
                consume();
                continue;
            }
            if (text == "noexcept") {
                fail(current().location, "E_PARSE_UNSUPPORTED_CLASS_MEMBER",
                     "noexcept is not supported in M1C");
            }
            break;
        }
        if (check(TokenKind::Assign)) {
            if (peek(1).kind == TokenKind::IntLiteral &&
                peek(1).text == "0") {
                consume();
                consume();
                function->is_pure = true;
                if (!match(TokenKind::Semicolon)) {
                    fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                         "a pure virtual conversion function declaration ends "
                         "with ';'");
                }
            } else if (peek(1).kind == TokenKind::KwDelete) {
                consume();
                consume();
                function->is_deleted = true;
                if (!match(TokenKind::Semicolon)) {
                    fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                         "a deleted conversion function declaration ends with "
                         "';'");
                }
            } else {
                fail(current().location, "E_PARSE_DELETED_FUNCTION",
                     "a conversion function cannot be defaulted");
            }
        } else if (check(TokenKind::Semicolon)) {
            // RC-DEC-01: declaration-only conversion function; the definition
            // may follow out of line after the complete class.
            consume();
        } else {
            if (!check(TokenKind::LBrace)) {
                fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                     "expected conversion function body");
            }
            StmtPtr block = parse_block();
            function->has_body = true;
            function->body = std::move(block->statements);
        }
        decl->methods.push_back(std::move(function));
        return;
    }
    if (check(TokenKind::LParen)) {
        auto function = std::make_shared<FunctionDecl>();
        function->return_type = std::move(type);
        function->name = member_name;
        function->namespace_prefix = current_namespace();
        function->is_method = true;
        function->is_virtual = virtual_prefix;
        function->is_operator_assign = operator_assign;
        function->is_operator = is_operator;
        function->operator_name = operator_name;
        function->owner_class = decl->name;
        function->access = access;
        function->location = location;
        parse_parameter_list(function);
        if (match(TokenKind::KwConst)) function->is_const_method = true;
        while (check(TokenKind::Identifier)) {
            const std::string& text = current().text;
            if (text == "override") {
                function->is_override = true;
                consume();
                continue;
            }
            if (text == "final") {
                function->is_final = true;
                consume();
                continue;
            }
            if (text == "noexcept") {
                fail(current().location, "E_PARSE_UNSUPPORTED_CLASS_MEMBER",
                     "noexcept is not supported in M1C");
            }
            break;
        }
        if (check(TokenKind::Assign)) {
            if (operator_assign) {
                // M1D-B2b: a deleted copy/move assignment operator is the
                // only `= delete` method form accepted. `= default` and pure
                // declarations stay unsupported.
                if (peek(1).kind == TokenKind::KwDelete) {
                    consume();
                    consume();
                    if (!match(TokenKind::Semicolon)) {
                        fail(current().location,
                             "E_PARSE_EXPECTED_FUNCTION_BODY",
                             "a deleted operator= declaration ends with ';'");
                    }
                    function->is_deleted = true;
                } else {
                    fail(current().location, "E_PARSE_DELETED_FUNCTION",
                         "= default / = 0 member declarations are not supported "
                         "in M1C");
                }
            } else if (peek(1).kind == TokenKind::IntLiteral && peek(1).text == "0") {
                consume();
                consume();
                function->is_pure = true;
                if (!match(TokenKind::Semicolon)) {
                    fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                         "a pure virtual declaration ends with ';'");
                }
            } else {
                fail(current().location, "E_PARSE_DELETED_FUNCTION",
                     "= delete is only supported for the copy/move constructor and "
                     "copy/move assignment operator of a class; = default is not "
                     "supported in M1C");
            }
        } else if (check(TokenKind::Semicolon)) {
            // RC-DEC-01: declaration-only method; its definition may be
            // written out of line after the complete class.
            consume();
        } else {
            if (check(TokenKind::Colon)) {
                fail(current().location, "E_PARSE_UNSUPPORTED_FORWARDING",
                     "function forwarding is not supported in M1C");
            }
            if (!check(TokenKind::LBrace)) {
                fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
                     "expected method body");
            }
            StmtPtr block = parse_block();
            function->has_body = true;
            function->body = std::move(block->statements);
        }
        decl->methods.push_back(std::move(function));
        return;
    }

    if (virtual_prefix) {
        fail(location, "E_PARSE_UNSUPPORTED_CLASS_MEMBER",
             "a data member cannot be virtual in M1C");
    }

    if (check(TokenKind::Assign)) {
        fail(current().location, "E_PARSE_FIELD_INITIALIZER",
             "field initializers are not supported in M1C; initialize fields in a "
             "constructor initializer list");
    }

    Field field;
    field.location = location;
    field.type = std::move(type);
    field.name = member_name;
    if (field.type && field.type->kind == TypeKind::Named &&
        class_names_.count(field.type->name) != 0) {
        field.type = parse_declarator_array_suffix(std::move(field.type));
    }
    field.is_const = field.type->is_const;
    field.access = access;
    expect(TokenKind::Semicolon, "expected ';' after field");
    decl->fields.push_back(std::move(field));
}

FunctionDeclPtr Parser::parse_function(TypePtr return_type, const std::string& name,
                                       const SourceLocation& location,
                                       const std::string& operator_name) {
    auto function = std::make_shared<FunctionDecl>();
    function->return_type = std::move(return_type);
    function->name = qualify_name(name);
    function->namespace_prefix = current_namespace();
    function->location = location;
    function->is_operator = !operator_name.empty();
    function->operator_name =
        operator_name == kConversionOperatorMarker ? std::string() : operator_name;
    function->is_conversion = operator_name == kConversionOperatorMarker;

    parse_parameter_list(function);

    if (function->is_conversion) {
        // RC-EXP-06 phase 2b: a free conversion is `R operator(S)`; the target
        // R is the return type already written before `operator`. The rejected
        // C++-style spellings `R operator(R)(S)` / `R operator(R)()` repeat it.
        if (check(TokenKind::LParen)) {
            fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
                 "the conversion target is the function return type; do not "
                 "write a type after 'operator' or a second parameter list");
        }
        for (const Param& param : function->params) {
            if (param.default_value) {
                fail(param.location, "E_PARSE_UNSUPPORTED_OPERATOR",
                     "a conversion function cannot declare a default argument");
            }
        }
    }

    if (match(TokenKind::Semicolon)) {
        function->has_body = false;
        return function;
    }

    if (check(TokenKind::LBrace)) {
        StmtPtr block = parse_block();
        function->has_body = true;
        function->body = std::move(block->statements);
        return function;
    }

    fail(current().location, "E_PARSE_EXPECTED_FUNCTION_BODY",
         "expected ';' or function body");
}

VariableDeclPtr Parser::parse_variable(TypePtr type, const std::string& name,
                                       const SourceLocation& location, bool expect_semicolon,
                                       bool qualify_name_here, bool allow_direct_init) {
    auto variable = std::make_shared<VariableDecl>();
    // M1D-B2b: `C a[2]` spells the same fixed array as `C[2] a` for a class C.
    // The suffix is parsed after the declared name, before `=` / `(`, so a
    // class-array declaration can never swallow an initializer or constructor
    // argument. Scalar/struct C-style arrays stay outside this surface.
    if (type && type->kind == TypeKind::Named &&
        class_names_.count(type->name) != 0) {
        type = parse_declarator_array_suffix(std::move(type));
    }
    variable->type = std::move(type);
    variable->name = qualify_name_here ? qualify_name(name) : name;
    variable->namespace_prefix = qualify_name_here ? current_namespace() : "";
    variable->location = location;
    variable->is_const = variable->type->is_const;

    if (match(TokenKind::Assign)) {
        variable->init = parse_initializer();
    } else if (allow_direct_init && match(TokenKind::LParen)) {
        // M1A direct initialization for class-object locals: Counter c(1, 2);
        variable->has_ctor_init = true;
        if (!check(TokenKind::RParen)) {
            while (true) {
                if (check(TokenKind::Comma) || check(TokenKind::RParen)) {
                    variable->ctor_args.push_back(nullptr);
                    variable->ctor_arg_present.push_back(0);
                } else {
                    variable->ctor_args.push_back(parse_expression());
                    variable->ctor_arg_present.push_back(1);
                }
                if (!match(TokenKind::Comma)) break;
                if (check(TokenKind::RParen)) {
                    variable->ctor_args.push_back(nullptr);
                    variable->ctor_arg_present.push_back(0);
                    break;
                }
            }
        }
        expect(TokenKind::RParen, "expected ')' after constructor arguments");
        if (variable->ctor_args.empty()) {
            fail(location, "E_PARSE_CONSTRUCTOR_EMPTY",
                 "empty constructor argument lists are not supported in M1A; use "
                 "'Type name;' for default construction");
        }
    }

    if (expect_semicolon) {
        expect(TokenKind::Semicolon, "expected ';' after variable declaration");
    }
    return variable;
}

ExprPtr Parser::parse_initializer() {
    const SourceLocation location = current().location;
    if (match(TokenKind::LBrace)) {
        auto list = std::make_shared<Expr>();
        list->kind = ExprKind::InitList;
        list->location = location;
        if (!check(TokenKind::RBrace)) {
            while (true) {
                InitDesignator designator;
                designator.location = current().location;
                ExprPtr value;
                if (match(TokenKind::Dot)) {
                    designator.kind = InitDesignator::Kind::Field;
                    if (check(TokenKind::Dot) || check(TokenKind::LBracket)) {
                        fail(current().location, "E_PARSE_DESIGNATOR_CHAIN",
                             "chained designators are not supported; use one "
                             "'.field = value' per initializer element");
                    }
                    const Token& field =
                        expect(TokenKind::Identifier, "expected field name");
                    designator.field = field.text;
                    if (check(TokenKind::Dot) || check(TokenKind::LBracket)) {
                        fail(current().location, "E_PARSE_DESIGNATOR_CHAIN",
                             "chained designators are not supported; use one "
                             "'.field = value' per initializer element");
                    }
                    if (check(TokenKind::Colon)) {
                        fail(current().location, "E_PARSE_INIT_COLON",
                             "designated initializers use '.field = value'; "
                             "'name: value' is not supported");
                    }
                    expect(TokenKind::Assign,
                           "expected '=' after field designator");
                    value = parse_initializer();
                } else if (match(TokenKind::LBracket)) {
                    designator.kind = InitDesignator::Kind::Index;
                    designator.index = parse_expression();
                    expect(TokenKind::RBracket,
                           "expected ']' after array designator");
                    if (check(TokenKind::Dot) || check(TokenKind::LBracket)) {
                        fail(current().location, "E_PARSE_DESIGNATOR_CHAIN",
                             "chained designators are not supported; use one "
                             "'[index] = value' per initializer element");
                    }
                    if (check(TokenKind::Colon)) {
                        fail(current().location, "E_PARSE_INIT_COLON",
                             "designated initializers use '[index] = value'; "
                             "'name: value' is not supported");
                    }
                    expect(TokenKind::Assign,
                           "expected '=' after array designator");
                    value = parse_initializer();
                } else {
                    designator.kind = InitDesignator::Kind::Positional;
                    value = parse_initializer();
                    if (check(TokenKind::Colon)) {
                        fail(current().location, "E_PARSE_INIT_COLON",
                             "designated initializers use '.field = value' or "
                             "'[index] = value'; 'name: value' is not "
                             "supported");
                    }
                }
                list->args.push_back(value);
                list->designators.push_back(designator);
                if (!match(TokenKind::Comma)) break;
                if (check(TokenKind::RBrace)) break;
            }
        }
        expect(TokenKind::RBrace, "expected '}' after initializer list");
        return list;
    }
    return parse_expression();
}

StmtPtr Parser::parse_statement() {
    if (check(TokenKind::KwUsing)) return parse_using_statement();
    if (check(TokenKind::KwAlias)) return parse_alias_statement();
    if (check(TokenKind::LBrace)) return parse_block();
    if (check(TokenKind::KwIf)) return parse_if();
    if (check(TokenKind::KwWhile)) return parse_while();
    if (check(TokenKind::KwDo)) return parse_do_while();
    if (check(TokenKind::KwFor)) return parse_for();
    if (check(TokenKind::KwSwitch)) return parse_switch();
    if (check(TokenKind::KwBreak)) {
        const SourceLocation location = current().location;
        expect(TokenKind::KwBreak, "expected 'break'");
        expect(TokenKind::Semicolon, "expected ';' after break");
        auto stmt = std::make_shared<Stmt>();
        stmt->kind = StmtKind::Break;
        stmt->location = location;
        return stmt;
    }
    if (check(TokenKind::KwContinue)) {
        const SourceLocation location = current().location;
        expect(TokenKind::KwContinue, "expected 'continue'");
        expect(TokenKind::Semicolon, "expected ';' after continue");
        auto stmt = std::make_shared<Stmt>();
        stmt->kind = StmtKind::Continue;
        stmt->location = location;
        return stmt;
    }
    if (check(TokenKind::KwReturn)) return parse_return();
    if (check(TokenKind::KwExit)) return parse_exit();
    if (check(TokenKind::KwTry) || check(TokenKind::KwThrow) ||
        check(TokenKind::KwCatch) || check(TokenKind::KwFinally)) {
        fail(current().location, "E_PARSE_UNSUPPORTED_EXCEPTION",
             "exceptions are not supported in M0");
    }
    if (check(TokenKind::KwClass) || check(TokenKind::KwTemplate) ||
        check(TokenKind::KwNamespace) || check(TokenKind::KwType) ||
        check(TokenKind::KwStruct) || check(TokenKind::KwEnum)) {
        fail(current().location, "E_PARSE_UNSUPPORTED_LOCAL_TYPE",
             "local type declarations are not supported in M0");
    }

    if (is_current_type_start()) {
        return parse_variable_statement();
    }
    if (check(TokenKind::LParen) && parenthesized_type_declaration_ahead()) {
        return parse_variable_statement();
    }

    if (match(TokenKind::Semicolon)) {
        auto stmt = std::make_shared<Stmt>();
        stmt->kind = StmtKind::Empty;
        stmt->location = current().location;
        return stmt;
    }

    const SourceLocation location = current().location;
    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::Expr;
    stmt->location = location;
    stmt->expr = parse_expression();
    expect(TokenKind::Semicolon, "expected ';' after expression");
    return stmt;
}

StmtPtr Parser::parse_block() {
    const SourceLocation location = current().location;
    expect(TokenKind::LBrace, "expected '{'");
    auto block = std::make_shared<Stmt>();
    block->kind = StmtKind::Block;
    block->location = location;
    // RC-DEC-08: block-scope using/alias type names end with the block.
    const std::unordered_set<std::string> saved_type_names = type_names_;
    const std::unordered_map<std::string, std::string> saved_preferred_types =
        preferred_type_names_;
    const std::unordered_set<std::string> saved_class_names = class_names_;
    while (!check(TokenKind::RBrace)) {
        if (check(TokenKind::End)) {
            fail(current().location, "E_PARSE_UNTERMINATED_BLOCK",
                 "expected '}' before end of file");
        }
        block->statements.push_back(parse_statement());
    }
    expect(TokenKind::RBrace, "expected '}'");
    type_names_ = saved_type_names;
    preferred_type_names_ = saved_preferred_types;
    class_names_ = saved_class_names;
    return block;
}

StmtPtr Parser::parse_if() {
    const SourceLocation location = current().location;
    expect(TokenKind::KwIf, "expected 'if'");
    expect(TokenKind::LParen, "expected '(' after if");
    auto cond = parse_expression();
    expect(TokenKind::RParen, "expected ')' after if condition");
    if (!check(TokenKind::LBrace)) {
        fail(current().location, "E_PARSE_IF_BRACES",
             "if branch must use a braced block");
    }
    StmtPtr then_branch = parse_block();
    StmtPtr else_branch;
    if (match(TokenKind::KwElse)) {
        if (!check(TokenKind::LBrace)) {
            fail(current().location, "E_PARSE_ELSE_BRACES",
                 "else branch must use a braced block");
        }
        else_branch = parse_block();
    }

    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::If;
    stmt->location = location;
    stmt->cond = std::move(cond);
    stmt->then_branch = std::move(then_branch);
    stmt->else_branch = std::move(else_branch);
    return stmt;
}

StmtPtr Parser::parse_while() {
    const SourceLocation location = current().location;
    expect(TokenKind::KwWhile, "expected 'while'");
    expect(TokenKind::LParen, "expected '(' after while");
    auto cond = parse_expression();
    expect(TokenKind::RParen, "expected ')' after while condition");
    if (!check(TokenKind::LBrace)) {
        fail(current().location, "E_PARSE_WHILE_BRACES",
             "while body must use a braced block");
    }
    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::While;
    stmt->location = location;
    stmt->cond = std::move(cond);
    stmt->body = parse_block();
    return stmt;
}

StmtPtr Parser::parse_do_while() {
    const SourceLocation location = current().location;
    expect(TokenKind::KwDo, "expected 'do'");
    if (!check(TokenKind::LBrace)) {
        fail(current().location, "E_PARSE_DO_BRACES",
             "do body must use a braced block");
    }
    StmtPtr body = parse_block();
    expect(TokenKind::KwWhile, "expected 'while' after do body");
    expect(TokenKind::LParen, "expected '(' after while");
    auto cond = parse_expression();
    expect(TokenKind::RParen, "expected ')' after do-while condition");
    expect(TokenKind::Semicolon, "expected ';' after do-while");

    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::DoWhile;
    stmt->location = location;
    stmt->body = std::move(body);
    stmt->cond = std::move(cond);
    return stmt;
}

StmtPtr Parser::parse_for() {
    const SourceLocation location = current().location;
    expect(TokenKind::KwFor, "expected 'for'");
    expect(TokenKind::LParen, "expected '(' after for");

    StmtPtr init;
    if (!match(TokenKind::Semicolon)) {
        if (is_current_type_start() ||
            (check(TokenKind::LParen) && parenthesized_type_declaration_ahead())) {
            init = parse_variable_statement();
        } else {
            auto init_stmt = std::make_shared<Stmt>();
            init_stmt->kind = StmtKind::Expr;
            init_stmt->location = current().location;
            init_stmt->expr = parse_expression();
            expect(TokenKind::Semicolon, "expected ';' after for initializer");
            init = std::move(init_stmt);
        }
    }

    ExprPtr cond;
    if (!match(TokenKind::Semicolon)) {
        cond = parse_expression();
        expect(TokenKind::Semicolon, "expected ';' after for condition");
    }

    ExprPtr step;
    if (!check(TokenKind::RParen)) {
        step = parse_expression();
    }
    expect(TokenKind::RParen, "expected ')' after for clauses");
    if (!check(TokenKind::LBrace)) {
        fail(current().location, "E_PARSE_FOR_BRACES",
             "for body must use a braced block");
    }
    StmtPtr body = parse_block();

    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::For;
    stmt->location = location;
    stmt->init = std::move(init);
    stmt->cond = std::move(cond);
    stmt->step = std::move(step);
    stmt->body = std::move(body);
    return stmt;
}

StmtPtr Parser::parse_switch() {
    const SourceLocation location = current().location;
    expect(TokenKind::KwSwitch, "expected 'switch'");
    expect(TokenKind::LParen, "expected '(' after switch");
    auto cond = parse_expression();
    expect(TokenKind::RParen, "expected ')' after switch condition");
    expect(TokenKind::LBrace, "expected '{' after switch");

    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::Switch;
    stmt->location = location;
    stmt->cond = std::move(cond);

    while (!check(TokenKind::RBrace)) {
        SwitchCase entry;
        entry.location = current().location;
        if (match(TokenKind::KwCase)) {
            entry.label = parse_expression();
            expect(TokenKind::Colon, "expected ':' after case label");
        } else if (match(TokenKind::KwDefault)) {
            entry.is_default = true;
            expect(TokenKind::Colon, "expected ':' after default");
        } else {
            fail(current().location, "E_PARSE_SWITCH_LABEL",
                 "expected case or default label in switch");
        }

        while (!check(TokenKind::KwCase) && !check(TokenKind::KwDefault) &&
               !check(TokenKind::RBrace)) {
            entry.statements.push_back(parse_statement());
        }
        stmt->cases.push_back(std::move(entry));
    }
    expect(TokenKind::RBrace, "expected '}' after switch");
    return stmt;
}

StmtPtr Parser::parse_variable_statement() {
    const SourceLocation location = current().location;
    TypePtr type = parse_type();
    const Token& name = expect(TokenKind::Identifier, "expected variable name");
    VariableDeclPtr variable = parse_variable(std::move(type), name.text, location, true, false,
                                              true);
    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::VarDecl;
    stmt->location = location;
    stmt->var = std::move(variable);
    return stmt;
}

StmtPtr Parser::parse_return() {
    const SourceLocation location = current().location;
    expect(TokenKind::KwReturn, "expected 'return'");
    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::Return;
    stmt->location = location;
    if (!match(TokenKind::Semicolon)) {
        stmt->expr = parse_expression();
        expect(TokenKind::Semicolon, "expected ';' after return value");
    }
    return stmt;
}

StmtPtr Parser::parse_exit() {
    const SourceLocation location = current().location;
    expect(TokenKind::KwExit, "expected 'exit'");
    expect(TokenKind::LParen, "expected '(' after exit");
    auto stmt = std::make_shared<Stmt>();
    stmt->kind = StmtKind::Exit;
    stmt->location = location;
    stmt->expr = parse_expression();
    expect(TokenKind::RParen, "expected ')' after exit code");
    expect(TokenKind::Semicolon, "expected ';' after exit");
    return stmt;
}

TypePtr Parser::parse_type() {
    if (check(TokenKind::LParen)) {
        // Grouped return type, e.g. (int(int)*)(int) for a function type
        // whose return type is a function pointer.
        expect(TokenKind::LParen, "expected '('");
        TypePtr inner = parse_type();
        expect(TokenKind::RParen, "expected ')' after parenthesized type");
        return parse_type_suffix(std::move(inner));
    }
    TypePtr head = parse_type_head();
    return parse_type_suffix(std::move(head));
}

// M1D-B2b: the type specifier part of parse_type() without the trailing
// suffixes. `new` reuses this so its own suffix parser can accept pointer and
// reference spellings without consuming `[n]` as an array type suffix.
TypePtr Parser::parse_type_head() {
    bool is_const = match(TokenKind::KwConst);
    bool is_unsigned = false;
    bool qualified = false;

    if (match(TokenKind::KwUnsigned)) {
        is_unsigned = true;
        qualified = true;
    } else if (match(TokenKind::KwSigned)) {
        is_unsigned = false;
        qualified = true;
    }

    TypePtr base;
    if (qualified) {
        if (match(TokenKind::KwChar)) {
            base = makeScalar(TypeKind::Char, is_unsigned);
        } else if (match(TokenKind::KwShort)) {
            base = makeScalar(TypeKind::Short, is_unsigned);
        } else if (match(TokenKind::KwInt)) {
            base = makeScalar(TypeKind::Int, is_unsigned);
        } else if (match(TokenKind::KwLong)) {
            base = makeScalar(TypeKind::Long, is_unsigned);
        } else if (check(TokenKind::KwFloat) || check(TokenKind::KwDouble) ||
                   check(TokenKind::KwVoid) || check(TokenKind::KwBool) ||
                   check(TokenKind::KwStruct) || check(TokenKind::KwEnum)) {
            fail(current().location, "E_PARSE_BAD_QUALIFIED_TYPE",
                 "signed/unsigned can only qualify integer types");
        } else {
            base = makeScalar(TypeKind::Int, is_unsigned);
        }
    } else {
        base = parse_base_type();
    }

    if ((base->kind == TypeKind::Short || base->kind == TypeKind::Long) &&
        (check(TokenKind::KwInt) || check(TokenKind::KwLong))) {
        fail(current().location, "E_PARSE_BAD_INTEGER_TYPE",
             "short int / long int / long long are not valid RC type spellings");
    }

    base->is_const = is_const;
    return base;
}

// M1D-B2b: new_type = [const] new_type_atom { "*" | "&" | "&&" }. The bracket
// suffix is deliberately not a type suffix here: `new T[n]` is the allocation
// count, not an array-valued T. References are parsed so the checker can
// reject them with a stable semantic diagnostic.
TypePtr Parser::parse_new_type_suffix(TypePtr base) {
    while (true) {
        if (match(TokenKind::Star)) {
            base = makePointer(std::move(base));
            continue;
        }
        if (match(TokenKind::AndAnd)) {
            base = makeReference(std::move(base), true);
            continue;
        }
        if (match(TokenKind::Amp)) {
            base = makeReference(std::move(base), false);
            continue;
        }
        break;
    }
    return base;
}

TypePtr Parser::parse_new_type() {
    if (check(TokenKind::LParen)) {
        // Grouped new_type atom, e.g. `new (int*)`.
        expect(TokenKind::LParen, "expected '('");
        TypePtr inner = parse_type();
        expect(TokenKind::RParen, "expected ')' after parenthesized new type");
        return parse_new_type_suffix(std::move(inner));
    }
    TypePtr head = parse_type_head();
    return parse_new_type_suffix(std::move(head));
}

TypePtr Parser::parse_base_type() {
    // This helper exists only for the simple scalar path; parse_type() handles qualifiers.
    // Kept as a separate function to make the grammar explicit.
    if (match(TokenKind::KwVoid)) return makeScalar(TypeKind::Void);
    if (match(TokenKind::KwBool)) return makeScalar(TypeKind::Bool);
    if (match(TokenKind::KwChar)) return makeScalar(TypeKind::Char);
    if (match(TokenKind::KwShort)) return makeScalar(TypeKind::Short);
    if (match(TokenKind::KwInt)) return makeScalar(TypeKind::Int);
    if (match(TokenKind::KwLong)) return makeScalar(TypeKind::Long);
    if (match(TokenKind::KwFloat)) return makeScalar(TypeKind::Float);
    if (match(TokenKind::KwDouble)) return makeScalar(TypeKind::Double);
    if (match(TokenKind::KwAuto)) return makeAutoType();
    if (check(TokenKind::Identifier)) {
        std::string name;
        std::size_t end = 0;
        if (qualified_name_ahead(index_, name, end)) {
            // RC-DEC-08: a block/class-scope type alias spelling must resolve
            // to its plain local name even when a namespace-qualified type of
            // the same spelling exists.
            auto preferred = preferred_type_names_.find(name);
            if (preferred != preferred_type_names_.end()) {
                index_ = end;
                return makeNamedType(preferred->second);
            }
            const std::string resolved = lookup_type_name(name);
            if (!resolved.empty()) {
                index_ = end;
                return makeNamedType(resolved);
            }
        }
    }
    fail(current().location, "E_PARSE_EXPECTED_TYPE", "expected a type");
}

TypePtr Parser::parse_type_suffix(TypePtr base) {
    while (true) {
        if (match(TokenKind::Star)) {
            base = makePointer(std::move(base));
            continue;
        }
        if (match(TokenKind::AndAnd)) {
            base = makeReference(std::move(base), true);
            continue;
        }
        if (match(TokenKind::Amp)) {
            base = makeReference(std::move(base), false);
            continue;
        }
        if (match(TokenKind::LBracket)) {
            if (base->kind == TypeKind::Array) {
                fail(current().location, "E_PARSE_MULTIDIM_ARRAY",
                     "multi-dimensional arrays are not supported in M0");
            }
            int64_t size = -1;
            ExprPtr bound;
            if (!match(TokenKind::RBracket)) {
                if (check(TokenKind::IntLiteral) &&
                    peek(1).kind == TokenKind::RBracket) {
                    const Token& length = consume();
                    if (length.is_int64_min_magnitude || length.is_uint64_literal) {
                        fail(length.location, "E_LEX_BAD_NUMBER", "invalid integer literal");
                    }
                    size = length.int_value;
                    expect(TokenKind::RBracket, "expected ']' after array length");
                } else {
                    // RC-TYP-10: an array bound may be a constant expression
                    // (notably sizeof/countof/alignof). The checker evaluates
                    // it when the declaration's type is resolved.
                    bound = parse_expression();
                    expect(TokenKind::RBracket, "expected ']' after array length");
                }
            }
            TypePtr array = makeArray(std::move(base), size);
            array->array_bound = std::move(bound);
            base = std::move(array);
            continue;
        }
        if (match(TokenKind::LParen)) {
            // Function type: R(P...). Suffixes bind left-to-right, so
            // int(int)* is a pointer to a function and int*(int) is a
            // function returning int*.
            std::vector<TypePtr> params;
            if (!check(TokenKind::RParen)) {
                while (true) {
                    TypePtr param = parse_type();
                    if (check(TokenKind::Identifier) || check(TokenKind::Assign)) {
                        fail(current().location, "E_PARSE_FUNCTION_TYPE_PARAM",
                             "function type parameters are types only; names and defaults are not allowed");
                    }
                    params.push_back(std::move(param));
                    if (!match(TokenKind::Comma)) break;
                }
            }
            expect(TokenKind::RParen, "expected ')' after function type parameter list");
            base = makeFunctionType(std::move(base), std::move(params));
            continue;
        }
        break;
    }
    return base;
}

TypePtr Parser::parse_declarator_array_suffix(TypePtr base) {
    while (match(TokenKind::LBracket)) {
        if (base->kind == TypeKind::Array) {
            fail(current().location, "E_PARSE_MULTIDIM_ARRAY",
                 "multi-dimensional arrays are not supported in M0");
        }
        int64_t size = -1;
        ExprPtr bound;
        if (!match(TokenKind::RBracket)) {
            if (check(TokenKind::IntLiteral) &&
                peek(1).kind == TokenKind::RBracket) {
                const Token& length = consume();
                if (length.is_int64_min_magnitude || length.is_uint64_literal) {
                    fail(length.location, "E_LEX_BAD_NUMBER", "invalid integer literal");
                }
                size = length.int_value;
                expect(TokenKind::RBracket, "expected ']' after array length");
            } else {
                bound = parse_expression();
                expect(TokenKind::RBracket, "expected ']' after array length");
            }
        }
        TypePtr array = makeArray(std::move(base), size);
        array->array_bound = std::move(bound);
        base = std::move(array);
    }
    return base;
}

ExprPtr Parser::make_binary(const std::string& op, ExprPtr left, ExprPtr right,
                            const SourceLocation& location) {
    auto expr = std::make_shared<Expr>();
    expr->kind = ExprKind::Binary;
    expr->location = location;
    expr->op = op;
    expr->lhs = std::move(left);
    expr->rhs = std::move(right);
    return expr;
}

ExprPtr Parser::parse_expression() {
    return parse_assignment();
}

ExprPtr Parser::parse_assignment() {
    ExprPtr left = parse_ternary();
    if (is_assignment_operator(current().kind)) {
        const Token& op = consume();
        ExprPtr right = parse_assignment();
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::Assign;
        expr->location = op.location;
        expr->op = token_operator_text(op.kind);
        expr->lhs = std::move(left);
        expr->rhs = std::move(right);
        return expr;
    }
    return left;
}

ExprPtr Parser::parse_ternary() {
    ExprPtr cond = parse_logical_or();
    if (match(TokenKind::Question)) {
        const SourceLocation location = current().location;
        ExprPtr yes = parse_assignment();
        expect(TokenKind::Colon, "expected ':' in ternary expression");
        ExprPtr no = parse_assignment();
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::Ternary;
        expr->location = location;
        expr->lhs = std::move(cond);
        expr->rhs = std::move(yes);
        expr->third = std::move(no);
        return expr;
    }
    return cond;
}

ExprPtr Parser::parse_logical_or() {
    ExprPtr left = parse_logical_and();
    while (match(TokenKind::OrOr)) {
        const SourceLocation location = current().location;
        ExprPtr right = parse_logical_and();
        left = make_binary("||", std::move(left), std::move(right), location);
    }
    return left;
}

ExprPtr Parser::parse_logical_and() {
    ExprPtr left = parse_bitwise_or();
    while (match(TokenKind::AndAnd)) {
        const SourceLocation location = current().location;
        ExprPtr right = parse_bitwise_or();
        left = make_binary("&&", std::move(left), std::move(right), location);
    }
    return left;
}

ExprPtr Parser::parse_bitwise_or() {
    ExprPtr left = parse_bitwise_xor();
    while (match(TokenKind::Pipe)) {
        const SourceLocation location = current().location;
        ExprPtr right = parse_bitwise_xor();
        left = make_binary("|", std::move(left), std::move(right), location);
    }
    return left;
}

ExprPtr Parser::parse_bitwise_xor() {
    ExprPtr left = parse_bitwise_and();
    while (match(TokenKind::Caret)) {
        const SourceLocation location = current().location;
        ExprPtr right = parse_bitwise_and();
        left = make_binary("^", std::move(left), std::move(right), location);
    }
    return left;
}

ExprPtr Parser::parse_bitwise_and() {
    ExprPtr left = parse_equality();
    while (match(TokenKind::Amp)) {
        const SourceLocation location = current().location;
        ExprPtr right = parse_equality();
        left = make_binary("&", std::move(left), std::move(right), location);
    }
    return left;
}

ExprPtr Parser::parse_equality() {
    ExprPtr left = parse_relational();
    while (match(TokenKind::Eq) || match(TokenKind::Ne)) {
        const TokenKind op = tokens_[index_ - 1].kind;
        const SourceLocation location = current().location;
        ExprPtr right = parse_relational();
        left = make_binary(op == TokenKind::Eq ? "==" : "!=", std::move(left), std::move(right),
                           location);
    }
    return left;
}

ExprPtr Parser::parse_relational() {
    ExprPtr left = parse_shift();
    while (match(TokenKind::Lt) || match(TokenKind::Le) ||
           match(TokenKind::Gt) || match(TokenKind::Ge)) {
        const TokenKind op = tokens_[index_ - 1].kind;
        const SourceLocation location = current().location;
        ExprPtr right = parse_shift();
        std::string text;
        switch (op) {
        case TokenKind::Lt: text = "<"; break;
        case TokenKind::Le: text = "<="; break;
        case TokenKind::Gt: text = ">"; break;
        case TokenKind::Ge: text = ">="; break;
        default: break;
        }
        left = make_binary(text, std::move(left), std::move(right), location);
    }
    return left;
}

ExprPtr Parser::parse_shift() {
    ExprPtr left = parse_additive();
    while (match(TokenKind::Shl) || match(TokenKind::Shr)) {
        const TokenKind op = tokens_[index_ - 1].kind;
        const SourceLocation location = current().location;
        ExprPtr right = parse_additive();
        left = make_binary(op == TokenKind::Shl ? "<<" : ">>", std::move(left), std::move(right),
                           location);
    }
    return left;
}

ExprPtr Parser::parse_additive() {
    ExprPtr left = parse_multiplicative();
    while (match(TokenKind::Plus) || match(TokenKind::Minus)) {
        const TokenKind op = tokens_[index_ - 1].kind;
        const SourceLocation location = current().location;
        ExprPtr right = parse_multiplicative();
        left = make_binary(op == TokenKind::Plus ? "+" : "-", std::move(left), std::move(right),
                           location);
    }
    return left;
}

ExprPtr Parser::parse_multiplicative() {
    ExprPtr left = parse_unary();
    while (match(TokenKind::Star) || match(TokenKind::Slash) || match(TokenKind::Percent)) {
        const TokenKind op = tokens_[index_ - 1].kind;
        const SourceLocation location = current().location;
        ExprPtr right = parse_unary();
        std::string text;
        switch (op) {
        case TokenKind::Star: text = "*"; break;
        case TokenKind::Slash: text = "/"; break;
        case TokenKind::Percent: text = "%"; break;
        default: break;
        }
        left = make_binary(text, std::move(left), std::move(right), location);
    }
    return left;
}

ExprPtr Parser::parse_unary() {
    if (match(TokenKind::PlusPlus) || match(TokenKind::MinusMinus)) {
        const TokenKind op = tokens_[index_ - 1].kind;
        const SourceLocation location = tokens_[index_ - 1].location;
        ExprPtr operand = parse_unary();
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::IncDec;
        expr->location = location;
        expr->op = op == TokenKind::PlusPlus ? "++" : "--";
        expr->prefix = true;
        expr->lhs = std::move(operand);
        return expr;
    }

    if (match(TokenKind::Plus) || match(TokenKind::Minus) || match(TokenKind::Bang) ||
        match(TokenKind::Tilde) || match(TokenKind::Amp) || match(TokenKind::Star)) {
        const TokenKind op = tokens_[index_ - 1].kind;
        const SourceLocation location = tokens_[index_ - 1].location;
        const bool literal_operand = op == TokenKind::Minus && check(TokenKind::IntLiteral);
        ExprPtr operand = parse_unary();
        std::string text;
        switch (op) {
        case TokenKind::Plus: text = "+"; break;
        case TokenKind::Minus: text = "-"; break;
        case TokenKind::Bang: text = "!"; break;
        case TokenKind::Tilde: text = "~"; break;
        case TokenKind::Amp: text = "&"; break;
        case TokenKind::Star: text = "*"; break;
        default: break;
        }
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::Unary;
        expr->location = location;
        expr->op = std::move(text);
        expr->direct_negative_literal =
            literal_operand && operand && operand->kind == ExprKind::IntLiteral;
        expr->lhs = std::move(operand);
        return expr;
    }

    if (match(TokenKind::KwSizeof)) {
        const SourceLocation location = tokens_[index_ - 1].location;
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::Sizeof;
        expr->location = location;
        if (match(TokenKind::LParen)) {
            if (is_current_type_start()) {
                expr->target_type = parse_type();
            } else {
                expr->lhs = parse_expression();
            }
            expect(TokenKind::RParen, "expected ')' after sizeof operand");
        } else {
            expr->lhs = parse_unary();
        }
        return expr;
    }

    if (match(TokenKind::KwCountof) || match(TokenKind::KwAlignof)) {
        const bool is_countof = tokens_[index_ - 1].kind == TokenKind::KwCountof;
        const SourceLocation location = tokens_[index_ - 1].location;
        auto expr = std::make_shared<Expr>();
        expr->kind = is_countof ? ExprKind::Countof : ExprKind::Alignof;
        expr->location = location;
        // RC-TYP-10: only the parenthesized forms are specified. The operand
        // is a type (target_type) or an expression (lhs), chosen exactly like
        // sizeof's parenthesized form; countof does not expand packs.
        expect(TokenKind::LParen,
               is_countof ? "expected '(' after countof" : "expected '(' after alignof");
        if (is_current_type_start()) {
            expr->target_type = parse_type();
        } else {
            expr->lhs = parse_expression();
        }
        // `...` lexes as three '.' tokens. Type/parameter pack and group forms
        // are staged; reject them explicitly instead of misparsing the dots.
        if (check(TokenKind::Dot) && peek(1).kind == TokenKind::Dot &&
            peek(2).kind == TokenKind::Dot) {
            fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
                 "type/parameter packs are staged; countof/alignof do not support "
                 "pack expansion '...'");
        }
        expect(TokenKind::RParen,
               is_countof ? "expected ')' after countof operand"
                          : "expected ')' after alignof operand");
        return expr;
    }

    if (check(TokenKind::LParen) && is_type_token_at(index_ + 1)) {
        const SourceLocation location = current().location;
        expect(TokenKind::LParen, "expected '('");
        TypePtr target = parse_type();
        expect(TokenKind::RParen, "expected ')' after cast type");
        ExprPtr operand = parse_unary();
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::Cast;
        expr->location = location;
        expr->target_type = std::move(target);
        expr->lhs = std::move(operand);
        return expr;
    }

    if (match(TokenKind::KwNew)) {
        const SourceLocation location = tokens_[index_ - 1].location;
        // M1D-B2b: new_type = [const] atom { "*" | "&" | "&&" }. The bracketed
        // form is the allocation count, not part of T, and the checker decides
        // which target types are legal (void/references/class arrays are
        // rejected there).
        TypePtr target = parse_new_type();
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::New;
        expr->location = location;
        expr->target_type = std::move(target);
        if (match(TokenKind::LBracket)) {
            expr->is_array_new = true;
            expr->array_count = parse_expression();
            expect(TokenKind::RBracket, "expected ']' after new array length");
            if (check(TokenKind::LParen)) {
                fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
                     "new T[n] does not take constructor arguments");
                return nullptr;
            }
            return expr;
        }
        if (match(TokenKind::LParen)) {
            if (!check(TokenKind::RParen)) {
                while (true) {
                    if (check(TokenKind::Comma) || check(TokenKind::RParen)) {
                        expr->args.push_back(nullptr);
                        expr->arg_present.push_back(0);
                    } else {
                        expr->args.push_back(parse_expression());
                        expr->arg_present.push_back(1);
                    }
                    if (!match(TokenKind::Comma)) break;
                    if (check(TokenKind::RParen)) {
                        expr->args.push_back(nullptr);
                        expr->arg_present.push_back(0);
                        break;
                    }
                }
            }
            expect(TokenKind::RParen, "expected ')' after new arguments");
        }
        return expr;
    }

    if (match(TokenKind::KwDelete)) {
        const SourceLocation location = tokens_[index_ - 1].location;
        if (check(TokenKind::LBracket)) {
            fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
                 "delete[] is not supported; delete deallocates one class "
                 "object pointer");
            return nullptr;
        }
        ExprPtr operand = parse_unary();
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::Delete;
        expr->location = location;
        expr->lhs = std::move(operand);
        return expr;
    }

    if (check(TokenKind::KwTypeof) || check(TokenKind::KwTypecast)) {
        fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
             "typeof/typecast are not supported in M0");
    }

    return parse_postfix();
}

ExprPtr Parser::parse_postfix() {
    ExprPtr expr = parse_primary();
    while (true) {
        // `...` lexes as three '.' tokens. Type/parameter pack expansion is
        // staged; catch it before the member-access path consumes the first
        // dot and reports a misleading "expected member name".
        if (check(TokenKind::Dot) && peek(1).kind == TokenKind::Dot &&
            peek(2).kind == TokenKind::Dot) {
            fail(current().location, "E_PARSE_UNSUPPORTED_OPERATOR",
                 "type/parameter pack expansion '...' is staged and not supported");
        }
        if (match(TokenKind::LParen)) {
            auto call = std::make_shared<Expr>();
            call->kind = ExprKind::Call;
            call->location = expr->location;
            call->lhs = expr;
            if (!check(TokenKind::RParen)) {
                while (true) {
                    if (check(TokenKind::Comma) || check(TokenKind::RParen)) {
                        call->args.push_back(nullptr);
                        call->arg_present.push_back(0);
                    } else {
                        call->args.push_back(parse_expression());
                        call->arg_present.push_back(1);
                    }
                    if (!match(TokenKind::Comma)) break;
                    if (check(TokenKind::RParen)) {
                        call->args.push_back(nullptr);
                        call->arg_present.push_back(0);
                        break;
                    }
                }
            }
            expect(TokenKind::RParen, "expected ')' after call arguments");
            expr = std::move(call);
            continue;
        }
        if (match(TokenKind::LBracket)) {
            const SourceLocation location = current().location;
            ExprPtr index = parse_expression();
            expect(TokenKind::RBracket, "expected ']' after array index");
            auto item = std::make_shared<Expr>();
            item->kind = ExprKind::Index;
            item->location = location;
            item->lhs = expr;
            item->rhs = std::move(index);
            expr = std::move(item);
            continue;
        }
        if (match(TokenKind::Dot) || match(TokenKind::Arrow)) {
            const bool arrow = tokens_[index_ - 1].kind == TokenKind::Arrow;
            const SourceLocation location = current().location;
            const Token& name = expect(TokenKind::Identifier, "expected member name");
            auto member = std::make_shared<Expr>();
            member->kind = ExprKind::Member;
            member->location = location;
            member->lhs = expr;
            member->name = name.text;
            member->arrow = arrow;
            expr = std::move(member);
            continue;
        }
        if (match(TokenKind::PlusPlus) || match(TokenKind::MinusMinus)) {
            const TokenKind op = tokens_[index_ - 1].kind;
            const SourceLocation location = tokens_[index_ - 1].location;
            auto inc = std::make_shared<Expr>();
            inc->kind = ExprKind::IncDec;
            inc->location = location;
            inc->op = op == TokenKind::PlusPlus ? "++" : "--";
            inc->prefix = false;
            inc->lhs = expr;
            expr = std::move(inc);
            continue;
        }
        break;
    }
    return expr;
}

ExprPtr Parser::parse_primary() {
    if (check(TokenKind::IntLiteral)) {
        const Token& token = consume();
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::IntLiteral;
        expr->location = token.location;
        expr->int_value = token.int_value;
        expr->is_unsigned_literal = token.is_unsigned_literal;
        expr->is_int64_min_magnitude = token.is_int64_min_magnitude;
        expr->is_uint64_literal = token.is_uint64_literal;
        return expr;
    }
    if (check(TokenKind::FloatLiteral)) {
        const Token& token = consume();
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::FloatLiteral;
        expr->location = token.location;
        expr->float_value = token.float_value;
        expr->is_float_literal = token.is_float_literal;
        return expr;
    }
    if (check(TokenKind::CharLiteral)) {
        const Token& token = consume();
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::CharLiteral;
        expr->location = token.location;
        expr->int_value = token.int_value;
        return expr;
    }
    if (match(TokenKind::KwTrue) || match(TokenKind::KwFalse)) {
        const bool value = tokens_[index_ - 1].kind == TokenKind::KwTrue;
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::BoolLiteral;
        expr->location = tokens_[index_ - 1].location;
        expr->bool_value = value;
        return expr;
    }
    if (match(TokenKind::KwNull) || match(TokenKind::KwNullptr)) {
        const bool is_null_value = tokens_[index_ - 1].kind == TokenKind::KwNull;
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::NullLiteral;
        expr->null_value = is_null_value;
        expr->location = tokens_[index_ - 1].location;
        return expr;
    }
    if (check(TokenKind::Identifier)) {
        const Token& token = consume();
        std::string name = token.text;
        while (match(TokenKind::Scope)) {
            const Token& member = expect(TokenKind::Identifier, "expected name after '::'");
            name += "::";
            name += member.text;
        }
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::Name;
        expr->location = token.location;
        expr->name = std::move(name);
        return expr;
    }
    if (match(TokenKind::LParen)) {
        ExprPtr inner = parse_expression();
        expect(TokenKind::RParen, "expected ')' after expression");
        return inner;
    }
    if (check(TokenKind::StringLiteral)) {
        // M1E: a string literal expression. Adjacent string literal tokens are
        // concatenated into one value (RC-LEX-06); escapes were already
        // decoded by the lexer, so the byte strings concatenate directly.
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::StringLiteral;
        expr->location = current().location;
        while (check(TokenKind::StringLiteral)) {
            expr->string_value += consume().string_value;
        }
        return expr;
    }
    if (match(TokenKind::KwThis)) {
        auto expr = std::make_shared<Expr>();
        expr->kind = ExprKind::This;
        expr->location = tokens_[index_ - 1].location;
        return expr;
    }
    fail(current().location, "E_PARSE_EXPECTED_EXPRESSION", "expected an expression");
}

} // namespace rc
