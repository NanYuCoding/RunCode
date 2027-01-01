// M1D-A non-virtual inheritance backend parity tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code and captured host output. When a gcc-compatible
// assembler/link driver is available the same source is also built through the
// RunCodeCompiler `aot` CLI and executed natively. No D17 opcode, D37
// instruction or runtime ABI was added for M1D-A: the class record is the
// flattened base-first aggregate and inherited methods/constructors/destructors
// are hidden free functions with a leading `this` pointer.
//
// Negative cases pin the still-rejected M1D-B2 surface (new/delete, class
// arrays, by-value class objects). M1D-B1 removed the M1D-A virtual lowering
// guard, so the seven former guard cases now assert still-rejected M1D-B2
// programs (compile-time rejection, not E_LOWER_UNSUPPORTED) with the same
// three checks each, preserving the M1D-A count. Class reference globals lower
// through D17/D37/RCS1 and load/verify, but are not executed: M1D-A has no
// persistent class object (class globals and heap objects are M1D-B2).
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
        {"m1d_base_layout_sizeof",
R"RC(class B { public { int a; char c; } }
class D : public B { public { int b; } }
int main() {
    D d;
    d.a = 3;
    d.c = 4;
    d.b = 5;
    if (sizeof(B) != 8) { return 1; }
    if (sizeof(D) != 12) { return 2; }
    return d.a + d.c + d.b;
}
)RC",
         12, {}},
        {"m1d_base_default_ctor_omitted",
R"RC(int log = 0;
class B {
    int x;
    public {
        B() : x(4) { log = log * 10 + 1; }
        ~B() { log = log * 10 + 2; }
        int get() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D() : y(5) { log = log * 10 + 3; }
        int sum() const { return x + y; }
    }
}
int main() {
    { D d; if (d.sum() != 9) { return 21; } }
    return log;
}
)RC",
         132, {}},
        {"m1d_explicit_base_ctor_args",
R"RC(class A {
    int a;
    public {
        A() : a(1) { }
        A(int v) : a(v) { }
        int geta() const { return a; }
    }
}
class B : public A {
    int b;
    public {
        B() : b(2) { }
        B(int v) : A(v + 1), b(4) { }
        int getb() const { return b; }
    }
}
int main() {
    B x(5);
    if (x.geta() != 6 || x.getb() != 4) { return 1; }
    B y;
    if (y.geta() != 1 || y.getb() != 2) { return 2; }
    return x.geta() + x.getb() + y.geta() + y.getb();
}
)RC",
         13, {}},
        {"m1d_ctor_dtor_order",
R"RC(int log = 0;
class B {
    public {
        B() { log = log + 1; }
        ~B() { log = log + 2; }
    }
}
class D : public B {
    public {
        D() { log = log + 4; }
        ~D() { log = log + 8; }
    }
}
int main() {
    { D d; if (log != 5) { return 1; } }
    return log;
}
)RC",
         15, {}},
        {"m1d_inherited_fields_methods",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        int get() const { return x; }
        int add(int a) const { return x + a; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int total() const { return x + y + get(); }
    }
}
int main() {
    D d(3, 4);
    B* p = &d;
    if (d.total() != 10) { return 1; }
    if (p->get() != 3) { return 2; }
    if (p->add(5) != 8) { return 3; }
    return d.y + p->x;
}
)RC",
         7, {}},
        {"m1d_base_pointer_reference_conversions",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        int get() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int gety() const { return y; }
    }
}
int read(B* p) { return p->get(); }
int readRef(B& r) { return r.get(); }
B* toBase(D* p) { return p; }
B& toBaseRef(D& d) { return d; }
int main() {
    D d(3, 4);
    B* p = &d;
    D* q = (D*)p;
    B& r = d;
    B* rp = toBase(&d);
    B& rr = toBaseRef(d);
    if (p->get() != 3) { return 1; }
    if (q->gety() != 4) { return 2; }
    if (read(p) != 3) { return 3; }
    if (readRef(r) != 3) { return 4; }
    if (rp->get() != 3) { return 5; }
    if (rr.get() != 3) { return 6; }
    return q->gety() + q->get();
}
)RC",
         7, {}},
        {"m1d_this_base_conversion",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        int get() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        B* asBase() { return this; }
        B& asRef() { return *this; }
        int basePlus() const { return this->x + this->get(); }
        int callInherited() const { return get(); }
    }
}
int main() {
    D d(3, 4);
    B* p = d.asBase();
    B& r = d.asRef();
    if (p->get() != 3) { return 1; }
    if (r.get() != 3) { return 2; }
    if (d.basePlus() != 6) { return 3; }
    if (d.callInherited() != 3) { return 4; }
    return r.get() + d.y;
}
)RC",
         7, {}},
        {"m1d_class_pointer_fields",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        int get() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int gety() const { return y; }
    }
}
class H {
    B* p;
    D* q;
    public {
        H(B* a, D* b) : p(a), q(b) { }
        int sum() const { return p->get() + q->gety(); }
    }
}
int main() {
    D d(3, 4);
    H h(&d, &d);
    return h.sum();
}
)RC",
         7, {}},
        {"m1d_class_reference_fields",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        int get() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int gety() const { return y; }
    }
}
class H {
    B& r;
    D& s;
    public {
        H(B& a, D& b) : r(a), s(b) { }
        int sum() const { return r.get() + s.gety(); }
    }
}
int main() {
    D d(5, 6);
    H h(d, d);
    return h.sum();
}
)RC",
         11, {}},
        {"m1d_class_reference_binding",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        int get() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int gety() const { return y; }
    }
}
B& pass(B& r) { return r; }
int read(B& r) { return r.get(); }
int main() {
    D d(8, 2);
    B& r = d;
    if (read(r) != 8) { return 1; }
    if (pass(r).get() != 8) { return 2; }
    B* p = &r;
    return p->get();
}
)RC",
         8, {}},
        {"m1d_class_pointer_globals",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        int get() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int gety() const { return y; }
    }
}
B* gp;
int store(B* p) { gp = p; return gp->get(); }
int main() {
    D d(9, 1);
    if (store(&d) != 9) { return 1; }
    return gp->get();
}
)RC",
         9, {}},
        {"m1d_base_field_writes",
R"RC(class B {
    public {
        int x;
        B() : x(1) { }
    }
}
class D : public B {
    public {
        int y;
        D() : y(2) { }
    }
}
int main() {
    D d;
    B* p = &d;
    p->x = 7;
    B& r = d;
    r.x = r.x + 1;
    return d.x + d.y;
}
)RC",
         10, {}},
        {"m1d_nested_multilevel",
R"RC(int log = 0;
class A {
    int a;
    public {
        A(int v) : a(v) { log = log + 1; }
        ~A() { log = log + 2; }
        int geta() const { return a; }
    }
}
class B : public A {
    int b;
    public {
        B(int v) : A(v), b(v + 1) { log = log + 4; }
        ~B() { log = log + 8; }
        int getb() const { return b; }
    }
}
class C : public B {
    int c;
    public {
        C(int v) : B(v), c(v + 2) { log = log + 16; }
        ~C() { log = log + 32; }
        int sum() const { return a + b + c; }
    }
}
int main() {
    {
        C x(1);
        A* pa = &x;
        B* pb = &x;
        if (x.sum() != 6) { return 1; }
        if (pa->geta() != 1) { return 2; }
        if (pb->getb() != 2) { return 3; }
        if (sizeof(C) != 12) { return 4; }
    }
    return log;
}
)RC",
         63, {}},
        {"m1d_access_const",
R"RC(class B {
    int x;
    protected {
        int prot() const { return x + 1; }
    }
    public {
        B(int v) : x(v) { }
        int get() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int use() const { return prot() + y; }
    }
}
int readConst(const B* p) { return p->get(); }
int main() {
    D d(3, 4);
    const D& cr = d;
    if (d.use() != 8) { return 1; }
    if (cr.use() != 8) { return 2; }
    if (readConst(&d) != 3) { return 3; }
    return cr.use();
}
)RC",
         8, {}},
        {"m1d_nonvirtual_static_dispatch",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        int f() const { return x; }
        int f(int a) const { return x + a; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int f() const { return y; }
    }
}
int main() {
    D d(2, 5);
    B* p = &d;
    B& r = d;
    if (d.f() != 5) { return 1; }
    if (p->f() != 2) { return 2; }
    if (r.f() != 2) { return 3; }
    if (p->f(10) != 12) { return 4; }
    return d.f() + p->f();
}
)RC",
         7, {}},
        {"m1d_class_pointer_null",
R"RC(class B {
    int x;
    public {
        B(int v) : x(v) { }
        int get() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D(int a, int b) : B(a), y(b) { }
        int gety() const { return y; }
    }
}
int main() {
    D d(5, 6);
    B* p = &d;
    B* q = nullptr;
    B& r = d;
    if (q == nullptr) {
        if (p != nullptr) { return r.get(); }
    }
    return 0;
}
)RC",
         5, {}},
        {"m1d_empty_root_base_layout",
R"RC(class B {
    public {
        int f() const { return 1; }
    }
}
class D : public B {
    int x;
    public {
        D() : x(3) { }
        int getx() const { return x; }
    }
}
int main() {
    D d;
    if (sizeof(B) != 1) { return 1; }
    if (sizeof(D) != 8) { return 2; }
    B* p = &d;
    if (p->f() != 1) { return 3; }
    if (d.getx() != 3) { return 4; }
    return 0;
}
)RC",
         0, {}},
        {"m1d_base_trailing_padding",
R"RC(class B {
    public {
        int a;
        char c;
    }
}
class D : public B {
    public {
        char d;
    }
}
int main() {
    D x;
    x.a = 1;
    x.c = 2;
    x.d = 3;
    if (sizeof(B) != 8) { return 1; }
    if (sizeof(D) != 12) { return 2; }
    return x.a + x.c + x.d;
}
)RC",
         6, {}},
        {"m1d_implicit_derived_default_ctor",
R"RC(int log = 0;
class B {
    public {
        B() { log = log + 2; }
        int get() const { return 7; }
    }
}
class D : public B {
    public {
        int y;
    }
}
int main() {
    D d;
    if (d.get() != 7) { return 1; }
    if (d.y != 0) { return 3; }
    return log;
}
)RC",
         2, {}},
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

// The former M1D-A virtual lowering-guard cases are retired. They are
// replaced by still-rejected M1D-B2 forms. Three checks per case (rejected,
// expected parse/checker code, and no E_LOWER_UNSUPPORTED) keep the M1D-A
// count at 492.
struct B2RejectCase {
    const char* name;
    const char* source;
    const char* expected_code;
};

void run_b2_reject_case(const B2RejectCase& test) {
    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    const bool compiled = compiler.compile(test.source, program, diagnostics, true);
    CHECK(!compiled);
    const std::string formatted = diagnostics.format("<test>");
    CHECK(formatted.find(test.expected_code) != std::string::npos);
    CHECK(formatted.find("E_LOWER_UNSUPPORTED") == std::string::npos);
    if (compiled || formatted.find(test.expected_code) == std::string::npos ||
        formatted.find("E_LOWER_UNSUPPORTED") != std::string::npos) {
        std::cerr << test.name << ": expected rejected " << test.expected_code
                  << " (and no E_LOWER_UNSUPPORTED), got:\n" << formatted << '\n';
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
        std::cerr << "rc_m1d_backend_tests: no gcc-compatible driver found; "
                     "native AOT execution is skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_m1d_backend_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }

    const std::vector<CompileErrorCase> compile_errors = {
        {"m1d_new_array_arguments",
         R"RC(class C { int x; public { void f() { int* p = new int[2](1); } } } int main() { return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        // M1D-B2b supports default-constructed class arrays; copy
        // initialization of a class array stays rejected.
        {"m1d_class_array",
         R"RC(class C { int x; } int main() { C[2] a = { {} }; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1d_class_slicing_copy",
         R"RC(class B { int x; } class D : public B { int y; } int main() { D d; B b = d; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1d_class_global_copy_init",
         R"RC(class C { int x; } C g = { }; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
    };
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    // Retired M1D-A virtual guard cases: these programs were rejected with
    // E_LOWER_UNSUPPORTED before M1D-B1. They now lower and execute through
    // D17/D37/RCS1/VM/JIT/AOT (see rc_m1db_backend_tests); the still-rejected
    // M1D-B2 forms below preserve the count and pin the remaining boundary.
    const std::vector<B2RejectCase> b2_rejections = {
        {"m1d_reject_new_array_arguments",
         R"RC(int main() { int* p = new int[2](1); return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        // M1D-B2b implements non-class new and D37 NEW_ARRAY. Class arrays are
        // now supported as local/global variables and new C[n] is implemented;
        // class-array rvalue-reference parameters and class-array returns stay
        // rejected; class-array copy initialization stays rejected
        // (E_SEMA_CLASS_INIT).
        {"m1d_reject_class_array_field",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1d_reject_delete_array_expression",
         R"RC(int main() { int* p = nullptr; delete[] p; return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        {"m1d_reject_class_array",
         R"RC(class C { int x; } int main() { C[2] a = { {} }; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1d_reject_class_different_type_assign",
         R"RC(class B { int x; } class D : public B { int y; } int main() { D d; B b; b = d; return 0; })RC",
         "E_SEMA_CLASS_ASSIGN"},
        {"m1d_reject_class_global_array",
         R"RC(class C { int x; } C[2] g = { {} }; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1d_reject_class_return_by_value",
         R"RC(class C { int x; } C[2] f() { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
    };
    for (const B2RejectCase& test : b2_rejections) {
        run_b2_reject_case(test);
    }

    // Class reference globals lower through the full D17/D37/RCS1/loader/
    // verifier path. They are deliberately not executed here: M1D-A has no
    // persistent class object (class globals and heap objects are M1D-B), so
    // an executing program would bind the reference to a null target.
    {
        const char* source =
R"RC(class B { int x; public { B() : x(5) { } int get() const { return x; } } }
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
            dump_pipeline_errors(pipeline, "m1d_lower_class_reference_global",
                                 source);
        } else {
            rc::Diagnostics verify_diagnostics;
            const bool verified =
                backend::verify_loaded_program(pipeline.loaded,
                                               verify_diagnostics);
            CHECK(verified);
            if (!verified) {
                std::cerr << "m1d_lower_class_reference_global: verifier:\n"
                          << verify_diagnostics.format("<test>") << '\n';
            }
        }
    }

    std::cout << "rc_m1d_backend_tests: " << passed << " passed, " << failed
              << " failed\n";
    std::filesystem::remove_all(g_root, error);
    return failed == 0 ? 0 : 1;
}
