// M1D-B2b heap class arrays (`new C[n]`) backend parity tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code and captured host output. When a gcc-compatible
// assembler/link driver is available the same source is also built through the
// RunCodeCompiler `aot` CLI and executed natively. Runtime-error cases compare
// the stable error code across the interpreter, VM and JIT and check the
// native AOT diagnostic/exit status.
//
// This slice implements `new C[n]` for class element types and the unified
// class-pointer `delete`: D17 NewArray accepts a class element type and D17
// Delete reads the live allocation length through the additive D17
// ArrayLength/D37 ARRAY_LENGTH instruction (NEW_OBJECT length 1, NEW_ARRAY
// runtime count), destroys the elements in reverse index order with the
// static/virtual destructor rules of a single object, then frees. The
// interpreter uses the heap array storage's live element count for the same
// behavior. `delete[]` remains a parse error, and class copies, class
// by-value parameters/returns, class-array rvalue-reference parameters,
// class-array returns and struct class-array fields remain excluded.
#include "rc/backend/d37_backend.hpp"
#include "rc/backend/d37_verifier.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/rcif.hpp"
#include "rc/runner/d37_jit.hpp"
#include "rc/runner/d37_vm.hpp"
#include "rc/runner/interpreter.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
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

// ---------------------------------------------------------------------------
// Real pipeline helper
// ---------------------------------------------------------------------------

struct Pipeline {
    rc::HostTable hosts = rc::defaultHostTable();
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
    bool compile_ok = false;
    bool lower_ok = false;
    bool backend_ok = false;
    bool emit_ok = false;
    bool load_ok = false;
};

Pipeline build_pipeline(const std::string& source) {
    Pipeline result;
    rc::Compiler compiler(result.hosts);
    result.compile_ok = compiler.compile(source, result.program,
                                         result.compile_diagnostics, true);
    if (!result.compile_ok) return result;
    result.lower_ok = rc::lower_to_rcif(result.program, result.hosts,
                                        result.file,
                                        result.lowering_diagnostics);
    if (!result.lower_ok) return result;
    result.backend_ok = backend::lower_to_d37(result.file, result.module,
                                              result.backend_diagnostics);
    if (!result.backend_ok) return result;
    result.emit_ok = backend::emit_rcs_container(result.module, result.container,
                                                 result.emitter_diagnostics);
    if (!result.emit_ok) return result;
    result.load_ok = backend::load_and_link_rcs(result.container, result.loaded,
                                                result.loader_diagnostics);
    return result;
}

void dump_pipeline_errors(const Pipeline& pipeline, const std::string& label,
                          const std::string& source) {
    std::cerr << label << ": pipeline failed:\n"
              << pipeline.compile_diagnostics.format("<test>")
              << pipeline.lowering_diagnostics.format("<test>")
              << pipeline.backend_diagnostics.format("<test>")
              << pipeline.emitter_diagnostics.format("<test>")
              << pipeline.loader_diagnostics.format("<test>")
              << "source:\n" << source << '\n';
}

struct Outcome {
    rc::ExecutionResult result;
    std::vector<int64_t> prints;
};

Outcome run_vm(const Pipeline& pipeline) {
    Outcome outcome;
    rc::D37VM vm(pipeline.loaded, [&outcome](int64_t value) {
        outcome.prints.push_back(value);
    });
    outcome.result = vm.run("main");
    return outcome;
}

Outcome run_jit(const Pipeline& pipeline) {
    Outcome outcome;
    rc::D37JIT jit(pipeline.loaded, [&outcome](int64_t value) {
        outcome.prints.push_back(value);
    });
    outcome.result = jit.run("main");
    return outcome;
}

Outcome run_interpreter(const Pipeline& pipeline) {
    Outcome outcome;
    rc::Interpreter interpreter(pipeline.program, pipeline.hosts,
                                [&outcome](int64_t value) {
                                    outcome.prints.push_back(value);
                                });
    outcome.result = interpreter.run();
    return outcome;
}

std::string join_prints(const std::vector<int64_t>& prints) {
    std::string text;
    for (std::size_t i = 0; i < prints.size(); ++i) {
        if (i != 0) text += ",";
        text += std::to_string(prints[i]);
    }
    return text;
}

// ---------------------------------------------------------------------------
// Process execution (Windows only; the AOT native path is Windows x64)
// ---------------------------------------------------------------------------

struct ProcessResult {
    bool started = false;
    unsigned long exit_code = 0;
    std::string output;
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

#else

ProcessResult run_capture(const std::string&, const std::vector<std::string>&) {
    return ProcessResult{};
}

#endif

bool parse_prints(const std::string& output, std::vector<int64_t>& prints) {
    std::istringstream input(output);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        try {
            std::size_t used = 0;
            const long long value = std::stoll(line, &used, 10);
            if (used != line.size()) return false;
            prints.push_back(static_cast<int64_t>(value));
        } catch (...) {
            return false;
        }
    }
    return true;
}

// Collects lines that are exactly a signed decimal integer; non-numeric output
// (for example the AOT runtime diagnostic) is ignored. Runtime-error cases use
// this to assert that no destructor print escaped before the error report.
std::vector<int64_t> numeric_output_lines(const std::string& output) {
    std::vector<int64_t> prints;
    std::istringstream input(output);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        try {
            std::size_t used = 0;
            const long long value = std::stoll(line, &used, 10);
            if (used == line.size()) prints.push_back(static_cast<int64_t>(value));
        } catch (...) {
        }
    }
    return prints;
}

// ---------------------------------------------------------------------------
// Test registry
// ---------------------------------------------------------------------------

std::string g_compiler_cli;
std::string g_gcc;
std::filesystem::path g_root;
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

std::filesystem::path write_source(const std::string& label,
                                   const std::string& source) {
    const int index = ++g_counter;
    const std::filesystem::path path =
        g_root / (label + "_" + std::to_string(index) + ".rc");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    CHECK(static_cast<bool>(output));
    if (output) output << source;
    return path;
}

std::filesystem::path output_path(const std::string& label, const char* suffix) {
    const int index = ++g_counter;
    return g_root / (label + "_" + std::to_string(index) + suffix);
}

// ---------------------------------------------------------------------------
// Positive executable cases
// ---------------------------------------------------------------------------

struct ExecCase {
    const char* name;
    const char* source;
    int expected_exit;
    std::vector<int64_t> expected_prints;
};

// ---------------------------------------------------------------------------
// M1D-B2b positive executable cases
// ---------------------------------------------------------------------------

const std::vector<ExecCase>& exec_cases() {
    static const std::vector<ExecCase> cases = {
        {"m1db2_new_class_array_literal_defaults",
         R"RC(class C {
    int x;
    public {
        C() : x(3) { }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
int main() {
    C* p = new C[3];
    print(p[0].get() + p[1].get() + p[2].get());
    p[1].set(9);
    print(p[0].x + p[1].x + p[2].x);
    delete p;
    return 0;
}
)RC",
         0, {9, 15}},
        {"m1db2_new_class_array_variable_count_and_reverse_dtor",
         R"RC(int seq = 0;
class C {
    int id;
    public {
        C() { id = seq; seq = seq + 1; print(100 + id); }
        ~C() { print(id); }
    }
}
int main() {
    int n = 3;
    C* p = new C[n];
    print(p[0].id + p[1].id + p[2].id);
    delete p;
    return 0;
}
)RC",
         0, {100, 101, 102, 3, 2, 1, 0}},
        {"m1db2_new_class_array_virtual_dispatch_and_dtor",
         R"RC(class B {
    public {
        virtual int f() const { return 1; }
        virtual ~B() { print(10); }
    }
}
class D : public B {
    public {
        int f() const override { return 2; }
        ~D() override { print(20); }
    }
}
int main() {
    D* p = new D[2];
    print(p[0].f() + p[1].f());
    delete p;
    return 0;
}
)RC",
         0, {4, 20, 10, 20, 10}},
        {"m1db2_new_derived_array_base_pointer_virtual_dtor",
         R"RC(class B {
    public {
        virtual int f() const { return 1; }
        virtual ~B() { print(10); }
    }
}
class D : public B {
    int y;
    public {
        D() : y(7) { }
        int f() const override { return y; }
        ~D() override { print(20); }
    }
}
int main() {
    D* d = new D[2];
    print(d[0].f() + d[1].f());
    B* p = d;
    delete p;
    return 0;
}
)RC",
         0, {14, 20, 10, 20, 10}},
        {"m1db2_new_derived_array_inherited_members",
         R"RC(class B {
    int b;
    public {
        B() : b(1) { }
        virtual int getb() const { return b; }
        virtual ~B() { }
    }
}
class D : public B {
    int y;
    public {
        D() : y(2) { }
        int gety() const { return y; }
    }
}
int main() {
    D* p = new D[2];
    print(p[0].getb() + p[0].gety());
    p[1].y = 5;
    print(p[1].gety());
    delete p;
    return 0;
}
)RC",
         0, {3, 5}},
        {"m1db2_new_class_array_base_pointer_nonvirtual_static_chain",
         R"RC(class B {
    public {
        ~B() { print(1); }
    }
}
int main() {
    B* p = new B[2];
    delete p;
    return 0;
}
)RC",
         0, {1, 1}},
        {"m1db2_new_class_array_null_delete",
         R"RC(class C {
    int x;
    public { C() : x(1) { } }
}
int main() {
    C* p = nullptr;
    delete p;
    delete nullptr;
    C* q = new C;
    delete q;
    C* r = nullptr;
    delete r;
    return 3;
}
)RC",
         3, {}},
        {"m1db2_new_class_array_zero_count",
         R"RC(class C {
    int id;
    public {
        C() { print(7); }
        ~C() { print(8); }
    }
}
int main() {
    int n = 0;
    C* p = new C[n];
    C* q = new C[0];
    delete p;
    delete q;
    return 0;
}
)RC",
         0, {}},
        {"m1db2_new_class_array_count_evaluated_once",
         R"RC(int calls = 0;
int count() {
    calls = calls + 1;
    print(50 + calls);
    return 2;
}
class C {
    int x;
    public { C() { x = 4; } }
}
int main() {
    C* p = new C[count()];
    print(calls);
    print(p[1].x);
    delete p;
    return 0;
}
)RC",
         0, {51, 1, 4}},
        {"m1db2_new_class_array_deleting_start_element_address",
         R"RC(int seq = 0;
class C {
    int id;
    public {
        C() { id = seq; seq = seq + 1; }
        ~C() { print(id); }
    }
}
int main() {
    C* p = new C[3];
    C* q = &p[0];
    delete q;
    return 0;
}
)RC",
         0, {2, 1, 0}},
        {"m1db2_new_class_array_repeated_alloc_delete",
         R"RC(int seq = 0;
class C {
    int id;
    public {
        C() { id = seq; seq = seq + 1; }
        ~C() { seq = seq - 1; }
    }
}
int main() {
    int total = 0;
    for (int i = 0; i < 100; ++i) {
        C* p = new C[2];
        total = total + p[0].id + p[1].id;
        delete p;
    }
    print(total);
    print(seq);
    return 0;
}
)RC",
         0, {100, 0}},
    };
    return cases;
}
void run_exec_case(const ExecCase& test) {
    const std::string label(test.name);
    Pipeline pipeline = build_pipeline(test.source);
    CHECK(pipeline.compile_ok);
    CHECK(pipeline.lower_ok);
    CHECK(pipeline.backend_ok);
    CHECK(pipeline.emit_ok);
    CHECK(pipeline.load_ok);
    if (!pipeline.compile_ok || !pipeline.lower_ok || !pipeline.backend_ok ||
        !pipeline.emit_ok || !pipeline.load_ok) {
        dump_pipeline_errors(pipeline, label, test.source);
        return;
    }

    rc::Diagnostics verify_diagnostics;
    const bool verified =
        backend::verify_loaded_program(pipeline.loaded, verify_diagnostics);
    CHECK(verified);
    if (!verified) {
        std::cerr << label << ": D37 verifier failed:\n"
                  << verify_diagnostics.format("<test>") << '\n';
    }

    const Outcome interp = run_interpreter(pipeline);
    const Outcome vm = run_vm(pipeline);
    const Outcome jit = run_jit(pipeline);
    CHECK(interp.result.ok);
    CHECK(vm.result.ok);
    CHECK(jit.result.ok);
    if (!interp.result.ok || !vm.result.ok || !jit.result.ok) {
        std::cerr << label << ": interpreter/vm/jit runtime failure\n";
        if (!interp.result.ok) {
            std::cerr << " interpreter: " << interp.result.error_code << ": "
                      << interp.result.error_message << '\n';
        }
        if (!vm.result.ok) {
            std::cerr << " vm: " << vm.result.error_code << ": "
                      << vm.result.error_message << '\n';
        }
        if (!jit.result.ok) {
            std::cerr << " jit: " << jit.result.error_code << ": "
                      << jit.result.error_message << '\n';
        }
    }
    CHECK(interp.result.exit_code == test.expected_exit);
    CHECK(vm.result.exit_code == test.expected_exit);
    CHECK(jit.result.exit_code == test.expected_exit);
    CHECK(vm.result.exit_code == interp.result.exit_code);
    CHECK(jit.result.exit_code == interp.result.exit_code);
    CHECK(vm.prints == test.expected_prints);
    CHECK(jit.prints == test.expected_prints);
    CHECK(interp.prints == test.expected_prints);
    if (interp.result.exit_code != test.expected_exit ||
        vm.result.exit_code != test.expected_exit ||
        jit.result.exit_code != test.expected_exit) {
        std::cerr << label << ": expected exit " << test.expected_exit
                  << ", got interp=" << interp.result.exit_code
                  << " vm=" << vm.result.exit_code
                  << " jit=" << jit.result.exit_code << '\n';
    }

    if (g_gcc.empty() || g_compiler_cli.empty()) return;
    const std::filesystem::path source_path = write_source(label, test.source);
    const std::filesystem::path exe_path = output_path(label, ".exe");
    const ProcessResult build =
        run_capture(g_compiler_cli, {"aot", source_path.string(),
                                     exe_path.string()});
    CHECK(build.started);
    CHECK(build.exit_code == 0);
    if (!build.started || build.exit_code != 0) {
        std::cerr << label << ": AOT build failed:\n" << build.output << '\n';
        return;
    }
    const ProcessResult run = run_capture(exe_path.string(), {});
    CHECK(run.started);
    CHECK(run.exit_code == static_cast<unsigned long>(test.expected_exit));
    std::vector<int64_t> prints;
    CHECK(parse_prints(run.output, prints));
    CHECK(prints == test.expected_prints);
    if (run.exit_code != static_cast<unsigned long>(test.expected_exit) ||
        prints != test.expected_prints) {
        std::cerr << label << ": AOT native expected exit " << test.expected_exit
                  << " prints [" << join_prints(test.expected_prints)
                  << "], got exit " << run.exit_code << " prints ["
                  << join_prints(prints) << "]\n";
    }
}

// ---------------------------------------------------------------------------
// Runtime-error cases
// ---------------------------------------------------------------------------

struct RuntimeErrorCase {
    const char* name;
    const char* source;
    const char* expected_code;
    // Host prints observed before the runtime error. In particular an invalid
    // class-pointer delete must fail before any destructor prints.
    std::vector<int64_t> expected_prints;
};

void run_runtime_error_case(const RuntimeErrorCase& test) {
    const std::string label(test.name);
    Pipeline pipeline = build_pipeline(test.source);
    CHECK(pipeline.compile_ok);
    CHECK(pipeline.lower_ok);
    CHECK(pipeline.backend_ok);
    CHECK(pipeline.emit_ok);
    CHECK(pipeline.load_ok);
    if (!pipeline.compile_ok || !pipeline.lower_ok || !pipeline.backend_ok ||
        !pipeline.emit_ok || !pipeline.load_ok) {
        dump_pipeline_errors(pipeline, label, test.source);
        return;
    }
    rc::Diagnostics verify_diagnostics;
    CHECK(backend::verify_loaded_program(pipeline.loaded, verify_diagnostics));

    const Outcome interp = run_interpreter(pipeline);
    const Outcome vm = run_vm(pipeline);
    const Outcome jit = run_jit(pipeline);
    CHECK(!interp.result.ok);
    CHECK(!vm.result.ok);
    CHECK(!jit.result.ok);
    CHECK(interp.result.error_code == test.expected_code);
    CHECK(vm.result.error_code == test.expected_code);
    CHECK(jit.result.error_code == test.expected_code);
    CHECK(interp.prints == test.expected_prints);
    CHECK(vm.prints == test.expected_prints);
    CHECK(jit.prints == test.expected_prints);
    if (interp.result.ok || vm.result.ok || jit.result.ok ||
        interp.result.error_code != test.expected_code ||
        vm.result.error_code != test.expected_code ||
        jit.result.error_code != test.expected_code ||
        interp.prints != test.expected_prints ||
        vm.prints != test.expected_prints ||
        jit.prints != test.expected_prints) {
        std::cerr << label << ": expected runtime error " << test.expected_code
                  << ", got interp=" << interp.result.error_code
                  << " vm=" << vm.result.error_code
                  << " jit=" << jit.result.error_code << '\n';
    }

    if (g_gcc.empty() || g_compiler_cli.empty()) return;
    const std::filesystem::path source_path = write_source(label, test.source);
    const std::filesystem::path exe_path = output_path(label, ".exe");
    const ProcessResult build =
        run_capture(g_compiler_cli, {"aot", source_path.string(),
                                     exe_path.string()});
    CHECK(build.started);
    CHECK(build.exit_code == 0);
    if (!build.started || build.exit_code != 0) {
        std::cerr << label << ": AOT build failed:\n" << build.output << '\n';
        return;
    }
    const ProcessResult run = run_capture(exe_path.string(), {});
    CHECK(run.started);
    CHECK(run.exit_code == 1);
    const std::string marker =
        std::string("runtime error[") + test.expected_code + "]";
    CHECK(run.output.find(marker) != std::string::npos);
    CHECK(numeric_output_lines(run.output) == test.expected_prints);
    if (run.exit_code != 1 || run.output.find(marker) == std::string::npos ||
        numeric_output_lines(run.output) != test.expected_prints) {
        std::cerr << label << ": AOT expected runtime error " << test.expected_code
                  << ", got exit " << run.exit_code << " output:\n"
                  << run.output << '\n';
    }
}

// ---------------------------------------------------------------------------
// Compile-error cases
// ---------------------------------------------------------------------------

struct CompileErrorCase {
    const char* name;
    const char* source;
    const char* expected_code;
};

void run_compile_error_case(const CompileErrorCase& test) {
    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    const bool compiled = compiler.compile(test.source, program, diagnostics, true);
    CHECK(!compiled);
    const std::string formatted = diagnostics.format("<test>");
    CHECK(formatted.find(test.expected_code) != std::string::npos);
    if (compiled || formatted.find(test.expected_code) == std::string::npos) {
        std::cerr << test.name << ": expected compile diagnostic "
                  << test.expected_code << ", got:\n" << formatted << '\n';
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2) g_compiler_cli = argv[1];
    if (argc >= 3) g_gcc = choose_gcc(argv[2]);
    if (!g_gcc.empty()) {
#ifdef _WIN32
        _putenv_s("RC_AOT_CC", g_gcc.c_str());
#endif
    } else {
        std::cerr << "rc_m1d_b2b_newclassarr_tests: no gcc-compatible driver found; "
                     "native AOT execution is skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_m1d_b2b_newclassarr_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }

    const std::vector<RuntimeErrorCase> runtime_errors = {
        {"m1db2_delete_local_class_pointer_runs_no_destructor",
         R"RC(class C {
    int x;
    public {
        ~C() { print(99); }
    }
}
int main() {
    C c;
    C* p = &c;
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE", {}},
        {"m1db2_double_delete_class_array",
         R"RC(int seq = 0;
class C {
    int id;
    public {
        C() { id = seq; seq = seq + 1; }
        ~C() { print(id); }
    }
}
int main() {
    C* p = new C[2];
    delete p;
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE", {1, 0}},
        {"m1db2_interior_delete_class_array_runs_no_destructor",
         R"RC(class C {
    int x;
    public {
        ~C() { print(77); }
    }
}
int main() {
    C* p = new C[3];
    C* q = &p[1];
    delete q;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE", {}},
        {"m1db2_delete_local_class_array_element_runs_no_destructor",
         R"RC(class C {
    int x;
    public {
        ~C() { print(88); }
    }
}
int main() {
    C[2] a;
    C* p = &a[0];
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE", {}},
        {"m1db2_negative_class_array_count",
         R"RC(class C {
    int x;
}
int main() {
    int n = -1;
    C* p = new C[n];
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_OUT_OF_MEMORY", {}},
        {"m1db2_class_array_allocation_too_large",
         R"RC(class C {
    int x;
}
int main() {
    C* p = new C[5000000];
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_OUT_OF_MEMORY", {}},
    };
    for (const RuntimeErrorCase& test : runtime_errors) {
        run_runtime_error_case(test);
    }

    const std::vector<CompileErrorCase> compile_errors = {
        {"m1db2_new_class_array_abstract_rejected",
         R"RC(class A {
    public {
        A() { }
        virtual int f() const = 0;
    }
}
int main() { A* p = new A[2]; return 0; }
)RC",
         "E_SEMA_ABSTRACT_CLASS"},
        {"m1db2_new_class_array_no_default_ctor_rejected",
         R"RC(class C {
    public { C(int x) { } }
}
int main() { C* p = new C[2]; return 0; }
)RC",
         "E_SEMA_CLASS_DEFAULT_CTOR"},
        {"m1db2_new_class_array_default_arg_ctor_only_rejected",
         R"RC(class C {
    public { C(int x = 1) { } }
}
int main() { C* p = new C[2]; return 0; }
)RC",
         "E_SEMA_CLASS_DEFAULT_CTOR"},
        {"m1db2_new_class_array_with_arguments_rejected",
         R"RC(class C {
    int x;
    public { C() { } }
}
int main() { C* p = new C[2](1); return 0; }
)RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        {"m1db2_delete_array_syntax_rejected",
         R"RC(class C { int x; }
int main() { C* p = new C[2]; delete[] p; return 0; }
)RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        {"m1db2_new_class_array_non_integer_count_rejected",
         R"RC(class C { int x; }
int main() { C* p = new C[2.5]; return 0; }
)RC",
         "E_SEMA_ARRAY_SIZE"},
        {"m1db2_new_const_class_array_rejected",
         R"RC(class C { int x; }
int main() { C* p = new const C[2]; return 0; }
)RC",
         "E_SEMA_NEW_TYPE"},
        {"m1db2_new_non_class_array_with_arguments_rejected",
         R"RC(int main() { int* p = new int[2](1); return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        // M1D-B2b accepts class-array fields inside structs now; the former
        // class-field rejection stays as a class-array rvalue-reference
        // parameter rejection.
        {"m1db2_class_array_field_still_rejected",
         R"RC(class C { int x; }
int take(C[2]&& a) { return 0; }
int main() { return 0; }
)RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1db2_new_class_array_no_element_count_rejected",
         R"RC(class C { int x; }
int main() { C* p = new C[ ]; return 0; }
)RC",
         "E_PARSE"},
    };
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    std::cout << "rc_m1d_b2b_newclassarr_tests: " << passed << " passed, " << failed
              << " failed\n";
    std::filesystem::remove_all(g_root, error);
    return failed == 0 ? 0 : 1;
}
