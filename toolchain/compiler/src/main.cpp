#include "rc/backend/d37_backend.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"

#include <exception>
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
              << "  RunCodeCompiler emit-rcif <file.rc> <out.rci>\n"
              << "  RunCodeCompiler emit-rcs <file.rc> <out.rcs>\n"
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

    if (argc >= 2 && std::string(argv[1]) == "emit-rcif") {
        if (argc != 4) {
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
        if (!compiler.compile(source, program, diagnostics, false)) {
            std::cerr << diagnostics.format(argv[2]);
            return 1;
        }

        rc::format::rcif::RcifFile file;
        rc::Diagnostics lowering_diagnostics;
        if (!rc::lower_to_rcif(program, compiler.hosts(), file,
                               lowering_diagnostics)) {
            std::cerr << lowering_diagnostics.format(argv[2]);
            return 1;
        }

        rc::format::Bytes bytes;
        try {
            bytes = file.serialize();
        } catch (const rc::format::rcif::Error& error) {
            std::cerr << "RunCodeCompiler: RCIF1 serialization failed: "
                      << error.what() << '\n';
            return 1;
        } catch (const std::exception& error) {
            std::cerr << "RunCodeCompiler: RCIF1 serialization failed: "
                      << error.what() << '\n';
            return 1;
        }

        std::ofstream output(argv[3], std::ios::binary | std::ios::trunc);
        if (!output) {
            std::cerr << "RunCodeCompiler: cannot open " << argv[3] << '\n';
            return 2;
        }
        if (!bytes.empty()) {
            output.write(reinterpret_cast<const char*>(bytes.data()),
                         static_cast<std::streamsize>(bytes.size()));
        }
        output.close();
        if (!output) {
            std::cerr << "RunCodeCompiler: cannot write " << argv[3] << '\n';
            return 2;
        }
        return 0;
    }

    if (argc >= 2 && std::string(argv[1]) == "emit-rcs") {
        if (argc != 4) {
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
        if (!compiler.compile(source, program, diagnostics, false)) {
            std::cerr << diagnostics.format(argv[2]);
            return 1;
        }

        rc::format::rcif::RcifFile file;
        rc::Diagnostics lowering_diagnostics;
        if (!rc::lower_to_rcif(program, compiler.hosts(), file,
                               lowering_diagnostics)) {
            std::cerr << lowering_diagnostics.format(argv[2]);
            return 1;
        }

        rc::backend::D37Module d37;
        rc::Diagnostics backend_diagnostics;
        if (!rc::backend::lower_to_d37(file, d37, backend_diagnostics)) {
            std::cerr << backend_diagnostics.format(argv[2]);
            return 1;
        }

        rc::format::Bytes bytes;
        rc::Diagnostics emitter_diagnostics;
        if (!rc::backend::emit_rcs_container(d37, bytes, emitter_diagnostics)) {
            std::cerr << emitter_diagnostics.format(argv[2]);
            return 1;
        }

        std::ofstream output(argv[3], std::ios::binary | std::ios::trunc);
        if (!output) {
            std::cerr << "RunCodeCompiler: cannot open " << argv[3] << '\n';
            return 2;
        }
        if (!bytes.empty()) {
            output.write(reinterpret_cast<const char*>(bytes.data()),
                         static_cast<std::streamsize>(bytes.size()));
        }
        output.close();
        if (!output) {
            std::cerr << "RunCodeCompiler: cannot write " << argv[3] << '\n';
            return 2;
        }
        return 0;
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
