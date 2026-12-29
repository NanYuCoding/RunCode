// D37 stage-1 VM tests.
//
// Self-contained: no test framework.  The real compiler chain (RC source ->
// D17 RCIF1 -> D37 -> RCS1 container -> loader/linker) feeds the public
// rc::D37VM.  Successful scalar cases are compared with the M0 AST interpreter
// (exit code, captured host print).  Hand-built LoadedProgram values cover
// instructions the current D37 backend does not emit (STORE_LOCAL, STORE_GLOBAL,
// DUP, SWAP, JNZ, USHR, PUSH_NULL) and malformed/unsupported bytecode paths.
// A CLI smoke test runs the real RunCodeCLI executable for `run-rcs`.

#include "rc/backend/d37_backend.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/isa.hpp"
#include "rc/format/rcif.hpp"
#include "rc/format/rcs.hpp"
#include "rc/runner/d37_vm.hpp"
#include "rc/runner/interpreter.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

namespace rcif = rc::format::rcif;
namespace fmt = rc::format;
namespace backend = rc::backend;

using fmt::RCSInstr;
using fmt::RCSOpcode;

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
    fmt::Bytes container;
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
    result.compile_ok =
        compiler.compile(source, result.program, result.compile_diagnostics, require_main);
    if (!result.compile_ok) return result;
    result.lower_ok = rc::lower_to_rcif(result.program, result.hosts, result.file,
                                        result.lowering_diagnostics);
    if (!result.lower_ok) return result;
    result.backend_ok =
        backend::lower_to_d37(result.file, result.module, result.backend_diagnostics);
    if (!result.backend_ok) return result;
    result.emit_ok = backend::emit_rcs_container(result.module, result.container,
                                                 result.emitter_diagnostics);
    if (!result.emit_ok) return result;
    result.load_ok = backend::load_and_link_rcs(result.container, result.loaded,
                                                result.loader_diagnostics);
    return result;
}

bool pipeline_ready(const Pipeline& pipeline, const std::string& source,
                    const char* label) {
    CHECK(pipeline.compile_ok);
    if (!pipeline.compile_ok) {
        std::cerr << label << " compile failed:\n"
                  << pipeline.compile_diagnostics.format("<test>") << "source:\n"
                  << source << '\n';
        return false;
    }
    CHECK(pipeline.lower_ok);
    if (!pipeline.lower_ok) {
        std::cerr << label << " lowering failed:\n"
                  << pipeline.lowering_diagnostics.format("<test>") << "source:\n"
                  << source << '\n';
        return false;
    }
    CHECK(pipeline.backend_ok);
    if (!pipeline.backend_ok) {
        std::cerr << label << " D37 backend failed:\n"
                  << pipeline.backend_diagnostics.format("<test>") << "source:\n"
                  << source << '\n';
        return false;
    }
    CHECK(pipeline.emit_ok);
    if (!pipeline.emit_ok) {
        std::cerr << label << " RCS emitter failed:\n"
                  << pipeline.emitter_diagnostics.format("<test>") << "source:\n"
                  << source << '\n';
        return false;
    }
    CHECK(pipeline.load_ok);
    if (!pipeline.load_ok) {
        std::cerr << label << " RCS loader failed:\n"
                  << pipeline.loader_diagnostics.format("<test>") << "source:\n"
                  << source << '\n';
        return false;
    }
    return true;
}

struct Outcome {
    rc::ExecutionResult result;
    std::vector<int64_t> prints;
};

Outcome run_vm(const backend::LoadedProgram& loaded, const std::string& entry) {
    Outcome outcome;
    rc::D37VM vm(loaded, [&outcome](int64_t value) {
        outcome.prints.push_back(value);
    });
    outcome.result = vm.run(entry);
    return outcome;
}

Outcome run_vm(const Pipeline& pipeline, const std::string& entry = "main") {
    return run_vm(pipeline.loaded, entry);
}

Outcome run_m0(const Pipeline& pipeline) {
    Outcome outcome;
    rc::Interpreter interpreter(pipeline.program, pipeline.hosts,
                                [&outcome](int64_t value) {
                                    outcome.prints.push_back(value);
                                });
    outcome.result = interpreter.run();
    return outcome;
}

void expect_vm_success(const std::string& source, const std::string& entry,
                       int expected_exit,
                       const std::vector<int64_t>& expected_prints,
                       bool compare_m0) {
    Pipeline pipeline = build_pipeline(source);
    if (!pipeline_ready(pipeline, source, "success")) return;
    const Outcome vm = run_vm(pipeline, entry);
    CHECK(vm.result.ok);
    if (!vm.result.ok) {
        std::cerr << "unexpected VM error[" << vm.result.error_code << "]: "
                  << vm.result.error_message << "\nsource:\n" << source << '\n';
        return;
    }
    CHECK(vm.result.exit_code == expected_exit);
    if (vm.result.exit_code != expected_exit) {
        std::cerr << "expected exit " << expected_exit << ", got "
                  << vm.result.exit_code << "\nsource:\n" << source << '\n';
    }
    CHECK(vm.prints == expected_prints);
    if (compare_m0) {
        const Outcome m0 = run_m0(pipeline);
        CHECK(m0.result.ok);
        if (!m0.result.ok) {
            std::cerr << "M0 interpreter error[" << m0.result.error_code << "]: "
                      << m0.result.error_message << "\nsource:\n" << source << '\n';
            return;
        }
        CHECK(vm.result.exit_code == m0.result.exit_code);
        CHECK(vm.prints == m0.prints);
    }
}

void expect_main_success(const std::string& source, int expected_exit,
                         const std::vector<int64_t>& expected_prints = {}) {
    expect_vm_success(source, "main", expected_exit, expected_prints, true);
}

void expect_vm_error(const std::string& source, const std::string& entry,
                     const std::string& expected_code, bool compare_m0) {
    Pipeline pipeline = build_pipeline(source);
    if (!pipeline_ready(pipeline, source, "error")) return;
    const Outcome vm = run_vm(pipeline, entry);
    CHECK(!vm.result.ok);
    if (vm.result.ok) {
        std::cerr << "expected VM error " << expected_code << ", but the run "
                  << "succeeded with exit " << vm.result.exit_code << "\nsource:\n"
                  << source << '\n';
        return;
    }
    CHECK(vm.result.error_code == expected_code);
    if (vm.result.error_code != expected_code) {
        std::cerr << "expected VM error " << expected_code << ", got "
                  << vm.result.error_code << ": " << vm.result.error_message
                  << "\nsource:\n" << source << '\n';
    }
    if (compare_m0) {
        const Outcome m0 = run_m0(pipeline);
        CHECK(!m0.result.ok);
        if (!m0.result.ok) {
            CHECK(m0.result.error_code == expected_code);
            CHECK(vm.result.error_code == m0.result.error_code);
            CHECK(vm.prints == m0.prints);
        }
    }
}

void expect_main_error(const std::string& source, const std::string& expected_code,
                       bool compare_m0 = true) {
    expect_vm_error(source, "main", expected_code, compare_m0);
}

// ---------------------------------------------------------------------------
// Hand-built LoadedProgram helpers
// ---------------------------------------------------------------------------

RCSInstr instr(RCSOpcode opcode, std::uint32_t a = 0, std::uint32_t b = 0,
               std::uint8_t flags = 0, std::uint16_t aux = 0) {
    return fmt::rcs_make_instr(opcode, flags, aux, a, b);
}

RCSInstr signed_instr(RCSOpcode opcode, std::uint32_t a = 0,
                      std::uint32_t b = 0) {
    return fmt::rcs_make_instr(opcode, fmt::kRcsFlagSigned, 0, a, b);
}

class ModuleBuilder {
public:
    explicit ModuleBuilder(std::uint32_t module_index, std::uint32_t module_id = 1) {
        module_.module_index = module_index;
        module_.container_index = module_index;
        module_.module_id = module_id;
        module_.target_id = 0;
        module_.init_rank = 0;
        module_.flags = 0;
        module_.isa_version = 0;
    }

    backend::LoadedModule& module() { return module_; }
    const backend::LoadedModule& module() const { return module_; }

    std::uint32_t add_type(rcif::TypeKind kind, std::uint16_t flags = 0) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = kind;
        record.flags = flags;
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }

    std::uint32_t add_int_type() { return add_type(rcif::TypeKind::Int); }
    std::uint32_t add_bool_type() { return add_type(rcif::TypeKind::Bool); }

    std::uint32_t add_pointer_type(std::uint64_t pointee_type_id) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = rcif::TypeKind::Pointer;
        record.base_type_id = pointee_type_id;
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }

    std::uint32_t add_const_i64(std::uint32_t type_id, std::int64_t value) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_i64(
            static_cast<std::uint64_t>(index), type_id, value));
        return index;
    }

    std::uint32_t add_const_u64(std::uint32_t type_id, std::uint64_t value) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_u64(
            static_cast<std::uint64_t>(index), type_id, value));
        return index;
    }

    std::uint32_t add_global(std::uint64_t type_id,
                             rcif::GlobalInitKind kind = rcif::GlobalInitKind::Zero) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.globals.size());
        backend::LoadedGlobal global;
        global.module_index = module_.module_index;
        global.global_index = index;
        global.global_id = static_cast<std::uint64_t>(index) + 1;
        global.symbol_id = static_cast<std::uint64_t>(index) + 1;
        global.type_id = type_id;
        global.init_kind = kind;
        global.init_ref = 0;
        global.flags = 0;
        module_.globals.push_back(global);
        return index;
    }

    std::uint32_t add_function(std::vector<RCSInstr> code,
                               std::uint32_t return_type,
                               std::uint32_t parameter_count,
                               std::uint32_t max_locals, std::uint32_t max_stack,
                               const std::string& name) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.functions.size());
        backend::LoadedFunction function;
        function.module_index = module_.module_index;
        function.function_index = index;
        function.module_id = module_.module_id;
        function.target_id = 0;
        function.symbol_id = name.empty() ? 0 : static_cast<std::uint32_t>(index) + 1;
        function.return_type_id = return_type;
        function.parameter_count = parameter_count;
        function.max_locals = max_locals;
        function.max_stack = max_stack;
        function.hidden_init = name.empty();
        function.code = std::move(code);
        module_.functions.push_back(std::move(function));

        if (!name.empty()) {
            backend::LoadedSymbol symbol;
            symbol.module_index = module_.module_index;
            symbol.symbol_index = static_cast<std::uint32_t>(module_.symbols.size());
            symbol.name = name;
            symbol.kind = fmt::RcsSymbolKind::Func;
            symbol.binding = fmt::RcsSymbolBinding::Global;
            symbol.has_definition = true;
            symbol.definition_index = index;
            module_.symbols.push_back(std::move(symbol));
        }
        return index;
    }

    backend::LoadedProgram build_program() {
        backend::LoadedProgram program;
        backend::LoadedModule moved = std::move(module_);
        program.modules.push_back(std::move(moved));
        program.init_order.push_back(0);
        return program;
    }

private:
    backend::LoadedModule module_;
};

void expect_loaded_error(const backend::LoadedProgram& program,
                         const std::string& expected_code, const char* label) {
    const Outcome outcome = run_vm(program, "main");
    CHECK(!outcome.result.ok);
    if (outcome.result.ok) {
        std::cerr << label << ": expected error " << expected_code
                  << " but the run succeeded with exit "
                  << outcome.result.exit_code << '\n';
        return;
    }
    CHECK(outcome.result.error_code == expected_code);
    if (outcome.result.error_code != expected_code) {
        std::cerr << label << ": expected error " << expected_code << ", got "
                  << outcome.result.error_code << ": "
                  << outcome.result.error_message << '\n';
    }
}

// ---------------------------------------------------------------------------
// Source-level cases
// ---------------------------------------------------------------------------

void test_returns_and_entry() {
    expect_main_success("int main() { return 42; }", 42);
    expect_main_success("int main() { return 0; }", 0);
    expect_main_success("int main() { return 300; }", 44);
    expect_main_success("int main() { return -5; }", 251);

    const std::string entry_source =
        "int other() { return 9; } int main() { return 2; }";
    expect_vm_success(entry_source, "other", 9, {}, false);
    expect_vm_success(entry_source, "main", 2, {}, false);

    {
        // A missing entry is a runtime error, not a loader failure.
        Pipeline pipeline = build_pipeline("int main() { return 0; }");
        if (!pipeline_ready(pipeline, "int main() { return 0; }", "missing entry"))
            return;
        const Outcome missing = run_vm(pipeline, "does_not_exist");
        CHECK(!missing.result.ok);
        CHECK(missing.result.error_code == "E_D37_VM_NO_ENTRY");
    }
    {
        // Entry functions must take no parameters in stage 1.
        Pipeline pipeline =
            build_pipeline("int f(int x) { return x; } int main() { return 0; }");
        if (!pipeline_ready(pipeline,
                            "int f(int x) { return x; } int main() { return 0; }",
                            "entry arguments"))
            return;
        const Outcome outcome = run_vm(pipeline, "f");
        CHECK(!outcome.result.ok);
        CHECK(outcome.result.error_code == "E_D37_VM_ENTRY_ARGUMENTS");
    }
    {
        // run() is repeatable: each call re-initializes globals and init
        // functions and starts from a fresh execution state.
        const std::string repeat_source =
            "int g = 1; int bump() { g = g + 1; return g; } "
            "int main() { return bump(); }";
        Pipeline pipeline = build_pipeline(repeat_source);
        if (!pipeline_ready(pipeline, repeat_source, "repeatable run")) return;
        backend::LoadedProgram& loaded = pipeline.loaded;
        Outcome first;
        Outcome second;
        {
            rc::D37VM vm(loaded, [&first](int64_t value) {
                first.prints.push_back(value);
            });
            first.result = vm.run();
            second.result = vm.run();
        }
        CHECK(first.result.ok);
        CHECK(second.result.ok);
        CHECK(first.result.exit_code == 2);
        CHECK(second.result.exit_code == 2);
    }
}

void test_arithmetic() {
    expect_main_success(
        "int main() { int a = 2 + 3 * 4; int b = (2 + 3) * 4; return a + b; }",
        34);
    expect_main_success(
        "int main() { return 100 - 7 / 2 + 3 % 2; }", 98);
    expect_main_success(
        "int main() { int x = 7; int y = -2; return (x / y) * 10 + (x % y) + 40; }",
        11);
    expect_main_success(
        "int main() { int x = 0xF0; return ((x & 0x3C) | 1) ^ 3; }", 50);
    expect_main_success("int main() { int x = 5; return ~x + 10; }", 4);
    expect_main_success("int main() { int x = 5; return -x + 9; }", 4);
    expect_main_success(
        "int main() { int x = -16; return (x >> 2) + (1 << 5); }", 28);
    expect_main_success(
        "int main() { int x; x = 2147483647; x = x + 1; return (x < 0) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { int x = 5; return (x * 7 - 3) % 8; }", 0);
}

void test_bool_and_logic() {
    expect_main_success(
        "int main() { bool a = 3 > 2; bool b = 2 > 3; "
        "if (a && !b) { return 1; } return 0; }",
        1);
    expect_main_success(
        "int main() { bool a = false; bool b = true; "
        "if (a || (b && (1 == 1))) { return 2; } return 0; }",
        2);
    expect_main_success(
        "int main() { bool c = (1 != 2); return c ? 3 : 4; }", 3);
    expect_main_success(
        "int main() { bool a = true; bool b = true; return (a == b) ? 7 : 8; }",
        7);
    expect_main_success(
        "int main() { bool b = 1 < 2; int x = (int)b; return x + 5; }", 6);
    expect_main_success(
        "int main() { int x = 0; bool b = (bool)x; x = 5; "
        "bool c = (bool)x; return (b == false && c == true) ? 1 : 0; }",
        1);
}

void test_integer_widths_and_unsigned() {
    expect_main_success(
        "int main() { char c = 127; c = (char)(c + 1); return c; }", 128);
    expect_main_success(
        "int main() { char c = -1; return (c < 0) ? 1 : 0; }", 1);
    expect_main_success(
        "int main() { short s = 300; int x = s; return x - 250; }", 50);
    expect_main_success(
        "int main() { int i = 70000; long l = (long)i + (long)i; "
        "return (l == 140000) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { long l = 2000000000; l = l + 2000000000; "
        "return (l > 0) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { long l = -1; return (l < 0) ? 1 : 0; }", 1);
    expect_main_success(
        "int main() { unsigned int u = 2147483647; u = u + 2; "
        "return (u > 2147483647) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { unsigned int u = 2147483647; u = u + 2; "
        "return (u / 2 == 1073741824) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { unsigned int u = 2147483647; u = u + 2; "
        "return ((u >> 31) == 1) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { unsigned int u = 7; return (u % 4) == 3 ? 1 : 0; }", 1);
    expect_main_success(
        "int main() { unsigned char c = 200; return (c > 0) ? 1 : 0; }", 1);
    expect_main_success(
        "int main() { unsigned short s = 65535; s = (unsigned short)(s + 1); return s; }", 0);
}

void test_enum_and_nominal() {
    expect_main_success(
        "enum Color { Red, Green, Blue } "
        "int main() { Color c = Color::Green; "
        "if (c == Color::Green) { return 7; } return 0; }",
        7);
    expect_main_success(
        "enum E { A, B, C } int main() { E e = E::C; return (int)e + 1; }",
        3);
    expect_main_success(
        "type UserID int int main() { UserID id = (UserID)42; return (int)id; }",
        42);
    expect_main_success(
        "type UserID int type UserID2 UserID "
        "int main() { UserID id = (UserID)7; UserID2 id2 = (UserID2)id; "
        "return (int)(UserID)id2; }",
        7);
}

void test_floating_point() {
    expect_main_success(
        "int main() { double d = 1.5 + 2.25; return (d == 3.75) ? 1 : 0; }", 1);
    expect_main_success(
        "int main() { float a = 0.1; float b = 0.2; float f = a + b; float c = 0.3; return (f == c) ? 1 : 0; }", 1);
    expect_main_success(
        "int main() { double d = 0.1 + 0.2; return (d == 0.3) ? 1 : 0; }", 0);
    expect_main_success(
        "int main() { double a = 5.0; double b = 2.0; "
        "return (a / b > 2.4) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { double d = 3.9; int i = (int)d; return i; }", 3);
    expect_main_success(
        "int main() { int i = -2; double d = (double)i + 1.5; "
        "return (d < -0.4) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { float f = 0.1; double d = (double)f; "
        "return (d != 0.1) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { double z = 0.0; double d = 1.0 / z; "
        "return (d > 0.0) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { double d = -2.7; int i = (int)d; return i + 5; }", 3);
}

void test_control_flow() {
    expect_main_success(
        "int main() { int x = 3; int y = 0; if (x > 1) { y = 5; } else { y = 9; } "
        "return y; }",
        5);
    expect_main_success(
        "int main() { int i = 0; int s = 0; while (i < 5) { s = s + i; "
        "i = i + 1; } return s; }",
        10);
    expect_main_success(
        "int main() { int s = 0; for (int i = 1; i <= 4; i = i + 1) "
        "{ s = s + i; } return s; }",
        10);
    expect_main_success(
        "int main() { int i = 0; int s = 0; do { s = s + i; i = i + 1; } "
        "while (i < 5); return s; }",
        10);
    expect_main_success(
        "int main() { int s = 0; for (int i = 0; i < 10; i = i + 1) { "
        "if (i == 2) { continue; } if (i == 6) { break; } s = s + i; } return s; }",
        13);
    expect_main_success(
        "int main() { int s = 0; for (int i = 0; i < 4; i = i + 1) "
        "{ for (int j = 0; j < 3; j = j + 1) { s = s + 1; } } return s; }",
        12);
}

void test_calls_and_recursion() {
    expect_main_success(
        "int add(int a, int b) { return a + b; } "
        "int main() { return add(20, 22); }",
        42);
    expect_main_success(
        "int f(int p0, int p1, int p2, int p3, int p4, int p5, int p6, int p7) { "
        "return p0*1 + p1*2 + p2*3 + p3*4 + p4*5 + p5*6 + p6*7 + p7*8; } "
        "int main() { return f(1, 1, 1, 1, 1, 1, 1, 1); }",
        36);
    expect_main_success(
        "int g = 0; void setg() { g = 5; } int main() { setg(); return g; }", 5);
    expect_main_success(
        "int fact(int n) { if (n <= 1) { return 1; } return n * fact(n - 1); } "
        "int main() { return fact(5); }",
        120);
    expect_main_success(
        "int fib(int n) { if (n < 2) { return n; } return fib(n - 1) + fib(n - 2); } "
        "int main() { return fib(10); }",
        55);
    expect_main_success(
        "int choose(int n, int k) { if (k == 0 || k == n) { return 1; } "
        "return choose(n - 1, k - 1) + choose(n - 1, k); } "
        "int main() { return choose(6, 2); }",
        15);
}

void test_casts() {
    expect_main_success(
        "int main() { int x = 300; char c = (char)x; return (c == 44) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { double d = 3.9; int i = (int)d; char c = (char)(-1); "
        "return (i == 3 && c == -1) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { int x = -1; unsigned int u = (unsigned int)x; "
        "return (u > 1000) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { int x = 2000000000; long l = (long)x + (long)x; "
        "return (l > 0) ? 1 : 0; }",
        1);
    expect_main_success(
        "int main() { int x = 65; char c = (char)x; int y = (int)c; "
        "return y - 60; }",
        5);
}

void test_exit() {
    expect_main_success("int main() { exit(7); return 0; }", 7);
    expect_main_success("int main() { exit(300); return 0; }", 44);
    expect_main_success("int main() { exit(-1); return 0; }", 255);
    expect_main_success(
        "void bye() { exit(5); } int main() { bye(); return 0; }", 5);
    expect_main_success(
        "int main() { if (false) { exit(9); } return 3; }", 3);
}

void test_globals_and_init() {
    expect_main_success("int a; int b = 5; int main() { return a + b; }", 5);
    expect_main_success(
        "int base() { return 4; } int g = base() + 1; int h = g; "
        "int main() { return h; }",
        5);
    expect_main_success(
        "int g = 2; void bump() { g = g + 3; } int main() { bump(); return g; }",
        5);
    expect_main_success(
        "int g = 5; int readg() { return g; } int main() { return readg(); }", 5);
    expect_main_success(
        "int mark() { print(1); return 1; } int g = mark(); "
        "int main() { print(9); return 0; }",
        0, {1, 9});
    expect_main_success(
        "double gd = 1.5; unsigned long gu = 7; "
        "int main() { return (gd == 1.5 && gu == 7) ? 1 : 0; }",
        1);
    expect_main_success(
        "char gc = -1; short gs = 300; long gl = 2000000000; "
        "int main() { return ((int)gc == -1 && (int)gs == 300 && gl > 0) ? 1 : 0; }",
        1);
}

void test_host_print() {
    expect_main_success("int main() { print(42); return 0; }", 0, {42});
    expect_main_success(
        "int main() { int x = 7; print(x); print(x + 1); return print(9); }",
        0, {7, 8, 9});
    expect_main_success(
        "int main() { int r = print(5); return r + 3; }", 3, {5});
    expect_main_success(
        "int main() { print(-5); print(1000000); return 0; }", 0, {-5, 1000000});
}

void test_unsupported_features() {
    expect_main_error(
        "struct P { int a; } int main() { P p; p.a = 1; return p.a; }",
        "E_D37_VM_UNSUPPORTED", false);
    expect_main_error(
        "int main() { int[3] a; a[1] = 5; return a[1]; }",
        "E_D37_VM_UNSUPPORTED", false);
    expect_main_error(
        "int main() { int x = 5; int* p = &x; *p = 7; return x; }",
        "E_D37_VM_UNSUPPORTED", false);
    expect_main_error(
        "int f(int a, int b) { return a + b; } "
        "int main() { int(int, int) fn = f; return fn(2, 3); }",
        "E_D37_VM_UNSUPPORTED", false);
    expect_main_error(
        "int f(int a, int b) { return a + b; } "
        "int main() { int(int, int)* p = &f; return (*p)(2, 3); }",
        "E_D37_VM_UNSUPPORTED", false);
}

void test_runtime_errors() {
    expect_main_error(
        "int main() { int z = 0; return 10 / z; }", "E_RUNTIME_DIV_ZERO");
    expect_main_error(
        "int main() { int z = 0; return 10 % z; }", "E_RUNTIME_DIV_ZERO");
    expect_main_error(
        "int main() { int x = -2147483647; x = x - 1; int y = -1; "
        "return x / y; }",
        "E_RUNTIME_OVERFLOW");
    expect_main_error(
        "int main() { int x = 1; int n = 32; return x << n; }",
        "E_RUNTIME_SHIFT");
    expect_main_error(
        "int main() { int x = 1; int n = -1; return x >> n; }",
        "E_RUNTIME_SHIFT");
    expect_main_error(
        "int main() { double z = 0.0; double d = 1.0 / z; int i = (int)d; "
        "return i; }",
        "E_RUNTIME_FLOAT_TO_INT");
    // The M0 interpreter exhausts the native C++ stack on a 1024-frame
    // recursion before its own guard triggers, so only the D37 VM is checked.
    expect_main_error(
        "int f(int n) { return f(n + 1); } int main() { return f(0); }",
        "E_RUNTIME_RECURSION", false);
    expect_main_error(
        "int main() { while (true) { } return 0; }", "E_RUNTIME_STEP_LIMIT");
}

// ---------------------------------------------------------------------------
// Hand-built instruction and failure cases
// ---------------------------------------------------------------------------

void test_hand_built_instructions() {
    {
        // STORE_LOCAL / LOAD_LOCAL.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t five = builder.add_const_i64(int_type, 5);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, five, int_type),
             instr(RCSOpcode::STORE_LOCAL, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 1, "main");
        const Outcome outcome = run_vm(builder.build_program(), "main");
        CHECK(outcome.result.ok);
        CHECK(outcome.result.exit_code == 5);
    }
    {
        // DUP / SWAP / signed SUB: [1, 2] -> swap -> 2-1=1 -> dup -> 1+1=2.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t one = builder.add_const_i64(int_type, 1);
        const std::uint32_t two = builder.add_const_i64(int_type, 2);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, one, int_type),
             instr(RCSOpcode::PUSH_CONST, two, int_type),
             instr(RCSOpcode::SWAP), signed_instr(RCSOpcode::SUB),
             instr(RCSOpcode::DUP), signed_instr(RCSOpcode::ADD),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        const Outcome outcome = run_vm(builder.build_program(), "main");
        CHECK(outcome.result.ok);
        CHECK(outcome.result.exit_code == 2);
    }
    {
        // JNZ taken.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t yes = builder.add_const_i64(bool_type, 1);
        const std::uint32_t one = builder.add_const_i64(int_type, 1);
        const std::uint32_t two = builder.add_const_i64(int_type, 2);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, yes, bool_type),
             instr(RCSOpcode::JNZ, 4), instr(RCSOpcode::PUSH_CONST, one, int_type),
             instr(RCSOpcode::JMP, 5), instr(RCSOpcode::PUSH_CONST, two, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        const Outcome outcome = run_vm(builder.build_program(), "main");
        CHECK(outcome.result.ok);
        CHECK(outcome.result.exit_code == 2);
    }
    {
        // JNZ not taken (falls through to the "false" value).
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t no = builder.add_const_i64(bool_type, 0);
        const std::uint32_t one = builder.add_const_i64(int_type, 1);
        const std::uint32_t two = builder.add_const_i64(int_type, 2);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, no, bool_type),
             instr(RCSOpcode::JNZ, 4), instr(RCSOpcode::PUSH_CONST, one, int_type),
             instr(RCSOpcode::JMP, 5), instr(RCSOpcode::PUSH_CONST, two, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        const Outcome outcome = run_vm(builder.build_program(), "main");
        CHECK(outcome.result.ok);
        CHECK(outcome.result.exit_code == 1);
    }
    {
        // STORE_GLOBAL / LOAD_GLOBAL.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_global(int_type);
        const std::uint32_t seven = builder.add_const_i64(int_type, 7);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, seven, int_type),
             instr(RCSOpcode::STORE_GLOBAL, 0, int_type),
             instr(RCSOpcode::LOAD_GLOBAL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        const Outcome outcome = run_vm(builder.build_program(), "main");
        CHECK(outcome.result.ok);
        CHECK(outcome.result.exit_code == 7);
    }
    {
        // USHR on unsigned long: 0xFFFFFFFFFFFFFFFF >>> 1 == 0x7FFFFFFFFFFFFFFF.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t u64_type =
            builder.add_type(rcif::TypeKind::Long, rcif::kTypeFlagUnsigned);
        const std::uint32_t all_ones =
            builder.add_const_u64(u64_type, 0xFFFFFFFFFFFFFFFFull);
        const std::uint32_t one_u64 = builder.add_const_u64(u64_type, 1);
        const std::uint32_t max_signed =
            builder.add_const_u64(u64_type, 0x7FFFFFFFFFFFFFFFull);
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        const std::uint32_t one = builder.add_const_i64(int_type, 1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, all_ones, u64_type),
             instr(RCSOpcode::PUSH_CONST, one_u64, u64_type),
             instr(RCSOpcode::USHR),
             instr(RCSOpcode::PUSH_CONST, max_signed, u64_type),
             instr(RCSOpcode::EQ), instr(RCSOpcode::JNZ, 8),
             instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::JMP, 9),
             instr(RCSOpcode::PUSH_CONST, one, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        const Outcome outcome = run_vm(builder.build_program(), "main");
        CHECK(outcome.result.ok);
        CHECK(outcome.result.exit_code == 1);
    }
    {
        // PUSH_NULL with a scalar type is the scalar zero value.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        const Outcome outcome = run_vm(builder.build_program(), "main");
        CHECK(outcome.result.ok);
        CHECK(outcome.result.exit_code == 0);
    }
    {
        // PUSH_NULL with a pointer type pushes the null address (the
        // instruction itself is supported; pointer operations remain stage 2).
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t pointer_type = builder.add_pointer_type(int_type);
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, pointer_type),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        const Outcome outcome = run_vm(builder.build_program(), "main");
        CHECK(outcome.result.ok);
        CHECK(outcome.result.exit_code == 0);
    }
    {
        // Dereferencing the null address is a runtime address error.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t pointer_type = builder.add_pointer_type(int_type);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, pointer_type),
             instr(RCSOpcode::LOAD_IND, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_BAD_ADDRESS",
                            "null pointer dereference");
    }
}

void test_hand_built_failures() {
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function({instr(RCSOpcode::POP)}, int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_STACK_UNDERFLOW",
                            "stack underflow");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        const std::uint32_t one = builder.add_const_i64(int_type, 1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::PUSH_CONST, one, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_STACK_OVERFLOW",
                            "stack overflow");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function({instr(RCSOpcode::JMP, 5)}, int_type, 0, 0, 0, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_BAD_JUMP",
                            "jump target");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::LOAD_LOCAL, 3, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_BAD_LOCAL",
                            "local index");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::LOAD_GLOBAL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_BAD_GLOBAL",
                            "global index");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_BAD_CONSTANT",
                            "constant index");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::LOAD_LOCAL, 0, 999),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_BAD_TYPE",
                            "unknown type");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::LOAD_IND, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_BAD_ADDRESS",
                            "bad address");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::RET_VOID)}, int_type, 0, 0, 0, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_BAD_RETURN",
                            "RET_VOID in a non-void function");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::FIELD_ADDR, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_UNSUPPORTED",
                            "field address");
    }
    {
        // CALL arity mismatch: callee needs one argument, the call passes zero.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        const std::uint32_t callee = builder.add_function(
            {instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 1, 1, 1, "callee");
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::CALL, callee, 0),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_CALL_ARITY",
                            "call arity");
    }
    {
        // A resolved Global import is a stage-2 feature even when no
        // instruction would touch it.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        backend::LoadedImport import;
        import.module_index = 0;
        import.import_index = 0;
        import.name = "provider::g";
        import.kind = fmt::RcsImportKind::Global;
        import.resolution = backend::LoadedImportResolution::ResolvedSymbol;
        import.provider_module_index = 0;
        import.provider_function = backend::kLoadedNoIndex;
        import.provider_global = 0;
        builder.module().imports.push_back(import);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_UNSUPPORTED",
                            "global import");
    }
    {
        // A checked (bit 1) arithmetic instruction is stage-2.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::ADD, 0, 0, fmt::kRcsFlagChecked),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_UNSUPPORTED",
                            "checked arithmetic");
    }
    {
        // A nonzero aux operand is not defined in stage 1.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::ADD, 0, 0, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_UNSUPPORTED",
                            "nonzero aux");
    }
    {
        // An unknown opcode byte is rejected, not executed.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function({fmt::rcs_make_raw_instr(200, 0, 0, 0, 0)},
                             int_type, 0, 0, 0, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_UNSUPPORTED",
                            "unknown opcode");
    }
    {
        // Infinite loop: the step limit stops it.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function({instr(RCSOpcode::JMP, 0)}, int_type, 0, 0, 0, "main");
        expect_loaded_error(builder.build_program(), "E_RUNTIME_STEP_LIMIT",
                            "step limit");
    }
}

// ---------------------------------------------------------------------------
// Hand-built cross-module calls and host imports
// ---------------------------------------------------------------------------

void test_cross_module_calls() {
    ModuleBuilder provider(0, 1);
    const std::uint32_t provider_int = provider.add_int_type();
    provider.add_function(
        {instr(RCSOpcode::LOAD_LOCAL, 0, provider_int),
         instr(RCSOpcode::LOAD_LOCAL, 1, provider_int),
         signed_instr(RCSOpcode::ADD),
         instr(RCSOpcode::RET, provider_int, 0)},
        provider_int, 2, 2, 2, "add");

    ModuleBuilder consumer(1, 2);
    const std::uint32_t consumer_int = consumer.add_int_type();
    const std::uint32_t c40 = consumer.add_const_i64(consumer_int, 40);
    const std::uint32_t c2 = consumer.add_const_i64(consumer_int, 2);
    backend::LoadedImport import;
    import.module_index = 1;
    import.import_index = 0;
    import.name = "provider::add";
    import.kind = fmt::RcsImportKind::Func;
    import.resolution = backend::LoadedImportResolution::ResolvedSymbol;
    import.provider_module_index = 0;
    import.provider_function = 0;
    import.provider_symbol_index = 0;
    import.provider_binding = fmt::RcsSymbolBinding::Global;
    consumer.module().imports.push_back(import);
    consumer.add_function(
        {instr(RCSOpcode::PUSH_CONST, c40, consumer_int),
         instr(RCSOpcode::PUSH_CONST, c2, consumer_int),
         instr(RCSOpcode::CALL_EXT, 0, 2),
         instr(RCSOpcode::RET, consumer_int, 0)},
        consumer_int, 0, 0, 2, "main");

    backend::LoadedProgram provider_program = provider.build_program();
    backend::LoadedProgram consumer_program = consumer.build_program();
    backend::LoadedProgram merged;
    merged.modules.push_back(std::move(provider_program.modules.front()));
    merged.modules.push_back(std::move(consumer_program.modules.front()));
    merged.modules[0].module_index = 0;
    merged.modules[1].module_index = 1;
    for (backend::LoadedFunction& function : merged.modules[1].functions) {
        function.module_index = 1;
    }
    for (backend::LoadedSymbol& symbol : merged.modules[1].symbols) {
        symbol.module_index = 1;
    }
    for (backend::LoadedImport& entry : merged.modules[1].imports) {
        entry.module_index = 1;
    }
    merged.init_order = {0, 1};

    const Outcome outcome = run_vm(merged, "main");
    CHECK(outcome.result.ok);
    CHECK(outcome.result.exit_code == 42);
}

void test_unresolved_host_imports() {
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        backend::LoadedImport import;
        import.module_index = 0;
        import.import_index = 0;
        import.name = "host::other";
        import.kind = fmt::RcsImportKind::Func;
        import.resolution = backend::LoadedImportResolution::UnresolvedHost;
        builder.module().imports.push_back(import);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), "E_D37_VM_HOST_UNBOUND",
                            "unbound host import");
    }
    {
        // host::print is bound to the callback and returns int 0, but the
        // callback still receives the converted argument.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t c42 = builder.add_const_i64(int_type, 42);
        backend::LoadedImport import;
        import.module_index = 0;
        import.import_index = 0;
        import.name = "host::print";
        import.kind = fmt::RcsImportKind::Func;
        import.resolution = backend::LoadedImportResolution::UnresolvedHost;
        builder.module().imports.push_back(import);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c42, int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        const backend::LoadedProgram program = builder.build_program();
        Outcome outcome;
        {
            rc::D37VM vm(program, [&outcome](int64_t value) {
                outcome.prints.push_back(value);
            });
            outcome.result = vm.run("main");
        }
        CHECK(outcome.result.ok);
        CHECK(outcome.result.exit_code == 0);
        CHECK(outcome.prints == std::vector<int64_t>{42});
    }
}

// ---------------------------------------------------------------------------
// Module initialization order with two merged modules
// ---------------------------------------------------------------------------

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

void test_module_init_order() {
    const std::string source_a =
        "int mark_a() { print(1); return 1; } int ga = mark_a(); "
        "int main() { print(9); return 0; }";
    const std::string source_b =
        "int mark_b() { print(2); return 2; } int gb = mark_b();";

    Pipeline a = build_pipeline(source_a);
    Pipeline b = build_pipeline(source_b, false);
    if (!pipeline_ready(a, source_a, "init order A")) return;
    if (!pipeline_ready(b, source_b, "init order B")) return;

    // The hidden init functions must run in init_order, not module order.
    backend::LoadedProgram b_then_a = merge_modules(b, a);
    const Outcome first = run_vm(b_then_a, "main");
    CHECK(first.result.ok);
    if (first.result.ok) {
        CHECK(first.result.exit_code == 0);
        CHECK(first.prints == (std::vector<int64_t>{2, 1, 9}));
    }

    backend::LoadedProgram a_then_b = merge_modules(a, b);
    const Outcome second = run_vm(a_then_b, "main");
    CHECK(second.result.ok);
    if (second.result.ok) {
        CHECK(second.result.exit_code == 0);
        CHECK(second.prints == (std::vector<int64_t>{1, 2, 9}));
    }
}

// ---------------------------------------------------------------------------
// CLI helper and smoke test
// ---------------------------------------------------------------------------

int run_process(const std::string& program, const std::vector<std::string>& args) {
#ifdef _WIN32
    std::vector<const char*> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(program.c_str());
    for (const std::string& arg : args) argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    return static_cast<int>(_spawnv(_P_WAIT, program.c_str(), argv.data()));
#else
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char*>(program.c_str()));
        for (const std::string& arg : args) {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);
        execvp(program.c_str(), argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (!WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
#endif
}

bool write_bytes(const std::filesystem::path& path, const fmt::Bytes& bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

void test_cli(const std::string& cli_path) {
    if (cli_path.empty()) {
        std::cerr << "rc_d37_vm_tests: no RunCodeCLI path supplied; skipping CLI tests\n";
        return;
    }

    std::error_code error;
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path directory =
        std::filesystem::current_path(error) /
        ("rc_d37_vm_cli_" + std::to_string(stamp));
    CHECK(!error);
    std::filesystem::create_directories(directory, error);
    CHECK(!error);
    if (error) return;

    const std::filesystem::path ok_path = directory / "ok.rcs";
    const std::filesystem::path seven_path = directory / "seven.rcs";
    const std::filesystem::path runtime_path = directory / "runtime.rcs";
    const std::filesystem::path bad_path = directory / "bad.rcs";
    const std::filesystem::path missing_path = directory / "missing.rcs";
    const std::filesystem::path source_path = directory / "smoke.rc";

    Pipeline ok = build_pipeline("int main() { return 0; }");
    Pipeline seven = build_pipeline("int main() { return 7; }");
    Pipeline runtime =
        build_pipeline("int main() { int z = 0; return 10 / z; }");
    CHECK(pipeline_ready(ok, "int main() { return 0; }", "CLI ok"));
    CHECK(pipeline_ready(seven, "int main() { return 7; }", "CLI seven"));
    CHECK(pipeline_ready(runtime, "int main() { int z = 0; return 10 / z; }",
                         "CLI runtime"));
    if (!ok.emit_ok || !seven.emit_ok || !runtime.emit_ok) {
        std::filesystem::remove_all(directory, error);
        return;
    }

    CHECK(write_bytes(ok_path, ok.container));
    CHECK(write_bytes(seven_path, seven.container));
    CHECK(write_bytes(runtime_path, runtime.container));
    CHECK(write_bytes(bad_path, fmt::Bytes{'n', 'o', 't', ' ', 'r', 'c', 's'}));
    {
        std::ofstream source(source_path, std::ios::binary | std::ios::trunc);
        source << "int main() { return 3; }\n";
        CHECK(static_cast<bool>(source));
    }

    // Success returns the program's exit code (not only 0/1).
    CHECK(run_process(cli_path, {"run-rcs", ok_path.string()}) == 0);
    CHECK(run_process(cli_path, {"run-rcs", seven_path.string()}) == 7);
    // Load and runtime failures are 1, usage/I/O failures are 2.
    CHECK(run_process(cli_path, {"run-rcs", bad_path.string()}) == 1);
    CHECK(run_process(cli_path, {"run-rcs", runtime_path.string()}) == 1);
    CHECK(run_process(cli_path, {"run-rcs", missing_path.string()}) == 2);
    CHECK(run_process(cli_path, {"run-rcs"}) == 2);
    CHECK(run_process(cli_path, {"run-rcs", ok_path.string(), "extra"}) == 2);

    // The existing AST `run` path and the RCS loader `load-rcs` path are
    // untouched.
    CHECK(run_process(cli_path, {"run", source_path.string()}) == 3);
    CHECK(run_process(cli_path, {"check", source_path.string()}) == 0);
    CHECK(run_process(cli_path, {"load-rcs", ok_path.string()}) == 0);

    std::filesystem::remove_all(directory, error);
}

} // namespace

int main(int argc, char** argv) {
    test_returns_and_entry();
    test_arithmetic();
    test_bool_and_logic();
    test_integer_widths_and_unsigned();
    test_enum_and_nominal();
    test_floating_point();
    test_control_flow();
    test_calls_and_recursion();
    test_casts();
    test_exit();
    test_globals_and_init();
    test_host_print();
    test_unsupported_features();
    test_runtime_errors();
    test_hand_built_instructions();
    test_hand_built_failures();
    test_cross_module_calls();
    test_unresolved_host_imports();
    test_module_init_order();
    test_cli(argc > 1 ? argv[1] : "");

    if (failed != 0) {
        std::cerr << "rc_d37_vm_tests: " << failed << " of " << (passed + failed)
                  << " checks failed\n";
        return 1;
    }
    std::cout << "rc_d37_vm_tests: " << passed << " checks passed\n";
    return 0;
}
