#include "rc/compiler/compiler.hpp"

#include "rc/compiler/checker.hpp"
#include "rc/compiler/lexer.hpp"
#include "rc/compiler/parser.hpp"

namespace rc {

Compiler::Compiler(HostTable hosts) : hosts_(std::move(hosts)) {}

bool Compiler::compile(std::string_view source, Program& program, Diagnostics& diagnostics,
                       bool require_main) const {
    program = Program{};

    Lexer lexer(source, diagnostics);
    std::vector<Token> tokens = lexer.tokenize();

    Parser parser(std::move(tokens), diagnostics, program);
    const bool parsed = parser.parse();
    if (diagnostics.has_errors()) return false;

    Checker checker(program, diagnostics, hosts_);
    const bool checked = checker.check(require_main);
    return parsed && checked && !diagnostics.has_errors();
}

} // namespace rc
