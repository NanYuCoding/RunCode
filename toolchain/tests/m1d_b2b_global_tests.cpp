// M1D-B2b class-object globals by value backend parity tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code. When a gcc-compatible assembler/link driver is
// available the same source is also built through the RunCodeCompiler `aot`
// CLI and executed natively.
//
// M1D-B2b adds module-scope class objects with persistent storage: default and
// argument constructors, constructors reading earlier globals, global
// pointer/reference aliases to the object, field mutation identity, virtual
// dispatch and const class globals. The object is constructed exactly once in
// the hidden module init function in source order. Class array variables are
// covered by rc_m1d_b2b_arrays_tests; class copies, by-value
// parameters/returns/fields and class-object destructor-at-exit remain outside
// this slice.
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
        {"m1dbg_default_constructor",
         R"RC(class C {
    int x;
    public {
        C() : x(5) { }
        int get() const { return x; }
    }
}
C g;
int main() { return g.get(); }
)RC",
         5},
        {"m1dbg_global_without_constructor",
         R"RC(class C {
    int x;
}
C g;
int main() {
    g.x = 3;
    return g.x;
}
)RC",
         3},
        {"m1dbg_argument_constructor_reads_earlier_global",
         R"RC(int base = 3;
class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
    }
}
C g(base + 4);
int main() { return g.get(); }
)RC",
         7},
        {"m1dbg_constructor_reads_earlier_class_global",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
    }
}
C g1(4);
class D {
    int y;
    public {
        D() : y(g1.get()) { }
        int get() const { return y; }
    }
}
D g2;
int main() { return g2.get(); }
)RC",
         4},
        {"m1dbg_constructor_reads_earlier_reference_global",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
    }
}
C g(6);
C& r = g;
class D {
    int y;
    public {
        D() : y(r.get()) { }
        int get() const { return y; }
    }
}
D d;
int main() { return d.get(); }
)RC",
         6},
        {"m1dbg_pointer_and_reference_alias_identity",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
C g(1);
C* p = &g;
C& r = g;
int main() {
    p->set(4);
    r.set(r.get() + 3);
    return (p == &g) ? g.get() : 0;
}
)RC",
         7},
        {"m1dbg_virtual_dispatch_from_global_objects",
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
B b;
D d;
B* p = &d;
int main() { return b.f() * 10 + d.f() + p->f(); }
)RC",
         14},
        {"m1dbg_const_class_global",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
    }
}
const C g(8);
int main() { return g.get(); }
)RC",
         8},
        {"m1dbg_multiple_globals_source_order",
         R"RC(int log = 0;
class C {
    int id;
    public {
        C(int i) : id(i) { log = log * 10 + id; }
    }
}
C a(2);
C b(3);
int main() { return log; }
)RC",
         23},
        {"m1dbg_global_object_mutated_in_loops",
         R"RC(class C {
    int x;
    public {
        C() : x(0) { }
        void add() { x = x + 1; }
        int get() const { return x; }
    }
}
C g;
int main() {
    int i = 0;
    while (i < 5) { g.add(); i = i + 1; }
    for (int j = 0; j < 3; j = j + 1) { g.add(); }
    return g.get();
}
)RC",
         8},
        {"m1dbg_namespace_class_global",
         R"RC(namespace N {
    class C {
        int x;
        public {
            C(int v) : x(v) { }
            int get() const { return x; }
        }
    }
    C g(6);
}
N::C* p = &N::g;
int main() { return p->get(); }
)RC",
         6},
        {"m1dbg_global_pointer_new_class_preserved",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
    }
}
C* p = new C(4);
int main() { return p->get(); }
)RC",
         4},
        {"m1dbg_global_constructed_exactly_once",
         R"RC(int count = 0;
class C {
    public {
        C() { count = count + 1; }
    }
}
C g;
int touch() { return count; }
int main() {
    touch();
    touch();
    return count;
}
)RC",
         1},
        {"m1dbg_implicit_default_base_constructor_chain",
         R"RC(class B {
    int b;
    public {
        B() : b(2) { }
        int get() const { return b; }
    }
}
class D : public B {
    public {
        int sum() const { return get() + 3; }
    }
}
class E : public B {
    public {
        int sum() const { return get() + 4; }
    }
}
D gd;
E ge;
int main() { return gd.sum() + ge.sum(); }
)RC",
         11},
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
        std::cerr << "rc_m1d_b2b_global_tests: no gcc-compatible driver found; "
                     "native AOT execution is skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_m1d_b2b_global_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }

    const std::vector<CompileErrorCase> compile_errors = {
        {"m1dbg_class_global_copy_init_rejected",
         R"RC(class C { int x; } C g = { }; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbg_class_global_array_rejected",
         R"RC(class C { int x; } C[2] g = { {} }; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbg_class_parameter_by_value_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1dbg_class_return_by_value_rejected",
         R"RC(class C { int x; } C[2] f() { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
        // M1D-B2b accepts class-array fields inside structs now; the former
        // class-field rejection stays as a class-array return rejection.
        {"m1dbg_class_field_by_value_rejected",
         R"RC(class C { int x; } C[2] f() { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
        {"m1dbg_class_slicing_copy_rejected",
         R"RC(class B { int x; } class D : public B { int y; } int main() { D d; B b = d; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dbg_class_local_array_rejected",
         R"RC(class C { int x; } int main() { C[2] a = { {} }; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
    };
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    std::error_code cleanup_error;
    std::filesystem::remove_all(g_root, cleanup_error);

    std::cout << "M1D-B2b class-global parity tests: " << passed << " checks passed"
              << (failed == 0 ? "" : ", ") << (failed == 0 ? "" : std::to_string(failed) + " failed")
              << '\n';
    return failed == 0 ? 0 : 1;
}
