// D17 RCIF1 -> native Windows x64 AOT stage-2B/2C tests, plus M0.1
// addressable-local lifetime and the structured runtime-error surface.
//
// The real compiler chain (RC source -> D17 RCIF1 -> AOT x64 assembly -> system
// gcc assemble/link) feeds a standalone native executable.  Its exit code and
// captured stdout are compared with the D37 VM, the D37 JIT and the M0 AST
// interpreter.  Stage 2B adds aggregate/array/struct ABI, pointers and
// references (including the D17 memory layout, pointer casts/equality/null,
// reference/rvalue-reference shapes, hidden global initialization and runtime
// bounds/null failures) on top of the stage-1 integer and stage-2A float/double
// subsets.  Stage 2C adds function values and function pointers as 8-byte
// native function-code addresses: LOAD_FUNC, CALL_INDIRECT with the static
// signature from the function-value type, function values in locals, params,
// returns, globals, struct fields and arrays, equality/casts/void* round
// trips, aggregate/float/reference signatures through indirect calls, and the
// null/invalid function-target runtime failures.
//
// M0.1 makes pointers/references to a callee's own locals stay valid after the
// callee returns (addressable and aggregate locals live in a per-activation
// heap block retained for the life of the program; locals with no ADDR_LOCAL
// instruction stay on the stack, which the M0 lowerer's ADDR_LOCAL+STORE write
// path leaves to read-only/hand-built slots).  Runtime failures no longer call
// abort(): the native executable must write the canonical
// `runtime error[CODE]: message` line to stderr and exit with status 1.  M0.1
// tests cover returned local addresses/references, address-of parameter,
// pointers kept in globals and struct fields, aggregate local address returns,
// recursive addressable locals, cross-call address stability (no
// use-after-return) and caller locals.
//
// Rejection tests cover the D17 opcodes/features that remain outside M0
// (methods, virtual flags/inheritance, heap, static, checked flags, zero-length
// arrays, ...) and malformed RCIF1 (including indirect-call argc/signature
// validation); CLI tests cover `emit-aot-asm` and `aot` exit codes.
//
// The executable/CLI tests need a Windows x64 host and a gcc-compatible
// assembler/link driver (w64devkit).  The test receives RunCodeCompiler,
// CMAKE_CXX_COMPILER and the M0 conformance manifest as arguments.

#include "rc/aot/aot_x64.hpp"
#include "rc/backend/d37_backend.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/rcif.hpp"
#include "rc/runner/d37_jit.hpp"
#include "rc/runner/d37_vm.hpp"
#include "rc/runner/interpreter.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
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
namespace fmt = rc::format;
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

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> fields;
    std::size_t start = 0;
    while (true) {
        const std::size_t tab = line.find('\t', start);
        if (tab == std::string::npos) {
            fields.push_back(line.substr(start));
            break;
        }
        fields.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
    return fields;
}

// ---------------------------------------------------------------------------
// Process execution and stdout capture (Windows only)
// ---------------------------------------------------------------------------

struct ProcessResult {
    bool started = false;
    unsigned long exit_code = 0;
    std::string output;       // stdout (run_capture merges stdout+stderr here)
    std::string error_output; // stderr, filled only by run_capture_split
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

ProcessResult run_capture(const std::string& program,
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

// Same as run_capture, but stdout and stderr are captured into separate pipes
// so the structured runtime-error diagnostic can be asserted to be on stderr
// (and not on stdout).  The M0.1 tests run tiny programs, so reading stdout to
// EOF and then stderr cannot fill either pipe buffer and deadlock.
ProcessResult run_capture_split(const std::string& program,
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
    HANDLE out_read = INVALID_HANDLE_VALUE;
    HANDLE out_write = INVALID_HANDLE_VALUE;
    HANDLE err_read = INVALID_HANDLE_VALUE;
    HANDLE err_write = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&out_read, &out_write, &security, 0)) return result;
    if (!CreatePipe(&err_read, &err_write, &security, 0)) {
        CloseHandle(out_read);
        CloseHandle(out_write);
        return result;
    }
    if (!SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(out_read);
        CloseHandle(out_write);
        CloseHandle(err_read);
        CloseHandle(err_write);
        return result;
    }
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = out_write;
    startup.hStdError = err_write;
    PROCESS_INFORMATION process{};
    const BOOL created =
        CreateProcessA(program.c_str(), mutable_command.data(), nullptr,
                       nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                       &startup, &process);
    CloseHandle(out_write);
    CloseHandle(err_write);
    if (!created) {
        CloseHandle(out_read);
        CloseHandle(err_read);
        return result;
    }
    result.started = true;
    char buffer[4096];
    DWORD read = 0;
    while (ReadFile(out_read, buffer, sizeof(buffer), &read, nullptr) &&
           read > 0) {
        result.output.append(buffer, static_cast<std::size_t>(read));
    }
    read = 0;
    while (ReadFile(err_read, buffer, sizeof(buffer), &read, nullptr) &&
           read > 0) {
        result.error_output.append(buffer, static_cast<std::size_t>(read));
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    result.exit_code = code;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(out_read);
    CloseHandle(err_read);
    return result;
}

#else

ProcessResult run_capture(const std::string&, const std::vector<std::string>&) {
    return ProcessResult{};
}

ProcessResult run_capture_split(const std::string&,
                                const std::vector<std::string>&) {
    return ProcessResult{};
}

#endif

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
            const long long value =
                std::strtoll(line.c_str(), &parse_end, 10);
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
// Compiler / D37 pipeline
// ---------------------------------------------------------------------------

struct SourcePipeline {
    rc::HostTable hosts;
    rc::Program program;
    rcif::RcifFile file;
    backend::D37Module module;
    fmt::Bytes container;
    backend::LoadedProgram loaded;
    rc::Diagnostics compile_diagnostics;
    rc::Diagnostics lowering_diagnostics;
    rc::Diagnostics backend_diagnostics;
    rc::Diagnostics emitter_diagnostics;
    rc::Diagnostics loader_diagnostics;
    bool ok = false;
};

SourcePipeline build_pipeline(const std::string& source, bool require_main) {
    SourcePipeline pipeline;
    rc::Compiler compiler;
    pipeline.hosts = compiler.hosts();
    if (!compiler.compile(source, pipeline.program,
                          pipeline.compile_diagnostics, require_main)) {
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

bool lower_for_aot(const std::string& source, rcif::RcifFile& file,
                   rc::Diagnostics& diagnostics, const char* label) {
    rc::Program program;
    rc::Compiler compiler;
    if (!compiler.compile(source, program, diagnostics, true)) {
        std::cerr << label << ": compile failed:\n"
                  << diagnostics.format("<test>") << "source:\n"
                  << source << '\n';
        return false;
    }
    if (!rc::lower_to_rcif(program, compiler.hosts(), file, diagnostics)) {
        std::cerr << label << ": D17 lowering failed:\n"
                  << diagnostics.format("<test>") << "source:\n"
                  << source << '\n';
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Executable test harness
// ---------------------------------------------------------------------------

std::string g_compiler_cli;
std::string g_gcc;
std::filesystem::path g_root;
std::filesystem::path g_manifest;
int g_counter = 0;

std::string choose_gcc(const std::string& given) {
    namespace fs = std::filesystem;
    if (!given.empty()) {
        std::error_code error;
        fs::path path(given);
        const fs::path sibling = path.parent_path() / "gcc.exe";
        if (fs::exists(sibling, error)) return sibling.string();
        const std::string name = path.filename().string();
        if (name.find("gcc") != std::string::npos ||
            name.find("g++") != std::string::npos ||
            name.find("c++") != std::string::npos) {
            return given;
        }
    }
    const char* override_path = std::getenv("RC_AOT_CC");
    if (override_path != nullptr && *override_path != '\0') {
        return override_path;
    }
    const char* local_app_data = std::getenv("LOCALAPPDATA");
    if (local_app_data != nullptr && *local_app_data != '\0') {
        std::error_code error;
        const fs::path candidate =
            fs::path(local_app_data) / "tools" / "w64devkit" / "bin" /
            "gcc.exe";
        if (fs::exists(candidate, error)) return candidate.string();
    }
    return {};
}

std::filesystem::path new_source_path(const std::string& label,
                                      const std::string& source) {
    const int index = ++g_counter;
    const std::filesystem::path path =
        g_root / (label + "_" + std::to_string(index) + ".rc");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    CHECK(static_cast<bool>(output));
    if (output) output << source;
    return path;
}

std::filesystem::path new_output_path(const std::string& label,
                                      const char* suffix) {
    const int index = ++g_counter;
    return g_root / (label + "_" + std::to_string(index) + suffix);
}

ProcessResult run_cli(const std::vector<std::string>& args) {
    return run_capture(g_compiler_cli, args);
}

// Runs a source program through the CLI AOT path, executes the resulting
// native executable and compares exit code + stdout prints with the D37 VM,
// the D37 JIT and the M0 AST interpreter.
void check_aot_source(const std::string& label, const std::string& source) {
    SourcePipeline pipeline = build_pipeline(source, true);
    CHECK(pipeline.ok);
    if (!pipeline.ok) {
        std::cerr << label << ": pipeline failed\n"
                  << pipeline.compile_diagnostics.format("<test>")
                  << pipeline.lowering_diagnostics.format("<test>")
                  << pipeline.backend_diagnostics.format("<test>")
                  << pipeline.emitter_diagnostics.format("<test>")
                  << pipeline.loader_diagnostics.format("<test>")
                  << "source:\n" << source << '\n';
        return;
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
                  << "]\nsource:\n" << source << '\n';
        return;
    }
    CHECK(vm.result.exit_code == jit.result.exit_code);
    CHECK(vm.prints == jit.prints);
    CHECK(vm.result.exit_code == m0.result.exit_code);
    CHECK(vm.prints == m0.prints);

    if (g_gcc.empty()) return;
    const std::filesystem::path source_path = new_source_path(label, source);
    const std::filesystem::path exe_path = new_output_path(label, ".exe");
    const ProcessResult build =
        run_cli({"aot", source_path.string(), exe_path.string()});
    CHECK(build.started);
    CHECK(build.exit_code == 0);
    if (!build.started || build.exit_code != 0) {
        std::cerr << label << ": AOT CLI failed (exit " << build.exit_code
                  << "):\n" << build.output << '\n';
        return;
    }
    const ProcessResult run = run_capture(exe_path.string(), {});
    CHECK(run.started);
    if (!run.started) {
        std::cerr << label << ": native executable did not start\n";
        return;
    }
    std::vector<std::int64_t> prints;
    const bool parsed = parse_prints(run.output, prints);
    CHECK(parsed);
    if (!parsed) {
        std::cerr << label << ": cannot parse native stdout:\n"
                  << run.output << '\n';
    }
    CHECK(run.exit_code ==
          static_cast<unsigned long>(vm.result.exit_code));
    CHECK(prints == vm.prints);
    if (run.exit_code != static_cast<unsigned long>(vm.result.exit_code) ||
        prints != vm.prints) {
        std::cerr << label << ": AOT mismatch; AOT exit " << run.exit_code
                  << " prints:";
        for (std::int64_t value : prints) std::cerr << ' ' << value;
        std::cerr << "\n  VM exit " << vm.result.exit_code << " prints:";
        for (std::int64_t value : vm.prints) std::cerr << ' ' << value;
        std::cerr << "\nsource:\n" << source << '\n';
    }
    CHECK(prints == jit.prints);
    CHECK(prints == m0.prints);
    CHECK(run.exit_code == static_cast<unsigned long>(jit.result.exit_code));
    CHECK(run.exit_code == static_cast<unsigned long>(m0.result.exit_code));
}

// Runs a source program that must fail at runtime.  The D37 VM, D37 JIT and M0
// interpreter must all report a runtime error.  The native AOT executable must
// not reach the code after the invalid operation (marker prints bracket it on
// stdout), must write exactly the canonical
//   runtime error[<expected_code>]: <expected_message>\n
// line to stderr, and must exit with status 1.  It must not print the
// diagnostic on stdout.  expected_jump pins the generated failure path at the
// instruction that detects the error.
void check_aot_runtime_trap(const std::string& label,
                            const std::string& source,
                            const std::string& before,
                            const std::string& after,
                            const std::string& expected_jump,
                            const std::string& expected_code,
                            const std::string& expected_message) {
    SourcePipeline pipeline = build_pipeline(source, true);
    CHECK(pipeline.ok);
    if (!pipeline.ok) {
        std::cerr << label << ": pipeline failed\n"
                  << pipeline.compile_diagnostics.format("<test>")
                  << pipeline.lowering_diagnostics.format("<test>")
                  << pipeline.backend_diagnostics.format("<test>")
                  << "source:\n" << source << '\n';
        return;
    }
    const Outcome vm = run_vm(pipeline.loaded);
    const Outcome jit = run_jit(pipeline.loaded);
    const Outcome m0 = run_m0(pipeline);
    CHECK(!vm.result.ok);
    CHECK(!jit.result.ok);
    CHECK(!m0.result.ok);
    rc::Diagnostics diagnostics;
    std::string assembly;
    const bool emitted =
        rc::aot::emit_aot_x64_assembly(pipeline.file, assembly, diagnostics);
    CHECK(emitted);
    if (!emitted) {
        std::cerr << label << ": AOT emitted no assembly:\n"
                  << diagnostics.format("<test>") << '\n';
        return;
    }
    CHECK(assembly.find(expected_jump) != std::string::npos);
    CHECK(assembly.find("call abort") == std::string::npos);
    if (g_gcc.empty()) return;

    const std::filesystem::path source_path = new_source_path(label, source);
    const std::filesystem::path exe_path = new_output_path(label, ".exe");
    const ProcessResult build =
        run_cli({"aot", source_path.string(), exe_path.string()});
    CHECK(build.started);
    CHECK(build.exit_code == 0);
    if (!build.started || build.exit_code != 0) {
        std::cerr << label << ": AOT CLI failed (exit " << build.exit_code
                  << "):\n" << build.output << '\n';
        return;
    }
    const ProcessResult run = run_capture_split(exe_path.string(), {});
    CHECK(run.started);
    if (!run.started) {
        std::cerr << label << ": native executable did not start\n";
        return;
    }
    const std::string diagnostic =
        "runtime error[" + expected_code + "]: " + expected_message + "\n";
    // stderr goes through the C runtime's text mode, so on Windows the LF of
    // the canonical line is written as CRLF (the M0 CLI's std::cerr does the
    // same).  Normalize CR out before the exact-line comparison.
    std::string stderr_text = run.error_output;
    stderr_text.erase(std::remove(stderr_text.begin(), stderr_text.end(), '\r'),
                      stderr_text.end());
    CHECK(run.exit_code == 1);
    CHECK(stderr_text == diagnostic);
    CHECK(run.output.find("runtime error[") == std::string::npos);
    CHECK(run.output.find(before) != std::string::npos);
    CHECK(run.output.find(after) == std::string::npos);
    if (run.exit_code != 1 || stderr_text != diagnostic ||
        run.output.find("runtime error[") != std::string::npos ||
        run.output.find(before) == std::string::npos ||
        run.output.find(after) != std::string::npos) {
        std::cerr << label << ": expected structured runtime error; native exit "
                  << run.exit_code << "\n  stderr: " << run.error_output
                  << "  expected stderr: " << diagnostic << "  stdout:\n"
                  << run.output << '\n';
    }
}

void test_aot_stage2b_traps() {
    // Out-of-range indexing into a fixed array: the runtime bound is statically
    // known from the D17 TypeTable (int[3]) and is checked at ADDR_ELEM.
    check_aot_runtime_trap(
        "stage2b_bounds_array_index",
        "int main() {\n"
        "    int[3] a = {1, 2, 3};\n"
        "    int i = 5;\n"
        "    print(111);\n"
        "    a[i] = 9;\n"
        "    print(222);\n"
        "    return 77;\n"
        "}\n",
        "111", "222", "jae .Lrc_rt_bounds_array", "E_RUNTIME_BOUNDS",
        "array index out of bounds");
    // Null pointer dereference: LOAD checks the address before reading.
    check_aot_runtime_trap(
        "stage2b_null_deref",
        "int main() {\n"
        "    int* p = nullptr;\n"
        "    print(111);\n"
        "    int v = *p;\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "jz .Lrc_rt_null", "E_RUNTIME_NULL",
        "null pointer dereference");
    // Negative signed index: ADDR_ELEM rejects it before computing the address.
    check_aot_runtime_trap(
        "stage2b_bounds_negative_index",
        "int main() {\n"
        "    int[3] a = {1, 2, 3};\n"
        "    int i = -1;\n"
        "    print(111);\n"
        "    a[i] = 9;\n"
        "    print(222);\n"
        "    return 77;\n"
        "}\n",
        "111", "222", "js .Lrc_rt_bounds_array", "E_RUNTIME_BOUNDS",
        "array index out of bounds");
    // Negative signed index through a raw pointer: the same negative check has
    // no static extent, so the generated failure path is the pointer-index stub
    // (E_RUNTIME_BOUNDS, M0's "pointer index out of bounds" message).
    check_aot_runtime_trap(
        "stage2b_bounds_pointer_negative_index",
        "int main() {\n"
        "    int x = 1;\n"
        "    int* p = &x;\n"
        "    int i = -1;\n"
        "    print(111);\n"
        "    int v = p[i];\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "js .Lrc_rt_bounds_pointer", "E_RUNTIME_BOUNDS",
        "pointer index out of bounds");
    // Null pointer member access: ADDR_FIELD rejects the null base.
    check_aot_runtime_trap(
        "stage2b_null_field_access",
        "struct S { int v; }\n"
        "int main() {\n"
        "    S* p = nullptr;\n"
        "    print(111);\n"
        "    int v = p->v;\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "jz .Lrc_rt_null", "E_RUNTIME_NULL",
        "null pointer dereference");
    // Global fixed array: the same static bound check applies to .bss storage.
    check_aot_runtime_trap(
        "stage2b_bounds_global_array",
        "int[3] ga = {1, 2, 3};\n"
        "int main() {\n"
        "    int i = 5;\n"
        "    print(111);\n"
        "    ga[i] = 9;\n"
        "    print(222);\n"
        "    return 77;\n"
        "}\n",
        "111", "222", "jae .Lrc_rt_bounds_array", "E_RUNTIME_BOUNDS",
        "array index out of bounds");
    // Reference-to-array parameter/local: the bound still comes from the
    // pointed-to array type.
    check_aot_runtime_trap(
        "stage2b_bounds_reference_to_array",
        "int main() {\n"
        "    int[3] a = {1, 2, 3};\n"
        "    int[3]& r = a;\n"
        "    int i = 5;\n"
        "    print(111);\n"
        "    r[i] = 9;\n"
        "    print(222);\n"
        "    return 77;\n"
        "}\n",
        "111", "222", "jae .Lrc_rt_bounds_array", "E_RUNTIME_BOUNDS",
        "array index out of bounds");
    // Null pointer indexing: ADDR_ELEM checks the base address first.
    check_aot_runtime_trap(
        "stage2b_null_pointer_index",
        "int main() {\n"
        "    int* p = nullptr;\n"
        "    print(111);\n"
        "    int v = p[0];\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "jz .Lrc_rt_null", "E_RUNTIME_NULL",
        "null pointer dereference");
    // M0 F1: the implicit end of a non-void function is a structured runtime
    // error, not a compile failure and never an abort.  The AOT must compile
    // the fallthrough function and emit the E_RUNTIME_NO_RETURN path.
    check_aot_runtime_trap(
        "stage2b_nonvoid_fallthrough",
        "int fallthrough() { }\n"
        "int main() {\n"
        "    print(111);\n"
        "    int v = fallthrough();\n"
        "    print(222);\n"
        "    return v;\n"
        "}\n",
        "111", "222", "jmp .Lrc_rt_no_return", "E_RUNTIME_NO_RETURN",
        "function ended without returning a value");
}

void test_aot_runtime_arithmetic_traps() {
    // Integer divide/modulo by zero: E_RUNTIME_DIV_ZERO.
    check_aot_runtime_trap(
        "runtime_div_zero",
        "int main() {\n"
        "    int z = 0;\n"
        "    print(111);\n"
        "    int v = 10 / z;\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "jz .Lrc_rt_div_zero", "E_RUNTIME_DIV_ZERO",
        "division by zero");
    check_aot_runtime_trap(
        "runtime_mod_zero",
        "int main() {\n"
        "    int z = 0;\n"
        "    print(111);\n"
        "    int v = 10 % z;\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "jz .Lrc_rt_div_zero", "E_RUNTIME_DIV_ZERO",
        "division by zero");
    // Signed INT_MIN / -1 and INT_MIN % -1: E_RUNTIME_OVERFLOW.
    check_aot_runtime_trap(
        "runtime_int_min_div_overflow",
        "int main() {\n"
        "    int x = -2147483648;\n"
        "    print(111);\n"
        "    int v = x / -1;\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "je .Lrc_rt_overflow", "E_RUNTIME_OVERFLOW",
        "integer division overflow");
    check_aot_runtime_trap(
        "runtime_int_min_mod_overflow",
        "int main() {\n"
        "    int x = -2147483648;\n"
        "    print(111);\n"
        "    int v = x % -1;\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "je .Lrc_rt_overflow", "E_RUNTIME_OVERFLOW",
        "integer division overflow");
    // Shift count outside [0, bit width): E_RUNTIME_SHIFT.
    check_aot_runtime_trap(
        "runtime_shift_count",
        "int main() {\n"
        "    int x = 1;\n"
        "    int s = 64;\n"
        "    print(111);\n"
        "    int v = x << s;\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "jae .Lrc_rt_shift", "E_RUNTIME_SHIFT",
        "shift count out of range");
    // Float/double -> integer out of range (high and low, plus NaN paths):
    // E_RUNTIME_FLOAT_TO_INT.  The high/low comparisons are the two generated
    // checks around cvttsd2si.
    check_aot_runtime_trap(
        "runtime_float_to_int_high",
        "int main() {\n"
        "    double d = 1e300;\n"
        "    print(111);\n"
        "    int v = (int)d;\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "jae .Lrc_rt_float_to_int", "E_RUNTIME_FLOAT_TO_INT",
        "float-to-integer conversion is out of range");
    check_aot_runtime_trap(
        "runtime_float_to_int_low",
        "int main() {\n"
        "    double d = -1e300;\n"
        "    print(111);\n"
        "    int v = (int)d;\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "jb .Lrc_rt_float_to_int", "E_RUNTIME_FLOAT_TO_INT",
        "float-to-integer conversion is out of range");
    // M10: the target integer type's own width is checked, not just int64.
    check_aot_runtime_trap(
        "runtime_float_to_char_high",
        "int main() {\n"
        "    double d = 300.9;\n"
        "    print(111);\n"
        "    char v = (char)d;\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "jae .Lrc_rt_float_to_int", "E_RUNTIME_FLOAT_TO_INT",
        "float-to-integer conversion is out of range");
    check_aot_runtime_trap(
        "runtime_float_to_unsigned_negative",
        "int main() {\n"
        "    double d = -1.5;\n"
        "    print(111);\n"
        "    unsigned int v = (unsigned int)d;\n"
        "    print(222);\n"
        "    return (int)v + 77;\n"
        "}\n",
        "111", "222", "jb .Lrc_rt_float_to_int", "E_RUNTIME_FLOAT_TO_INT",
        "float-to-integer conversion is out of range");
    check_aot_runtime_trap(
        "runtime_float_to_unsigned_long_high",
        "int main() {\n"
        "    double d = 18446744073709551616.0;\n"
        "    print(111);\n"
        "    unsigned long v = (unsigned long)d;\n"
        "    print(222);\n"
        "    return (int)v + 77;\n"
        "}\n",
        "111", "222", "jae .Lrc_rt_float_to_int", "E_RUNTIME_FLOAT_TO_INT",
        "float-to-integer conversion is out of range");
}

void test_aot_stage2c_traps() {
    // An uninitialized function value is the empty/null function value; calling
    // it fails before the indirect call (the D37 VM/JIT and M0 fail too).
    check_aot_runtime_trap(
        "stage2c_null_function_value_call",
        "int main() {\n"
        "    int(int) fp;\n"
        "    print(111);\n"
        "    int v = fp(1);\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "test r11, r11", "E_RUNTIME_NULL_FUNCTION",
        "call through an empty function value");
    // Calling through a null function pointer takes the same runtime check.
    check_aot_runtime_trap(
        "stage2c_null_function_pointer_call",
        "int add(int a, int b) { return a + b; }\n"
        "int main() {\n"
        "    int(int, int)* p = nullptr;\n"
        "    print(111);\n"
        "    int v = (*p)(1, 2);\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "test r11, r11", "E_RUNTIME_NULL_FUNCTION",
        "call through an empty function value");
    // A data address smuggled into a function pointer through the allowed
    // explicit pointer cast is rejected by the generated function-entry
    // validation helper (the D37 VM/JIT carry handle provenance and fail too);
    // the native executable must not call the data address.
    check_aot_runtime_trap(
        "stage2c_data_pointer_function_target",
        "int main() {\n"
        "    int x = 1;\n"
        "    void* raw = (void*)&x;\n"
        "    int(int)* p = (int(int)*)raw;\n"
        "    print(111);\n"
        "    int v = (*p)(5);\n"
        "    print(222);\n"
        "    return v + 77;\n"
        "}\n",
        "111", "222", "call .Lrc_validate_fn", "E_RUNTIME_BAD_FUNCTION",
        "call through an invalid function value");
}

// M0.1 addressable-local lifetime: pointers/references to a callee's own
// locals must stay valid after the callee returns, exactly like the M0
// interpreter's shared cells.  Each case is compared against the D37 VM/JIT
// and the M0 interpreter (all three keep escaped cells; the pre-M0.1 native
// stack locals did not).  A clobber helper brackets most cases so a stack
// slot reuse would overwrite the escaped local before it is read.
void test_aot_m01_addressable_locals() {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"m01_return_local_pointer_use_after_return",
         R"RC(int* f() { int x = 1; return &x; }
int clobber() { int[64] a = {0}; int b = 9; return a[0] + b; }
int main() {
    int* p = f();
    int c = clobber();
    print(c);
    print(*p);
    *p = 6;
    print(*p);
    return 0;
}
)RC"},
        {"m01_return_local_reference_use_after_return",
         R"RC(int& f() { int x = 2; return x; }
int clobber() { int[64] a = {0}; return a[0]; }
int main() {
    int& r = f();
    int c = clobber();
    print(c);
    print(r);
    r = 9;
    print(r);
    return 0;
}
)RC"},
        {"m01_address_of_local_passed_and_returned",
         R"RC(int* pass(int* p) { return p; }
int* f() { int x = 41; return pass(&x); }
int bump(int* p) { *p = *p + 1; return *p; }
int main() {
    int* p = f();
    int a = bump(p);
    print(a);
    int y = 5;
    int* q = pass(&y);
    *q = *q + 2;
    print(y);
    return 0;
}
)RC"},
        {"m01_pointer_through_call_global_struct",
         R"RC(int* g;
struct Box { int* p; }
int* pass(int* p) { return p; }
int* make() { int x = 41; return pass(&x); }
int main() {
    int* a = make();
    g = a;
    Box b;
    b.p = a;
    *g = *g + 1;
    *b.p = *b.p + 1;
    print(*a);
    return 0;
}
)RC"},
        {"m01_aggregate_local_address_return",
         R"RC(struct S { int a; int b; }
S* make() { S s = {1, 2}; return &s; }
int main() {
    S* p = make();
    print(p->a);
    print(p->b);
    p->b = 7;
    print(p->b);
    return 0;
}
)RC"},
        {"m01_array_local_element_address_return",
         R"RC(int* pick() { int[3] a = {4, 5, 6}; return &a[1]; }
int main() {
    int* p = pick();
    print(*p);
    *p = 8;
    int[3] b = {1, 2, 3};
    print(b[0] + b[1] + b[2]);
    print(*p);
    return 0;
}
)RC"},
        {"m01_recursive_addressable_locals",
         R"RC(int* one() { int x = 1; return &x; }
int* two() { int x = 2; return &x; }
int* rec(int n) {
    int x = n;
    if (n == 0) { return &x; }
    int* p = rec(n - 1);
    print(*p);
    return &x;
}
int main() {
    int* a = one();
    int* b = two();
    print(a == b ? 1 : 0);
    print(*a);
    print(*b);
    int* r = rec(3);
    print(*r);
    return 0;
}
)RC"},
        {"m01_address_of_parameters",
         R"RC(int* param_addr(int x) { return &x; }
int** param_addr2(int* p) { return &p; }
int clobber() { int[64] a = {0}; return a[0]; }
int main() {
    int* q = param_addr(9);
    int y = 4;
    int** pp = param_addr2(&y);
    int c = clobber();
    print(c);
    print(*q);
    print(**pp);
    **pp = **pp + 1;
    print(y);
    return 0;
}
)RC"},
        {"m01_aggregate_local_field_address",
         R"RC(struct S { int a; int b; }
int* field() { S s = {1, 2}; return &s.b; }
int main() {
    int* p = field();
    print(*p);
    *p = 7;
    print(*p);
    return 0;
}
)RC"},
        {"m01_aggregate_parameter_address",
         R"RC(struct S { int a; int b; }
int clobber() { int[64] a = {0}; return a[0]; }
S* param_agg(S s) { return &s; }
int main() {
    S v = {3, 4};
    S* p = param_agg(v);
    int c = clobber();
    print(c);
    print(p->a);
    p->a = 8;
    print(p->a);
    return 0;
}
)RC"},
        {"m01_reference_parameter_address",
         R"RC(int* ref_addr(int& r) { return &r; }
int main() {
    int x = 3;
    int* p = ref_addr(x);
    *p = 4;
    print(x);
    return 0;
}
)RC"},
        {"m01_caller_locals_still_work",
         R"RC(int bump(int* p) { *p = *p + 1; return *p; }
int main() {
    int x = 5;
    int* p = &x;
    bump(p);
    print(x);
    int& r = x;
    r = 9;
    print(x);
    int* q = &x;
    print(p == q ? 1 : 0);
    return 0;
}
)RC"},
    };
    for (const auto& entry : cases) {
        check_aot_source(entry.first, entry.second);
    }
}

// ---------------------------------------------------------------------------
// AOT source acceptance cases (scalar/control/call/global/init/exit/print)
// ---------------------------------------------------------------------------

void test_aot_source_cases() {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"basic_arithmetic",
         R"RC(int main() {
    int a = 7;
    int b = 3;
    int c = a + b * 2;
    print(c);
    return c;
}
)RC"},
        {"return_negative_low_byte",
         R"RC(int main() { return -1; }
)RC"},
        {"return_300_low_byte",
         R"RC(int main() { return 300; }
)RC"},
        {"control_flow_switch_ternary",
         R"RC(int pick(int x) { return x > 3 ? x * 2 : x + 10; }
int main() {
    int s = 0;
    int i = 0;
    for (i = 0; i < 8; i = i + 1) {
        switch (i) {
            case 0: s = s + 1; break;
            case 1: s = s + 2; break;
            default: s = s + 10; break;
        }
        if (i == 5) { break; }
    }
    int j = 0;
    do { j = j + 1; } while (j < 3);
    print(s); print(j); print(pick(2)); print(pick(9));
    print(pick(3) + pick(4));
    return s + j;
}
)RC"},
        {"signed_unsigned_negation",
         R"RC(int main() {
    unsigned int u = 5;
    u = -u;
    unsigned long ul = 7;
    ul = -ul;
    print((int)u); print((int)ul);
    return (int)(u + ul);
}
)RC"},
        {"unsigned_arithmetic",
         R"RC(int main() {
    unsigned int u = 4000000000;
    u = u / 3;
    u = u % 1000;
    unsigned long ul = 9223372036854775808;
    ul = ul + 9223372036854775807;
    ul = ul / 7;
    print((int)u);
    print((int)(ul % 100000));
    return (int)(u + (ul % 251));
}
)RC"},
        {"widths_casts",
         R"RC(int main() {
    char c = -5;
    short s = -300;
    unsigned char uc = 250;
    unsigned short us = 65000;
    long l = -1234567890123;
    unsigned long ul = 12345678901234567;
    int r = 0;
    r = r + c; r = r + s; r = r + uc; r = r + us;
    print(r);
    print((int)(l % 100));
    print((int)(ul % 7));
    print((int)(c * s));
    print((int)(uc - 300));
    return r & 255;
}
)RC"},
        {"negative_division_modulo",
         R"RC(int main() {
    int a = -17;
    print(a / 5);
    print(a % 5);
    print((int)((unsigned int)a));
    unsigned int z = 17;
    print((int)(z / 5));
    print((int)(z % 5));
    print((int)(a >> 2));
    print((int)(z >> 2));
    return 0;
}
)RC"},
        {"bool_logic",
         R"RC(bool is_even(int x) { return (x % 2) == 0; }
bool both(bool a, bool b) { return a && b; }
bool either(bool a, bool b) { return a || b; }
int main() {
    bool a = is_even(4);
    bool b = both(a, false);
    bool c = either(a, !b);
    if (c && a) { print(5); }
    return (int)a + (int)b + (int)c;
}
)RC"},
        {"recursion_multiarg_more_than_four",
         R"RC(int fib(int n) {
    if (n < 2) { return n; }
    return fib(n - 1) + fib(n - 2);
}
long sum8(long a, long b, long c, long d, long e, long f, long g, long h) {
    return a + b + c + d + e + f + g + h;
}
void say(int x) { print(x); }
int main() {
    say(fib(10));
    print((int)sum8(1, 2, 3, 4, 5, 6, 7, 8));
    return fib(7);
}
)RC"},
        {"globals_and_hidden_init_calling_user_code",
         R"RC(int counter = 3;
int start = counter * 2 + 1;
int mark(int x) { print(x); return x + 1; }
int inc = mark(10);
int main() {
    print(counter);
    print(start);
    print(inc);
    counter = counter + inc;
    return counter;
}
)RC"},
        {"globals_runtime_chain",
         R"RC(int g = 0;
int make(int x) { g = g + x; return g; }
int a = make(2);
int b = make(3);
int main() { print(a); print(b); print(g); return g; }
)RC"},
        {"globals_zero_const_widths",
         R"RC(char gc = -5;
unsigned char guc = 250;
short gs = -300;
unsigned short gus = 65000;
long gl = -1234567890123;
unsigned long gul = 12345678901234567;
bool gb = true;
int gzero;
int main() {
    print((int)gc + (int)guc + (int)gs + (int)gus);
    print((int)(gl % 100));
    print((int)(gul % 7));
    print(gzero);
    return (int)gb;
}
)RC"},
        {"host_print_expression_value",
         R"RC(int r = print(5);
int main() {
    print(-5);
    print(1000000);
    print(r);
    return print(9);
}
)RC"},
        {"exit_in_nested_function",
         R"RC(int stop(int x) { print(x); exit(x + 100); return 0; }
int main() { print(1); stop(7); print(2); return 3; }
)RC"},
        {"enum_and_nominal_scalar",
         R"RC(enum Color { Red, Green = 5, Blue }
type UserID int
type Score long
Color choose(Color c) {
    if (c == Color::Green) { return Color::Blue; }
    return Color::Red;
}
UserID to_user(int x) { return (UserID)x; }
int from_user(UserID u) { return (int)u; }
Score mix(UserID u, Score s) { return (Score)((long)(int)u + (long)s); }
int main() {
    Color c = Color::Green;
    Color d = choose(c);
    print((int)c);
    print((int)d);
    UserID u = (UserID)7;
    u = (UserID)((int)u + 1);
    print(from_user(u));
    print((int)to_user(42));
    print((int)(long)mix(u, (Score)(long)100));
    return (int)(c + d);
}
)RC"},
        {"defaults_and_void_function",
         R"RC(int add(int a = 2, int b = 3) { return a + b; }
void nothing() { return; }
int main() {
    nothing();
    print(add());
    print(add(5));
    print(add(, 7));
    return 0;
}
)RC"},
        {"compound_assignment_and_incdec",
         R"RC(int main() {
    int x = 5;
    x += 3;
    x -= 1;
    x *= 2;
    x /= 4;
    x %= 2;
    x <<= 4;
    x |= 9;
    x ^= 3;
    x &= 15;
    x++;
    ++x;
    x--;
    --x;
    print(x);
    return x;
}
)RC"},
        {"namespaces_and_overloads",
         R"RC(namespace N {
    int f(int x) { return x + 1; }
    int f(int x, int y) { return x * y; }
}
int main() {
    print(N::f(4));
    print(N::f(3, 5));
    return N::f(1);
}
)RC"},
        {"sizeof_and_shift_operations",
         R"RC(int main() {
    unsigned long s = sizeof(long);
    print((int)s);
    long b = 1;
    print((int)(b << 40 >> 40));
    int c = -1024;
    print(c >> 3);
    return (int)(s + 3);
}
)RC"},
        {"local_reference_and_pointer_address_storage",
         R"RC(int main() {
    int x = 1;
    int& r = x;
    r = 2;
    int* p = &x;
    *p = *p + 1;
    return x;
}
)RC"},
        {"float_arithmetic_and_f32_rounding",
         R"RC(int main() {
    float a = 0.1;
    float b = 0.2;
    float c = 0.3;
    float ten = 10.0;
    float hundred = 100.0;
    print((int)(a + b == c));
    print((int)((a + b) * ten));
    print((int)(a * b * hundred));
    double x = 0.1;
    double y = 0.2;
    double z = 0.3;
    double dten = 10.0;
    double dhundred = 100.0;
    print((int)(x + y == z));
    print((int)((x + y) * dten));
    print((int)(x * y * dhundred));
    float big = 16777216.0;
    float one = 1.0;
    big = big + one;
    print((int)(big == 16777216.0));
    double dbig = 16777216.0;
    dbig = dbig + 1.0;
    print((int)(dbig == 16777217.0));
    return (int)((a + b) * ten);
}
)RC"},
        {"float_negation_and_signed_zero",
         R"RC(int main() {
    double z = 0.0;
    double nz = -z;
    print((int)(nz == 0.0));
    print((int)(1.0 / nz < 0.0));
    print((int)nz);
    float fz = 0.0;
    float fnz = -fz;
    print((int)(fnz == 0.0));
    print((int)(1.0 / fnz < 0.0));
    double x = 1.25;
    print((int)(-x == -1.25));
    return (int)(-nz * 2.0);
}
)RC"},
        {"float_nan_and_infinity_comparisons",
         R"RC(int main() {
    double z = 0.0;
    double nan = z / z;
    double inf = 1.0 / z;
    double ninf = -1.0 / z;
    print((int)(nan == nan));
    print((int)(nan != nan));
    print((int)(nan < 1.0));
    print((int)(nan <= 1.0));
    print((int)(nan > 1.0));
    print((int)(nan >= 1.0));
    print((int)(nan == 0.0));
    print((int)(inf > 1.0));
    print((int)(inf == inf));
    print((int)(ninf < 0.0));
    print((int)(inf > ninf));
    print((int)(inf == ninf));
    float fz = 0.0;
    float fnan = fz / fz;
    float finf = (float)1.0 / fz;
    print((int)(fnan != fnan));
    print((int)(fnan < 1.0));
    print((int)(finf > 0.0));
    return (int)(inf > inf);
}
)RC"},
        {"float_conversions_between_types",
         R"RC(int main() {
    int i = -7;
    print((int)(double)i);
    print((int)(float)i);
    long l = 1000000000000;
    print((int)((double)l / 1000000000.0));
    unsigned int u = 4000000000;
    print((int)((double)u / 1000000000.0));
    unsigned long ul = 9223372036854775808;
    print((int)((double)ul < 0.0));
    print((int)(float)16.9);
    print((int)(double)16.9);
    print((int)(long)(float)16777217.0);
    print((int)((float)16777217.0 == 16777216.0));
    double d = -3.99;
    print((int)d);
    print((int)(long)d);
    float f = 2.5;
    double back = (double)f;
    print((int)(back * 2.0));
    char c = 65;
    print((int)(double)c);
    double nd = 1.5;
    print((int)(unsigned int)nd);
    print((int)(sizeof(float) + sizeof(double)));
    return 0;
}
)RC"},
        {"float_globals_zero_const_function_init",
         R"RC(float gf = 0.1;
double gd = 0.2;
float gzero;
double gzerod;
double gsum = 0.1 + 0.2;
double gproduct = 2.5;
float gfnegzero = -0.0;
double gdnegzero = -0.0;
int gcount = 0;
double measure(double x) { gcount = gcount + 1; return x * 2.0; }
float gfinit = (float)measure(1.25);
double gdinit = measure(2.5);
int main() {
    float* pg = &gf;
    *pg = (float)((double)*pg + 0.1);
    double* pd = &gd;
    *pd = *pd + 0.1;
    print((int)(gf * 1000.0));
    print((int)(gd * 1000.0));
    print((int)gzero);
    print((int)gzerod);
    print((int)(gsum * 100.0));
    print((int)(gproduct * 2.0));
    print((int)(gfinit * 100.0));
    print((int)(gdinit * 100.0));
    print(gcount);
    print((int)(gfnegzero == 0.0));
    print((int)(1.0 / gfnegzero < 0.0));
    print((int)(gdnegzero == 0.0));
    print((int)(1.0 / gdnegzero < 0.0));
    gf += (float)0.1;
    gd += 0.1;
    gf++;
    gd--;
    print((int)(gf * 1000.0));
    print((int)(gd * 1000.0));
    return (int)(gd * 10.0);
}
)RC"},
        {"float_parameters_returns_and_recursion",
         R"RC(double distance(double x, double y) { return x * x + y * y; }
float scale(float v, int k) { return (float)((double)v * (double)k); }
double mix(int a, double b, long c, float d, int e, double f, float g, long h) {
    return (double)a + b + (double)c + (double)d + (double)e + f + (double)g + (double)h;
}
double factorial(int n) {
    if (n <= 1) { return 1.0; }
    return (double)n * factorial(n - 1);
}
float harmonic(int n) {
    if (n <= 0) { return 0.0; }
    return (float)(1.0 / (double)n + (double)harmonic(n - 1));
}
void emit(double v) { print((int)(v * 100.0)); }
int main() {
    emit(distance(3.0, 4.0));
    print((int)((double)scale((float)1.5, 4) * 10.0));
    print((int)mix(1, 2.5, 3, (float)4.5, 5, 6.25, (float)7.5, 8));
    print((int)factorial(6));
    print((int)((double)harmonic(4) * 100.0));
    return (int)scale((float)2.0, 3);
}
)RC"},
        {"float_control_flow_cfg_merges",
         R"RC(double classify(double x) {
    if (x < 0.0) { return -1.0; }
    if (x == 0.0) { return 0.0; }
    return 1.0;
}
int main() {
    double acc = 0.0;
    int i = 0;
    while (i < 10) {
        acc = acc + (double)i * 0.5;
        if (i % 2 == 0) { acc = acc - 0.25; } else { acc = acc + 0.125; }
        i = i + 1;
    }
    print((int)(acc * 1000.0));
    print((int)classify(-2.5));
    print((int)classify(0.0));
    print((int)classify(3.5));
    double r = 0.0;
    for (i = 0; i < 4; i = i + 1) {
        switch (i) {
            case 0: r = r + 1.5; break;
            case 1: r = r * 2.0; break;
            default: r = r - 0.5; break;
        }
    }
    print((int)(r * 100.0));
    return (int)(acc + r);
}
)RC"},
        {"float_compound_assignment_and_incdec",
         R"RC(int main() {
    double x = 1.0;
    double half = 0.5;
    x += 2.0;
    x -= half;
    x *= 3.0;
    x /= 2.0;
    x++;
    ++x;
    x--;
    --x;
    print((int)(x * 100.0));
    float f = 0.5;
    float q = 0.25;
    f += q;
    f -= (float)0.125;
    f *= (float)2.0;
    f /= (float)4.0;
    f++;
    ++f;
    f--;
    --f;
    print((int)(f * 1000.0));
    return (int)(x + (double)f);
}
)RC"},
        {"float_local_pointer_and_reference",
         R"RC(int main() {
    double x = 1.5;
    double* p = &x;
    *p = *p + 0.25;
    double& r = x;
    r = r * 2.0;
    print((int)(x * 100.0));
    float f = 0.5;
    float* fp = &f;
    *fp = (float)((double)*fp * 3.0);
    float& fr = f;
    fr = fr + (float)0.25;
    print((int)(f * 100.0));
    return (int)(x + (double)f);
}
)RC"},
        {"stage2b_nested_struct_array_copy",
         R"RC(struct Inner { int a; int b; }
struct Outer { Inner in; int[3] arr; long tail; }
int main() {
    Outer o = { {3, 4}, {5, 6, 7}, 9 };
    Outer p = o;
    p.in.a = 10;
    p.arr[1] = 20;
    print(o.in.a);
    print(p.in.a);
    print(o.arr[1]);
    print(p.arr[1]);
    print((int)p.tail);
    return p.in.b + p.arr[2];
}
)RC"},
        {"stage2b_aggregate_param_return_by_value",
         R"RC(struct Pair { int a; int b; }
Pair add(Pair x, Pair y) { Pair r = { x.a + y.a, x.b + y.b }; return r; }
Pair twice(Pair p) { p.a = p.a * 2; p.b = p.b * 2; return p; }
int main() {
    Pair p = {1, 2};
    Pair q = {10, 20};
    Pair r = add(p, q);
    Pair s = twice(p);
    print(r.a); print(r.b); print(s.a); print(p.a);
    return r.b + s.b;
}
)RC"},
        {"stage2b_recursive_aggregate_calls",
         R"RC(struct Box { int v; int w; }
Box rec(int n) {
    if (n <= 0) { Box z = {0, 1}; return z; }
    Box inner = rec(n - 1);
    inner.v = inner.v + n;
    inner.w = inner.w + 1;
    return inner;
}
int main() {
    Box b = rec(5);
    print(b.v); print(b.w);
    return b.v + b.w;
}
)RC"},
        {"stage2b_aggregate_abi_multi_slot_mixed",
         R"RC(struct Big { long a; long b; long c; }
long sum(Big s, int k, Big t, double d) {
    return s.a + s.b + s.c + (long)k + t.a + t.b + t.c + (long)d;
}
Big make(long v) { Big b = {v, v + 1, v + 2}; return b; }
int main() {
    Big x = make(10);
    Big y = make(100);
    print((int)sum(x, 3, y, 4.5));
    print((int)x.a);
    return (int)(x.c + y.b);
}
)RC"},
        {"stage2b_struct_float_double_array_layout",
         R"RC(struct F { float f; double d; int n; }
int main() {
    F s = { (float)1.5, 2.25, 3 };
    float[3] fa = { (float)0.5, (float)1.25, (float)2.5 };
    double[2] da = { 1.5, -2.75 };
    print((int)(s.f * 10.0));
    print((int)(s.d * 100.0));
    print(s.n);
    print((int)(fa[1] * 100.0));
    print((int)(da[1] * 100.0));
    return (int)(s.f + s.d + fa[2] + da[0]);
}
)RC"},
        {"stage2b_pointers_params_returns_fields",
         R"RC(struct S { int a; int b; }
int read(int* p) { return *p; }
int* pick(int* p) { return p; }
void bump(int* p, int d) { *p = *p + d; }
int* gp = nullptr;
int main() {
    S s = {1, 2};
    S* ps = &s;
    ps->a = 5;
    print(s.a);
    int* q = &s.b;
    bump(q, 3);
    print(read(q));
    print(*pick(&s.a));
    int[3] a = {4, 5, 6};
    int* p = &a[1];
    p[1] = 9;
    print(a[2]);
    print(p[1]);
    print((int)(p == &a[2]));
    print((int)(p == nullptr));
    print((int)(gp == nullptr));
    return s.a + s.b;
}
)RC"},
        {"stage2b_pointer_to_array_indexing",
         R"RC(int main() {
    int[3] a = {10, 20, 30};
    int[3]* p = &a;
    print(p[0][2]);
    print((*p)[1]);
    return p[0][0];
}
)RC"},
        {"stage2b_pointer_casts_void_roundtrip",
         R"RC(struct S { int a; int b; }
int main() {
    S s = {3, 4};
    S* ps = &s;
    void* raw = (void*)ps;
    S* back = (S*)raw;
    back->a = 7;
    print(s.a);
    print((int)(ps == back));
    print((int)(back != nullptr));
    int x = 1;
    int* p = &x;
    const int* q = p;
    print((int)(p == q));
    print(*q);
    int* r = (int*)raw;
    print((int)(r != nullptr));
    return s.b;
}
)RC"},
        {"stage2b_references_params_returns",
         R"RC(struct S { int x; int y; }
int& get(int& x) { return x; }
void inc(int& v) { v = v + 1; }
int& field(S& s) { return s.x; }
int main() {
    int x = 1;
    inc(x);
    get(x) = 5;
    S s = {2, 3};
    field(s) = 7;
    int& r = x;
    r = r + 1;
    print(x);
    print(s.x);
    return x + s.y;
}
)RC"},
        {"stage2b_global_pointer_and_array_reference_init",
         R"RC(int[3] ga = {1, 2, 3};
int* gp = &ga[1];
int gx = 7;
int* gpx = &gx;
int main() {
    int[3]& r = ga;
    r[1] = 8;
    print(ga[0]);
    print(ga[1]);
    print(*gp);
    *gpx = 11;
    print(gx);
    return ga[2] + gx;
}
)RC"},
        {"stage2b_hidden_init_aggregate_and_function",
         R"RC(struct Pair { int a; int b; }
int gcount = 0;
Pair make(int v) { gcount = gcount + 1; Pair p = {v, v + 1}; return p; }
Pair gp = make(3);
int[3] ga = {1, 2, 3};
Pair gpair = {4, 5};
int* gptr = &ga[0];
int main() {
    print(gp.a); print(gp.b); print(gcount); print(ga[2]);
    print(gpair.b); print(*gptr);
    return gp.a + gp.b;
}
)RC"},
        {"stage2b_empty_struct_nominal_underlying",
         R"RC(struct Empty { }
enum Color { Red, Green = 5, Blue }
type Word int
type Buffer char[16]
Empty ge;
int main() {
    Empty e = null;
    Buffer b;
    Word w = (Word)9;
    Color c = Color::Blue;
    print((int)sizeof(Empty));
    print((int)sizeof(Buffer));
    print((int)w);
    print((int)c);
    return (int)sizeof(Empty);
}
)RC"},
        {"stage2b_nominal_array_value_abi",
         R"RC(type Buf int[2]
struct Holder { Buf b; int tag; }
Buf gb = {1, 2};
Buf gb2 = gb;
Holder gh = { {3, 4}, 5 };
Buf make(int a, int b) { Buf r = {a, b}; return r; }
int sum(Buf v) { return ((int[2])v)[0] + ((int[2])v)[1]; }
int sum_rr(Buf&& v) { return ((int[2])v)[0] + ((int[2])v)[1]; }
Buf pass(Buf v) { return v; }
Buf&& pass_rr(Buf v) { return (Buf)v; }
int main() {
  Buf a = {3, 4};
  Buf b = a;
  Buf c; c = b;
  Buf d = make(5, 6);
  int[2] base = {7, 8};
  Buf e = (Buf)base;
  Buf f = (Buf)((int[2])e);
  Buf h = null;
  Holder hold = { {9, 10}, 11 };
  Holder hold2 = hold;
  Buf tmp = hold2.b;
  hold2.b = a;
  Buf(Buf) idfn = pass;
  Buf bi = idfn(a);
  int(Buf&&) rrf = sum_rr;
  int s = rrf(make(12, 13));
  const Buf cb = {14, 15};
  Buf cbcopy = cb;
  Buf& r = a;
  Buf x = r;
  Buf* p = &a;
  Buf y = *p;
  Buf z = p[0];
  gb = gb2;
  return sum(a) + s + sum(h) + sum(tmp) + sum(x) + sum(y) + sum(z) + sum(cb) + sum(cbcopy) + gh.tag + sum(d) + sum(f) + sum(bi);
}
)RC"},
        {"stage2b_array_of_pointers_and_struct_array",
         R"RC(struct S { int v; }
int main() {
    int x = 1;
    int y = 2;
    int*[2] pa = { &x, &y };
    *pa[0] = 10;
    pa[1][0] = 20;
    print(x); print(y);
    S a = {1};
    S b = {2};
    S[2] arr = { a, b };
    arr[1].v = 9;
    print(arr[0].v); print(arr[1].v);
    return x + y;
}
)RC"},
        {"stage2b_struct_field_pointer_addresses",
         R"RC(struct S { int a; int b; }
int main() {
    S s = {1, 2};
    int* p = &s.b;
    *p = 20;
    S* ps = &s;
    int* q = &ps->a;
    *q = 10;
    print(s.a); print(s.b);
    print((int)(p == &s.b));
    return s.a + s.b;
}
)RC"},
        {"stage2b_nested_field_and_element_addresses",
         R"RC(struct Inner { int v; }
struct Outer { Inner in; int[2] arr; }
int main() {
    Outer o = { {1}, {2, 3} };
    Inner* ip = &o.in;
    ip->v = 7;
    int* ap = &o.arr[1];
    *ap = 9;
    print(o.in.v); print(o.arr[1]);
    return o.in.v + o.arr[0];
}
)RC"},
        {"stage2b_rvalue_reference_return_value",
         R"RC(int&& value() { return 42; }
int take(int&& x) { return x + 1; }
int main() { int n = value(); print(n); return take(value()) + n; }
)RC"},
        {"stage2b_struct_padding_alignment",
         R"RC(struct Padded { char c; long l; short s; int i; }
int main() {
    Padded p = { 7, 123456789, 3, 9 };
    print((int)p.c);
    print((int)(p.l % 1000));
    print((int)p.s);
    print(p.i);
    print((int)sizeof(Padded));
    Padded* pp = &p;
    pp->l = 42;
    pp->i = 5;
    print((int)pp->l);
    print(pp->i);
    return (int)p.c + p.s;
}
)RC"},
        {"stage2b_pointer_field_in_struct",
         R"RC(struct PtrBox { int* p; int v; }
int main() {
    int x = 1;
    PtrBox b = { &x, 2 };
    *b.p = 7;
    print(x);
    print(b.v);
    return b.v;
}
)RC"},
        {"stage2b_aggregate_args_beyond_four_register_limit",
         R"RC(struct Pair { int a; int b; }
int many(Pair p, int a, int b, int c, int d, int e, int f, int g, Pair q) {
    return p.a + p.b + a + b + c + d + e + f + g + q.a + q.b;
}
int main() {
    Pair p = {1, 2};
    Pair q = {3, 4};
    print(many(p, 1, 2, 3, 4, 5, 6, 7, q));
    return 0;
}
)RC"},
        {"stage2b_pointer_to_float_double_fields",
         R"RC(struct F { float f; double d; }
int main() {
    F s = { (float)1.5, 2.5 };
    float* fp = &s.f;
    double* dp = &s.d;
    *fp = *fp + (float)0.5;
    *dp = *dp * 2.0;
    print((int)(s.f * 100.0));
    print((int)(s.d * 100.0));
    return (int)(s.f + s.d);
}
)RC"},
        {"stage2b_empty_struct_field_padding",
         R"RC(struct Empty { }
struct WithEmpty { int x; Empty e; int y; }
int main() {
    WithEmpty w = { 3, null, 4 };
    print((int)sizeof(Empty));
    print((int)sizeof(WithEmpty));
    print(w.x);
    print(w.y);
    return w.x + w.y;
}
)RC"},
        {"stage2b_struct_with_array_by_value_abi",
         R"RC(struct Row { int[3] v; int n; }
Row rotate(Row r) {
    int t = r.v[0];
    r.v[0] = r.v[1];
    r.v[1] = r.v[2];
    r.v[2] = t;
    r.n = r.n + 1;
    return r;
}
int main() {
    Row r = { {1, 2, 3}, 0 };
    Row q = rotate(r);
    print(r.v[0]); print(q.v[0]); print(q.v[1]); print(q.v[2]); print(q.n);
    q = r;
    print(q.v[0]);
    return q.v[2];
}
)RC"},
        {"stage2b_aggregate_call_result_as_argument_and_return",
         R"RC(struct Big { long a; long b; long c; }
Big make(long v) { Big b = {v, v + 1, v + 2}; return b; }
Big relay(long v) { return make(v); }
long first3(Big b) { return b.a + b.b + b.c; }
int main() {
    print((int)first3(make(7)));
    print((int)first3(relay(10)));
    return 0;
}
)RC"},
        {"stage2b_global_struct_pointer_fields_hidden_init",
         R"RC(struct PtrBox { int* p; int v; }
int gx = 5;
PtrBox gp = { &gx, 2 };
int*[2] gpa = { &gx, nullptr };
int main() {
    *gp.p = 9;
    print(gx);
    print(gp.v);
    *gpa[0] = 11;
    print(gx);
    print((int)(gpa[1] == nullptr));
    return gx;
}
)RC"},
        {"stage2b_global_float_double_arrays_and_pointer",
         R"RC(float[3] gfa = { (float)0.5, (float)1.25, (float)2.5 };
double[2] gda = { 1.5, -2.75 };
float* gfp = &gfa[1];
int main() {
    *gfp = *gfp + (float)0.25;
    print((int)(gfa[1] * 100.0));
    print((int)(gda[1] * 100.0));
    return (int)(gfa[0] + gfa[2]);
}
)RC"},
        {"stage2b_float_pointer_and_reference_parameters",
         R"RC(struct F { float f; double d; }
float bump(float* p, float& r) {
    *p = *p + r;
    r = *p;
    return *p;
}
int main() {
    F s = { (float)1.5, 2.0 };
    float* p = &s.f;
    float& r = s.f;
    print((int)(bump(p, r) * 10.0));
    return (int)(s.f * 10.0);
}
)RC"},
        {"m4_incomplete_pointer_targets",
         R"RC(struct S;
enum E;
type T;
type P S*
type A S*[2]
S* gs;
S* gs_copy = gs;
E* ge;
T* gt;
S*[2] garr;
P gp;
A ga;
struct Holder { S* s; E* e; T* t; }
S* pass(S* p, S* q) { if (p == nullptr) { return q; } return p; }
bool is_null(S* p) { if (p == nullptr) { return true; } return false; }
int main() {
    S* p = gs_copy;
    S* q;
    q = gs;
    p = q;
    P lp;
    A la;
    S*[2] local = { nullptr, nullptr };
    local[0] = p;
    local[1] = garr[0];
    Holder h = { p, ge, gt };
    void* v = p;
    S* r = (S*)v;
    const S* cp = r;
    S* z = pass(local[0], p);
    int score = 0;
    if (is_null(q)) { score = score + 1; }
    if (z == nullptr) { score = score + 1; }
    if (h.s == nullptr) { score = score + 1; }
    if (h.e == ge) { score = score + 1; }
    if (h.t == gt) { score = score + 1; }
    if (cp == nullptr) { score = score + 1; }
    return score;
}
)RC"},
        {"m4_incomplete_reference_signatures",
         R"RC(struct S;
enum E;
type T;
void touch(S& r) { }
S& get(S& r) { return r; }
void touch_e(E& r) { }
E& get_e(E& r) { return r; }
void touch_t(T& r) { }
T& get_t(T& r) { return r; }
void take_rv(S&& r) { }
int main() { return 0; }
)RC"},
    };

    for (const auto& entry : cases) {
        check_aot_source(entry.first, entry.second);
    }
}

// ---------------------------------------------------------------------------
// AOT stage-2C source acceptance cases: function values and indirect calls
// ---------------------------------------------------------------------------

void test_aot_stage2c_cases() {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"stage2c_function_value_local_and_indirect_call",
         R"RC(int add(int a, int b) { return a + b; }
int mul(int a, int b) { return a * b; }
int main() {
    int(int, int) f = add;
    int(int, int) g = mul;
    int(int, int)* p = &add;
    print(f(2, 3));
    print(g(4, 5));
    print((*p)(6, 7));
    f = mul;
    print(f(3, 3));
    return f(2, 3) + g(1, 1);
}
)RC"},
        {"stage2c_function_pointer_equality_casts_void_roundtrip",
         R"RC(int add(int a, int b) { return a + b; }
int main() {
    int(int, int)* p = &add;
    int(int, int)* q = &add;
    int(int, int)* n = nullptr;
    print((int)(p == q));
    print((int)(p != n));
    print((int)(n == nullptr));
    void* raw = (void*)p;
    int(int, int)* back = (int(int, int)*)raw;
    print((int)(back == p));
    print((*back)(8, 9));
    int(int, int) f = add;
    f = *back;
    print(f(1, 2));
    return (int)(p == q) + (int)(n != p);
}
)RC"},
        {"stage2c_function_values_in_globals_structs_arrays",
         R"RC(int add(int a, int b) { return a + b; }
int sub(int a, int b) { return a - b; }
struct Ops { int(int, int) f; int(int, int)* p; int bias; }
int(int, int) gf = add;
int(int, int)* gp = &sub;
Ops gops = { add, &sub, 5 };
int(int, int)*[2] garr = { &add, &sub };
int main() {
    Ops ops = { sub, &add, 7 };
    int(int, int)*[2] arr = { &sub, &add };
    print(gf(1, 2));
    print((*gp)(9, 4));
    print(gops.f(2, 3));
    print((*gops.p)(10, 4));
    print(gops.bias);
    print(ops.f(5, 2));
    print((*ops.p)(6, 6));
    print(ops.bias);
    print((*garr[0])(3, 4));
    print((*garr[1])(8, 2));
    print((*arr[0])(7, 1));
    print((*arr[1])(5, 5));
    return (*gops.p)(20, 5) + ops.bias;
}
)RC"},
        {"stage2c_function_values_params_returns",
         R"RC(int add(int a, int b) { return a + b; }
int(int, int) pick(int which) {
    if (which == 0) { return add; }
    return add;
}
int(int, int)* pickp() { return &add; }
int apply(int(int, int) f, int a, int b) { return f(a, b); }
int applyp(int(int, int)* f, int a, int b) { return (*f)(a, b); }
int(int, int)(int) pickfn = pick;
int main() {
    int(int, int) f = pick(1);
    print(f(2, 3));
    print(pickfn(0)(4, 5));
    print(apply(add, 5, 6));
    print(applyp(&add, 7, 8));
    print((*pickp())(9, 10));
    return f(1, 2) + pick(0)(3, 4);
}
)RC"},
        {"stage2c_aggregate_signature_indirect_calls",
         R"RC(struct Pair { int a; int b; }
Pair make(int x) { Pair p = {x, x + 1}; return p; }
Pair add(Pair p, Pair q) { Pair r = {p.a + q.a, p.b + q.b}; return r; }
long sum(Pair p, long scale) { return (long)(p.a + p.b) * scale; }
int main() {
    Pair(int) mk = make;
    Pair(Pair, Pair) ap = add;
    long(Pair, long) sm = sum;
    Pair x = mk(5);
    Pair y = mk(10);
    Pair z = ap(x, y);
    print(z.a); print(z.b);
    print((int)sm(z, 3));
    print((int)sm(ap(mk(1), mk(2)), 10));
    return z.a + z.b;
}
)RC"},
        {"stage2c_float_signature_indirect_calls",
         R"RC(float scale(float x) { return x * (float)2.0; }
double mix(double a, float b, int c) { return a + (double)b + (double)c; }
double(double, float, int) m = mix;
float(float) s = scale;
int main() {
    print((int)(s((float)1.5) * 10.0));
    print((int)(s((float)2.25) * 100.0));
    print((int)(m(1.5, (float)2.25, 3) * 100.0));
    print((int)(m((double)s((float)0.5), (float)0.25, 4) * 100.0));
    return (int)(s((float)3.0));
}
)RC"},
        {"stage2c_reference_signature_indirect_calls",
         R"RC(int g = 1;
int inc(int& x) { x = x + 1; return x; }
int& ref(int x) { g = x; return g; }
int(int&) fv = inc;
int&(int) rf = ref;
int main() {
    int x = 4;
    int n = fv(x);
    print(x); print(n);
    rf(9) = 7;
    print(g);
    int&(int)* rp = &ref;
    (*rp)(3) = 5;
    print(g);
    return x + g;
}
)RC"},
        {"stage2c_forward_and_recursive_function_value",
         R"RC(int down(int n);
int(int) self = down;
int down(int n) { if (n <= 0) { return 0; } return 1 + self(n - 1); }
int main() { return self(5) + down(3); }
)RC"},
    };

    for (const auto& entry : cases) {
        check_aot_source(entry.first, entry.second);
    }
}

// ---------------------------------------------------------------------------
// Rejection tests
// ---------------------------------------------------------------------------

void expect_front_end_error_source(const std::string& label,
                                   const std::string& source,
                                   const std::string& expected_code) {
    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    const bool compiled = compiler.compile(source, program, diagnostics, true);
    CHECK(!compiled);
    const std::string formatted = diagnostics.format("<test>");
    CHECK(formatted.find(expected_code) != std::string::npos);
    if (compiled || formatted.find(expected_code) == std::string::npos) {
        std::cerr << "  [" << label << "] " << formatted;
    }
}

void test_zero_length_array_front_end_rejection() {
    // Function values and indirect calls are accepted since stage 2C (see
    // test_aot_stage2c_cases). M8 makes the M0 front end reject zero-length
    // arrays (including struct fields), which removes the source-reachable
    // zero-length-array AOT rejection. The AOT zero-length-array guard stays
    // covered by test_unsupported_features with a hand-built RCIF1 array type.
    expect_front_end_error_source(
        "zero_length_global_array",
        "int[0] ga;\n"
        "int main() { return 0; }\n",
        "E_SEMA_ARRAY_SIZE");
    expect_front_end_error_source(
        "zero_length_array_field",
        "struct S { int[0] a; }\n"
        "S gs;\n"
        "int main() { return 0; }\n",
        "E_SEMA_ARRAY_SIZE");
}

rcif::RcifFile lower_ok_source(const std::string& source, const char* label) {
    rcif::RcifFile file;
    rc::Diagnostics diagnostics;
    const bool ok = lower_for_aot(source, file, diagnostics, label);
    CHECK(ok);
    return file;
}

void expect_malformed(rcif::RcifFile file, const char* label) {
    rc::Diagnostics diagnostics;
    std::string assembly = "sentinel";
    const bool emitted =
        rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics);
    CHECK(!emitted);
    CHECK(assembly.empty());
    CHECK(!diagnostics.entries().empty());
    if (!diagnostics.entries().empty()) {
        CHECK(diagnostics.entries().front().code ==
              rc::aot::kAotMalformedCode);
        CHECK(diagnostics.format("<test>").find("E_AOT_MALFORMED") !=
              std::string::npos);
        std::cerr << "  [" << label << "] " << diagnostics.format("<test>");
    } else {
        std::cerr << "  [" << label << "] no diagnostics\n";
    }
}

void expect_unsupported_file(rcif::RcifFile file, const char* label) {
    rc::Diagnostics diagnostics;
    std::string assembly = "sentinel";
    const bool emitted =
        rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics);
    CHECK(!emitted);
    CHECK(assembly.empty());
    CHECK(!diagnostics.entries().empty());
    if (!diagnostics.entries().empty()) {
        CHECK(diagnostics.entries().front().code ==
              rc::aot::kAotUnsupportedCode);
        std::cerr << "  [" << label << "] " << diagnostics.format("<test>");
    } else {
        std::cerr << "  [" << label << "] no diagnostics\n";
    }
}

// Hand-built D17: scalar bool <-> float/double casts are representable in
// RCIF1 (and accepted by the D37 VM/JIT), but the current M0 front end does not
// spell them in source.  These tests mutate a lowered body so the AOT's
// D17-Cast source/target typing is exercised end to end against D37.
std::uint64_t find_scalar_type_id(const rcif::RcifFile& file,
                                  rcif::TypeKind kind) {
    const rcif::TypeTable types = file.types();
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind != kind) continue;
        if (kind == rcif::TypeKind::Int &&
            (record.flags & rcif::kTypeFlagUnsigned) != 0) {
            continue;
        }
        return record.type_id;
    }
    return 0;
}

bool replace_function_cast_target(rcif::RcifFile& file,
                                  const std::string& function_name,
                                  std::uint64_t from_type,
                                  std::uint64_t to_type) {
    const rcif::StringTable strings = file.strings();
    const rcif::SymbolTable symbols = file.symbols();
    rcif::IrModule ir = file.ir();
    bool changed = false;
    for (rcif::Function& function : ir.functions) {
        std::string name;
        for (const rcif::Symbol& symbol : symbols.symbols) {
            if (symbol.symbol_id != function.symbol_id) continue;
            if (symbol.name_ref < strings.entries.size()) {
                name = strings.entries[symbol.name_ref];
            }
        }
        if (name != function_name) continue;
        for (rcif::Block& block : function.blocks) {
            for (rcif::Instruction& instruction : block.instructions) {
                if (instruction.opcode ==
                        static_cast<std::uint16_t>(rcif::Opcode::Cast) &&
                    instruction.type_ref == from_type) {
                    instruction.type_ref = to_type;
                    changed = true;
                }
            }
        }
    }
    if (changed) file.set_ir(ir);
    return changed;
}

// Finds a function's RCIF function id by its symbol name.
bool function_id_by_name(const rcif::RcifFile& file,
                         const std::string& function_name,
                         std::uint64_t& out_id) {
    const rcif::StringTable strings = file.strings();
    const rcif::SymbolTable symbols = file.symbols();
    const rcif::IrModule ir = file.ir();
    for (const rcif::Function& function : ir.functions) {
        for (const rcif::Symbol& symbol : symbols.symbols) {
            if (symbol.symbol_id != function.symbol_id) continue;
            if (symbol.name_ref < strings.entries.size() &&
                strings.entries[symbol.name_ref] == function_name) {
                out_id = function.func_id;
                return true;
            }
        }
    }
    return false;
}

// Removes the ARG + ADDR_LOCAL + STORE parameter-binding prologue from a
// one-parameter function, leaving a hand-built IR whose parameter slot is only
// read through LOCAL (no ADDR_LOCAL anywhere).  The AOT must keep that local
// inline in the native frame (its zeroed slot reads as 0, so f(p) = p + 7
// becomes 7).
bool strip_parameter_binding(rcif::RcifFile& file,
                             const std::string& function_name) {
    const rcif::StringTable strings = file.strings();
    const rcif::SymbolTable symbols = file.symbols();
    rcif::IrModule ir = file.ir();
    bool changed = false;
    for (rcif::Function& function : ir.functions) {
        std::string name;
        for (const rcif::Symbol& symbol : symbols.symbols) {
            if (symbol.symbol_id != function.symbol_id) continue;
            if (symbol.name_ref < strings.entries.size()) {
                name = strings.entries[symbol.name_ref];
            }
        }
        if (name != function_name || function.blocks.empty()) continue;
        std::vector<rcif::Instruction>& instructions =
            function.blocks.front().instructions;
        if (instructions.size() < 3) continue;
        if (instructions[0].opcode !=
                static_cast<std::uint16_t>(rcif::Opcode::Arg) ||
            instructions[1].opcode !=
                static_cast<std::uint16_t>(rcif::Opcode::AddrLocal) ||
            instructions[2].opcode !=
                static_cast<std::uint16_t>(rcif::Opcode::Store)) {
            continue;
        }
        instructions.erase(instructions.begin(), instructions.begin() + 3);
        changed = true;
    }
    if (changed) file.set_ir(ir);
    return changed;
}

void check_aot_mutated_file(
    const std::string& label, const std::string& source,
    const std::function<void(rcif::RcifFile&)>& mutate) {
    SourcePipeline pipeline = build_pipeline(source, true);
    CHECK(pipeline.ok);
    if (!pipeline.ok) {
        std::cerr << label << ": pipeline failed\n"
                  << pipeline.compile_diagnostics.format("<test>")
                  << pipeline.lowering_diagnostics.format("<test>")
                  << "source:\n" << source << '\n';
        return;
    }
    rcif::RcifFile file = pipeline.file;
    mutate(file);

    rc::Diagnostics backend_diagnostics;
    backend::D37Module module;
    if (!backend::lower_to_d37(file, module, backend_diagnostics)) {
        CHECK(false);
        std::cerr << label << ": D37 lowering of the hand-built IR failed:\n"
                  << backend_diagnostics.format("<test>") << '\n';
        return;
    }
    fmt::Bytes container;
    rc::Diagnostics emitter_diagnostics;
    if (!backend::emit_rcs_container(module, container,
                                     emitter_diagnostics)) {
        CHECK(false);
        std::cerr << label << ": D37 emission failed:\n"
                  << emitter_diagnostics.format("<test>") << '\n';
        return;
    }
    backend::LoadedProgram loaded;
    rc::Diagnostics loader_diagnostics;
    if (!backend::load_and_link_rcs(container, loaded, loader_diagnostics)) {
        CHECK(false);
        std::cerr << label << ": D37 load failed:\n"
                  << loader_diagnostics.format("<test>") << '\n';
        return;
    }
    const Outcome vm = run_vm(loaded);
    const Outcome jit = run_jit(loaded);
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
                  << "]\nsource:\n" << source << '\n';
        return;
    }
    CHECK(vm.result.exit_code == jit.result.exit_code);
    CHECK(vm.result.exit_code == m0.result.exit_code);
    CHECK(vm.prints == jit.prints);
    CHECK(vm.prints == m0.prints);

    rc::Diagnostics aot_diagnostics;
    std::string assembly;
    const bool aot_emitted =
        rc::aot::emit_aot_x64_assembly(file, assembly, aot_diagnostics);
    CHECK(aot_emitted);
    if (!aot_emitted) {
        std::cerr << label << ": AOT rejected the hand-built IR:\n"
                  << aot_diagnostics.format("<test>") << '\n';
        return;
    }
    if (g_gcc.empty()) return;
    const std::filesystem::path asm_path = g_root / (label + "_mutated.s");
    {
        std::ofstream output(asm_path, std::ios::binary | std::ios::trunc);
        CHECK(static_cast<bool>(output));
        if (!output) return;
        output << assembly;
    }
    const std::filesystem::path exe_path = g_root / (label + "_mutated.exe");
    const ProcessResult build =
        run_capture(g_gcc, {"-o", exe_path.string(), asm_path.string()});
    CHECK(build.started);
    CHECK(build.exit_code == 0);
    if (!build.started || build.exit_code != 0) {
        std::cerr << label << ": gcc failed:\n" << build.output << '\n';
        return;
    }
    const ProcessResult run = run_capture(exe_path.string(), {});
    CHECK(run.started);
    if (!run.started) return;
    std::vector<std::int64_t> prints;
    CHECK(parse_prints(run.output, prints));
    CHECK(run.exit_code == static_cast<unsigned long>(vm.result.exit_code));
    CHECK(prints == vm.prints);
    if (run.exit_code != static_cast<unsigned long>(vm.result.exit_code) ||
        prints != vm.prints) {
        std::cerr << label << ": hand-built AOT mismatch\nsource:\n"
                  << source << '\n';
    }
}

void test_handbuilt_float_casts() {
    check_aot_mutated_file(
        "bool_to_double_cast",
        "double f(bool b) { return (double)(int)b; }\n"
        "int main() { print((int)f(true)); return 0; }\n",
        [](rcif::RcifFile& file) {
            const std::uint64_t int_type =
                find_scalar_type_id(file, rcif::TypeKind::Int);
            const std::uint64_t double_type =
                find_scalar_type_id(file, rcif::TypeKind::Double);
            CHECK(int_type != 0 && double_type != 0);
            CHECK(replace_function_cast_target(file, "f", int_type,
                                               double_type));
        });
    check_aot_mutated_file(
        "bool_to_float_cast",
        "float k(bool b) { return (float)(int)b; }\n"
        "int main() { print((int)k(true)); return 0; }\n",
        [](rcif::RcifFile& file) {
            const std::uint64_t int_type =
                find_scalar_type_id(file, rcif::TypeKind::Int);
            const std::uint64_t float_type =
                find_scalar_type_id(file, rcif::TypeKind::Float);
            CHECK(int_type != 0 && float_type != 0);
            CHECK(replace_function_cast_target(file, "k", int_type,
                                               float_type));
        });
    check_aot_mutated_file(
        "double_to_bool_cast",
        "bool g(double d) { return (bool)(int)d; }\n"
        "int main() { print((int)g(2.5)); print((int)g(0.0)); return 0; }\n",
        [](rcif::RcifFile& file) {
            const std::uint64_t int_type =
                find_scalar_type_id(file, rcif::TypeKind::Int);
            const std::uint64_t bool_type =
                find_scalar_type_id(file, rcif::TypeKind::Bool);
            CHECK(int_type != 0 && bool_type != 0);
            CHECK(replace_function_cast_target(file, "g", int_type,
                                               bool_type));
        });
    check_aot_mutated_file(
        "float_to_bool_cast",
        "bool h(float d) { return (bool)(int)d; }\n"
        "int main() { print((int)h((float)2.5)); print((int)h((float)0.0)); "
        "return 0; }\n",
        [](rcif::RcifFile& file) {
            const std::uint64_t int_type =
                find_scalar_type_id(file, rcif::TypeKind::Int);
            const std::uint64_t bool_type =
                find_scalar_type_id(file, rcif::TypeKind::Bool);
            CHECK(int_type != 0 && bool_type != 0);
            CHECK(replace_function_cast_target(file, "h", int_type,
                                               bool_type));
        });
}

// Stage 2B hand-built D17 type table: the M0 lowering spells structs with
// TypeKind::Struct; the D17 table also defines TypeKind::Class with the same
// field layout.  Mutate the record kind and check that D37 VM/JIT, M0 and the
// AOT all agree on field offsets, aggregate parameters and aggregate returns.
bool mutate_struct_kind_to_class(rcif::RcifFile& file,
                                 const std::string& name) {
    const rcif::StringTable strings = file.strings();
    rcif::TypeTable types = file.types();
    bool changed = false;
    for (rcif::TypeRecord& record : types.types) {
        if (record.kind != rcif::TypeKind::Struct) continue;
        if (record.name_ref >= strings.entries.size()) continue;
        if (strings.entries[record.name_ref] != name) continue;
        record.kind = rcif::TypeKind::Class;
        changed = true;
    }
    if (changed) file.set_types(types);
    return changed;
}

void test_handbuilt_class_layout() {
    check_aot_mutated_file(
        "struct_as_class_aggregate_abi",
        "struct S { int a; int b; }\n"
        "S add(S x, S y) { S r = {x.a + y.a, x.b + y.b}; return r; }\n"
        "int main() {\n"
        "    S s = {1, 2};\n"
        "    S t = {3, 4};\n"
        "    S u = add(s, t);\n"
        "    print(u.a); print(u.b);\n"
        "    return u.a + u.b;\n"
        "}\n",
        [](rcif::RcifFile& file) {
            CHECK(mutate_struct_kind_to_class(file, "S"));
        });
}

void test_unsupported_opcodes() {
    const rcif::RcifFile base =
        lower_ok_source("int main() { return 0; }\n", "opcode base");
    const std::vector<std::uint16_t> unsupported = {
        static_cast<std::uint16_t>(rcif::Opcode::Field),
        static_cast<std::uint16_t>(rcif::Opcode::Elem),
        static_cast<std::uint16_t>(rcif::Opcode::Bitcast),
        // CALL_INDIRECT and LOAD_FUNC are covered by the stage-2C tests;
        // CALL_METHOD (methods/virtual dispatch) stays rejected.
        static_cast<std::uint16_t>(rcif::Opcode::CallMethod),
        static_cast<std::uint16_t>(rcif::Opcode::Land),
        static_cast<std::uint16_t>(rcif::Opcode::Lor),
        // M1D-B2a implements NEW/DELETE, M1D-B2b adds D17 NEW_ARRAY and the
        // M1D-B2b new-class-array slice adds ARRAY_LENGTH (0x40), so these
        // two slots pin still-unknown D17 opcodes (same check count).
        static_cast<std::uint16_t>(0x42),
        static_cast<std::uint16_t>(0x41),
        static_cast<std::uint16_t>(rcif::Opcode::Construct),
        static_cast<std::uint16_t>(rcif::Opcode::Destruct),
        static_cast<std::uint16_t>(rcif::Opcode::Copy),
        static_cast<std::uint16_t>(rcif::Opcode::Move),
        static_cast<std::uint16_t>(rcif::Opcode::MakeRecord),
        static_cast<std::uint16_t>(rcif::Opcode::Extract),
        static_cast<std::uint16_t>(rcif::Opcode::MakeArray),
        static_cast<std::uint16_t>(rcif::Opcode::TryBegin),
        static_cast<std::uint16_t>(rcif::Opcode::TryEnd),
        static_cast<std::uint16_t>(rcif::Opcode::Catch),
        static_cast<std::uint16_t>(rcif::Opcode::Cleanup),
        static_cast<std::uint16_t>(rcif::Opcode::TypeId),
    };
    for (const std::uint16_t opcode : unsupported) {
        rcif::RcifFile file = base;
        rcif::IrModule ir = file.ir();
        rcif::Instruction instruction;
        instruction.opcode = opcode;
        ir.functions[0].blocks[0].instructions.insert(
            ir.functions[0].blocks[0].instructions.begin(), instruction);
        file.set_ir(ir);
        expect_unsupported_file(file, "unsupported opcode");
    }
    // SWITCH and THROW are D17 terminators; replacing the last instruction
    // keeps the block structurally valid while exercising AOT rejection.
    for (const rcif::Opcode opcode : {rcif::Opcode::Switch, rcif::Opcode::Throw}) {
        rcif::RcifFile file = base;
        rcif::IrModule ir = file.ir();
        rcif::Instruction& last =
            ir.functions[0].blocks[0].instructions.back();
        last.opcode = static_cast<std::uint16_t>(opcode);
        last.flags = 0;
        last.type_ref = 0;
        last.operands.clear();
        file.set_ir(ir);
        expect_unsupported_file(file, "unsupported terminator opcode");
    }
}

void test_unsupported_features() {
    // A zero-length array type is no longer reachable from M0 source (the
    // checker rejects it as E_SEMA_ARRAY_SIZE since M8), so keep the AOT
    // whole-program guard covered with a hand-built RCIF1 type record.
    {
        rcif::RcifFile file = lower_ok_source(
            "int[2] ga;\nint main() { return 0; }\n", "zero length base");
        rcif::TypeTable types = file.types();
        bool mutated = false;
        for (rcif::TypeRecord& record : types.types) {
            if (record.kind == rcif::TypeKind::Array) {
                record.array_bounds.assign(1, 0);
                mutated = true;
                break;
            }
        }
        CHECK(mutated);
        file.set_types(types);
        expect_unsupported_file(file, "zero length array");
    }
    // Header target and required features.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "target base");
        file.header.target_id =
            static_cast<std::uint16_t>(rcif::TargetId::LinuxX64);
        expect_unsupported_file(file, "Linux target");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "feature base");
        file.header.required_features = rcif::kFeatureTemplates;
        expect_unsupported_file(file, "templates feature");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "segment base");
        fmt::Bytes payload{1, 2, 3};
        file.set_segment(rcif::SegmentId::Templates, payload,
                         rcif::kSegmentFlagOptional);
        expect_unsupported_file(file, "templates segment");
    }
    // DEPENDS records (no cross-module linking in AOT stage 1/2A).
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "depends base");
        rcif::DependTable depends = file.depends();
        rcif::Depend depend;
        depend.name_ref = 0;
        depends.add(depend);
        file.set_depends(depends);
        expect_unsupported_file(file, "depends");
    }
    // Global flags.
    {
        rcif::RcifFile file =
            lower_ok_source("int g = 1;\nint main() { return g; }\n",
                            "global flags base");
        rcif::GlobalTable globals = file.globals();
        globals.globals[0].flags = rcif::kGlobalFlagThreadLocal;
        file.set_globals(globals);
        expect_unsupported_file(file, "thread-local global");
    }
    // Function target id, template flags and exception regions.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "function target base");
        rcif::IrModule ir = file.ir();
        ir.functions[0].target_id =
            static_cast<std::uint16_t>(rcif::TargetId::LinuxX64);
        file.set_ir(ir);
        expect_unsupported_file(file, "function target");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "template body base");
        rcif::IrModule ir = file.ir();
        ir.functions[0].flags = rcif::kFunctionFlagTemplateBody;
        ir.functions[0].template_id = 1;
        ir.functions[0].member_index = 0;
        file.set_ir(ir);
        expect_unsupported_file(file, "template body");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "exception base");
        rcif::IrModule ir = file.ir();
        rcif::ExceptionRecord exception;
        exception.try_block = 0;
        exception.catch_block = 0;
        exception.cleanup_block = 0;
        exception.catch_type = 0;
        exception.flags = 0;
        ir.functions[0].exceptions.push_back(exception);
        file.set_ir(ir);
        expect_unsupported_file(file, "exception region");
    }
    // Instruction flags (checked/other semantics).
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "instruction flag base");
        rcif::IrModule ir = file.ir();
        ir.functions[0].blocks[0].instructions[0].flags = 1;
        file.set_ir(ir);
        expect_unsupported_file(file, "instruction flags");
    }
    // Type flags indicating virtual/override/final/thread-local/vtable
    // features.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "type flags base");
        rcif::TypeTable types = file.types();
        types.types[0].flags |= rcif::kTypeFlagVirtual;
        file.set_types(types);
        expect_unsupported_file(file, "virtual type flag");
    }
    // Function with no symbol that is not the hidden init function.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "symbol-less base");
        rcif::IrModule ir = file.ir();
        ir.functions[0].symbol_id = 0;
        file.set_ir(ir);
        expect_unsupported_file(file, "symbol-less function");
    }
    // Non-print host imports.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { print(1); return 0; }\n",
                            "import name base");
        rcif::StringTable strings = file.strings();
        const std::uint32_t name_index = strings.add("puts");
        file.set_strings(strings);
        rcif::ImportTable imports = file.imports();
        CHECK(!imports.imports.empty());
        imports.imports[0].name_ref = name_index;
        file.set_imports(imports);
        expect_unsupported_file(file, "non-print import");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { print(1); return 0; }\n",
                            "import provider base");
        rcif::StringTable strings = file.strings();
        const std::uint32_t provider_index = strings.add("lib");
        file.set_strings(strings);
        rcif::ImportTable imports = file.imports();
        CHECK(!imports.imports.empty());
        imports.imports[0].provider_ref = provider_index;
        file.set_imports(imports);
        expect_unsupported_file(file, "non-host import provider");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { print(1); return 0; }\n",
                            "import kind base");
        rcif::ImportTable imports = file.imports();
        CHECK(!imports.imports.empty());
        imports.imports[0].kind = 1;
        file.set_imports(imports);
        expect_unsupported_file(file, "import kind");
    }
    // host::print stays integer-only: an int print(double) signature is
    // rejected even though scalar double is a stage-2A value type.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { double d = 1.5; print(1); "
                            "return (int)d; }\n",
                            "float print base");
        rcif::TypeTable types = file.types();
        std::uint64_t double_type = 0;
        for (const rcif::TypeRecord& record : types.types) {
            if (record.kind == rcif::TypeKind::Double) {
                double_type = record.type_id;
            }
        }
        CHECK(double_type != 0);
        const rcif::ImportTable imports = file.imports();
        CHECK(!imports.imports.empty());
        const std::uint64_t signature =
            imports.imports.empty() ? 0 : imports.imports[0].signature_ref;
        CHECK(signature != 0);
        bool mutated = false;
        for (rcif::TypeRecord& record : types.types) {
            if (record.type_id != signature) continue;
            for (rcif::TypeItem& item : record.items) {
                if (item.role == rcif::TypeItemRole::Parameter) {
                    item.type_id = double_type;
                    mutated = true;
                }
            }
        }
        CHECK(mutated);
        file.set_types(types);
        expect_unsupported_file(file, "float print signature");
    }
    // Unsupported symbol kinds and method signatures.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "symbol kind base");
        rcif::SymbolTable symbols = file.symbols();
        rcif::Symbol extra;
        extra.symbol_id = 900;
        extra.name_ref = 0;
        extra.kind = rcif::SymbolKind::Type;
        extra.flags = 0;
        extra.signature_ref = 0;
        extra.definition_ref = 0;
        symbols.add(extra);
        file.set_symbols(symbols);
        expect_unsupported_file(file, "type symbol");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "method base");
        rcif::SymbolTable symbols = file.symbols();
        std::uint64_t main_signature = 0;
        for (const rcif::Symbol& symbol : symbols.symbols) {
            if (symbol.kind == rcif::SymbolKind::Function) {
                main_signature = symbol.signature_ref;
            }
        }
        CHECK(main_signature != 0);
        rcif::TypeTable types = file.types();
        for (rcif::TypeRecord& record : types.types) {
            if (record.type_id == main_signature) {
                record.kind = rcif::TypeKind::Method;
            }
        }
        file.set_types(types);
        expect_unsupported_file(file, "method signature");
    }
    // Stage 2C accepts function values but not methods or inheritance: a used
    // struct with a base type and a Method-typed function-value surface stay
    // rejected with no fallback.
    {
        rcif::RcifFile file = lower_ok_source(
            "struct S { int x; }\n"
            "int main() { S s = {1}; print(s.x); return 0; }\n",
            "inheritance base");
        rcif::TypeTable types = file.types();
        std::uint64_t int_type = 0;
        std::uint64_t struct_type = 0;
        for (const rcif::TypeRecord& record : types.types) {
            if (record.kind == rcif::TypeKind::Int && int_type == 0) {
                int_type = record.type_id;
            }
            if (record.kind == rcif::TypeKind::Struct) {
                struct_type = record.type_id;
            }
        }
        CHECK(int_type != 0 && struct_type != 0);
        bool mutated = false;
        for (rcif::TypeRecord& record : types.types) {
            if (record.type_id == struct_type) {
                record.base_type_id = int_type;
                mutated = true;
            }
        }
        CHECK(mutated);
        file.set_types(types);
        expect_unsupported_file(file, "struct inheritance");
    }
    {
        rcif::RcifFile file = lower_ok_source(
            "int f(int x) { return x + 1; }\n"
            "int main() { int(int) g = f; return g(1); }\n",
            "method function value base");
        rcif::TypeTable types = file.types();
        std::uint64_t function_type = 0;
        for (const rcif::TypeRecord& record : types.types) {
            if (record.kind != rcif::TypeKind::Function) continue;
            std::size_t params = 0;
            for (const rcif::TypeItem& item : record.items) {
                if (item.role == rcif::TypeItemRole::Parameter) ++params;
            }
            if (params == 1) {
                function_type = record.type_id;
                break;
            }
        }
        CHECK(function_type != 0);
        bool mutated = false;
        for (rcif::TypeRecord& record : types.types) {
            if (record.type_id == function_type) {
                record.kind = rcif::TypeKind::Method;
                mutated = true;
            }
        }
        CHECK(mutated);
        file.set_types(types);
        expect_unsupported_file(file, "method function value");
    }
}

void test_malformed_ir() {
    // Missing mandatory segment.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "missing segment base");
        file.segments.erase(
            std::remove_if(file.segments.begin(), file.segments.end(),
                           [](const rcif::Segment& segment) {
                               return segment.id == rcif::SegmentId::Ir;
                           }),
            file.segments.end());
        expect_malformed(file, "missing IR segment");
    }
    // Evaluation-stack underflow.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "stack underflow base");
        rcif::IrModule ir = file.ir();
        rcif::Instruction instruction;
        instruction.opcode = static_cast<std::uint16_t>(rcif::Opcode::Add);
        ir.functions[0].blocks[0].instructions.insert(
            ir.functions[0].blocks[0].instructions.begin(), instruction);
        file.set_ir(ir);
        expect_malformed(file, "stack underflow");
    }
    // Duplicate block id.
    {
        rcif::RcifFile file = lower_ok_source(
            "int main() { int x = 1; if (x > 0) { x = 2; } return x; }\n",
            "duplicate block base");
        rcif::IrModule ir = file.ir();
        CHECK(ir.functions[0].blocks.size() >= 2);
        ir.functions[0].blocks[1].block_id = ir.functions[0].blocks[0].block_id;
        file.set_ir(ir);
        expect_malformed(file, "duplicate block id");
    }
    // Local slot outside local_count.
    {
        rcif::RcifFile file = lower_ok_source(
            "int main() { int x = 2; print(x); return x; }\n",
            "local slot base");
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Instruction& instruction :
             ir.functions[0].blocks[0].instructions) {
            if (instruction.opcode ==
                    static_cast<std::uint16_t>(rcif::Opcode::AddrLocal) &&
                !instruction.operands.empty()) {
                instruction.operands[0].value = 999999;
                mutated = true;
                break;
            }
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "local slot out of range");
    }
    // Constant type id which is not in TYPES.
    {
        rcif::RcifFile file = lower_ok_source(
            "int main() { int x = 2; return x; }\n", "const type base");
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Instruction& instruction :
             ir.functions[0].blocks[0].instructions) {
            if (instruction.opcode ==
                static_cast<std::uint16_t>(rcif::Opcode::Const)) {
                instruction.type_ref = 999999;
                mutated = true;
                break;
            }
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "const type id");
    }
    // Return type that does not match the function signature.
    {
        rcif::RcifFile file = lower_ok_source(
            "int main() { long l = 1; int x = 2; return x; }\n",
            "return type base");
        rcif::TypeTable types = file.types();
        std::uint64_t long_type = 0;
        for (const rcif::TypeRecord& record : types.types) {
            if (record.kind == rcif::TypeKind::Long) long_type = record.type_id;
        }
        CHECK(long_type != 0);
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Block& block : ir.functions[0].blocks) {
            if (!block.instructions.empty() &&
                block.instructions.back().opcode ==
                    static_cast<std::uint16_t>(rcif::Opcode::Ret)) {
                block.instructions.back().type_ref = long_type;
                mutated = true;
            }
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "return type mismatch");
    }
    // Unknown Global symbol operand.
    {
        rcif::RcifFile file = lower_ok_source(
            "int g = 1;\nint main() { return g; }\n", "global symbol base");
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Block& block : ir.functions[0].blocks) {
            for (rcif::Instruction& instruction : block.instructions) {
                if (instruction.opcode ==
                        static_cast<std::uint16_t>(rcif::Opcode::Global) &&
                    !instruction.operands.empty()) {
                    instruction.operands[0].value = 999999;
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "unknown global symbol");
    }
    // Unknown CALL symbol operand.
    {
        rcif::RcifFile file = lower_ok_source(
            "int f(int x) { return x + 1; }\n"
            "int main() { return f(1); }\n",
            "call symbol base");
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Function& function : ir.functions) {
            for (rcif::Block& block : function.blocks) {
                for (rcif::Instruction& instruction : block.instructions) {
                    if (instruction.opcode ==
                            static_cast<std::uint16_t>(rcif::Opcode::Call) &&
                        !instruction.operands.empty()) {
                        instruction.operands[0].value = 999999;
                        mutated = true;
                        break;
                    }
                }
                if (mutated) break;
            }
            if (mutated) break;
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "unknown call symbol");
    }
    // Missing branch target.
    {
        rcif::RcifFile file = lower_ok_source(
            "int main() { int x = 1; if (x > 0) { x = 2; } return x; }\n",
            "branch target base");
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Block& block : ir.functions[0].blocks) {
            for (rcif::Instruction& instruction : block.instructions) {
                if (instruction.opcode ==
                        static_cast<std::uint16_t>(rcif::Opcode::CondBr) &&
                    !instruction.operands.empty()) {
                    instruction.operands[0].value = 999999;
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "missing branch target");
    }
    // Empty file (no segments at all).
    {
        rcif::RcifFile empty;
        expect_malformed(empty, "empty RCIF1 file");
    }
}

// Function type record with the requested parameter count (and a Return item).
std::uint64_t find_function_type_for_params(const rcif::RcifFile& file,
                                            std::size_t param_count,
                                            std::uint64_t skip_id = 0) {
    const rcif::TypeTable types = file.types();
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind != rcif::TypeKind::Function) continue;
        if (record.type_id == skip_id) continue;
        std::size_t params = 0;
        bool has_return = false;
        for (const rcif::TypeItem& item : record.items) {
            if (item.role == rcif::TypeItemRole::Parameter) ++params;
            if (item.role == rcif::TypeItemRole::Return) has_return = true;
        }
        if (params == param_count && has_return) return record.type_id;
    }
    return 0;
}

// Stage-2C validation: LOAD_FUNC's symbol/result-type/signature checks and
// CALL_INDIRECT's argc, argument type, target and result-type checks reject
// inconsistent hand-built IR with E_AOT_MALFORMED instead of emitting a call
// with an invalid or mismatched target.
void test_aot_stage2c_malformed_ir() {
    const std::string source =
        "int add(int a, int b) { return a + b; }\n"
        "int main() { int(int, int) f = add; return f(2, 3); }\n";
    // LOAD_FUNC with an unknown function symbol.
    {
        rcif::RcifFile file = lower_ok_source(source, "load_func symbol base");
        rcif::IrModule ir = file.ir();
        bool changed = false;
        for (rcif::Function& function : ir.functions) {
            for (rcif::Block& block : function.blocks) {
                for (rcif::Instruction& instruction : block.instructions) {
                    if (instruction.opcode ==
                            static_cast<std::uint16_t>(rcif::Opcode::LoadFunc) &&
                        !instruction.operands.empty()) {
                        instruction.operands[0].value = 999999;
                        changed = true;
                    }
                }
            }
        }
        CHECK(changed);
        file.set_ir(ir);
        expect_malformed(file, "load_func unknown symbol");
    }
    // LOAD_FUNC result type that is not Function/Pointer(Function).
    {
        rcif::RcifFile file = lower_ok_source(source, "load_func type base");
        const std::uint64_t int_type =
            find_scalar_type_id(file, rcif::TypeKind::Int);
        CHECK(int_type != 0);
        rcif::IrModule ir = file.ir();
        bool changed = false;
        for (rcif::Function& function : ir.functions) {
            for (rcif::Block& block : function.blocks) {
                for (rcif::Instruction& instruction : block.instructions) {
                    if (instruction.opcode ==
                        static_cast<std::uint16_t>(rcif::Opcode::LoadFunc)) {
                        instruction.type_ref = int_type;
                        changed = true;
                    }
                }
            }
        }
        CHECK(changed);
        file.set_ir(ir);
        expect_malformed(file, "load_func non-function type");
    }
    // LOAD_FUNC whose Function type does not match the loaded function's
    // signature (main's int() instead of add's int(int, int)).
    {
        rcif::RcifFile file =
            lower_ok_source(source, "load_func signature base");
        const std::uint64_t wrong_type =
            find_function_type_for_params(file, 0);
        CHECK(wrong_type != 0);
        rcif::IrModule ir = file.ir();
        bool changed = false;
        for (rcif::Function& function : ir.functions) {
            for (rcif::Block& block : function.blocks) {
                for (rcif::Instruction& instruction : block.instructions) {
                    if (instruction.opcode ==
                        static_cast<std::uint16_t>(rcif::Opcode::LoadFunc)) {
                        instruction.type_ref = wrong_type;
                        changed = true;
                    }
                }
            }
        }
        CHECK(changed);
        file.set_ir(ir);
        expect_malformed(file, "load_func signature mismatch");
    }
    // CALL_INDIRECT argc mismatch: drop one argument and lower argc to 1 while
    // the function-value type still declares two parameters.
    {
        rcif::RcifFile file =
            lower_ok_source(source, "call_indirect argc base");
        rcif::IrModule ir = file.ir();
        bool changed = false;
        for (rcif::Function& function : ir.functions) {
            for (rcif::Block& block : function.blocks) {
                for (std::size_t i = 1; i < block.instructions.size(); ++i) {
                    if (block.instructions[i].opcode !=
                        static_cast<std::uint16_t>(
                            rcif::Opcode::CallIndirect)) {
                        continue;
                    }
                    if (block.instructions[i].operands.empty()) continue;
                    block.instructions[i].operands[0].value = 1;
                    block.instructions.erase(
                        block.instructions.begin() +
                        static_cast<std::ptrdiff_t>(i - 1));
                    changed = true;
                    break;
                }
                if (changed) break;
            }
            if (changed) break;
        }
        CHECK(changed);
        file.set_ir(ir);
        expect_malformed(file, "call_indirect argc mismatch");
    }
    // CALL_INDIRECT argument type mismatch: replace the second int argument
    // with a function value (the Local instruction becomes a copy of the
    // LOAD_FUNC initializer and the last argument becomes a LOAD_FUNC).
    {
        rcif::RcifFile file =
            lower_ok_source(source, "call_indirect argument base");
        rcif::IrModule ir = file.ir();
        bool changed = false;
        for (rcif::Function& function : ir.functions) {
            for (rcif::Block& block : function.blocks) {
                std::size_t call_index = block.instructions.size();
                for (std::size_t i = 0; i < block.instructions.size(); ++i) {
                    if (block.instructions[i].opcode ==
                        static_cast<std::uint16_t>(
                            rcif::Opcode::CallIndirect)) {
                        call_index = i;
                        break;
                    }
                }
                if (call_index == block.instructions.size() ||
                    call_index == 0) {
                    continue;
                }
                rcif::Instruction load_func;
                bool have_load = false;
                for (const rcif::Instruction& candidate :
                     block.instructions) {
                    if (candidate.opcode ==
                        static_cast<std::uint16_t>(rcif::Opcode::LoadFunc)) {
                        load_func = candidate;
                        have_load = true;
                        break;
                    }
                }
                if (!have_load) continue;
                block.instructions[call_index - 1] = load_func;
                changed = true;
                break;
            }
            if (changed) break;
        }
        CHECK(changed);
        file.set_ir(ir);
        expect_malformed(file, "call_indirect argument type mismatch");
    }
    // CALL_INDIRECT result type mismatch: the function returns int but the
    // instruction claims a Function result type.
    {
        rcif::RcifFile file =
            lower_ok_source(source, "call_indirect result base");
        const std::uint64_t wrong_type =
            find_function_type_for_params(file, 0);
        CHECK(wrong_type != 0);
        rcif::IrModule ir = file.ir();
        bool changed = false;
        for (rcif::Function& function : ir.functions) {
            for (rcif::Block& block : function.blocks) {
                for (rcif::Instruction& instruction : block.instructions) {
                    if (instruction.opcode ==
                        static_cast<std::uint16_t>(
                            rcif::Opcode::CallIndirect)) {
                        instruction.type_ref = wrong_type;
                        changed = true;
                    }
                }
            }
        }
        CHECK(changed);
        file.set_ir(ir);
        expect_malformed(file, "call_indirect result type mismatch");
    }
    // CALL_INDIRECT target type is not a function value: the Local that loads
    // the function value is replaced by an int CONST of the same stack depth.
    {
        rcif::RcifFile file =
            lower_ok_source(source, "call_indirect target base");
        rcif::IrModule ir = file.ir();
        bool changed = false;
        for (rcif::Function& function : ir.functions) {
            for (rcif::Block& block : function.blocks) {
                std::size_t call_index = block.instructions.size();
                for (std::size_t i = 0; i < block.instructions.size(); ++i) {
                    if (block.instructions[i].opcode ==
                        static_cast<std::uint16_t>(
                            rcif::Opcode::CallIndirect)) {
                        call_index = i;
                        break;
                    }
                }
                if (call_index == block.instructions.size()) continue;
                rcif::Instruction int_const;
                bool have_const = false;
                for (std::size_t i = 0; i < call_index; ++i) {
                    if (block.instructions[i].opcode ==
                        static_cast<std::uint16_t>(rcif::Opcode::Const)) {
                        int_const = block.instructions[i];
                        have_const = true;
                    }
                }
                if (!have_const) continue;
                for (rcif::Instruction& instruction : block.instructions) {
                    if (instruction.opcode ==
                        static_cast<std::uint16_t>(rcif::Opcode::Local)) {
                        instruction = int_const;
                        changed = true;
                        break;
                    }
                }
                if (changed) break;
            }
            if (changed) break;
        }
        CHECK(changed);
        file.set_ir(ir);
        expect_malformed(file, "call_indirect non-function target");
    }
}

// ---------------------------------------------------------------------------
// Generated-code inspection: no bytecode/JIT/VM payload, libc-only calls
// ---------------------------------------------------------------------------

std::vector<std::string> extract_call_targets(const std::string& assembly) {
    std::vector<std::string> targets;
    std::istringstream input(assembly);
    std::string line;
    while (std::getline(input, line)) {
        std::size_t start = 0;
        while (start < line.size() &&
               (line[start] == ' ' || line[start] == '\t')) {
            ++start;
        }
        if (line.compare(start, 5, "call ") != 0) continue;
        std::string target = line.substr(start + 5);
        while (!target.empty() &&
               (target.back() == ' ' || target.back() == '\t' ||
                target.back() == '\r')) {
            target.pop_back();
        }
        targets.push_back(target);
    }
    return targets;
}

std::vector<std::string> pe_section_names(const std::vector<std::uint8_t>& bytes) {
    std::vector<std::string> names;
    if (bytes.size() < 64 || bytes[0] != 'M' || bytes[1] != 'Z') return names;
    const std::uint32_t pe_offset =
        static_cast<std::uint32_t>(bytes[0x3C]) |
        (static_cast<std::uint32_t>(bytes[0x3D]) << 8) |
        (static_cast<std::uint32_t>(bytes[0x3E]) << 16) |
        (static_cast<std::uint32_t>(bytes[0x3F]) << 24);
    if (pe_offset + 24 > bytes.size()) return names;
    if (bytes[pe_offset] != 'P' || bytes[pe_offset + 1] != 'E') return names;
    const std::uint16_t section_count =
        static_cast<std::uint16_t>(bytes[pe_offset + 6]) |
        (static_cast<std::uint16_t>(bytes[pe_offset + 7]) << 8);
    const std::uint16_t optional_size =
        static_cast<std::uint16_t>(bytes[pe_offset + 20]) |
        (static_cast<std::uint16_t>(bytes[pe_offset + 21]) << 8);
    const std::size_t table = static_cast<std::size_t>(pe_offset) + 24 +
                              static_cast<std::size_t>(optional_size);
    if (table + 40ull * section_count > bytes.size()) return names;
    for (std::uint16_t i = 0; i < section_count; ++i) {
        const std::size_t offset = table + 40ull * i;
        std::string name;
        for (std::size_t j = 0; j < 8 && bytes[offset + j] != 0; ++j) {
            name.push_back(static_cast<char>(bytes[offset + j]));
        }
        names.push_back(name);
    }
    return names;
}

bool contains_marker(const std::vector<std::uint8_t>& bytes,
                     const std::string& marker) {
    if (marker.empty() || bytes.size() < marker.size()) return false;
    return std::search(bytes.begin(), bytes.end(), marker.begin(),
                       marker.end()) != bytes.end();
}

void test_generated_code_surface() {
    const std::string source =
        "int f(int x) { return x * 2; }\n"
        "int add(int a, int b) { return a + b; }\n"
        "int stop(int x) { print(x); exit(x + 1); return 0; }\n"
        "int main() {\n"
        "    int(int, int) fp = add;\n"
        "    int r = f(20);\n"
        "    print(r);\n"
        "    print(fp(2, 3));\n"
        "    return stop(3);\n"
        "}\n";
    rcif::RcifFile file;
    rc::Diagnostics diagnostics;
    CHECK(lower_for_aot(source, file, diagnostics, "surface"));
    std::string assembly;
    const bool emitted =
        rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics);
    CHECK(emitted);
    if (!emitted) {
        std::cerr << diagnostics.format("<test>");
        return;
    }
    CHECK(assembly.find(".intel_syntax noprefix") != std::string::npos);
    CHECK(assembly.find(".globl main") != std::string::npos);
    CHECK(assembly.find("%d\\n") != std::string::npos);
    for (const char* marker : {"RCS1", "D37", "RCIF", "rc_vm", "rc_jit",
                               "bytecode", "RCSOpcode", ".include",
                               ".incbin", "RunCodeRunner"}) {
        CHECK(assembly.find(marker) == std::string::npos);
    }
    const std::vector<std::string> targets = extract_call_targets(assembly);
    CHECK(!targets.empty());
    bool have_printf = false;
    bool have_exit = false;
    bool have_write = false;
    bool have_indirect = false;
    for (const std::string& target : targets) {
        const bool internal = target.rfind(".Lrc_", 0) == 0;
        if (target == "printf") have_printf = true;
        if (target == "exit") have_exit = true;
        if (target == "write") have_write = true;
        if (target == "r11") have_indirect = true;
        CHECK(internal || target == "printf" || target == "exit" ||
              target == "write" || target == "calloc" || target == "r11");
    }
    CHECK(have_printf);
    CHECK(have_exit);
    CHECK(have_write);
    CHECK(have_indirect);
    CHECK(assembly.find("call abort") == std::string::npos);
    // The function value is loaded as the native label address, and indirect
    // calls go through the same generated-code labels (no runtime helper).
    CHECK(assembly.find("lea rax, [rip + .Lrc_fn_") != std::string::npos);
    CHECK(assembly.find("call r11") != std::string::npos);

    if (g_gcc.empty()) return;
    const std::filesystem::path source_path =
        new_source_path("surface", source);
    const std::filesystem::path exe_path = new_output_path("surface", ".exe");
    const ProcessResult build =
        run_cli({"aot", source_path.string(), exe_path.string()});
    CHECK(build.started);
    CHECK(build.exit_code == 0);
    if (!build.started || build.exit_code != 0) {
        std::cerr << build.output << '\n';
        return;
    }
    bool read_ok = false;
    const std::string exe_bytes_text = read_file(exe_path, read_ok);
    CHECK(read_ok);
    if (!read_ok) return;
    const std::vector<std::uint8_t> exe_bytes(exe_bytes_text.begin(),
                                              exe_bytes_text.end());
    for (const char* marker : {"RCS1", "D37", "RCIF", "rc_vm", "rc_jit",
                               "bytecode", "RCSOpcode", "D37VM", "D37JIT",
                               "RunCodeRunner", "bytecode dispatch"}) {
        CHECK(!contains_marker(exe_bytes, marker));
    }
    const std::vector<std::string> sections = pe_section_names(exe_bytes);
    CHECK(!sections.empty());
    for (const std::string& section : sections) {
        CHECK(section.find("rcs") == std::string::npos);
        CHECK(section.find("d37") == std::string::npos);
        CHECK(section.find("jit") == std::string::npos);
        CHECK(section.find("bytecode") == std::string::npos);
    }
    const ProcessResult run = run_capture(exe_path.string(), {});
    CHECK(run.started);
    CHECK(run.exit_code == 4); // stop(3) exits with 3+1
    std::vector<std::int64_t> prints;
    CHECK(parse_prints(run.output, prints));
    CHECK(prints == (std::vector<std::int64_t>{40, 5, 3}));
}

// M0.1 generated-code surface: functions without addressable/aggregate locals
// do not allocate a heap block; addressable locals (including the ADDR_LOCAL +
// STORE write path the M0 lowerer uses for every assigned local) and aggregates
// go through the per-activation calloc block; a hand-built Local-only slot
// stays inline on the stack; every runtime error has a stable code string plus
// write/exit stubs; and abort is no longer a generated call target.
void test_aot_m01_codegen_surface() {
    {
        // No local is ever addressed: no heap block is requested at all.
        const std::string no_locals = "int main() { print(42); return 0; }\n";
        rcif::RcifFile file;
        rc::Diagnostics diagnostics;
        CHECK(lower_for_aot(no_locals, file, diagnostics, "m01 plain"));
        std::string assembly;
        CHECK(rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics));
        CHECK(assembly.find("call calloc") == std::string::npos);
        CHECK(assembly.find("call abort") == std::string::npos);
        // The runtime-error surface is generated for every program.
        CHECK(assembly.find(".Lrc_rt_fail:") != std::string::npos);
        CHECK(assembly.find("call write") != std::string::npos);
    }
    {
        const std::string escaped =
            "int* f() { int x = 1; return &x; }\n"
            "int main() { int* p = f(); print(*p); return 0; }\n";
        rcif::RcifFile file;
        rc::Diagnostics diagnostics;
        CHECK(lower_for_aot(escaped, file, diagnostics, "m01 escaped"));
        std::string assembly;
        CHECK(rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics));
        CHECK(assembly.find("call calloc") != std::string::npos);
        CHECK(assembly.find("call abort") == std::string::npos);
    }
    {
        // The M0 lowerer writes a declared local through ADDR_LOCAL + STORE,
        // so a source local is addressable in RCIF and gets stable heap
        // storage.  (The lowerer has no separate "store local" opcode.)
        const std::string assigned_local =
            "int main() { int x = 40; print(x + 2); return 0; }\n";
        rcif::RcifFile file;
        rc::Diagnostics diagnostics;
        CHECK(lower_for_aot(assigned_local, file, diagnostics, "m01 write"));
        std::string assembly;
        CHECK(rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics));
        CHECK(assembly.find("call calloc") != std::string::npos);
    }
    {
        // A hand-built IR local that is only read (never ADDR_LOCAL) stays
        // inline in the native frame: strip the parameter-binding prologue
        // (ARG + ADDR_LOCAL + STORE) from f(int p) { return p + 7; }.
        const std::string parameter_function =
            "int f(int p) { return p + 7; }\n"
            "int main() { print(f(3)); return 0; }\n";
        rcif::RcifFile file;
        rc::Diagnostics diagnostics;
        CHECK(lower_for_aot(parameter_function, file, diagnostics,
                            "m01 inline local"));
        CHECK(strip_parameter_binding(file, "f"));
        std::uint64_t fid = 0;
        CHECK(function_id_by_name(file, "f", fid));
        std::string assembly;
        CHECK(rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics));
        const std::string label = ".Lrc_fn_" + std::to_string(fid) + ":";
        const std::size_t start = assembly.find(label);
        CHECK(start != std::string::npos);
        if (start != std::string::npos) {
            std::size_t end = assembly.find("\n.p2align 4", start);
            if (end == std::string::npos) {
                end = assembly.find("\n.Lrc_rt_", start);
            }
            const std::string body = assembly.substr(start, end - start);
            CHECK(body.find("call calloc") == std::string::npos);
            // The read-only slot is loaded straight from its inline frame slot.
            CHECK(body.find("dword ptr [rbp - ") != std::string::npos);
        }
    }
    {
        // An aggregate local is heap-backed even when its address is never
        // taken (aggregate locals are part of the M0.1 lifetime rule).
        const std::string aggregate =
            "int main() { int[3] a = {1, 2, 3}; print(a[1]); return 0; }\n";
        rcif::RcifFile file;
        rc::Diagnostics diagnostics;
        CHECK(lower_for_aot(aggregate, file, diagnostics, "m01 aggregate"));
        std::string assembly;
        CHECK(rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics));
        CHECK(assembly.find("call calloc") != std::string::npos);
    }
    {
        const std::string error_source =
            "int main() { int z = 0; print(1 / z); return 0; }\n";
        rcif::RcifFile file;
        rc::Diagnostics diagnostics;
        CHECK(lower_for_aot(error_source, file, diagnostics, "m01 errors"));
        std::string assembly;
        CHECK(rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics));
        for (const char* marker : {
                 ".Lrc_rt_div_zero:",
                 ".Lrc_rt_overflow:",
                 ".Lrc_rt_shift:",
                 ".Lrc_rt_float_to_int:",
                 ".Lrc_rt_null:",
                 ".Lrc_rt_bounds_array:",
                 ".Lrc_rt_bounds_pointer:",
                 ".Lrc_rt_null_function:",
                 ".Lrc_rt_bad_function:",
                 ".Lrc_rt_no_return:",
                 ".Lrc_rt_internal:",
                 ".Lrc_rt_out_of_memory:",
                 "runtime error[E_RUNTIME_DIV_ZERO]: division by zero",
                 "runtime error[E_RUNTIME_OVERFLOW]: integer division overflow",
                 "runtime error[E_RUNTIME_SHIFT]: shift count out of range",
                 "runtime error[E_RUNTIME_FLOAT_TO_INT]: "
                 "float-to-integer conversion is out of range",
                 "runtime error[E_RUNTIME_NULL]: null pointer dereference",
                 "runtime error[E_RUNTIME_BOUNDS]: array index out of bounds",
                 "runtime error[E_RUNTIME_BOUNDS]: pointer index out of bounds",
                 "runtime error[E_RUNTIME_NULL_FUNCTION]: "
                 "call through an empty function value",
                 "runtime error[E_RUNTIME_BAD_FUNCTION]: "
                 "call through an invalid function value",
                 "runtime error[E_RUNTIME_NO_RETURN]: "
                 "function ended without returning a value",
                 "runtime error[E_RUNTIME_INTERNAL]: "
                 "reached an unreachable program point",
                 "runtime error[E_RUNTIME_OUT_OF_MEMORY]: "
                 "cannot allocate local storage",
                 "call write",
                 "call exit",
             }) {
            CHECK(assembly.find(marker) != std::string::npos);
        }
        CHECK(assembly.find("call abort") == std::string::npos);
        // The diagnostic is passed to write() with its byte length; STDOUT
        // must never receive it (the stub loads stderr's descriptor 2).
        CHECK(assembly.find("    mov ecx, 2\n") != std::string::npos);
        CHECK(assembly.find("    call write\n") != std::string::npos);
        CHECK(assembly.find("    mov ecx, 1\n    call exit\n") !=
              std::string::npos);
    }
}

// Stage-2A SSE2 surface: F64 constants, F32 rounding, IEEE comparisons and the
// float-to-integer range trap must be emitted as plain SSE2 (no fast-math, no
// bytecode/JIT/VM payload).  Stage 2B keeps D17 memory layout: a float global
// stores the 4-byte IEEE single, while the evaluation stack keeps the canonical
// rounded-then-widened double slot form.
void test_generated_float_code_surface() {
    const std::string source =
        "float gf = 0.1;\n"
        "double gd = 0.1;\n"
        "int main() {\n"
        "    float f = (float)((double)gf + (double)gd);\n"
        "    double d = (double)gf == gd ? 1.0 : 0.0;\n"
        "    return (int)(f * 100.0) + (int)d;\n"
        "}\n";
    rcif::RcifFile file;
    rc::Diagnostics diagnostics;
    CHECK(lower_for_aot(source, file, diagnostics, "float surface"));
    std::string assembly;
    const bool emitted =
        rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics);
    CHECK(emitted);
    if (!emitted) {
        std::cerr << diagnostics.format("<test>");
        return;
    }
    // float(0.1) rounds to the single-precision value 0x3dcccccd and is
    // stored as a 4-byte IEEE single in D17 memory layout; double 0.1 keeps
    // the exact F64 bits 0x3fb999999999999a.
    CHECK(assembly.find(".long 0x3dcccccd") != std::string::npos);
    CHECK(assembly.find(".quad 0x3fb999999999999a") != std::string::npos);
    for (const char* marker : {"cvtsd2ss", "cvtss2sd", "addsd", "ucomisd",
                               "cvttsd2si", "jae .Lrc_rt_float_to_int",
                               "jb .Lrc_rt_float_to_int"}) {
        CHECK(assembly.find(marker) != std::string::npos);
    }
    for (const char* marker : {"RCS1", "D37", "RCIF", "rc_vm", "rc_jit",
                               "bytecode", "RCSOpcode"}) {
        CHECK(assembly.find(marker) == std::string::npos);
    }
    const std::vector<std::string> targets = extract_call_targets(assembly);
    for (const std::string& target : targets) {
        const bool internal = target.rfind(".Lrc_", 0) == 0;
        CHECK(internal || target == "printf" || target == "exit" ||
              target == "write" || target == "calloc");
    }
}

// ---------------------------------------------------------------------------
// CLI tests
// ---------------------------------------------------------------------------

void test_cli() {
    if (g_gcc.empty()) {
        std::cerr << "rc_aot_x64_tests: no gcc-compatible assembler/link driver "
                     "found; skipping executable and CLI aot tests\n";
        return;
    }
    const std::string valid_source =
        "int main() { int x = 40; print(x + 2); return 7; }\n";
    // Stage 2C accepts function values and indirect calls. Since M8 the M0
    // front end rejects zero-length arrays, so this source exercises the
    // compile-failure (exit 1) row of the CLI exit-code matrix instead of an
    // AOT-stage rejection. E_AOT_UNSUPPORTED stays covered by the direct
    // hand-built RCIF1 tests.
    const std::string compile_error_source =
        "int[0] ga;\n"
        "int main() { return 0; }\n";
    const std::filesystem::path valid_path =
        new_source_path("cli_valid", valid_source);
    const std::filesystem::path compile_error_path =
        new_source_path("cli_compile_error", compile_error_source);

    // Existing commands still behave as before.
    {
        const ProcessResult result = run_cli({"check", valid_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
    }
    {
        const ProcessResult result =
            run_cli({"check", compile_error_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 1);
        CHECK(result.output.find("E_SEMA_ARRAY_SIZE") != std::string::npos);
    }
    {
        const ProcessResult result = run_cli({"check"});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }
    {
        const ProcessResult result =
            run_cli({"check", (g_root / "missing.rc").string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }
    {
        const ProcessResult result = run_cli({"--help"});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        CHECK(result.output.find("emit-aot-asm") != std::string::npos);
        CHECK(result.output.find("aot") != std::string::npos);
    }
    {
        const std::string rcif_path =
            new_output_path("cli_rcif", ".rci").string();
        const ProcessResult result =
            run_cli({"emit-rcif", valid_path.string(), rcif_path});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        bool ok = false;
        const std::string bytes = read_file(rcif_path, ok);
        CHECK(ok);
        CHECK(!bytes.empty());
    }
    {
        const std::string rcs_path =
            new_output_path("cli_rcs", ".rcs").string();
        const ProcessResult result =
            run_cli({"emit-rcs", valid_path.string(), rcs_path});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        bool ok = false;
        const std::string bytes = read_file(rcs_path, ok);
        CHECK(ok);
        CHECK(!bytes.empty());
    }

    // emit-aot-asm.
    {
        const std::string asm_path =
            new_output_path("cli_asm", ".s").string();
        const ProcessResult result =
            run_cli({"emit-aot-asm", valid_path.string(), asm_path});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        bool ok = false;
        const std::string assembly = read_file(asm_path, ok);
        CHECK(ok);
        CHECK(assembly.find(".intel_syntax noprefix") != std::string::npos);
        CHECK(assembly.find(".globl main") != std::string::npos);
        CHECK(assembly.find("call printf") != std::string::npos);
    }
    {
        const std::string asm_path =
            new_output_path("cli_bad_asm", ".s").string();
        const ProcessResult result =
            run_cli({"emit-aot-asm", compile_error_path.string(), asm_path});
        CHECK(result.started);
        CHECK(result.exit_code == 1);
        CHECK(result.output.find("E_SEMA_ARRAY_SIZE") != std::string::npos);
        CHECK(!std::filesystem::exists(asm_path));
    }
    {
        const ProcessResult result = run_cli({"emit-aot-asm"});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }
    {
        const ProcessResult result = run_cli(
            {"emit-aot-asm", (g_root / "missing.rc").string(),
             (g_root / "unused.s").string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }

    // aot: usage/I/O -> 2, compile/assembly/link failure -> 1, success -> 0.
    {
        const ProcessResult result = run_cli({"aot"});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }
    {
        const ProcessResult result = run_cli(
            {"aot", (g_root / "missing.rc").string(),
             new_output_path("cli_missing", ".exe").string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }
    {
        const std::filesystem::path exe_path =
            new_output_path("cli_bad_src", ".exe");
        const ProcessResult result = run_cli(
            {"aot", compile_error_path.string(), exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 1);
        CHECK(result.output.find("E_SEMA_ARRAY_SIZE") != std::string::npos);
        CHECK(!std::filesystem::exists(exe_path));
    }
    {
        const std::filesystem::path exe_path =
            g_root / "missing_subdirectory" / "out.exe";
        const ProcessResult result = run_cli(
            {"aot", valid_path.string(), exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(!std::filesystem::exists(exe_path));
    }
    {
        const std::filesystem::path exe_path =
            new_output_path("cli_ok", ".exe");
        const ProcessResult result = run_cli(
            {"aot", valid_path.string(), exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        CHECK(std::filesystem::exists(exe_path));
        const ProcessResult run = run_capture(exe_path.string(), {});
        CHECK(run.started);
        CHECK(run.exit_code == 7);
        std::vector<std::int64_t> prints;
        CHECK(parse_prints(run.output, prints));
        CHECK(prints == (std::vector<std::int64_t>{42}));
    }
    // Stage-2A float/double source: emit-aot-asm succeeds with SSE2 code and
    // the aot command links and runs a scalar-float program natively.
    {
        const std::string float_source =
            "double twice(double x) { return x * 2.0; }\n"
            "float gf = 0.5;\n"
            "int main() {\n"
            "    float f = (float)(twice(1.5) + (double)gf);\n"
            "    print((int)(f * 10.0));\n"
            "    return 7;\n"
            "}\n";
        const std::filesystem::path float_path =
            new_source_path("cli_float", float_source);
        const std::string asm_path =
            new_output_path("cli_float_asm", ".s").string();
        const ProcessResult asm_result =
            run_cli({"emit-aot-asm", float_path.string(), asm_path});
        CHECK(asm_result.started);
        CHECK(asm_result.exit_code == 0);
        bool read_ok = false;
        const std::string assembly = read_file(asm_path, read_ok);
        CHECK(read_ok);
        if (read_ok) {
            CHECK(assembly.find(".intel_syntax noprefix") !=
                  std::string::npos);
            CHECK(assembly.find("cvtsd2ss") != std::string::npos);
        }
        const std::filesystem::path exe_path =
            new_output_path("cli_float", ".exe");
        const ProcessResult result =
            run_cli({"aot", float_path.string(), exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        CHECK(std::filesystem::exists(exe_path));
        const ProcessResult run = run_capture(exe_path.string(), {});
        CHECK(run.started);
        CHECK(run.exit_code == 7);
        std::vector<std::int64_t> prints;
        CHECK(parse_prints(run.output, prints));
        CHECK(prints == (std::vector<std::int64_t>{35}));
    }
}

// ---------------------------------------------------------------------------
// M0 conformance acceptance sweep
// ---------------------------------------------------------------------------

struct FileAotResult {
    enum class Kind { BufferOnly, Unsupported, Malformed, Accepted };
    Kind kind = Kind::BufferOnly;
    std::string diagnostic;
    std::vector<std::int64_t> prints;
    int exit_code = 0;
    std::string error;
};

void test_m0_manifest_acceptance() {
    if (g_manifest.empty()) {
        std::cerr << "rc_aot_x64_tests: no M0 manifest supplied; skipping "
                     "conformance sweep\n";
        return;
    }
    std::ifstream manifest(g_manifest);
    CHECK(static_cast<bool>(manifest));
    if (!manifest) return;
    const std::filesystem::path base_dir = g_manifest.parent_path();

    std::map<std::string, FileAotResult> cache;
    int run_rows = 0;
    int accepted_rows = 0;
    int unsupported_rows = 0;
    int malformed_rows = 0;

    std::string line;
    while (std::getline(manifest, line)) {
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> fields = split_tabs(line);
        if (fields.size() != 4) continue;
        if (fields[2] != "run") continue;
        ++run_rows;
        const std::string& filename = fields[1];
        auto cached = cache.find(filename);
        if (cached == cache.end()) {
            FileAotResult entry;
            const std::filesystem::path source_path = base_dir / filename;
            bool read_ok = false;
            const std::string source = read_file(source_path, read_ok);
            if (!read_ok) {
                entry.error = "cannot open source";
                cache.emplace(filename, entry);
                cached = cache.find(filename);
            } else {
                SourcePipeline pipeline = build_pipeline(source, true);
                if (!pipeline.ok) {
                    entry.kind = FileAotResult::Kind::Malformed;
                    entry.error = "compiler/D37 pipeline failed";
                    cache.emplace(filename, entry);
                    cached = cache.find(filename);
                } else {
                    rc::Diagnostics diagnostics;
                    std::string assembly;
                    const bool emitted = rc::aot::emit_aot_x64_assembly(
                        pipeline.file, assembly, diagnostics);
                    if (!emitted) {
                        const bool unsupported =
                            !diagnostics.entries().empty() &&
                            diagnostics.entries().front().code ==
                                rc::aot::kAotUnsupportedCode;
                        entry.kind = unsupported
                                         ? FileAotResult::Kind::Unsupported
                                         : FileAotResult::Kind::Malformed;
                        entry.diagnostic = diagnostics.format("<manifest>");
                    } else if (g_gcc.empty()) {
                        entry.kind = FileAotResult::Kind::BufferOnly;
                    } else {
                        const std::filesystem::path exe_path =
                            new_output_path("manifest", ".exe");
                        const ProcessResult build = run_cli(
                            {"aot", source_path.string(), exe_path.string()});
                        if (build.started && build.exit_code == 0) {
                            const ProcessResult run =
                                run_capture(exe_path.string(), {});
                            if (!run.started ||
                                !parse_prints(run.output, entry.prints)) {
                                entry.kind = FileAotResult::Kind::Malformed;
                                entry.error = "cannot run/parse native output";
                            } else {
                                entry.exit_code =
                                    static_cast<int>(run.exit_code);
                                entry.kind = FileAotResult::Kind::Accepted;
                            }
                        } else {
                            entry.kind = FileAotResult::Kind::Malformed;
                            entry.error =
                                "AOT CLI failed: " + build.output;
                        }
                    }
                    cache.emplace(filename, entry);
                    cached = cache.find(filename);
                }
            }
        }
        const FileAotResult& result = cached->second;
        if (result.kind == FileAotResult::Kind::Accepted) {
            ++accepted_rows;
            CHECK(std::to_string(result.exit_code) == fields[3]);
        } else if (result.kind == FileAotResult::Kind::Unsupported) {
            ++unsupported_rows;
        } else if (result.kind == FileAotResult::Kind::Malformed) {
            ++malformed_rows;
            CHECK(false);
            std::cerr << "[FAIL] manifest " << filename << ": "
                      << result.error << '\n'
                      << result.diagnostic;
        } else if (result.kind == FileAotResult::Kind::BufferOnly) {
            // No compiler available: only assembly generation was checked.
            ++accepted_rows;
        }
    }

    // Compare every distinct accepted fixture against VM/JIT/M0 and compare
    // rejected fixtures against the stage-1/2A rejection policy.
    for (const auto& entry : cache) {
        const std::string& filename = entry.first;
        const FileAotResult& result = entry.second;
        const std::filesystem::path source_path = base_dir / filename;
        bool read_ok = false;
        const std::string source = read_file(source_path, read_ok);
        if (!read_ok) continue;
        if (result.kind == FileAotResult::Kind::Malformed) continue;
        SourcePipeline pipeline = build_pipeline(source, true);
        CHECK(pipeline.ok);
        if (!pipeline.ok) continue;
        const Outcome vm = run_vm(pipeline.loaded);
        const Outcome jit = run_jit(pipeline.loaded);
        const Outcome m0 = run_m0(pipeline);
        CHECK(vm.result.ok);
        CHECK(jit.result.ok);
        CHECK(m0.result.ok);
        if (!vm.result.ok || !jit.result.ok || !m0.result.ok) {
            std::cerr << "[FAIL] manifest " << filename
                      << ": VM/JIT/M0 runtime failure\n";
            ++failed;
            continue;
        }
        CHECK(vm.prints == jit.prints);
        CHECK(vm.prints == m0.prints);
        CHECK(vm.result.exit_code == jit.result.exit_code);
        CHECK(vm.result.exit_code == m0.result.exit_code);
        if (result.kind == FileAotResult::Kind::Accepted) {
            CHECK(result.prints == vm.prints);
            CHECK(result.prints == jit.prints);
            CHECK(result.prints == m0.prints);
            CHECK(result.exit_code == vm.result.exit_code);
            if (result.prints != vm.prints ||
                result.exit_code != vm.result.exit_code) {
                std::cerr << "[FAIL] manifest " << filename
                          << ": AOT differs from VM (AOT exit "
                          << result.exit_code << ", VM exit "
                          << vm.result.exit_code << ")\n";
            }
        }
    }

    std::cout << "M0 AOT acceptance: " << accepted_rows << " of " << run_rows
              << " run rows accepted and checked, " << unsupported_rows
              << " rejected as stage-2 unsupported, " << malformed_rows
              << " rejected as malformed (" << cache.size()
              << " distinct fixtures)\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2) g_compiler_cli = argv[1];
    if (argc >= 3) g_gcc = choose_gcc(argv[2]);
    if (argc >= 4) g_manifest = argv[3];
    if (!g_gcc.empty()) {
#ifdef _WIN32
        _putenv_s("RC_AOT_CC", g_gcc.c_str());
#endif
    } else {
        std::cerr << "rc_aot_x64_tests: no gcc-compatible driver found; "
                     "native executable tests will be skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::current_path(error) /
             ("rc_aot_x64_tests_" + std::to_string(stamp));
    CHECK(!error);
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    test_aot_source_cases();
    test_aot_stage2b_traps();
    test_aot_runtime_arithmetic_traps();
    test_aot_stage2c_cases();
    test_aot_stage2c_traps();
    test_aot_m01_addressable_locals();
    test_zero_length_array_front_end_rejection();
    test_unsupported_opcodes();
    test_unsupported_features();
    test_malformed_ir();
    test_aot_stage2c_malformed_ir();
    test_generated_code_surface();
    test_aot_m01_codegen_surface();
    test_generated_float_code_surface();
    test_handbuilt_float_casts();
    test_handbuilt_class_layout();
    test_cli();
    test_m0_manifest_acceptance();

    std::cout << "rc_aot_x64_tests: " << passed << " passed, " << failed
              << " failed\n";
    std::filesystem::remove_all(g_root, error);
    return failed == 0 ? 0 : 1;
}
