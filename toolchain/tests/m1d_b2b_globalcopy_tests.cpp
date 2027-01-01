// M1D-B2b module-scope class copy initialization parity tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code and the same printed sequence. When a gcc-compatible
// assembler/link driver is available the same source is also built through the
// RunCodeCompiler `aot` CLI and executed natively.
//
// The slice covers `C g = h;` and `C g(h);` at module scope for a same-type
// class lvalue that is already constructed: a previously declared class
// object, or its class-typed field / class-array element. A user copy
// constructor C(const C&) / C(C&) is selected with the existing ranks;
// otherwise the implicit memberwise copy of base and class fields is used.
// The hidden init function runs copy construction in source order without a
// default constructor, the copied global joins normal reverse-order module
// teardown, and virtual class ids are written after the copy. Pointer and
// reference roots, later sources, different-class/slicing sources, non-class
// values, initializer lists, whole class-array copies and by-value class
// parameters/returns/fields stay rejected. Global class copy assignment
// already works and is pinned here as existing behavior.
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

Pipeline build_pipeline(const std::string& source, bool require_main = true) {
    Pipeline result;
    rc::Compiler compiler(result.hosts);
    result.compile_ok = compiler.compile(source, result.program,
                                         result.compile_diagnostics,
                                         require_main);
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

struct Observed {
    rc::ExecutionResult result;
    std::vector<int64_t> prints;
};

Observed run_interpreter(const Pipeline& pipeline) {
    Observed observed;
    rc::Interpreter interpreter(
        pipeline.program, pipeline.hosts,
        [&observed](int64_t value) { observed.prints.push_back(value); });
    observed.result = interpreter.run();
    return observed;
}

Observed run_vm(const Pipeline& pipeline) {
    Observed observed;
    rc::D37VM vm(pipeline.loaded,
                 [&observed](int64_t value) { observed.prints.push_back(value); });
    observed.result = vm.run("main");
    return observed;
}

Observed run_jit(const Pipeline& pipeline) {
    Observed observed;
    rc::D37JIT jit(
        pipeline.loaded,
        [&observed](int64_t value) { observed.prints.push_back(value); });
    observed.result = jit.run("main");
    return observed;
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

std::string expected_text(const std::vector<int64_t>& prints) {
    std::string text;
    for (int64_t value : prints) {
        text += std::to_string(value);
        text.push_back('\n');
    }
    return text;
}

// The native AOT executable writes through the C runtime's text mode, which
// turns '\n' into "\r\n" on Windows. Compare against the logical lines.
std::string normalized_text(const std::string& text) {
    std::string normalized;
    normalized.reserve(text.size());
    for (char character : text) {
        if (character != '\r') normalized.push_back(character);
    }
    return normalized;
}

struct ExecCase {
    const char* name;
    const char* source;
    int expected_exit;
    std::vector<int64_t> expected_prints;
};

const std::vector<ExecCase>& exec_cases() {
    static const std::vector<ExecCase> cases = {
        {"m1dbgc_implicit_copy_fields",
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
C g1;
C g2 = g1;
int main() {
    if (g2.getx() != 1) { return 1; }
    if (g2.gety() != 2) { return 2; }
    g1.setx(9);
    if (g2.getx() != 1) { return 3; }
    g2.setx(7);
    if (g1.getx() != 9) { return 4; }
    return 0;
}
)RC",
         0, {}},
        {"m1dbgc_direct_copy_implicit",
         R"RC(class C {
    int x;
    int y;
    public {
        C() : x(3), y(4) { }
        int getx() const { return x; }
        int gety() const { return y; }
    }
}
C g1;
C g2(g1);
int main() {
    if (g2.getx() != 3) { return 1; }
    if (g2.gety() != 4) { return 2; }
    return 0;
}
)RC",
         0, {}},
        {"m1dbgc_user_copy_ctor_side_effects",
         R"RC(int copy_calls = 0;
int default_calls = 0;
class C {
    int x;
    public {
        C() : x(1) { default_calls = default_calls + 1; }
        C(const C& o) : x(o.x + 100) { copy_calls = copy_calls + 1; }
        int get() const { return x; }
    }
}
C g1;
C g2 = g1;
C g3(g1);
int main() {
    print(default_calls);
    print(copy_calls);
    print(g2.get());
    print(g3.get());
    return 0;
}
)RC",
         0, {1, 2, 101, 101}},
        {"m1dbgc_no_default_constructor_implicit_copy",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
    }
}
C g1(5);
C g2 = g1;
C g3(g1);
int main() {
    print(g2.get());
    print(g3.get());
    return 0;
}
)RC",
         0, {5, 5}},
        {"m1dbgc_source_global_earlier_order",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { print(v); }
        C(const C& o) : x(o.x + 10) { print(o.x + 20); }
        int get() const { return x; }
    }
}
C g1(1);
C g2 = g1;
C g3(2);
int main() {
    print(g2.get());
    return 0;
}
)RC",
         0, {1, 21, 2, 11}},
        {"m1dbgc_class_field_copy_user_ctor",
         R"RC(int copies = 0;
class Inner {
    int x;
    public {
        Inner(int v) : x(v) { }
        Inner(const Inner& o) : x(o.x + 100) { copies = copies + 1; }
        int get() const { return x; }
    }
}
class Outer {
    Inner i;
    public {
        Outer() : i(5) { }
        int get() const { return i.get(); }
    }
}
Outer g1;
Outer g2 = g1;
int main() {
    print(copies);
    print(g2.get());
    print(g1.get());
    return 0;
}
)RC",
         0, {1, 105, 5}},
        {"m1dbgc_array_field_copy",
         R"RC(class C {
    int[3] arr;
    public {
        C() {
            arr[0] = 2;
            arr[1] = 3;
            arr[2] = 4;
        }
        int get(int i) const { return arr[i]; }
        void set(int i, int v) { arr[i] = v; }
    }
}
C g1;
C g2 = g1;
int main() {
    g1.set(0, 9);
    if (g2.get(0) != 2) { return 1; }
    if (g2.get(1) != 3) { return 2; }
    if (g2.get(2) != 4) { return 3; }
    if (g1.get(0) != 9) { return 4; }
    return 0;
}
)RC",
         0, {}},
        {"m1dbgc_class_array_element_source",
         R"RC(int next_id = 0;
class C {
    int id;
    public {
        C() {
            next_id = next_id + 1;
            id = next_id;
        }
        int get() const { return id; }
    }
}
C garr[2];
C gcopy = garr[1];
int main() {
    print(gcopy.get());
    print(garr[0].get());
    return 0;
}
)RC",
         0, {2, 1}},
        {"m1dbgc_class_typed_field_source",
         R"RC(class C {
    int x;
    public {
        C() : x(4) { }
        int get() const { return x; }
    }
}
class H {
    C c;
    public {
        H() : c() { }
        int getc() const { return c.get(); }
    }
}
H g1;
C g2 = g1.c;
int main() {
    print(g2.get());
    return 0;
}
)RC",
         0, {4}},
        {"m1dbgc_virtual_class_id_preserved",
         R"RC(class B {
    int x;
    public {
        B() : x(1) { }
        B(const B& o) : x(o.x + 10) { }
        virtual int f() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D() : y(2) { }
        D(const D& o) : y(o.y + 20) { }
        int f() const override { return 100 + y; }
    }
}
D gd;
D gdc = gd;
B gb;
B gbc = gb;
B* p = &gdc;
B* q = &gbc;
int main() {
    print(gdc.f());
    print(p->f());
    print(gbc.f());
    print(q->f());
    return 0;
}
)RC",
         0, {122, 122, 11, 11}},
        {"m1dbgc_virtual_implicit_copy_class_id",
         R"RC(class B {
    int x;
    public {
        B() : x(3) { }
        virtual int f() const { return x; }
    }
}
B gb;
B gbc = gb;
B* p = &gbc;
int main() {
    print(p->f());
    print(gbc.f());
    return 0;
}
)RC",
         0, {3, 3}},
        {"m1dbgc_const_source_copy",
         R"RC(class C {
    int x;
    public {
        C() : x(4) { }
        C(const C& o) : x(o.x + 1) { }
        int get() const { return x; }
    }
}
class T {
    int x;
    public {
        T() : x(6) { }
        int get() const { return x; }
    }
}
const C g1;
C g2 = g1;
C g3(g1);
const T t1;
T t2 = t1;
int main() {
    print(g2.get());
    print(g3.get());
    print(t2.get());
    return 0;
}
)RC",
         0, {5, 5, 6}},
        {"m1dbgc_const_source_class_field",
         R"RC(class Inner {
    int x;
    public {
        Inner(int v) : x(v) { }
        Inner(const Inner& o) : x(o.x + 1) { }
        int get() const { return x; }
    }
}
class Outer {
    Inner i;
    public {
        Outer() : i(5) { }
        int get() const { return i.get(); }
    }
}
const Outer g1;
Outer g2 = g1;
int main() {
    print(g2.get());
    return 0;
}
)RC",
         0, {6}},
        {"m1dbgc_copy_ctor_rank",
         R"RC(class C {
    int x;
    public {
        C() : x(1) { }
        C(C& o) : x(2) { }
        C(const C& o) : x(3) { }
        int get() const { return x; }
    }
}
C g1;
const C c1;
C g2 = g1;
C g3 = c1;
C g4(c1);
int main() {
    print(g2.get());
    print(g3.get());
    print(g4.get());
    return 0;
}
)RC",
         0, {2, 3, 3}},
        {"m1dbgc_global_teardown_order",
         R"RC(class C {
    int id;
    public {
        C(int v) : id(v) { }
        C(const C& o) : id(o.id + 10) { }
        ~C() { print(100 + id); }
        int get() const { return id; }
    }
}
C a(1);
C b = a;
C c(2);
C d(c);
int main() {
    print(1);
    return 0;
}
)RC",
         0, {1, 112, 102, 111, 101}},
        {"m1dbgc_global_copy_assignment_existing",
         R"RC(class C {
    int x;
    public {
        C() : x(1) { }
        C(int v) : x(v) { }
        int get() const { return x; }
    }
}
C g1(5);
C g2;
int main() {
    g2 = g1;
    print(g2.get());
    return 0;
}
)RC",
         0, {5}},
        {"m1dbgc_pointer_field_shallow_copy",
         R"RC(class C {
    int x;
    public {
        C() : x(1) { }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
class H {
    C* p;
    public {
        H(C* q) : p(q) { }
        C* getp() const { return p; }
    }
}
C g1;
H g2(&g1);
H g3 = g2;
int main() {
    if (g3.getp() != g2.getp()) { return 1; }
    g3.getp()->set(9);
    print(g1.get());
    return 0;
}
)RC",
         0, {9}},
        {"m1dbgc_derived_implicit_copy_fields",
         R"RC(class B {
    int x;
    public {
        B() : x(1) { }
        int getx() const { return x; }
    }
}
class D : public B {
    int y;
    public {
        D() : y(2) { }
        int gety() const { return y; }
    }
}
D g1;
D g2 = g1;
int main() {
    print(g2.getx());
    print(g2.gety());
    return 0;
}
)RC",
         0, {1, 2}},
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

    const Observed interp = run_interpreter(pipeline);
    const Observed vm = run_vm(pipeline);
    const Observed jit = run_jit(pipeline);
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
    CHECK(interp.prints == test.expected_prints);
    CHECK(vm.prints == test.expected_prints);
    CHECK(jit.prints == test.expected_prints);
    if (interp.result.exit_code != test.expected_exit ||
        vm.result.exit_code != test.expected_exit ||
        jit.result.exit_code != test.expected_exit ||
        interp.prints != test.expected_prints ||
        vm.prints != test.expected_prints ||
        jit.prints != test.expected_prints) {
        std::cerr << label << ": expected exit " << test.expected_exit
                  << " and " << test.expected_prints.size()
                  << " printed value(s)\n";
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
    CHECK(normalized_text(run.output) == expected_text(test.expected_prints));
    if (run.exit_code != static_cast<unsigned long>(test.expected_exit) ||
        normalized_text(run.output) != expected_text(test.expected_prints)) {
        std::cerr << label << ": AOT native expected exit "
                  << test.expected_exit << " and output:\n"
                  << expected_text(test.expected_prints) << "got exit "
                  << run.exit_code << " and output:\n" << run.output << '\n';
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
    const bool compiled =
        compiler.compile(test.source, program, diagnostics, true);
    CHECK(!compiled);
    const std::string formatted = diagnostics.format("<test>");
    CHECK(formatted.find(test.expected_code) != std::string::npos);
    if (compiled || formatted.find(test.expected_code) == std::string::npos) {
        std::cerr << test.name << ": expected compile diagnostic "
                  << test.expected_code << ", got:\n"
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
        std::cerr << "rc_m1d_b2b_globalcopy_tests: no gcc-compatible driver "
                     "found; native AOT execution is skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_m1d_b2b_globalcopy_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }

    const std::vector<CompileErrorCase> compile_errors = {
        // The source must be a same-type class lvalue; non-class values,
        // initializer lists and whole class-array values stay rejected.
        {"m1dbgc_non_class_source_rejected",
         R"RC(class C { int x; } int h; C g = h; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbgc_brace_init_rejected",
         R"RC(class C { int x; } C g = { }; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbgc_class_array_source_rejected",
         R"RC(class C { int x; } C[2] a; C g = a; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbgc_whole_class_array_copy_rejected",
         R"RC(class C { int x; } C[2] a; C[2] b = a; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        // Different-type/slicing sources stay rejected through both spellings.
        {"m1dbgc_global_slicing_rejected",
         R"RC(class B { int x; } class D : public B { int y; } D gd; B gb = gd; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbgc_global_slicing_direct_rejected",
         R"RC(class B { int x; public { B() : x(1) { } B(const B& o) : x(o.x) { } } } class D : public B { int y; public { D() : y(2) { } } } D gd; B gb(gd); int main() { return 0; })RC",
         "E_SEMA_CLASS_COPY"},
        // Pointer/reference roots and later declarations are not already
        // constructed at the copy's point in the hidden module init function.
        {"m1dbgc_pointer_source_equal_rejected",
         R"RC(class C { int x; } C g1; C* p = &g1; C g2 = *p; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbgc_pointer_source_direct_rejected",
         R"RC(class C { int x; } C g1; C* p = &g1; C g2(*p); int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbgc_reference_source_rejected",
         R"RC(class C { int x; } C g1; C& r = g1; C g2 = r; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbgc_later_source_rejected",
         R"RC(class C { int x; } C g2 = g1; C g1; int main() { return 0; })RC",
         "E_SEMA_UNDECLARED_NAME"},
        // Copy constructor selection keeps the existing ranks and const rules.
        {"m1dbgc_const_source_no_const_copy_ctor_rejected",
         R"RC(class C { int x; public { C() : x(1) { } C(C& o) : x(o.x) { } } } const C g1; C g2 = g1; int main() { return 0; })RC",
         "E_SEMA_OVERLOAD_UNRESOLVED"},
        {"m1dbgc_direct_non_class_argument_rejected",
         R"RC(class C { int x; } int h; C g(h); int main() { return 0; })RC",
         "E_SEMA_OVERLOAD_UNRESOLVED"},
        // Real function declarations are still functions: `C f(C*)` and
        // `C f(int)` keep their class-by-value return rejection instead of
        // being reinterpreted as direct-initialized class globals.
        {"m1dbgc_function_decl_pointer_param_preserved",
         R"RC(class C { int x; } C[2] f(C* p) { return *p; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
        {"m1dbgc_function_decl_int_param_preserved",
         R"RC(class C { int x; } C[2] f(int v) { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
    };
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    std::error_code cleanup_error;
    std::filesystem::remove_all(g_root, cleanup_error);

    std::cout << "M1D-B2b module-scope class copy initialization parity tests: "
              << passed << " checks passed"
              << (failed == 0 ? "" : ", ")
              << (failed == 0 ? "" : std::to_string(failed) + " failed")
              << '\n';
    return failed == 0 ? 0 : 1;
}
