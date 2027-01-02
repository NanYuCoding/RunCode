// RC-DEC-01/RC-CLS-04 out-of-line member definitions: cross-path parity over the
// out-of-line member definition conformance manifest.
//
// Every `run` row is compiled by the real front end, lowered to D17 RCIF1,
// mapped to D37, emitted into a real RCS1 container, loaded/linked, verified,
// and executed by the D37 VM, the D37 JIT and the AST interpreter with the
// same exit code and printed output. When a gcc-compatible assembler/link
// driver is available the same source is also built through the
// RunCodeCompiler `aot` CLI and executed natively. `compile-error` rows must
// fail in the front end with the manifest's canonical diagnostic code.
//
// The slice covers declaration-only non-pure members and qualified out-of-line
// member definitions: methods, const methods, constructors with initializer
// lists, destructors, virtual overrides, member operators/conversions,
// namespaces, private access, undefined declarations, repeated declarations
// and the rejected duplicate/mismatch/order/delete/pure/struct forms. The
// in-process assertions pin declaration merging, attached bodies and the
// declaration-only lowering behavior.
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
#include <unordered_map>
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

std::string read_file(const std::filesystem::path& path, bool& ok) {
    std::ifstream input(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << input.rdbuf();
    ok = static_cast<bool>(input);
    return ok ? buffer.str() : std::string();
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

std::string printed_text(const std::vector<int64_t>& prints) {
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

bool decode_expected_output(const std::string& raw, std::string& decoded,
                            std::string& error) {
    decoded.clear();
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const char ch = raw[i];
        if (ch != '\\') {
            decoded.push_back(ch);
            continue;
        }
        if (i + 1 >= raw.size()) {
            error = "trailing backslash";
            return false;
        }
        const char next = raw[++i];
        switch (next) {
        case 'n': decoded.push_back('\n'); break;
        case 'r': decoded.push_back('\r'); break;
        case 't': decoded.push_back('\t'); break;
        case '\\': decoded.push_back('\\'); break;
        default: error = std::string("unknown escape \\") + next; return false;
        }
    }
    return true;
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

struct RunCase {
    std::string name;
    std::filesystem::path source_path;
    int expected_exit = 0;
    std::string expected_stdout;
};

struct CompileErrorCase {
    std::string name;
    std::filesystem::path source_path;
    std::string expected_code;
};

void run_run_case(const RunCase& test) {
    const std::string label = test.name;
    bool read_ok = false;
    const std::string source = read_file(test.source_path, read_ok);
    CHECK(read_ok);
    if (!read_ok) {
        std::cerr << label << ": cannot read " << test.source_path.string()
                  << '\n';
        return;
    }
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
    const std::string interp_prints = printed_text(interp.prints);
    const std::string vm_prints = printed_text(vm.prints);
    const std::string jit_prints = printed_text(jit.prints);
    CHECK(interp_prints == test.expected_stdout);
    CHECK(vm_prints == test.expected_stdout);
    CHECK(jit_prints == test.expected_stdout);
    if (interp.result.exit_code != test.expected_exit ||
        vm.result.exit_code != test.expected_exit ||
        jit.result.exit_code != test.expected_exit ||
        interp_prints != test.expected_stdout ||
        vm_prints != test.expected_stdout ||
        jit_prints != test.expected_stdout) {
        std::cerr << label << ": expected exit " << test.expected_exit
                  << " and stdout:\n" << test.expected_stdout
                  << "got interp=" << interp.result.exit_code
                  << " vm=" << vm.result.exit_code
                  << " jit=" << jit.result.exit_code << '\n'
                  << "interpreter stdout:\n" << interp_prints
                  << "vm stdout:\n" << vm_prints
                  << "jit stdout:\n" << jit_prints;
    }

    if (g_gcc.empty() || g_compiler_cli.empty()) return;
    const std::filesystem::path exe_path =
        g_root / (test.name + "_" + std::to_string(++g_counter) + ".exe");
    const ProcessResult build = run_capture(
        g_compiler_cli,
        {"aot", test.source_path.string(), exe_path.string()});
    CHECK(build.started);
    CHECK(build.exit_code == 0);
    if (!build.started || build.exit_code != 0) {
        std::cerr << label << ": AOT build failed:\n" << build.output << '\n';
        return;
    }
    const ProcessResult run = run_capture(exe_path.string(), {});
    CHECK(run.started);
    CHECK(run.exit_code == static_cast<unsigned long>(test.expected_exit));
    CHECK(normalized_text(run.output) == test.expected_stdout);
    if (run.exit_code != static_cast<unsigned long>(test.expected_exit) ||
        normalized_text(run.output) != test.expected_stdout) {
        std::cerr << label << ": AOT native expected exit "
                  << test.expected_exit << " and stdout:\n"
                  << test.expected_stdout << "got exit " << run.exit_code
                  << " and stdout:\n" << run.output << '\n';
    }
}

void run_compile_error_case(const CompileErrorCase& test) {
    const std::string label = test.name;
    bool read_ok = false;
    const std::string source = read_file(test.source_path, read_ok);
    CHECK(read_ok);
    if (!read_ok) {
        std::cerr << label << ": cannot read " << test.source_path.string()
                  << '\n';
        return;
    }
    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    const bool compiled = compiler.compile(source, program, diagnostics, true);
    CHECK(!compiled);
    const std::string formatted = diagnostics.format("<test>");
    CHECK(formatted.find(test.expected_code) != std::string::npos);
    if (compiled || formatted.find(test.expected_code) == std::string::npos) {
        std::cerr << label << ": expected compile diagnostic "
                  << test.expected_code << ", got:\n" << formatted << '\n';
    }
}

// Parser/AST and D17 assertions for the out-of-line definition lifecycle.
// The manifest rows exercise the complete pipeline; these assertions pin the
// merged repeated declarations, the attached definition bodies and the
// declaration-only (undefined) member behavior.
void test_out_of_line_shapes() {
    const std::string source =
        "class C {\n"
        "    int x;\n"
        "    public {\n"
        "        C(int v);\n"
        "        C(int v);\n"
        "        int get() const;\n"
        "        int get() const;\n"
        "        int twice() const;\n"
        "    }\n"
        "}\n"
        "C::C(int v) : x(v) { }\n"
        "int C::get() const { return x; }\n"
        "int C::twice() const { return get() * 2; }\n"
        "class D { public { int pending() const; } }\n"
        "int main() { C c(4); return c.twice(); }";
    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    const bool compiled = compiler.compile(source, program, diagnostics, true);
    CHECK(compiled);
    if (!compiled) {
        std::cerr << "out-of-line shape source failed to compile:\n"
                  << diagnostics.format("<ast>") << '\n';
    } else {
        int out_of_line = 0;
        int c_methods = 0;
        int c_ctors = 0;
        bool ctor_body = false;
        bool ctor_init_list = false;
        bool get_body = false;
        bool get_const = false;
        bool twice_body = false;
        bool d_pending_body = true;
        for (const rc::TopDecl& top : program.declarations) {
            if (top.kind == rc::TopKind::Function && top.function) {
                if (!top.function->is_out_of_line) continue;
                ++out_of_line;
                CHECK(top.function->is_method);
                CHECK(top.function->owner_class == "C");
                CHECK(top.function->has_body);
            } else if (top.kind == rc::TopKind::Class && top.class_decl) {
                if (top.class_decl->name == "C") {
                    c_methods = static_cast<int>(top.class_decl->methods.size());
                    c_ctors = static_cast<int>(top.class_decl->ctors.size());
                    for (const rc::FunctionDeclPtr& ctor : top.class_decl->ctors) {
                        if (ctor && ctor->has_body) {
                            ctor_body = true;
                            ctor_init_list = !ctor->member_inits.empty();
                        }
                    }
                    for (const rc::FunctionDeclPtr& method : top.class_decl->methods) {
                        if (!method) continue;
                        if (method->name == "get") {
                            get_body = method->has_body;
                            get_const = method->is_const_method;
                        } else if (method->name == "twice") {
                            twice_body = method->has_body;
                        }
                    }
                } else if (top.class_decl->name == "D") {
                    for (const rc::FunctionDeclPtr& method : top.class_decl->methods) {
                        if (method && method->name == "pending") {
                            d_pending_body = method->has_body;
                        }
                    }
                }
            }
        }
        CHECK(out_of_line == 3);
        CHECK(c_methods == 2);
        CHECK(c_ctors == 1);
        CHECK(ctor_body);
        CHECK(ctor_init_list);
        CHECK(get_body);
        CHECK(get_const);
        CHECK(twice_body);
        CHECK(!d_pending_body);
    }

    // A declaration-only non-pure member stays undefined: the front end
    // accepts its use, D17 lowering rejects the call, and the AST interpreter
    // reports the same unresolved member at run time (never a fabricated body).
    const std::string undefined_call =
        "class C { public { int f(); } } int main() { C c; return c.f(); }";
    Pipeline undefined_pipeline = build_pipeline(undefined_call);
    CHECK(undefined_pipeline.compile_ok);
    CHECK(!undefined_pipeline.lower_ok);
    const std::string undefined_lower =
        undefined_pipeline.lowering_diagnostics.format("<test>");
    CHECK(undefined_lower.find("member function 'f' has no M1B lowering entry") !=
          std::string::npos);
    rc::Interpreter undefined_interpreter(undefined_pipeline.program,
                                          undefined_pipeline.hosts);
    const rc::ExecutionResult undefined_result = undefined_interpreter.run();
    CHECK(!undefined_result.ok);
    CHECK(undefined_result.error_code == "E_RUNTIME_UNDEFINED_FUNCTION");

    // A declaration-only destructor is reported when an object's destruction
    // is actually lowered instead of silently skipping the destructor.
    const std::string undefined_dtor =
        "class C { public { ~C(); } } int main() { C c; return 0; }";
    Pipeline undefined_dtor_pipeline = build_pipeline(undefined_dtor);
    CHECK(undefined_dtor_pipeline.compile_ok);
    CHECK(!undefined_dtor_pipeline.lower_ok);
    CHECK(undefined_dtor_pipeline.lowering_diagnostics.format("<test>")
              .find("declared but has no definition") != std::string::npos);

    // A declaration-only virtual member that is never called keeps the whole
    // pipeline (including the materialized vtable) usable.
    const std::string unused_virtual =
        "class C { public { virtual int f(); } } int main() { return 0; }";
    Pipeline unused = build_pipeline(unused_virtual);
    CHECK(unused.compile_ok);
    CHECK(unused.lower_ok);
    CHECK(unused.backend_ok);
    CHECK(unused.emit_ok);
    CHECK(unused.load_ok);
    if (unused.load_ok) {
        const Observed interp = run_interpreter(unused);
        const Observed vm = run_vm(unused);
        const Observed jit = run_jit(unused);
        CHECK(interp.result.ok && interp.result.exit_code == 0);
        CHECK(vm.result.ok && vm.result.exit_code == 0);
        CHECK(jit.result.ok && jit.result.exit_code == 0);
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::cerr << "usage: rc_out_of_line_tests <compiler-cli> "
                     "<cxx> <manifest.tsv>\n";
        return 2;
    }
    g_compiler_cli = argv[1];
    g_gcc = choose_gcc(argv[2]);
    if (!g_gcc.empty()) {
#ifdef _WIN32
        _putenv_s("RC_AOT_CC", g_gcc.c_str());
#endif
    } else {
        std::cerr << "rc_out_of_line_tests: no gcc-compatible "
                     "driver found; native AOT execution is skipped\n";
    }
    const std::filesystem::path manifest_path(argv[3]);
    const std::filesystem::path base_dir = manifest_path.parent_path();

    std::ifstream manifest(manifest_path);
    CHECK(static_cast<bool>(manifest));
    if (!manifest) {
        std::cerr << "cannot open manifest: " << manifest_path.string() << '\n';
        return 1;
    }
    std::vector<std::string> lines;
    {
        std::string line;
        while (std::getline(manifest, line)) {
            // Checked-out manifests may use CRLF line endings; the row and
            // stdout directive formats are otherwise LF-separated.
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }

    std::unordered_map<std::string, std::string> expected_stdout;
    std::vector<RunCase> run_cases;
    std::vector<CompileErrorCase> compile_errors;
    // stdout directives apply to every row naming their file, regardless of
    // where the directive sits in the manifest, so collect them first.
    for (const std::string& line : lines) {
        if (line.compare(0, 9, "# stdout\t") != 0) continue;
        const std::vector<std::string> fields =
            split_tabs(line.substr(9));
        if (fields.size() < 2) {
            std::cerr << "malformed stdout directive: " << line << '\n';
            return 2;
        }
        std::string decoded;
        std::string error;
        if (!decode_expected_output(fields[1], decoded, error)) {
            std::cerr << "bad stdout directive for " << fields[0] << ": "
                      << error << '\n';
            return 2;
        }
        expected_stdout[fields[0]] = decoded;
    }
    for (const std::string& line : lines) {
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> fields = split_tabs(line);
        if (fields.size() < 4) {
            std::cerr << "malformed manifest row: " << line << '\n';
            return 2;
        }
        if (fields[2] == "run") {
            RunCase test;
            test.name = fields[0] + " " + fields[1];
            test.source_path = base_dir / fields[1];
            test.expected_exit = std::stoi(fields[3]);
            auto found = expected_stdout.find(fields[1]);
            if (found != expected_stdout.end()) {
                test.expected_stdout = found->second;
            }
            run_cases.push_back(std::move(test));
        } else if (fields[2] == "compile-error") {
            CompileErrorCase test;
            test.name = fields[0] + " " + fields[1];
            test.source_path = base_dir / fields[1];
            test.expected_code = fields[3];
            compile_errors.push_back(std::move(test));
        } else {
            std::cerr << "unknown manifest mode: " << fields[2] << '\n';
            return 2;
        }
    }

    test_out_of_line_shapes();

    std::error_code error;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_out_of_line_tests_" + std::to_string(stamp));
    std::filesystem::create_directories(g_root, error);
    CHECK(!error);
    if (error) return 1;

    for (const RunCase& test : run_cases) {
        run_run_case(test);
    }
    for (const CompileErrorCase& test : compile_errors) {
        run_compile_error_case(test);
    }

    std::error_code cleanup_error;
    std::filesystem::remove_all(g_root, cleanup_error);

    std::cout << "Out-of-line member definition parity tests: " << passed
              << " checks passed"
              << (failed == 0 ? "" : ", " + std::to_string(failed) + " failed")
              << '\n';
    return failed == 0 ? 0 : 1;
}
