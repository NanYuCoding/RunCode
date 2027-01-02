#include "rc/compiler/lexer.hpp"

#include <cerrno>
#include <cmath>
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

bool is_octal_digit(char c) {
    return c >= '0' && c <= '7';
}

// RC-LEX-06: universal character names are encoded into the literal as UTF-8
// bytes. The caller has already validated the code point is a scalar value.
void append_utf8(std::string& out, unsigned int code_point) {
    if (code_point < 0x80u) {
        out.push_back(static_cast<char>(code_point));
    } else if (code_point < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (code_point >> 6)));
        out.push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
    } else if (code_point < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (code_point >> 12)));
        out.push_back(static_cast<char>(0x80u | ((code_point >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (code_point >> 18)));
        out.push_back(static_cast<char>(0x80u | ((code_point >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((code_point >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
    }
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

void Lexer::validate_utf8() {
    std::size_t i = 0;
    int line = 1;
    int column = 1;
    while (i < source_.size()) {
        const unsigned char c = static_cast<unsigned char>(source_[i]);
        if (c < 0x80) {
            if (c == '\n') {
                ++line;
                column = 1;
            } else {
                ++column;
            }
            ++i;
            continue;
        }

        int continuation = 0;
        unsigned char second_min = 0x80;
        unsigned char second_max = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) {
            continuation = 1;
        } else if (c == 0xE0) {
            continuation = 2;
            second_min = 0xA0;
        } else if (c >= 0xE1 && c <= 0xEC) {
            continuation = 2;
        } else if (c == 0xED) {
            continuation = 2;
            second_max = 0x9F;
        } else if (c >= 0xEE && c <= 0xEF) {
            continuation = 2;
        } else if (c == 0xF0) {
            continuation = 3;
            second_min = 0x90;
        } else if (c >= 0xF1 && c <= 0xF3) {
            continuation = 3;
        } else if (c == 0xF4) {
            continuation = 3;
            second_max = 0x8F;
        } else {
            error("E_LEX_UTF8", SourceLocation{line, column},
                  "invalid UTF-8 byte sequence");
            return;
        }

        if (i + static_cast<std::size_t>(continuation) >= source_.size()) {
            error("E_LEX_UTF8", SourceLocation{line, column},
                  "truncated UTF-8 byte sequence");
            return;
        }
        const unsigned char second = static_cast<unsigned char>(source_[i + 1]);
        if (second < second_min || second > second_max) {
            error("E_LEX_UTF8", SourceLocation{line, column},
                  "invalid UTF-8 byte sequence");
            return;
        }
        for (int k = 2; k <= continuation; ++k) {
            const unsigned char next = static_cast<unsigned char>(source_[i + k]);
            if (next < 0x80 || next > 0xBF) {
                error("E_LEX_UTF8", SourceLocation{line, column},
                      "invalid UTF-8 byte sequence");
                return;
            }
        }
        i += static_cast<std::size_t>(continuation) + 1;
        column += continuation + 1;
    }
}

std::vector<Token> Lexer::tokenize() {
    validate_utf8();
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

    const std::size_t numeric_end = index_;
    bool bad_suffix = false;
    // RC integer and floating literals have no suffixes (u/U, l/L, f/F, ...).
    // Any identifier-like run glued to the number is a lexical error.
    if (!at_end() && is_identifier_start(peek())) {
        bad_suffix = true;
        while (!at_end() && is_identifier_continue(peek())) advance();
    }
    if (bad_suffix) {
        error("E_LEX_BAD_NUMBER", token.location, "numeric suffixes are not allowed");
    }

    token.text = std::string(source_.substr(start, numeric_end - start));
    token.is_unsigned_literal = false;
    token.is_float_literal = false;
    token.is_uint64_literal = false;

    const bool has_dot = token.text.find('.') != std::string::npos;
    const bool has_exp = token.text.find('e') != std::string::npos ||
                         token.text.find('E') != std::string::npos;
    const bool is_float = !is_hex && !is_binary && (has_dot || has_exp);

    std::string numeric = token.text;
    if (is_float) {
        char* end = nullptr;
        errno = 0;
        token.float_value = std::strtod(numeric.c_str(), &end);
        // ERANGE also fires for nonzero subnormal results (for example
        // 1e-320 in double). Those are valid finite literals, so only an
        // overflow to infinity or a nonzero literal that underflows all the
        // way to zero is rejected here. Target float overflow/underflow is
        // diagnosed later, when the unique target type is known.
        bool nonzero_significand = false;
        for (const char digit : numeric) {
            if (digit == 'e' || digit == 'E') break;
            if (digit >= '1' && digit <= '9') {
                nonzero_significand = true;
                break;
            }
        }
        const bool underflowed_to_zero =
            errno == ERANGE && token.float_value == 0.0 && nonzero_significand;
        if (end == numeric.c_str() || *end != '\0' ||
            !std::isfinite(token.float_value) || underflowed_to_zero) {
            error("E_LEX_BAD_NUMBER", token.location, "invalid floating literal");
        }
        token.kind = TokenKind::FloatLiteral;
        return token;
    }

    const uint64_t int64_min_magnitude = uint64_t{1} << 63;
    if (is_binary) {
        uint64_t value = 0;
        bool overflow = false;
        for (std::size_t i = 2; i < numeric.size(); ++i) {
            const uint64_t digit = static_cast<uint64_t>(numeric[i] - '0');
            if (value > (std::numeric_limits<uint64_t>::max() - digit) / 2) {
                overflow = true;
                break;
            }
            value = value * 2 + digit;
        }
        if (overflow) {
            error("E_LEX_BAD_NUMBER", token.location, "invalid integer literal");
        } else if (value == int64_min_magnitude) {
            token.int_value = std::numeric_limits<int64_t>::min();
            token.is_int64_min_magnitude = true;
            token.is_uint64_literal = true;
        } else if (value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            // Accept the whole unsigned 64-bit range here.  Whether such a
            // literal is representable is decided by the checker from the
            // unique target type (only unsigned long accepts it).
            token.int_value = static_cast<int64_t>(value);
            token.is_uint64_literal = true;
        } else {
            token.int_value = static_cast<int64_t>(value);
        }
    } else {
        char* end = nullptr;
        errno = 0;
        const unsigned long long magnitude =
            std::strtoull(numeric.c_str(), &end, is_hex ? 0 : 10);
        if (errno == ERANGE || end == numeric.c_str() || *end != '\0') {
            error("E_LEX_BAD_NUMBER", token.location, "invalid integer literal");
        } else if (magnitude == int64_min_magnitude) {
            token.int_value = std::numeric_limits<int64_t>::min();
            token.is_int64_min_magnitude = true;
            token.is_uint64_literal = true;
        } else if (magnitude > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            // Accept the whole unsigned 64-bit range here.  Whether such a
            // literal is representable is decided by the checker from the
            // unique target type (only unsigned long accepts it).
            token.int_value = static_cast<int64_t>(magnitude);
            token.is_uint64_literal = true;
        } else {
            token.int_value = static_cast<int64_t>(magnitude);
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

    // RC-LEX-06: the content is decoded with the same escape rules as a
    // string literal and must yield exactly one byte. A direct character is
    // copied as its UTF-8 bytes, so a multi-byte source character is rejected
    // by the one-byte requirement.
    std::string bytes;
    while (!at_end() && peek() != '\'' && peek() != '\n') {
        if (peek() == '\\') {
            advance();
            decode_escape(bytes, token.location);
        } else {
            bytes.push_back(advance());
        }
    }

    if (peek() != '\'') {
        error("E_LEX_UNTERMINATED_CHAR", token.location, "character literal must contain one character");
        while (!at_end() && peek() != '\'' && peek() != '\n') advance();
        if (peek() == '\'') advance();
        token.kind = TokenKind::CharLiteral;
        token.int_value = bytes.empty()
                              ? 0
                              : static_cast<unsigned char>(bytes.front());
        return token;
    }
    advance(); // closing quote

    if (bytes.size() != 1) {
        error("E_LEX_UNTERMINATED_CHAR", token.location,
              "character literal must decode to exactly one byte");
    }

    token.kind = TokenKind::CharLiteral;
    token.int_value = bytes.empty() ? 0
                                    : static_cast<unsigned char>(bytes.front());
    return token;
}

// RC-LEX-06 escape decoding shared by string and character literals:
//   simple escapes: \' \" \? \\ \a \b \f \n \r \t \v
//   octal:  \ooo, 1-3 digits, one byte
//   hex:    \x followed by the longest run of hex digits, one byte
//   UCN:    \uXXXX / \UXXXXXXXX, a Unicode scalar value encoded as UTF-8
// Unknown escapes, numeric escapes above 0xFF and non-scalar UCNs are errors.
void Lexer::decode_escape(std::string& out, const SourceLocation& location) {
    if (at_end()) {
        error("E_LEX_BAD_ESCAPE", location, "incomplete escape sequence");
        return;
    }
    const char escaped = advance();
    switch (escaped) {
    case '\'': out.push_back('\''); return;
    case '"': out.push_back('"'); return;
    case '?': out.push_back('?'); return;
    case '\\': out.push_back('\\'); return;
    case 'a': out.push_back('\a'); return;
    case 'b': out.push_back('\b'); return;
    case 'f': out.push_back('\f'); return;
    case 'n': out.push_back('\n'); return;
    case 'r': out.push_back('\r'); return;
    case 't': out.push_back('\t'); return;
    case 'v': out.push_back('\v'); return;
    case '0': case '1': case '2': case '3':
    case '4': case '5': case '6': case '7': {
        unsigned int value = static_cast<unsigned int>(escaped - '0');
        int digits = 1;
        while (digits < 3 && !at_end() && is_octal_digit(peek())) {
            value = value * 8u + static_cast<unsigned int>(advance() - '0');
            ++digits;
        }
        if (value > 0xFFu) {
            error("E_LEX_ESCAPE_RANGE", location,
                  "octal escape value exceeds 0xFF");
            out.push_back(static_cast<char>(value & 0xFFu));
            return;
        }
        out.push_back(static_cast<char>(value));
        return;
    }
    case 'x': {
        if (at_end() || !is_hex_digit(peek())) {
            error("E_LEX_BAD_ESCAPE", location,
                  "hex escape requires at least one hexadecimal digit");
            // Keep one recovery byte so a character literal does not report a
            // second, misleading width diagnostic.
            out.push_back('x');
            return;
        }
        unsigned int value = 0;
        bool overflow = false;
        while (!at_end() && is_hex_digit(peek())) {
            const unsigned int digit =
                static_cast<unsigned int>(hex_value(advance()));
            if (value <= 0xFFu) {
                value = value * 16u + digit;
                if (value > 0xFFu) overflow = true;
            } else {
                overflow = true;
            }
        }
        if (overflow) {
            error("E_LEX_ESCAPE_RANGE", location,
                  "hex escape value exceeds 0xFF");
            out.push_back(static_cast<char>(value & 0xFFu));
            return;
        }
        out.push_back(static_cast<char>(value));
        return;
    }
    case 'u':
    case 'U': {
        const int needed = escaped == 'u' ? 4 : 8;
        unsigned int value = 0;
        int got = 0;
        while (got < needed && !at_end() && is_hex_digit(peek())) {
            value = value * 16u +
                    static_cast<unsigned int>(hex_value(advance()));
            ++got;
        }
        if (got != needed) {
            error("E_LEX_BAD_ESCAPE", location,
                  "universal character name requires exactly " +
                      std::to_string(needed) + " hexadecimal digits");
            out.push_back('?');
            return;
        }
        if (value > 0x10FFFFu || (value >= 0xD800u && value <= 0xDFFFu)) {
            error("E_LEX_UNICODE_SCALAR", location,
                  "universal character name is not a Unicode scalar value");
            out.push_back('?');
            return;
        }
        append_utf8(out, value);
        return;
    }
    default:
        error("E_LEX_BAD_ESCAPE", location, "unsupported escape sequence");
        out.push_back(escaped);
        return;
    }
}

Token Lexer::scan_string() {
    Token token;
    token.location = SourceLocation{line_, column_};
    const std::size_t start = index_;
    advance(); // quote

    std::string decoded;
    bool closed = false;
    while (!at_end() && peek() != '"') {
        if (peek() == '\n') {
            error("E_LEX_UNTERMINATED_STRING", token.location, "unterminated string literal");
            break;
        }
        if (peek() == '\\') {
            advance();
            decode_escape(decoded, token.location);
        } else {
            decoded.push_back(advance());
        }
    }
    if (!at_end() && peek() == '"') {
        advance();
        closed = true;
    }
    if (!closed && at_end()) {
        error("E_LEX_UNTERMINATED_STRING", token.location, "unterminated string literal");
    }
    token.kind = TokenKind::StringLiteral;
    token.text = std::string(source_.substr(start, index_ - start));
    token.string_value = std::move(decoded);
    return token;
}

} // namespace rc
