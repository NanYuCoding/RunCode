// D17 RCIF1 -> native Windows x64 AOT stage-1 tests.
//
// The real compiler chain (RC source -> D17 RCIF1 -> AOT x64 assembly -> system
// gcc assemble/link) feeds a standalone native executable.  Its exit code and
// captured stdout are compared with the D37 VM, the D37 JIT and the M0 AST
// interpreter.  Rejection tests cover unsupported D17 opcodes/features and
// malformed RCIF1, and CLI tests cover `emit-aot-asm` and `aot` exit codes.
//
// The executable/CLI tests need a Windows x64 host and a gcc-compatible
// assembler/link driver (w64devkit).  The test receives RunCodeCompiler,
// CMAKE_CXX_COMPILER and the M0 conformance manifest as arguments.

#include "rc/aot/aot_x64.hpp"
#include "rc/backend/d37_backend.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/rcif.hpp"
#include "rc/runner/d37_jit.hpp"
#include "rc/runner/d37_vm.hpp"
#include "rc/runner/interpreter.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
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
namespace fmt = rc::format;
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

std::string read_file(const std::filesystem::path& path, bool& ok) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        ok = false;
        return {};
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    ok = true;
    return buffer.str();
}

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> fields;
    std::size_t start = 0;
    while (true) {
        const std::size_t tab = line.find('\t', start);
        if (tab == std::string::npos) {
            fields.push_back(line.substr(start));
            break;
        }
        fields.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
    return fields;
}

// ---------------------------------------------------------------------------
// Process execution and stdout capture (Windows only)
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

bool parse_prints(const std::string& output, std::vector<std::int64_t>& prints) {
    prints.clear();
    std::size_t start = 0;
    while (start < output.size()) {
        const std::size_t end = output.find('\n', start);
        std::string line =
            output.substr(start, end == std::string::npos ? std::string::npos
                                                          : end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            char* parse_end = nullptr;
            errno = 0;
            const long long value =
                std::strtoll(line.c_str(), &parse_end, 10);
            if (errno != 0 || parse_end != line.c_str() + line.size()) {
                return false;
            }
            prints.push_back(static_cast<std::int64_t>(value));
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Compiler / D37 pipeline
// ---------------------------------------------------------------------------

struct SourcePipeline {
    rc::HostTable hosts;
    rc::Program program;
    rcif::RcifFile file;
    backend::D37Module module;
    fmt::Bytes container;
    backend::LoadedProgram loaded;
    rc::Diagnostics compile_diagnostics;
    rc::Diagnostics lowering_diagnostics;
    rc::Diagnostics backend_diagnostics;
    rc::Diagnostics emitter_diagnostics;
    rc::Diagnostics loader_diagnostics;
    bool ok = false;
};

SourcePipeline build_pipeline(const std::string& source, bool require_main) {
    SourcePipeline pipeline;
    rc::Compiler compiler;
    pipeline.hosts = compiler.hosts();
    if (!compiler.compile(source, pipeline.program,
                          pipeline.compile_diagnostics, require_main)) {
        return pipeline;
    }
    if (!rc::lower_to_rcif(pipeline.program, pipeline.hosts, pipeline.file,
                           pipeline.lowering_diagnostics)) {
        return pipeline;
    }
    if (!backend::lower_to_d37(pipeline.file, pipeline.module,
                               pipeline.backend_diagnostics)) {
        return pipeline;
    }
    if (!backend::emit_rcs_container(pipeline.module, pipeline.container,
                                     pipeline.emitter_diagnostics)) {
        return pipeline;
    }
    if (!backend::load_and_link_rcs(pipeline.container, pipeline.loaded,
                                    pipeline.loader_diagnostics)) {
        return pipeline;
    }
    pipeline.ok = true;
    return pipeline;
}

struct Outcome {
    rc::ExecutionResult result;
    std::vector<std::int64_t> prints;
};

Outcome run_vm(const backend::LoadedProgram& loaded) {
    Outcome outcome;
    rc::D37VM vm(loaded, [&outcome](std::int64_t value) {
        outcome.prints.push_back(value);
    });
    outcome.result = vm.run("main");
    return outcome;
}

Outcome run_jit(const backend::LoadedProgram& loaded) {
    Outcome outcome;
    rc::D37JIT::PrintFunction print = [&outcome](std::int64_t value) {
        outcome.prints.push_back(value);
    };
    rc::D37JIT jit(loaded, print);
    outcome.result = jit.run("main");
    return outcome;
}

Outcome run_m0(const SourcePipeline& pipeline) {
    Outcome outcome;
    rc::Interpreter interpreter(
        pipeline.program, pipeline.hosts,
        [&outcome](std::int64_t value) {
            outcome.prints.push_back(value);
        });
    outcome.result = interpreter.run();
    return outcome;
}

bool lower_for_aot(const std::string& source, rcif::RcifFile& file,
                   rc::Diagnostics& diagnostics, const char* label) {
    rc::Program program;
    rc::Compiler compiler;
    if (!compiler.compile(source, program, diagnostics, true)) {
        std::cerr << label << ": compile failed:\n"
                  << diagnostics.format("<test>") << "source:\n"
                  << source << '\n';
        return false;
    }
    if (!rc::lower_to_rcif(program, compiler.hosts(), file, diagnostics)) {
        std::cerr << label << ": D17 lowering failed:\n"
                  << diagnostics.format("<test>") << "source:\n"
                  << source << '\n';
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Executable test harness
// ---------------------------------------------------------------------------

std::string g_compiler_cli;
std::string g_gcc;
std::filesystem::path g_root;
std::filesystem::path g_manifest;
int g_counter = 0;

std::string choose_gcc(const std::string& given) {
    namespace fs = std::filesystem;
    if (!given.empty()) {
        std::error_code error;
        fs::path path(given);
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

std::filesystem::path new_source_path(const std::string& label,
                                      const std::string& source) {
    const int index = ++g_counter;
    const std::filesystem::path path =
        g_root / (label + "_" + std::to_string(index) + ".rc");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    CHECK(static_cast<bool>(output));
    if (output) output << source;
    return path;
}

std::filesystem::path new_output_path(const std::string& label,
                                      const char* suffix) {
    const int index = ++g_counter;
    return g_root / (label + "_" + std::to_string(index) + suffix);
}

ProcessResult run_cli(const std::vector<std::string>& args) {
    return run_capture(g_compiler_cli, args);
}

// Runs a source program through the CLI AOT path, executes the resulting
// native executable and compares exit code + stdout prints with the D37 VM,
// the D37 JIT and the M0 AST interpreter.
void check_aot_source(const std::string& label, const std::string& source) {
    SourcePipeline pipeline = build_pipeline(source, true);
    CHECK(pipeline.ok);
    if (!pipeline.ok) {
        std::cerr << label << ": pipeline failed\n"
                  << pipeline.compile_diagnostics.format("<test>")
                  << pipeline.lowering_diagnostics.format("<test>")
                  << pipeline.backend_diagnostics.format("<test>")
                  << pipeline.emitter_diagnostics.format("<test>")
                  << pipeline.loader_diagnostics.format("<test>")
                  << "source:\n" << source << '\n';
        return;
    }
    const Outcome vm = run_vm(pipeline.loaded);
    const Outcome jit = run_jit(pipeline.loaded);
    const Outcome m0 = run_m0(pipeline);
    CHECK(vm.result.ok);
    CHECK(jit.result.ok);
    CHECK(m0.result.ok);
    if (!vm.result.ok || !jit.result.ok || !m0.result.ok) {
        std::cerr << label << ": runtime failure vm["
                  << vm.result.error_code << ":" << vm.result.error_message
                  << "] jit[" << jit.result.error_code << ":"
                  << jit.result.error_message << "] m0["
                  << m0.result.error_code << ":" << m0.result.error_message
                  << "]\nsource:\n" << source << '\n';
        return;
    }
    CHECK(vm.result.exit_code == jit.result.exit_code);
    CHECK(vm.prints == jit.prints);
    CHECK(vm.result.exit_code == m0.result.exit_code);
    CHECK(vm.prints == m0.prints);

    if (g_gcc.empty()) return;
    const std::filesystem::path source_path = new_source_path(label, source);
    const std::filesystem::path exe_path = new_output_path(label, ".exe");
    const ProcessResult build =
        run_cli({"aot", source_path.string(), exe_path.string()});
    CHECK(build.started);
    CHECK(build.exit_code == 0);
    if (!build.started || build.exit_code != 0) {
        std::cerr << label << ": AOT CLI failed (exit " << build.exit_code
                  << "):\n" << build.output << '\n';
        return;
    }
    const ProcessResult run = run_capture(exe_path.string(), {});
    CHECK(run.started);
    if (!run.started) {
        std::cerr << label << ": native executable did not start\n";
        return;
    }
    std::vector<std::int64_t> prints;
    const bool parsed = parse_prints(run.output, prints);
    CHECK(parsed);
    if (!parsed) {
        std::cerr << label << ": cannot parse native stdout:\n"
                  << run.output << '\n';
    }
    CHECK(run.exit_code ==
          static_cast<unsigned long>(vm.result.exit_code));
    CHECK(prints == vm.prints);
    if (run.exit_code != static_cast<unsigned long>(vm.result.exit_code) ||
        prints != vm.prints) {
        std::cerr << label << ": AOT mismatch; AOT exit " << run.exit_code
                  << " prints:";
        for (std::int64_t value : prints) std::cerr << ' ' << value;
        std::cerr << "\n  VM exit " << vm.result.exit_code << " prints:";
        for (std::int64_t value : vm.prints) std::cerr << ' ' << value;
        std::cerr << "\nsource:\n" << source << '\n';
    }
    CHECK(prints == jit.prints);
    CHECK(prints == m0.prints);
    CHECK(run.exit_code == static_cast<unsigned long>(jit.result.exit_code));
    CHECK(run.exit_code == static_cast<unsigned long>(m0.result.exit_code));
}

// ---------------------------------------------------------------------------
// AOT source acceptance cases (scalar/control/call/global/init/exit/print)
// ---------------------------------------------------------------------------

void test_aot_source_cases() {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"basic_arithmetic",
         R"RC(int main() {
    int a = 7;
    int b = 3;
    int c = a + b * 2;
    print(c);
    return c;
}
)RC"},
        {"return_negative_low_byte",
         R"RC(int main() { return -1; }
)RC"},
        {"return_300_low_byte",
         R"RC(int main() { return 300; }
)RC"},
        {"control_flow_switch_ternary",
         R"RC(int pick(int x) { return x > 3 ? x * 2 : x + 10; }
int main() {
    int s = 0;
    int i = 0;
    for (i = 0; i < 8; i = i + 1) {
        switch (i) {
            case 0: s = s + 1; break;
            case 1: s = s + 2; break;
            default: s = s + 10; break;
        }
        if (i == 5) { break; }
    }
    int j = 0;
    do { j = j + 1; } while (j < 3);
    print(s); print(j); print(pick(2)); print(pick(9));
    print(pick(3) + pick(4));
    return s + j;
}
)RC"},
        {"signed_unsigned_negation",
         R"RC(int main() {
    unsigned int u = 5;
    u = -u;
    unsigned long ul = 7;
    ul = -ul;
    print((int)u); print((int)ul);
    return (int)(u + ul);
}
)RC"},
        {"unsigned_arithmetic",
         R"RC(int main() {
    unsigned int u = 4000000000;
    u = u / 3;
    u = u % 1000;
    unsigned long ul = 9223372036854775808;
    ul = ul + 9223372036854775807;
    ul = ul / 7;
    print((int)u);
    print((int)(ul % 100000));
    return (int)(u + (ul % 251));
}
)RC"},
        {"widths_casts",
         R"RC(int main() {
    char c = -5;
    short s = -300;
    unsigned char uc = 250;
    unsigned short us = 65000;
    long l = -1234567890123;
    unsigned long ul = 12345678901234567;
    int r = 0;
    r = r + c; r = r + s; r = r + uc; r = r + us;
    print(r);
    print((int)(l % 100));
    print((int)(ul % 7));
    print((int)(c * s));
    print((int)(uc - 300));
    return r & 255;
}
)RC"},
        {"negative_division_modulo",
         R"RC(int main() {
    int a = -17;
    print(a / 5);
    print(a % 5);
    print((int)((unsigned int)a));
    unsigned int z = 17;
    print((int)(z / 5));
    print((int)(z % 5));
    print((int)(a >> 2));
    print((int)(z >> 2));
    return 0;
}
)RC"},
        {"bool_logic",
         R"RC(bool is_even(int x) { return (x % 2) == 0; }
bool both(bool a, bool b) { return a && b; }
bool either(bool a, bool b) { return a || b; }
int main() {
    bool a = is_even(4);
    bool b = both(a, false);
    bool c = either(a, !b);
    if (c && a) { print(5); }
    return (int)a + (int)b + (int)c;
}
)RC"},
        {"recursion_multiarg_more_than_four",
         R"RC(int fib(int n) {
    if (n < 2) { return n; }
    return fib(n - 1) + fib(n - 2);
}
long sum8(long a, long b, long c, long d, long e, long f, long g, long h) {
    return a + b + c + d + e + f + g + h;
}
void say(int x) { print(x); }
int main() {
    say(fib(10));
    print((int)sum8(1, 2, 3, 4, 5, 6, 7, 8));
    return fib(7);
}
)RC"},
        {"globals_and_hidden_init_calling_user_code",
         R"RC(int counter = 3;
int start = counter * 2 + 1;
int mark(int x) { print(x); return x + 1; }
int inc = mark(10);
int main() {
    print(counter);
    print(start);
    print(inc);
    counter = counter + inc;
    return counter;
}
)RC"},
        {"globals_runtime_chain",
         R"RC(int g = 0;
int make(int x) { g = g + x; return g; }
int a = make(2);
int b = make(3);
int main() { print(a); print(b); print(g); return g; }
)RC"},
        {"globals_zero_const_widths",
         R"RC(char gc = -5;
unsigned char guc = 250;
short gs = -300;
unsigned short gus = 65000;
long gl = -1234567890123;
unsigned long gul = 12345678901234567;
bool gb = true;
int gzero;
int main() {
    print((int)gc + (int)guc + (int)gs + (int)gus);
    print((int)(gl % 100));
    print((int)(gul % 7));
    print(gzero);
    return (int)gb;
}
)RC"},
        {"host_print_expression_value",
         R"RC(int r = print(5);
int main() {
    print(-5);
    print(1000000);
    print(r);
    return print(9);
}
)RC"},
        {"exit_in_nested_function",
         R"RC(int stop(int x) { print(x); exit(x + 100); return 0; }
int main() { print(1); stop(7); print(2); return 3; }
)RC"},
        {"enum_and_nominal_scalar",
         R"RC(enum Color { Red, Green = 5, Blue }
type UserID int
type Score long
Color choose(Color c) {
    if (c == Color::Green) { return Color::Blue; }
    return Color::Red;
}
UserID to_user(int x) { return (UserID)x; }
int from_user(UserID u) { return (int)u; }
Score mix(UserID u, Score s) { return (Score)((long)(int)u + (long)s); }
int main() {
    Color c = Color::Green;
    Color d = choose(c);
    print((int)c);
    print((int)d);
    UserID u = (UserID)7;
    u = (UserID)((int)u + 1);
    print(from_user(u));
    print((int)to_user(42));
    print((int)(long)mix(u, (Score)(long)100));
    return (int)(c + d);
}
)RC"},
        {"defaults_and_void_function",
         R"RC(int add(int a = 2, int b = 3) { return a + b; }
void nothing() { return; }
int main() {
    nothing();
    print(add());
    print(add(5));
    print(add(, 7));
    return 0;
}
)RC"},
        {"compound_assignment_and_incdec",
         R"RC(int main() {
    int x = 5;
    x += 3;
    x -= 1;
    x *= 2;
    x /= 4;
    x %= 2;
    x <<= 4;
    x |= 9;
    x ^= 3;
    x &= 15;
    x++;
    ++x;
    x--;
    --x;
    print(x);
    return x;
}
)RC"},
        {"namespaces_and_overloads",
         R"RC(namespace N {
    int f(int x) { return x + 1; }
    int f(int x, int y) { return x * y; }
}
int main() {
    print(N::f(4));
    print(N::f(3, 5));
    return N::f(1);
}
)RC"},
        {"sizeof_and_shift_operations",
         R"RC(int main() {
    unsigned long s = sizeof(long);
    print((int)s);
    long b = 1;
    print((int)(b << 40 >> 40));
    int c = -1024;
    print(c >> 3);
    return (int)(s + 3);
}
)RC"},
        {"local_reference_and_pointer_address_storage",
         R"RC(int main() {
    int x = 1;
    int& r = x;
    r = 2;
    int* p = &x;
    *p = *p + 1;
    return x;
}
)RC"},
    };

    for (const auto& entry : cases) {
        check_aot_source(entry.first, entry.second);
    }
}

// ---------------------------------------------------------------------------
// Rejection tests
// ---------------------------------------------------------------------------

void expect_aot_unsupported_source(const std::string& label,
                                   const std::string& source,
                                   const std::string& expected_substring = {}) {
    rcif::RcifFile file;
    rc::Diagnostics diagnostics;
    if (!lower_for_aot(source, file, diagnostics, label.c_str())) {
        CHECK(false);
        return;
    }
    rc::Diagnostics aot_diagnostics;
    std::string assembly = "sentinel";
    const bool emitted =
        rc::aot::emit_aot_x64_assembly(file, assembly, aot_diagnostics);
    CHECK(!emitted);
    CHECK(assembly.empty());
    CHECK(!aot_diagnostics.entries().empty());
    if (!aot_diagnostics.entries().empty()) {
        CHECK(aot_diagnostics.entries().front().code ==
              rc::aot::kAotUnsupportedCode);
        std::cerr << "  [" << label << "] " << aot_diagnostics.format("<test>");
        if (!expected_substring.empty()) {
            CHECK(aot_diagnostics.format("<test>").find(expected_substring) !=
                  std::string::npos);
        }
    }
}

void test_aot_source_rejections() {
    expect_aot_unsupported_source(
        "float_local", "int main() { double d = 3.5; return (int)d; }\n",
        "floating-point");
    expect_aot_unsupported_source(
        "float_signature",
        "double f(double x) { return x + 1.0; }\n"
        "int main() { return (int)f(2.0); }\n",
        "floating-point");
    expect_aot_unsupported_source(
        "pointer_parameter",
        "int read(int* p) { return *p; }\n"
        "int main() { int x = 1; return read(&x); }\n",
        "pointer");
    expect_aot_unsupported_source(
        "pointer_return",
        "int* pick(int* p) { return p; }\n"
        "int main() { int x = 1; return *pick(&x); }\n",
        "pointer");
    expect_aot_unsupported_source(
        "pointer_global",
        "int* gp = nullptr;\nint main() { return 0; }\n", "pointer");
    expect_aot_unsupported_source(
        "array_local",
        "int main() { int[3] a = {1, 2, 3}; return a[1]; }\n",
        "ADDR_ELEM");
    expect_aot_unsupported_source(
        "array_global",
        "int[3] ga = {1, 2, 3};\nint main() { return ga[1]; }\n",
        "aggregate");
    expect_aot_unsupported_source(
        "struct_local",
        "struct S { int v; }\n"
        "int main() { S s = {1}; return s.v; }\n",
        "ADDR_FIELD");
    expect_aot_unsupported_source(
        "struct_global",
        "struct S { int v; }\nS gs = {1};\nint main() { return gs.v; }\n",
        "aggregate");
    expect_aot_unsupported_source(
        "reference_parameter",
        "int inc(int& x) { x = x + 1; return x; }\n"
        "int main() { int a = 1; return inc(a); }\n",
        "reference");
    expect_aot_unsupported_source(
        "reference_return",
        "int& get(int x) { return x; }\n"
        "int main() { int a = 1; return get(a); }\n",
        "reference");
    expect_aot_unsupported_source(
        "function_value_local",
        "int add(int a, int b) { return a + b; }\n"
        "int main() { int(int, int) f = add; return f(2, 3); }\n",
        "LOAD_FUNC");
    expect_aot_unsupported_source(
        "function_pointer_parameter",
        "int add(int a, int b) { return a + b; }\n"
        "int apply(int(int, int)* f, int a, int b) { return (*f)(a, b); }\n"
        "int main() { return apply(&add, 2, 3); }\n",
        "pointer");
    expect_aot_unsupported_source(
        "whole_program_unsupported_function",
        "int unused(double d) { return (int)d; }\n"
        "int main() { return 0; }\n",
        "floating-point");
}

rcif::RcifFile lower_ok_source(const std::string& source, const char* label) {
    rcif::RcifFile file;
    rc::Diagnostics diagnostics;
    const bool ok = lower_for_aot(source, file, diagnostics, label);
    CHECK(ok);
    return file;
}

void expect_malformed(rcif::RcifFile file, const char* label) {
    rc::Diagnostics diagnostics;
    std::string assembly = "sentinel";
    const bool emitted =
        rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics);
    CHECK(!emitted);
    CHECK(assembly.empty());
    CHECK(!diagnostics.entries().empty());
    if (!diagnostics.entries().empty()) {
        CHECK(diagnostics.entries().front().code ==
              rc::aot::kAotMalformedCode);
        CHECK(diagnostics.format("<test>").find("E_AOT_MALFORMED") !=
              std::string::npos);
        std::cerr << "  [" << label << "] " << diagnostics.format("<test>");
    } else {
        std::cerr << "  [" << label << "] no diagnostics\n";
    }
}

void expect_unsupported_file(rcif::RcifFile file, const char* label) {
    rc::Diagnostics diagnostics;
    std::string assembly = "sentinel";
    const bool emitted =
        rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics);
    CHECK(!emitted);
    CHECK(assembly.empty());
    CHECK(!diagnostics.entries().empty());
    if (!diagnostics.entries().empty()) {
        CHECK(diagnostics.entries().front().code ==
              rc::aot::kAotUnsupportedCode);
        std::cerr << "  [" << label << "] " << diagnostics.format("<test>");
    } else {
        std::cerr << "  [" << label << "] no diagnostics\n";
    }
}

void test_unsupported_opcodes() {
    const rcif::RcifFile base =
        lower_ok_source("int main() { return 0; }\n", "opcode base");
    const std::vector<std::uint16_t> unsupported = {
        static_cast<std::uint16_t>(rcif::Opcode::AddrField),
        static_cast<std::uint16_t>(rcif::Opcode::AddrElem),
        static_cast<std::uint16_t>(rcif::Opcode::Field),
        static_cast<std::uint16_t>(rcif::Opcode::Elem),
        static_cast<std::uint16_t>(rcif::Opcode::Bitcast),
        static_cast<std::uint16_t>(rcif::Opcode::CallIndirect),
        static_cast<std::uint16_t>(rcif::Opcode::CallMethod),
        static_cast<std::uint16_t>(rcif::Opcode::Land),
        static_cast<std::uint16_t>(rcif::Opcode::Lor),
        static_cast<std::uint16_t>(rcif::Opcode::LoadFunc),
        static_cast<std::uint16_t>(rcif::Opcode::New),
        static_cast<std::uint16_t>(rcif::Opcode::Delete),
        static_cast<std::uint16_t>(rcif::Opcode::Construct),
        static_cast<std::uint16_t>(rcif::Opcode::Destruct),
        static_cast<std::uint16_t>(rcif::Opcode::Copy),
        static_cast<std::uint16_t>(rcif::Opcode::Move),
        static_cast<std::uint16_t>(rcif::Opcode::MakeRecord),
        static_cast<std::uint16_t>(rcif::Opcode::Extract),
        static_cast<std::uint16_t>(rcif::Opcode::MakeArray),
        static_cast<std::uint16_t>(rcif::Opcode::TryBegin),
        static_cast<std::uint16_t>(rcif::Opcode::TryEnd),
        static_cast<std::uint16_t>(rcif::Opcode::Catch),
        static_cast<std::uint16_t>(rcif::Opcode::Cleanup),
        static_cast<std::uint16_t>(rcif::Opcode::TypeId),
    };
    for (const std::uint16_t opcode : unsupported) {
        rcif::RcifFile file = base;
        rcif::IrModule ir = file.ir();
        rcif::Instruction instruction;
        instruction.opcode = opcode;
        ir.functions[0].blocks[0].instructions.insert(
            ir.functions[0].blocks[0].instructions.begin(), instruction);
        file.set_ir(ir);
        expect_unsupported_file(file, "unsupported opcode");
    }
    // SWITCH and THROW are D17 terminators; replacing the last instruction
    // keeps the block structurally valid while exercising AOT rejection.
    for (const rcif::Opcode opcode : {rcif::Opcode::Switch, rcif::Opcode::Throw}) {
        rcif::RcifFile file = base;
        rcif::IrModule ir = file.ir();
        rcif::Instruction& last =
            ir.functions[0].blocks[0].instructions.back();
        last.opcode = static_cast<std::uint16_t>(opcode);
        last.flags = 0;
        last.type_ref = 0;
        last.operands.clear();
        file.set_ir(ir);
        expect_unsupported_file(file, "unsupported terminator opcode");
    }
}

void test_unsupported_features() {
    // Header target and required features.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "target base");
        file.header.target_id =
            static_cast<std::uint16_t>(rcif::TargetId::LinuxX64);
        expect_unsupported_file(file, "Linux target");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "feature base");
        file.header.required_features = rcif::kFeatureTemplates;
        expect_unsupported_file(file, "templates feature");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "segment base");
        fmt::Bytes payload{1, 2, 3};
        file.set_segment(rcif::SegmentId::Templates, payload,
                         rcif::kSegmentFlagOptional);
        expect_unsupported_file(file, "templates segment");
    }
    // DEPENDS records (no cross-module linking in AOT stage 1).
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "depends base");
        rcif::DependTable depends = file.depends();
        rcif::Depend depend;
        depend.name_ref = 0;
        depends.add(depend);
        file.set_depends(depends);
        expect_unsupported_file(file, "depends");
    }
    // Global flags.
    {
        rcif::RcifFile file =
            lower_ok_source("int g = 1;\nint main() { return g; }\n",
                            "global flags base");
        rcif::GlobalTable globals = file.globals();
        globals.globals[0].flags = rcif::kGlobalFlagThreadLocal;
        file.set_globals(globals);
        expect_unsupported_file(file, "thread-local global");
    }
    // Function target id, template flags and exception regions.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "function target base");
        rcif::IrModule ir = file.ir();
        ir.functions[0].target_id =
            static_cast<std::uint16_t>(rcif::TargetId::LinuxX64);
        file.set_ir(ir);
        expect_unsupported_file(file, "function target");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "template body base");
        rcif::IrModule ir = file.ir();
        ir.functions[0].flags = rcif::kFunctionFlagTemplateBody;
        ir.functions[0].template_id = 1;
        ir.functions[0].member_index = 0;
        file.set_ir(ir);
        expect_unsupported_file(file, "template body");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "exception base");
        rcif::IrModule ir = file.ir();
        rcif::ExceptionRecord exception;
        exception.try_block = 0;
        exception.catch_block = 0;
        exception.cleanup_block = 0;
        exception.catch_type = 0;
        exception.flags = 0;
        ir.functions[0].exceptions.push_back(exception);
        file.set_ir(ir);
        expect_unsupported_file(file, "exception region");
    }
    // Instruction flags (checked/other semantics).
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "instruction flag base");
        rcif::IrModule ir = file.ir();
        ir.functions[0].blocks[0].instructions[0].flags = 1;
        file.set_ir(ir);
        expect_unsupported_file(file, "instruction flags");
    }
    // Type flags indicating virtual/override/final/thread-local/vtable
    // features.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "type flags base");
        rcif::TypeTable types = file.types();
        types.types[0].flags |= rcif::kTypeFlagVirtual;
        file.set_types(types);
        expect_unsupported_file(file, "virtual type flag");
    }
    // Function with no symbol that is not the hidden init function.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "symbol-less base");
        rcif::IrModule ir = file.ir();
        ir.functions[0].symbol_id = 0;
        file.set_ir(ir);
        expect_unsupported_file(file, "symbol-less function");
    }
    // Non-print host imports.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { print(1); return 0; }\n",
                            "import name base");
        rcif::StringTable strings = file.strings();
        const std::uint32_t name_index = strings.add("puts");
        file.set_strings(strings);
        rcif::ImportTable imports = file.imports();
        CHECK(!imports.imports.empty());
        imports.imports[0].name_ref = name_index;
        file.set_imports(imports);
        expect_unsupported_file(file, "non-print import");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { print(1); return 0; }\n",
                            "import provider base");
        rcif::StringTable strings = file.strings();
        const std::uint32_t provider_index = strings.add("lib");
        file.set_strings(strings);
        rcif::ImportTable imports = file.imports();
        CHECK(!imports.imports.empty());
        imports.imports[0].provider_ref = provider_index;
        file.set_imports(imports);
        expect_unsupported_file(file, "non-host import provider");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { print(1); return 0; }\n",
                            "import kind base");
        rcif::ImportTable imports = file.imports();
        CHECK(!imports.imports.empty());
        imports.imports[0].kind = 1;
        file.set_imports(imports);
        expect_unsupported_file(file, "import kind");
    }
    // Unsupported symbol kinds and method signatures.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "symbol kind base");
        rcif::SymbolTable symbols = file.symbols();
        rcif::Symbol extra;
        extra.symbol_id = 900;
        extra.name_ref = 0;
        extra.kind = rcif::SymbolKind::Type;
        extra.flags = 0;
        extra.signature_ref = 0;
        extra.definition_ref = 0;
        symbols.add(extra);
        file.set_symbols(symbols);
        expect_unsupported_file(file, "type symbol");
    }
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "method base");
        rcif::SymbolTable symbols = file.symbols();
        std::uint64_t main_signature = 0;
        for (const rcif::Symbol& symbol : symbols.symbols) {
            if (symbol.kind == rcif::SymbolKind::Function) {
                main_signature = symbol.signature_ref;
            }
        }
        CHECK(main_signature != 0);
        rcif::TypeTable types = file.types();
        for (rcif::TypeRecord& record : types.types) {
            if (record.type_id == main_signature) {
                record.kind = rcif::TypeKind::Method;
            }
        }
        file.set_types(types);
        expect_unsupported_file(file, "method signature");
    }
}

void test_malformed_ir() {
    // Missing mandatory segment.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "missing segment base");
        file.segments.erase(
            std::remove_if(file.segments.begin(), file.segments.end(),
                           [](const rcif::Segment& segment) {
                               return segment.id == rcif::SegmentId::Ir;
                           }),
            file.segments.end());
        expect_malformed(file, "missing IR segment");
    }
    // Evaluation-stack underflow.
    {
        rcif::RcifFile file =
            lower_ok_source("int main() { return 0; }\n", "stack underflow base");
        rcif::IrModule ir = file.ir();
        rcif::Instruction instruction;
        instruction.opcode = static_cast<std::uint16_t>(rcif::Opcode::Add);
        ir.functions[0].blocks[0].instructions.insert(
            ir.functions[0].blocks[0].instructions.begin(), instruction);
        file.set_ir(ir);
        expect_malformed(file, "stack underflow");
    }
    // Duplicate block id.
    {
        rcif::RcifFile file = lower_ok_source(
            "int main() { int x = 1; if (x > 0) { x = 2; } return x; }\n",
            "duplicate block base");
        rcif::IrModule ir = file.ir();
        CHECK(ir.functions[0].blocks.size() >= 2);
        ir.functions[0].blocks[1].block_id = ir.functions[0].blocks[0].block_id;
        file.set_ir(ir);
        expect_malformed(file, "duplicate block id");
    }
    // Local slot outside local_count.
    {
        rcif::RcifFile file = lower_ok_source(
            "int main() { int x = 2; print(x); return x; }\n",
            "local slot base");
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Instruction& instruction :
             ir.functions[0].blocks[0].instructions) {
            if (instruction.opcode ==
                    static_cast<std::uint16_t>(rcif::Opcode::AddrLocal) &&
                !instruction.operands.empty()) {
                instruction.operands[0].value = 999999;
                mutated = true;
                break;
            }
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "local slot out of range");
    }
    // Constant type id which is not in TYPES.
    {
        rcif::RcifFile file = lower_ok_source(
            "int main() { int x = 2; return x; }\n", "const type base");
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Instruction& instruction :
             ir.functions[0].blocks[0].instructions) {
            if (instruction.opcode ==
                static_cast<std::uint16_t>(rcif::Opcode::Const)) {
                instruction.type_ref = 999999;
                mutated = true;
                break;
            }
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "const type id");
    }
    // Return type that does not match the function signature.
    {
        rcif::RcifFile file = lower_ok_source(
            "int main() { long l = 1; int x = 2; return x; }\n",
            "return type base");
        rcif::TypeTable types = file.types();
        std::uint64_t long_type = 0;
        for (const rcif::TypeRecord& record : types.types) {
            if (record.kind == rcif::TypeKind::Long) long_type = record.type_id;
        }
        CHECK(long_type != 0);
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Block& block : ir.functions[0].blocks) {
            if (!block.instructions.empty() &&
                block.instructions.back().opcode ==
                    static_cast<std::uint16_t>(rcif::Opcode::Ret)) {
                block.instructions.back().type_ref = long_type;
                mutated = true;
            }
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "return type mismatch");
    }
    // Unknown Global symbol operand.
    {
        rcif::RcifFile file = lower_ok_source(
            "int g = 1;\nint main() { return g; }\n", "global symbol base");
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Block& block : ir.functions[0].blocks) {
            for (rcif::Instruction& instruction : block.instructions) {
                if (instruction.opcode ==
                        static_cast<std::uint16_t>(rcif::Opcode::Global) &&
                    !instruction.operands.empty()) {
                    instruction.operands[0].value = 999999;
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "unknown global symbol");
    }
    // Unknown CALL symbol operand.
    {
        rcif::RcifFile file = lower_ok_source(
            "int f(int x) { return x + 1; }\n"
            "int main() { return f(1); }\n",
            "call symbol base");
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Function& function : ir.functions) {
            for (rcif::Block& block : function.blocks) {
                for (rcif::Instruction& instruction : block.instructions) {
                    if (instruction.opcode ==
                            static_cast<std::uint16_t>(rcif::Opcode::Call) &&
                        !instruction.operands.empty()) {
                        instruction.operands[0].value = 999999;
                        mutated = true;
                        break;
                    }
                }
                if (mutated) break;
            }
            if (mutated) break;
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "unknown call symbol");
    }
    // Missing branch target.
    {
        rcif::RcifFile file = lower_ok_source(
            "int main() { int x = 1; if (x > 0) { x = 2; } return x; }\n",
            "branch target base");
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Block& block : ir.functions[0].blocks) {
            for (rcif::Instruction& instruction : block.instructions) {
                if (instruction.opcode ==
                        static_cast<std::uint16_t>(rcif::Opcode::CondBr) &&
                    !instruction.operands.empty()) {
                    instruction.operands[0].value = 999999;
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        CHECK(mutated);
        file.set_ir(ir);
        expect_malformed(file, "missing branch target");
    }
    // Empty file (no segments at all).
    {
        rcif::RcifFile empty;
        expect_malformed(empty, "empty RCIF1 file");
    }
}

// ---------------------------------------------------------------------------
// Generated-code inspection: no bytecode/JIT/VM payload, libc-only calls
// ---------------------------------------------------------------------------

std::vector<std::string> extract_call_targets(const std::string& assembly) {
    std::vector<std::string> targets;
    std::istringstream input(assembly);
    std::string line;
    while (std::getline(input, line)) {
        std::size_t start = 0;
        while (start < line.size() &&
               (line[start] == ' ' || line[start] == '\t')) {
            ++start;
        }
        if (line.compare(start, 5, "call ") != 0) continue;
        std::string target = line.substr(start + 5);
        while (!target.empty() &&
               (target.back() == ' ' || target.back() == '\t' ||
                target.back() == '\r')) {
            target.pop_back();
        }
        targets.push_back(target);
    }
    return targets;
}

std::vector<std::string> pe_section_names(const std::vector<std::uint8_t>& bytes) {
    std::vector<std::string> names;
    if (bytes.size() < 64 || bytes[0] != 'M' || bytes[1] != 'Z') return names;
    const std::uint32_t pe_offset =
        static_cast<std::uint32_t>(bytes[0x3C]) |
        (static_cast<std::uint32_t>(bytes[0x3D]) << 8) |
        (static_cast<std::uint32_t>(bytes[0x3E]) << 16) |
        (static_cast<std::uint32_t>(bytes[0x3F]) << 24);
    if (pe_offset + 24 > bytes.size()) return names;
    if (bytes[pe_offset] != 'P' || bytes[pe_offset + 1] != 'E') return names;
    const std::uint16_t section_count =
        static_cast<std::uint16_t>(bytes[pe_offset + 6]) |
        (static_cast<std::uint16_t>(bytes[pe_offset + 7]) << 8);
    const std::uint16_t optional_size =
        static_cast<std::uint16_t>(bytes[pe_offset + 20]) |
        (static_cast<std::uint16_t>(bytes[pe_offset + 21]) << 8);
    const std::size_t table = static_cast<std::size_t>(pe_offset) + 24 +
                              static_cast<std::size_t>(optional_size);
    if (table + 40ull * section_count > bytes.size()) return names;
    for (std::uint16_t i = 0; i < section_count; ++i) {
        const std::size_t offset = table + 40ull * i;
        std::string name;
        for (std::size_t j = 0; j < 8 && bytes[offset + j] != 0; ++j) {
            name.push_back(static_cast<char>(bytes[offset + j]));
        }
        names.push_back(name);
    }
    return names;
}

bool contains_marker(const std::vector<std::uint8_t>& bytes,
                     const std::string& marker) {
    if (marker.empty() || bytes.size() < marker.size()) return false;
    return std::search(bytes.begin(), bytes.end(), marker.begin(),
                       marker.end()) != bytes.end();
}

void test_generated_code_surface() {
    const std::string source =
        "int f(int x) { return x * 2; }\n"
        "int stop(int x) { print(x); exit(x + 1); return 0; }\n"
        "int main() { int r = f(20); print(r); return stop(3); }\n";
    rcif::RcifFile file;
    rc::Diagnostics diagnostics;
    CHECK(lower_for_aot(source, file, diagnostics, "surface"));
    std::string assembly;
    const bool emitted =
        rc::aot::emit_aot_x64_assembly(file, assembly, diagnostics);
    CHECK(emitted);
    if (!emitted) {
        std::cerr << diagnostics.format("<test>");
        return;
    }
    CHECK(assembly.find(".intel_syntax noprefix") != std::string::npos);
    CHECK(assembly.find(".globl main") != std::string::npos);
    CHECK(assembly.find("%d\\n") != std::string::npos);
    for (const char* marker : {"RCS1", "D37", "RCIF", "rc_vm", "rc_jit",
                               "bytecode", "RCSOpcode", ".include",
                               ".incbin", "RunCodeRunner"}) {
        CHECK(assembly.find(marker) == std::string::npos);
    }
    const std::vector<std::string> targets = extract_call_targets(assembly);
    CHECK(!targets.empty());
    bool have_printf = false;
    bool have_exit = false;
    for (const std::string& target : targets) {
        const bool internal = target.rfind(".Lrc_", 0) == 0;
        if (target == "printf") have_printf = true;
        if (target == "exit") have_exit = true;
        CHECK(internal || target == "printf" || target == "exit" ||
              target == "abort");
    }
    CHECK(have_printf);
    CHECK(have_exit);

    if (g_gcc.empty()) return;
    const std::filesystem::path source_path =
        new_source_path("surface", source);
    const std::filesystem::path exe_path = new_output_path("surface", ".exe");
    const ProcessResult build =
        run_cli({"aot", source_path.string(), exe_path.string()});
    CHECK(build.started);
    CHECK(build.exit_code == 0);
    if (!build.started || build.exit_code != 0) {
        std::cerr << build.output << '\n';
        return;
    }
    bool read_ok = false;
    const std::string exe_bytes_text = read_file(exe_path, read_ok);
    CHECK(read_ok);
    if (!read_ok) return;
    const std::vector<std::uint8_t> exe_bytes(exe_bytes_text.begin(),
                                              exe_bytes_text.end());
    for (const char* marker : {"RCS1", "D37", "RCIF", "rc_vm", "rc_jit",
                               "bytecode", "RCSOpcode", "D37VM", "D37JIT",
                               "RunCodeRunner", "bytecode dispatch"}) {
        CHECK(!contains_marker(exe_bytes, marker));
    }
    const std::vector<std::string> sections = pe_section_names(exe_bytes);
    CHECK(!sections.empty());
    for (const std::string& section : sections) {
        CHECK(section.find("rcs") == std::string::npos);
        CHECK(section.find("d37") == std::string::npos);
        CHECK(section.find("jit") == std::string::npos);
        CHECK(section.find("bytecode") == std::string::npos);
    }
    const ProcessResult run = run_capture(exe_path.string(), {});
    CHECK(run.started);
    CHECK(run.exit_code == 4); // stop(3) exits with 3+1
    std::vector<std::int64_t> prints;
    CHECK(parse_prints(run.output, prints));
    CHECK(prints == (std::vector<std::int64_t>{40, 3}));
}

// ---------------------------------------------------------------------------
// CLI tests
// ---------------------------------------------------------------------------

void test_cli() {
    if (g_gcc.empty()) {
        std::cerr << "rc_aot_x64_tests: no gcc-compatible assembler/link driver "
                     "found; skipping executable and CLI aot tests\n";
        return;
    }
    const std::string valid_source =
        "int main() { int x = 40; print(x + 2); return 7; }\n";
    const std::string unsupported_source =
        "int main() { double d = 1.5; return (int)d; }\n";
    const std::filesystem::path valid_path =
        new_source_path("cli_valid", valid_source);
    const std::filesystem::path unsupported_path =
        new_source_path("cli_unsupported", unsupported_source);

    // Existing commands still behave as before.
    {
        const ProcessResult result = run_cli({"check", valid_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
    }
    {
        const ProcessResult result = run_cli({"check", unsupported_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0); // doubles compile in the front end
    }
    {
        const ProcessResult result = run_cli({"check"});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }
    {
        const ProcessResult result =
            run_cli({"check", (g_root / "missing.rc").string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }
    {
        const ProcessResult result = run_cli({"--help"});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        CHECK(result.output.find("emit-aot-asm") != std::string::npos);
        CHECK(result.output.find("aot") != std::string::npos);
    }
    {
        const std::string rcif_path =
            new_output_path("cli_rcif", ".rci").string();
        const ProcessResult result =
            run_cli({"emit-rcif", valid_path.string(), rcif_path});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        bool ok = false;
        const std::string bytes = read_file(rcif_path, ok);
        CHECK(ok);
        CHECK(!bytes.empty());
    }
    {
        const std::string rcs_path =
            new_output_path("cli_rcs", ".rcs").string();
        const ProcessResult result =
            run_cli({"emit-rcs", valid_path.string(), rcs_path});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        bool ok = false;
        const std::string bytes = read_file(rcs_path, ok);
        CHECK(ok);
        CHECK(!bytes.empty());
    }

    // emit-aot-asm.
    {
        const std::string asm_path =
            new_output_path("cli_asm", ".s").string();
        const ProcessResult result =
            run_cli({"emit-aot-asm", valid_path.string(), asm_path});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        bool ok = false;
        const std::string assembly = read_file(asm_path, ok);
        CHECK(ok);
        CHECK(assembly.find(".intel_syntax noprefix") != std::string::npos);
        CHECK(assembly.find(".globl main") != std::string::npos);
        CHECK(assembly.find("call printf") != std::string::npos);
    }
    {
        const std::string asm_path =
            new_output_path("cli_bad_asm", ".s").string();
        const ProcessResult result =
            run_cli({"emit-aot-asm", unsupported_path.string(), asm_path});
        CHECK(result.started);
        CHECK(result.exit_code == 1);
        CHECK(result.output.find("E_AOT_UNSUPPORTED") != std::string::npos);
        CHECK(!std::filesystem::exists(asm_path));
    }
    {
        const ProcessResult result = run_cli({"emit-aot-asm"});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }
    {
        const ProcessResult result = run_cli(
            {"emit-aot-asm", (g_root / "missing.rc").string(),
             (g_root / "unused.s").string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }

    // aot: usage/I/O -> 2, compile/assembly/link failure -> 1, success -> 0.
    {
        const ProcessResult result = run_cli({"aot"});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }
    {
        const ProcessResult result = run_cli(
            {"aot", (g_root / "missing.rc").string(),
             new_output_path("cli_missing", ".exe").string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
    }
    {
        const std::filesystem::path exe_path =
            new_output_path("cli_bad_src", ".exe");
        const ProcessResult result = run_cli(
            {"aot", unsupported_path.string(), exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 1);
        CHECK(result.output.find("E_AOT_UNSUPPORTED") != std::string::npos);
        CHECK(!std::filesystem::exists(exe_path));
    }
    {
        const std::filesystem::path exe_path =
            g_root / "missing_subdirectory" / "out.exe";
        const ProcessResult result = run_cli(
            {"aot", valid_path.string(), exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 2);
        CHECK(!std::filesystem::exists(exe_path));
    }
    {
        const std::filesystem::path exe_path =
            new_output_path("cli_ok", ".exe");
        const ProcessResult result = run_cli(
            {"aot", valid_path.string(), exe_path.string()});
        CHECK(result.started);
        CHECK(result.exit_code == 0);
        CHECK(std::filesystem::exists(exe_path));
        const ProcessResult run = run_capture(exe_path.string(), {});
        CHECK(run.started);
        CHECK(run.exit_code == 7);
        std::vector<std::int64_t> prints;
        CHECK(parse_prints(run.output, prints));
        CHECK(prints == (std::vector<std::int64_t>{42}));
    }
}

// ---------------------------------------------------------------------------
// M0 conformance acceptance sweep
// ---------------------------------------------------------------------------

struct FileAotResult {
    enum class Kind { BufferOnly, Unsupported, Malformed, Accepted };
    Kind kind = Kind::BufferOnly;
    std::string diagnostic;
    std::vector<std::int64_t> prints;
    int exit_code = 0;
    std::string error;
};

void test_m0_manifest_acceptance() {
    if (g_manifest.empty()) {
        std::cerr << "rc_aot_x64_tests: no M0 manifest supplied; skipping "
                     "conformance sweep\n";
        return;
    }
    std::ifstream manifest(g_manifest);
    CHECK(static_cast<bool>(manifest));
    if (!manifest) return;
    const std::filesystem::path base_dir = g_manifest.parent_path();

    std::map<std::string, FileAotResult> cache;
    int run_rows = 0;
    int accepted_rows = 0;
    int unsupported_rows = 0;
    int malformed_rows = 0;

    std::string line;
    while (std::getline(manifest, line)) {
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> fields = split_tabs(line);
        if (fields.size() != 4) continue;
        if (fields[2] != "run") continue;
        ++run_rows;
        const std::string& filename = fields[1];
        auto cached = cache.find(filename);
        if (cached == cache.end()) {
            FileAotResult entry;
            const std::filesystem::path source_path = base_dir / filename;
            bool read_ok = false;
            const std::string source = read_file(source_path, read_ok);
            if (!read_ok) {
                entry.error = "cannot open source";
                cache.emplace(filename, entry);
                cached = cache.find(filename);
            } else {
                SourcePipeline pipeline = build_pipeline(source, true);
                if (!pipeline.ok) {
                    entry.kind = FileAotResult::Kind::Malformed;
                    entry.error = "compiler/D37 pipeline failed";
                    cache.emplace(filename, entry);
                    cached = cache.find(filename);
                } else {
                    rc::Diagnostics diagnostics;
                    std::string assembly;
                    const bool emitted = rc::aot::emit_aot_x64_assembly(
                        pipeline.file, assembly, diagnostics);
                    if (!emitted) {
                        const bool unsupported =
                            !diagnostics.entries().empty() &&
                            diagnostics.entries().front().code ==
                                rc::aot::kAotUnsupportedCode;
                        entry.kind = unsupported
                                         ? FileAotResult::Kind::Unsupported
                                         : FileAotResult::Kind::Malformed;
                        entry.diagnostic = diagnostics.format("<manifest>");
                    } else if (g_gcc.empty()) {
                        entry.kind = FileAotResult::Kind::BufferOnly;
                    } else {
                        const std::filesystem::path exe_path =
                            new_output_path("manifest", ".exe");
                        const ProcessResult build = run_cli(
                            {"aot", source_path.string(), exe_path.string()});
                        if (build.started && build.exit_code == 0) {
                            const ProcessResult run =
                                run_capture(exe_path.string(), {});
                            if (!run.started ||
                                !parse_prints(run.output, entry.prints)) {
                                entry.kind = FileAotResult::Kind::Malformed;
                                entry.error = "cannot run/parse native output";
                            } else {
                                entry.exit_code =
                                    static_cast<int>(run.exit_code);
                                entry.kind = FileAotResult::Kind::Accepted;
                            }
                        } else {
                            entry.kind = FileAotResult::Kind::Malformed;
                            entry.error =
                                "AOT CLI failed: " + build.output;
                        }
                    }
                    cache.emplace(filename, entry);
                    cached = cache.find(filename);
                }
            }
        }
        const FileAotResult& result = cached->second;
        if (result.kind == FileAotResult::Kind::Accepted) {
            ++accepted_rows;
            CHECK(std::to_string(result.exit_code) == fields[3]);
        } else if (result.kind == FileAotResult::Kind::Unsupported) {
            ++unsupported_rows;
        } else if (result.kind == FileAotResult::Kind::Malformed) {
            ++malformed_rows;
            CHECK(false);
            std::cerr << "[FAIL] manifest " << filename << ": "
                      << result.error << '\n'
                      << result.diagnostic;
        } else if (result.kind == FileAotResult::Kind::BufferOnly) {
            // No compiler available: only assembly generation was checked.
            ++accepted_rows;
        }
    }

    // Compare every distinct accepted fixture against VM/JIT/M0 and compare
    // rejected fixtures against the stage-1 rejection policy.
    for (const auto& entry : cache) {
        const std::string& filename = entry.first;
        const FileAotResult& result = entry.second;
        const std::filesystem::path source_path = base_dir / filename;
        bool read_ok = false;
        const std::string source = read_file(source_path, read_ok);
        if (!read_ok) continue;
        if (result.kind == FileAotResult::Kind::Malformed) continue;
        SourcePipeline pipeline = build_pipeline(source, true);
        CHECK(pipeline.ok);
        if (!pipeline.ok) continue;
        const Outcome vm = run_vm(pipeline.loaded);
        const Outcome jit = run_jit(pipeline.loaded);
        const Outcome m0 = run_m0(pipeline);
        CHECK(vm.result.ok);
        CHECK(jit.result.ok);
        CHECK(m0.result.ok);
        if (!vm.result.ok || !jit.result.ok || !m0.result.ok) {
            std::cerr << "[FAIL] manifest " << filename
                      << ": VM/JIT/M0 runtime failure\n";
            ++failed;
            continue;
        }
        CHECK(vm.prints == jit.prints);
        CHECK(vm.prints == m0.prints);
        CHECK(vm.result.exit_code == jit.result.exit_code);
        CHECK(vm.result.exit_code == m0.result.exit_code);
        if (result.kind == FileAotResult::Kind::Accepted) {
            CHECK(result.prints == vm.prints);
            CHECK(result.prints == jit.prints);
            CHECK(result.prints == m0.prints);
            CHECK(result.exit_code == vm.result.exit_code);
            if (result.prints != vm.prints ||
                result.exit_code != vm.result.exit_code) {
                std::cerr << "[FAIL] manifest " << filename
                          << ": AOT differs from VM (AOT exit "
                          << result.exit_code << ", VM exit "
                          << vm.result.exit_code << ")\n";
            }
        }
    }

    std::cout << "M0 AOT acceptance: " << accepted_rows << " of " << run_rows
              << " run rows accepted and checked, " << unsupported_rows
              << " rejected as stage-2 unsupported, " << malformed_rows
              << " rejected as malformed (" << cache.size()
              << " distinct fixtures)\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 2) g_compiler_cli = argv[1];
    if (argc >= 3) g_gcc = choose_gcc(argv[2]);
    if (argc >= 4) g_manifest = argv[3];
    if (!g_gcc.empty()) {
#ifdef _WIN32
        _putenv_s("RC_AOT_CC", g_gcc.c_str());
#endif
    } else {
        std::cerr << "rc_aot_x64_tests: no gcc-compatible driver found; "
                     "native executable tests will be skipped\n";
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::current_path(error) /
             ("rc_aot_x64_tests_" + std::to_string(stamp));
    CHECK(!error);
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    test_aot_source_cases();
    test_aot_source_rejections();
    test_unsupported_opcodes();
    test_unsupported_features();
    test_malformed_ir();
    test_generated_code_surface();
    test_cli();
    test_m0_manifest_acceptance();

    std::cout << "rc_aot_x64_tests: " << passed << " passed, " << failed
              << " failed\n";
    std::filesystem::remove_all(g_root, error);
    return failed == 0 ? 0 : 1;
}
