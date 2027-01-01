// M1D-B2b class-typed fields by value inside class objects: backend parity
// tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code. When a gcc-compatible assembler/link driver is
// available the same source is also built through the RunCodeCompiler `aot`
// CLI and executed natively.
//
// The slice covers non-array, non-reference class fields in classes:
// default construction through implicit and user constructors, explicit
// member initializer argument lists, base-then-field construction and
// field-then-base destruction order, inherited class fields, virtual-layout
// class fields and field access/method/virtual calls, pointer and reference
// binding to a field object, copy construction and copy assignment of the
// containing class (class fields use their own copy constructors when
// declared; assignment stays memberwise), const class fields, class fields in
// globals, fixed arrays, heap objects and class arrays, and the still-rejected
// forms (struct class fields including class-array fields, class by-value
// parameters/returns, no-default field classes, const-field assignment and a
// module-scope copy whose const source cannot bind a class field's non-const
// user copy constructor).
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
        {"m1dcf_default_constructed_fields",
         R"RC(int made;
class C {
    int x;
    public {
        C() : x(1) { made = made + 1; }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
class D {
    C c;
    public {
        D() { }
        int get() const { return c.get(); }
    }
}
class E { C c; }
int main() {
    made = 0;
    D d;
    if (made != 1) { return 1; }
    E e;
    if (made != 2) { return 2; }
    if (d.get() != 1) { return 3; }
    if (e.c.get() != 1) { return 4; }
    d.c.set(9);
    if (d.get() != 9) { return 5; }
    if (e.c.get() != 1) { return 6; }
    return 0;
}
)RC",
         0},
        {"m1dcf_explicit_member_initializer_arguments",
         R"RC(class P {
    int a;
    int b;
    public {
        P() : a(0), b(0) { }
        P(int x, int y) : a(x), b(y) { }
        int sum() const { return a + b; }
    }
}
class D {
    P p;
    public {
        D() : p(3, 4) { }
        int sum() const { return p.sum(); }
    }
}
int main() {
    D d;
    if (d.sum() != 7) { return 1; }
    P* q = &d.p;
    if (q->sum() != 7) { return 2; }
    P& r = d.p;
    if (r.sum() != 7) { return 3; }
    return 0;
}
)RC",
         0},
        {"m1dcf_ctor_dtor_order_base_fields",
         R"RC(int log;
class C {
    int id;
    public {
        C() : id(1) { log = log * 10 + 1; }
        C(int v) : id(v) { log = log * 10 + 2; }
        ~C() { log = log * 10 + 9; }
        int get() const { return id; }
    }
}
class B {
    public {
        B() { log = log * 10 + 3; }
        ~B() { log = log * 10 + 8; }
    }
}
class D : public B {
    C a;
    C b;
    public {
        D() : a(5), b() { log = log * 10 + 4; }
        ~D() { log = log * 10 + 7; }
    }
}
int main() {
    log = 0;
    {
        D d;
        if (d.a.get() != 5) { return 1; }
        if (d.b.get() != 1) { return 2; }
        if (log != 3214) { return 3; }
    }
    if (log != 32147998) { return 4; }
    return 0;
}
)RC",
         0},
        {"m1dcf_inherited_class_fields_and_access",
         R"RC(class P {
    int a;
    public {
        P() : a(6) { }
        P(int v) : a(v) { }
        int get() const { return a; }
    }
}
class B {
    P p;
    public {
        B() : p(3) { }
        int bsum() const { return p.get(); }
    }
}
class D : public B {
    P q;
    public {
        D() : q(4) { }
        int sum() const { return q.get() + bsum(); }
    }
}
int main() {
    D d;
    if (d.sum() != 7) { return 1; }
    B* bp = &d;
    if (bp->bsum() != 3) { return 2; }
    if (d.p.get() != 3) { return 3; }
    if (d.q.get() != 4) { return 4; }
    P& r = d.q;
    P temp(8);
    r = temp;
    if (d.q.get() != 8) { return 5; }
    return 0;
}
)RC",
         0},
        {"m1dcf_virtual_class_field",
         R"RC(class V {
    int x;
    public {
        V() : x(4) { }
        virtual int f() const { return x + 1; }
        int getx() const { return x; }
    }
}
class D {
    V v;
    public {
        D() : v() { }
        int call() const { return v.f() + v.getx(); }
    }
}
int main() {
    D d;
    if (d.call() != 9) { return 1; }
    V* p = &d.v;
    if (p->f() != 5) { return 2; }
    V& r = d.v;
    if (r.f() != 5) { return 3; }
    if (d.v.getx() != 4) { return 4; }
    return 0;
}
)RC",
         0},
        {"m1dcf_copy_containing_uses_field_copy_ctor",
         R"RC(int copies;
class Inner {
    int x;
    public {
        Inner(int v) : x(v) { }
        Inner(const Inner& o) : x(o.x + 100) { copies = copies + 1; }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
class Outer {
    Inner i;
    public {
        Outer() : i(5) { }
        int get() const { return i.get(); }
        void set(int v) { i.set(v); }
    }
}
int main() {
    copies = 0;
    Outer a;
    Outer b = a;
    if (copies != 1) { return 1; }
    if (b.get() != 105) { return 2; }
    Outer c;
    c = a;
    if (copies != 1) { return 3; }
    if (c.get() != 5) { return 4; }
    a.set(9);
    if (b.get() != 105) { return 5; }
    if (c.get() != 5) { return 6; }
    Outer d = b;
    if (copies != 2) { return 7; }
    if (d.get() != 205) { return 8; }
    return 0;
}
)RC",
         0},
        {"m1dcf_copy_containing_no_default_side_effect",
         R"RC(int made;
int copied;
class I {
    int x;
    public {
        I() : x(5) { made = made + 1; }
        I(int v) : x(v) { }
        I(const I& o) : x(o.x + 50) { copied = copied + 1; }
        int get() const { return x; }
    }
}
class O {
    I i;
    public {
        O() : i(2) { }
        int get() const { return i.get(); }
    }
}
int main() {
    made = 0;
    copied = 0;
    O a;
    if (made != 0) { return 1; }
    O b = a;
    if (copied != 1) { return 2; }
    if (b.get() != 52) { return 3; }
    if (made != 0) { return 4; }
    O c;
    c = a;
    if (copied != 1) { return 5; }
    if (c.get() != 2) { return 6; }
    return 0;
}
)RC",
         0},
        {"m1dcf_const_class_field_construction",
         R"RC(class I {
    const int x;
    public {
        I(int v) : x(v) { }
        int get() const { return x; }
    }
}
class O {
    const I i;
    public {
        O() : i(4) { }
        int get() const { return i.get(); }
    }
}
int main() {
    O a;
    O b = a;
    if (a.get() != 4) { return 1; }
    if (b.get() != 4) { return 2; }
    const I c(8);
    I d = c;
    if (d.get() != 8) { return 3; }
    return 0;
}
)RC",
         0},
        {"m1dcf_globals_arrays_heap_class_arrays",
         R"RC(int dtor;
class I {
    int x;
    public {
        I() : x(2) { }
        ~I() { dtor = dtor + 1; }
        int get() const { return x; }
    }
}
class O {
    I i;
    int y;
    public {
        O() : y(5) { }
        ~O() { dtor = dtor + 10; }
        int sum() const { return i.get() + y; }
    }
}
O g;
O[2] ga;
int main() {
    dtor = 0;
    if (g.sum() != 7) { return 1; }
    if (ga[0].sum() != 7) { return 2; }
    if (ga[1].sum() != 7) { return 3; }
    O[2] la;
    if (la[0].sum() != 7) { return 4; }
    if (la[1].sum() != 7) { return 5; }
    O* p = new O;
    if (p->sum() != 7) { return 6; }
    delete p;
    O* q = new O[2];
    if (q[0].sum() != 7) { return 7; }
    if (q[1].sum() != 7) { return 8; }
    delete q;
    if (dtor != 33) { return 9; }
    return 0;
}
)RC",
         0},
        {"m1dcf_virtual_field_copy_and_assignment",
         R"RC(class B {
    int x;
    public {
        B() : x(11) { }
        virtual int f() const { return x; }
        int getx() const { return x; }
    }
}
class O {
    B b;
    public {
        O() : b() { }
        B& ref() { return b; }
    }
}
int main() {
    O a;
    if (a.ref().f() != 11) { return 1; }
    O c = a;
    if (c.ref().f() != 11) { return 2; }
    O d;
    d = a;
    if (d.ref().f() != 11) { return 3; }
    if (a.ref().getx() != 11) { return 4; }
    return 0;
}
)RC",
         0},
        {"m1dcf_nested_class_field_chain",
         R"RC(class I {
    int x;
    public {
        I() : x(2) { }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
class M {
    I i;
    public {
        M() : i() { }
        I& inner() { return i; }
        int get() const { return i.get(); }
    }
}
class O {
    M m;
    public {
        O() : m() { }
        int get() const { return m.get(); }
    }
}
int main() {
    O o;
    if (o.m.inner().get() != 2) { return 1; }
    o.m.inner().set(7);
    if (o.get() != 7) { return 2; }
    if (o.m.inner().get() != 7) { return 3; }
    return 0;
}
)RC",
         0},
        {"m1dcf_user_copy_ctor_implicit_field_copy",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
    }
}
class D {
    C c;
    public {
        D() : c(1) { }
        D(const D& o) : c(o.c) { }
        int get() const { return c.get(); }
    }
}
int main() {
    D a;
    D b = a;
    if (b.get() != 1) { return 1; }
    D c(a);
    if (c.get() != 1) { return 2; }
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
        // M1D-B2b class fields: a class field without an initializer needs a
        // usable default constructor (implicit and user constructors).
        {"m1dcf_no_default_field_rejected",
         R"RC(class N { int x; public { N(int v) : x(v) { } } } class H { N n; } int main() { H h; return 0; })RC",
         "E_SEMA_CLASS_DEFAULT_CTOR"},
        {"m1dcf_ctor_does_not_initialize_no_default_field_rejected",
         R"RC(class N { int x; public { N(int v) : x(v) { } } } class H { N n; public { H() { } } } int main() { return 0; })RC",
         "E_SEMA_CLASS_DEFAULT_CTOR"},
        {"m1dcf_const_field_uninitialized_rejected",
         R"RC(class N { int x; public { N(int v) : x(v) { } } } class H { const N n; public { H() { } } } int main() { return 0; })RC",
         "E_SEMA_CONST_FIELD_INIT"},
        // M1D-B2b accepts class-array fields inside structs now; RC-TYP-02
        // adjusts by-value array parameters to pointers. The former
        // class-field rejections stay as class-array rvalue-reference
        // parameter and class-array return rejections so the case count is
        // preserved.
        {"m1dcf_class_array_field_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1dcf_struct_class_field_rejected",
         R"RC(class C { int x; } C[2] f() { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
        // Class objects by value in parameters and returns remain outside the
        // slice.
        {"m1dcf_class_param_by_value_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1dcf_class_return_by_value_rejected",
         R"RC(class C { int x; } C[2] f() { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
        // Copy assignment of a containing class with a const field (nested at
        // any depth) is ill-formed, including a const class field itself.
        {"m1dcf_nested_const_field_assign_rejected",
         R"RC(class I { const int x; public { I() : x(1) { } } } class O { I i; public { O() : i() { } } } int main() { O a; O b; b = a; return 0; })RC",
         "E_SEMA_ASSIGN_CONST"},
        {"m1dcf_const_class_field_assign_rejected",
         R"RC(class I { int x; public { I() : x(1) { } } } class O { const I i; public { O() : i() { } } } int main() { O a; O b; b = a; return 0; })RC",
         "E_SEMA_ASSIGN_CONST"},
        // An implicit copy of a containing class cannot bind a const field
        // source to a user copy constructor that only accepts a non-const
        // reference.
        {"m1dcf_const_source_copy_ctor_mismatch_rejected",
         R"RC(class N { int x; public { N(int v) : x(v) { } N(N& o) : x(o.x) { } } } class H { N n; public { H() : n(1) { } } } int main() { H a; const H& r = a; H b = r; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        // Module-scope class copy initialization is supported for a same-type
        // class lvalue, but an implicit copy of a containing class still
        // rejects a const source when a class field's only user copy
        // constructor takes a non-const reference.
        {"m1dcf_global_const_source_copy_ctor_mismatch_rejected",
         R"RC(class N { int x; public { N(int v) : x(v) { } N(N& o) : x(o.x) { } } } class H { N n; public { H() : n(1) { } } } const H g1; H g2 = g1; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
    };
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    std::error_code cleanup_error;
    std::filesystem::remove_all(g_root, cleanup_error);

    std::cout << "M1D-B2b class-field parity tests: " << passed << " checks passed"
              << (failed == 0 ? "" : ", ") << (failed == 0 ? "" : std::to_string(failed) + " failed")
              << '\n';
    return failed == 0 ? 0 : 1;
}
