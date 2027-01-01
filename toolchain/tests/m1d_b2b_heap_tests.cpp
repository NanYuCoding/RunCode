// M1D-B2b non-class heap new/new[]/delete backend parity tests.
//
// Every positive case is compiled by the real front end, lowered to D17
// RCIF1, mapped to D37, emitted into a real RCS1 container, loaded/linked,
// verified, and executed by the D37 VM, the D37 JIT and the AST interpreter
// with the same exit code and captured host output. When a gcc-compatible
// assembler/link driver is available the same source is also built through the
// RunCodeCompiler `aot` CLI and executed natively. Runtime-error cases compare
// the stable error code across the interpreter, VM and JIT and check the
// native AOT diagnostic/exit status.
//
// M1D-B2b adds `new T` / `new T[n]` for non-class T and unified delete: D17
// New covers single objects (all engines use D37 NEW_OBJECT), D17 NewArray
// covers arrays (D37 NEW_ARRAY with the element type in `a` and the runtime
// count on the stack), and D37 DELETE releases any live heap allocation.
// new C[n], class-object globals by value, class copies/by-value
// parameters/returns/fields, multiple inheritance and a full vtable remain
// outside this slice (fixed class-array variables are covered by
// rc_m1d_b2b_arrays_tests).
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

// ---------------------------------------------------------------------------
// M1D-B2b positive executable cases
// ---------------------------------------------------------------------------

const std::vector<ExecCase>& exec_cases() {
    static const std::vector<ExecCase> cases = {
        {"m1db2_new_int_zero_initialized",
         R"RC(int main() {
    int* p = new int;
    print(*p);
    *p = 7;
    print(p[0]);
    delete p;
    return 0;
}
)RC",
         0, {0, 7}},
        {"m1db2_new_float_double",
         R"RC(int main() {
    double* d = new double;
    *d = 2.5;
    float* f = new float;
    *f = (float)1.5;
    print((int)(*d + (double)*f));
    delete d;
    delete f;
    return 0;
}
)RC",
         0, {4}},
        {"m1db2_new_bool_char_unsigned_long",
         R"RC(int main() {
    bool* b = new bool;
    *b = true;
    char* c = new char;
    *c = 65;
    unsigned int* u = new unsigned int;
    *u = (unsigned int)42;
    long* l = new long;
    *l = 1000000;
    print((int)*b + (int)*c + (int)*u + (int)(*l / 1000000));
    delete b;
    delete c;
    delete u;
    delete l;
    return 0;
}
)RC",
         0, {109}},
        {"m1db2_new_enum",
         R"RC(enum E { A, B }
int main() {
    E* p = new E;
    print((int)*p);
    *p = E::B;
    print((int)*p);
    delete p;
    return 0;
}
)RC",
         0, {0, 1}},
        {"m1db2_new_pointer_object",
         R"RC(int main() {
    int** pp = new int*;
    *pp = new int;
    **pp = 9;
    print(**pp);
    delete *pp;
    delete pp;
    return 0;
}
)RC",
         0, {9}},
        {"m1db2_new_struct_zero_initialized",
         R"RC(struct S { int x; int y; }
int main() {
    S* s = new S;
    print(s->x + s->y);
    s->x = 2;
    s->y = 5;
    print(s->x + s->y);
    delete s;
    return 0;
}
)RC",
         0, {0, 7}},
        {"m1db2_new_nominal_alias",
         R"RC(type A int
int main() {
    A* p = new A;
    *p = (A)6;
    print((int)*p);
    A* a = new A[2];
    a[0] = (A)1;
    a[1] = (A)2;
    print((int)a[0] + (int)a[1]);
    delete p;
    delete a;
    return 0;
}
)RC",
         0, {6, 3}},
        {"m1db2_new_int_array_literal",
         R"RC(int main() {
    int* a = new int[3];
    print(a[0] + a[1] + a[2]);
    a[0] = 1;
    a[1] = 2;
    a[2] = 3;
    print(a[0] + a[1] + a[2]);
    delete a;
    return 0;
}
)RC",
         0, {0, 6}},
        {"m1db2_new_int_array_variable",
         R"RC(int main() {
    int n = 4;
    int* a = new int[n];
    for (int i = 0; i < n; ++i) { a[i] = i + 1; }
    print(a[0] + a[n - 1]);
    delete a;
    return 0;
}
)RC",
         0, {5}},
        {"m1db2_new_double_array_variable",
         R"RC(int main() {
    int n = 3;
    double* d = new double[n];
    d[0] = 1.5;
    d[1] = 2.5;
    d[2] = 3.0;
    print((int)(d[0] + d[1] + d[2]));
    delete d;
    return 0;
}
)RC",
         0, {7}},
        {"m1db2_new_struct_array_variable",
         R"RC(struct S { int x; int y; }
int main() {
    int n = 3;
    S* s = new S[n];
    s[0].x = 1;
    s[0].y = 2;
    s[1].x = 3;
    s[1].y = 4;
    s[2].x = 5;
    s[2].y = 6;
    print(s[0].x + s[0].y + s[1].x + s[1].y + s[2].x + s[2].y);
    delete s;
    return 0;
}
)RC",
         0, {21}},
        {"m1db2_new_pointer_array_variable",
         R"RC(int main() {
    int n = 2;
    int** a = new int*[n];
    a[0] = new int;
    a[1] = new int;
    *a[0] = 4;
    *a[1] = 5;
    print(*a[0] + *a[1]);
    delete a[0];
    delete a[1];
    delete a;
    return 0;
}
)RC",
         0, {9}},
        {"m1db2_delete_null_pointers",
         R"RC(int main() {
    int* p = nullptr;
    delete p;
    delete nullptr;
    int* q = nullptr;
    delete q;
    return 0;
}
)RC",
         0, {}},
        {"m1db2_delete_array_start_address",
         R"RC(int main() {
    int* p = new int[3];
    p[0] = 8;
    int* q = &p[0];
    print(q[0]);
    delete q;
    return 0;
}
)RC",
         0, {8}},
        {"m1db2_new_delete_loop",
         R"RC(int main() {
    int total = 0;
    for (int i = 0; i < 100; ++i) {
        int* p = new int[2];
        p[0] = i;
        p[1] = i + 1;
        total = total + p[0] + p[1];
        delete p;
    }
    print(total);
    return 0;
}
)RC",
         0, {10000}},
        {"m1db2_new_array_returned_from_function",
         R"RC(int* make(int v) {
    int* p = new int[2];
    p[0] = v;
    p[1] = v + 1;
    return p;
}
int main() {
    int* p = make(40);
    print(p[0] + p[1]);
    delete p;
    return 0;
}
)RC",
         0, {81}},
        {"m1db2_new_array_zero_count",
         R"RC(int main() {
    int n = 0;
    int* a = new int[n];
    int* b = new int[0];
    delete a;
    delete b;
    return 7;
}
)RC",
         7, {}},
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
// Runtime-error cases
// ---------------------------------------------------------------------------

struct RuntimeErrorCase {
    const char* name;
    const char* source;
    const char* expected_code;
};

void run_runtime_error_case(const RuntimeErrorCase& test) {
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

    const Outcome interp = run_interpreter(pipeline);
    const Outcome vm = run_vm(pipeline);
    const Outcome jit = run_jit(pipeline);
    CHECK(!interp.result.ok);
    CHECK(!vm.result.ok);
    CHECK(!jit.result.ok);
    CHECK(interp.result.error_code == test.expected_code);
    CHECK(vm.result.error_code == test.expected_code);
    CHECK(jit.result.error_code == test.expected_code);
    if (interp.result.ok || vm.result.ok || jit.result.ok ||
        interp.result.error_code != test.expected_code ||
        vm.result.error_code != test.expected_code ||
        jit.result.error_code != test.expected_code) {
        std::cerr << label << ": expected runtime error " << test.expected_code
                  << ", got interp=" << interp.result.error_code
                  << " vm=" << vm.result.error_code
                  << " jit=" << jit.result.error_code << '\n';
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
    CHECK(run.exit_code == 1);
    const std::string marker =
        std::string("runtime error[") + test.expected_code + "]";
    CHECK(run.output.find(marker) != std::string::npos);
    if (run.exit_code != 1 || run.output.find(marker) == std::string::npos) {
        std::cerr << label << ": AOT expected runtime error " << test.expected_code
                  << ", got exit " << run.exit_code << " output:\n"
                  << run.output << '\n';
    }
}

// ---------------------------------------------------------------------------
// Compile-error cases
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
        std::cerr << "rc_m1d_b2b_heap_tests: no gcc-compatible driver found; "
                     "native AOT execution is skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_m1d_b2b_heap_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const ExecCase& test : exec_cases()) {
        run_exec_case(test);
    }

    const std::vector<RuntimeErrorCase> runtime_errors = {
        {"m1db2_delete_local_scalar_pointer",
         R"RC(int main() {
    int x = 1;
    int* p = &x;
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE"},
        {"m1db2_double_delete_scalar",
         R"RC(int main() {
    int* p = new int;
    delete p;
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE"},
        {"m1db2_double_delete_array",
         R"RC(int main() {
    int* p = new int[2];
    delete p;
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE"},
        {"m1db2_interior_delete_array",
         R"RC(int main() {
    int* p = new int[3];
    int* q = &p[1];
    delete q;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE"},
        {"m1db2_interior_delete_struct_array",
         R"RC(struct S { int x; }
int main() {
    S* p = new S[2];
    S* q = &p[1];
    delete q;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE"},
        {"m1db2_delete_local_struct_pointer",
         R"RC(struct S { int x; }
int main() {
    S s;
    S* p = &s;
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE"},
        {"m1db2_delete_local_array_element",
         R"RC(int main() {
    int[2] a = {1, 2};
    int* p = &a[0];
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_BAD_DELETE"},
        {"m1db2_negative_new_array_count",
         R"RC(int main() {
    int n = -1;
    int* p = new int[n];
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_OUT_OF_MEMORY"},
        {"m1db2_new_array_allocation_too_large",
         R"RC(int main() {
    int* p = new int[5000000];
    delete p;
    return 0;
}
)RC",
         "E_RUNTIME_OUT_OF_MEMORY"},
    };
    for (const RuntimeErrorCase& test : runtime_errors) {
        run_runtime_error_case(test);
    }

    const std::vector<CompileErrorCase> compile_errors = {
        {"m1db2_new_void_rejected",
         R"RC(int main() { int* p = new void; return 0; })RC",
         "E_SEMA_NEW_TYPE"},
        {"m1db2_new_reference_rejected",
         R"RC(int main() { int* p = new int&; return 0; })RC",
         "E_SEMA_NEW_TYPE"},
        {"m1db2_new_const_rejected",
         R"RC(int main() { int* p = new const int; return 0; })RC",
         "E_SEMA_NEW_TYPE"},
        {"m1db2_class_array_param_rejected",
         R"RC(class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; })RC",
         "E_SEMA_PARAM_ARRAY"},
        {"m1db2_new_array_with_arguments_rejected",
         R"RC(int main() { int* p = new int[2](1); return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        {"m1db2_delete_array_syntax_rejected",
         R"RC(int main() { int* p = nullptr; delete[] p; return 0; })RC",
         "E_PARSE_UNSUPPORTED_OPERATOR"},
        {"m1db2_new_array_non_integer_count_rejected",
         R"RC(int main() { int* p = new int[2.5]; return 0; })RC",
         "E_SEMA_ARRAY_SIZE"},
        {"m1db2_new_non_class_arguments_rejected",
         R"RC(int main() { int* p = new int(1); return 0; })RC",
         "E_SEMA_NEW_TYPE"},
        {"m1db2_delete_void_pointer_rejected",
         R"RC(int main() { void* p = nullptr; delete p; return 0; })RC",
         "E_SEMA_DELETE_TYPE"},
    };
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    std::cout << "rc_m1d_b2b_heap_tests: " << passed << " passed, " << failed
              << " failed\n";
    std::filesystem::remove_all(g_root, error);
    return failed == 0 ? 0 : 1;
}
