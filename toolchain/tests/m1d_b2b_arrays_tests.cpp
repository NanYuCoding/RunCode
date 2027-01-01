// M1D-B2b fixed-size class-object arrays backend parity tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code. When a gcc-compatible assembler/link driver is
// available the same source is also built through the RunCodeCompiler `aot`
// CLI and executed natively.
//
// M1D-B2b adds fixed-size class arrays as local and module-scope variables in
// both `C[N] a` and `C a[N]` spellings. Every element is default-constructed
// (selected zero-argument constructor, otherwise the implicit base/default
// chain) in index order, with per-element class ids for virtual dispatch.
// Element fields, methods, virtual calls, address-of and pointer indexing are
// covered, as is reverse-index destruction of local arrays at scope exit.
// Module-scope arrays are constructed in source order; the current module
// lifecycle has no destructor-at-exit pass. new C[n] is supported; class-array
// fields in structs are supported too, while class-array rvalue-reference
// parameters, class-array returns and whole-array copies remain rejected.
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
        {"m1dba_local_default_prefix",
         R"RC(class C {
    int x;
    public {
        C() : x(5) { }
        int get() const { return x; }
    }
}
int main() { C[2] a; return a[0].get() + a[1].get(); }
)RC",
         10},
        {"m1dba_local_default_suffix",
         R"RC(class C {
    int x;
    public {
        C() : x(5) { }
        int get() const { return x; }
    }
}
int main() { C a[2]; return a[0].get() + a[1].get(); }
)RC",
         10},
        {"m1dba_global_default_prefix",
         R"RC(class C {
    int x;
    public {
        C() : x(5) { }
        int get() const { return x; }
    }
}
C[2] g;
int main() { return g[0].get() + g[1].get(); }
)RC",
         10},
        {"m1dba_global_default_suffix",
         R"RC(class C {
    int x;
    public {
        C() : x(5) { }
        int get() const { return x; }
    }
}
C g[2];
int main() { return g[0].get() + g[1].get(); }
)RC",
         10},
        {"m1dba_element_fields_and_methods",
         R"RC(class C {
    int x;
    public {
        C() : x(1) { }
        int get() const { return x; }
        void set(int v) { x = v; }
    }
}
int main() {
    C[2] a;
    a[0].x = 2;
    a[1].set(3);
    return a[0].get() * 10 + a[1].get();
}
)RC",
         23},
        {"m1dba_inherited_fields_derived_array",
         R"RC(class B {
    public {
        int b;
        B() : b(2) { }
    }
}
class D : public B {
    public {
        int d;
        D() : d(3) { }
        int sum() const { return b + d; }
    }
}
int main() {
    D[2] a;
    a[1].b = 5;
    a[1].d = 7;
    return a[0].sum() * 10 + a[1].sum();
}
)RC",
         62},
        {"m1dba_virtual_dispatch_through_elements",
         R"RC(class B {
    public {
        virtual int f() const { return 1; }
        int base() const { return 3; }
    }
}
class D : public B {
    int v;
    public {
        D() : v(4) { }
        int f() const override { return 2; }
        int get() const { return v; }
    }
}
int main() {
    D a[2];
    B* p = &a[1];
    return a[0].f() * 10 + p->f() * 3 + a[1].base() + a[0].get();
}
)RC",
         33},
        {"m1dba_pointer_indexing_and_address_of_element",
         R"RC(class C {
    int x;
    public {
        C() : x(1) { }
        void set(int v) { x = v; }
        int get() const { return x; }
    }
}
int main() {
    C[2] a;
    C* p = &a[0];
    p[1].set(8);
    return p[1].get();
}
)RC",
         8},
        {"m1dba_const_class_arrays",
         R"RC(class C {
    int x;
    public {
        C() : x(6) { }
        int get() const { return x; }
    }
}
const C[2] g;
int main() {
    C[2] a;
    const C[2] b;
    return g[1].get() + a[0].get() + b[0].get();
}
)RC",
         18},
        {"m1dba_global_pointer_reference_aliases",
         R"RC(class C {
    int x;
    public {
        C() : x(2) { }
        void set(int v) { x = v; }
        int get() const { return x; }
    }
}
C g[2];
C* p = &g[1];
C& r = g[0];
int main() {
    p->set(7);
    r.set(4);
    return g[0].get() + g[1].get();
}
)RC",
         11},
        {"m1dba_global_virtual_dispatch",
         R"RC(class B {
    int b;
    public {
        B() : b(3) { }
        virtual int f() const { return 1; }
        int base() const { return b; }
    }
}
class D : public B {
    int d;
    public {
        D() : d(4) { }
        int f() const override { return 2; }
        int own() const { return d; }
    }
}
D g[2];
B* p = &g[1];
int main() { return g[0].f() * 10 + p->f() * 3 + p->base() + g[1].own(); }
)RC",
         33},
        {"m1dba_global_construction_order_interleaved",
         R"RC(int count = 0;
int log = 0;
class C {
    int id;
    public {
        C() : id(count + 1) { count = count + 1; log = log * 10 + id; }
        int get() const { return id; }
    }
}
C a[1];
int middle = log;
C b[1];
int main() { return middle * 10 + log; }
)RC",
         22},
        {"m1dba_derived_implicit_base_default_chain",
         R"RC(class B {
    public {
        int b;
        B() : b(4) { }
        int get() const { return b; }
    }
}
class D : public B {
    public {
        int d;
        D() : d(3) { }
        int sum() const { return get() + d; }
    }
}
int main() { D[2] a; return a[0].sum() + a[1].sum(); }
)RC",
         14},
        {"m1dba_const_field_elements",
         R"RC(class C {
    const int x;
    public {
        C() : x(6) { }
        int get() const { return x; }
    }
}
int main() { C[2] a; return a[0].get() + a[1].get(); }
)RC",
         12},
        {"m1dba_local_virtual_destructor_chain",
         R"RC(int log = 0;
class B {
    public {
        int b;
        B() : b(1) { }
        virtual ~B() { log = log * 10 + 1; }
    }
}
class D : public B {
    public {
        int d;
        D() : d(2) { }
        ~D() override { log = log * 10 + 2; }
    }
}
int main() { { D a[1]; } return log; }
)RC",
         21},
        {"m1dba_local_destruction_reverse_index",
         R"RC(int count = 0;
int dlog = 0;
class C {
    int id;
    public {
        C() : id(count + 1) { count = count + 1; }
        ~C() { dlog = dlog * 10 + id; }
    }
}
C g[2];
int f() {
    {
        C a[2];
    }
    return dlog;
}
int main() { return f(); }
)RC",
         43},
        {"m1dba_nested_scope_destruction",
         R"RC(int log = 0;
class C {
    int id;
    public {
        C() : id(log + 1) { log = log + 1; }
        ~C() { log = log * 10 + id; }
    }
}
int main() {
    { C a[2]; }
    int after = log;
    { C b[1]; }
    return after;
}
)RC",
         221},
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
             ("rc_m1d_b2b_arrays_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }

    const std::vector<CompileErrorCase> compile_errors = {
        {"m1dba_new_class_array_arguments_rejected",
         R"RC(class C { int x; public { C() : x(1) { } } } int main() { C* p = new C[2](1); return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        // M1D-B2b accepts class-array fields inside structs now; RC-TYP-02
        // adjusts by-value array parameters to pointers. The former struct
        // class-array-field rejections stay as class-array rvalue-reference
        // parameter and class-array return rejections so the case count is
        // preserved.
        {"m1dba_class_field_prefix_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1dba_class_field_suffix_rejected",
         R"RC(class C { int x; } C[2] f() { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
        {"m1dba_struct_field_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1dba_class_param_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1dba_class_return_rejected",
         R"RC(class C { int x; } C[2] f() { return 0; } int main() { return 0; })RC",
         "E_SEMA_CLASS_RETURN"},
        {"m1dba_local_copy_init_rejected",
         R"RC(class C { int x; } int main() { C[2] a = { {} }; return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dba_global_copy_init_rejected",
         R"RC(class C { int x; } C[2] g = { {} }; int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dba_local_ctor_arguments_rejected",
         R"RC(class C { int x; public { C(int v) : x(v) { } } } int main() { C[2] a(1); return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dba_global_ctor_arguments_rejected",
         R"RC(class C { int x; public { C(int v) : x(v) { } } } C g[2](1); int main() { return 0; })RC",
         "E_SEMA_CLASS_INIT"},
        {"m1dba_local_no_default_ctor_rejected",
         R"RC(class C { int x; public { C(int v) : x(v) { } } } int main() { C[2] a; return 0; })RC",
         "E_SEMA_MISSING_ARGUMENT"},
        {"m1dba_global_no_default_ctor_rejected",
         R"RC(class C { int x; public { C(int v) : x(v) { } } } C[2] g; int main() { return 0; })RC",
         "E_SEMA_MISSING_ARGUMENT"},
        {"m1dba_derived_no_default_ctor_rejected",
         R"RC(class B { int x; public { B(int v) : x(v) { } } } class D : public B { public { int y; } } int main() { D[2] a; return 0; })RC",
         "E_SEMA_MISSING_ARGUMENT"},
        {"m1dba_array_of_abstract_rejected",
         R"RC(class B { public { virtual int f() = 0; } } int main() { B[2] a; return 0; })RC",
         "E_SEMA_ABSTRACT_CLASS"},
        {"m1dba_class_array_assignment_rejected",
         R"RC(class C { int x; public { C() : x(1) { } } } int main() { C[2] a; C[2] b; b = a; return 0; })RC",
         "E_SEMA_CLASS_ASSIGN"},
        {"m1dba_const_element_field_write_rejected",
         R"RC(class C { int x; public { C() : x(1) { } } } int main() { const C[2] a; a[0].x = 2; return 0; })RC",
         "E_SEMA_ASSIGN_CONST"},
        {"m1dba_const_element_nonconst_method_rejected",
         R"RC(class C { int x; public { C() : x(1) { } void set() { x = 2; } } } int main() { const C[2] a; a[0].set(); return 0; })RC",
         "E_SEMA_CONST_METHOD"},
    };
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    std::error_code cleanup_error;
    std::filesystem::remove_all(g_root, cleanup_error);

    std::cout << "M1D-B2b class-array parity tests: " << passed << " checks passed"
              << (failed == 0 ? "" : ", ") << (failed == 0 ? "" : std::to_string(failed) + " failed")
              << '\n';
    return failed == 0 ? 0 : 1;
}
