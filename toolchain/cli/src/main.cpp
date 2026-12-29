#include "rc/backend/d37_verifier.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/runner/d37_jit.hpp"
#include "rc/runner/d37_vm.hpp"
#include "rc/runner/interpreter.hpp"

#include <cstddef>
#include <cstdint>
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
              << "  RunCodeCLI run-rcs <file.rcs>\n"
              << "  RunCodeCLI run-jit-rcs <file.rcs>\n"
              << "  RunCodeCLI load-rcs <file.rcs>\n"
              << "  RunCodeCLI verify-rcs <file.rcs>\n"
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

int load_rcs_file(const std::string& path) {
    bool read_ok = false;
    const std::string bytes = read_file(path, read_ok);
    if (!read_ok) {
        std::cerr << "RunCodeCLI: cannot open " << path << '\n';
        return 2;
    }

    rc::format::Bytes container(
        reinterpret_cast<const std::uint8_t*>(bytes.data()),
        reinterpret_cast<const std::uint8_t*>(bytes.data()) + bytes.size());
    rc::backend::LoadedProgram program;
    rc::Diagnostics diagnostics;
    if (!rc::backend::load_and_link_rcs(container, program, diagnostics)) {
        std::cerr << diagnostics.format(path);
        return 1;
    }

    std::size_t function_count = 0;
    std::size_t global_count = 0;
    std::size_t import_count = 0;
    std::size_t resolved_import_count = 0;
    std::size_t unresolved_import_count = 0;
    for (const rc::backend::LoadedModule& module : program.modules) {
        function_count += module.functions.size();
        global_count += module.globals.size();
        for (const rc::backend::LoadedImport& import : module.imports) {
            ++import_count;
            if (import.resolution ==
                rc::backend::LoadedImportResolution::ResolvedSymbol) {
                ++resolved_import_count;
            } else if (import.resolution ==
                       rc::backend::LoadedImportResolution::UnresolvedHost) {
                ++unresolved_import_count;
            }
        }
    }

    std::cout << "RCS1 load OK: " << program.modules.size()
              << " module(s) selected, " << program.excluded_modules.size()
              << " excluded\n";
    for (const rc::backend::LoadedModule& module : program.modules) {
        std::cout << "  module " << module.module_id << " (target="
                  << module.target_id << " init_rank=" << module.init_rank
                  << "): " << module.functions.size() << " function(s), "
                  << module.globals.size() << " global(s), "
                  << module.symbols.size() << " symbol(s), "
                  << module.imports.size() << " import(s), init=[";
        for (std::size_t index = 0; index < module.init_functions.size(); ++index) {
            if (index != 0) std::cout << ", ";
            std::cout << module.init_functions[index];
        }
        std::cout << "]\n";
    }
    std::cout << "functions=" << function_count << " globals=" << global_count
              << " imports=" << import_count << " resolved=" << resolved_import_count
              << " unresolved=" << unresolved_import_count << '\n';
    std::cout << "init order: ";
    for (std::size_t index = 0; index < program.init_order.size(); ++index) {
        if (index != 0) std::cout << ", ";
        std::cout << program.modules[program.init_order[index]].module_id;
    }
    std::cout << '\n';
    for (const rc::backend::LoadedUnresolvedImport& unresolved :
         program.unresolved_imports) {
        std::cout << "unresolved: module " << unresolved.module_id << " import "
                  << unresolved.import_index << " " << unresolved.name
                  << (unresolved.host ? " (host)" : "") << '\n';
    }
    return 0;
}

int verify_rcs_file(const std::string& path) {
    bool read_ok = false;
    const std::string bytes = read_file(path, read_ok);
    if (!read_ok) {
        std::cerr << "RunCodeCLI: cannot open " << path << '\n';
        return 2;
    }

    rc::format::Bytes container(
        reinterpret_cast<const std::uint8_t*>(bytes.data()),
        reinterpret_cast<const std::uint8_t*>(bytes.data()) + bytes.size());
    rc::backend::LoadedProgram program;
    rc::Diagnostics diagnostics;
    if (!rc::backend::load_and_link_rcs(container, program, diagnostics)) {
        std::cerr << diagnostics.format(path);
        return 1;
    }

    rc::Diagnostics verify_diagnostics;
    if (!rc::backend::verify_loaded_program(program, verify_diagnostics)) {
        std::cerr << verify_diagnostics.format(path);
        return 1;
    }

    std::size_t function_count = 0;
    std::size_t global_count = 0;
    std::size_t import_count = 0;
    std::size_t init_count = 0;
    for (const rc::backend::LoadedModule& module : program.modules) {
        function_count += module.functions.size();
        global_count += module.globals.size();
        import_count += module.imports.size();
        init_count += module.init_functions.size();
    }
    std::cout << "RCS1 verify OK: " << program.modules.size()
              << " module(s), " << function_count << " function(s), "
              << global_count << " global(s), " << import_count
              << " import(s), " << init_count << " init function(s)\n";
    return 0;
}

int run_rcs_file(const std::string& path) {
    bool read_ok = false;
    const std::string bytes = read_file(path, read_ok);
    if (!read_ok) {
        std::cerr << "RunCodeCLI: cannot open " << path << '\n';
        return 2;
    }

    rc::format::Bytes container(
        reinterpret_cast<const std::uint8_t*>(bytes.data()),
        reinterpret_cast<const std::uint8_t*>(bytes.data()) + bytes.size());
    rc::backend::LoadedProgram program;
    rc::Diagnostics diagnostics;
    if (!rc::backend::load_and_link_rcs(container, program, diagnostics)) {
        std::cerr << diagnostics.format(path);
        return 1;
    }

    rc::D37VM vm(program, [](int64_t value) { std::cout << value << '\n'; });
    const rc::ExecutionResult result = vm.run();
    if (!result.ok) {
        std::cerr << "runtime error[" << result.error_code << "]: "
                  << result.error_message << '\n';
        return 1;
    }
    return result.exit_code;
}

int run_jit_rcs_file(const std::string& path) {
    bool read_ok = false;
    const std::string bytes = read_file(path, read_ok);
    if (!read_ok) {
        std::cerr << "RunCodeCLI: cannot open " << path << '\n';
        return 2;
    }

    rc::format::Bytes container(
        reinterpret_cast<const std::uint8_t*>(bytes.data()),
        reinterpret_cast<const std::uint8_t*>(bytes.data()) + bytes.size());
    rc::backend::LoadedProgram program;
    rc::Diagnostics diagnostics;
    if (!rc::backend::load_and_link_rcs(container, program, diagnostics)) {
        std::cerr << diagnostics.format(path);
        return 1;
    }

    rc::D37JIT jit(program, [](int64_t value) { std::cout << value << '\n'; });
    const rc::ExecutionResult result = jit.run();
    if (!result.ok) {
        std::cerr << "JIT error[" << result.error_code << "]: "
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
    if (command == "run-rcs") {
        return run_rcs_file(path);
    }
    if (command == "run-jit-rcs") {
        return run_jit_rcs_file(path);
    }
    if (command == "load-rcs") {
        return load_rcs_file(path);
    }
    if (command == "verify-rcs") {
        return verify_rcs_file(path);
    }

    print_help();
    return 2;
}
