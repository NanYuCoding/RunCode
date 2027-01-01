// M1D-B1 virtual dispatch backend parity tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code and captured host output. When a gcc-compatible
// assembler/link driver is available the same source is also built through the
// RunCodeCompiler `aot` CLI and executed natively.
//
// M1D-B1 adds no D17 opcode, D37 instruction or runtime ABI. Virtual calls
// lower to generated dispatchers that compare a hidden class-id field at
// offset 0 and call the hidden implementation of the final overrider. All
// classes in a hierarchy containing a virtual member carry the hidden id so
// the base subobject stays at offset 0; hierarchies without virtual members
// keep the exact M1D-A layout. Negative cases pin the still-rejected M1D-B2
// surface (new/delete, class-array copies/fields and by-value class objects)
// and the M1C front-end abstract/final diagnostics; M1D-B2b class-array
// variables are covered by rc_m1d_b2b_arrays_tests.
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
        {"m1db_virtual_pointer_reference_locals",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        virtual int f() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int f() const override { return x + y; }
    }
}
int main() {
    D d(3, 4);
    B* p = &d;
    B& r = d;
    return p->f() + r.f();
}
)RC",
         14, {}},
        {"m1db_virtual_pointer_reference_params",
R"RC(class B {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        int f() const override { return 2; }
    }
}
int call_pointer(B* p) { return p->f(); }
int call_reference(B& r) { return r.f(); }
int main() {
    D d;
    return call_pointer(&d) * 10 + call_reference(d);
}
)RC",
         22, {}},
        {"m1db_virtual_pointer_reference_returns",
R"RC(class B {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        int f() const override { return 2; }
    }
}
B* pick_pointer(B* p) { return p; }
B& pick_reference(B& r) { return r; }
int main() {
    D d;
    return pick_pointer(&d)->f() * 10 + pick_reference(d).f();
}
)RC",
         22, {}},
        {"m1db_virtual_global_pointer",
R"RC(class B {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        int f() const override { return 2; }
    }
}
B* gp;
int main() {
    D d;
    gp = &d;
    return gp->f();
}
)RC",
         2, {}},
        {"m1db_virtual_pointer_reference_fields",
R"RC(class B {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        int f() const override { return 2; }
    }
}
class H {
    B* p;
    B& r;
    public {
        H(B* q, B& s) : p(q), r(s) { }
        int call() const { return p->f() * 10 + r.f(); }
    }
}
int main() {
    D d;
    H h(&d, d);
    return h.call();
}
)RC",
         22, {}},
        {"m1db_virtual_pointer_reference_conversions",
R"RC(class B {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        int f() const override { return 2; }
    }
}
int main() {
    D d;
    B* b = &d;
    B& r = d;
    D* q = (D*)b;
    D& rq = *q;
    return q->f() * 100 + b->f() * 10 + rq.f();
}
)RC",
         222, {}},
        {"m1db_virtual_multilevel",
R"RC(class A {
    public {
        virtual int f() const { return 1; }
    }
}
class B : public A {
    public {
        int f() const override { return 2; }
    }
}
class C : public B {
    public {
        int f() const override { return 3; }
    }
}
int main() {
    C c;
    A* p = &c;
    A& r = c;
    return p->f() * 10 + r.f();
}
)RC",
         33, {}},
        {"m1db_virtual_abstract_intermediate",
R"RC(class A {
    public {
        virtual int f() const = 0;
    }
}
class B : public A {
    public {
        virtual int g() const { return 1; }
    }
}
class C : public B {
    public {
        int f() const override { return 7; }
    }
}
int main() {
    C c;
    A* p = &c;
    B* q = &c;
    return p->f() * 10 + q->g();
}
)RC",
         71, {}},
        {"m1db_nonvirtual_static_dispatch",
R"RC(class B {
    public {
        int f() const { return 1; }
        virtual int g() const { return 2; }
    }
}
class D : public B {
    public {
        int f() const { return 3; }
        int g() const override { return 4; }
    }
}
int main() {
    D d;
    B* p = &d;
    return p->f() * 100 + p->g() * 10 + d.f();
}
)RC",
         143, {}},
        {"m1db_virtual_override_final",
R"RC(class B {
    public {
        virtual int f() const { return 1; }
        virtual int g() const { return 2; }
    }
}
class D : public B {
    public {
        int f() const final override { return 3; }
        int g() const override { return 4; }
    }
}
int main() {
    D d;
    B* p = &d;
    return p->f() * 10 + p->g();
}
)RC",
         34, {}},
        {"m1db_virtual_pure_abstract_base",
R"RC(class B {
    public {
        virtual int f() const = 0;
        virtual ~B() { }
    }
}
class D : public B {
    public {
        int f() const override { return 7; }
    }
}
int call_abstract(B* p) { return p->f(); }
int main() {
    D d;
    B* p = &d;
    B& r = d;
    return call_abstract(p) + r.f();
}
)RC",
         14, {}},
        {"m1db_virtual_inherited_implementation",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        virtual int f() const { return x + 5; }
    }
}
class D : public B {
    public {
        D(int v) : B(v) { }
    }
}
int main() {
    D d(4);
    B* p = &d;
    return p->f();
}
)RC",
         9, {}},
        {"m1db_virtual_dtor_chain",
R"RC(int log = 0;
class B {
    public {
        virtual ~B() { log = log * 10 + 1; }
    }
}
class D : public B {
    public {
        ~D() { log = log * 10 + 2; }
    }
}
int main() {
    { D d; }
    return log;
}
)RC",
         21, {}},
        {"m1db_virtual_call_constructor",
R"RC(int log = 0;
class B {
    int x;
    public {
        B(int v) : x(v) { log = log * 10 + f(); }
        virtual int f() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { log = log * 10 + f(); }
        int f() const override { return x + y; }
    }
}
int main() {
    { D d(1, 2); }
    return log;
}
)RC",
         13, {}},
        {"m1db_virtual_call_destructor",
R"RC(int log = 0;
class B {
    int x;
    public {
        B(int v) : x(v) { }
        virtual int f() const { return x; }
        virtual ~B() { log = log * 10 + f(); }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int f() const override { return x + y; }
        ~D() { log = log * 10 + f(); }
    }
}
int main() {
    { D d(1, 2); }
    return log;
}
)RC",
         31, {}},
        {"m1db_virtual_call_multilevel_constructor",
R"RC(int log = 0;
class A {
    public {
        A() { log = log * 10 + f(); }
        virtual int f() const { return 1; }
    }
}
class B : public A {
    public {
        B() { log = log * 10 + f(); }
        int f() const override { return 2; }
    }
}
class C : public B {
    public {
        C() { log = log * 10 + f(); }
        int f() const override { return 3; }
    }
}
int main() {
    C c;
    return log;
}
)RC",
         123, {}},
        {"m1db_virtual_const_overloads",
R"RC(class B {
    public {
        virtual int f() { return 1; }
        virtual int f() const { return 2; }
    }
}
class D : public B {
    public {
        int f() override { return 3; }
        int f() const override { return 4; }
    }
}
int main() {
    D d;
    B* p = &d;
    const B* cp = &d;
    return p->f() * 10 + cp->f();
}
)RC",
         34, {}},
        {"m1db_virtual_null_then_dispatch",
R"RC(class B {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        int f() const override { return 2; }
    }
}
int main() {
    B* p = nullptr;
    if (p == nullptr) {
        D d;
        p = &d;
    }
    return p->f();
}
)RC",
         2, {}},
        {"m1db_virtual_reference_parameter_out",
R"RC(class B {
    public {
        virtual int add(int a, int& out) const {
            out = a + 1;
            return a;
        }
    }
}
class D : public B {
    int z;
    public {
        D() : z(100) { }
        int add(int a, int& out) const override {
            out = a + 2 + z;
            return a + 10;
        }
    }
}
int main() {
    D d;
    B* p = &d;
    int o = 0;
    int r = p->add(5, o);
    return r + o;
}
)RC",
         122, {}},
        {"m1db_virtual_reference_return_write",
R"RC(class B {
    int x;
    public {
        B() : x(5) { }
        virtual int& get() { return x; }
    }
}
class D : public B {
    int y;
    public {
        D() : y(7) { }
        int& get() override { return y; }
    }
}
int main() {
    D d;
    B* p = &d;
    p->get() = 42;
    return d.y;
}
)RC",
         42, {}},
        {"m1db_virtual_struct_return",
R"RC(struct S { int v; int w; }
class B {
    int x;
    public {
        B(int a) : x(a) { }
        virtual S make() const {
            S s;
            s.v = x;
            s.w = 1;
            return s;
        }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        S make() const override {
            S s;
            s.v = x + y;
            s.w = 2;
            return s;
        }
    }
}
int main() {
    D d(3, 4);
    B* p = &d;
    S s = p->make();
    return s.v * 10 + s.w;
}
)RC",
         72, {}},
        {"m1db_virtual_struct_parameter",
R"RC(struct S { int a; int b; }
class B {
    public {
        virtual int sum(S s) const { return s.a + s.b; }
    }
}
class D : public B {
    public {
        int sum(S s) const override { return s.a * 10 + s.b; }
    }
}
int main() {
    D d;
    B* p = &d;
    S s;
    s.a = 3;
    s.b = 4;
    return p->sum(s);
}
)RC",
         34, {}},
        {"m1db_virtual_mixed_nonvirtual_base",
R"RC(class B {
    int a;
    public {
        B(int v) : a(v) { }
        int geta() const { return a; }
    }
}
class D : public B {
    int b;
    public {
        D(int x, int y) : B(x), b(y) { }
        virtual int f() const { return a + b; }
    }
}
int main() {
    B bb(4);
    D d(1, 2);
    B* p = &d;
    return bb.geta() + p->geta() * 10 + d.f();
}
)RC",
         17, {}},
        {"m1db_virtual_empty_root_base",
R"RC(class B {
}
class D : public B {
    int x;
    public {
        D(int v) : x(v) { }
        virtual int f() const { return x; }
    }
}
int main() {
    D d(9);
    B* p = &d;
    if (p == nullptr) { return 0; }
    return d.f();
}
)RC",
         9, {}},
        {"m1db_virtual_final_class",
R"RC(class F final {
    int x;
    public {
        F(int v) : x(v) { }
        virtual int h() const { return x; }
    }
}
int main() {
    F f(6);
    F* q = &f;
    return q->h();
}
)RC",
         6, {}},
        {"m1db_virtual_pure_destructor",
R"RC(int log = 0;
class B {
    public {
        virtual ~B() = 0;
    }
}
class D : public B {
    public {
        ~D() { log = log + 5; }
    }
}
int main() {
    { D d; log = log + 1; }
    return log;
}
)RC",
         6, {}},
        {"m1db_virtual_concrete_object_dispatch",
R"RC(class B {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        int f() const override { return 2; }
    }
}
int main() {
    D d;
    return d.f();
}
)RC",
         2, {}},
        {"m1db_virtual_sizeof_checker_compatible",
R"RC(class B {
    int a;
    public {
        B(int v) : a(v) { }
        virtual int f() const { return a; }
    }
}
class D : public B {
    int b;
    public {
        D(int x, int y) : B(x), b(y) { }
        int f() const override { return a + b; }
    }
}
int main() {
    D d(1, 2);
    B* p = &d;
    if (sizeof(B) != 4) { return 90; }
    if (sizeof(D) != 8) { return 91; }
    if (sizeof(B*) != 8) { return 92; }
    return p->f();
}
)RC",
         3, {}},
        {"m1db_virtual_void_reference_parameter",
R"RC(class B {
    public {
        virtual void set(int& out) const { out = 1; }
    }
}
class D : public B {
    public {
        void set(int& out) const override { out = 2; }
    }
}
int main() {
    D d;
    B* p = &d;
    int o = 0;
    p->set(o);
    return o;
}
)RC",
         2, {}},
        {"m1db_virtual_pointer_return",
R"RC(class B {
    public {
        virtual B* self() { return this; }
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        B* self() override { return this; }
        int f() const override { return 2; }
    }
}
int main() {
    D d;
    B* p = &d;
    return p->self()->f();
}
)RC",
         2, {}},
        {"m1db_virtual_this_base_conversion",
R"RC(class B {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        int g() const { return ((B*)this)->f(); }
        int f() const override { return 2; }
    }
}
int main() {
    D d;
    B* p = &d;
    return d.g() * 10 + p->f();
}
)RC",
         22, {}},
        {"m1db_virtual_const_object",
R"RC(class B {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        int f() const override { return 4; }
    }
}
int main() {
    const D d;
    return d.f();
}
)RC",
         4, {}},
        {"m1db_virtual_two_derived_dispatchers",
R"RC(class B {
    public {
        virtual int f() const { return 0; }
    }
}
class D1 : public B {
    public {
        int f() const override { return 1; }
    }
}
class D2 : public B {
    public {
        int g() const { return 3; }
    }
}
int call(B* p) { return p->f(); }
int main() {
    D1 a;
    D2 b;
    B* p = &a;
    int x = call(p);
    p = &b;
    return x * 10 + call(p);
}
)RC",
         10, {}},
        {"m1db_virtual_final_class_without_virtual",
R"RC(class B final {
    int x;
    public {
        B(int v) : x(v) { }
        int get() const { return x; }
    }
}
int main() {
    B b(5);
    B* p = &b;
    return p->get();
}
)RC",
         5, {}},
        {"m1db_virtual_abstract_only_no_instances",
R"RC(class B {
    public {
        virtual int f() const = 0;
        virtual ~B() = 0;
    }
}
int main() { return 0; }
)RC",
         0, {}},
        {"m1db_virtual_call_member_initializer",
R"RC(class B {
    public {
        int x;
        B() : x(f()) { }
        virtual int f() const { return 1; }
    }
}
class D : public B {
    public {
        int y;
        D() : y(f()) { }
        int f() const override { return 2; }
        int sum() const { return x * 10 + y; }
    }
}
int main() {
    D d;
    return d.sum();
}
)RC",
         12, {}},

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

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2) g_compiler_cli = argv[1];
    if (argc >= 3) g_gcc = choose_gcc(argv[2]);
    if (!g_gcc.empty()) {
#ifdef _WIN32
        _putenv_s("RC_AOT_CC", g_gcc.c_str());
#endif
    } else {
        std::cerr << "rc_m1db_backend_tests: no gcc-compatible driver found; "
                     "native AOT execution is skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_m1db_backend_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }

    // A virtual-class reference global lowers through D17/D37/RCS1 and
    // loads/verifies. It is not executed: M1D-B1 has no persistent class
    // object (class globals and heap objects are M1D-B2), so the reference
    // would bind to a null target at static initialization.
    {
        const char* source =
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        virtual int f() const { return x; }
    }
}
B* gp;
B& gr = *gp;
int main() { return 0; }
)RC";
        Pipeline pipeline = build_pipeline(source);
        CHECK(pipeline.compile_ok);
        CHECK(pipeline.lower_ok);
        CHECK(pipeline.backend_ok);
        CHECK(pipeline.emit_ok);
        CHECK(pipeline.load_ok);
        if (!pipeline.load_ok) {
            dump_pipeline_errors(pipeline, "m1db_virtual_reference_global",
                                 source);
        } else {
            rc::Diagnostics verify_diagnostics;
            const bool verified =
                backend::verify_loaded_program(pipeline.loaded,
                                               verify_diagnostics);
            CHECK(verified);
            if (!verified) {
                std::cerr << "m1db_virtual_reference_global: verifier:\n"
                          << verify_diagnostics.format("<test>") << '\n';
            }
        }
    }

    const std::vector<CompileErrorCase> compile_errors = {
        {"m1db_new_array_arguments_rejected",
         R"RC(int main() { int* p = new int[2](1); return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        // M1D-B2b implements non-class new and D37 NEW_ARRAY. Class arrays are
        // now accepted as default-constructed local/global variables and
        // new C[n] is implemented; class-array rvalue-reference parameters,
        // class-array returns and class-array copy initialization remain
        // rejected.
        {"m1db_class_array_field_rejected",
         R"RC(class C { int x; } C[2] f() { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
        {"m1db_delete_array_expression_rejected",
         R"RC(int main() { int* p = nullptr; delete[] p; return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        {"m1db_class_array_rejected",
         R"RC(class C { int x; } int main() { C[2] a = { {} }; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1db_class_slicing_copy_rejected",
         R"RC(class B { int x; } class D : public B { int y; } int main() { D d; B b = d; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1db_class_global_array_rejected",
         R"RC(class C { int x; } C[2] g = { {} }; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1db_class_parameter_by_value_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1db_class_return_by_value_rejected",
         R"RC(class C { int x; } C[2] f() { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
        // M1D-B2b accepts class-array fields inside structs now; the former
        // class-field rejection stays as a class-array rvalue-reference
        // parameter rejection.
        {"m1db_class_field_by_value_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1db_abstract_instantiate_rejected",
         R"RC(class B { public { virtual int f() = 0; } } int main() { B b; return 0; })RC",
         "E_SEMA_ABSTRACT_CLASS"},
        {"m1db_abstract_derived_rejected",
         R"RC(class B { public { virtual int f() = 0; } } class D : public B { public { int g() { return 1; } } } int main() { D d; return 0; })RC",
         "E_SEMA_ABSTRACT_CLASS"},
        {"m1db_final_class_derive_rejected",
         R"RC(class B final { public { int x; } } class D : public B { public { int y; } } int main() { return 0; })RC",
         "E_SEMA_FINAL_CLASS"},
        {"m1db_final_override_rejected",
         R"RC(class B { public { virtual int f() final { return 1; } } } class D : public B { public { int f() override { return 2; } } } int main() { return 0; })RC",
         "E_SEMA_FINAL_OVERRIDE"},
        {"m1db_virtual_constructor_rejected",
         R"RC(class B { public { virtual B() { } } } int main() { return 0; })RC",
         "E_SEMA_VIRTUAL_CONSTRUCTOR"},
        {"m1db_pure_not_virtual_rejected",
         R"RC(class B { public { int f() = 0; } } int main() { return 0; })RC",
         "E_SEMA_PURE_NOT_VIRTUAL"},
    };
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    std::cout << "rc_m1db_backend_tests: " << passed << " passed, " << failed
              << " failed\n";
    std::filesystem::remove_all(g_root, error);
    return failed == 0 ? 0 : 1;
}
