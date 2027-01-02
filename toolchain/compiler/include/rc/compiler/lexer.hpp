#pragma once

#include "rc/common/diagnostic.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace rc {

enum class TokenKind {
    End,
    Identifier,
    IntLiteral,
    FloatLiteral,
    CharLiteral,
    StringLiteral,

    KwTrue,
    KwFalse,
    KwNull,
    KwNullptr,
    KwIf,
    KwElse,
    KwWhile,
    KwDo,
    KwFor,
    KwSwitch,
    KwCase,
    KwDefault,
    KwBreak,
    KwContinue,
    KwReturn,
    KwExit,
    KwTry,
    KwCatch,
    KwFinally,
    KwThrow,
    KwVoid,
    KwBool,
    KwChar,
    KwShort,
    KwInt,
    KwLong,
    KwFloat,
    KwDouble,
    KwSigned,
    KwUnsigned,
    KwAuto,
    KwClass,
    KwStruct,
    KwEnum,
    KwType,
    KwConst,
    KwStatic,
    KwExplicit,
    KwNamespace,
    KwUsing,
    KwAlias,
    KwTemplate,
    KwImport,
    KwExport,
    KwEmbed,
    KwPublic,
    KwPrivate,
    KwProtected,
    KwThis,
    KwNew,
    KwDelete,
    KwOperator,
    KwSizeof,
    KwCountof,
    KwTypeof,
    KwTypecast,
    KwAlignof,

    LParen,
    RParen,
    LBrace,
    RBrace,
    LBracket,
    RBracket,
    Semicolon,
    Comma,
    Dot,
    Arrow,
    Question,
    Colon,
    Scope,
    Hash,

    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    Amp,
    Pipe,
    Caret,
    Tilde,
    Bang,
    Assign,

    PlusPlus,
    MinusMinus,
    PlusAssign,
    MinusAssign,
    StarAssign,
    SlashAssign,
    PercentAssign,
    AmpAssign,
    PipeAssign,
    CaretAssign,
    ShlAssign,
    ShrAssign,

    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    Shl,
    Shr,
    AndAnd,
    OrOr,

    Unknown,
};

struct Token {
    TokenKind kind = TokenKind::Unknown;
    std::string text;
    int64_t int_value = 0;
    double float_value = 0.0;
    bool is_unsigned_literal = false;
    bool is_float_literal = false;
    bool is_int64_min_magnitude = false;
    // String literals: decoded bytes (escapes resolved, UTF-8 encoded).
    // Embedded NUL bytes are part of the value. `text` keeps the raw source
    // spelling of the token for diagnostics.
    std::string string_value;
    // Integer literal whose magnitude is in [2^63, 2^64-1].  The bits are
    // stored in int_value; the checker interprets them as an unsigned value
    // when the target is unsigned long.  is_int64_min_magnitude marks the
    // exact 2^63 spelling that also forms -long-min.
    bool is_uint64_literal = false;
    SourceLocation location;
};

class Lexer {
public:
    Lexer(std::string_view source, Diagnostics& diagnostics);

    std::vector<Token> tokenize();

private:
    bool at_end() const;
    char peek(std::size_t offset = 0) const;
    char advance();
    void skip_whitespace_and_comments();
    void validate_utf8();

    Token scan_identifier();
    Token scan_number();
    Token scan_char();
    Token scan_string();
    // Decode one backslash escape (index_ is just past the backslash) and
    // append its bytes to `out`. Reports E_LEX_BAD_ESCAPE /
    // E_LEX_ESCAPE_RANGE / E_LEX_UNICODE_SCALAR for malformed escapes.
    void decode_escape(std::string& out, const SourceLocation& location);

    void error(const std::string& code, const SourceLocation& location, const std::string& message);

    std::string_view source_;
    Diagnostics& diagnostics_;
    std::size_t index_ = 0;
    int line_ = 1;
    int column_ = 1;
};

const char* token_name(TokenKind kind);

} // namespace rc
