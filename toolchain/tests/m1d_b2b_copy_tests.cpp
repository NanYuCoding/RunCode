// M1D-B2b local same-type class copy initialization and default copy
// assignment backend parity tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code. When a gcc-compatible assembler/link driver is
// available the same source is also built through the RunCodeCompiler `aot`
// CLI and executed natively.
//
// The slice covers local `C b = a;` / `C b(a);` copy initialization and
// memberwise `b = a;` copy assignment for same-type local class objects,
// including class-array elements as natural lvalues. A user-declared copy
// constructor C(const C&) (or C(C&)) is selected with the existing
// constructor overload rules; otherwise the implicit memberwise copy is
// lowered as an explicit field-by-field copy of the same static class type.
// Neither path runs a default constructor. Normal destructor registration,
// virtual class ids, base/derived field chains, const-field copy
// initialization, pointer shallow copy, aggregate fields and self-assignment
// are covered. Class fields/parameters/returns, whole class-array copies,
// different-type/slicing copies and user operator= remain outside the slice;
// module-scope class copy initialization is covered by
// rc_m1d_b2b_globalcopy_tests.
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

rc::ExecutionResult run_vm(const Pipeline& pipeline) {
    rc::D37VM vm(pipeline.loaded);
    return vm.run("main");
}

rc::ExecutionResult run_jit(const Pipeline& pipeline) {
    rc::D37JIT jit(pipeline.loaded);
    return jit.run("main");
}

rc::ExecutionResult run_interpreter(const Pipeline& pipeline) {
    rc::Interpreter interpreter(pipeline.program, pipeline.hosts);
    return interpreter.run();
}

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

struct ExecCase {
    const char* name;
    const char* source;
    int expected_exit;
};

const std::vector<ExecCase>& exec_cases() {
    static const std::vector<ExecCase> cases = {
        {"m1dbc_copy_init_same_type_independent",
         R"RC(class C {
    int x;
    int y;
    public {
        C() : x(1), y(2) { }
        int getx() const { return x; }
        int gety() const { return y; }
        void setx(int v) { x = v; }
    }
}
int main() {
    C a;
    C b = a;
    a.setx(9);
    if (b.getx() != 1) { return 1; }
    if (b.gety() != 2) { return 2; }
    b.setx(7);
    if (a.getx() != 9) { return 3; }
    if (b.getx() != 7) { return 4; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_direct_init_parentheses",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
int main() {
    C a(5);
    C b(a);
    a.set(9);
    if (b.get() != 5) { return 1; }
    b.set(6);
    if (a.get() != 9) { return 2; }
    if (b.get() != 6) { return 3; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_assignment_local",
         R"RC(class C {
    int x;
    public {
        C() : x(1) { }
        C(int v) : x(v) { }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
int main() {
    C a(3);
    C b(4);
    b = a;
    if (b.get() != 3) { return 1; }
    a.set(8);
    if (b.get() != 3) { return 2; }
    b.set(7);
    if (a.get() != 8) { return 3; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_array_element_lvalues",
         R"RC(class C {
    int x;
    public {
        C() : x(0) { }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
int main() {
    C[2] a;
    a[0].set(5);
    a[1].set(7);
    C b = a[0];
    a[1] = a[0];
    C c = a[1];
    if (b.get() != 5) { return 1; }
    if (a[1].get() != 5) { return 2; }
    if (c.get() != 5) { return 3; }
    if (a[0].get() != 5) { return 4; }
    a[0].set(9);
    if (b.get() != 5) { return 5; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_const_source_and_const_field",
         R"RC(class C {
    const int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
    }
}
int main() {
    C a(6);
    const C& r = a;
    C b = r;
    const C d(7);
    C e = d;
    if (b.get() != 6) { return 1; }
    if (e.get() != 7) { return 2; }
    if (a.get() != 6) { return 3; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_user_copy_ctor_and_assignment",
         R"RC(int copy_calls;
class C {
    int x;
    public {
        C(int v) : x(v) { }
        C(const C& other) : x(other.x + 100) {
            copy_calls = copy_calls + 1;
        }
        int get() const { return x; }
    }
}
int main() {
    C a(5);
    C b = a;
    C c(a);
    if (b.get() != 105) { return 1; }
    if (c.get() != 105) { return 2; }
    if (copy_calls != 2) { return 3; }
    C d(0);
    d = a;
    if (d.get() != 5) { return 4; }
    if (copy_calls != 2) { return 5; }
    if (a.get() != 5) { return 6; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_implicit_does_not_run_default_ctor",
         R"RC(int default_calls;
class C {
    int x;
    public {
        C() : x(1) { default_calls = default_calls + 1; }
        int get() const { return x; }
    }
}
int main() {
    C a;
    int before = default_calls;
    C b = a;
    if (b.get() != 1) { return 1; }
    if (default_calls != before) { return 2; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_base_derived_virtual_class_id",
         R"RC(class B {
    int x;
    public {
        B() : x(1) { }
        virtual int f() const { return x; }
        int getx() const { return x; }
        void setx(int v) { x = v; }
    }
}
class D : public B {
    int y;
    public {
        D() : y(2) { }
        int f() const override { return 10 + y; }
        int gety() const { return y; }
        void sety(int v) { y = v; }
    }
}
int main() {
    D d;
    D e = d;
    d.setx(7);
    d.sety(8);
    if (e.f() != 12) { return 1; }
    if (e.getx() != 1) { return 2; }
    if (e.gety() != 2) { return 3; }
    e.sety(5);
    if (e.f() != 15) { return 4; }
    if (d.gety() != 8) { return 5; }
    if (d.f() != 18) { return 6; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_pointer_shallow_and_aggregate_fields",
         R"RC(struct S { int a; int b; }
class C {
    S s;
    int[2] arr;
    int* p;
    int v;
    public {
        C() : p(nullptr), v(7) {
            s.a = 1;
            s.b = 2;
            arr[0] = 3;
            arr[1] = 4;
        }
        int geta() const { return s.a; }
        int getb() const { return s.b; }
        int get0() const { return arr[0]; }
        int get1() const { return arr[1]; }
        int getv() const { return v; }
        void seta(int x) { s.a = x; }
        void setarr(int x) { arr[0] = x; }
    }
}
int main() {
    C a;
    int target = 9;
    a.p = &target;
    C b = a;
    a.seta(50);
    a.setarr(60);
    if (b.geta() != 1) { return 1; }
    if (b.getb() != 2) { return 2; }
    if (b.get0() != 3) { return 3; }
    if (b.get1() != 4) { return 4; }
    if (b.getv() != 7) { return 5; }
    if (a.geta() != 50) { return 6; }
    if (a.get0() != 60) { return 7; }
    if (b.p == nullptr) { return 8; }
    if (b.p != a.p) { return 9; }
    *b.p = 77;
    if (target != 77) { return 10; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_reference_field_binding",
         R"RC(class B {
    int v;
    public {
        B() : v(1) { }
        int get() const { return v; }
        void set(int x) { v = x; }
    }
}
class C {
    B& r;
    public {
        C(B& b) : r(b) { }
        int get() const { return r.get(); }
        void set(int x) { r.set(x); }
    }
}
int main() {
    B b;
    C a(b);
    C c = a;
    b.set(9);
    if (c.get() != 9) { return 1; }
    if (a.get() != 9) { return 2; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_self_assignment",
         R"RC(class C {
    int x;
    public {
        C() : x(4) { }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
int main() {
    C a;
    a.set(9);
    a = a;
    if (a.get() != 9) { return 1; }
    C[2] arr;
    arr[0].set(3);
    arr[1].set(5);
    arr[0] = arr[0];
    arr[1] = arr[1];
    if (arr[0].get() != 3) { return 2; }
    if (arr[1].get() != 5) { return 3; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_assignment_preserves_target_class_id",
         R"RC(class B {
    int x;
    public {
        B() : x(1) { }
        virtual int f() const { return 1; }
        int getx() const { return x; }
        void setx(int v) { x = v; }
    }
}
class D : public B {
    int y;
    public {
        D() : y(2) { }
        int f() const override { return 2; }
        int gety() const { return y; }
    }
}
int main() {
    D d;
    B other;
    other.setx(7);
    B& r = d;
    r = other;
    if (r.f() != 2) { return 1; }
    if (d.gety() != 2) { return 2; }
    if (r.getx() != 7) { return 3; }
    return 0;
}
)RC",
         0},
        {"m1dbc_copy_destructor_registration",
         R"RC(int destroyed;
class C {
    int x;
    public {
        C() : x(3) { }
        ~C() { destroyed = destroyed + 1; }
        int get() const { return x; }
    }
}
int main() {
    destroyed = 0;
    {
        C a;
        C b = a;
        if (b.get() != 3) { return 1; }
        if (destroyed != 0) { return 2; }
    }
    if (destroyed != 2) { return 3; }
    {
        C[2] arr;
        arr[0] = arr[1];
        if (destroyed != 2) { return 4; }
    }
    if (destroyed != 4) { return 5; }
    return 0;
}
)RC",
         0},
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

    const rc::ExecutionResult interp = run_interpreter(pipeline);
    const rc::ExecutionResult vm = run_vm(pipeline);
    const rc::ExecutionResult jit = run_jit(pipeline);
    CHECK(interp.ok);
    CHECK(vm.ok);
    CHECK(jit.ok);
    if (!interp.ok || !vm.ok || !jit.ok) {
        std::cerr << label << ": interpreter/vm/jit runtime failure\n";
        if (!interp.ok) {
            std::cerr << " interpreter: " << interp.error_code << ": "
                      << interp.error_message << '\n';
        }
        if (!vm.ok) {
            std::cerr << " vm: " << vm.error_code << ": "
                      << vm.error_message << '\n';
        }
        if (!jit.ok) {
            std::cerr << " jit: " << jit.error_code << ": "
                      << jit.error_message << '\n';
        }
    }
    CHECK(interp.exit_code == test.expected_exit);
    CHECK(vm.exit_code == test.expected_exit);
    CHECK(jit.exit_code == test.expected_exit);
    CHECK(vm.exit_code == interp.exit_code);
    CHECK(jit.exit_code == interp.exit_code);
    if (interp.exit_code != test.expected_exit ||
        vm.exit_code != test.expected_exit ||
        jit.exit_code != test.expected_exit) {
        std::cerr << label << ": expected exit " << test.expected_exit
                  << ", got interp=" << interp.exit_code
                  << " vm=" << vm.exit_code
                  << " jit=" << jit.exit_code << '\n';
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
    if (run.exit_code != static_cast<unsigned long>(test.expected_exit)) {
        std::cerr << label << ": AOT native expected exit " << test.expected_exit
                  << ", got exit " << run.exit_code << '\n';
    }
}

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
        std::cerr << "rc_m1d_b2b_copy_tests: no gcc-compatible driver found; "
                     "native AOT execution is skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_m1d_b2b_copy_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }

    const std::vector<CompileErrorCase> compile_errors = {
        // Different-type/slicing copy initialization and assignment stay
        // rejected: the copy paths above are same-static-type only.
        {"m1dbc_slicing_init_rejected",
         R"RC(class B { int x; } class D : public B { int y; } int main() { D d; B b = d; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbc_slicing_direct_init_rejected",
         R"RC(class B { int x; public { B() : x(0) { } B(const B& o) : x(o.x) { } } } class D : public B { int y; } int main() { D d; B b(d); return 0; })RC",
         "E_SEMA_CLASS_COPY"},
        {"m1dbc_different_class_assign_rejected",
         R"RC(class B { int x; } class D : public B { int y; } int main() { D d; B b; b = d; return 0; })RC",
         "E_SEMA_CLASS_ASSIGN"},
        {"m1dbc_const_target_assign_rejected",
         R"RC(class C { int x; public { C() : x(1) { } } } int main() { const C c; C d; c = d; return 0; })RC",
         "E_SEMA_ASSIGN_CONST"},
        {"m1dbc_const_field_assign_rejected",
         R"RC(class C { const int x; public { C() : x(1) { } } } int main() { C a; C b; b = a; return 0; })RC",
         "E_SEMA_ASSIGN_CONST"},
        // Whole class-array copy initialization/assignment stays rejected.
        {"m1dbc_class_array_init_rejected",
         R"RC(class C { int x; } int main() { C[2] a = { {} }; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbc_class_array_assign_rejected",
         R"RC(class C { int x; public { C() : x(1) { } } } int main() { C[2] a; C[2] b; b = a; return 0; })RC",
         "E_SEMA_CLASS_ASSIGN"},
        // Global class copy initialization is supported only for a same-type
        // source object that is already constructed at module scope. These
        // two cases pin the still-rejected global forms: a different-type
        // (slicing) source and a pointer-rooted source whose target has no
        // declaration order guarantee.
        {"m1dbc_global_slicing_copy_init_rejected",
         R"RC(class B { int x; } class D : public B { int y; } D gd; B gb = gd; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbc_global_pointer_source_copy_init_rejected",
         R"RC(class C { int x; } C g1; C* p = &g1; C g2(*p); int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        // Class objects by value in parameters/returns/fields are still
        // outside this slice.
        {"m1dbc_class_param_by_value_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1dbc_class_return_by_value_rejected",
         R"RC(class C { int x; } C[2] f() { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
        // M1D-B2b accepts class-array fields inside structs now; the former
        // class-field rejection stays as a class-array rvalue-reference
        // parameter rejection.
        {"m1dbc_class_field_by_value_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        // M1D-B2b: `= delete` is now accepted for the copy/move constructor
        // and copy/move assignment; selecting a deleted copy constructor is a
        // semantic error. The free operator[] spelling stays rejected after
        // phase 2a added the member operator[].
        {"m1dbc_copy_ctor_delete_use_rejected",
         R"RC(class C { int x; public { C() { } C(const C& other) = delete; } } int main() { C a; C b(a); return 0; })RC",
         "E_SEMA_DELETED_FUNCTION"},
        {"m1dbc_general_operator_unsupported",
         R"RC(class C { int x; } C& operator[](C& a, const C& other) { return a; } int main() { return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
    };
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    std::error_code cleanup_error;
    std::filesystem::remove_all(g_root, cleanup_error);

    std::cout << "M1D-B2b class-copy parity tests: " << passed << " checks passed"
              << (failed == 0 ? "" : ", ") << (failed == 0 ? "" : std::to_string(failed) + " failed")
              << '\n';
    return failed == 0 ? 0 : 1;
}
