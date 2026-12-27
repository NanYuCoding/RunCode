#include "rc/compiler/compiler.hpp"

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
    std::cout << "RunCodeCompiler M0\n"
              << "Usage:\n"
              << "  RunCodeCompiler check <file.rc>\n"
              << "  RunCodeCompiler --version\n"
              << "  RunCodeCompiler --help\n";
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
            std::cout << "RunCodeCompiler M0 (language version 1, subset M0)\n";
            return 0;
        }
    }

    if (argc != 3 || std::string(argv[1]) != "check") {
        print_help();
        return 2;
    }

    bool read_ok = false;
    const std::string source = read_file(argv[2], read_ok);
    if (!read_ok) {
        std::cerr << "RunCodeCompiler: cannot open " << argv[2] << '\n';
        return 2;
    }

    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    const bool ok = compiler.compile(source, program, diagnostics, false);
    if (!ok) {
        std::cerr << diagnostics.format(argv[2]);
        return 1;
    }
    return 0;
}
