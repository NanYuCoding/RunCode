// RunCodeCompiler emit-aot-obj + RunCodeBuilder link/build tests.
//
// The real CLI binaries are driven end to end:
//   RunCodeCompiler emit-aot-obj <src> <obj>
//   RunCodeBuilder link <obj>... -o <exe>
//   RunCodeBuilder build <src> -o <exe> [--compiler <RunCodeCompiler.exe>]
//
// The requested object must be a real native x86-64 COFF object, and the
// Builder must link it through the system gcc driver into a standalone native
// executable whose stdout/exit code match the D37 VM, the D37 JIT and the M0
// AST interpreter.  The executable is scanned for bytecode/VM/JIT markers and
// its PE import table must contain only native CRT/kernel DLLs.  The tests also
// cover the exit-code contract (0 success, 1 compile/link failure, 2 usage/I/O),
// compiler discovery (--compiler, RC_COMPILER, sibling, PATH), the driver
// override (RC_AOT_CC) and temporary-object cleanup.
//
// Arguments: RunCodeBuilder, RunCodeCompiler, CMAKE_CXX_COMPILER (used to
// locate the gcc driver).  Needs Windows x64; the test links the toolchain
// libraries only to obtain the VM/JIT/M0 reference results, never the Builder
// or the generated executable.

#include "rc/backend/d37_backend.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/rcif.hpp"
#include "rc/runner/d37_jit.hpp"
#include "rc/runner/d37_vm.hpp"
#include "rc/runner/interpreter.hpp"

#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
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

namespace rcif = rc::format::rcif;
namespace backend = rc::backend;

int passed = 0;
int failed = 0;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (condition) {                                                       \
            ++passed;                                                          \
        } else {                                                               \
            ++failed;                                                          \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__ << ": "      \
                      << #condition << '\n';                                   \
        }                                                                      \
    } while (false)

std::string read_file(const std::filesystem::path& path, bool& ok) {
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

void write_text_file(const std::filesystem::path& path,
                     const std::string& text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    CHECK(static_cast<bool>(output));
    if (output) output << text;
}

// ---------------------------------------------------------------------------
// Process execution and stdout/stderr capture (Windows only)
// ---------------------------------------------------------------------------

struct ProcessResult {
    bool started = false;
    unsigned long exit_code = 0;
    std::string output; // merged stdout + stderr
};

#ifdef _WIN32

std::string quote_argument(const std::string& argument) {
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

ProcessResult run_process_capture(const std::string& program,
                                  const std::vector<std::string>& args) {
    ProcessResult result;
    std::string command = quote_argument(program);
    for (const std::string& argument : args) {
        command.push_back(' ');
        command += quote_argument(argument);
    }
    std::vector<char> mutable_command(command.begin(), command.end());
    mutable_command.push_back('\0');

    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    HANDLE read_end = INVALID_HANDLE_VALUE;
    HANDLE write_end = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&read_end, &write_end, &security, 0)) return result;
    if (!SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(read_end);
        CloseHandle(write_end);
        return result;
    }
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_end;
    startup.hStdError = write_end;
    PROCESS_INFORMATION process{};
    const BOOL created =
        CreateProcessA(program.c_str(), mutable_command.data(), nullptr,
                       nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                       &startup, &process);
    CloseHandle(write_end);
    if (!created) {
        CloseHandle(read_end);
        return result;
    }
    result.started = true;
    char buffer[4096];
    DWORD read = 0;
    while (ReadFile(read_end, buffer, sizeof(buffer), &read, nullptr) &&
           read > 0) {
        result.output.append(buffer, static_cast<std::size_t>(read));
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    result.exit_code = code;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(read_end);
    return result;
}

struct ScopedEnvironment {
    std::string name;
    std::string previous;
    bool had_previous = false;
    ScopedEnvironment(const std::string& variable, const std::string& value)
        : name(variable) {
        const char* old = std::getenv(variable.c_str());
        if (old != nullptr) {
            had_previous = true;
            previous = old;
        }
        _putenv_s(variable.c_str(), value.c_str());
    }
    ~ScopedEnvironment() {
        _putenv_s(name.c_str(), had_previous ? previous.c_str() : "");
    }
};

#else // _WIN32

ProcessResult run_process_capture(const std::string&,
                                  const std::vector<std::string>&) {
    return ProcessResult{};
}

struct ScopedEnvironment {
    ScopedEnvironment(const std::string&, const std::string&) {}
};

#endif // _WIN32

bool parse_prints(const std::string& output, std::vector<std::int64_t>& prints) {
    prints.clear();
    std::size_t start = 0;
    while (start < output.size()) {
        const std::size_t end = output.find('\n', start);
        std::string line =
            output.substr(start, end == std::string::npos ? std::string::npos
                                                          : end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            char* parse_end = nullptr;
            errno = 0;
            const long long value = std::strtoll(line.c_str(), &parse_end, 10);
            if (errno != 0 || parse_end != line.c_str() + line.size()) {
                return false;
            }
            prints.push_back(static_cast<std::int64_t>(value));
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Compiler / D37 pipeline (reference results only)
// ---------------------------------------------------------------------------

struct SourcePipeline {
    rc::HostTable hosts;
    rc::Program program;
    rcif::RcifFile file;
    backend::D37Module module;
    rc::format::Bytes container;
    backend::LoadedProgram loaded;
    rc::Diagnostics compile_diagnostics;
    rc::Diagnostics lowering_diagnostics;
    rc::Diagnostics backend_diagnostics;
    rc::Diagnostics emitter_diagnostics;
    rc::Diagnostics loader_diagnostics;
    bool ok = false;
};

SourcePipeline build_pipeline(const std::string& source) {
    SourcePipeline pipeline;
    rc::Compiler compiler;
    pipeline.hosts = compiler.hosts();
    if (!compiler.compile(source, pipeline.program,
                          pipeline.compile_diagnostics, true)) {
        return pipeline;
    }
    if (!rc::lower_to_rcif(pipeline.program, pipeline.hosts, pipeline.file,
                           pipeline.lowering_diagnostics)) {
        return pipeline;
    }
    if (!backend::lower_to_d37(pipeline.file, pipeline.module,
                               pipeline.backend_diagnostics)) {
        return pipeline;
    }
    if (!backend::emit_rcs_container(pipeline.module, pipeline.container,
                                     pipeline.emitter_diagnostics)) {
        return pipeline;
    }
    if (!backend::load_and_link_rcs(pipeline.container, pipeline.loaded,
                                    pipeline.loader_diagnostics)) {
        return pipeline;
    }
    pipeline.ok = true;
    return pipeline;
}

struct Outcome {
    rc::ExecutionResult result;
    std::vector<std::int64_t> prints;
};

Outcome run_vm(const backend::LoadedProgram& loaded) {
    Outcome outcome;
    rc::D37VM vm(loaded, [&outcome](std::int64_t value) {
        outcome.prints.push_back(value);
    });
    outcome.result = vm.run("main");
    return outcome;
}

Outcome run_jit(const backend::LoadedProgram& loaded) {
    Outcome outcome;
    rc::D37JIT::PrintFunction print = [&outcome](std::int64_t value) {
        outcome.prints.push_back(value);
    };
    rc::D37JIT jit(loaded, print);
    outcome.result = jit.run("main");
    return outcome;
}

Outcome run_m0(const SourcePipeline& pipeline) {
    Outcome outcome;
    rc::Interpreter interpreter(
        pipeline.program, pipeline.hosts,
        [&outcome](std::int64_t value) {
            outcome.prints.push_back(value);
        });
    outcome.result = interpreter.run();
    return outcome;
}

struct ExpectedOutcome {
    std::vector<std::int64_t> prints;
    int exit_code = 0;
};

// Runs the source through VM, JIT and M0, checks that all three agree and
// returns the shared outcome.
bool expected_from_pipeline(const std::string& label, const std::string& source,
                            ExpectedOutcome& expected) {
    SourcePipeline pipeline = build_pipeline(source);
    CHECK(pipeline.ok);
    if (!pipeline.ok) {
        std::cerr << label << ": pipeline failed\n"
                  << pipeline.compile_diagnostics.format("<test>")
                  << pipeline.lowering_diagnostics.format("<test>")
                  << pipeline.backend_diagnostics.format("<test>")
                  << pipeline.emitter_diagnostics.format("<test>")
                  << pipeline.loader_diagnostics.format("<test>") << "source:\n"
                  << source << '\n';
        return false;
    }
    const Outcome vm = run_vm(pipeline.loaded);
    const Outcome jit = run_jit(pipeline.loaded);
    const Outcome m0 = run_m0(pipeline);
    CHECK(vm.result.ok);
    CHECK(jit.result.ok);
    CHECK(m0.result.ok);
    if (!vm.result.ok || !jit.result.ok || !m0.result.ok) {
        std::cerr << label << ": runtime failure vm["
                  << vm.result.error_code << ":" << vm.result.error_message
                  << "] jit[" << jit.result.error_code << ":"
                  << jit.result.error_message << "] m0["
                  << m0.result.error_code << ":" << m0.result.error_message
                  << "]\n";
        return false;
    }
    CHECK(vm.prints == jit.prints);
    CHECK(vm.prints == m0.prints);
    CHECK(vm.result.exit_code == jit.result.exit_code);
    CHECK(vm.result.exit_code == m0.result.exit_code);
    expected.prints = vm.prints;
    expected.exit_code = vm.result.exit_code;
    return vm.prints == jit.prints && vm.prints == m0.prints &&
           vm.result.exit_code == jit.result.exit_code &&
           vm.result.exit_code == m0.result.exit_code;
}

// ---------------------------------------------------------------------------
// Native image inspection: PE imports, markers, COFF object header
// ---------------------------------------------------------------------------

std::uint16_t read_u16(const std::string& bytes, std::size_t offset) {
    return static_cast<std::uint16_t>(
        static_cast<unsigned char>(bytes[offset]) |
        (static_cast<unsigned char>(bytes[offset + 1]) << 8));
}

std::uint32_t read_u32(const std::string& bytes, std::size_t offset) {
    return static_cast<std::uint32_t>(
               static_cast<unsigned char>(bytes[offset])) |
           (static_cast<std::uint32_t>(
                static_cast<unsigned char>(bytes[offset + 1]))
            << 8) |
           (static_cast<std::uint32_t>(
                static_cast<unsigned char>(bytes[offset + 2]))
            << 16) |
           (static_cast<std::uint32_t>(
                static_cast<unsigned char>(bytes[offset + 3]))
            << 24);
}

bool parse_pe_imports(const std::string& bytes,
                      std::vector<std::string>& imports) {
    imports.clear();
    if (bytes.size() < 0x40) return false;
    if (bytes[0] != 'M' || bytes[1] != 'Z') return false;
    const std::uint32_t pe_offset = read_u32(bytes, 0x3c);
    if (static_cast<std::size_t>(pe_offset) + 24 > bytes.size()) return false;
    if (!(bytes[pe_offset] == 'P' && bytes[pe_offset + 1] == 'E' &&
          bytes[pe_offset + 2] == '\0' && bytes[pe_offset + 3] == '\0')) {
        return false;
    }
    if (read_u16(bytes, pe_offset + 4) != 0x8664) return false; // x86-64
    const std::uint16_t section_count = read_u16(bytes, pe_offset + 6);
    const std::uint16_t optional_size = read_u16(bytes, pe_offset + 20);
    const std::size_t optional = static_cast<std::size_t>(pe_offset) + 24;
    if (optional + optional_size > bytes.size()) return false;
    const std::uint16_t magic = read_u16(bytes, optional);
    std::size_t directories = 0;
    if (magic == 0x20b) { // PE32+
        directories = optional + 112;
    } else if (magic == 0x10b) { // PE32
        directories = optional + 96;
    } else {
        return false;
    }
    if (directories + 16 > optional + optional_size) return false;
    const std::uint32_t import_rva = read_u32(bytes, directories + 8);
    if (import_rva == 0) return true;

    const std::size_t sections = optional + optional_size;
    if (sections + static_cast<std::size_t>(section_count) * 40 >
        bytes.size()) {
        return false;
    }
    struct Section {
        std::uint32_t virtual_address;
        std::uint32_t virtual_size;
        std::uint32_t raw_pointer;
        std::uint32_t raw_size;
    };
    std::vector<Section> table;
    for (unsigned i = 0; i < section_count; ++i) {
        const std::size_t s = sections + i * 40;
        Section section;
        section.virtual_size = read_u32(bytes, s + 8);
        section.virtual_address = read_u32(bytes, s + 12);
        section.raw_size = read_u32(bytes, s + 16);
        section.raw_pointer = read_u32(bytes, s + 20);
        table.push_back(section);
    }
    auto rva_to_offset = [&bytes, &table](std::uint32_t rva,
                                          std::size_t& out) -> bool {
        for (const Section& section : table) {
            const std::uint64_t span =
                section.virtual_size > section.raw_size ? section.virtual_size
                                                        : section.raw_size;
            if (rva >= section.virtual_address &&
                static_cast<std::uint64_t>(rva) <
                    static_cast<std::uint64_t>(section.virtual_address) + span) {
                const std::uint64_t offset =
                    static_cast<std::uint64_t>(section.raw_pointer) +
                    (rva - section.virtual_address);
                if (offset < bytes.size()) {
                    out = static_cast<std::size_t>(offset);
                    return true;
                }
            }
        }
        return false;
    };

    std::size_t import_offset = 0;
    if (!rva_to_offset(import_rva, import_offset)) return false;
    for (std::size_t i = 0; i < 4096; ++i) {
        const std::size_t entry = import_offset + i * 20;
        if (entry + 20 > bytes.size()) return false;
        const std::uint32_t original_first_thunk = read_u32(bytes, entry);
        const std::uint32_t name_rva = read_u32(bytes, entry + 12);
        if (original_first_thunk == 0 && name_rva == 0) break;
        std::size_t name_offset = 0;
        if (name_rva == 0 || !rva_to_offset(name_rva, name_offset)) {
            return false;
        }
        std::string name;
        while (name_offset < bytes.size() && bytes[name_offset] != '\0' &&
               name.size() < 512) {
            name.push_back(bytes[name_offset++]);
        }
        if (name.empty()) return false;
        imports.push_back(name);
    }
    return true;
}

bool is_native_runtime_dll(std::string name) {
    for (char& c : name) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    static const char* const allowed[] = {"kernel32.dll", "msvcrt.dll",
                                          "ucrtbase.dll", "ntdll.dll"};
    for (const char* entry : allowed) {
        if (name == entry) return true;
    }
    return name.rfind("api-ms-win-crt-", 0) == 0;
}

const char* const kBytecodeMarkers[] = {
    "RCS1",           "RCSM1",         "RCSOpcode",      "RC-M",
    "RCIF",           "D37",           "rc_vm",          "rc_jit",
    "bytecode",       "RunCodeCompiler", "RunCodeBuilder", "RunCodeRunner",
    "RunCodeCLI",     "runcode"};

void check_native_image(const std::string& label,
                        const std::filesystem::path& exe_path) {
    bool ok = false;
    const std::string bytes = read_file(exe_path, ok);
    CHECK(ok);
    if (!ok) return;
    CHECK(bytes.size() > 256);

    std::vector<std::string> imports;
    const bool parsed = parse_pe_imports(bytes, imports);
    CHECK(parsed);
    if (!parsed) {
        std::cerr << label << ": cannot parse PE import table\n";
        return;
    }
    CHECK(!imports.empty());
    bool native_only = true;
    for (const std::string& dll : imports) {
        if (!is_native_runtime_dll(dll)) {
            native_only = false;
            std::cerr << label << ": unexpected native import '" << dll
                      << "'\n";
        }
    }
    CHECK(native_only);
    for (const char* marker : kBytecodeMarkers) {
        if (bytes.find(marker) != std::string::npos) {
            std::cerr << label << ": native image contains marker '" << marker
                      << "'\n";
        }
        CHECK(bytes.find(marker) == std::string::npos);
    }
}

void check_object_file(const std::string& label,
                       const std::filesystem::path& object_path) {
    bool ok = false;
    const std::string bytes = read_file(object_path, ok);
    CHECK(ok);
    if (!ok) return;
    CHECK(bytes.size() > 64);
    CHECK(bytes.size() >= 20);
    if (bytes.size() < 20) return;
    // A COFF object starts with IMAGE_FILE_HEADER: Machine (0x8664 for
    // x86-64), NumberOfSections, ...
    CHECK(read_u16(bytes, 0) == 0x8664);
    CHECK(read_u16(bytes, 2) > 0);
    CHECK(!(bytes[0] == 'M' && bytes[1] == 'Z'));
    CHECK(bytes.find(".intel_syntax") == std::string::npos);
    CHECK(bytes.find(".globl main") == std::string::npos);
    CHECK(bytes.find("main:") == std::string::npos);
    for (const char* marker : kBytecodeMarkers) {
        CHECK(bytes.find(marker) == std::string::npos);
    }
    (void)label;
}

// ---------------------------------------------------------------------------
// Test harness
// ---------------------------------------------------------------------------

std::string g_builder;
std::string g_compiler;
std::string g_gcc;
std::filesystem::path g_root;
std::filesystem::path g_private_temp;
int g_counter = 0;

std::string choose_gcc(const std::string& given) {
    namespace fs = std::filesystem;
    if (!given.empty()) {
        std::error_code error;
        const fs::path path(given);
        const fs::path sibling = path.parent_path() / "gcc.exe";
        if (fs::exists(sibling, error)) return sibling.string();
        const std::string name = path.filename().string();
        if (name.find("gcc") != std::string::npos ||
            name.find("g++") != std::string::npos ||
            name.find("c++") != std::string::npos) {
            return given;
        }
    }
    if (const char* override_path = std::getenv("RC_AOT_CC")) {
        if (override_path != nullptr && *override_path != '\0') {
            return override_path;
        }
    }
    if (const char* local_app_data = std::getenv("LOCALAPPDATA")) {
        if (local_app_data != nullptr && *local_app_data != '\0') {
            std::error_code error;
            const fs::path candidate = fs::path(local_app_data) / "tools" /
                                       "w64devkit" / "bin" / "gcc.exe";
            if (fs::exists(candidate, error)) return candidate.string();
        }
    }
    return {};
}

std::filesystem::path new_source_path(const std::string& label,
                                      const std::string& source) {
    const int index = ++g_counter;
    const std::filesystem::path path =
        g_root / (label + "_" + std::to_string(index) + ".rc");
    write_text_file(path, source);
    return path;
}

std::filesystem::path new_output_path(const std::string& label,
                                      const char* suffix) {
    const int index = ++g_counter;
    return g_root / (label + "_" + std::to_string(index) + suffix);
}

ProcessResult run_builder(const std::vector<std::string>& args) {
    return run_process_capture(g_builder, args);
}

ProcessResult run_compiler(const std::vector<std::string>& args) {
    return run_process_capture(g_compiler, args);
}

int count_files_with_prefix(const std::filesystem::path& directory,
                            const std::string& prefix) {
    std::error_code error;
    int count = 0;
    std::filesystem::directory_iterator it(directory, error);
    const std::filesystem::directory_iterator end;
    while (!error && it != end) {
        std::error_code entry_error;
        if (it->is_regular_file(entry_error)) {
            const std::string name = it->path().filename().string();
            if (name.rfind(prefix, 0) == 0) ++count;
        }
        it.increment(error);
    }
    return count;
}

// Runs the native executable, compares stdout/exit code with VM/JIT/M0 and
// inspects the PE image.
void verify_native_exe(const std::string& label,
                       const std::filesystem::path& exe_path,
                       const std::string& source) {
    ExpectedOutcome expected;
    const bool have_expected =
        expected_from_pipeline(label, source, expected);
    CHECK(std::filesystem::exists(exe_path));
    if (!std::filesystem::exists(exe_path)) return;
    const ProcessResult run = run_process_capture(exe_path.string(), {});
    CHECK(run.started);
    if (!run.started) return;
    std::vector<std::int64_t> prints;
    CHECK(parse_prints(run.output, prints));
    if (have_expected) {
        CHECK(prints == expected.prints);
        CHECK(run.exit_code ==
              static_cast<unsigned long>(expected.exit_code));
        if (prints != expected.prints ||
            run.exit_code != static_cast<unsigned long>(expected.exit_code)) {
            std::cerr << label << ": native (exit " << run.exit_code
                      << ") differs from VM (exit " << expected.exit_code
                      << "); stdout:\n"
                      << run.output << '\n';
        }
    }
    check_native_image(label, exe_path);
}

// ---------------------------------------------------------------------------
// CLI tests
// ---------------------------------------------------------------------------

void test_help_and_usage() {
    {
        const ProcessResult help = run_builder({"--help"});
        CHECK(help.started);
        CHECK(help.exit_code == 0);
        CHECK(help.output.find("link") != std::string::npos);
        CHECK(help.output.find("build") != std::string::npos);
        CHECK(help.output.find("--compiler") != std::string::npos);
        CHECK(help.output.find("-o") != std::string::npos);
    }
    {
        const ProcessResult help = run_builder({"-h"});
        CHECK(help.started);
        CHECK(help.exit_code == 0);
    }
    {
        const ProcessResult version = run_builder({"--version"});
        CHECK(version.started);
        CHECK(version.exit_code == 0);
        CHECK(version.output.find("RunCodeBuilder") != std::string::npos);
        CHECK(version.output.find("M0") != std::string::npos);
    }
    {
        const ProcessResult version = run_builder({"-v"});
        CHECK(version.started);
        CHECK(version.exit_code == 0);
    }

    // Usage errors: missing command, unknown command, missing arguments,
    // unsupported options, missing option values, duplicate/extra operands.
    const std::string dummy_output =
        new_output_path("usage_output", ".exe").string();
    CHECK(run_builder({}).exit_code == 2);
    CHECK(run_builder({"not-a-command"}).exit_code == 2);
    CHECK(run_builder({"--help", "extra"}).exit_code == 2);
    CHECK(run_builder({"--version", "extra"}).exit_code == 2);
    CHECK(run_builder({"link"}).exit_code == 2);
    CHECK(run_builder({"link", "input.obj"}).exit_code == 2);
    CHECK(run_builder({"link", "-o", dummy_output}).exit_code == 2);
    CHECK(run_builder({"link", "input.obj", "-o"}).exit_code == 2);
    CHECK(run_builder({"link", "input.obj", "-o", dummy_output, "--bogus"})
              .exit_code == 2);
    CHECK(run_builder({"link", "input.obj", "-o", dummy_output, "-o",
                       dummy_output})
              .exit_code == 2);
    CHECK(run_builder({"build"}).exit_code == 2);
    CHECK(run_builder({"build", "input.rc"}).exit_code == 2);
    CHECK(run_builder({"build", "input.rc", "-o"}).exit_code == 2);
    CHECK(run_builder({"build", "input.rc", "-o", dummy_output, "--bogus"})
              .exit_code == 2);
    CHECK(run_builder({"build", "input.rc", "-o", dummy_output, "--compiler"})
              .exit_code == 2);
    CHECK(run_builder({"build", "input.rc", "other.rc", "-o", dummy_output})
              .exit_code == 2);
    CHECK(run_builder({"build", "input.rc", "-o", dummy_output, "--compiler",
                       "a.exe", "--compiler", "b.exe"})
              .exit_code == 2);

    // Usage failures must not have created the output.
    CHECK(!std::filesystem::exists(dummy_output));
}

void test_emit_aot_obj() {
    const std::string source =
        "int main() { int x = 40; print(x + 2); return 7; }\n";
    const std::filesystem::path source_path = new_source_path("obj_src", source);

    {
        const ProcessResult help = run_compiler({"--help"});
        CHECK(help.started);
        CHECK(help.exit_code == 0);
        CHECK(help.output.find("emit-aot-obj") != std::string::npos);
        CHECK(help.output.find("emit-aot-asm") != std::string::npos);
        CHECK(help.output.find("aot") != std::string::npos);
    }

    // Usage errors -> 2.
    CHECK(run_compiler({"emit-aot-obj"}).exit_code == 2);
    CHECK(run_compiler({"emit-aot-obj", source_path.string()}).exit_code == 2);
    CHECK(run_compiler({"emit-aot-obj", source_path.string(),
                        new_output_path("obj_extra", ".obj").string(), "extra"})
              .exit_code == 2);

    const int temp_before = count_files_with_prefix(g_private_temp, "rc_aot_");

    // Missing source file -> 2 (I/O).
    {
        const std::filesystem::path object_path =
            new_output_path("obj_missing_src", ".obj");
        const ProcessResult result = run_compiler(
            {"emit-aot-obj", (g_root / "missing.rc").string(),
             object_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(result.output.find("cannot open") != std::string::npos);
        CHECK(!std::filesystem::exists(object_path));
    }
    // Output directory missing -> 2 (I/O).
    {
        const std::filesystem::path object_path =
            g_root / "missing_output_directory" / "out.obj";
        const ProcessResult result = run_compiler(
            {"emit-aot-obj", source_path.string(), object_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(!std::filesystem::exists(object_path));
    }
    // Front-end compile failure -> 1, no output object. (M8 makes the
    // zero-length array a checker error; the AOT zero-length guard is covered
    // directly by the hand-built RCIF1 tests in rc_aot_x64_tests.)
    {
        const std::string compile_error =
            "int[0] ga;\nint main() { return 0; }\n";
        const std::filesystem::path bad_source =
            new_source_path("obj_compile_error", compile_error);
        const std::filesystem::path object_path =
            new_output_path("obj_compile_error", ".obj");
        const ProcessResult result = run_compiler(
            {"emit-aot-obj", bad_source.string(), object_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 1);
        CHECK(result.output.find("E_SEMA_ARRAY_SIZE") != std::string::npos);
        CHECK(!std::filesystem::exists(object_path));
    }

    // Success: native COFF object, not assembly text.
    const std::filesystem::path object_path =
        new_output_path("obj_ok", ".obj");
    {
        const ProcessResult result = run_compiler(
            {"emit-aot-obj", source_path.string(), object_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        if (result.exit_code != 0) {
            std::cerr << "emit-aot-obj failed:\n" << result.output << '\n';
        }
    }
    CHECK(std::filesystem::exists(object_path));
    check_object_file("emit-aot-obj", object_path);
    CHECK(count_files_with_prefix(g_private_temp, "rc_aot_") == temp_before);

    // Missing/unstartable system driver -> 2 (I/O), temp files cleaned.
    {
        ScopedEnvironment environment(
            "RC_AOT_CC", (g_root / "missing_gcc_driver.exe").string());
        const std::filesystem::path out =
            new_output_path("obj_no_driver", ".obj");
        const ProcessResult result = run_compiler(
            {"emit-aot-obj", source_path.string(), out.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(!std::filesystem::exists(out));
    }
    CHECK(count_files_with_prefix(g_private_temp, "rc_aot_") == temp_before);

    // Existing emit-aot-asm stays unchanged.
    {
        const std::filesystem::path asm_path =
            new_output_path("asm_still", ".s");
        const ProcessResult result = run_compiler(
            {"emit-aot-asm", source_path.string(), asm_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        bool ok = false;
        const std::string assembly = read_file(asm_path, ok);
        CHECK(ok);
        CHECK(assembly.find(".intel_syntax noprefix") != std::string::npos);
        CHECK(assembly.find(".globl main") != std::string::npos);
    }

    // Existing aot command still produces and runs a native executable.
    {
        const std::filesystem::path exe_path =
            new_output_path("aot_still", ".exe");
        const ProcessResult result = run_compiler(
            {"aot", source_path.string(), exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        if (result.exit_code == 0) {
            verify_native_exe("aot still", exe_path, source);
        }
    }
    CHECK(count_files_with_prefix(g_private_temp, "rc_aot_") == temp_before);
}

void test_builder_link() {
    const std::string source =
        "int main() { int x = 40; print(x + 2); return 7; }\n";
    const std::filesystem::path source_path =
        new_source_path("link_src", source);
    const std::filesystem::path object_path =
        new_output_path("link_obj", ".obj");
    {
        const ProcessResult result = run_compiler(
            {"emit-aot-obj", source_path.string(), object_path.string()});
        CHECK(result.exit_code == 0);
    }
    CHECK(std::filesystem::exists(object_path));
    check_object_file("link object", object_path);

    // Usage errors for link.
    {
        const std::string out = new_output_path("link_usage", ".exe").string();
        CHECK(run_builder({"link"}).exit_code == 2);
        CHECK(run_builder({"link", object_path.string()}).exit_code == 2);
        CHECK(run_builder({"link", "-o", out}).exit_code == 2);
        CHECK(run_builder(
                  {"link", object_path.string(), "-o", out, "--bogus"})
                  .exit_code == 2);
        CHECK(run_builder({"link", object_path.string(), "-o"}).exit_code == 2);
        CHECK(run_builder({"link", object_path.string(), "-o", out, "-o", out})
                  .exit_code == 2);
    }

    // Success: link one object and run the native executable.
    const std::filesystem::path exe_path =
        new_output_path("link_exe", ".exe");
    {
        const int builder_temp_before =
            count_files_with_prefix(g_private_temp, "rc_builder_");
        const ProcessResult result = run_builder(
            {"link", object_path.string(), "-o", exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        if (result.exit_code != 0) {
            std::cerr << "builder link failed:\n" << result.output << '\n';
        }
        CHECK(count_files_with_prefix(g_private_temp, "rc_builder_") ==
              builder_temp_before);
    }
    verify_native_exe("link", exe_path, source);

    // Multiple objects: a normal second native object defines an unused
    // helper; the AOT object still has the only main.
    {
        const std::filesystem::path extra_source =
            new_output_path("link_extra", ".c");
        write_text_file(extra_source,
                        "int rc_builder_extra_helper(void) { return 1; }\n");
        const std::filesystem::path extra_object =
            new_output_path("link_extra", ".o");
        const ProcessResult compile = run_process_capture(
            g_gcc, {"-c", extra_source.string(), "-o", extra_object.string()});
        CHECK(compile.started);
        CHECK(compile.exit_code == 0);
        CHECK(std::filesystem::exists(extra_object));
        const std::filesystem::path multi_exe =
            new_output_path("link_multi", ".exe");
        const ProcessResult result = run_builder(
            {"link", object_path.string(), extra_object.string(), "-o",
             multi_exe.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        verify_native_exe("link multi", multi_exe, source);
    }

    // Nonexistent input object -> 2 (I/O).
    {
        const std::filesystem::path missing_object =
            g_root / "definitely_missing.obj";
        const std::filesystem::path out =
            new_output_path("link_missing_obj", ".exe");
        const ProcessResult result = run_builder(
            {"link", missing_object.string(), "-o", out.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(result.output.find("not found") != std::string::npos);
        CHECK(!std::filesystem::exists(out));
    }

    // Link failure (not an object) -> 1, driver diagnostics propagate.
    {
        const std::filesystem::path junk =
            new_output_path("link_junk", ".obj");
        write_text_file(junk, "this is not a native object\n");
        const std::filesystem::path out =
            new_output_path("link_junk_exe", ".exe");
        const ProcessResult result =
            run_builder({"link", junk.string(), "-o", out.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 1);
        CHECK(result.output.find("link failed") != std::string::npos);
        CHECK(!std::filesystem::exists(out));
    }

    // Link failure (duplicate main) -> 1.
    {
        const std::filesystem::path out =
            new_output_path("link_duplicate_main", ".exe");
        const ProcessResult result = run_builder(
            {"link", object_path.string(), object_path.string(), "-o",
             out.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 1);
        CHECK(result.output.find("link failed") != std::string::npos);
    }

    // Missing output directory -> 2 (I/O), no output.
    {
        const std::filesystem::path out =
            g_root / "missing_output_directory" / "out.exe";
        const ProcessResult result = run_builder(
            {"link", object_path.string(), "-o", out.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(result.output.find("output directory") != std::string::npos);
        CHECK(!std::filesystem::exists(out));
    }

    // Missing system driver (RC_AOT_CC override) -> 2 (I/O), no output.
    {
        ScopedEnvironment environment(
            "RC_AOT_CC", (g_root / "missing_link_driver.exe").string());
        const std::filesystem::path out =
            new_output_path("link_no_driver", ".exe");
        const ProcessResult result = run_builder(
            {"link", object_path.string(), "-o", out.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(!std::filesystem::exists(out));
    }
}

void test_builder_build() {
    const std::string source =
        "int add(int a, int b) { return a + b; }\n"
        "int g = 5;\n"
        "int main() {\n"
        "    int s = 0;\n"
        "    int i = 0;\n"
        "    while (i < 4) {\n"
        "        s = s + add(i, g);\n"
        "        i = i + 1;\n"
        "    }\n"
        "    print(s);\n"
        "    return s;\n"
        "}\n";
    const std::filesystem::path source_path =
        new_source_path("build_src", source);

    // Default lookup: no --compiler and no RC_COMPILER falls back to the
    // RunCodeCompiler.exe sibling next to RunCodeBuilder.exe.
    {
        ScopedEnvironment environment("RC_COMPILER", "");
        const int builder_temp_before =
            count_files_with_prefix(g_private_temp, "rc_builder_");
        const int aot_temp_before =
            count_files_with_prefix(g_private_temp, "rc_aot_");
        const std::filesystem::path exe_path =
            new_output_path("build_exe", ".exe");
        const ProcessResult result = run_builder(
            {"build", source_path.string(), "-o", exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        if (result.exit_code != 0) {
            std::cerr << "builder build failed:\n" << result.output << '\n';
        }
        verify_native_exe("build", exe_path, source);
        CHECK(count_files_with_prefix(g_private_temp, "rc_builder_") ==
              builder_temp_before);
        CHECK(count_files_with_prefix(g_private_temp, "rc_aot_") ==
              aot_temp_before);
    }

    // Explicit --compiler wins over a broken RC_COMPILER.
    {
        ScopedEnvironment environment(
            "RC_COMPILER", (g_root / "missing_compiler_from_env.exe").string());
        const std::filesystem::path exe_path =
            new_output_path("build_explicit_compiler", ".exe");
        const ProcessResult result = run_builder(
            {"build", source_path.string(), "-o", exe_path.string(),
             "--compiler", g_compiler});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        verify_native_exe("build explicit compiler", exe_path, source);
    }

    // RC_COMPILER is used when no --compiler is given.
    {
        ScopedEnvironment environment("RC_COMPILER", g_compiler);
        const std::filesystem::path exe_path =
            new_output_path("build_env_compiler", ".exe");
        const ProcessResult result = run_builder(
            {"build", source_path.string(), "-o", exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        verify_native_exe("build env compiler", exe_path, source);
    }

    // PATH fallback: a copy of the Builder has no sibling compiler, so the
    // compiler must be found through PATH.
    {
        const std::filesystem::path isolated =
            g_root / "isolated_builder_directory";
        std::error_code error;
        std::filesystem::create_directories(isolated, error);
        CHECK(!error);
        const std::filesystem::path copied = isolated / "RunCodeBuilder.exe";
        error.clear();
        std::filesystem::copy_file(g_builder, copied,
                                   std::filesystem::copy_options::overwrite_existing,
                                   error);
        CHECK(!error);
        const std::string compiler_directory =
            std::filesystem::path(g_compiler).parent_path().string();
        const char* old_path = std::getenv("PATH");
        ScopedEnvironment compiler_environment("RC_COMPILER", "");
        ScopedEnvironment path_environment(
            "PATH", compiler_directory + ";" +
                        (old_path != nullptr ? std::string(old_path)
                                             : std::string()));
        const std::filesystem::path exe_path =
            new_output_path("build_path_compiler", ".exe");
        const ProcessResult result = run_process_capture(
            copied.string(),
            {"build", source_path.string(), "-o", exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        if (result.exit_code != 0) {
            std::cerr << "builder PATH fallback failed:\n"
                      << result.output << '\n';
        }
        verify_native_exe("build PATH compiler", exe_path, source);
    }

    // Nonexistent explicit compiler -> 2, no output.
    {
        const std::filesystem::path exe_path =
            new_output_path("build_no_compiler", ".exe");
        const ProcessResult result = run_builder(
            {"build", source_path.string(), "-o", exe_path.string(),
             "--compiler", (g_root / "missing_compiler.exe").string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(result.output.find("compiler not found") != std::string::npos);
        CHECK(!std::filesystem::exists(exe_path));
    }

    // Nonexistent RC_COMPILER (no --compiler) -> 2, no output.
    {
        ScopedEnvironment environment(
            "RC_COMPILER", (g_root / "missing_env_compiler.exe").string());
        const std::filesystem::path exe_path =
            new_output_path("build_env_compiler_missing", ".exe");
        const ProcessResult result = run_builder(
            {"build", source_path.string(), "-o", exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(result.output.find("RC_COMPILER") != std::string::npos);
        CHECK(!std::filesystem::exists(exe_path));
    }

    // Missing source: compiler reports the I/O error (2) and the Builder
    // propagates the diagnostic and the exit code.
    {
        ScopedEnvironment environment("RC_COMPILER", "");
        const int builder_temp_before =
            count_files_with_prefix(g_private_temp, "rc_builder_");
        const std::filesystem::path exe_path =
            new_output_path("build_missing_source", ".exe");
        const ProcessResult result = run_builder(
            {"build", (g_root / "missing_source.rc").string(), "-o",
             exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(result.output.find("cannot open") != std::string::npos);
        CHECK(!std::filesystem::exists(exe_path));
        CHECK(count_files_with_prefix(g_private_temp, "rc_builder_") ==
              builder_temp_before);
    }

    // Compile failure: compiler's 1 and its front-end diagnostic propagate;
    // no output and no temporary object. (M8 makes the zero-length array a
    // checker error; the AOT zero-length guard is covered directly by the
    // hand-built RCIF1 tests in rc_aot_x64_tests.)
    {
        ScopedEnvironment environment("RC_COMPILER", "");
        const std::filesystem::path bad_source = new_source_path(
            "build_compile_error", "int[0] ga;\nint main() { return 0; }\n");
        const int builder_temp_before =
            count_files_with_prefix(g_private_temp, "rc_builder_");
        const int aot_temp_before =
            count_files_with_prefix(g_private_temp, "rc_aot_");
        const std::filesystem::path exe_path =
            new_output_path("build_compile_error", ".exe");
        const ProcessResult result = run_builder(
            {"build", bad_source.string(), "-o", exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 1);
        CHECK(result.output.find("E_SEMA_ARRAY_SIZE") != std::string::npos);
        CHECK(!std::filesystem::exists(exe_path));
        CHECK(count_files_with_prefix(g_private_temp, "rc_builder_") ==
              builder_temp_before);
        CHECK(count_files_with_prefix(g_private_temp, "rc_aot_") ==
              aot_temp_before);
    }

    // Output directory missing: compilation succeeds, the link preflight is an
    // I/O error (2), and the temporary object is cleaned up.
    {
        ScopedEnvironment environment("RC_COMPILER", "");
        const int builder_temp_before =
            count_files_with_prefix(g_private_temp, "rc_builder_");
        const std::filesystem::path exe_path =
            g_root / "missing_output_directory" / "out.exe";
        const ProcessResult result = run_builder(
            {"build", source_path.string(), "-o", exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(result.output.find("output directory") != std::string::npos);
        CHECK(!std::filesystem::exists(exe_path));
        CHECK(count_files_with_prefix(g_private_temp, "rc_builder_") ==
              builder_temp_before);
    }

    // Missing system linker driver during build -> 2, temp object cleaned.
    {
        ScopedEnvironment compiler_environment("RC_COMPILER", "");
        ScopedEnvironment driver_environment(
            "RC_AOT_CC", (g_root / "missing_build_driver.exe").string());
        const int builder_temp_before =
            count_files_with_prefix(g_private_temp, "rc_builder_");
        const std::filesystem::path exe_path =
            new_output_path("build_no_driver", ".exe");
        const ProcessResult result = run_builder(
            {"build", source_path.string(), "-o", exe_path.string()});
        // emit-aot-obj also needs the driver, so the compiler reports 2.
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(!std::filesystem::exists(exe_path));
        CHECK(count_files_with_prefix(g_private_temp, "rc_builder_") ==
              builder_temp_before);
    }
}

} // namespace

#ifdef _WIN32
int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "rc_builder_tests: usage: rc_builder_tests "
                     "<RunCodeBuilder> <RunCodeCompiler> "
                     "[CMAKE_CXX_COMPILER]\n";
        return 2;
    }
    g_builder = argv[1];
    g_compiler = argv[2];
    if (argc >= 4) g_gcc = choose_gcc(argv[3]);
    if (g_gcc.empty()) {
        g_gcc = choose_gcc("");
    }
    if (!g_gcc.empty()) {
        _putenv_s("RC_AOT_CC", g_gcc.c_str());
    } else {
        std::cerr << "rc_builder_tests: no gcc-compatible driver found; "
                     "native object/link tests will be skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::current_path(error) /
             ("rc_builder_tests_" + std::to_string(stamp));
    CHECK(!error);
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    // Every child process uses this run's private temp directory. The cleanup
    // checks count rc_aot_*/rc_builder_* files only here, so concurrently
    // running tests that also write those prefixes into the shared system
    // TEMP can no longer change the count.
    g_private_temp = g_root / "temp";
    std::filesystem::create_directories(g_private_temp, error);
    if (error) {
        std::cerr << "rc_builder_tests: cannot create private temp directory: "
                  << g_private_temp << '\n';
        return 1;
    }
    ScopedEnvironment temp_environment("TEMP", g_private_temp.string());
    ScopedEnvironment tmp_environment("TMP", g_private_temp.string());

    test_help_and_usage();
    if (!g_gcc.empty()) {
        test_emit_aot_obj();
        test_builder_link();
        test_builder_build();
    }

    std::cout << "rc_builder_tests: " << passed << " passed, " << failed
              << " failed\n";
    std::filesystem::remove_all(g_root, error);
    return failed == 0 ? 0 : 1;
}
#else
int main() {
    std::cout << "rc_builder_tests: skipped (requires Windows x64)\n";
    return 0;
}
#endif
