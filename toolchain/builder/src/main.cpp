// RunCodeBuilder: M0 build orchestration around the system native toolchain.
//
// Commands:
//   link <input.obj>... -o <output.exe>
//   build <file.rc> -o <output.exe> [--compiler <RunCodeCompiler.exe>]
//
// The Builder is a standalone executable and owns no code generator.  `build`
// asks RunCodeCompiler for an object through `emit-aot-obj`, and `link` /
// `build` delegate the final link step to the system gcc-compatible driver
// (w64devkit or any mingw-w64 gcc, overridable through RC_AOT_CC).  No shell is
// involved: every child process is started directly with quoted arguments.
// The compiler and linker diagnostics are inherited unchanged.
//
// Exit codes: 0 success, 1 compile/assembly/link failure, 2 usage or I/O error.

#include <cstdlib>
#include <fstream>
#include <iostream>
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

const char* const kBuilderName = "RunCodeBuilder";

void print_help(std::ostream& out) {
    out << "RunCodeBuilder M0\n"
        << "Usage:\n"
        << "  RunCodeBuilder link <input.obj>... -o <output.exe>\n"
        << "  RunCodeBuilder build <file.rc> -o <output.exe> "
           "[--compiler <RunCodeCompiler.exe>]\n"
        << "  RunCodeBuilder --version\n"
        << "  RunCodeBuilder --help\n"
        << "link uses the system gcc-compatible linker driver (set RC_AOT_CC to "
           "override).\n"
        << "build finds RunCodeCompiler via --compiler, RC_COMPILER, the "
           "RunCodeBuilder\n"
        << "directory, then PATH, and links through the same driver.\n"
        << "Exit codes: 0 success, 1 compile/assembly/link failure, 2 "
           "usage/I/O.\n";
}

int usage_error(const std::string& message) {
    std::cerr << kBuilderName << ": " << message << '\n'
              << "Try '" << kBuilderName << " --help'.\n";
    return 2;
}

struct LinkOptions {
    std::vector<std::string> objects;
    std::string output;
};

struct BuildOptions {
    std::string source;
    std::string output;
    std::string compiler;
    bool has_source = false;
    bool has_compiler = false;
};

bool parse_link_options(const std::vector<std::string>& args,
                        LinkOptions& options, std::string& error) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& argument = args[i];
        if (argument == "-o") {
            if (i + 1 >= args.size()) {
                error = "missing value after -o";
                return false;
            }
            if (!options.output.empty()) {
                error = "duplicate -o option";
                return false;
            }
            options.output = args[++i];
            if (options.output.empty()) {
                error = "empty output path";
                return false;
            }
        } else if (!argument.empty() && argument[0] == '-') {
            error = "unsupported option '" + argument + "'";
            return false;
        } else {
            options.objects.push_back(argument);
        }
    }
    if (options.objects.empty()) {
        error = "link requires at least one input object";
        return false;
    }
    if (options.output.empty()) {
        error = "link requires -o <output.exe>";
        return false;
    }
    return true;
}

bool parse_build_options(const std::vector<std::string>& args,
                         BuildOptions& options, std::string& error) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& argument = args[i];
        if (argument == "-o") {
            if (i + 1 >= args.size()) {
                error = "missing value after -o";
                return false;
            }
            if (!options.output.empty()) {
                error = "duplicate -o option";
                return false;
            }
            options.output = args[++i];
            if (options.output.empty()) {
                error = "empty output path";
                return false;
            }
        } else if (argument == "--compiler") {
            if (i + 1 >= args.size()) {
                error = "missing value after --compiler";
                return false;
            }
            if (options.has_compiler) {
                error = "duplicate --compiler option";
                return false;
            }
            options.compiler = args[++i];
            options.has_compiler = true;
            if (options.compiler.empty()) {
                error = "empty compiler path";
                return false;
            }
        } else if (!argument.empty() && argument[0] == '-') {
            error = "unsupported option '" + argument + "'";
            return false;
        } else {
            if (options.has_source) {
                error = "multiple source files are not supported";
                return false;
            }
            options.source = argument;
            options.has_source = true;
        }
    }
    if (!options.has_source) {
        error = "build requires <file.rc>";
        return false;
    }
    if (options.output.empty()) {
        error = "build requires -o <output.exe>";
        return false;
    }
    return true;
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

struct RunResult {
    bool started = false;
    unsigned long exit_code = 0;
};

// Starts one child process directly (no shell) and waits for it.  Standard
// handles are inherited so compiler and linker diagnostics reach the caller.
RunResult run_program(const std::string& program,
                      const std::vector<std::string>& arguments) {
    RunResult result;
    std::string command = quote_windows_argument(program);
    for (const std::string& argument : arguments) {
        command.push_back(' ');
        command += quote_windows_argument(argument);
    }
    std::vector<char> command_line(command.begin(), command.end());
    command_line.push_back('\0');

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessA(program.c_str(), command_line.data(), nullptr, nullptr,
                        TRUE, 0, nullptr, nullptr, &startup, &process)) {
        const DWORD error = GetLastError();
        std::cerr << kBuilderName << ": cannot start '" << program
                  << "' (Windows error " << error << ")\n";
        return result;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 0;
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    result.started = true;
    result.exit_code = exit_code;
    return result;
}

bool path_exists(const std::string& path) {
    return !path.empty() &&
           GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool directory_exists(const std::string& path) {
    const DWORD attributes = GetFileAttributesA(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool nonempty_file(const std::string& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    return static_cast<bool>(input) && input.tellg() > 0;
}

std::string join_path(const std::string& directory, const std::string& name) {
    if (directory.empty()) return name;
    std::string path = directory;
    if (path.back() != '\\' && path.back() != '/') path.push_back('\\');
    path += name;
    return path;
}

std::string system_temp_directory() {
    char buffer[MAX_PATH + 1];
    const DWORD length = GetTempPathA(MAX_PATH, buffer);
    if (length > 0 && length <= MAX_PATH) return std::string(buffer);
    return std::string(".");
}

std::string executable_directory() {
    char buffer[MAX_PATH + 1];
    const DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return {};
    const std::string path(buffer, length);
    const std::size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) return std::string(".");
    if (slash == 0) return path.substr(0, 1);
    return path.substr(0, slash);
}

// The same lookup order as RunCodeCompiler: RC_AOT_CC, then the usual
// w64devkit locations, then PATH.
std::string find_system_driver() {
    if (const char* override_path = std::getenv("RC_AOT_CC")) {
        if (*override_path != '\0') return std::string(override_path);
    }
    const char* local_app_data = std::getenv("LOCALAPPDATA");
    if (local_app_data != nullptr && *local_app_data != '\0') {
        const std::string candidate =
            std::string(local_app_data) +
            "\\tools\\w64devkit\\bin\\gcc.exe";
        if (path_exists(candidate)) return candidate;
    }
    const char* program_files = std::getenv("ProgramFiles");
    if (program_files != nullptr && *program_files != '\0') {
        const std::string candidate =
            std::string(program_files) + "\\w64devkit\\bin\\gcc.exe";
        if (path_exists(candidate)) return candidate;
    }
    const std::string root_candidate = "C:\\w64devkit\\bin\\gcc.exe";
    if (path_exists(root_candidate)) return root_candidate;
    char buffer[MAX_PATH + 1];
    const DWORD found = SearchPathA(nullptr, "gcc.exe", nullptr, MAX_PATH,
                                    buffer, nullptr);
    if (found > 0 && found < MAX_PATH) return std::string(buffer);
    return {};
}

// Locates RunCodeCompiler: explicit --compiler, RC_COMPILER, the executable's
// own directory, then PATH.  An explicit value that does not exist is an error,
// never a silent fall-through.
std::string find_compiler(const std::string& explicit_path,
                          std::string& error) {
    if (!explicit_path.empty()) {
        if (!path_exists(explicit_path)) {
            error = "compiler not found: " + explicit_path;
            return {};
        }
        return explicit_path;
    }
    const char* environment = std::getenv("RC_COMPILER");
    if (environment != nullptr && *environment != '\0') {
        if (!path_exists(environment)) {
            error = "compiler not found (RC_COMPILER): " +
                    std::string(environment);
            return {};
        }
        return std::string(environment);
    }
    const std::string sibling =
        join_path(executable_directory(), "RunCodeCompiler.exe");
    if (path_exists(sibling)) return sibling;
    char buffer[MAX_PATH + 1];
    const DWORD found = SearchPathA(nullptr, "RunCodeCompiler.exe", nullptr,
                                    MAX_PATH, buffer, nullptr);
    if (found > 0 && found < MAX_PATH) return std::string(buffer);
    error = "cannot find RunCodeCompiler.exe (use --compiler, set RC_COMPILER, "
            "place it next to RunCodeBuilder, or add it to PATH)";
    return {};
}

bool output_directory_exists(const std::string& output_path) {
    const std::size_t slash = output_path.find_last_of("\\/");
    if (slash == std::string::npos) return true;
    std::string directory = output_path.substr(0, slash);
    if (directory.empty()) return true;
    if (directory.size() == 2 && directory[1] == ':') directory.push_back('\\');
    return directory_exists(directory);
}

// Removes the temporary object on every exit path.
struct TempObjectPath {
    std::string path;
    ~TempObjectPath() {
        if (!path.empty()) DeleteFileA(path.c_str());
    }
};

std::string make_unique_temp_object() {
    const std::string directory = system_temp_directory();
    static unsigned counter = 0;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        const std::string path =
            join_path(directory, "rc_builder_" +
                                     std::to_string(GetCurrentProcessId()) +
                                     "_" + std::to_string(++counter) + "_" +
                                     std::to_string(GetTickCount64()) + ".obj");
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

// Links one or more native objects with the system gcc-compatible driver.
int link_objects(const std::vector<std::string>& objects,
                 const std::string& output_path) {
    for (const std::string& object : objects) {
        if (!path_exists(object)) {
            std::cerr << kBuilderName << ": input object not found: " << object
                      << '\n';
            return 2;
        }
    }
    if (!output_directory_exists(output_path)) {
        std::cerr << kBuilderName << ": cannot write " << output_path
                  << " (output directory does not exist)\n";
        return 2;
    }

    const std::string driver = find_system_driver();
    if (driver.empty()) {
        std::cerr << kBuilderName << ": no system linker driver found "
                     "(set RC_AOT_CC to a w64devkit/mingw-w64 gcc executable)\n";
        return 2;
    }

    std::vector<std::string> arguments;
    arguments.push_back("-o");
    arguments.push_back(output_path);
    for (const std::string& object : objects) arguments.push_back(object);

    const RunResult result = run_program(driver, arguments);
    if (!result.started) return 2;
    if (result.exit_code != 0) {
        std::cerr << kBuilderName << ": link failed (driver exit code "
                  << result.exit_code << ")\n";
        return 1;
    }
    if (!path_exists(output_path)) {
        std::cerr << kBuilderName << ": linker produced no output executable\n";
        return 1;
    }
    return 0;
}

// Orchestrates one source: RunCodeCompiler emit-aot-obj to a unique temporary
// object under the system temp directory, then link it to the requested exe.
// No code generation happens here.
int build_program(const BuildOptions& options) {
    std::string error;
    const std::string compiler = find_compiler(options.compiler, error);
    if (compiler.empty()) {
        std::cerr << kBuilderName << ": " << error << '\n';
        return 2;
    }

    TempObjectPath temp_object;
    temp_object.path = make_unique_temp_object();
    if (temp_object.path.empty()) {
        std::cerr << kBuilderName << ": cannot create a temporary object file "
                     "in "
                  << system_temp_directory() << '\n';
        return 2;
    }

    const RunResult compiled = run_program(
        compiler, {"emit-aot-obj", options.source, temp_object.path});
    if (!compiled.started) return 2;
    if (compiled.exit_code != 0) {
        std::cerr << kBuilderName << ": compiler failed (exit code "
                  << compiled.exit_code << ")\n";
        return compiled.exit_code == 2 ? 2 : 1;
    }
    if (!nonempty_file(temp_object.path)) {
        std::cerr << kBuilderName << ": compiler produced no object file\n";
        return 1;
    }
    return link_objects({temp_object.path}, options.output);
}

#else // _WIN32

int link_objects(const std::vector<std::string>&,
                 const std::string&) {
    std::cerr << kBuilderName
              << ": link requires a Windows host with a native gcc driver\n";
    return 1;
}

int build_program(const BuildOptions&) {
    std::cerr << kBuilderName
              << ": build requires a Windows host with a native gcc driver\n";
    return 1;
}

#endif // _WIN32

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_help(std::cerr);
        return 2;
    }

    const std::string command = argv[1];
    if (command == "--help" || command == "-h") {
        if (argc != 2) {
            return usage_error("unexpected arguments after " + command);
        }
        print_help(std::cout);
        return 0;
    }
    if (command == "--version" || command == "-v") {
        if (argc != 2) {
            return usage_error("unexpected arguments after " + command);
        }
        std::cout << "RunCodeBuilder M0 (language version 1, subset M0)\n";
        return 0;
    }

    const std::vector<std::string> args(argv + 2, argv + argc);
    if (command == "link") {
        LinkOptions options;
        std::string error;
        if (!parse_link_options(args, options, error)) {
            return usage_error(error);
        }
        return link_objects(options.objects, options.output);
    }
    if (command == "build") {
        BuildOptions options;
        std::string error;
        if (!parse_build_options(args, options, error)) {
            return usage_error(error);
        }
        return build_program(options);
    }

    return usage_error("unknown command '" + command + "'");
}
