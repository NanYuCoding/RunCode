#include "rc/aot/aot_x64.hpp"
#include "rc/backend/d37_backend.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"

#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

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
              << "  RunCodeCompiler emit-aot-asm <file.rc> <out.s>\n"
              << "  RunCodeCompiler emit-aot-obj <file.rc> <out.obj>\n"
              << "  RunCodeCompiler aot <file.rc> <out.exe>\n"
              << "  RunCodeCompiler --version\n"
              << "  RunCodeCompiler --help\n";
}

// Compiles one source file through the M0 front end and the D17 RCIF1
// lowering. `exit_code` receives 1 for a compile/lowering failure and 2 for an
// input I/O failure.
bool compile_to_rcif(const std::string& input_path,
                     rc::format::rcif::RcifFile& file, rc::Diagnostics& diagnostics,
                     int& exit_code) {
    bool read_ok = false;
    const std::string source = read_file(input_path, read_ok);
    if (!read_ok) {
        std::cerr << "RunCodeCompiler: cannot open " << input_path << '\n';
        exit_code = 2;
        return false;
    }

    rc::Program program;
    rc::Compiler compiler;
    if (!compiler.compile(source, program, diagnostics, false)) {
        std::cerr << diagnostics.format(input_path);
        exit_code = 1;
        return false;
    }
    if (!rc::lower_to_rcif(program, compiler.hosts(), file, diagnostics)) {
        std::cerr << diagnostics.format(input_path);
        exit_code = 1;
        return false;
    }
    return true;
}

int write_text_file(const std::string& path, const std::string& text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        std::cerr << "RunCodeCompiler: cannot open " << path << '\n';
        return 2;
    }
    if (!text.empty()) {
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    output.close();
    if (!output) {
        std::cerr << "RunCodeCompiler: cannot write " << path << '\n';
        return 2;
    }
    return 0;
}

#ifdef _WIN32

// Quotes one argument for the Windows CreateProcess command line (the
// CommandLineToArgvW quoting rules).
std::string quote_windows_argument(const std::string& argument) {
    if (argument.empty()) return "\"\"";
    if (argument.find_first_of(" \t\n\v\"") == std::string::npos) {
        return argument;
    }
    std::string quoted;
    quoted.reserve(argument.size() + 2);
    quoted.push_back('"');
    for (std::string::const_iterator it = argument.begin();; ++it) {
        std::size_t backslashes = 0;
        while (it != argument.end() && *it == '\\') {
            ++it;
            ++backslashes;
        }
        if (it == argument.end()) {
            quoted.append(backslashes * 2, '\\');
            break;
        }
        if (*it == '"') {
            quoted.append(backslashes * 2 + 1, '\\');
            quoted.push_back('"');
        } else {
            quoted.append(backslashes, '\\');
            quoted.push_back(*it);
        }
    }
    quoted.push_back('"');
    return quoted;
}

std::string aot_temp_directory() {
    char buffer[MAX_PATH + 1];
    const DWORD length = GetTempPathA(MAX_PATH, buffer);
    if (length > 0 && length <= MAX_PATH) return std::string(buffer);
    return std::string(".");
}

std::string make_unique_temp_file(const std::string& directory,
                                  const char* suffix) {
    static unsigned counter = 0;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        std::string path = directory;
        if (!path.empty() && path.back() != '\\' && path.back() != '/') {
            path.push_back('\\');
        }
        path += "rc_aot_" + std::to_string(GetCurrentProcessId()) + "_" +
                std::to_string(++counter) + "_" +
                std::to_string(GetTickCount64()) + suffix;
        const HANDLE handle =
            CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            return path;
        }
    }
    return {};
}

std::string find_aot_compiler() {
    if (const char* override_path = std::getenv("RC_AOT_CC")) {
        if (*override_path != '\0') return std::string(override_path);
    }
    const char* local_app_data = std::getenv("LOCALAPPDATA");
    if (local_app_data != nullptr && *local_app_data != '\0') {
        const std::string candidate =
            std::string(local_app_data) +
            "\\tools\\w64devkit\\bin\\gcc.exe";
        if (GetFileAttributesA(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
    }
    const char* program_files = std::getenv("ProgramFiles");
    if (program_files != nullptr && *program_files != '\0') {
        const std::string candidate =
            std::string(program_files) + "\\w64devkit\\bin\\gcc.exe";
        if (GetFileAttributesA(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
    }
    const std::string root_candidate = "C:\\w64devkit\\bin\\gcc.exe";
    if (GetFileAttributesA(root_candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return root_candidate;
    }
    char buffer[MAX_PATH + 1];
    const DWORD found = SearchPathA(nullptr, "gcc.exe", nullptr, MAX_PATH, buffer,
                                    nullptr);
    if (found > 0 && found < MAX_PATH) return std::string(buffer);
    return {};
}

struct TempAotFiles {
    std::string assembly;
    std::string object;
    std::string executable;
    ~TempAotFiles() {
        if (!assembly.empty()) DeleteFileA(assembly.c_str());
        if (!object.empty()) DeleteFileA(object.c_str());
        if (!executable.empty()) DeleteFileA(executable.c_str());
    }
};

// Runs the system gcc driver directly (never through a shell) with already
// quoted arguments. Returns 0 when the driver exits successfully, 1 when it
// exits non-zero and 2 when it cannot be started.
int invoke_aot_driver(const std::string& compiler,
                      const std::vector<std::string>& arguments,
                      const char* action) {
    std::string command = quote_windows_argument(compiler);
    for (const std::string& argument : arguments) {
        command.push_back(' ');
        command += quote_windows_argument(argument);
    }
    std::vector<char> command_line(command.begin(), command.end());
    command_line.push_back('\0');

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessA(compiler.c_str(), command_line.data(), nullptr, nullptr,
                        TRUE, 0, nullptr, nullptr, &startup, &process)) {
        const DWORD error = GetLastError();
        std::cerr << "RunCodeCompiler: cannot start '" << compiler
                  << "' (Windows error " << error << ")\n";
        return 2;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (exit_code != 0) {
        std::cerr << "RunCodeCompiler: " << action << " failed (exit code "
                  << exit_code << ")\n";
        return 1;
    }
    return 0;
}

// Copies the driver's temporary product to the requested path. Returns 0 on
// success, 1 when the driver produced no file and 2 on an output I/O failure.
int copy_aot_product(const std::string& source_path,
                     const std::string& output_path, const char* noun) {
    std::ifstream input(source_path, std::ios::binary);
    if (!input) {
        std::cerr << "RunCodeCompiler: assembler/linker produced no " << noun
                  << '\n';
        return 1;
    }
    std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
    if (!output) {
        std::cerr << "RunCodeCompiler: cannot open " << output_path << '\n';
        return 2;
    }
    output << input.rdbuf();
    output.close();
    if (!output) {
        std::cerr << "RunCodeCompiler: cannot write " << output_path << '\n';
        return 2;
    }
    return 0;
}

// Assembles a generated assembly text to a native object with `gcc -c`. The
// assembly and intermediate object live under the system temp directory and
// are removed on every exit path; the requested output is a copy of the
// driver's object. Exit codes: 0 success, 1 compile/assembly failure, 2
// usage/I/O (including a missing or unstartable gcc driver).
int assemble_aot_object(const std::string& assembly,
                        const std::string& output_path) {
    const std::string directory = aot_temp_directory();
    TempAotFiles files;
    files.assembly = make_unique_temp_file(directory, ".s");
    if (files.assembly.empty()) {
        std::cerr << "RunCodeCompiler: cannot create a temporary assembly file "
                     "in "
                  << directory << '\n';
        return 2;
    }
    files.object = files.assembly + ".obj";

    const int write_result = write_text_file(files.assembly, assembly);
    if (write_result != 0) return write_result;

    const std::string compiler = find_aot_compiler();
    if (compiler.empty()) {
        std::cerr << "RunCodeCompiler: no system assembler/linker driver found "
                     "(set RC_AOT_CC to a w64devkit/mingw-w64 gcc executable)\n";
        return 2;
    }

    const int driver_result = invoke_aot_driver(
        compiler, {"-c", "-o", files.object, files.assembly}, "assembly");
    if (driver_result != 0) return driver_result;
    return copy_aot_product(files.object, output_path, "object");
}

// Assembles and links a generated assembly text with the system gcc driver
// (w64devkit or any mingw-w64 gcc, overridable through RC_AOT_CC). The
// compiler driver is used only as the assembler and linker; the generated
// program depends on no RunCode toolchain library. Exit codes: 0 success,
// 1 compile/assembly/link failure, 2 I/O.
int assemble_and_link_aot(const std::string& assembly,
                          const std::string& output_path) {
    const std::string directory = aot_temp_directory();
    TempAotFiles files;
    files.assembly = make_unique_temp_file(directory, ".s");
    if (files.assembly.empty()) {
        std::cerr << "RunCodeCompiler: cannot create a temporary assembly file "
                     "in "
                  << directory << '\n';
        return 2;
    }
    files.executable = files.assembly + ".exe";

    const int write_result = write_text_file(files.assembly, assembly);
    if (write_result != 0) return write_result;

    const std::string compiler = find_aot_compiler();
    if (compiler.empty()) {
        std::cerr << "RunCodeCompiler: no system assembler/linker driver found "
                     "(set RC_AOT_CC to a w64devkit/mingw-w64 gcc executable)\n";
        return 1;
    }

    // Existing `aot` behavior: a missing or invalid driver stays an
    // assembly/link failure (exit 1).
    const int driver_result = invoke_aot_driver(
        compiler, {"-o", files.executable, files.assembly}, "assembly/link");
    if (driver_result != 0) return 1;
    return copy_aot_product(files.executable, output_path, "executable");
}

#endif // _WIN32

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

    if (argc >= 2 && std::string(argv[1]) == "emit-aot-asm") {
        if (argc != 4) {
            print_help();
            return 2;
        }
        rc::format::rcif::RcifFile file;
        rc::Diagnostics diagnostics;
        int exit_code = 0;
        if (!compile_to_rcif(argv[2], file, diagnostics, exit_code)) {
            return exit_code;
        }
        std::string assembly;
        if (!rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics)) {
            std::cerr << diagnostics.format(argv[2]);
            return 1;
        }
        return write_text_file(argv[3], assembly);
    }

    if (argc >= 2 && std::string(argv[1]) == "emit-aot-obj") {
        if (argc != 4) {
            print_help();
            return 2;
        }
        rc::format::rcif::RcifFile file;
        rc::Diagnostics diagnostics;
        int exit_code = 0;
        if (!compile_to_rcif(argv[2], file, diagnostics, exit_code)) {
            return exit_code;
        }
        std::string assembly;
        if (!rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics)) {
            std::cerr << diagnostics.format(argv[2]);
            return 1;
        }
#ifdef _WIN32
        return assemble_aot_object(assembly, argv[3]);
#else
        std::cerr << "RunCodeCompiler: emit-aot-obj requires a Windows x64 "
                     "host and a w64devkit/mingw-w64 gcc driver\n";
        return 1;
#endif
    }

    if (argc >= 2 && std::string(argv[1]) == "aot") {
        if (argc != 4) {
            print_help();
            return 2;
        }
        rc::format::rcif::RcifFile file;
        rc::Diagnostics diagnostics;
        int exit_code = 0;
        if (!compile_to_rcif(argv[2], file, diagnostics, exit_code)) {
            return exit_code;
        }
        std::string assembly;
        if (!rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics)) {
            std::cerr << diagnostics.format(argv[2]);
            return 1;
        }
#ifdef _WIN32
        return assemble_and_link_aot(assembly, argv[3]);
#else
        std::cerr << "RunCodeCompiler: the aot command requires a Windows x64 "
                     "host and a w64devkit/mingw-w64 gcc driver\n";
        return 1;
#endif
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
