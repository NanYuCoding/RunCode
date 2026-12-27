#include "rc/compiler/compiler.hpp"
#include "rc/runner/interpreter.hpp"

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace {

std::string read_file(const std::string& path, bool& ok) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        ok = false;
        return {};
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    ok = true;
    return buffer.str();
}

void print_help() {
    std::cout << "RunCodeCLI M0\n"
              << "Usage:\n"
              << "  RunCodeCLI check <file.rc>\n"
              << "  RunCodeCLI run <file.rc>\n"
              << "  RunCodeCLI --version\n"
              << "  RunCodeCLI --help\n";
}

int check_file(const std::string& path, bool require_main) {
    bool read_ok = false;
    const std::string source = read_file(path, read_ok);
    if (!read_ok) {
        std::cerr << "RunCodeCLI: cannot open " << path << '\n';
        return 2;
    }

    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    if (!compiler.compile(source, program, diagnostics, require_main)) {
        std::cerr << diagnostics.format(path);
        return 1;
    }
    return 0;
}

int run_file(const std::string& path) {
    bool read_ok = false;
    const std::string source = read_file(path, read_ok);
    if (!read_ok) {
        std::cerr << "RunCodeCLI: cannot open " << path << '\n';
        return 2;
    }

    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    if (!compiler.compile(source, program, diagnostics, true)) {
        std::cerr << diagnostics.format(path);
        return 1;
    }

    rc::Interpreter interpreter(
        program, compiler.hosts(),
        [](int64_t value) { std::cout << value << '\n'; });
    const rc::ExecutionResult result = interpreter.run();
    if (!result.ok) {
        std::cerr << "runtime error[" << result.error_code << "]: "
                  << result.error_message << '\n';
        return 1;
    }
    return result.exit_code;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2) {
        const std::string argument = argv[1];
        if (argument == "--help" || argument == "-h") {
            print_help();
            return 0;
        }
        if (argument == "--version" || argument == "-v") {
            std::cout << "RunCodeCLI M0 (language version 1, subset M0)\n";
            return 0;
        }
    }

    if (argc != 3) {
        print_help();
        return 2;
    }

    const std::string command = argv[1];
    const std::string path = argv[2];
    if (command == "check") {
        return check_file(path, false);
    }
    if (command == "run") {
        return run_file(path);
    }

    print_help();
    return 2;
}
