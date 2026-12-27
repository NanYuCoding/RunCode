#include "rc/compiler/lexer.hpp"

#include <cerrno>
#include <cstdlib>
#include <limits>
#include <unordered_map>

namespace rc {
namespace {

const std::unordered_map<std::string, TokenKind> kKeywords = {
    {"true", TokenKind::KwTrue},
    {"false", TokenKind::KwFalse},
    {"null", TokenKind::KwNull},
    {"nullptr", TokenKind::KwNullptr},
    {"if", TokenKind::KwIf},
    {"else", TokenKind::KwElse},
    {"while", TokenKind::KwWhile},
    {"do", TokenKind::KwDo},
    {"for", TokenKind::KwFor},
    {"switch", TokenKind::KwSwitch},
    {"case", TokenKind::KwCase},
    {"default", TokenKind::KwDefault},
    {"break", TokenKind::KwBreak},
    {"continue", TokenKind::KwContinue},
    {"return", TokenKind::KwReturn},
    {"exit", TokenKind::KwExit},
    {"try", TokenKind::KwTry},
    {"catch", TokenKind::KwCatch},
    {"finally", TokenKind::KwFinally},
    {"throw", TokenKind::KwThrow},
    {"void", TokenKind::KwVoid},
    {"bool", TokenKind::KwBool},
    {"char", TokenKind::KwChar},
    {"short", TokenKind::KwShort},
    {"int", TokenKind::KwInt},
    {"long", TokenKind::KwLong},
    {"float", TokenKind::KwFloat},
    {"double", TokenKind::KwDouble},
    {"signed", TokenKind::KwSigned},
    {"unsigned", TokenKind::KwUnsigned},
    {"auto", TokenKind::KwAuto},
    {"class", TokenKind::KwClass},
    {"struct", TokenKind::KwStruct},
    {"enum", TokenKind::KwEnum},
    {"type", TokenKind::KwType},
    {"const", TokenKind::KwConst},
    {"static", TokenKind::KwStatic},
    {"explicit", TokenKind::KwExplicit},
    {"namespace", TokenKind::KwNamespace},
    {"using", TokenKind::KwUsing},
    {"alias", TokenKind::KwAlias},
    {"template", TokenKind::KwTemplate},
    {"import", TokenKind::KwImport},
    {"export", TokenKind::KwExport},
    {"embed", TokenKind::KwEmbed},
    {"public", TokenKind::KwPublic},
    {"private", TokenKind::KwPrivate},
    {"protected", TokenKind::KwProtected},
    {"this", TokenKind::KwThis},
    {"new", TokenKind::KwNew},
    {"delete", TokenKind::KwDelete},
    {"operator", TokenKind::KwOperator},
    {"sizeof", TokenKind::KwSizeof},
    {"countof", TokenKind::KwCountof},
    {"typeof", TokenKind::KwTypeof},
    {"typecast", TokenKind::KwTypecast},
    {"alignof", TokenKind::KwAlignof},
};

bool is_identifier_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool is_identifier_continue(char c) {
    return is_identifier_start(c) || (c >= '0' && c <= '9');
}

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

bool is_hex_digit(char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

} // namespace

const char* token_name(TokenKind kind) {
    switch (kind) {
    case TokenKind::End: return "end of file";
    case TokenKind::Identifier: return "identifier";
    case TokenKind::IntLiteral: return "integer literal";
    case TokenKind::FloatLiteral: return "float literal";
    case TokenKind::CharLiteral: return "character literal";
    case TokenKind::StringLiteral: return "string literal";
    case TokenKind::LParen: return "'('";
    case TokenKind::RParen: return "')'";
    case TokenKind::LBrace: return "'{'";
    case TokenKind::RBrace: return "'}'";
    case TokenKind::LBracket: return "'['";
    case TokenKind::RBracket: return "']'";
    case TokenKind::Semicolon: return "';'";
    case TokenKind::Comma: return "','";
    case TokenKind::Dot: return "'.'";
    case TokenKind::Arrow: return "'->'";
    case TokenKind::Question: return "'?'";
    case TokenKind::Colon: return "':'";
    case TokenKind::Scope: return "'::'";
    default: return "token";
    }
}

Lexer::Lexer(std::string_view source, Diagnostics& diagnostics)
    : source_(source), diagnostics_(diagnostics) {}

bool Lexer::at_end() const {
    return index_ >= source_.size();
}

char Lexer::peek(std::size_t offset) const {
    if (index_ + offset >= source_.size()) return '\0';
    return source_[index_ + offset];
}

char Lexer::advance() {
    char c = source_[index_++];
    if (c == '\n') {
        ++line_;
        column_ = 1;
    } else {
        ++column_;
    }
    return c;
}

void Lexer::error(const std::string& code, const SourceLocation& location, const std::string& message) {
    diagnostics_.error(code, location, message);
}

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> tokens;
    while (true) {
        skip_whitespace_and_comments();
        if (at_end()) break;

        const SourceLocation location{line_, column_};
        char c = peek();
        Token token;
        token.location = location;

        if (is_identifier_start(c)) {
            token = scan_identifier();
        } else if (is_digit(c) || (c == '.' && is_digit(peek(1)))) {
            token = scan_number();
        } else if (c == '\'') {
            token = scan_char();
        } else if (c == '"') {
            token = scan_string();
        } else {
            auto single = [&](TokenKind kind, std::size_t count) {
                token.kind = kind;
                token.text = std::string(source_.substr(index_, count));
                for (std::size_t i = 0; i < count; ++i) advance();
                return token;
            };

            if (c == '-' && peek(1) == '>') {
                tokens.push_back(single(TokenKind::Arrow, 2));
                continue;
            }
            if (c == ':' && peek(1) == ':') {
                tokens.push_back(single(TokenKind::Scope, 2));
                continue;
            }
            if (c == '+' && peek(1) == '+') {
                tokens.push_back(single(TokenKind::PlusPlus, 2));
                continue;
            }
            if (c == '-' && peek(1) == '-') {
                tokens.push_back(single(TokenKind::MinusMinus, 2));
                continue;
            }
            if (c == '+' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::PlusAssign, 2));
                continue;
            }
            if (c == '-' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::MinusAssign, 2));
                continue;
            }
            if (c == '*' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::StarAssign, 2));
                continue;
            }
            if (c == '/' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::SlashAssign, 2));
                continue;
            }
            if (c == '%' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::PercentAssign, 2));
                continue;
            }
            if (c == '&' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::AmpAssign, 2));
                continue;
            }
            if (c == '|' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::PipeAssign, 2));
                continue;
            }
            if (c == '^' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::CaretAssign, 2));
                continue;
            }
            if (c == '<' && peek(1) == '<' && peek(2) == '=') {
                tokens.push_back(single(TokenKind::ShlAssign, 3));
                continue;
            }
            if (c == '>' && peek(1) == '>' && peek(2) == '=') {
                tokens.push_back(single(TokenKind::ShrAssign, 3));
                continue;
            }
            if (c == '<' && peek(1) == '<') {
                tokens.push_back(single(TokenKind::Shl, 2));
                continue;
            }
            if (c == '>' && peek(1) == '>') {
                tokens.push_back(single(TokenKind::Shr, 2));
                continue;
            }
            if (c == '=' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::Eq, 2));
                continue;
            }
            if (c == '!' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::Ne, 2));
                continue;
            }
            if (c == '<' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::Le, 2));
                continue;
            }
            if (c == '>' && peek(1) == '=') {
                tokens.push_back(single(TokenKind::Ge, 2));
                continue;
            }
            if (c == '&' && peek(1) == '&') {
                tokens.push_back(single(TokenKind::AndAnd, 2));
                continue;
            }
            if (c == '|' && peek(1) == '|') {
                tokens.push_back(single(TokenKind::OrOr, 2));
                continue;
            }

            switch (c) {
            case '(': tokens.push_back(single(TokenKind::LParen, 1)); continue;
            case ')': tokens.push_back(single(TokenKind::RParen, 1)); continue;
            case '{': tokens.push_back(single(TokenKind::LBrace, 1)); continue;
            case '}': tokens.push_back(single(TokenKind::RBrace, 1)); continue;
            case '[': tokens.push_back(single(TokenKind::LBracket, 1)); continue;
            case ']': tokens.push_back(single(TokenKind::RBracket, 1)); continue;
            case ';': tokens.push_back(single(TokenKind::Semicolon, 1)); continue;
            case ',': tokens.push_back(single(TokenKind::Comma, 1)); continue;
            case '.': tokens.push_back(single(TokenKind::Dot, 1)); continue;
            case '?': tokens.push_back(single(TokenKind::Question, 1)); continue;
            case ':': tokens.push_back(single(TokenKind::Colon, 1)); continue;
            case '#': tokens.push_back(single(TokenKind::Hash, 1)); continue;
            case '+': tokens.push_back(single(TokenKind::Plus, 1)); continue;
            case '-': tokens.push_back(single(TokenKind::Minus, 1)); continue;
            case '*': tokens.push_back(single(TokenKind::Star, 1)); continue;
            case '/': tokens.push_back(single(TokenKind::Slash, 1)); continue;
            case '%': tokens.push_back(single(TokenKind::Percent, 1)); continue;
            case '&': tokens.push_back(single(TokenKind::Amp, 1)); continue;
            case '|': tokens.push_back(single(TokenKind::Pipe, 1)); continue;
            case '^': tokens.push_back(single(TokenKind::Caret, 1)); continue;
            case '~': tokens.push_back(single(TokenKind::Tilde, 1)); continue;
            case '!': tokens.push_back(single(TokenKind::Bang, 1)); continue;
            case '=': tokens.push_back(single(TokenKind::Assign, 1)); continue;
            case '<': tokens.push_back(single(TokenKind::Lt, 1)); continue;
            case '>': tokens.push_back(single(TokenKind::Gt, 1)); continue;
            default: break;
            }

            error("E_LEX_UNEXPECTED_CHARACTER", location,
                  std::string("unexpected character '") + c + "'");
            advance();
            token.kind = TokenKind::Unknown;
            token.text = std::string(1, c);
        }
        tokens.push_back(token);
    }

    Token eof;
    eof.kind = TokenKind::End;
    eof.location = SourceLocation{line_, column_};
    tokens.push_back(eof);
    return tokens;
}

void Lexer::skip_whitespace_and_comments() {
    while (true) {
        while (!at_end()) {
            char c = peek();
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                advance();
                continue;
            }
            break;
        }

        if (peek() == '/' && peek(1) == '/') {
            while (!at_end() && peek() != '\n') advance();
            continue;
        }

        if (peek() == '/' && peek(1) == '*') {
            const SourceLocation location{line_, column_};
            error("E_LEX_BLOCK_COMMENT", location, "block comments are not supported; use //");
            advance();
            advance();
            while (!at_end() && !(peek() == '*' && peek(1) == '/')) advance();
            if (!at_end()) {
                advance();
                advance();
            }
            continue;
        }

        break;
    }
}

Token Lexer::scan_identifier() {
    Token token;
    token.location = SourceLocation{line_, column_};
    const std::size_t start = index_;
    while (!at_end() && is_identifier_continue(peek())) advance();
    token.text = std::string(source_.substr(start, index_ - start));
    auto it = kKeywords.find(token.text);
    token.kind = (it == kKeywords.end()) ? TokenKind::Identifier : it->second;
    return token;
}

Token Lexer::scan_number() {
    Token token;
    token.location = SourceLocation{line_, column_};
    const std::size_t start = index_;

    bool is_hex = false;
    bool is_binary = false;
    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
        is_hex = true;
        advance();
        advance();
        const std::size_t digits_start = index_;
        while (!at_end() && is_hex_digit(peek())) advance();
        if (index_ == digits_start) {
            error("E_LEX_BAD_NUMBER", token.location, "invalid hexadecimal literal");
        }
    } else if (peek() == '0' && (peek(1) == 'b' || peek(1) == 'B')) {
        is_binary = true;
        advance();
        advance();
        const std::size_t digits_start = index_;
        while (!at_end() && (peek() == '0' || peek() == '1')) advance();
        if (index_ == digits_start) {
            error("E_LEX_BAD_NUMBER", token.location, "invalid binary literal");
        }
    } else {
        while (!at_end() && is_digit(peek())) advance();
        if (peek() == '.' && is_digit(peek(1))) {
            advance();
            while (!at_end() && is_digit(peek())) advance();
        }
        if (peek() == 'e' || peek() == 'E') {
            std::size_t save = index_;
            int save_line = line_;
            int save_column = column_;
            advance();
            if (peek() == '+' || peek() == '-') advance();
            if (!is_digit(peek())) {
                index_ = save;
                line_ = save_line;
                column_ = save_column;
            } else {
                while (!at_end() && is_digit(peek())) advance();
            }
        }
    }

    bool float_suffix = false;
    bool unsigned_suffix = false;
    if (peek() == 'f' || peek() == 'F') {
        float_suffix = true;
        advance();
    } else if (peek() == 'u' || peek() == 'U') {
        unsigned_suffix = true;
        advance();
    }

    token.text = std::string(source_.substr(start, index_ - start));
    token.is_unsigned_literal = unsigned_suffix;

    const bool has_dot = token.text.find('.') != std::string::npos;
    const bool has_exp = token.text.find('e') != std::string::npos ||
                         token.text.find('E') != std::string::npos;
    const bool is_float = !is_hex && !is_binary && (float_suffix || has_dot || has_exp);

    std::string numeric = token.text;
    if (is_float) {
        if (!numeric.empty() && (numeric.back() == 'f' || numeric.back() == 'F')) {
            numeric.pop_back();
        }
        char* end = nullptr;
        errno = 0;
        token.float_value = std::strtod(numeric.c_str(), &end);
        if (errno == ERANGE || end == numeric.c_str() || *end != '\0') {
            error("E_LEX_BAD_NUMBER", token.location, "invalid floating literal");
        }
        token.kind = TokenKind::FloatLiteral;
        token.is_float_literal = float_suffix;
        return token;
    }

    if (unsigned_suffix && !numeric.empty() &&
        (numeric.back() == 'u' || numeric.back() == 'U')) {
        numeric.pop_back();
    }

    if (is_binary) {
        int64_t value = 0;
        for (std::size_t i = 2; i < numeric.size(); ++i) {
            value = value * 2 + (numeric[i] - '0');
        }
        token.int_value = value;
    } else {
        char* end = nullptr;
        errno = 0;
        token.int_value = std::strtoll(numeric.c_str(), &end, is_hex ? 0 : 10);
        if (errno == ERANGE || end == numeric.c_str() || *end != '\0') {
            error("E_LEX_BAD_NUMBER", token.location, "invalid integer literal");
        }
    }
    token.kind = TokenKind::IntLiteral;
    return token;
}

Token Lexer::scan_char() {
    Token token;
    token.location = SourceLocation{line_, column_};
    advance(); // quote

    if (at_end() || peek() == '\n') {
        error("E_LEX_UNTERMINATED_CHAR", token.location, "unterminated character literal");
        token.kind = TokenKind::CharLiteral;
        return token;
    }

    char value = '\0';
    if (peek() == '\\') {
        advance();
        if (at_end()) {
            error("E_LEX_UNTERMINATED_CHAR", token.location, "unterminated character literal");
            token.kind = TokenKind::CharLiteral;
            return token;
        }
        char escaped = advance();
        switch (escaped) {
        case 'n': value = '\n'; break;
        case 't': value = '\t'; break;
        case 'r': value = '\r'; break;
        case '0': value = '\0'; break;
        case '\\': value = '\\'; break;
        case '\'': value = '\''; break;
        case '"': value = '"'; break;
        default:
            error("E_LEX_BAD_ESCAPE", token.location, "unsupported character escape");
            value = escaped;
            break;
        }
    } else {
        value = advance();
    }

    if (peek() != '\'') {
        error("E_LEX_UNTERMINATED_CHAR", token.location, "character literal must contain one character");
        while (!at_end() && peek() != '\'' && peek() != '\n') advance();
    }
    if (peek() == '\'') advance();

    token.kind = TokenKind::CharLiteral;
    token.int_value = static_cast<unsigned char>(value);
    return token;
}

Token Lexer::scan_string() {
    Token token;
    token.location = SourceLocation{line_, column_};
    const std::size_t start = index_;
    advance(); // quote

    while (!at_end() && peek() != '"') {
        if (peek() == '\n') {
            error("E_LEX_UNTERMINATED_STRING", token.location, "unterminated string literal");
            break;
        }
        if (peek() == '\\') {
            advance();
            if (!at_end()) advance();
        } else {
            advance();
        }
    }
    if (peek() == '"') advance();
    token.kind = TokenKind::StringLiteral;
    token.text = std::string(source_.substr(start, index_ - start));
    return token;
}

} // namespace rc
