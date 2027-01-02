// RC-DEC-01 forward declarations: cross-path parity over the
// forward-declaration conformance manifest.
//
// Every `run` row is compiled by the real front end, lowered to D17 RCIF1,
// mapped to D37, emitted into a real RCS1 container, loaded/linked, verified,
// and executed by the D37 VM, the D37 JIT and the AST interpreter with the
// same exit code and printed output. When a gcc-compatible assembler/link
// driver is available the same source is also built through the
// RunCodeCompiler `aot` CLI and executed natively. `compile-error` rows must
// fail in the front end with the manifest's canonical diagnostic code.
//
// The slice covers the forward/complete lifecycle of class, struct, type and
// enum: repeated forwards, completion, namespace merging, local/nested
// rejection, pointer/reference/function-signature/field/global/using-alias
// uses of incomplete types, completion resolving later uses, the
// forward-declared-base-at-definition rejection, and the rejected by-value,
// layout, member, base, new/delete, sizeof, pointer-arithmetic, indexing,
// assignment and cast uses. The in-process AST and D17 type-record assertions
// at the end pin the parser's complete flags and the completed-class /
// opaque-pointer record shapes.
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

// Parser/AST and D17 shape assertions for the forward-declaration lifecycle.
// The manifest rows exercise the complete pipeline; these assertions pin the
// parser's forward/complete flags, reopened-namespace identity, and the D17
// type records produced for a completed class pointer and a never-completed
// (opaque) class pointer.
void test_ast_and_d17_shapes() {
    const std::string source =
        "class C; class C; struct S; struct S; type T; type T; enum E; enum E;\n"
        "class C { int x; } struct S { int y; } type T int enum E { A, B }\n"
        "class D : C {} struct SD : S {} C* gc; S* gs; T* gt; E* ge;\n"
        "int main() { return 0; }";
    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    const bool compiled = compiler.compile(source, program, diagnostics, true);
    CHECK(compiled);
    if (!compiled) {
        std::cerr << "AST shape source failed to compile:\n"
                  << diagnostics.format("<ast>") << '\n';
    } else {
        int class_c_forward = 0;
        int class_c_complete = 0;
        int struct_s_forward = 0;
        int struct_s_complete = 0;
        int type_t_forward = 0;
        int type_t_complete = 0;
        int enum_e_forward = 0;
        int enum_e_complete = 0;
        int derived_complete = 0;
        for (const rc::TopDecl& top : program.declarations) {
            if (top.kind == rc::TopKind::Class && top.class_decl) {
                if (top.class_decl->name == "C") {
                    if (top.class_decl->complete) ++class_c_complete;
                    else ++class_c_forward;
                }
                if ((top.class_decl->name == "D" ||
                     top.class_decl->name == "SD") &&
                    top.class_decl->complete) {
                    ++derived_complete;
                }
            } else if (top.kind == rc::TopKind::Struct && top.struct_decl) {
                if (top.struct_decl->name == "S") {
                    if (top.struct_decl->complete) ++struct_s_complete;
                    else ++struct_s_forward;
                }
                if (top.struct_decl->name == "SD" &&
                    top.struct_decl->complete) {
                    ++derived_complete;
                }
            } else if (top.kind == rc::TopKind::Type && top.type_decl) {
                if (top.type_decl->name == "T") {
                    if (top.type_decl->complete) ++type_t_complete;
                    else ++type_t_forward;
                }
            } else if (top.kind == rc::TopKind::Enum && top.enum_decl) {
                if (top.enum_decl->name == "E") {
                    if (top.enum_decl->complete) ++enum_e_complete;
                    else ++enum_e_forward;
                }
            }
        }
        CHECK(class_c_forward == 2);
        CHECK(class_c_complete == 1);
        CHECK(struct_s_forward == 2);
        CHECK(struct_s_complete == 1);
        CHECK(type_t_forward == 2);
        CHECK(type_t_complete == 1);
        CHECK(enum_e_forward == 2);
        CHECK(enum_e_complete == 1);
        CHECK(derived_complete == 2);
    }

    // Reopened namespace: both declarations must carry the same qualified
    // identity (N::C, N::S, N::T, N::E), with one forward and one completion.
    const std::string ns_source =
        "namespace N { class C; } namespace N { class C { int x; } }\n"
        "namespace N { struct S; } namespace N { struct S { int y; } }\n"
        "namespace N { type T; } namespace N { type T int }\n"
        "namespace N { enum E; } namespace N { enum E { A } }\n"
        "int main() { return 0; }";
    rc::Program ns_program;
    rc::Diagnostics ns_diagnostics;
    rc::Compiler ns_compiler;
    const bool ns_compiled =
        ns_compiler.compile(ns_source, ns_program, ns_diagnostics, true);
    CHECK(ns_compiled);
    if (!ns_compiled) {
        std::cerr << "namespace shape source failed to compile:\n"
                  << ns_diagnostics.format("<ns>") << '\n';
    } else {
        int class_forward = 0;
        int class_complete = 0;
        int struct_forward = 0;
        int struct_complete = 0;
        int type_forward = 0;
        int type_complete = 0;
        int enum_forward = 0;
        int enum_complete = 0;
        for (const rc::TopDecl& top : ns_program.declarations) {
            if (top.kind == rc::TopKind::Class && top.class_decl &&
                top.class_decl->name == "N::C") {
                if (top.class_decl->complete) ++class_complete;
                else ++class_forward;
            } else if (top.kind == rc::TopKind::Struct && top.struct_decl &&
                       top.struct_decl->name == "N::S") {
                if (top.struct_decl->complete) ++struct_complete;
                else ++struct_forward;
            } else if (top.kind == rc::TopKind::Type && top.type_decl &&
                       top.type_decl->name == "N::T") {
                if (top.type_decl->complete) ++type_complete;
                else ++type_forward;
            } else if (top.kind == rc::TopKind::Enum && top.enum_decl &&
                       top.enum_decl->name == "N::E") {
                if (top.enum_decl->complete) ++enum_complete;
                else ++enum_forward;
            }
        }
        CHECK(class_forward == 1);
        CHECK(class_complete == 1);
        CHECK(struct_forward == 1);
        CHECK(struct_complete == 1);
        CHECK(type_forward == 1);
        CHECK(type_complete == 1);
        CHECK(enum_forward == 1);
        CHECK(enum_complete == 1);
    }

    // A repeated forward declaration plus the later complete definition must
    // emit exactly one complete class record; the pointer record targets it,
    // not an opaque nominal record. The D37 pipeline must accept the result.
    const std::string completed_source =
        "class C; class C; C* gp; class C { int x; }\n"
        "int main() { C* p = gp; return p == gp ? 0 : 1; }";
    Pipeline completed = build_pipeline(completed_source);
    CHECK(completed.compile_ok);
    CHECK(completed.lower_ok);
    CHECK(completed.backend_ok);
    CHECK(completed.emit_ok);
    CHECK(completed.load_ok);
    if (completed.lower_ok) {
        const rcif::StringTable strings = completed.file.strings();
        const rcif::TypeTable types = completed.file.types();
        auto record_name = [&strings](const rcif::TypeRecord& record) {
            return record.name_ref < strings.size()
                       ? strings.at(record.name_ref)
                       : std::string();
        };
        std::uint64_t class_id = 0;
        int class_records = 0;
        bool class_has_x = false;
        bool opaque_c = false;
        for (const rcif::TypeRecord& record : types.types) {
            if (record.kind == rcif::TypeKind::Class &&
                record_name(record) == "C") {
                ++class_records;
                class_id = record.type_id;
                for (const rcif::TypeItem& item : record.items) {
                    if (item.role == rcif::TypeItemRole::Field &&
                        item.name_ref < strings.size() &&
                        strings.at(item.name_ref) == "x") {
                        class_has_x = true;
                    }
                }
            }
            if (record.kind == rcif::TypeKind::Nominal &&
                record.base_type_id == 0 && record_name(record) == "C") {
                opaque_c = true;
            }
        }
        CHECK(class_records == 1);
        CHECK(class_id != 0);
        CHECK(class_has_x);
        CHECK(!opaque_c);
        bool pointer_to_class = false;
        for (const rcif::TypeRecord& record : types.types) {
            if (record.kind == rcif::TypeKind::Pointer &&
                record.base_type_id == class_id) {
                pointer_to_class = true;
            }
        }
        CHECK(pointer_to_class);
    }

    // A never-completed forward class is opaque: only pointer/reference
    // records may target it, and no complete class record is invented.
    const std::string opaque_source =
        "class C; C* gp; int main() { return gp == nullptr ? 0 : 1; }";
    Pipeline opaque = build_pipeline(opaque_source);
    CHECK(opaque.compile_ok);
    CHECK(opaque.lower_ok);
    CHECK(opaque.backend_ok);
    CHECK(opaque.emit_ok);
    CHECK(opaque.load_ok);
    if (opaque.lower_ok) {
        const rcif::StringTable strings = opaque.file.strings();
        const rcif::TypeTable types = opaque.file.types();
        auto record_name = [&strings](const rcif::TypeRecord& record) {
            return record.name_ref < strings.size()
                       ? strings.at(record.name_ref)
                       : std::string();
        };
        std::uint64_t opaque_id = 0;
        bool class_record = false;
        for (const rcif::TypeRecord& record : types.types) {
            if (record.kind == rcif::TypeKind::Nominal &&
                record.base_type_id == 0 && record_name(record) == "C") {
                opaque_id = record.type_id;
            }
            if (record.kind == rcif::TypeKind::Class &&
                record_name(record) == "C") {
                class_record = true;
            }
        }
        CHECK(opaque_id != 0);
        CHECK(!class_record);
        bool pointer_to_opaque = false;
        for (const rcif::TypeRecord& record : types.types) {
            if (record.kind == rcif::TypeKind::Pointer &&
                record.base_type_id == opaque_id) {
                pointer_to_opaque = true;
            }
        }
        CHECK(pointer_to_opaque);
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::cerr << "usage: rc_forward_decl_tests <compiler-cli> "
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
        std::cerr << "rc_forward_decl_tests: no gcc-compatible "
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

    test_ast_and_d17_shapes();

    std::error_code error;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    g_root = std::filesystem::temp_directory_path(error) /
             ("rc_forward_decl_tests_" + std::to_string(stamp));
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

    std::cout << "Forward declaration parity tests: " << passed
              << " checks passed"
              << (failed == 0 ? "" : ", " + std::to_string(failed) + " failed")
              << '\n';
    return failed == 0 ? 0 : 1;
}
