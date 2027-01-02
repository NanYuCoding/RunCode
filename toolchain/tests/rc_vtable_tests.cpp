// Materialized vtable/typeinfo cross-path tests.
//
// The single-inheritance virtual surface lowers to materialized data: every
// class in a virtual hierarchy gets a hidden vtable global (typeinfo pointer
// at vtable[-1], virtual function pointers from slot 0 upward), a hidden
// typeinfo descriptor global, and a vptr at object offset 0. Virtual calls and
// virtual destructor deletion load the vptr and dispatch through
// CALL_INDIRECT; no generated class-id dispatcher remains.
//
// Every positive run case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code and host output. When a gcc-compatible driver is
// available the same source is also built through the RunCodeCompiler aot CLI
// and executed natively. Focused lowerer-inspection checks pin the
// materialized typeinfo/vtable data (descriptor fields/name/base, class vptr
// field, vtable array shapes, slot order and final-overrider thunks), and
// negative cases pin the still-staged RTTI and inheritance surfaces.
#include "rc/backend/d37_backend.hpp"
#include "rc/backend/d37_verifier.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/rcif.hpp"
#include "rc/format/typeinfo.hpp"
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
        // Simple and multi-level dispatch through the materialized vtable:
        // the static declarations A::f/B::f share one slot, the C object's
        // vtable holds C's final overrider.
        {"vtable_simple_multilevel_dispatch",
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
int call(A* p) { return p->f(); }
int main() {
    C c;
    A* p = &c;
    A& r = c;
    B* q = &c;
    print(call(p));
    print(r.f());
    print(call(q));
    return 0;
}
)RC",
         0, {3, 3, 3}},
        // Slot order: base layout first (f, g), then the newly introduced B::h;
        // C overrides g and h but inherits B::f.
        {"vtable_slot_order_added_virtuals",
R"RC(class A {
    public {
        virtual int f() const { return 1; }
        virtual int g() const { return 2; }
    }
}
class B : public A {
    public {
        int f() const override { return 3; }
        virtual int h() const { return 4; }
    }
}
class C : public B {
    public {
        int g() const override { return 5; }
        int h() const override { return 6; }
    }
}
int main() {
    C c;
    A* a = &c;
    B* b = &c;
    print(a->f());
    print(a->g());
    print(b->h());
    return 0;
}
)RC",
         0, {3, 5, 6}},
        // Delete through a base pointer dispatches the virtual destructor
        // through the dynamic class's vtable slot (derived body then base).
        {"vtable_virtual_destructor_delete",
R"RC(int log = 0;
class A {
    public {
        virtual int f() const { return 1; }
        virtual ~A() { log = log * 10 + 1; }
    }
}
class B : public A {
    public {
        int f() const override { return 2; }
        ~B() { log = log * 10 + 2; }
    }
}
int main() {
    A* p = new B;
    delete p;
    print(log);
    return 0;
}
)RC",
         0, {21}},
        // A base-pointer delete of a derived array uses the descriptor's
        // physical size as the element stride and the dynamic destructor slot
        // for every element (reverse index order).
        {"vtable_virtual_destructor_array_stride",
R"RC(int seq = 0;
int log = 0;
class V {
    int a;
    public {
        V() : a(seq) { seq = seq + 1; }
        virtual ~V() { log = log * 10 + 1; }
    }
}
class D : public V {
    int b;
    int c;
    public {
        D() : b(seq), c(7) { seq = seq + 1; }
        ~D() { log = log * 10 + 2; }
    }
}
int main() {
    D* q = new D[2];
    V* p = q;
    delete p;
    print(log);
    return 0;
}
)RC",
         0, {2121}},
        // Construction and destruction phases: virtual calls in A's
        // constructor/destructor dispatch as A, in B's as B, in C's as C, and
        // each base destructor body restores its own vtable before running.
        {"vtable_construction_destruction_phases",
R"RC(int log = 0;
class A {
    public {
        A() { log = log * 10 + f(); }
        virtual int f() const { return 1; }
        virtual ~A() { log = log * 10 + f(); }
    }
}
class B : public A {
    public {
        B() { log = log * 10 + f(); }
        int f() const override { return 2; }
        virtual ~B() { log = log * 10 + f(); }
    }
}
class C : public B {
    public {
        C() { log = log * 10 + f(); }
        int f() const override { return 3; }
        ~C() { log = log * 10 + f(); }
    }
}
int main() {
    {
        C c;
    }
    print(log);
    return 0;
}
)RC",
         0, {123321}},
        // Copy/move construction sets the target's vptr; copy assignment
        // through a base reference copies only the base fields, preserving the
        // target's derived tail and vptr.
        {"vtable_copy_move_assign_target_preserve",
R"RC(class A {
    public {
        int a;
        A() : a(0) { }
        A(int v) : a(v) { }
        virtual int f() const { return a; }
    }
}
class B : public A {
    public {
        int b;
        B() : A(), b(0) { }
        B(int x, int y) : A(x), b(y) { }
        int f() const override { return a * 10 + b; }
    }
}
B make() { B r(4, 5); return r; }
int main() {
    B x(1, 2);
    B c = x;
    B m = make();
    A y(3);
    A& r = x;
    r = y;
    print(c.f());
    print(m.f());
    B* pb = &x;
    print(pb->f());
    return 0;
}
)RC",
         0, {12, 45, 32}},
        // Arrays, class fields, globals and heap objects all get the vptr of
        // their dynamic class at construction.
        {"vtable_arrays_fields_globals_heap",
R"RC(class V {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public V {
    int d;
    public {
        D() : d(4) { }
        D(int x) : d(x) { }
        int f() const override { return d; }
    }
}
D gd(5);
class H {
    D d;
    public {
        H() : d(6) { }
        int call() { V& v = d; return v.f(); }
    }
}
int main() {
    D arr[2];
    H h;
    D* p = new D(7);
    V& gv = gd;
    print(gv.f());
    print(arr[0].f());
    print(arr[1].f());
    print(h.call());
    print(p->f());
    delete p;
    return 0;
}
)RC",
         0, {5, 4, 4, 6, 7}},
        // Class-by-value return: the caller's materialized result keeps the
        // returned object's vptr.
        {"vtable_class_by_value_return",
R"RC(class V {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public V {
    int d;
    public {
        D() : d(9) { }
        int f() const override { return d; }
    }
}
D make() { D r; return r; }
int main() {
    D d = make();
    V* p = &d;
    print(p->f());
    return 0;
}
)RC",
         0, {9}},
        // A virtual function returning a class value: CALL_INDIRECT carries the
        // aggregate result through the vtable function pointer.
        {"vtable_virtual_class_return",
R"RC(class V {
    int x;
    public {
        V() : x(0) { }
        V(int v) : x(v) { }
        virtual int get() const { return x; }
        virtual V clone() const { V t(x + 1); return t; }
    }
}
class D : public V {
    public {
        D() : V(5) { }
        int get() const override { return 50; }
        V clone() const override { V t(9); return t; }
    }
}
int main() {
    D d;
    V* p = &d;
    V v = p->clone();
    print(v.get());
    print(p->clone().get());
    return 0;
}
)RC",
         0, {9, 9}},
        // A virtual function with a class-by-value parameter: the aggregate
        // argument travels through CALL_INDIRECT with the slot signature.
        {"vtable_virtual_class_parameter",
R"RC(class P {
    int x;
    public {
        P() : x(0) { }
        P(int v) : x(v) { }
    }
}
class V {
    public {
        virtual int f(P p) const { return p.x + 1; }
    }
}
class D : public V {
    public {
        int f(P p) const override { return p.x + 2; }
    }
}
int main() {
    P p(5);
    D d;
    V* v = &d;
    print(v->f(p));
    return 0;
}
)RC",
         0, {7}},
        // Function values/pointers still work in a module that materializes
        // vtables and typeinfo descriptors.
        {"vtable_function_values",
R"RC(int twice(int x) { return x * 2; }
class V {
    public {
        virtual int f() const { return 1; }
    }
}
class D : public V {
    public {
        int f() const override { return 2; }
    }
}
int apply(int(int)* fp, int x) { return (*fp)(x); }
int main() {
    int(int)* fp = &twice;
    int(int) fv = twice;
    D d;
    V* p = &d;
    print(apply(fp, p->f()));
    print(fv(5));
    return 0;
}
)RC",
         0, {4, 10}},
        // Pure virtual method and pure virtual destructor: the concrete
        // derived object's vtable supplies the overriders; the pure base
        // destructor contributes its empty chain entry.
        {"vtable_pure_abstract_concrete",
R"RC(int log = 0;
class V {
    public {
        virtual int f() const = 0;
        virtual ~V() = 0;
    }
}
class D : public V {
    public {
        int f() const override { return 7; }
        ~D() { log = log * 10 + 2; }
    }
}
int main() {
    V* p = new D;
    print(p->f());
    delete p;
    print(log);
    return 0;
}
)RC",
         0, {7, 2}},
        // Namespace-qualified classes: the descriptor name and the hidden
        // vtable/thunk names carry the fully qualified class name.
        {"vtable_namespace_qualified_classes",
R"RC(namespace N {
    class A {
        public {
            virtual int f() const { return 1; }
        }
    }
    class B : public A {
        public {
            int f() const override { return 2; }
        }
    }
}
int main() {
    N::B b;
    N::A* p = &b;
    print(p->f());
    return 0;
}
)RC",
         0, {2}},
        // Virtual lvalue-reference return: CALL_INDIRECT yields the target
        // address and the reference assignment writes through it.
        {"vtable_virtual_reference_return",
R"RC(class A {
    int x;
    public {
        A() : x(0) { }
        virtual int& ref() { return x; }
        int get() const { return x; }
    }
}
class B : public A {
    public {
        int& ref() override { return x; }
    }
}
int main() {
    B b;
    A* p = &b;
    p->ref() = 5;
    print(p->get());
    return 0;
}
)RC",
         0, {5}},
        // Virtual rvalue-reference return: the slot signature records the
        // rvalue reference and the indirect call yields the target value.
        {"vtable_virtual_rvalue_reference_return",
R"RC(class A {
    public {
        virtual int&& f() { return 1; }
    }
}
class B : public A {
    public {
        int&& f() override { return 3; }
    }
}
int main() {
    B b;
    A* p = &b;
    A& r = b;
    print(p->f());
    print(r.f());
    return 0;
}
)RC",
         0, {3, 3}},
        // A virtual destructor introduced in a derived class: the base stays
        // non-polymorphic in source (its static delete runs the base chain),
        // while deleting through the derived static class dispatches the
        // dynamic class's destructor slot (including further-derived classes
        // that inherit the virtual destructor).
        {"vtable_virtual_dtor_introduced_in_derived",
R"RC(int log = 0;
class B {
    int b;
    public {
        B() : b(1) { }
        ~B() { log = log * 10 + 1; }
    }
}
class D : public B {
    public {
        virtual ~D() { log = log * 10 + 2; }
    }
}
class E : public D {
    public {
        ~E() { log = log * 10 + 3; }
    }
}
int main() {
    B* pb = new D;
    delete pb;
    D* pd = new E;
    delete pd;
    print(log);
    return 0;
}
)RC",
         0, {1321}},
        // Virtual member operators are ordinary virtual declarations after the
        // checker rewrites the operator expression to a member call; the slot
        // dispatch is the same vtable path.
        {"vtable_virtual_operator",
R"RC(class A {
    public {
        virtual int operator+(int x) const { return 1; }
    }
}
class B : public A {
    public {
        int operator+(int x) const override { return 2; }
    }
}
int main() {
    B b;
    A* p = &b;
    A& r = b;
    print(*p + 5);
    print(r + 5);
    return 0;
}
)RC",
         0, {2, 2}},
        // A non-polymorphic base of a virtual class is materialized with a vptr
        // but has no virtual slots; its zero-slot vtable still has a valid
        // address point (the reserved element keeps &table[1] in bounds).
        {"vtable_nonpoly_base_zero_slots",
R"RC(class B {
    int b;
    public {
        B() : b(3) { }
        int get() const { return b; }
    }
}
class D : public B {
    public {
        virtual int f() const { return 7; }
    }
}
int main() {
    D d;
    B* p = &d;
    return p->get() * 10 + d.f();
}
)RC",
         37, {}},
        // Const and non-const overloads occupy distinct vtable slots in
        // declaration order and dispatch independently.
        {"vtable_const_overload_slots",
R"RC(class V {
    public {
        virtual int f() { return 1; }
        virtual int f() const { return 2; }
    }
}
class D : public V {
    public {
        int f() override { return 3; }
        int f() const override { return 4; }
    }
}
int main() {
    D d;
    V* p = &d;
    const V* cp = &d;
    print(p->f());
    print(cp->f());
    return 0;
}
)RC",
         0, {3, 4}},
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
// Materialized vtable/typeinfo inspection (lowered RCIF surface)
// ---------------------------------------------------------------------------

struct Materialized {
    rcif::RcifFile file;
    rcif::StringTable strings;
    rcif::TypeTable types;
    rcif::SymbolTable symbols;
    rcif::ConstPool constants;
    rcif::GlobalTable globals;
    rcif::IrModule ir;
};

Materialized materialize(const rcif::RcifFile& file) {
    Materialized result;
    result.file = file;
    result.strings = file.strings();
    result.types = file.types();
    result.symbols = file.symbols();
    result.constants = file.constants();
    result.globals = file.globals();
    result.ir = file.ir();
    return result;
}

std::string ir_string(const Materialized& m, std::uint64_t name_ref) {
    if (name_ref >= m.strings.entries.size()) return std::string();
    return m.strings.entries[static_cast<std::size_t>(name_ref)];
}

const rcif::TypeRecord* ir_type(const Materialized& m, std::uint64_t type_id) {
    for (const rcif::TypeRecord& record : m.types.types) {
        if (record.type_id == type_id) return &record;
    }
    return nullptr;
}

const rcif::TypeRecord* ir_named_type(const Materialized& m,
                                      const std::string& name) {
    for (const rcif::TypeRecord& record : m.types.types) {
        if (ir_string(m, record.name_ref) == name) return &record;
    }
    return nullptr;
}

const rcif::Symbol* ir_symbol_by_name(const Materialized& m,
                                      const std::string& name) {
    for (const rcif::Symbol& symbol : m.symbols.symbols) {
        if (ir_string(m, symbol.name_ref) == name) return &symbol;
    }
    return nullptr;
}

const rcif::Symbol* ir_symbol_by_id(const Materialized& m,
                                    std::uint64_t symbol_id) {
    for (const rcif::Symbol& symbol : m.symbols.symbols) {
        if (symbol.symbol_id == symbol_id) return &symbol;
    }
    return nullptr;
}

const rcif::Global* ir_global_by_name(const Materialized& m,
                                      const std::string& name) {
    const rcif::Symbol* symbol = ir_symbol_by_name(m, name);
    if (symbol == nullptr) return nullptr;
    for (const rcif::Global& global : m.globals.globals) {
        if (global.symbol_id == symbol->symbol_id) return &global;
    }
    return nullptr;
}

const rcif::Function* ir_function_by_id(const Materialized& m,
                                        std::uint64_t func_id) {
    for (const rcif::Function& function : m.ir.functions) {
        if (function.func_id == func_id) return &function;
    }
    return nullptr;
}

std::uint16_t ir_op(const rcif::Instruction& instruction) {
    return instruction.opcode;
}

std::uint16_t op_value(rcif::Opcode opcode) {
    return static_cast<std::uint16_t>(opcode);
}

std::vector<const rcif::Instruction*> flatten_instructions(
    const rcif::Function& function) {
    std::vector<const rcif::Instruction*> result;
    for (const rcif::Block& block : function.blocks) {
        for (const rcif::Instruction& instruction : block.instructions) {
            result.push_back(&instruction);
        }
    }
    return result;
}

// The hidden init function starts each synthesized typeinfo/vtable
// initializer with AddrGlobal(<global symbol>) followed by the AddrLocal/Store
// that saves its base address. The zero pass does not use AddrLocal.
std::size_t find_synthetic_init_start(
    const std::vector<const rcif::Instruction*>& instructions,
    std::uint64_t symbol_id) {
    for (std::size_t i = 0; i + 2 < instructions.size(); ++i) {
        const rcif::Instruction& instruction = *instructions[i];
        if (ir_op(instruction) != op_value(rcif::Opcode::AddrGlobal)) continue;
        if (instruction.operands.empty() ||
            instruction.operands[0].value != symbol_id) {
            continue;
        }
        if (ir_op(*instructions[i + 1]) != op_value(rcif::Opcode::AddrLocal) ||
            ir_op(*instructions[i + 2]) != op_value(rcif::Opcode::Store)) {
            continue;
        }
        return i;
    }
    return static_cast<std::size_t>(-1);
}

std::vector<std::string> vtable_load_function_names(
    const Materialized& m,
    const std::vector<const rcif::Instruction*>& instructions,
    std::size_t begin, std::size_t end) {
    std::vector<std::string> result;
    for (std::size_t i = begin; i < end; ++i) {
        const rcif::Instruction& instruction = *instructions[i];
        if (ir_op(instruction) != op_value(rcif::Opcode::LoadFunc)) continue;
        if (instruction.operands.empty()) continue;
        const rcif::Symbol* symbol =
            ir_symbol_by_id(m, instruction.operands[0].value);
        result.push_back(symbol ? ir_string(m, symbol->name_ref)
                                : std::string("<missing>"));
    }
    return result;
}

std::vector<std::string> call_target_names(
    const Materialized& m, const rcif::Function& function) {
    std::vector<std::string> result;
    const std::vector<const rcif::Instruction*> instructions =
        flatten_instructions(function);
    for (const rcif::Instruction* instruction : instructions) {
        if (ir_op(*instruction) != op_value(rcif::Opcode::Call)) continue;
        if (instruction->operands.empty()) continue;
        const rcif::Symbol* symbol =
            ir_symbol_by_id(m, instruction->operands[0].value);
        result.push_back(symbol ? ir_string(m, symbol->name_ref)
                                : std::string("<missing>"));
    }
    return result;
}

bool prefix_of(const std::string& text, const std::string& prefix) {
    return text.size() >= prefix.size() &&
           text.compare(0, prefix.size(), prefix) == 0;
}

std::vector<std::int64_t> typeinfo_field_values(
    const Materialized& m,
    const std::vector<const rcif::Instruction*>& instructions,
    std::size_t begin, std::size_t end) {
    std::vector<std::int64_t> values(7, INT64_MIN);
    for (std::size_t i = begin; i + 3 < end; ++i) {
        if (ir_op(*instructions[i]) != op_value(rcif::Opcode::Const)) continue;
        if (instructions[i]->operands.empty()) continue;
        const rcif::Constant* constant =
            m.constants.find(instructions[i]->operands[0].value);
        if (constant == nullptr) continue;
        if (ir_op(*instructions[i + 1]) != op_value(rcif::Opcode::Local)) {
            continue;
        }
        if (ir_op(*instructions[i + 2]) != op_value(rcif::Opcode::AddrField) ||
            instructions[i + 2]->operands.empty()) {
            continue;
        }
        if (ir_op(*instructions[i + 3]) != op_value(rcif::Opcode::Store)) {
            continue;
        }
        const std::uint64_t field = instructions[i + 2]->operands[0].value;
        if (field >= 5) continue;
        values[static_cast<std::size_t>(field)] = constant->i64_value;
    }
    return values;
}

std::string typeinfo_name_characters(
    const Materialized& m,
    const std::vector<const rcif::Instruction*>& instructions,
    std::size_t begin, std::size_t end) {
    std::string result;
    for (std::size_t i = begin; i < end; ++i) {
        const rcif::Instruction& instruction = *instructions[i];
        if (ir_op(instruction) != op_value(rcif::Opcode::Const)) continue;
        if (instruction.operands.empty()) continue;
        const rcif::Constant* constant =
            m.constants.find(instruction.operands[0].value);
        if (constant == nullptr) continue;
        const rcif::TypeRecord* type = ir_type(m, constant->type_ref);
        if (type == nullptr || type->kind != rcif::TypeKind::Char) continue;
        result.push_back(static_cast<char>(constant->i64_value));
    }
    return result;
}

bool region_has_symbol_address(
    const Materialized& m,
    const std::vector<const rcif::Instruction*>& instructions,
    std::size_t begin, std::size_t end, std::uint64_t symbol_id) {
    for (std::size_t i = begin; i < end; ++i) {
        const rcif::Instruction& instruction = *instructions[i];
        if (ir_op(instruction) != op_value(rcif::Opcode::AddrGlobal)) continue;
        if (instruction.operands.empty()) continue;
        if (instruction.operands[0].value == symbol_id) return true;
    }
    return false;
}

void run_vtable_materialization_case() {
    const char* source = R"RC(class A {
    int a;
    public {
        virtual int f() const { return 1; }
        virtual int g() const { return 2; }
        virtual int p() const = 0;
        virtual ~A() { }
    }
}
class B : public A {
    int b;
    public {
        int f() const override { return 3; }
        int p() const override { return 4; }
        virtual int h() const { return 4; }
        ~B() { }
    }
}
class C final : public B {
    int c;
    int d;
    int e;
    public {
        int g() const override { return 5; }
        int h() const override { return 6; }
        ~C() { }
    }
}
class Plain {
    int p;
    public {
        int get() const { return p; }
    }
}
int main() { return 0; }
)RC";
    Pipeline pipeline = build_pipeline(source);
    CHECK(pipeline.compile_ok);
    CHECK(pipeline.lower_ok);
    CHECK(pipeline.backend_ok);
    CHECK(pipeline.emit_ok);
    CHECK(pipeline.load_ok);
    if (!pipeline.compile_ok || !pipeline.lower_ok || !pipeline.backend_ok ||
        !pipeline.emit_ok || !pipeline.load_ok) {
        dump_pipeline_errors(pipeline, "vt_vtable_materialization", source);
        return;
    }
    rc::Diagnostics verify_diagnostics;
    const bool verified =
        backend::verify_loaded_program(pipeline.loaded, verify_diagnostics);
    CHECK(verified);
    if (!verified) {
        std::cerr << "vt_vtable_materialization: verifier:\n"
                  << verify_diagnostics.format("<test>") << '\n';
    }

    const Materialized m = materialize(pipeline.file);

    // The shared descriptor struct type: field order and field types are the
    // frozen ABI in rc/format/typeinfo.hpp.
    const rcif::TypeRecord* typeinfo_type = ir_named_type(m, "$typeinfo");
    CHECK(typeinfo_type != nullptr);
    if (typeinfo_type != nullptr) {
        CHECK(typeinfo_type->kind == rcif::TypeKind::Struct);
        std::vector<std::string> field_names;
        std::vector<std::uint64_t> field_types;
        for (const rcif::TypeItem& item : typeinfo_type->items) {
            if (item.role != rcif::TypeItemRole::Field) continue;
            field_names.push_back(ir_string(m, item.name_ref));
            field_types.push_back(item.type_id);
        }
        const std::vector<std::string> expected_names = {
            "kind", "class_id", "base_id", "size", "flags", "base", "name"};
        CHECK(field_names == expected_names);
        CHECK(field_types.size() == 7);
        if (field_types.size() == 7) {
            for (std::size_t i = 0; i < 5; ++i) {
                const rcif::TypeRecord* field_type =
                    ir_type(m, field_types[i]);
                CHECK(field_type != nullptr &&
                      field_type->kind == rcif::TypeKind::Long);
            }
            const rcif::TypeRecord* base_type =
                ir_type(m, field_types[5]);
            CHECK(base_type != nullptr &&
                  base_type->kind == rcif::TypeKind::Pointer);
            if (base_type != nullptr) {
                const rcif::TypeRecord* pointee =
                    ir_type(m, base_type->base_type_id);
                CHECK(pointee != nullptr &&
                      pointee->kind == rcif::TypeKind::Void);
            }
            const rcif::TypeRecord* name_type =
                ir_type(m, field_types[6]);
            CHECK(name_type != nullptr &&
                  name_type->kind == rcif::TypeKind::Array);
            if (name_type != nullptr) {
                CHECK(name_type->array_bounds.size() == 1);
                if (name_type->array_bounds.size() == 1) {
                    CHECK(name_type->array_bounds[0] ==
                          rc::format::typeinfo::kNameSize);
                }
                const rcif::TypeRecord* element =
                    ir_type(m, name_type->base_type_id);
                CHECK(element != nullptr &&
                      element->kind == rcif::TypeKind::Char);
            }
        }
    }

    struct ExpectedClass {
        const char* name;
        std::int64_t kind;
        std::uint64_t class_id;
        std::uint64_t base_id;
        std::int64_t size;
        std::uint64_t expected_flags;
        std::uint64_t vtable_length;
        const char* base_typeinfo;
        std::vector<std::string> thunk_prefixes;
        std::vector<std::string> method_target_prefixes;
        std::vector<std::string> destructor_call_prefixes;
    };
    const std::vector<ExpectedClass> expected = {
        {"A", 2, 1, 0, 16, 6, 5, nullptr,
         {"$vthunk$A$f$", "$vthunk$A$g$", "$vpure$A$p$", "$vdtor$A$"},
         {"$class$A$f$", "$class$A$g$"},
         {"$class$A$~A$"}},
        {"B", 1, 2, 1, 16, 6, 6, "$typeinfo$A",
         {"$vthunk$A$f$", "$vthunk$A$g$", "$vthunk$A$p$", "$vdtor$B$",
          "$vthunk$B$h$"},
         {"$class$B$f$", "$class$A$g$", "$class$B$p$", "$class$B$h$"},
         {"$class$B$~B$", "$class$A$~A$"}},
        {"C", 1, 3, 2, 32, 7, 6, "$typeinfo$B",
         {"$vthunk$A$f$", "$vthunk$A$g$", "$vthunk$A$p$", "$vdtor$C$",
          "$vthunk$B$h$"},
         {"$class$B$f$", "$class$C$g$", "$class$B$p$", "$class$C$h$"},
         {"$class$C$~C$", "$class$B$~B$", "$class$A$~A$"}},
    };

    // Every virtual class has a hidden typeinfo global and a hidden vtable
    // global; neither name collides with a class-id dispatcher.
    for (const ExpectedClass& entry : expected) {
        const std::string typeinfo_name = std::string("$typeinfo$") + entry.name;
        const std::string vtable_name = std::string("$vtable$") + entry.name;
        const rcif::Global* typeinfo_global =
            ir_global_by_name(m, typeinfo_name);
        const rcif::Global* vtable_global = ir_global_by_name(m, vtable_name);
        CHECK(typeinfo_global != nullptr);
        CHECK(vtable_global != nullptr);
        if (typeinfo_global != nullptr && typeinfo_type != nullptr) {
            CHECK(typeinfo_global->type_id == typeinfo_type->type_id);
            CHECK(typeinfo_global->init_kind ==
                  rcif::GlobalInitKind::Function);
        }
        if (vtable_global != nullptr) {
            const rcif::TypeRecord* table_type =
                ir_type(m, vtable_global->type_id);
            CHECK(table_type != nullptr &&
                  table_type->kind == rcif::TypeKind::Array);
            if (table_type != nullptr) {
                CHECK(table_type->array_bounds.size() == 1);
                if (table_type->array_bounds.size() == 1) {
                    CHECK(table_type->array_bounds[0] == entry.vtable_length);
                }
                const rcif::TypeRecord* element =
                    ir_type(m, table_type->base_type_id);
                CHECK(element != nullptr &&
                      element->kind == rcif::TypeKind::Pointer);
                if (element != nullptr) {
                    const rcif::TypeRecord* pointee =
                        ir_type(m, element->base_type_id);
                    CHECK(pointee != nullptr &&
                          pointee->kind == rcif::TypeKind::Void);
                }
            }
            CHECK(vtable_global->init_kind ==
                  rcif::GlobalInitKind::Function);
        }
        // The class record carries the vptr at field 0 and no class-id field.
        const rcif::TypeRecord* class_type = ir_named_type(m, entry.name);
        CHECK(class_type != nullptr);
        if (class_type != nullptr) {
            std::vector<const rcif::TypeItem*> fields;
            for (const rcif::TypeItem& item : class_type->items) {
                if (item.role == rcif::TypeItemRole::Field) {
                    fields.push_back(&item);
                }
            }
            CHECK(!fields.empty());
            if (!fields.empty()) {
                CHECK(ir_string(m, fields[0]->name_ref) == "$vptr$");
                const rcif::TypeRecord* vptr_type =
                    ir_type(m, fields[0]->type_id);
                CHECK(vptr_type != nullptr &&
                      vptr_type->kind == rcif::TypeKind::Pointer);
                if (vptr_type != nullptr) {
                    const rcif::TypeRecord* slot_type =
                        ir_type(m, vptr_type->base_type_id);
                    CHECK(slot_type != nullptr &&
                          slot_type->kind == rcif::TypeKind::Pointer);
                    if (slot_type != nullptr) {
                        const rcif::TypeRecord* pointee =
                            ir_type(m, slot_type->base_type_id);
                        CHECK(pointee != nullptr &&
                              pointee->kind == rcif::TypeKind::Void);
                    }
                }
            }
            for (const rcif::TypeItem* item : fields) {
                CHECK(ir_string(m, item->name_ref) != "$classid$");
            }
        }
        CHECK(ir_symbol_by_name(m, std::string("$dispatch$") + entry.name) ==
              nullptr);
    }

    // A non-polymorphic class outside the hierarchy gains no vptr and no
    // hidden typeinfo/vtable globals.
    CHECK(ir_global_by_name(m, "$vtable$Plain") == nullptr);
    CHECK(ir_global_by_name(m, "$typeinfo$Plain") == nullptr);
    {
        const rcif::TypeRecord* plain_type = ir_named_type(m, "Plain");
        CHECK(plain_type != nullptr);
        if (plain_type != nullptr) {
            for (const rcif::TypeItem& item : plain_type->items) {
                if (item.role != rcif::TypeItemRole::Field) continue;
                CHECK(ir_string(m, item.name_ref) != "$vptr$");
                CHECK(ir_string(m, item.name_ref) != "$classid$");
            }
        }
    }

    // The hidden module init function materializes the descriptors and the
    // vtable slot pointers in class order.
    const rcif::Function* init_function = nullptr;
    for (const rcif::Function& function : m.ir.functions) {
        if (function.symbol_id == 0 && function.flags == 0) {
            init_function = &function;
            break;
        }
    }
    CHECK(init_function != nullptr);
    if (init_function == nullptr) return;
    const std::vector<const rcif::Instruction*> instructions =
        flatten_instructions(*init_function);

    std::vector<std::size_t> typeinfo_starts;
    std::vector<std::size_t> vtable_starts;
    for (const ExpectedClass& entry : expected) {
        const rcif::Symbol* typeinfo_symbol =
            ir_symbol_by_name(m, std::string("$typeinfo$") + entry.name);
        const rcif::Symbol* vtable_symbol =
            ir_symbol_by_name(m, std::string("$vtable$") + entry.name);
        CHECK(typeinfo_symbol != nullptr);
        CHECK(vtable_symbol != nullptr);
        typeinfo_starts.push_back(
            typeinfo_symbol
                ? find_synthetic_init_start(instructions,
                                            typeinfo_symbol->symbol_id)
                : static_cast<std::size_t>(-1));
        vtable_starts.push_back(
            vtable_symbol
                ? find_synthetic_init_start(instructions,
                                            vtable_symbol->symbol_id)
                : static_cast<std::size_t>(-1));
    }
    std::size_t first_vtable_start = static_cast<std::size_t>(-1);
    for (std::size_t start : vtable_starts) {
        if (start != static_cast<std::size_t>(-1) &&
            (first_vtable_start == static_cast<std::size_t>(-1) ||
             start < first_vtable_start)) {
            first_vtable_start = start;
        }
    }
    CHECK(first_vtable_start != static_cast<std::size_t>(-1));

    for (std::size_t class_index = 0; class_index < expected.size();
         ++class_index) {
        const ExpectedClass& entry = expected[class_index];
        // ---- typeinfo descriptor initializer region -----------------------
        const std::size_t ti_begin = typeinfo_starts[class_index];
        CHECK(ti_begin != static_cast<std::size_t>(-1));
        if (ti_begin == static_cast<std::size_t>(-1)) continue;
        std::size_t ti_end = first_vtable_start;
        if (class_index + 1 < typeinfo_starts.size() &&
            typeinfo_starts[class_index + 1] !=
                static_cast<std::size_t>(-1)) {
            ti_end = typeinfo_starts[class_index + 1];
        }
        CHECK(ti_end > ti_begin);

        const std::vector<std::int64_t> values =
            typeinfo_field_values(m, instructions, ti_begin, ti_end);
        CHECK(values[0] == entry.kind);
        CHECK(values[1] == static_cast<std::int64_t>(entry.class_id));
        CHECK(values[2] == static_cast<std::int64_t>(entry.base_id));
        CHECK(values[3] == entry.size);
        CHECK(values[4] == static_cast<std::int64_t>(entry.expected_flags));

        std::string expected_name(entry.name);
        expected_name.push_back('\0');
        CHECK(typeinfo_name_characters(m, instructions, ti_begin, ti_end) ==
              expected_name);

        if (entry.base_typeinfo != nullptr) {
            const rcif::Symbol* base_symbol =
                ir_symbol_by_name(m, entry.base_typeinfo);
            CHECK(base_symbol != nullptr);
            if (base_symbol != nullptr) {
                CHECK(region_has_symbol_address(m, instructions, ti_begin,
                                                ti_end,
                                                base_symbol->symbol_id));
            }
        }

        // ---- vtable slot initializer region --------------------------------
        const std::size_t vt_begin = vtable_starts[class_index];
        CHECK(vt_begin != static_cast<std::size_t>(-1));
        if (vt_begin == static_cast<std::size_t>(-1)) continue;
        std::size_t vt_end = instructions.size();
        if (class_index + 1 < vtable_starts.size() &&
            vtable_starts[class_index + 1] !=
                static_cast<std::size_t>(-1)) {
            vt_end = vtable_starts[class_index + 1];
        }
        CHECK(vt_end > vt_begin);

        const rcif::Symbol* own_typeinfo_symbol =
            ir_symbol_by_name(m, std::string("$typeinfo$") + entry.name);
        CHECK(own_typeinfo_symbol != nullptr);
        if (own_typeinfo_symbol != nullptr) {
            CHECK(region_has_symbol_address(m, instructions, vt_begin, vt_end,
                                            own_typeinfo_symbol->symbol_id));
        }
        const std::vector<std::string> load_names =
            vtable_load_function_names(m, instructions, vt_begin, vt_end);
        CHECK(load_names.size() == entry.thunk_prefixes.size());
        if (load_names.size() != entry.thunk_prefixes.size()) {
            std::cerr << "vt_vtable_materialization: class " << entry.name
                      << " vtable has " << load_names.size()
                      << " slot pointers, expected "
                      << entry.thunk_prefixes.size() << '\n';
            continue;
        }
        std::size_t expected_method_slots = 0;
        for (const std::string& prefix : entry.thunk_prefixes) {
            if (!prefix_of(prefix, "$vdtor$") &&
                !prefix_of(prefix, "$vpure$")) {
                ++expected_method_slots;
            }
        }
        for (std::size_t slot = 0; slot < load_names.size(); ++slot) {
            CHECK(prefix_of(load_names[slot], entry.thunk_prefixes[slot]));

            const rcif::Symbol* thunk_symbol =
                ir_symbol_by_name(m, load_names[slot]);
            CHECK(thunk_symbol != nullptr);
            if (thunk_symbol == nullptr) continue;
            CHECK(thunk_symbol->kind == rcif::SymbolKind::Function);
            const rcif::Function* thunk =
                ir_function_by_id(m, thunk_symbol->definition_ref);
            CHECK(thunk != nullptr);
            if (thunk == nullptr) continue;
            const std::vector<std::string> calls =
                call_target_names(m, *thunk);
            const bool is_destructor =
                prefix_of(entry.thunk_prefixes[slot], "$vdtor$");
            const bool is_pure =
                prefix_of(entry.thunk_prefixes[slot], "$vpure$");
            if (is_pure) {
                CHECK(calls.empty());
            } else if (is_destructor) {
                CHECK(calls.size() ==
                      entry.destructor_call_prefixes.size());
                if (calls.size() ==
                    entry.destructor_call_prefixes.size()) {
                    for (std::size_t i = 0;
                         i < calls.size(); ++i) {
                        CHECK(prefix_of(calls[i],
                                        entry.destructor_call_prefixes[i]));
                    }
                }
            } else {
                CHECK(entry.method_target_prefixes.size() ==
                      expected_method_slots);
                // The method-slot position among concrete method entries is
                // the slot index except for the destructor and pure-virtual
                // slots, which are skipped.
                std::size_t method_index = 0;
                for (std::size_t prior = 0; prior < slot; ++prior) {
                    if (!prefix_of(entry.thunk_prefixes[prior], "$vdtor$") &&
                        !prefix_of(entry.thunk_prefixes[prior], "$vpure$")) {
                        ++method_index;
                    }
                }
                CHECK(calls.size() == 1);
                if (calls.size() == 1 &&
                    method_index < entry.method_target_prefixes.size()) {
                    CHECK(prefix_of(calls[0],
                                    entry.method_target_prefixes[method_index]));
                }
            }
        }
    }
}

// A pure virtual call during construction or destruction is a deterministic
// runtime error. The AST interpreter reports E_RUNTIME_PURE_VIRTUAL; the
// materialized vtable slot holds the pure-virtual trap, so the VM/JIT trap
// (and the AOT executable exits non-zero).
void run_pure_virtual_phase_case(const char* label, const char* source) {
    Pipeline pipeline = build_pipeline(source);
    CHECK(pipeline.compile_ok);
    CHECK(pipeline.lower_ok);
    CHECK(pipeline.backend_ok);
    CHECK(pipeline.emit_ok);
    CHECK(pipeline.load_ok);
    if (!pipeline.compile_ok || !pipeline.lower_ok || !pipeline.backend_ok ||
        !pipeline.emit_ok || !pipeline.load_ok) {
        dump_pipeline_errors(pipeline, label, source);
        return;
    }
    rc::Diagnostics verify_diagnostics;
    CHECK(backend::verify_loaded_program(pipeline.loaded,
                                         verify_diagnostics));
    const Outcome interp = run_interpreter(pipeline);
    const Outcome vm = run_vm(pipeline);
    const Outcome jit = run_jit(pipeline);
    CHECK(!interp.result.ok);
    CHECK(!vm.result.ok);
    CHECK(!jit.result.ok);
    if (interp.result.ok || vm.result.ok || jit.result.ok) {
        std::cerr << label
                  << ": expected a pure-virtual runtime failure, got ok\n";
    }
    if (g_gcc.empty() || g_compiler_cli.empty()) return;
    const std::filesystem::path source_path = write_source(label, source);
    const std::filesystem::path exe_path = output_path(label, ".exe");
    const ProcessResult build =
        run_capture(g_compiler_cli,
                    {"aot", source_path.string(), exe_path.string()});
    CHECK(build.started);
    CHECK(build.exit_code == 0);
    if (!build.started || build.exit_code != 0) {
        std::cerr << label << ": AOT build failed:\n" << build.output << '\n';
        return;
    }
    const ProcessResult run = run_capture(exe_path.string(), {});
    CHECK(run.started);
    CHECK(run.exit_code != 0);
}

void run_pure_virtual_phase_cases() {
    run_pure_virtual_phase_case(
        "vt_pure_virtual_call_in_constructor",
        R"RC(class A {
    public {
        A() { f(); }
        virtual int f() const = 0;
    }
}
class D : public A {
    public {
        int f() const override { return 1; }
    }
}
int main() { D d; return 0; }
)RC");
    run_pure_virtual_phase_case(
        "vt_pure_virtual_call_in_destructor",
        R"RC(class A {
    public {
        virtual int f() const = 0;
        virtual ~A() { f(); }
    }
}
class D : public A {
    public {
        int f() const override { return 1; }
        ~D() { }
    }
}
int main() { { D d; } return 0; }
)RC");
}

// ---------------------------------------------------------------------------
// Negative cases: staged RTTI and incompatible inheritance surfaces stay out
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

const std::vector<CompileErrorCase>& compile_errors() {
    static const std::vector<CompileErrorCase> cases = {
        {"vt_typeof_remains_unsupported",
         R"RC(class A { public { virtual int f() const { return 1; } } } int main() { return typeof(int); })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        {"vt_typecast_remains_unsupported",
         R"RC(class A { public { virtual int f() const { return 1; } } } int main() { A* p = nullptr; A* q = typecast<A>(p); return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        {"vt_typeid_remains_unsupported",
         R"RC(int main() { typeid x = 0; return 0; })RC",
         "E_PARSE_EXPECTED_TOKEN"},
        {"vt_multiple_inheritance_rejected",
         R"RC(class A { } class B { } class C : public A, public B { } int main() { return 0; })RC",
         "E_PARSE_UNSUPPORTED_INHERITANCE"},
        {"vt_virtual_base_rejected",
         R"RC(class A { } class C : virtual public A { } int main() { return 0; })RC",
         "E_PARSE_UNSUPPORTED_INHERITANCE"},
        {"vt_member_function_value_rejected",
         R"RC(class A { public { virtual int f() const { return 1; } } } int main() { A a; auto x = a.f; return 0; })RC",
         "E_SEMA_METHOD_VALUE"},
        {"vt_member_default_argument_rejected",
         R"RC(class A { public { virtual int f(int x = 3) const { return x; } } } int main() { A* p = nullptr; return p->f(); })RC",
         "E_SEMA_METHOD_DEFAULT"},
        {"vt_abstract_instantiate_rejected",
         R"RC(class A { public { virtual int f() const = 0; } } int main() { A a; return 0; })RC",
         "E_SEMA_ABSTRACT_CLASS"},
        {"vt_abstract_derived_instantiate_rejected",
         R"RC(class A { public { virtual int f() const = 0; } } class D : public A { public { int g() const { return 1; } } } int main() { D d; return 0; })RC",
         "E_SEMA_ABSTRACT_CLASS"},
        {"vt_final_override_rejected",
         R"RC(class A { public { virtual int f() const final { return 1; } } } class D : public A { public { int f() const override { return 2; } } } int main() { return 0; })RC",
         "E_SEMA_FINAL_OVERRIDE"},
        {"vt_virtual_constructor_rejected",
         R"RC(class A { public { virtual A() { } } } int main() { return 0; })RC",
         "E_SEMA_VIRTUAL_CONSTRUCTOR"},
        {"vt_pure_not_virtual_rejected",
         R"RC(class A { public { int f() = 0; } } int main() { return 0; })RC",
         "E_SEMA_PURE_NOT_VIRTUAL"},
    };
    return cases;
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
        std::cerr << "rc_vtable_tests: no gcc-compatible driver found; "
                     "native AOT execution is skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_vtable_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }
    run_vtable_materialization_case();
    run_pure_virtual_phase_cases();
    for (const CompileErrorCase& test : compile_errors()) {
        run_compile_error_case(test);
    }

    std::cout << "rc_vtable_tests: " << passed << " passed, " << failed
              << " failed\n";
    std::filesystem::remove_all(g_root, error);
    return failed == 0 ? 0 : 1;
}
