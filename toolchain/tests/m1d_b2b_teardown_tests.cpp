// M1D-B2b module teardown (class-object global destructors) parity tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code and the same printed sequence. When a gcc-compatible
// assembler/link driver is available the same source is also built through the
// RunCodeCompiler `aot` CLI and executed natively.
//
// The module teardown function is the additive D17 Function flag bit 2
// (kFunctionFlagModuleTeardown), persisted into the RCS1 CODE FunctionHeader
// flags bit 0 (kRcsFunctionFlagHiddenTeardown). It runs only after the entry
// returns normally: explicit exit and runtime-error paths must not run global
// destructors, and a destructor must never run twice.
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

// Cross-module runtime checks use a merged LoadedProgram (two separately
// compiled modules). AOT compiles a single module and the AST interpreter has
// no modules, so this test covers the VM and the JIT only.
backend::LoadedProgram merge_modules(const Pipeline& first,
                                     const Pipeline& second) {
    backend::LoadedProgram merged;
    auto append = [&merged](const Pipeline& pipeline) {
        const std::uint32_t new_index =
            static_cast<std::uint32_t>(merged.modules.size());
        backend::LoadedModule module = pipeline.loaded.modules.at(0);
        module.module_index = new_index;
        for (backend::LoadedFunction& function : module.functions) {
            function.module_index = new_index;
        }
        for (backend::LoadedGlobal& global : module.globals) {
            global.module_index = new_index;
        }
        for (backend::LoadedSymbol& symbol : module.symbols) {
            symbol.module_index = new_index;
        }
        for (backend::LoadedImport& import : module.imports) {
            import.module_index = new_index;
        }
        merged.modules.push_back(std::move(module));
        merged.init_order.push_back(new_index);
    };
    append(first);
    append(second);
    return merged;
}

Observed run_vm_loaded(const backend::LoadedProgram& loaded) {
    Observed observed;
    rc::D37VM vm(loaded,
                 [&observed](int64_t value) { observed.prints.push_back(value); });
    observed.result = vm.run("main");
    return observed;
}

Observed run_jit_loaded(const backend::LoadedProgram& loaded) {
    Observed observed;
    rc::D37JIT jit(
        loaded, [&observed](int64_t value) { observed.prints.push_back(value); });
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

bool any_teardown_flag(const rcif::IrModule& ir) {
    for (const rcif::Function& function : ir.functions) {
        if ((function.flags & rcif::kFunctionFlagModuleTeardown) != 0) {
            return true;
        }
    }
    return false;
}

bool pipeline_ready(const Pipeline& pipeline, const std::string& label,
                    const std::string& source) {
    CHECK(pipeline.compile_ok);
    CHECK(pipeline.lower_ok);
    CHECK(pipeline.backend_ok);
    CHECK(pipeline.emit_ok);
    CHECK(pipeline.load_ok);
    if (!pipeline.compile_ok || !pipeline.lower_ok || !pipeline.backend_ok ||
        !pipeline.emit_ok || !pipeline.load_ok) {
        dump_pipeline_errors(pipeline, label, source);
        return false;
    }
    return true;
}

struct ExecCase {
    const char* name;
    const char* source;
    int expected_exit;
    std::vector<int64_t> expected_prints;
};

const std::vector<ExecCase>& exec_cases() {
    static const std::vector<ExecCase> cases = {
        {"m1db2btd_base_derived_global_dtor_order",
         R"RC(class B {
    public {
        ~B() { print(1); }
    }
}
class D : public B {
    public {
        ~D() { print(2); }
    }
}
D d;
B b;
int main() { print(9); return 0; }
)RC",
         0, {9, 1, 2, 1}},
        {"m1db2btd_virtual_global_dtor_order",
         R"RC(class B {
    public {
        virtual ~B() { print(1); }
    }
}
class D : public B {
    public {
        ~D() override { print(2); }
    }
}
D d;
int main() { print(9); return 0; }
)RC",
         0, {9, 2, 1}},
        {"m1db2btd_multiple_globals_reverse_order",
         R"RC(class C {
    int id;
    public {
        C(int i) : id(i) { }
        ~C() { print(id); }
    }
}
C a(1);
C b(2);
C c(3);
int main() { print(9); return 0; }
)RC",
         0, {9, 3, 2, 1}},
        {"m1db2btd_pointer_and_reference_alias_one_destruction",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        ~C() { print(x); }
        void set(int v) { x = v; }
        int get() const { return x; }
    }
}
C g(4);
C* p = &g;
C& r = g;
int main() { p->set(5); print(r.get()); return 0; }
)RC",
         0, {5, 5}},
        {"m1db2btd_construction_order_unchanged",
         R"RC(class C {
    int id;
    public {
        C(int i) : id(i) { print(i); }
        ~C() { print(id + 10); }
    }
}
C a(1);
C b(2);
int main() { print(3); return 0; }
)RC",
         0, {1, 2, 3, 12, 11}},
        {"m1db2btd_normal_return_nonzero_exit_code",
         R"RC(class C {
    public {
        ~C() { print(6); }
    }
}
C g;
int main() { print(1); return 7; }
)RC",
         7, {1, 6}},
        {"m1db2btd_implicit_main_return",
         R"RC(class C {
    public {
        ~C() { print(6); }
    }
}
C g;
int main() { print(1); }
)RC",
         0, {1, 6}},
        {"m1db2btd_const_class_global_dtor",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        ~C() { print(x); }
        int get() const { return x; }
    }
}
const C g(8);
int main() { print(g.get()); return 0; }
)RC",
         0, {8, 8}},
        {"m1db2btd_namespace_class_global_dtor",
         R"RC(namespace N {
    class C {
        public {
            ~C() { print(6); }
        }
    }
    C g;
}
int main() { print(1); return 0; }
)RC",
         0, {1, 6}},
        {"m1db2btd_virtual_dispatch_preserved_with_dtor",
         R"RC(class B {
    public {
        virtual ~B() { print(1); }
        virtual int f() const { return 3; }
    }
}
class D : public B {
    public {
        ~D() override { print(2); }
        int f() const override { return 4; }
    }
}
B b;
D d;
B* p = &d;
int main() { print(b.f() + d.f() + p->f()); return 0; }
)RC",
         0, {11, 2, 1, 1}},
        {"m1db2btd_destructor_sees_later_global_state",
         R"RC(int log = 0;
class C {
    int id;
    public {
        C(int i) : id(i) { }
        ~C() { print(log); log = log * 10 + id; }
    }
}
C a(2);
C b(3);
int main() { log = 1; return 0; }
)RC",
         0, {1, 13}},
        {"m1db2btd_explicit_exit_skips_global_destructors",
         R"RC(class C {
    public {
        ~C() { print(7); }
    }
}
C g;
int main() { print(1); exit(5); return 0; }
)RC",
         5, {1}},
        {"m1db2btd_exit_inside_destructor_stops_teardown",
         R"RC(class C {
    public {
        ~C() { print(2); exit(4); return; }
    }
}
C a;
C b;
int main() { print(1); return 0; }
)RC",
         4, {1, 2}},
        {"m1db2btd_trivial_class_global_has_no_teardown",
         R"RC(class C {
    int x;
    public {
        C(int v) : x(v) { }
        int get() const { return x; }
    }
}
C g(5);
int main() { print(1); return 0; }
)RC",
         0, {1}},
        {"m1db2btd_global_class_array_reverse_destruction",
         R"RC(int next_id = 0;
class C {
    int id;
    public {
        C() { next_id = next_id + 1; id = next_id; }
        ~C() { print(id); }
    }
}
C a[2];
C b;
int main() { print(9); return 0; }
)RC",
         0, {9, 3, 2, 1}},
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

struct ErrorCase {
    const char* name;
    const char* source;
    const char* expected_code;
    std::vector<int64_t> expected_prints;
    int64_t forbidden_destructor_print;
};

void run_error_case(const ErrorCase& test) {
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

    const Observed interp = run_interpreter(pipeline);
    const Observed vm = run_vm(pipeline);
    const Observed jit = run_jit(pipeline);
    CHECK(!interp.result.ok);
    CHECK(!vm.result.ok);
    CHECK(!jit.result.ok);
    CHECK(interp.result.error_code == test.expected_code);
    CHECK(vm.result.error_code == test.expected_code);
    CHECK(jit.result.error_code == test.expected_code);
    CHECK(interp.prints == test.expected_prints);
    CHECK(vm.prints == test.expected_prints);
    CHECK(jit.prints == test.expected_prints);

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
    CHECK(run.exit_code != 0);
    CHECK(run.output.find(std::to_string(test.forbidden_destructor_print)) ==
          std::string::npos);
    if (run.exit_code == 0 ||
        run.output.find(std::to_string(test.forbidden_destructor_print)) !=
            std::string::npos) {
        std::cerr << label << ": AOT runtime-error path unexpected exit/output:\n"
                  << run.output << '\n';
    }
}

// Cross-module teardown order: modules are torn down in reverse init_order
// (a module before its dependencies). The VM and the JIT share this order;
// each module's own hidden teardown function destroys its globals in reverse
// construction order. The loader's init_order determines construction order.
void test_cross_module_teardown_order() {
    const std::string source_a =
        "class CA {\n"
        "    public {\n"
        "        ~CA() { print(1); }\n"
        "    }\n"
        "}\n"
        "CA ga;\n"
        "int main() { print(9); return 0; }\n";
    const std::string source_b =
        "class CB {\n"
        "    public {\n"
        "        ~CB() { print(2); }\n"
        "    }\n"
        "}\n"
        "CB gb;\n";
    Pipeline a = build_pipeline(source_a);
    Pipeline b = build_pipeline(source_b, false);
    if (!pipeline_ready(a, "m1db2btd_merge_a", source_a)) return;
    if (!pipeline_ready(b, "m1db2btd_merge_b", source_b)) return;
    CHECK(a.loaded.modules.size() == 1);
    CHECK(b.loaded.modules.size() == 1);
    if (a.loaded.modules.empty() || b.loaded.modules.empty()) return;
    CHECK(a.loaded.modules[0].hidden_teardown_function !=
          backend::kLoadedNoIndex);
    CHECK(b.loaded.modules[0].hidden_teardown_function !=
          backend::kLoadedNoIndex);

    // init_order [A, B]: B is torn down first, then A.
    backend::LoadedProgram a_then_b = merge_modules(a, b);
    const Observed vm_a_then_b = run_vm_loaded(a_then_b);
    const Observed jit_a_then_b = run_jit_loaded(a_then_b);
    CHECK(vm_a_then_b.result.ok);
    CHECK(jit_a_then_b.result.ok);
    CHECK(vm_a_then_b.result.exit_code == 0);
    CHECK(jit_a_then_b.result.exit_code == 0);
    CHECK(vm_a_then_b.prints == (std::vector<int64_t>{9, 2, 1}));
    CHECK(jit_a_then_b.prints == (std::vector<int64_t>{9, 2, 1}));

    // init_order [B, A]: A is torn down first, then B.
    backend::LoadedProgram b_then_a = merge_modules(b, a);
    const Observed vm_b_then_a = run_vm_loaded(b_then_a);
    const Observed jit_b_then_a = run_jit_loaded(b_then_a);
    CHECK(vm_b_then_a.result.ok);
    CHECK(jit_b_then_a.result.ok);
    CHECK(vm_b_then_a.result.exit_code == 0);
    CHECK(jit_b_then_a.result.exit_code == 0);
    CHECK(vm_b_then_a.prints == (std::vector<int64_t>{9, 1, 2}));
    CHECK(jit_b_then_a.prints == (std::vector<int64_t>{9, 1, 2}));

    if (vm_a_then_b.prints != (std::vector<int64_t>{9, 2, 1}) ||
        jit_a_then_b.prints != (std::vector<int64_t>{9, 2, 1}) ||
        vm_b_then_a.prints != (std::vector<int64_t>{9, 1, 2}) ||
        jit_b_then_a.prints != (std::vector<int64_t>{9, 1, 2})) {
        std::cerr << "m1db2btd_cross_module_teardown_order: printed sequence "
                     "mismatch\n";
    }
}

// Structural agreement across D17 -> D37 -> RCS1 loader. These checks also
// pin the "no false lifecycle" rule: only a class-object global with a
// concrete destructor chain adds the hidden teardown function, so M0 globals,
// class globals of trivial classes and class locals keep their old IR.
void test_teardown_structure() {
    {
        const std::string source =
            "int g = 1;\nint h;\nint main() { return g + h + 1; }\n";
        Pipeline pipeline = build_pipeline(source);
        if (!pipeline_ready(pipeline, "m1db2btd_structure_m0", source)) {
            return;
        }
        const rcif::IrModule ir = pipeline.file.ir();
        CHECK(ir.functions.size() == 1);
        CHECK(!any_teardown_flag(ir));
        CHECK(pipeline.loaded.modules.size() == 1);
        if (!pipeline.loaded.modules.empty()) {
            const backend::LoadedModule& module = pipeline.loaded.modules[0];
            CHECK(module.hidden_init_function == backend::kLoadedNoIndex);
            CHECK(module.hidden_teardown_function == backend::kLoadedNoIndex);
        }
    }
    {
        const std::string source =
            "class C {\n"
            "    int x;\n"
            "    public {\n"
            "        C(int v) : x(v) { }\n"
            "        int get() const { return x; }\n"
            "    }\n"
            "}\n"
            "C g(5);\n"
            "int main() { return g.get(); }\n";
        Pipeline pipeline = build_pipeline(source);
        if (!pipeline_ready(pipeline, "m1db2btd_structure_trivial", source)) {
            return;
        }
        CHECK(!any_teardown_flag(pipeline.file.ir()));
        CHECK(pipeline.loaded.modules.size() == 1);
        if (!pipeline.loaded.modules.empty()) {
            const backend::LoadedModule& module = pipeline.loaded.modules[0];
            CHECK(module.hidden_init_function != backend::kLoadedNoIndex);
            CHECK(module.hidden_teardown_function == backend::kLoadedNoIndex);
        }
    }
    {
        const std::string source =
            "class C {\n"
            "    public {\n"
            "        ~C() { print(1); }\n"
            "    }\n"
            "}\n"
            "int main() { C c; return 0; }\n";
        Pipeline pipeline = build_pipeline(source);
        if (!pipeline_ready(pipeline, "m1db2btd_structure_local", source)) {
            return;
        }
        CHECK(!any_teardown_flag(pipeline.file.ir()));
        CHECK(pipeline.loaded.modules.size() == 1);
        if (!pipeline.loaded.modules.empty()) {
            const backend::LoadedModule& module = pipeline.loaded.modules[0];
            CHECK(module.hidden_init_function == backend::kLoadedNoIndex);
            CHECK(module.hidden_teardown_function == backend::kLoadedNoIndex);
        }
    }
    {
        const std::string source =
            "class C {\n"
            "    public {\n"
            "        ~C() { print(9); }\n"
            "    }\n"
            "}\n"
            "C g;\n"
            "int main() { return 0; }\n";
        Pipeline pipeline = build_pipeline(source);
        if (!pipeline_ready(pipeline, "m1db2btd_structure_destructible",
                            source)) {
            return;
        }
        const rcif::IrModule ir = pipeline.file.ir();
        int flagged = 0;
        for (const rcif::Function& function : ir.functions) {
            if ((function.flags & rcif::kFunctionFlagModuleTeardown) == 0) {
                continue;
            }
            ++flagged;
            CHECK(function.symbol_id == 0);
            CHECK(function.flags == rcif::kFunctionFlagModuleTeardown);
            CHECK(function.local_count == 0);
        }
        CHECK(flagged == 1);

        int d37_teardown = 0;
        for (const backend::D37Function& function : pipeline.module.functions) {
            if (function.hidden_teardown) ++d37_teardown;
        }
        CHECK(d37_teardown == 1);

        CHECK(pipeline.loaded.modules.size() == 1);
        if (!pipeline.loaded.modules.empty()) {
            const backend::LoadedModule& module = pipeline.loaded.modules[0];
            CHECK(module.hidden_init_function != backend::kLoadedNoIndex);
            CHECK(module.hidden_teardown_function != backend::kLoadedNoIndex);
            CHECK(module.hidden_teardown_function !=
                  module.hidden_init_function);
            if (module.hidden_init_function != backend::kLoadedNoIndex &&
                module.hidden_teardown_function != backend::kLoadedNoIndex) {
                const backend::LoadedFunction& init =
                    module.functions[module.hidden_init_function];
                const backend::LoadedFunction& teardown =
                    module.functions[module.hidden_teardown_function];
                CHECK(init.hidden_init);
                CHECK(!init.hidden_teardown);
                CHECK(teardown.hidden_teardown);
                CHECK(!teardown.hidden_init);
                CHECK(teardown.symbol_id == 0);
                CHECK(teardown.return_type_id == 0);
                CHECK(teardown.parameter_count == 0);
            }
            CHECK(!module.functions.empty());
            if (!module.functions.empty()) {
                CHECK(module.functions.back().hidden_teardown);
            }
        }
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
        std::cerr << "rc_m1d_b2b_teardown_tests: no gcc-compatible driver found; "
                     "native AOT execution is skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_m1d_b2b_teardown_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }

    test_teardown_structure();
    test_cross_module_teardown_order();

    // Runtime errors must not run global destructors either. The interpreter,
    // VM and JIT report the runtime failure; the AOT exe exits nonzero and its
    // output must not contain the destructor marker.
    const std::vector<ErrorCase> error_cases = {
        {"m1db2btd_runtime_error_skips_global_destructors",
         R"RC(class C {
    public {
        ~C() { print(987654); }
    }
}
C g;
int main() { print(1); int z = 0; return 10 / z; }
)RC",
         "E_RUNTIME_DIV_ZERO", {1}, 987654},
        {"m1db2btd_destructor_runtime_error_stops_teardown",
         R"RC(class C {
    int id;
    public {
        C(int i) : id(i) { }
        ~C() { int z = 0; print(4242 + id); print(100 / z); }
    }
}
C a(1);
C b(2);
int main() { return 0; }
)RC",
         "E_RUNTIME_DIV_ZERO", {4244}, 4243},
    };
    for (const ErrorCase& test : error_cases) {
        run_error_case(test);
    }

    std::error_code cleanup_error;
    std::filesystem::remove_all(g_root, cleanup_error);

    std::cout << "M1D-B2b module teardown parity tests: " << passed
              << " checks passed"
              << (failed == 0 ? "" : ", ")
              << (failed == 0 ? "" : std::to_string(failed) + " failed")
              << '\n';
    return failed == 0 ? 0 : 1;
}
