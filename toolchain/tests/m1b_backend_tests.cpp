// M1B class/backend parity tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code and captured host output.  When a gcc-compatible
// assembler/link driver is available the same source is also built through the
// RunCodeCompiler `aot` CLI and executed natively.  The lowering turns class
// methods/constructors/destructors into hidden free functions with a leading
// `this` pointer, so the backends must execute them with no class-specific
// instruction or ABI.
//
// Negative cases pin the M1A access/const/exclusion diagnostics and the one
// M1B lowering restriction: a class local declared directly in a switch case
// is rejected because its destructor scope would be dynamic.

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

const std::vector<ExecCase>& exec_cases() {
    static const std::vector<ExecCase> cases = {
        {"m1b_ctor_overload_default",
R"RC(class C {
    int x;
    public {
        C() : x(1) { }
        C(int v) : x(v) { }
        C(int a, int b) : x(a + b) { }
        int get() const { return x; }
    }
}
int main() { C a; C b(7); C c(2, 5); return a.get() + b.get() + c.get(); }
)RC",
         15, {}},

        {"m1b_member_init_declaration_order_const",
R"RC(class C {
    const int x;
    int y;
    public {
        C(int a) : y(a * 2), x(a) { }
        int sum() const { return x + y; }
    }
}
int main() { C c(3); return c.sum(); }
)RC",
         9, {}},

        {"m1b_this_bare_members",
R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        void set(int v) { this->x = v; }
        int get() const { return x; }
    }
}
int main() { C c(1); c.set(8); return c.get(); }
)RC",
         8, {}},

        {"m1b_method_overloads_chain",
R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
        int twice() const { return get() * 2; }
        int add(int a) const { return x + a; }
        int add(int a, int b) const { return x + a + b; }
    }
}
int main() { C c(4); return c.twice() + c.add(1) + c.add(1, 2) - 8; }
)RC",
         12, {}},

        {"m1b_struct_param_return",
R"RC(struct Pair { int a; int b; }
class M {
    int base;
    public {
        M(int b) : base(b) { }
        Pair make(int x) const { Pair p = { base + x, base * x }; return p; }
        int sum(Pair p) const { return p.a + p.b; }
    }
}
int main() { M m(3); Pair p = m.make(4); return m.sum(p); }
)RC",
         19, {}},

        {"m1b_reference_return",
R"RC(class M {
    int x;
    public {
        M() : x(1) { }
        int& cell() { return x; }
        int get() const { return x; }
    }
}
int main() { M m; m.cell() = 9; return m.get(); }
)RC",
         9, {}},

        {"m1b_dtor_nested_blocks",
R"RC(int log = 0;
class Tr {
    int id;
    public {
        Tr(int i) : id(i) { }
        ~Tr() { log = log * 10 + id; }
    }
}
int main() { { Tr a(1); { Tr b(2); } Tr c(3); } return log; }
)RC",
         231, {}},

        {"m1b_dtor_return_value_first",
R"RC(int log = 0;
class Tr {
    int id;
    public {
        Tr(int i) : id(i) { }
        ~Tr() { log = log * 10 + id; }
    }
}
int helper() { Tr a(1); Tr b(2); return 7; }
int main() { int r = helper(); if (r == 7 && log == 21) { return 5; } return 0; }
)RC",
         5, {}},

        {"m1b_dtor_continue_break_order",
R"RC(int log = 0;
class Tr {
    int id;
    public {
        Tr(int i) : id(i) { }
        ~Tr() { log = log * 10 + id; }
    }
}
int main() {
    for (int i = 0; i < 3; i++) {
        Tr t(i + 1);
        if (i == 1) { continue; }
        if (i == 2) { break; }
    }
    return log;
}
)RC",
         123, {}},

        {"m1b_dtor_for_init_scope",
R"RC(int log = 0;
class Tr {
    int id;
    public {
        Tr(int i) : id(i) { }
        ~Tr() { log = log * 10 + id; }
    }
}
int main() {
    for (Tr init(9); false; ) { }
    return log;
}
)RC",
         9, {}},

        {"m1b_dtor_switch_break",
R"RC(int log = 0;
class Tr {
    int id;
    public {
        Tr(int i) : id(i) { }
        ~Tr() { log = log * 10 + id; }
    }
}
int main() {
    int x = 2;
    {
        switch (x) {
            case 2: { Tr t(2); break; }
            default: { break; }
        }
        Tr after(3);
    }
    return log;
}
)RC",
         23, {}},

        {"m1b_method_recursion",
R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
        int twice() const { return get() * 2; }
        int fact(int n) const { if (n <= 1) { return 1; } return n * fact(n - 1); }
    }
}
int main() { C c(5); return c.fact(4) + c.twice(); }
)RC",
         34, {}},

        {"m1b_struct_array_fields",
R"RC(struct P { int a; int b; }
class C {
    P p;
    int[2] arr;
    public {
        C(int v) { p.a = v; p.b = v + 1; arr[0] = v * 2; arr[1] = v * 3; }
        int sum() const { return p.a + p.b + arr[0] + arr[1]; }
    }
}
int main() { C c(3); return c.sum(); }
)RC",
         22, {}},

        {"m1b_pointer_field",
R"RC(class C {
    int* p;
    public {
        C(int* q) : p(q) { }
        int get() const { return *p; }
    }
}
int main() { int x = 7; C c(&x); return c.get(); }
)RC",
         7, {}},

        {"m1b_empty_class_ctor_dtor",
R"RC(int log = 0;
class C {
    public {
        C() { log = log + 1; }
        ~C() { log = log + 2; }
    }
}
int main() { { C c; } return log; }
)RC",
         3, {}},

        {"m1b_namespace_class",
R"RC(int log = 0;
namespace N {
    class Tr {
        int id;
        public {
            Tr(int i) : id(i) { }
            ~Tr() { log = log * 10 + id; }
            int get() const { return id; }
        }
    }
}
int main() { { N::Tr t(4); } return log; }
)RC",
         4, {}},

        {"m1b_const_object_const_method",
R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
        int pick() { return 1; }
        int pick() const { return 2; }
    }
}
int main() { const C a(6); C b(1); return a.get() + b.pick() * 10 + a.pick(); }
)RC",
         18, {}},

        {"m1b_class_local_in_method",
R"RC(int log = 0;
class Tr {
    int id;
    public {
        Tr(int i) : id(i) { }
        ~Tr() { log = log * 10 + id; }
    }
}
class Host {
    public {
        int run() { Tr a(1); { Tr b(2); } Tr c(3); return 0; }
    }
}
int main() { Host h; h.run(); return log; }
)RC",
         231, {}},

        {"m1b_ctor_reference_parameter",
R"RC(class C {
    int x;
    public {
        C(int& r) : x(r) { }
        int get() const { return x; }
    }
}
int main() { int y = 8; C c(y); return c.get(); }
)RC",
         8, {}},

        {"m1b_method_reference_parameter",
R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        void set(int& out) const { out = x; }
    }
}
int main() { int y = 0; C c(5); c.set(y); return y; }
)RC",
         5, {}},

        {"m1b_sizeof_class",
R"RC(struct P { int a; int b; }
class C {
    char c;
    int x;
    P p;
    public {
        int get() const { return (int)sizeof(C); }
    }
}
int main() { C c; return c.get(); }
)RC",
         16, {}},

        {"m1b_print_in_method",
R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { print(x); return x; }
    }
}
int main() { C c(7); return c.get(); }
)RC",
         7, {7}},

        {"m1b_ctor_method_nested_calls",
R"RC(int log = 0;
class Tr {
    int id;
    public {
        Tr(int i) : id(i) { }
        ~Tr() { log = log * 10 + id; }
    }
}
class M {
    int x;
    public {
        M(int v) : x(v) { }
        int run(int k) const { Tr a(1); if (k > 0) { Tr b(2); return x + k; } Tr c(3); return 0; }
    }
}
int main() { M m(4); int r = m.run(5); if (r != 9) { return 0; } return log; }
)RC",
         21, {}},

        {"m1b_dtor_return_from_for_scopes",
R"RC(int log = 0;
class Tr {
    int id;
    public {
        Tr(int i) : id(i) { }
        ~Tr() { log = log * 10 + id; }
    }
}
int f() { for (Tr init(9); true; ) { Tr t(1); return 5; } return 0; }
int main() { int r = f(); if (r != 5) { return 0; } return log; }
)RC",
         19, {}},

        {"m1b_struct_return_while_dtor_runs",
R"RC(int log = 0;
struct P { int a; int b; }
class Tr {
    int id;
    public {
        Tr(int i) : id(i) { }
        ~Tr() { log = log * 10 + id; }
    }
}
P f() { Tr t(1); P p = { 4, 5 }; return p; }
int main() { P r = f(); return r.a + r.b + log; }
)RC",
         10, {}},

        {"m1b_implicit_default_ctor_dtor",
R"RC(int log = 0;
class C {
    int x;
    public {
        ~C() { log = log + 1; }
        int get() const { return x; }
    }
}
int main() { { C c; c.x = 3; } return log; }
)RC",
         1, {}},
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
// Negative cases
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

struct LoweringRejectCase {
    const char* name;
    const char* source;
};

void run_lowering_reject_case(const LoweringRejectCase& test) {
    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    const bool compiled = compiler.compile(test.source, program, diagnostics, true);
    CHECK(compiled);
    if (!compiled) {
        std::cerr << test.name << ": compile failed:\n"
                  << diagnostics.format("<test>") << '\n';
        return;
    }
    rc::HostTable hosts = rc::defaultHostTable();
    rcif::RcifFile file;
    rc::Diagnostics lowering_diagnostics;
    const bool lowered = rc::lower_to_rcif(program, hosts, file,
                                           lowering_diagnostics);
    const std::string formatted = lowering_diagnostics.format("<test>");
    CHECK(!lowered);
    CHECK(formatted.find("E_LOWER_UNSUPPORTED") != std::string::npos);
    if (lowered || formatted.find("E_LOWER_UNSUPPORTED") == std::string::npos) {
        std::cerr << test.name << ": expected E_LOWER_UNSUPPORTED, got:\n"
                  << formatted << '\n';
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
        std::cerr << "rc_m1b_backend_tests: no gcc-compatible driver found; "
                     "native AOT execution is skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_m1b_backend_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }

    const std::vector<CompileErrorCase> compile_errors = {
        {"m1b_private_field",
         "class C { private { int x; } public { C(int v) { } } } "
         "int main() { C c(1); return c.x; }",
         "E_SEMA_ACCESS"},
        {"m1b_private_method",
         "class C { private { int hidden() const { return 1; } } public { C(int v) { } } } "
         "int main() { C c(1); return c.hidden(); }",
         "E_SEMA_ACCESS"},
        {"m1b_private_ctor",
         "class C { private { C() : x(1) { } } int x; public { C(int v) : x(v) { } } } "
         "int main() { C c; return 0; }",
         "E_SEMA_ACCESS"},
        {"m1b_private_dtor",
         "class C { private { ~C() { } } public { C(int v) : x(v) { } } int x; } "
         "int main() { C c(1); return 0; }",
         "E_SEMA_ACCESS"},
        {"m1b_const_object_nonconst_method",
         "class C { int x; public { C(int v) : x(v) { } void inc() { x = x + 1; } } } "
         "int main() { const C c(1); c.inc(); return 0; }",
         "E_SEMA_CONST_METHOD"},
        {"m1b_const_field_write",
         "class C { int x; public { C(int v) : x(v) { } } } "
         "int main() { const C c(1); c.x = 2; return 0; }",
         "E_SEMA_ASSIGN_CONST"},
        {"m1b_const_method_write",
         "class C { int x; public { C(int v) : x(v) { } void bad() const { x = 1; } } } "
         "int main() { C c(1); return 0; }",
         "E_SEMA_ASSIGN_CONST"},
        {"m1b_class_param",
         "class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; }",
         "E_SEMA_PARAM_ARRAY"},
        {"m1b_class_return",
         "class C { int x; } C[2] f() { return 0; } int main() { return 0; }",
         "E_SEMA_CLASS_RETURN"},
        // M1D-B2b accepts class-array fields inside structs now; the former
        // class-field rejection stays as a class-array rvalue-reference
        // parameter rejection.
        {"m1b_class_array_param",
         "class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; }",
         "E_SEMA_PARAM_ARRAY"},
        // M1D-B2b accepts default-constructed class array globals; copy
        // initialization of a class array remains rejected.
        {"m1b_class_global_array",
         "class C { int x; } C[2] g = { {} }; int main() { return 0; }",
         "E_SEMA_CLASS_INIT"},
        {"m1b_class_array_copy_init",
         "class C { int x; } int main() { C[2] a = { {} }; return 0; }",
         "E_SEMA_CLASS_INIT"},
        {"m1b_inheritance",
         "class A { int x; } class B { int y; } class C : A, B { int z; } "
         "int main() { return 0; }",
         "E_PARSE_UNSUPPORTED_INHERITANCE"},
        {"m1b_new_array_arguments",
         "class C { int x; public { void f() { int* p = new int[2](1); } } } "
         "int main() { return 0; }",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
    };
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    const std::vector<LoweringRejectCase> lowering_rejections = {
        {"m1b_switch_case_class_local",
         "class C { int x; public { C() : x(1) { } int get() const { return x; } } }\n"
         "int main() { switch (1) { case 1: C c; break; default: break; } return 0; }\n"},
    };
    for (const LoweringRejectCase& test : lowering_rejections) {
        run_lowering_reject_case(test);
    }

    std::cout << "rc_m1b_backend_tests: " << passed << " passed, " << failed
              << " failed\n";
    std::filesystem::remove_all(g_root, error);
    return failed == 0 ? 0 : 1;
}
