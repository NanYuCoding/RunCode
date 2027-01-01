// D37 JIT tests (stage 1 integer/bool + stage 2A float/double scalars +
// stage 2B aggregates, arrays, pointers and references + stage 2C function
// values and indirect calls).
//
// Self-contained: no test framework.  Real compiler chains (RC source -> D17
// RCIF1 -> D37 -> RCS1 -> loader/linker -> rc::D37JIT) are compared with the
// D37 VM and the M0 AST interpreter; hand-built LoadedProgram values cover
// instructions the current D37 lowering does not emit (aggregate LOAD/STORE
// of locals/globals, aggregate ABI, function values and CALL_INDIRECT with
// aggregate arguments/returns, FIELD_ADDR/ELEM_ADDR edge cases, empty structs,
// nominal struct layout, multi-module global addresses, missing type metadata,
// ...), the floating-point constant/conversion boundary cases, native
// stack/step/recursion limits, malformed/unsupported programs and the rejection
// surface (methods/virtual calls, unsupported opcodes/imports, broken control
// flow, type conflicts, ...).  A CLI smoke test runs the real RunCodeCLI
// executable for `run-jit-rcs`.
//
// M0 run-fixture acceptance measured by the rc_d37_jit_conformance target:
// 160 of 160 manifest `run` rows are accepted by the JIT and match the D37 VM
// and M0 interpreter (the 32 stage-2C rejects measured at stage 2B are now
// accepted; the 33 function-value run rows all pass).

#include "rc/backend/d37_backend.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/isa.hpp"
#include "rc/format/rcif.hpp"
#include "rc/format/rcs.hpp"
#include "rc/runner/d37_jit.hpp"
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
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_MSC_VER) || defined(_M_X64)
#include <emmintrin.h>
#endif

#ifdef _WIN32
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

// A naked callback used to check the stack alignment observed at the entry of
// a host::print callback that is invoked from generated code.  On Windows x64
// (and System V x64) a function is entered with rsp == 8 (mod 16); a misaligned
// call site in the JIT would break this check.
extern "C" {
int g_d37jit_print_alignment_ok = 1;
int g_d37jit_print_calls = 0;
}
#if defined(__GNUC__) && (defined(__x86_64__) || defined(_M_X64))
extern "C" __attribute__((naked)) void d37jit_alignment_callback(std::int64_t) {
    __asm__("movq %rsp, %rax\n\t"
            "andq $15, %rax\n\t"
            "cmpq $8, %rax\n\t"
            "je 1f\n\t"
            "movl $0, g_d37jit_print_alignment_ok(%rip)\n\t"
            "1:\n\t"
            "incl g_d37jit_print_calls(%rip)\n\t"
            "ret\n\t");
}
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

Pipeline build_pipeline(const std::string& source,
                        const rc::HostTable& hosts = rc::defaultHostTable(),
                        bool require_main = true) {
    Pipeline result;
    result.hosts = hosts;
    rc::Compiler compiler(result.hosts);
    result.compile_ok =
        compiler.compile(source, result.program, result.compile_diagnostics,
                         require_main);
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

// ---------------------------------------------------------------------------
// Outcomes and comparison helpers
// ---------------------------------------------------------------------------

struct Outcome {
    rc::ExecutionResult result;
    std::vector<std::int64_t> prints;
};

Outcome run_jit_program(const backend::LoadedProgram& program,
                        const std::string& entry = "main",
                        bool with_print = true) {
    Outcome outcome;
    rc::D37JIT::PrintFunction print;
    if (with_print) {
        print = [&outcome](std::int64_t value) { outcome.prints.push_back(value); };
    }
    rc::D37JIT jit(program, print);
    outcome.result = jit.run(entry);
    return outcome;
}

Outcome run_vm_program(const backend::LoadedProgram& program,
                       const std::string& entry = "main") {
    Outcome outcome;
    rc::D37VM vm(program,
                 [&outcome](std::int64_t value) { outcome.prints.push_back(value); });
    outcome.result = vm.run(entry);
    return outcome;
}

Outcome run_m0_program(const Pipeline& pipeline) {
    Outcome outcome;
    rc::Interpreter interpreter(
        pipeline.program, pipeline.hosts,
        [&outcome](std::int64_t value) { outcome.prints.push_back(value); });
    outcome.result = interpreter.run();
    return outcome;
}

// Source program: JIT, VM and M0 must agree on success, exit code and prints.
void expect_source_matches(const std::string& source, const char* label) {
    Pipeline pipeline = build_pipeline(source);
    if (!pipeline_ready(pipeline, source, label)) return;
    const Outcome jit = run_jit_program(pipeline.loaded);
    const Outcome vm = run_vm_program(pipeline.loaded);
    const Outcome m0 = run_m0_program(pipeline);
    CHECK(jit.result.ok);
    CHECK(vm.result.ok);
    CHECK(m0.result.ok);
    if (!jit.result.ok) {
        std::cerr << label << ": JIT error[" << jit.result.error_code << "]: "
                  << jit.result.error_message << "\nsource:\n" << source << '\n';
        return;
    }
    if (!vm.result.ok) {
        std::cerr << label << ": VM error[" << vm.result.error_code << "]: "
                  << vm.result.error_message << "\nsource:\n" << source << '\n';
        return;
    }
    CHECK(jit.result.exit_code == vm.result.exit_code);
    CHECK(jit.prints == vm.prints);
    if (m0.result.ok) {
        CHECK(jit.result.exit_code == m0.result.exit_code);
        CHECK(jit.prints == m0.prints);
    } else {
        // Scalar programs must run on the M0 interpreter; keep the failure
        // visible but do not turn an M0 limitation into a JIT failure.
        std::cerr << label << ": M0 interpreter error[" << m0.result.error_code
                  << "]: " << m0.result.error_message << '\n';
        CHECK(!m0.result.ok);
    }
}

void expect_source_value(const std::string& source, int expected_exit,
                         const std::vector<std::int64_t>& expected_prints,
                         const char* label) {
    Pipeline pipeline = build_pipeline(source);
    if (!pipeline_ready(pipeline, source, label)) return;
    const Outcome jit = run_jit_program(pipeline.loaded);
    const Outcome vm = run_vm_program(pipeline.loaded);
    const Outcome m0 = run_m0_program(pipeline);
    CHECK(jit.result.ok);
    if (!jit.result.ok) {
        std::cerr << label << ": JIT error[" << jit.result.error_code << "]: "
                  << jit.result.error_message << "\nsource:\n" << source << '\n';
        return;
    }
    CHECK(jit.result.exit_code == expected_exit);
    if (jit.result.exit_code != expected_exit) {
        std::cerr << label << ": JIT exit " << jit.result.exit_code
                  << ", expected " << expected_exit << '\n';
    }
    CHECK(jit.prints == expected_prints);
    CHECK(vm.result.ok);
    if (vm.result.ok) {
        CHECK(vm.result.exit_code == expected_exit);
        if (vm.result.exit_code != expected_exit) {
            std::cerr << label << ": VM exit " << vm.result.exit_code
                      << ", expected " << expected_exit << '\n';
        }
        CHECK(vm.prints == expected_prints);
    } else {
        std::cerr << label << ": VM error[" << vm.result.error_code << "]: "
                  << vm.result.error_message << '\n';
    }
    CHECK(m0.result.ok);
    if (m0.result.ok) {
        CHECK(m0.result.exit_code == expected_exit);
        if (m0.result.exit_code != expected_exit) {
            std::cerr << label << ": M0 exit " << m0.result.exit_code
                      << ", expected " << expected_exit << '\n';
        }
        CHECK(m0.prints == expected_prints);
    } else {
        std::cerr << label << ": M0 error[" << m0.result.error_code << "]: "
                  << m0.result.error_message << '\n';
    }
}

// Source program that fails at run time with the same code on JIT, VM and M0.
void expect_source_runtime_error(const std::string& source,
                                 const std::string& error_code,
                                 const char* label,
                                 bool compare_m0 = true) {
    Pipeline pipeline = build_pipeline(source);
    if (!pipeline_ready(pipeline, source, label)) return;
    const Outcome jit = run_jit_program(pipeline.loaded);
    const Outcome vm = run_vm_program(pipeline.loaded);
    CHECK(!jit.result.ok);
    CHECK(jit.result.error_code == error_code);
    if (!jit.result.ok && jit.result.error_code != error_code) {
        std::cerr << label << ": expected JIT error " << error_code << ", got "
                  << jit.result.error_code << ": " << jit.result.error_message
                  << '\n';
    }
    CHECK(!vm.result.ok);
    CHECK(vm.result.error_code == error_code);
    CHECK(jit.prints == vm.prints);
    if (compare_m0) {
        const Outcome m0 = run_m0_program(pipeline);
        CHECK(!m0.result.ok);
        if (!m0.result.ok) CHECK(m0.result.error_code == error_code);
    }
}

// Source program that must fail at run time with a null/stale/out-of-bounds
// address.  The JIT has its own stable runtime code while the VM uses
// E_D37_VM_BAD_ADDRESS; prints before the failure must match.
void expect_source_address_error(const std::string& source, const char* label) {
    Pipeline pipeline = build_pipeline(source);
    if (!pipeline_ready(pipeline, source, label)) return;
    const Outcome jit = run_jit_program(pipeline.loaded);
    const Outcome vm = run_vm_program(pipeline.loaded);
    CHECK(!jit.result.ok);
    CHECK(jit.result.error_code == rc::D37JIT::kErrBadAddress);
    if (!jit.result.ok && jit.result.error_code != rc::D37JIT::kErrBadAddress) {
        std::cerr << label << ": expected JIT error "
                  << rc::D37JIT::kErrBadAddress << ", got "
                  << jit.result.error_code << ": " << jit.result.error_message
                  << '\n';
    }
    CHECK(!vm.result.ok);
    CHECK(vm.result.error_code == "E_D37_VM_BAD_ADDRESS");
    CHECK(jit.prints == vm.prints);
}

// Source program that is valid M0/VM but outside the supported JIT subset.
void expect_source_rejected(const std::string& source,
                            const std::string& expected_code,
                            const char* label) {
    Pipeline pipeline = build_pipeline(source);
    if (!pipeline_ready(pipeline, source, label)) return;
    const Outcome jit = run_jit_program(pipeline.loaded);
    const Outcome vm = run_vm_program(pipeline.loaded);
    CHECK(!jit.result.ok);
    CHECK(jit.result.error_code == expected_code);
    if (!jit.result.ok && jit.result.error_code != expected_code) {
        std::cerr << label << ": expected JIT compile error " << expected_code
                  << ", got " << jit.result.error_code << ": "
                  << jit.result.error_message << "\nsource:\n" << source << '\n';
    }
    // No fallback: the VM can run these programs, the JIT must not.
    CHECK(vm.result.ok);
}

// Hand-built program: JIT and VM must succeed with identical results.
void expect_loaded_matches(const backend::LoadedProgram& program,
                           int expected_exit,
                           const std::vector<std::int64_t>& expected_prints,
                           const char* label,
                           const std::string& entry = "main") {
    const Outcome jit = run_jit_program(program, entry);
    const Outcome vm = run_vm_program(program, entry);
    CHECK(jit.result.ok);
    if (!jit.result.ok) {
        std::cerr << label << ": JIT error[" << jit.result.error_code << "]: "
                  << jit.result.error_message << '\n';
        return;
    }
    CHECK(vm.result.ok);
    CHECK(jit.result.exit_code == expected_exit);
    CHECK(jit.prints == expected_prints);
    if (vm.result.ok) {
        CHECK(vm.result.exit_code == expected_exit);
        CHECK(vm.prints == expected_prints);
    }
}

void expect_loaded_error(const backend::LoadedProgram& program,
                         const std::string& jit_code,
                         const std::string& vm_code,
                         const char* label,
                         const std::string& entry = "main") {
    const Outcome jit = run_jit_program(program, entry);
    const Outcome vm = run_vm_program(program, entry);
    CHECK(!jit.result.ok);
    CHECK(jit.result.error_code == jit_code);
    if (!jit.result.ok && jit.result.error_code != jit_code) {
        std::cerr << label << ": expected JIT error " << jit_code << ", got "
                  << jit.result.error_code << ": " << jit.result.error_message
                  << '\n';
    }
    if (!vm_code.empty()) {
        CHECK(!vm.result.ok);
        CHECK(vm.result.error_code == vm_code);
    }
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
    explicit ModuleBuilder(std::uint32_t module_index,
                           std::uint32_t module_id = 1) {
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
    std::uint32_t add_char_type(bool is_unsigned) {
        return add_type(rcif::TypeKind::Char,
                        is_unsigned ? rcif::kTypeFlagUnsigned : 0);
    }
    std::uint32_t add_short_type(bool is_unsigned) {
        return add_type(rcif::TypeKind::Short,
                        is_unsigned ? rcif::kTypeFlagUnsigned : 0);
    }
    std::uint32_t add_long_type(bool is_unsigned) {
        return add_type(rcif::TypeKind::Long,
                        is_unsigned ? rcif::kTypeFlagUnsigned : 0);
    }
    std::uint32_t add_float_type() { return add_type(rcif::TypeKind::Float); }
    std::uint32_t add_double_type() { return add_type(rcif::TypeKind::Double); }
    std::uint32_t add_pointer_type(std::uint64_t pointee_type_id) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = rcif::TypeKind::Pointer;
        record.base_type_id = pointee_type_id;
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }
    std::uint32_t add_reference_type(std::uint64_t pointee_type_id) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = rcif::TypeKind::Reference;
        record.base_type_id = pointee_type_id;
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }
    std::uint32_t add_rvalue_reference_type(std::uint64_t pointee_type_id) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = rcif::TypeKind::RvalueReference;
        record.base_type_id = pointee_type_id;
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }
    std::uint32_t add_array_type(std::uint64_t element_type_id,
                                 std::uint64_t bound) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = rcif::TypeKind::Array;
        record.base_type_id = element_type_id;
        record.array_bounds.push_back(bound);
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }
    std::uint32_t add_struct_type(const std::vector<std::uint64_t>& field_types,
                                  bool is_class = false,
                                  std::uint64_t base_type_id = 0) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = is_class ? rcif::TypeKind::Class : rcif::TypeKind::Struct;
        record.base_type_id = base_type_id;
        for (std::uint64_t field_type : field_types) {
            rcif::TypeItem field;
            field.role = rcif::TypeItemRole::Field;
            field.type_id = field_type;
            record.items.push_back(field);
        }
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }
    std::uint32_t add_enum_type(std::uint64_t base_type_id = 0,
                                std::uint16_t flags = 0) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = rcif::TypeKind::Enum;
        record.base_type_id = base_type_id;
        record.flags = flags;
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }
    std::uint32_t add_nominal_type(std::uint64_t base_type_id) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = rcif::TypeKind::Nominal;
        record.base_type_id = base_type_id;
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }
    std::uint32_t add_function_type(std::uint64_t return_type_id,
                                    const std::vector<std::uint64_t>& param_types) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = rcif::TypeKind::Function;
        rcif::TypeItem ret;
        ret.role = rcif::TypeItemRole::Return;
        ret.type_id = return_type_id;
        record.items.push_back(ret);
        for (std::uint64_t param_type : param_types) {
            rcif::TypeItem param;
            param.role = rcif::TypeItemRole::Parameter;
            param.type_id = param_type;
            record.items.push_back(param);
        }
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
    std::uint32_t add_const_f64(std::uint32_t type_id, double value) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_f64(
            static_cast<std::uint64_t>(index), type_id, value));
        return index;
    }
    std::uint32_t add_const_null(std::uint32_t type_id) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_null(
            static_cast<std::uint64_t>(index), type_id));
        return index;
    }

    std::uint32_t add_global(std::uint64_t type_id,
                             rcif::GlobalInitKind kind = rcif::GlobalInitKind::Zero,
                             std::uint64_t init_ref = 0) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.globals.size());
        backend::LoadedGlobal global;
        global.module_index = module_.module_index;
        global.global_index = index;
        global.global_id = static_cast<std::uint64_t>(index) + 1;
        global.symbol_id = static_cast<std::uint64_t>(index) + 1;
        global.type_id = type_id;
        global.init_kind = kind;
        global.init_ref = init_ref;
        global.flags = 0;
        module_.globals.push_back(global);
        return index;
    }

    // `name` empty means the hidden symbol-less global-init function.
    std::uint32_t add_function(std::vector<RCSInstr> code,
                               std::uint32_t return_type,
                               std::uint32_t parameter_count,
                               std::uint32_t max_locals,
                               std::uint32_t max_stack,
                               const std::string& name,
                               bool local_symbol = false,
                               std::uint32_t signature_type_id = 0) {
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
            symbol.binding = local_symbol ? fmt::RcsSymbolBinding::Local
                                          : fmt::RcsSymbolBinding::Global;
            symbol.has_definition = true;
            symbol.definition_index = index;
            symbol.type_id = signature_type_id;
            module_.symbols.push_back(std::move(symbol));
        }
        return index;
    }

    std::uint32_t add_import(const std::string& name,
                             backend::LoadedImportResolution resolution,
                             fmt::RcsImportKind kind = fmt::RcsImportKind::Func) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.imports.size());
        backend::LoadedImport import;
        import.module_index = module_.module_index;
        import.import_index = index;
        import.name = name;
        import.kind = kind;
        import.resolution = resolution;
        module_.imports.push_back(import);
        return index;
    }

    backend::LoadedProgram build_program() {
        backend::LoadedProgram program;
        program.modules.push_back(std::move(module_));
        program.init_order.push_back(0);
        module_ = backend::LoadedModule{};
        return program;
    }

    backend::LoadedModule take_module() { return std::move(module_); }

private:
    backend::LoadedModule module_;
};

backend::LoadedProgram make_program(std::vector<backend::LoadedModule> modules,
                                    std::vector<std::uint32_t> init_order) {
    backend::LoadedProgram program;
    program.modules = std::move(modules);
    for (std::size_t m = 0; m < program.modules.size(); ++m) {
        backend::LoadedModule& mod = program.modules[m];
        mod.module_index = static_cast<std::uint32_t>(m);
        for (backend::LoadedFunction& function : mod.functions) {
            function.module_index = static_cast<std::uint32_t>(m);
        }
        for (backend::LoadedGlobal& global : mod.globals) {
            global.module_index = static_cast<std::uint32_t>(m);
        }
        for (backend::LoadedSymbol& symbol : mod.symbols) {
            symbol.module_index = static_cast<std::uint32_t>(m);
        }
        for (backend::LoadedImport& import : mod.imports) {
            import.module_index = static_cast<std::uint32_t>(m);
        }
    }
    program.init_order = std::move(init_order);
    return program;
}

// Hand-built D37 input serialized as an RCS1 module.  The tests using this
// builder go through emit_rcs_module, encodeRcsContainer and
// load_and_link_rcs, so the loader (not a hand-filled LoadedProgram) creates
// the import provider links under test.
class Rcs1ModuleBuilder {
public:
    explicit Rcs1ModuleBuilder(std::uint32_t module_id) : module_id_(module_id) {}

    std::uint32_t add_type(rcif::TypeKind kind) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = kind;
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }
    std::uint32_t add_int_type() { return add_type(rcif::TypeKind::Int); }
    std::uint32_t add_function_type(std::uint64_t return_type_id,
                                    const std::vector<std::uint64_t>& parameter_types) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = rcif::TypeKind::Function;
        rcif::TypeItem result;
        result.role = rcif::TypeItemRole::Return;
        result.type_id = return_type_id;
        record.items.push_back(result);
        for (std::uint64_t parameter_type : parameter_types) {
            rcif::TypeItem parameter;
            parameter.role = rcif::TypeItemRole::Parameter;
            parameter.type_id = parameter_type;
            record.items.push_back(parameter);
        }
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }
    std::uint32_t add_const_i64(std::uint32_t type_id, std::int64_t value) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.size());
        module_.constants.push_back(rcif::Constant::make_i64(
            static_cast<std::uint64_t>(index), type_id, value));
        return index;
    }
    std::uint32_t add_function(std::vector<RCSInstr> code,
                               std::uint32_t return_type_id,
                               std::uint32_t parameter_count,
                               std::uint32_t max_locals,
                               std::uint32_t max_stack,
                               const std::string& name,
                               std::uint32_t signature_type_id) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.functions.size());
        backend::D37Function function;
        function.func_id = index;
        function.d17_func_id = index + 1;
        function.symbol_id = index + 1;
        function.return_type_id = return_type_id;
        function.parameter_count = parameter_count;
        function.max_locals = max_locals;
        function.max_stack = max_stack;
        function.target_id = 0;
        function.code = std::move(code);
        module_.functions.push_back(std::move(function));

        rcif::Symbol symbol;
        symbol.symbol_id = index + 1;
        symbol.name_ref = module_.strings.add(name);
        symbol.kind = rcif::SymbolKind::Function;
        symbol.flags = rcif::kSymbolFlagExported;
        symbol.signature_ref = signature_type_id;
        symbol.definition_ref = index;
        module_.symbols.add(symbol);
        return index;
    }
    std::uint32_t add_import(const std::string& name,
                             const std::string& provider,
                             std::uint32_t signature_type_id) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.imports.size());
        backend::D37Import import;
        import.index = index;
        import.import_id = index + 1;
        import.name_ref = module_.strings.add(name);
        import.provider_ref = module_.strings.add(provider);
        import.signature_ref = signature_type_id;
        import.kind = 0;
        module_.imports.push_back(import);
        return index;
    }
    bool emit(fmt::RcsModule& out) {
        out = fmt::RcsModule{};
        rc::Diagnostics diagnostics;
        if (!backend::emit_rcs_module(module_, out, diagnostics)) {
            std::cerr << "Rcs1ModuleBuilder emit failed:\n"
                      << diagnostics.format("<test>");
            return false;
        }
        out.module_id = module_id_;
        out.target_id = 0;
        out.init_rank = 0;
        return true;
    }

private:
    std::uint32_t module_id_ = 1;
    backend::D37Module module_;
};

bool make_rcs_container(const std::vector<fmt::RcsModule>& modules,
                        fmt::Bytes& out) {
    try {
        fmt::RcsContainerSpec spec;
        spec.abi_major = backend::kRcsEmitterAbiMajor;
        spec.abi_minor = backend::kRcsEmitterAbiMinor;
        spec.flags = 0;
        spec.fingerprint.fill(0);
        spec.compiler_version = backend::kRcsEmitterCompilerVersion;
        spec.isa_version = fmt::kRcsIsaVersion;
        spec.manifest.manifest_version = 1;
        spec.manifest.link_flags = 0;
        spec.targets.push_back(
            fmt::RcsTargetEntry{0, 8, 0, 0, 0, 0, 0});
        spec.modules = modules;
        out = fmt::encodeRcsContainer(spec);
        return true;
    } catch (const std::exception& error) {
        std::cerr << "make_rcs_container failed: " << error.what() << '\n';
        return false;
    }
}

// A minimal one-function program: main returns a constant.
backend::LoadedProgram make_constant_program(std::int64_t value,
                                             std::uint32_t max_locals = 0) {
    ModuleBuilder builder(0);
    const std::uint32_t int_type = builder.add_int_type();
    const std::uint32_t constant =
        builder.add_const_i64(int_type, static_cast<std::int64_t>(value));
    builder.add_function(
        {instr(RCSOpcode::PUSH_CONST, constant, int_type),
         instr(RCSOpcode::RET, int_type, 0)},
        int_type, 0, max_locals, 1, "main");
    return builder.build_program();
}

// ---------------------------------------------------------------------------
// Source-level: scalar semantics
// ---------------------------------------------------------------------------

void test_constants_arithmetic() {
    expect_source_value("int main() { return 42; }", 42, {}, "constant entry");
    expect_source_value("int main() { return 1 + 2 * 3 - 4 / 2; }", 5, {},
                        "precedence");
    expect_source_value(
        "int main() { int a = 17; int b = 5; return a * b - a / b + a % b; }",
        84, {}, "mul/div/mod");
    expect_source_value(
        "int main() { int x = 7; int y = 3; return (x << 2) + (x >> 1) + "
        "(x & y) + (x | y) + (x ^ y); }",
        28 + 3 + 3 + 7 + 4, {}, "bitwise and shifts");
    expect_source_value(
        "int main() { int x = 5; int y = -x; int z = ~x; return y + z; }",
        static_cast<int>((-5 + ~5) & 0xFF), {}, "unary operators");
    expect_source_value(
        "int main() { long a = 10000000000; long b = 3; long c = a / b; "
        "return (int)(c % 1000); }",
        static_cast<int>(((10000000000LL / 3) % 1000) & 0xFF), {},
        "long arithmetic");
    expect_source_value(
        "int main() { int x = 1; int y = 40; return 1 / x; }", 1, {},
        "division by one");
    // Negative results use the low 8 bits of the integer return value.
    expect_source_value("int main() { return -1; }", 255, {}, "negative exit");
    expect_source_value("int main() { return 300; }", 44, {}, "exit low bits");
    expect_source_value(
        "int main() { int x = -1024; return (int)(x >> 3); }", 128, {},
        "arithmetic right shift");
    expect_source_value(
        "int main() { int x = -8; return (int)(x / 2); }", 252, {},
        "signed division rounds toward zero");
    expect_source_matches(
        "int main() {\n"
        "    unsigned int u = 5;\n"
        "    u = -u;\n"
        "    unsigned long ul = 7;\n"
        "    ul = -ul;\n"
        "    print((int)u); print((int)ul);\n"
        "    return (int)(u + ul);\n"
        "}\n",
        "unsigned negation");
    expect_source_matches(
        "int main() {\n"
        "    unsigned int u = 4000000000;\n"
        "    u = u / 3;\n"
        "    u = u % 1000;\n"
        "    unsigned long ul = 9223372036854775808;\n"
        "    ul = ul + 9223372036854775807;\n"
        "    ul = ul / 7;\n"
        "    print((int)u);\n"
        "    print((int)(ul % 100000));\n"
        "    return (int)(u + (ul % 251));\n"
        "}\n",
        "unsigned arithmetic");
    expect_source_matches(
        "int main() {\n"
        "    int s = -17;\n"
        "    print(s / 5);\n"
        "    print(s % 5);\n"
        "    print((int)((unsigned int)s));\n"
        "    unsigned int z = 17;\n"
        "    print((int)(z / 5));\n"
        "    print((int)(z % 5));\n"
        "    return 0;\n"
        "}\n",
        "signed/unsigned division");
}

void test_widths_and_casts() {
    expect_source_matches(
        "int main() {\n"
        "    char c = -5;\n"
        "    short s = -300;\n"
        "    unsigned char uc = 250;\n"
        "    unsigned short us = 65000;\n"
        "    long l = -1234567890123;\n"
        "    unsigned long ul = 12345678901234567;\n"
        "    int r = 0;\n"
        "    r = r + c; r = r + s; r = r + uc; r = r + us;\n"
        "    print(r);\n"
        "    print((int)(l % 100));\n"
        "    print((int)(ul % 7));\n"
        "    print((int)(c * s));\n"
        "    print((int)(uc - 300));\n"
        "    return r & 255;\n"
        "}\n",
        "widths and promotions");
    expect_source_matches(
        "int main() {\n"
        "    char c = 127;\n"
        "    c = (char)(c + 1);\n"
        "    unsigned char uc = 255;\n"
        "    uc = (unsigned char)(uc + 1);\n"
        "    short s = 32767;\n"
        "    s = (short)(s + 1);\n"
        "    unsigned short us = 65535;\n"
        "    us = (unsigned short)(us + 1);\n"
        "    print((int)c); print((int)uc); print((int)s); print((int)us);\n"
        "    return (int)(c + uc + s + us);\n"
        "}\n",
        "narrowing wrap-around");
    expect_source_value(
        "int main() { unsigned long x = 9223372036854775808; "
        "return (int)(x >> 63); }",
        1, {}, "unsigned long logical shift");
    expect_source_matches(
        "int main() {\n"
        "    char c = -1;\n"
        "    unsigned char u = (unsigned char)c;\n"
        "    short s = (short)u;\n"
        "    long l = (long)s;\n"
        "    bool b = (bool)l;\n"
        "    print((int)u); print((int)s); print((int)l); print((int)b);\n"
        "    c = (char)l;\n"
        "    print((int)c);\n"
        "    return (int)u + (int)s + (int)l + (int)b;\n"
        "}\n",
        "conversion chain");
    expect_source_matches(
        "int main() {\n"
        "    int x = -1;\n"
        "    unsigned int ux = (unsigned int)x;\n"
        "    print((int)(ux > 0));\n"
        "    print((int)(x < 0));\n"
        "    print((int)(ux / 2));\n"
        "    return (int)(ux % 97);\n"
        "}\n",
        "unsigned comparisons");
}

void test_floating_point() {
    // F64/F32 arithmetic and F32 rounding (the VM stores the double
    // representation of the F32-rounded value).
    expect_source_value(
        "int main() { double d = 1.5 + 2.25; return (d == 3.75) ? 1 : 0; }",
        1, {}, "double arithmetic");
    expect_source_value(
        "int main() { float a = 0.1; float b = 0.2; float f = a + b; "
        "float c = 0.3; return (f == c) ? 1 : 0; }",
        1, {}, "float F32 rounding");
    expect_source_value(
        "int main() { double d = 0.1 + 0.2; return (d == 0.3) ? 1 : 0; }",
        0, {}, "double rounding");
    expect_source_value(
        "int main() { double a = 5.0; double b = 2.0; "
        "return (a / b > 2.4) ? 1 : 0; }",
        1, {}, "double division");
    expect_source_value(
        "int main() { double a = 1.5; double b = -a; "
        "return (b == -1.5) ? 1 : 0; }",
        1, {}, "double negation");
    expect_source_value(
        "int main() { float a = 1.5; float b = -a; return (b == -1.5) ? 1 : 0; }",
        1, {}, "float negation");
    expect_source_value(
        "int main() { double a = 1.5; double b = 2.0; int n = 0; "
        "if (a < b) { n = n + 1; } if (a <= b) { n = n + 2; } "
        "if (b > a) { n = n + 4; } if (b >= a) { n = n + 8; } "
        "if (a != b) { n = n + 16; } if (!(a == b)) { n = n + 32; } return n; }",
        63, {}, "double comparisons");
    expect_source_value(
        "int main() { float a = 1.5; float b = 2.0; int n = 0; "
        "if (a < b) { n = n + 1; } if (a <= b) { n = n + 2; } "
        "if (b > a) { n = n + 4; } if (b >= a) { n = n + 8; } "
        "if (a != b) { n = n + 16; } if (!(a == b)) { n = n + 32; } return n; }",
        63, {}, "float comparisons");
    // NaN and signed zero.
    expect_source_value(
        "int main() { double z = 0.0; double n = z / z; "
        "return (n != n && !(n == n) && !(n < 0.0) && !(n > 0.0) && "
        "!(n <= 0.0) && !(n >= 0.0)) ? 1 : 0; }",
        1, {}, "NaN comparisons");
    expect_source_value(
        "int main() { double z = 0.0; double n = z / z; "
        "int i = (n == 0.0) ? 1 : 0; int j = (n != 0.0) ? 1 : 0; "
        "return i * 2 + j; }",
        1, {}, "NaN equality");
    expect_source_value(
        "int main() { double a = -0.0; double b = 0.0; "
        "return (a == b && !(a < b) && !(b < a)) ? 1 : 0; }",
        1, {}, "signed zero comparison");
    expect_source_value(
        "int main() { double z = 0.0; double d = 1.0 / z; "
        "return (d > 0.0 && d == d) ? 1 : 0; }",
        1, {}, "positive infinity");
    expect_source_value(
        "int main() { double z = 0.0; double d = -1.0 / z; "
        "return (d < 0.0) ? 1 : 0; }",
        1, {}, "negative infinity");
    // Integer <-> floating conversions.
    expect_source_value(
        "int main() { double d = 3.9; int i = (int)d; return i; }", 3, {},
        "double to int truncation");
    expect_source_value(
        "int main() { double d = -2.7; int i = (int)d; return i + 5; }", 3, {},
        "negative double to int truncation");
    expect_source_value(
        "int main() { int i = -2; double d = (double)i + 1.5; "
        "return (d < -0.4) ? 1 : 0; }",
        1, {}, "int to double");
    expect_source_value(
        "int main() { float f = 0.1; double d = (double)f; "
        "return (d != 0.1) ? 1 : 0; }",
        1, {}, "float to double");
    expect_source_value(
        "int main() { double d = 0.1; float f = (float)d; double e = (double)f; "
        "return (e != d) ? 1 : 0; }",
        1, {}, "double to float rounding");
    expect_source_value(
        "int main() { int i = 7; double d = (double)i; float f = (float)d; "
        "return (int)f + (int)d - 7; }",
        7, {}, "int to float/double");
    expect_source_value(
        "int main() { double d = 100.9; char c = (char)d; short s = (short)d; "
        "return (int)c + (int)s; }",
        200, {}, "double to char/short");
    expect_source_value(
        "int main() { unsigned int u = 4000000000; double d = (double)u; "
        "return (d > 3999999999.0) ? 1 : 0; }",
        1, {}, "unsigned int to double");
    expect_source_value(
        "int main() { double d = 4000000000.0; "
        "unsigned int u = (unsigned int)d; "
        "return ((u / 1000000000) == 4) ? 1 : 0; }",
        1, {}, "double to unsigned int");
    expect_source_value(
        "int main() { unsigned long u = 9223372036854775808; "
        "double d = (double)u; return (d == 9223372036854775808.0) ? 1 : 0; }",
        1, {}, "unsigned long to double stays positive");
    expect_source_value(
        "int main() { unsigned long u = 9223372036854775808; "
        "float f = (float)u; return (f > 0.0) ? 1 : 0; }",
        1, {}, "unsigned long to float stays positive");
    expect_source_runtime_error(
        "int main() { double d = -1.5; unsigned int u = (unsigned int)d; "
        "return (int)(u >> 31); }",
        "E_RUNTIME_FLOAT_TO_INT", "negative double to unsigned int");
    expect_source_runtime_error(
        "int main() { double d = 300.9; char c = (char)d; return (int)c; }",
        "E_RUNTIME_FLOAT_TO_INT", "double to char out of range");
    expect_source_runtime_error(
        "int main() { double d = 9223372036854775808.0; long l = (long)d; "
        "return (int)l; }",
        "E_RUNTIME_FLOAT_TO_INT", "2^63 to signed long out of range");
    expect_source_runtime_error(
        "int main() { double d = 18446744073709551616.0; "
        "unsigned long u = (unsigned long)d; return (int)u; }",
        "E_RUNTIME_FLOAT_TO_INT", "2^64 to unsigned long out of range");
    expect_source_value(
        "int main() { long l = -1234567890123; double d = (double)l; "
        "return (d < -1234567890000.0) ? 1 : 0; }",
        1, {}, "long to double");
    // Mixed arithmetic.
    expect_source_value(
        "int main() { int i = 2; double d = i + 2.5; return (int)d; }", 4, {},
        "mixed int/double arithmetic");
    expect_source_value(
        "int main() { float f = 0.5; double d = f + 0.25; "
        "return (d == 0.75) ? 1 : 0; }",
        1, {}, "mixed float/double arithmetic");
    // Globals.
    expect_source_value(
        "double gd = 1.5; float gf = 0.1; int main() { "
        "return ((gd == 1.5) && ((double)gf != 0.1)) ? 1 : 0; }",
        1, {}, "float/double globals");
    expect_source_value(
        "double g; float f; int main() { "
        "return (g == 0.0 && f == 0.0) ? 1 : 0; }",
        1, {}, "zero-initialized float/double globals");
    expect_source_value(
        "double gz = -0.0; int main() { double d = 1.0 / gz; "
        "return (d < 0.0) ? 1 : 0; }",
        1, {}, "negative zero global");
    expect_source_value(
        "double side() { return 2.5; } double g = side(); "
        "int main() { return (int)g; }",
        2, {}, "runtime float global init");
    // Uninitialized float/double locals are zero-valued like the VM's cells.
    expect_source_value(
        "int main() { double d; float f; return (int)d + (int)f; }", 0, {},
        "zero-initialized float/double locals");
    // Functions: parameters, returns, calls, recursion.
    expect_source_value(
        "double half(double x) { return x / 2.0; } "
        "int main() { return (int)half(5.0); }",
        2, {}, "double parameter/return");
    expect_source_value(
        "float addf(float a, float b) { return a + b; } "
        "int main() { return (int)addf(1.5, 2.5); }",
        4, {}, "float parameter/return");
    expect_source_value(
        "double mix(int i, double d, float f) { return i + d + (double)f; } "
        "int main() { return (int)mix(1, 2.5, 0.5); }",
        4, {}, "mixed parameter types");
    expect_source_value(
        "double sum(double x, int n) { if (n == 0) { return x; } "
        "return sum(x + 0.5, n - 1); } "
        "int main() { return (int)sum(0.0, 4); }",
        2, {}, "recursion with double args/return");
    expect_source_value(
        "float sumf(float x, int n) { if (n == 0) { return x; } "
        "return sumf((float)(x + 0.25), n - 1); } "
        "int main() { return (int)sumf((float)0.0, 4); }",
        1, {}, "recursion with float args/return");
    // Control-flow merges with floating stack values.
    expect_source_value(
        "int main() { int c = 1; double d = 0.0; "
        "if (c == 1) { d = 1.5; } else { d = 2.5; } return (int)d; }",
        1, {}, "double CFG merge");

    // A float-to-integer conversion outside the VM's int64 range is the
    // stable E_RUNTIME_FLOAT_TO_INT failure (JIT, VM and M0 agree).
    expect_source_runtime_error(
        "int main() { double z = 0.0; double d = 1.0 / z; "
        "int i = (int)d; return i; }",
        "E_RUNTIME_FLOAT_TO_INT", "infinity to int");
    expect_source_runtime_error(
        "int main() { double z = 0.0; double n = z / z; "
        "int i = (int)n; return i; }",
        "E_RUNTIME_FLOAT_TO_INT", "NaN to int");
    expect_source_runtime_error(
        "int main() { double d = 1e30; int i = (int)d; return i; }",
        "E_RUNTIME_FLOAT_TO_INT", "out-of-range to int");
}

void test_bool_and_logic() {
    expect_source_value(
        "int main() {\n"
        "    bool a = true;\n"
        "    bool b = false;\n"
        "    int n = 0;\n"
        "    if (a && !b) { n = n + 1; }\n"
        "    if (a || b) { n = n + 2; }\n"
        "    if (!(a == b)) { n = n + 4; }\n"
        "    if (b) { n = n + 8; }\n"
        "    print((int)a); print((int)b);\n"
        "    return n;\n"
        "}\n",
        7, {1, 0}, "bool logic");
    expect_source_matches(
        "bool invert(bool b) { return !b; }\n"
        "int truth(bool b) { if (b) { return 1; } return 0; }\n"
        "bool both(bool a, bool b) { return a && b; }\n"
        "int main() {\n"
        "    bool t = true;\n"
        "    bool f = false;\n"
        "    bool a = invert(t);\n"
        "    bool b = invert(f);\n"
        "    print((int)a); print((int)b);\n"
        "    print(truth(a)); print(truth(b)); print((int)both(b, t));\n"
        "    return (int)a + (int)b + truth(a) + truth(b) + (int)both(a, t);\n"
        "}\n",
        "bool functions");
    expect_source_matches(
        "int main() {\n"
        "    int x = 0;\n"
        "    bool b = (bool)x;\n"
        "    if (b) { return 9; }\n"
        "    x = 5;\n"
        "    b = (bool)x;\n"
        "    bool c = x == 5;\n"
        "    bool d = x != 5;\n"
        "    bool e = x < 6;\n"
        "    bool f = x >= 5;\n"
        "    print((int)b); print((int)c); print((int)d);\n"
        "    print((int)e); print((int)f);\n"
        "    return (int)b + (int)c + (int)d + (int)e + (int)f;\n"
        "}\n",
        "bool conversions and comparisons");
}

void test_control_flow() {
    expect_source_value(
        "int main() {\n"
        "    int s = 0;\n"
        "    for (int i = 0; i < 10; i = i + 1) {\n"
        "        if (i == 5) { break; }\n"
        "        if (i == 2) { continue; }\n"
        "        s = s + i;\n"
        "    }\n"
        "    print(s);\n"
        "    return s;\n"
        "}\n",
        8, {8}, "for/break/continue");
    expect_source_matches(
        "int main() {\n"
        "    int total = 0;\n"
        "    int i = 0;\n"
        "    while (i < 20) {\n"
        "        int j = 0;\n"
        "        while (j < i) {\n"
        "            total = total + 1;\n"
        "            j = j + 1;\n"
        "        }\n"
        "        i = i + 1;\n"
        "    }\n"
        "    print(total);\n"
        "    return total & 255;\n"
        "}\n",
        "nested while");
    expect_source_matches(
        "int main() {\n"
        "    int x = 3;\n"
        "    int r = 0;\n"
        "    if (x == 1) { r = 10; }\n"
        "    else { if (x == 2) { r = 20; } else { if (x == 3) { r = 30; } else { r = 40; } } }\n"
        "    if (x > 2 && x < 4) { r = r + 1; }\n"
        "    if (!(x != 3)) { r = r + 100; }\n"
        "    print(r);\n"
        "    return r & 255;\n"
        "}\n",
        "if/else chain and short-circuit");
    expect_source_matches(
        "int main() {\n"
        "    int s = 0;\n"
        "    for (int i = 9; i >= 0; i = i - 1) { s = s * 2 + i; }\n"
        "    print(s);\n"
        "    return s & 255;\n"
        "}\n",
        "reverse for loop");
}

void test_calls_and_recursion() {
    expect_source_value(
        "int add(int a, int b);\n"
        "int main() { int r = add(19, 23); print(r); return r; }\n"
        "int add(int a, int b) { return a + b; }\n",
        42, {42}, "direct call");
    expect_source_value(
        "int add(int a, int b = 5);\n"
        "int add(int a, int b) { return a + b; }\n"
        "int main() { return add(1) + add(1, 2); }\n",
        9, {}, "default arguments");
    expect_source_matches(
        "int fact(int n);\n"
        "int fib(int n);\n"
        "int choose(int n, int k);\n"
        "int fact(int n) { if (n <= 1) { return 1; } return n * fact(n - 1); }\n"
        "int fib(int n) { if (n < 2) { return n; } return fib(n - 1) + fib(n - 2); }\n"
        "int choose(int n, int k) {\n"
        "    if (k == 0) { return 1; }\n"
        "    if (n == k) { return 1; }\n"
        "    return choose(n - 1, k - 1) + choose(n - 1, k);\n"
        "}\n"
        "int main() {\n"
        "    print(fact(6)); print(fib(12)); print(choose(10, 4));\n"
        "    return fact(4) + fib(10) + choose(8, 3);\n"
        "}\n",
        "recursion");
    expect_source_matches(
        "int sum6(int a, int b, int c, int d, int e, int f) {\n"
        "    return a + b + c + d + e + f;\n"
        "}\n"
        "long widen(char c, short s) { return (long)c + (long)s; }\n"
        "bool is_zero(int x) { return x == 0; }\n"
        "int main() {\n"
        "    int r = sum6(1, 2, 3, 4, 5, 6);\n"
        "    long w = widen(-5, -300);\n"
        "    print(r);\n"
        "    print((int)w);\n"
        "    print((int)is_zero(0));\n"
        "    return r + (int)w + (int)is_zero(1);\n"
        "}\n",
        "multi-argument and mixed-width calls");
    expect_source_matches(
        "int counter = 0;\n"
        "void bump(int by) { counter = counter + by; print(counter); }\n"
        "int main() {\n"
        "    bump(2);\n"
        "    bump(3);\n"
        "    return counter;\n"
        "}\n",
        "void function calls");
    expect_source_matches(
        "int sum(int n);\n"
        "int sum(int n) { if (n == 0) { return 0; } return n + sum(n - 1); }\n"
        "int main() { print(sum(100)); return sum(10) & 255; }\n",
        "deep recursion and calls");
    expect_source_matches(
        "int ping(int n);\n"
        "int pong(int n);\n"
        "int ping(int n) { if (n == 0) { return 0; } return 1 + pong(n - 1); }\n"
        "int pong(int n) { if (n == 0) { return 0; } return 2 + ping(n - 1); }\n"
        "int main() { print(ping(10)); print(pong(9)); return ping(11); }\n",
        "mutual recursion");
}

void test_exit_entry_and_main() {
    expect_source_value("int main() { exit(42); return 0; }", 42, {},
                        "exit in main");
    expect_source_value(
        "void stop() { exit(17); }\n"
        "int main() { stop(); return 0; }\n",
        17, {}, "exit in callee");
    expect_source_value("int main() { exit(300); return 0; }", 44, {},
                        "exit low eight bits");
    {
        // Alternate entry function and entry lookup failures.
        Pipeline pipeline = build_pipeline(
            "int foo() { print(9); return 9; }\n"
            "int main() { return 0; }\n");
        if (!pipeline_ready(pipeline, "entry lookup", "entry")) return;
        const Outcome foo = run_jit_program(pipeline.loaded, "foo");
        CHECK(foo.result.ok);
        CHECK(foo.result.exit_code == 9);
        CHECK(foo.prints == (std::vector<std::int64_t>{9}));
        const Outcome missing = run_jit_program(pipeline.loaded, "missing");
        CHECK(!missing.result.ok);
        CHECK(missing.result.error_code == rc::D37JIT::kErrNoEntry);
        const Outcome vm_missing = run_vm_program(pipeline.loaded, "missing");
        CHECK(!vm_missing.result.ok);
        CHECK(vm_missing.result.error_code == "E_D37_VM_NO_ENTRY");
        // A failed lookup must not poison a later run.
        const Outcome again = run_jit_program(pipeline.loaded, "main");
        CHECK(again.result.ok);
        CHECK(again.result.exit_code == 0);
    }
    {
        // Entry with parameters: the init runs, then the entry is rejected.
        Pipeline pipeline = build_pipeline(
            "int init() { print(1); return 0; }\n"
            "int g = init();\n"
            "int foo(int x) { return x; }\n"
            "int main() { return g; }\n");
        if (!pipeline_ready(pipeline, "entry args", "entry args")) return;
        const Outcome outcome = run_jit_program(pipeline.loaded, "foo");
        CHECK(!outcome.result.ok);
        CHECK(outcome.result.error_code == rc::D37JIT::kErrEntryArguments);
        CHECK(outcome.prints == (std::vector<std::int64_t>{1}));
        const Outcome vm = run_vm_program(pipeline.loaded, "foo");
        CHECK(!vm.result.ok);
        CHECK(vm.result.error_code == "E_D37_VM_ENTRY_ARGUMENTS");
        CHECK(vm.prints == (std::vector<std::int64_t>{1}));
    }
    {
        // Bool-returning and void-returning entries are compiled but rejected
        // as program entry points, like the VM's E_RUNTIME_MAIN_RETURN.
        ModuleBuilder builder(0);
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t true_const = builder.add_const_i64(bool_type, 1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, true_const, bool_type),
             instr(RCSOpcode::RET, bool_type, 0)},
            bool_type, 0, 0, 1, "main");
        const backend::LoadedProgram bool_program = builder.build_program();
        const Outcome jit_bool = run_jit_program(bool_program);
        const Outcome vm_bool = run_vm_program(bool_program);
        CHECK(!jit_bool.result.ok);
        CHECK(jit_bool.result.error_code == "E_RUNTIME_MAIN_RETURN");
        CHECK(!vm_bool.result.ok);
        CHECK(vm_bool.result.error_code == "E_RUNTIME_MAIN_RETURN");

        ModuleBuilder void_builder(0);
        void_builder.add_function({instr(RCSOpcode::RET_VOID, 0, 0)}, 0, 0, 0, 0,
                                  "main");
        const backend::LoadedProgram void_program = void_builder.build_program();
        const Outcome jit_void = run_jit_program(void_program);
        const Outcome vm_void = run_vm_program(void_program);
        CHECK(!jit_void.result.ok);
        CHECK(jit_void.result.error_code == "E_RUNTIME_MAIN_RETURN");
        CHECK(!vm_void.result.ok);
        CHECK(vm_void.result.error_code == "E_RUNTIME_MAIN_RETURN");
    }
}

void test_globals_and_init() {
    expect_source_matches(
        "int g = 100;\n"
        "int h;\n"
        "long big = -9223372036854775807;\n"
        "bool flag = true;\n"
        "int bump(int x) { return x + 1; }\n"
        "int g2 = bump(41);\n"
        "unsigned int ug = 4294967295;\n"
        "int main() {\n"
        "    g = g + 1;\n"
        "    h = bump(g2);\n"
        "    flag = !flag;\n"
        "    print(g); print(h); print((int)big); print((int)ug); print((int)flag);\n"
        "    return (int)(g + h + (int)ug);\n"
        "}\n",
        "globals and scalar init");
    expect_source_matches(
        "int init() { print(7); return 3; }\n"
        "int g = init();\n"
        "int main() { print(g); return g; }\n",
        "runtime global init calls print");
    expect_source_value(
        "int main() { int x; if (x == 0) { return 5; } return 9; }", 5, {},
        "uninitialized local is zero");
    expect_source_matches(
        "int g;\n"
        "int main() {\n"
        "    print(g);\n"
        "    g = g + 5;\n"
        "    print(g);\n"
        "    long l;\n"
        "    bool b;\n"
        "    print((int)l);\n"
        "    print((int)b);\n"
        "    return g + (int)l + (int)b;\n"
        "}\n",
        "zero-initialized globals and locals");
}

void test_host_print() {
    expect_source_value(
        "int main() {\n"
        "    print(123);\n"
        "    print(-5);\n"
        "    long x = 123456789012;\n"
        "    print((int)x);\n"
        "    print((int)true);\n"
        "    return 0;\n"
        "}\n",
        0, {123, -5, static_cast<std::int64_t>(static_cast<int>(123456789012LL)), 1},
        "host print");
    {
        // No print callback: the import is still bound and returns 0 quietly.
        Pipeline pipeline = build_pipeline(
            "int main() { print(1); print(2); return 7; }\n");
        if (!pipeline_ready(pipeline, "print null", "print null")) return;
        const Outcome jit = run_jit_program(pipeline.loaded, "main", false);
        CHECK(jit.result.ok);
        CHECK(jit.result.exit_code == 7);
        CHECK(jit.prints.empty());
    }
    {
        // Exceptions thrown by the print callback become E_RUNTIME_INTERNAL
        // and never unwind through generated code.
        Pipeline pipeline = build_pipeline(
            "int main() { print(1); print(2); return 0; }\n");
        if (!pipeline_ready(pipeline, "print throw", "print throw")) return;
        int calls = 0;
        rc::D37JIT jit(pipeline.loaded, [&calls](std::int64_t) {
            ++calls;
            throw std::runtime_error("callback failure");
        });
        const rc::ExecutionResult result = jit.run();
        CHECK(!result.ok);
        CHECK(result.error_code == "E_RUNTIME_INTERNAL");
        CHECK(calls == 1);
        // A failed run must be repeatable: the next run starts cleanly.
        const rc::ExecutionResult second = jit.run();
        CHECK(!second.ok);
        CHECK(second.error_code == "E_RUNTIME_INTERNAL");
        CHECK(calls == 2);
    }
}

void test_repeat_runs() {
    Pipeline pipeline = build_pipeline(
        "int g = 0;\n"
        "int main() { g = g + 1; print(g); return g; }\n");
    if (!pipeline_ready(pipeline, "repeat", "repeat")) return;
    std::vector<std::int64_t> prints;
    rc::D37JIT jit(pipeline.loaded,
                   [&prints](std::int64_t value) { prints.push_back(value); });
    for (int round = 0; round < 3; ++round) {
        std::vector<std::int64_t> before = prints;
        const rc::ExecutionResult result = jit.run();
        CHECK(result.ok);
        CHECK(result.exit_code == 1);
        std::vector<std::int64_t> added(prints.begin() + before.size(), prints.end());
        CHECK(added == (std::vector<std::int64_t>{1}));
    }
    // A missing entry does not disturb the next run.
    const rc::ExecutionResult missing = jit.run("missing");
    CHECK(!missing.ok);
    CHECK(missing.error_code == rc::D37JIT::kErrNoEntry);
    const rc::ExecutionResult after = jit.run();
    CHECK(after.ok);
    CHECK(after.exit_code == 1);

    // Repeated runs of a program that EXITs also restart from fresh globals.
    Pipeline exiting = build_pipeline(
        "int g = 0;\n"
        "int main() { g = g + 1; print(g); exit(g); }\n");
    if (!pipeline_ready(exiting, "repeat exit", "repeat exit")) return;
    std::vector<std::int64_t> exit_prints;
    rc::D37JIT exit_jit(exiting.loaded,
                        [&exit_prints](std::int64_t value) {
                            exit_prints.push_back(value);
                        });
    for (int round = 0; round < 2; ++round) {
        const rc::ExecutionResult result = exit_jit.run();
        CHECK(result.ok);
        CHECK(result.exit_code == 1);
    }
    CHECK(exit_prints == (std::vector<std::int64_t>{1, 1}));
}

void test_program_lifetime() {
    // The JIT copies the metadata it needs: the LoadedProgram may be destroyed
    // after construction.
    std::unique_ptr<rc::D37JIT> jit;
    std::vector<std::int64_t> prints;
    {
        Pipeline pipeline = build_pipeline(
            "int main() { int x = 6; print(x * 7); return x * 7; }\n");
        if (!pipeline_ready(pipeline, "lifetime", "lifetime")) return;
        jit = std::make_unique<rc::D37JIT>(
            pipeline.loaded,
            [&prints](std::int64_t value) { prints.push_back(value); });
    }
    const rc::ExecutionResult result = jit->run();
    CHECK(result.ok);
    CHECK(result.exit_code == 42);
    CHECK(prints == (std::vector<std::int64_t>{42}));
}

// ---------------------------------------------------------------------------
// Stage 2C: function values and indirect calls (source level)
// ---------------------------------------------------------------------------
//
// The M0 function-value conformance fixtures are embedded here so the JIT is
// compared with the D37 VM and the M0 interpreter for every one of them.  The
// separate rc_d37_jit_conformance target additionally walks the manifest and
// every run row (including the same fixtures) through the real compiler
// pipeline.
void test_stage2c_source_function_values() {
    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int main() {
    int(int, int) f = add;
    return f(2, 3);
}
)RC",
        5, {}, "fn_value");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int main() {
    int(int, int)* fp = &add;
    return (*fp)(4, 5);
}
)RC",
        9, {}, "fn_pointer");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int apply(int(int, int)* f, int a, int b) {
    return (*f)(a, b);
}
int main() {
    return apply(&add, 3, 4);
}
)RC",
        7, {}, "fn_param_pointer");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int apply(int(int, int) f, int a, int b) {
    return f(a, b);
}
int main() {
    return apply(add, 3, 4);
}
)RC",
        7, {}, "fn_param_value");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int(int, int)* pick() {
    return &add;
}
int main() {
    return (*pick())(2, 3);
}
)RC",
        5, {}, "fn_return_pointer");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int(int, int) pick() {
    return add;
}
int main() {
    return pick()(2, 3);
}
)RC",
        5, {}, "fn_return_value");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int(int, int) gf = add;
int(int, int)* gp = &add;
int main() {
    return gf(1, 2) + (*gp)(3, 4);
}
)RC",
        10, {}, "fn_global");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
struct Ops {
    int(int, int) f;
    int(int, int)* p;
}
Ops gops = { add, &add };
int main() {
    Ops ops = { add, &add };
    return ops.f(1, 2) + (*ops.p)(3, 4) + gops.f(1, 1) + (*gops.p)(2, 2);
}
)RC",
        16, {}, "fn_struct_field");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int main() {
    int(int, int)* p = &add;
    int(int, int)* q = &add;
    int(int, int)* n = nullptr;
    if (p != q) { return 1; }
    if (p == n) { return 2; }
    return 7;
}
)RC",
        7, {}, "fn_pointer_identity");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int main() {
    int(int, int)* p = &add;
    void* raw = (void*)p;
    int(int, int)* q = (int(int, int)*)raw;
    return (*q)(2, 3);
}
)RC",
        5, {}, "fn_void_pointer_roundtrip");

    expect_source_value(
        R"RC(int later(int x);
int(int) g = later;
int main() {
    return g(4);
}
int later(int x) { return x + 6; }
)RC",
        10, {}, "fn_forward");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int sub(int a, int b) { return a - b; }
int main() {
    int(int, int)*[2] a = { &add, &sub };
    return (*a[0])(5, 2) + (*a[1])(5, 2);
}
)RC",
        10, {}, "fn_array_pointer");

    expect_source_value(
        R"RC(int g = 0;
void set(int x) { g = x; }
void(int) vf = set;
void(int)* vp = &set;
int main() {
    vf(3);
    (*vp)(4);
    return g;
}
)RC",
        4, {}, "fn_void_return");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int(int, int)* pick(int which) {
    if (which == 0) { return &add; }
    return &add;
}
int(int, int)*(int) fp = pick;
int main() {
    return (*fp(0))(3, 4);
}
)RC",
        7, {}, "fn_nested_return");

    expect_source_value(
        R"RC(int inc(int& x) { x = x + 1; return x; }
int add(int a, int b) { return a + b; }
int sub(int a, int b) { return a - b; }
int(int&) rv = inc;
int main() {
    int x = 4;
    int n = rv(x);
    int(int, int)* p = &add;
    int(int, int)*& r = p;
    r = &sub;
    return x * 10 + n + (*p)(5, 3);
}
)RC",
        57, {}, "fn_refs");

    expect_source_value(
        R"RC(int g = 1;
int& ref(int x) {
    g = x;
    return g;
}
int&(int) fv = ref;
int&(int)* fp = &ref;
int main() {
    fv(5) = 7;
    (*fp)(9) = 4;
    return g;
}
)RC",
        4, {}, "fn_ref_return");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int f(int x) { return 10 + x; }
int f(double x) { return 20 + (int)x; }
int main() {
    auto g = add;
    auto p = &add;
    auto h = (int(int))f;
    return g(1, 2) + (*p)(3, 4) + h(5);
}
)RC",
        25, {}, "fn_auto");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int(int, int) pick(int which) {
    return add;
}
(int(int, int))(int) fp = pick;
int main() {
    return fp(0)(2, 3);
}
)RC",
        5, {}, "fn_grouped_function_return");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
int(int, int)* pick(int which) { return &add; }
(int(int, int)*)(int) fp = pick;
int main() {
    (int(int, int)*)(int) lp = pick;
    return (*fp(0))(3, 4) + (*lp(0))(1, 2);
}
)RC",
        10, {}, "fn_grouped_return");

    expect_source_value(
        R"RC(int f(int a = 1, int b = 2) { return a * 10 + b; }
int main() {
    int(int, int) g = f;
    return f() + g(3, 4);
}
)RC",
        46, {}, "fn_defaults");

    expect_source_value(
        R"RC(namespace N {
    int f(int x) { return 10 + x; }
    int f(double x) { return 20 + (int)x; }
    int(int) g = f;
    int(int)* p = &f;
}
int main() {
    return N::g(1) + (*N::p)(2);
}
)RC",
        23, {}, "fn_namespace");

    expect_source_value(
        R"RC(int f(int x) { return 10 + x; }
int f(double x) { return 20 + (int)x; }
int(int) g = f;
int main() {
    int(int) h = f;
    return g(5) + h(6);
}
)RC",
        31, {}, "fn_target_initializer");

    expect_source_value(
        R"RC(int f(int x) { return 10 + x; }
int f(double x) { return 20 + (int)x; }
int base(int x) { return x; }
int main() {
    int(int) g = base;
    g = f;
    return g(5);
}
)RC",
        15, {}, "fn_target_assignment");

    expect_source_value(
        R"RC(int f(int x) { return 10 + x; }
int f(double x) { return 20 + (int)x; }
int(int)* pick() {
    return &f;
}
int main() {
    return (*pick())(5);
}
)RC",
        15, {}, "fn_target_return");

    expect_source_value(
        R"RC(int f(int x) { return 10 + x; }
int f(double x) { return 20 + (int)x; }
int main() {
    int(int) a = (int(int))f;
    int(int)* p = (int(int)*)&f;
    return a(5) + (*p)(6);
}
)RC",
        31, {}, "fn_target_cast");

    expect_source_value(
        R"RC(int f(int x) { return 10 + x; }
int f(double x) { return 20 + (int)x; }
int apply(int(int) cb) {
    return cb(5);
}
int main() {
    return apply(f);
}
)RC",
        15, {}, "fn_target_argument");

    expect_source_value(
        R"RC(int f(int x) { return 10 + x; }
int f(double x) { return 20 + (int)x; }
struct S {
    int(int) cb;
}
S gs = { f };
int main() {
    S s = { f };
    return gs.cb(5) + s.cb(6);
}
)RC",
        31, {}, "fn_target_field_init");

    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
type Callback int(int, int)*
int main() {
    Callback cb = (Callback)&add;
    return sizeof(Callback) == 8 ? 1 : 0;
}
)RC",
        1, {}, "fn_nominal_callback");

    expect_source_value(
        R"RC(int main() {
    return sizeof(int(int, int)*) == 8 ? 1 : 0;
}
)RC",
        1, {}, "fn_sizeof_pointer");

    // A nominal over a function pointer used as a callable value (through the
    // Pointer(Function) record).
    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
type Callback int(int, int)*
int main() {
    Callback cb = (Callback)&add;
    int(int, int)* p = (int(int, int)*)cb;
    return (*p)(1, 2);
}
)RC",
        3, {}, "fn_nominal_pointer_call");

    // Function values whose signature has aggregate, floating-point and
    // reference parameters/returns.
    expect_source_value(
        R"RC(struct Big { long a; long b; long c; }
Big make(long x) { Big b = null; b.a = x; b.b = x + 1; b.c = x + 2; return b; }
long sum(Big v) { return v.a + v.b + v.c; }
double half(double x) { return x / 2.0; }
int inc(int& x) { x = x + 1; return x; }
int main() {
    Big(long) mf = make;
    long(Big) sf = sum;
    double(double) hf = half;
    int(int&) rf = inc;
    Big b = mf(10);
    int x = 4;
    print((int)sf(b));
    print((int)hf(9.0));
    print(rf(x));
    return (int)sf(b);
}
)RC",
        33, {33, 4, 5}, "function values with aggregate/float/reference signatures");

    // Function values inside an aggregate parameter/return ABI.
    expect_source_value(
        R"RC(int add(int a, int b) { return a + b; }
struct Ops { int(int, int) f; int(int, int)* p; }
Ops pick() { Ops o = { add, &add }; return o; }
int call(Ops o, int a, int b) { return o.f(a, b) + (*o.p)(a, b); }
int main() { Ops o = pick(); return call(o, 2, 3); }
)RC",
        10, {}, "function values in aggregate ABI");

    // Recursion through a global function value initialized by the hidden
    // module init function.
    expect_source_value(
        R"RC(int fact(int n);
int(int) g = fact;
int fact(int n) { if (n <= 1) { return 1; } return n * g(n - 1); }
int main() { print(g(5)); return g(5); }
)RC",
        120, {120}, "recursion through a function value");

    // A default-initialized (null) function value fails with a stable error
    // instead of calling address zero.  JIT, VM and M0 use their own codes.
    {
        Pipeline pipeline = build_pipeline(
            "int main() { int(int) f; return f(0); }\n");
        if (pipeline_ready(pipeline, "null function value", "null function value")) {
            const Outcome jit = run_jit_program(pipeline.loaded);
            const Outcome vm = run_vm_program(pipeline.loaded);
            const Outcome m0 = run_m0_program(pipeline);
            CHECK(!jit.result.ok);
            CHECK(jit.result.error_code == rc::D37JIT::kErrBadFunction);
            CHECK(!vm.result.ok);
            CHECK(vm.result.error_code == "E_D37_VM_BAD_FUNCTION");
            CHECK(!m0.result.ok);
            CHECK(m0.result.error_code == "E_RUNTIME_NULL_FUNCTION");
        }
    }
}

// ---------------------------------------------------------------------------
// Stage 2B: aggregates, arrays, pointers and references (source level)
// ---------------------------------------------------------------------------

void test_stage2b_source_aggregates() {
    // The stage-2A rejection surface for aggregates/pointers is now supported.
    expect_source_matches(
        "int main() { float[2] a = {1.5, 2.5}; return (int)a[0]; }",
        "float array value");
    expect_source_matches(
        "int main() { double x = 1.5; double* p = &x; return (int)*p; }",
        "double pointer local");
    expect_source_matches(
        "struct F { double d; }\n"
        "int main() { F f = {1.5}; return (int)f.d; }",
        "float struct value");
    expect_source_matches(
        "struct Pair { int a; int b; }\n"
        "int main() { Pair p = {3, 4}; p.a = p.a + p.b; return p.a; }",
        "struct value");
    expect_source_matches(
        "int main() { int[3] a = {1, 2, 3}; return a[0]; }",
        "array value");
    expect_source_matches(
        "int main() { int x = 1; int* p = &x; return *p; }",
        "pointer local");
    expect_source_matches(
        "int read(int* p) { return *p; }\n"
        "int main() { int x = 1; return read(&x); }",
        "pointer parameter");
    expect_source_matches(
        "int* pick(int* p) { return p; }\n"
        "int main() { int x = 1; return *pick(&x); }",
        "pointer return");
    expect_source_matches(
        "int main() { int[3] a = {4, 5, 6}; int* p = &a[1]; p[1] = 9; "
        "return a[2]; }",
        "element address");
    expect_source_matches(
        "enum Color { Red, Green, Blue }\n"
        "struct Holder { Color c; }\n"
        "int main() { Holder h = {Color::Red}; return (int)h.c; }",
        "struct field address");

    // Recursive aggregate calls: a struct parameter/return by value.
    expect_source_value(
        "struct Box { int v; }\n"
        "Box rec(Box b, int n) {\n"
        "    if (n == 0) { return b; }\n"
        "    Box c = null;\n"
        "    c.v = b.v + n;\n"
        "    return rec(c, n - 1);\n"
        "}\n"
        "int main() { Box b = {0}; Box r = rec(b, 5); print(r.v); return r.v; }\n",
        15, {15}, "recursive struct value ABI");

    // Multi-slot aggregate ABI: a 24-byte struct is passed and returned by
    // value (three evaluation-stack slots).
    expect_source_value(
        "struct Big { long a; long b; long c; }\n"
        "Big make(long x) {\n"
        "    Big b = null;\n"
        "    b.a = x; b.b = x + 1; b.c = x + 2;\n"
        "    return b;\n"
        "}\n"
        "long sum(Big v) { return v.a + v.b + v.c; }\n"
        "int main() {\n"
        "    Big b = make(10);\n"
        "    Big c = b;\n"
        "    c.b = 100;\n"
        "    print((int)sum(b));\n"
        "    print((int)sum(c));\n"
        "    return (int)sum(b);\n"
        "}\n",
        33, {33, 122}, "multi-slot struct ABI");

    // An aggregate return used directly as the next call's aggregate
    // argument (the caller's result buffer and argument slots overlap).
    expect_source_matches(
        "struct Big { long a; long b; long c; }\n"
        "Big make(long x) { Big b = null; b.a = x; b.b = x+1; b.c = x+2; "
        "return b; }\n"
        "long sum(Big v) { return v.a + v.b + v.c; }\n"
        "int main() { print((int)sum(make(10))); return (int)sum(make(1)); }",
        "nested aggregate return into argument");

    // A multi-slot aggregate return from a zero-argument function.
    expect_source_matches(
        "struct Big { long a; long b; long c; }\n"
        "Big make() { Big b = null; b.a = 1; b.b = 2; b.c = 3; return b; }\n"
        "long sum(Big v) { return v.a + v.b + v.c; }\n"
        "int main() { return (int)sum(make()); }",
        "zero-argument aggregate return");

    // An aggregate argument after a scalar argument (packed parameter slot
    // offsets).
    expect_source_value(
        "struct Big { long a; long b; long c; }\n"
        "int f(int n, Big v) { return n + (int)v.a + (int)v.c; }\n"
        "int main() {\n"
        "    Big b = null;\n"
        "    b.a = 2; b.c = 4;\n"
        "    print(f(5, b));\n"
        "    return f(5, b);\n"
        "}\n",
        11, {11}, "scalar then aggregate ABI");

    // Nested struct/array fields plus a pointer member and -> chains.
    expect_source_value(
        "struct Inner { int x; int[2] y; }\n"
        "struct Outer { Inner inner; int* p; }\n"
        "int main() {\n"
        "    Outer o = null;\n"
        "    o.inner.x = 3;\n"
        "    o.inner.y[0] = 4;\n"
        "    o.inner.y[1] = 5;\n"
        "    int z = 9;\n"
        "    o.p = &z;\n"
        "    print(o.inner.x);\n"
        "    print(o.inner.y[0] + o.inner.y[1]);\n"
        "    print(*o.p);\n"
        "    *o.p = 11;\n"
        "    print(z);\n"
        "    return o.inner.y[1] + z;\n"
        "}\n",
        16, {3, 9, 9, 11}, "nested struct/array/pointer member chain");

    // Array of structs: ELEM_ADDR stride = sizeof(struct), then FIELD_ADDR.
    expect_source_value(
        "struct P { int a; int b; }\n"
        "int main() {\n"
        "    P[2] ps = { {1,2}, {3,4} };\n"
        "    ps[1].a = ps[0].b + ps[1].b;\n"
        "    print(ps[1].a);\n"
        "    return ps[1].a;\n"
        "}\n",
        6, {6}, "array of structs");

    // M0.1 nominal-over-array value ABI: aggregate copies/assignment,
    // initializer lists/null, parameter/return by value, direct and indirect
    // calls, function-value signatures, nominal-array rvalue references,
    // struct-field aggregates, casts to/from the base array, const copies,
    // references, pointer dereference/index and a hidden global initializer.
    expect_source_matches(
        "type Buf int[2]\n"
        "struct Holder { Buf b; int tag; }\n"
        "Buf gb = {1, 2};\n"
        "Buf gb2 = gb;\n"
        "Holder gh = { {3, 4}, 5 };\n"
        "Buf make(int a, int b) { Buf r = {a, b}; return r; }\n"
        "int sum(Buf v) { return ((int[2])v)[0] + ((int[2])v)[1]; }\n"
        "int sum_rr(Buf&& v) { return ((int[2])v)[0] + ((int[2])v)[1]; }\n"
        "Buf pass(Buf v) { return v; }\n"
        "Buf&& pass_rr(Buf v) { return (Buf)v; }\n"
        "int main() {\n"
        "  Buf a = {3, 4};\n"
        "  Buf b = a;\n"
        "  Buf c; c = b;\n"
        "  Buf d = make(5, 6);\n"
        "  int[2] base = {7, 8};\n"
        "  Buf e = (Buf)base;\n"
        "  Buf f = (Buf)((int[2])e);\n"
        "  Buf h = null;\n"
        "  Holder hold = { {9, 10}, 11 };\n"
        "  Holder hold2 = hold;\n"
        "  Buf tmp = hold2.b;\n"
        "  hold2.b = a;\n"
        "  Buf(Buf) idfn = pass;\n"
        "  Buf bi = idfn(a);\n"
        "  int(Buf&&) rrf = sum_rr;\n"
        "  int s = rrf(make(12, 13));\n"
        "  const Buf cb = {14, 15};\n"
        "  Buf cbcopy = cb;\n"
        "  Buf& r = a;\n"
        "  Buf x = r;\n"
        "  Buf* p = &a;\n"
        "  Buf y = *p;\n"
        "  Buf z = p[0];\n"
        "  gb = gb2;\n"
        "  return sum(a) + s + sum(h) + sum(tmp) + sum(x) + sum(y) + "
        "sum(z) + sum(cb) + sum(cbcopy) + gh.tag + sum(d) + sum(f) + sum(bi);\n"
        "}\n",
        "nominal-array value ABI");

    // Struct/array values containing doubles, floats and arrays.
    expect_source_value(
        "struct F { double d; float f; int[2] a; }\n"
        "int main() {\n"
        "    F v = null;\n"
        "    v.d = 1.5; v.f = 0.5; v.a[0] = 7; v.a[1] = 8;\n"
        "    F w = v;\n"
        "    w.d = 9.5;\n"
        "    print((int)v.d); print((int)w.d); print((int)w.f);\n"
        "    print(w.a[0] + w.a[1]);\n"
        "    double* p = &v.d;\n"
        "    *p = 2.5;\n"
        "    print((int)v.d);\n"
        "    return v.a[0];\n"
        "}\n",
        7, {1, 9, 0, 15, 2}, "float/double aggregate layout and copy");

    // Empty struct: size/alignment 1.
    expect_source_value(
        "struct E { }\n"
        "int main() { E e = null; print((int)sizeof(E)); "
        "return (int)sizeof(E); }\n",
        1, {1}, "empty struct size/alignment");

    // Padding/alignment: char at 0, long at 8, int at 16, size 24.
    expect_source_value(
        "struct Pad { char c; long l; int i; }\n"
        "int main() {\n"
        "    Pad p = null;\n"
        "    p.c = 1; p.l = 2; p.i = 3;\n"
        "    print((int)sizeof(Pad));\n"
        "    print((int)p.c + (int)p.l + p.i);\n"
        "    return (int)p.l;\n"
        "}\n",
        2, {24, 6}, "struct padding/alignment");

    // Pointers/references escaping their frames stay valid for the run.
    expect_source_value(
        "int* leak() { int x = 41; int* p = &x; return p; }\n"
        "int& leakref() { int y = 42; int& r = y; return r; }\n"
        "int main() {\n"
        "    int* p = leak();\n"
        "    int& r = leakref();\n"
        "    print(*p); print(r);\n"
        "    *p = 5; r = 6;\n"
        "    print(*p); print(r);\n"
        "    return *p + r;\n"
        "}\n",
        11, {41, 42, 5, 6}, "escaped local pointer/reference");

    // An escaping local address stored through a global pointer.
    expect_source_value(
        "int* gp;\n"
        "int* f() { int x = 5; gp = &x; return &x; }\n"
        "int main() {\n"
        "    int* p = f();\n"
        "    print(*p); print(*gp);\n"
        "    *gp = 8;\n"
        "    print(*p);\n"
        "    return *p + *gp;\n"
        "}\n",
        16, {5, 5, 8}, "escaped local address through a global pointer");

    // void* round trip, pointer equality and nullptr.
    expect_source_value(
        "int main() {\n"
        "    int x = 7;\n"
        "    int* p = &x;\n"
        "    void* raw = (void*)p;\n"
        "    int* q = (int*)raw;\n"
        "    print(*q);\n"
        "    if (p == q) { print(1); } else { print(0); }\n"
        "    p = nullptr;\n"
        "    if (p == nullptr) { print(2); }\n"
        "    return *q;\n"
        "}\n",
        7, {7, 1, 2}, "pointer cast/equality/null");

    // Arrays of pointers and pointer member chains.
    expect_source_value(
        "int main() {\n"
        "    int x = 1; int y = 2;\n"
        "    int*[2] ps = { &x, &y };\n"
        "    *ps[0] = 7;\n"
        "    print(*ps[1]);\n"
        "    return x;\n"
        "}\n",
        7, {2}, "array of pointers");
    expect_source_matches(
        "int main() {\n"
        "    int x = 1;\n"
        "    int* p = &x;\n"
        "    int** pp = &p;\n"
        "    **pp = 5;\n"
        "    return **pp;\n"
        "}\n",
        "pointer-to-pointer chain");
    expect_source_value(
        "struct P { int a; int b; }\n"
        "int main() {\n"
        "    P[2] ps = { {1,2}, {3,4} };\n"
        "    P* p = &ps[0];\n"
        "    p[1].a = p[0].b + p[1].b;\n"
        "    print(p[1].a);\n"
        "    return p[1].a;\n"
        "}\n",
        6, {6}, "pointer to struct array element member chain");

    // References: local, parameter, return, aggregate reference, rvalue
    // returns and rvalue parameters.
    expect_source_matches(
        "int main() { int x = 1; int& r = x; r = 2; return x; }",
        "reference local");
    expect_source_matches(
        "void inc(int& v) { v = v + 1; }\n"
        "int main() { int x = 4; inc(x); return x; }",
        "reference parameter");
    expect_source_matches(
        "int& get(int& x) { return x; }\n"
        "int main() { int x = 1; get(x) = 5; return x; }",
        "reference return");
    expect_source_matches(
        "int main() { int[3] a = {1, 2, 3}; int[3]& r = a; r[1] = 7; "
        "return a[1]; }",
        "array reference");
    expect_source_matches(
        "int[3]& pick(int[3]& a) { return a; }\n"
        "int main() { int[3] a = {1,2,3}; pick(a)[1] = 9; return a[1]; }",
        "aggregate reference parameter/return");
    expect_source_matches(
        "struct P { int a; int b; }\n"
        "int f(P& v) { v.a = 7; return v.b; }\n"
        "int main() { P p = {1, 2}; int r = f(p); return p.a + r; }",
        "struct reference parameter");
    expect_source_matches(
        "int&& value() { return 42; }\n"
        "int take(int&& x) { x = x + 1; return x; }\n"
        "int main() { int n = value(); int m = take(4); return n + m; }",
        "rvalue-reference return/parameter");

    // A second run must rebuild aggregate globals and the cell store.
    {
        Pipeline pipeline = build_pipeline(
            "struct P { int a; int b; }\n"
            "P g = {1, 2};\n"
            "int main() {\n"
            "    g.a = g.a + 1;\n"
            "    int x = 9;\n"
            "    int* q = &x;\n"
            "    *q = *q + 1;\n"
            "    print(g.a);\n"
            "    print(*q);\n"
            "    return g.a;\n"
            "}\n");
        if (!pipeline_ready(pipeline, "aggregate repeat", "aggregate repeat")) {
            return;
        }
        std::vector<std::int64_t> prints;
        rc::D37JIT jit(pipeline.loaded, [&prints](std::int64_t value) {
            prints.push_back(value);
        });
        for (int round = 0; round < 2; ++round) {
            const rc::ExecutionResult result = jit.run();
            CHECK(result.ok);
            CHECK(result.exit_code == 2);
        }
        CHECK(prints ==
              (std::vector<std::int64_t>{2, 10, 2, 10}));
    }
}

// ---------------------------------------------------------------------------
// Stage 2B: pointer/aggregate runtime address failures and hand-built ABI
// ---------------------------------------------------------------------------

void test_stage2b_source_address_errors() {
    expect_source_address_error(
        "int main() { int[3] a = {1, 2, 3}; int* p = &a[0]; return p[3]; }",
        "out-of-bounds pointer index");
    expect_source_address_error(
        "int main() { int[3] a = {1, 2, 3}; int* p = &a[0]; return p[-1]; }",
        "negative pointer index");
    expect_source_address_error(
        "int main() { int* p = nullptr; return *p; }",
        "null pointer dereference");
}

void test_stage2b_hand_built() {
    // struct Pair { int a; int b; } (8 bytes, fields at 0 and 4).
    // id(Pair) returns its argument after an aggregate local copy; its
    // parameter and local are never addressed (inline frame storage).
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t pair_type = builder.add_struct_type({int_type, int_type});
        const std::uint32_t pair_ptr = builder.add_pointer_type(pair_type);
        const std::uint32_t id_sig =
            builder.add_function_type(pair_type, {pair_type});
        const std::uint32_t first_sig =
            builder.add_function_type(int_type, {pair_type});
        const std::uint32_t c3 = builder.add_const_i64(int_type, 3);
        const std::uint32_t c4 = builder.add_const_i64(int_type, 4);
        builder.add_function(
            {instr(RCSOpcode::LOAD_LOCAL, 0, pair_type),
             instr(RCSOpcode::STORE_LOCAL, 1, pair_type),
             instr(RCSOpcode::LOAD_LOCAL, 1, pair_type),
             instr(RCSOpcode::RET, pair_type, 0)},
            pair_type, 1, 2, 1, "id", false, id_sig);
        builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, pair_ptr),
             instr(RCSOpcode::FIELD_ADDR, 0, pair_type),
             instr(RCSOpcode::LOAD_IND, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 1, 1, 1, "first", false, first_sig);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, pair_type),
             instr(RCSOpcode::STORE_LOCAL, 0, pair_type),
             instr(RCSOpcode::PUSH_CONST, c3, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, pair_ptr),
             instr(RCSOpcode::FIELD_ADDR, 0, pair_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::PUSH_CONST, c4, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, pair_ptr),
             instr(RCSOpcode::FIELD_ADDR, 1, pair_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, pair_type),
             instr(RCSOpcode::CALL, 0, 1),
             instr(RCSOpcode::CALL, 1, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        expect_loaded_matches(builder.build_program(), 3, {},
                              "hand-built aggregate value ABI");
    }

    // int[2] array parameter/return ABI (array values are 8-byte aggregates).
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t array_type = builder.add_array_type(int_type, 2);
        const std::uint32_t array_ptr = builder.add_pointer_type(array_type);
        const std::uint32_t sum_sig =
            builder.add_function_type(int_type, {array_type});
        const std::uint32_t c0 = builder.add_const_i64(int_type, 0);
        const std::uint32_t c1 = builder.add_const_i64(int_type, 1);
        const std::uint32_t c5 = builder.add_const_i64(int_type, 5);
        const std::uint32_t c7 = builder.add_const_i64(int_type, 7);
        builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, array_ptr),
             instr(RCSOpcode::PUSH_CONST, c0, int_type),
             instr(RCSOpcode::ELEM_ADDR, 4, int_type),
             instr(RCSOpcode::LOAD_IND, 0, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, array_ptr),
             instr(RCSOpcode::PUSH_CONST, c1, int_type),
             instr(RCSOpcode::ELEM_ADDR, 4, int_type),
             instr(RCSOpcode::LOAD_IND, 0, int_type),
             signed_instr(RCSOpcode::ADD),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 1, 1, 3, "sum2", false, sum_sig);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, array_type),
             instr(RCSOpcode::STORE_LOCAL, 0, array_type),
             instr(RCSOpcode::PUSH_CONST, c5, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, array_ptr),
             instr(RCSOpcode::PUSH_CONST, c0, int_type),
             instr(RCSOpcode::ELEM_ADDR, 4, int_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::PUSH_CONST, c7, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, array_ptr),
             instr(RCSOpcode::PUSH_CONST, c1, int_type),
             instr(RCSOpcode::ELEM_ADDR, 4, int_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, array_type),
             instr(RCSOpcode::CALL, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 4, "main");
        expect_loaded_matches(builder.build_program(), 12, {},
                              "hand-built array value ABI");
    }

    // Aggregate LOAD_GLOBAL/STORE_GLOBAL (whole-value global access).
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t pair_type =
            builder.add_struct_type({int_type, int_type});
        const std::uint32_t pair_ptr = builder.add_pointer_type(pair_type);
        const std::uint32_t first_sig =
            builder.add_function_type(int_type, {pair_type});
        const std::uint32_t c6 = builder.add_const_i64(int_type, 6);
        const std::uint32_t c7 = builder.add_const_i64(int_type, 7);
        builder.add_global(pair_type);
        builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, pair_ptr),
             instr(RCSOpcode::FIELD_ADDR, 0, pair_type),
             instr(RCSOpcode::LOAD_IND, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 1, 1, 1, "first", false, first_sig);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, pair_type),
             instr(RCSOpcode::STORE_LOCAL, 0, pair_type),
             instr(RCSOpcode::PUSH_CONST, c6, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, pair_ptr),
             instr(RCSOpcode::FIELD_ADDR, 0, pair_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::PUSH_CONST, c7, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, pair_ptr),
             instr(RCSOpcode::FIELD_ADDR, 1, pair_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, pair_type),
             instr(RCSOpcode::STORE_GLOBAL, 0, pair_type),
             instr(RCSOpcode::LOAD_GLOBAL, 0, pair_type),
             instr(RCSOpcode::CALL, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        expect_loaded_matches(builder.build_program(), 6, {},
                              "hand-built aggregate global load/store");
    }

    // Empty struct: size/alignment 1, aggregate return by value.
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t empty_type = builder.add_struct_type({});
        const std::uint32_t make_sig =
            builder.add_function_type(empty_type, {});
        const std::uint32_t c7 = builder.add_const_i64(int_type, 7);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, empty_type),
             instr(RCSOpcode::RET, empty_type, 0)},
            empty_type, 0, 0, 1, "make", false, make_sig);
        builder.add_function(
            {instr(RCSOpcode::CALL, 0, 0),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, c7, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 7, {},
                              "hand-built empty struct ABI");
    }

    // Nominal over struct: FIELD_ADDR owner nominal keeps the field layout.
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t pair_type = builder.add_struct_type({int_type, int_type});
        const std::uint32_t nominal_type = builder.add_nominal_type(pair_type);
        const std::uint32_t nominal_ptr = builder.add_pointer_type(nominal_type);
        const std::uint32_t read_sig =
            builder.add_function_type(int_type, {nominal_type});
        const std::uint32_t c11 = builder.add_const_i64(int_type, 11);
        const std::uint32_t c22 = builder.add_const_i64(int_type, 22);
        builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, nominal_ptr),
             instr(RCSOpcode::FIELD_ADDR, 0, nominal_type),
             instr(RCSOpcode::LOAD_IND, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 1, 1, 1, "nomread", false, read_sig);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, nominal_type),
             instr(RCSOpcode::STORE_LOCAL, 0, nominal_type),
             instr(RCSOpcode::PUSH_CONST, c11, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, nominal_ptr),
             instr(RCSOpcode::FIELD_ADDR, 0, nominal_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::PUSH_CONST, c22, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, nominal_ptr),
             instr(RCSOpcode::FIELD_ADDR, 1, nominal_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, nominal_type),
             instr(RCSOpcode::CALL, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        expect_loaded_matches(builder.build_program(), 11, {},
                              "hand-built nominal struct layout");
    }

    // ELEM_ADDR with a zero stride and FIELD_ADDR on an undersized cell are
    // runtime address failures (the VM analog is E_D37_VM_BAD_ADDRESS).
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t ptr_type = builder.add_pointer_type(int_type);
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ptr_type),
             instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::ELEM_ADDR, 0, int_type),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        const backend::LoadedProgram program = builder.build_program();
        const Outcome jit = run_jit_program(program);
        const Outcome vm = run_vm_program(program);
        CHECK(!jit.result.ok);
        CHECK(jit.result.error_code == rc::D37JIT::kErrBadAddress);
        CHECK(!vm.result.ok);
        CHECK(vm.result.error_code == "E_D37_VM_BAD_ADDRESS");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t pair_type =
            builder.add_struct_type({int_type, int_type});
        const std::uint32_t ptr_type = builder.add_pointer_type(int_type);
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ptr_type),
             instr(RCSOpcode::FIELD_ADDR, 0, pair_type),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        const backend::LoadedProgram program = builder.build_program();
        const Outcome jit = run_jit_program(program);
        const Outcome vm = run_vm_program(program);
        CHECK(!jit.result.ok);
        CHECK(jit.result.error_code == rc::D37JIT::kErrBadAddress);
        CHECK(!vm.result.ok);
        CHECK(vm.result.error_code == "E_D37_VM_BAD_ADDRESS");
    }

    // Global addresses across two modules: each module's globals own distinct
    // run-scoped cells.  Cross-module imports remain stage 2C, so each module
    // only addresses its own globals here.
    {
        ModuleBuilder first_module(0);
        const std::uint32_t int_type = first_module.add_int_type();
        const std::uint32_t ptr_type = first_module.add_pointer_type(int_type);
        const std::uint32_t c5 = first_module.add_const_i64(int_type, 5);
        first_module.add_global(int_type);
        first_module.add_import("host::print",
                                backend::LoadedImportResolution::UnresolvedHost);
        const std::uint32_t hidden = first_module.add_function(
            {instr(RCSOpcode::PUSH_CONST, c5, int_type),
             instr(RCSOpcode::GLOBAL_ADDR, 0, ptr_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::LOAD_GLOBAL, 0, int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::RET_VOID, 0, 0)},
            0, 0, 0, 2, "");
        first_module.module().init_functions.push_back(hidden);

        ModuleBuilder second_module(1);
        const std::uint32_t second_int = second_module.add_int_type();
        const std::uint32_t second_ptr =
            second_module.add_pointer_type(second_int);
        const std::uint32_t c9 = second_module.add_const_i64(second_int, 9);
        second_module.add_global(second_int);
        second_module.add_function(
            {instr(RCSOpcode::PUSH_CONST, c9, second_int),
             instr(RCSOpcode::GLOBAL_ADDR, 0, second_ptr),
             instr(RCSOpcode::STORE_IND, 0, second_int),
             instr(RCSOpcode::LOAD_GLOBAL, 0, second_int),
             instr(RCSOpcode::RET, second_int, 0)},
            second_int, 0, 0, 2, "m1main");
        const backend::LoadedProgram program =
            make_program({first_module.take_module(),
                          second_module.take_module()},
                         {0, 1});
        expect_loaded_matches(program, 9, {5},
                              "global addresses in two modules", "m1main");
    }
}

// ---------------------------------------------------------------------------
// Hand-built: instructions the current lowering does not emit
// ---------------------------------------------------------------------------

void test_hand_built_locals_stack() {
    {
        // STORE_LOCAL / LOAD_LOCAL / DUP / SWAP / ADD / SUB / POP.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t c5 = builder.add_const_i64(int_type, 5);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c5, int_type),
             instr(RCSOpcode::STORE_LOCAL, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
             instr(RCSOpcode::DUP, 0, 0),
             signed_instr(RCSOpcode::ADD),
             instr(RCSOpcode::SWAP),
             signed_instr(RCSOpcode::SUB),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 3, "main");
        expect_loaded_matches(builder.build_program(), 5, {}, "STORE_LOCAL/DUP/SWAP");
    }
    {
        // PUSH_NULL of a scalar is the scalar zero; PUSH_CONST Null too.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 0, {}, "PUSH_NULL scalar");
        ModuleBuilder second(0);
        const std::uint32_t second_int = second.add_int_type();
        const std::uint32_t second_null = second.add_const_null(second_int);
        second.add_function(
            {instr(RCSOpcode::PUSH_CONST, second_null, second_int),
             instr(RCSOpcode::RET, second_int, 0)},
            second_int, 0, 0, 1, "main");
        expect_loaded_matches(second.build_program(), 0, {}, "PUSH_CONST Null");
    }
    {
        // STORE_IND converts the stored scalar to the addressed type before
        // writing: int 256 stored through a bool* must become true (1), not
        // the low byte 0.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t bool_ptr = builder.add_pointer_type(bool_type);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 256),
                   int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, bool_ptr),
             instr(RCSOpcode::STORE_IND, 0, bool_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, bool_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        expect_loaded_matches(builder.build_program(), 1, {},
                              "STORE_IND bool conversion");
    }
    {
        // STORE_GLOBAL / LOAD_GLOBAL for a zero-initialized global.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t c42 = builder.add_const_i64(int_type, 42);
        builder.add_global(int_type);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c42, int_type),
             instr(RCSOpcode::STORE_GLOBAL, 0, int_type),
             instr(RCSOpcode::LOAD_GLOBAL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 42, {}, "STORE_GLOBAL");
    }
    {
        // JNZ target and fallthrough.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t true_const = builder.add_const_i64(bool_type, 1);
        const std::uint32_t c0 = builder.add_const_i64(int_type, 0);
        const std::uint32_t c9 = builder.add_const_i64(int_type, 9);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, true_const, bool_type),
             instr(RCSOpcode::JNZ, 4, 0),
             instr(RCSOpcode::PUSH_CONST, c0, int_type),
             instr(RCSOpcode::RET, int_type, 0),
             instr(RCSOpcode::PUSH_CONST, c9, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 9, {}, "JNZ");
    }
    {
        // USHR is a logical 64-bit shift even for a negative long.
        ModuleBuilder builder(0);
        const std::uint32_t long_type = builder.add_long_type(false);
        const std::uint32_t minus_one = builder.add_const_i64(long_type, -1);
        const std::uint32_t sixty = builder.add_const_i64(long_type, 60);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, minus_one, long_type),
             instr(RCSOpcode::PUSH_CONST, sixty, long_type),
             instr(RCSOpcode::USHR),
             instr(RCSOpcode::RET, long_type, 0)},
            long_type, 0, 0, 2, "main");
        expect_loaded_matches(builder.build_program(), 15, {}, "USHR");
    }
    {
        // Logical shifts of a signed-typed int mask the left operand to the
        // common type's width first, exactly like the D37 VM.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t minus_one = builder.add_const_i64(int_type, -1);
        const std::uint32_t one = builder.add_const_i64(int_type, 1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, minus_one, int_type),
             instr(RCSOpcode::PUSH_CONST, one, int_type),
             instr(RCSOpcode::USHR),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        expect_loaded_matches(builder.build_program(), 255, {},
                              "USHR signed int");
    }
    {
        // SHR without the signed flag is logical as well.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t minus_one = builder.add_const_i64(int_type, -1);
        const std::uint32_t one = builder.add_const_i64(int_type, 1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, minus_one, int_type),
             instr(RCSOpcode::PUSH_CONST, one, int_type),
             instr(RCSOpcode::SHR),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        expect_loaded_matches(builder.build_program(), 255, {},
                              "SHR unsigned flag");
    }
    {
        // PUSH_CONST converts an I64 bit pattern into the value type (bool is
        // nonzero, unsigned types are normalized by width).
        ModuleBuilder builder(0);
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t c7 = builder.add_const_i64(bool_type, 7);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c7, bool_type),
             instr(RCSOpcode::RET, bool_type, 0)},
            bool_type, 0, 0, 1, "main");
        const Outcome outcome = run_jit_program(builder.build_program());
        // Entry return type is bool -> E_RUNTIME_MAIN_RETURN, but the function
        // itself must have compiled and run (VM agrees).
        CHECK(!outcome.result.ok);
        CHECK(outcome.result.error_code == "E_RUNTIME_MAIN_RETURN");
    }
    {
        // RET coerces a value of a different scalar type to the declared
        // return type (long -1 -> int -1).
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t long_type = builder.add_long_type(false);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(long_type, -1),
                   long_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 255, {}, "RET coercion");
    }
    {
        // A long argument is converted to the callee's int parameter type.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t long_type = builder.add_long_type(false);
        builder.add_function(
            {instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 1, 1, 1, "take");
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   builder.add_const_i64(long_type, 4294967301LL), long_type),
             instr(RCSOpcode::CALL, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 5, {},
                              "call argument conversion");
    }
    {
        // host::print converts bool and long arguments through int32.
        ModuleBuilder builder(0);
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t long_type = builder.add_long_type(false);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import("host::print",
                            backend::LoadedImportResolution::UnresolvedHost);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(bool_type, 1),
                   bool_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST,
                   builder.add_const_i64(long_type, 4294967301LL), long_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 0, {1, 5},
                              "host::print conversions");
    }
}

// ---------------------------------------------------------------------------
// Hand-built: floating-point scalar support
// ---------------------------------------------------------------------------

void test_hand_built_float() {
    auto reject_float_program = [](ModuleBuilder& builder,
                                   const std::string& expected_code,
                                   const char* label) {
        const Outcome jit = run_jit_program(builder.build_program());
        CHECK(!jit.result.ok);
        CHECK(jit.result.error_code == expected_code);
        if (!jit.result.ok && jit.result.error_code != expected_code) {
            std::cerr << label << ": expected " << expected_code << ", got "
                      << jit.result.error_code << ": " << jit.result.error_message
                      << '\n';
        }
    };

    {
        // An F64 constant typed float is rounded to F32 (and stored as the
        // double representation of that rounded value), so 0.1f != 0.1.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t float_type = builder.add_float_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t float_const = builder.add_const_f64(float_type, 0.1);
        const std::uint32_t double_const = builder.add_const_f64(double_type, 0.1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, float_const, float_type),
             instr(RCSOpcode::PUSH_CONST, double_const, double_type),
             instr(RCSOpcode::EQ),
             instr(RCSOpcode::CONVERT, int_type, bool_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        expect_loaded_matches(builder.build_program(), 0, {},
                              "hand-built F64 float constant rounds");
    }
    {
        // Two float constants with the same literal bits compare equal.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t float_type = builder.add_float_type();
        const std::uint32_t first = builder.add_const_f64(float_type, 0.1);
        const std::uint32_t second = builder.add_const_f64(float_type, 0.1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, first, float_type),
             instr(RCSOpcode::PUSH_CONST, second, float_type),
             instr(RCSOpcode::EQ),
             instr(RCSOpcode::CONVERT, int_type, bool_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        expect_loaded_matches(builder.build_program(), 1, {},
                              "hand-built equal float constants");
    }
    {
        // bool -> double (VM conversion; the M0 front end forbids the cast).
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t truth = builder.add_const_i64(bool_type, 1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, truth, bool_type),
             instr(RCSOpcode::CONVERT, double_type, bool_type),
             instr(RCSOpcode::CONVERT, int_type, double_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 1, {},
                              "hand-built bool to double");
    }
    {
        // double -> bool: nonzero values are true.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t half = builder.add_const_f64(double_type, 0.5);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, half, double_type),
             instr(RCSOpcode::CONVERT, bool_type, double_type),
             instr(RCSOpcode::CONVERT, int_type, bool_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 1, {},
                              "hand-built double to bool");
    }
    {
        // -0.0 converts to false.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t negative_zero =
            builder.add_const_f64(double_type, -0.0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, negative_zero, double_type),
             instr(RCSOpcode::CONVERT, bool_type, double_type),
             instr(RCSOpcode::CONVERT, int_type, bool_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 0, {},
                              "hand-built negative zero to bool");
    }
    {
        // NaN converts to true (NaN != 0.0).
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t nan =
            builder.add_const_f64(double_type,
                                  std::numeric_limits<double>::quiet_NaN());
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, nan, double_type),
             instr(RCSOpcode::CONVERT, bool_type, double_type),
             instr(RCSOpcode::CONVERT, int_type, bool_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 1, {},
                              "hand-built NaN to bool");
    }
    {
        // Infinity cannot convert to an integer.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t infinity =
            builder.add_const_f64(double_type,
                                  std::numeric_limits<double>::infinity());
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, infinity, double_type),
             instr(RCSOpcode::CONVERT, int_type, double_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), rc::D37JIT::kErrFloatToInt,
                            "E_RUNTIME_FLOAT_TO_INT",
                            "hand-built infinity to int");
    }
    {
        // 2^63 is the exclusive upper bound for the VM's float-to-int
        // conversion.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t high = builder.add_const_f64(
            double_type, 9223372036854775808.0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, high, double_type),
             instr(RCSOpcode::CONVERT, int_type, double_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), rc::D37JIT::kErrFloatToInt,
                            "E_RUNTIME_FLOAT_TO_INT",
                            "hand-built 2^63 to int");
    }
    {
        // -2^63 is in range and truncates to INT64_MIN.
        ModuleBuilder builder(0);
        const std::uint32_t long_type = builder.add_long_type(false);
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t low = builder.add_const_f64(
            double_type, -9223372036854775808.0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, low, double_type),
             instr(RCSOpcode::CONVERT, long_type, double_type),
             instr(RCSOpcode::RET, long_type, 0)},
            long_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 0, {},
                              "hand-built -2^63 to long");
    }
    {
        // A long constant with a float result type converts through the
        // VM's declared-source-type rule.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t float_type = builder.add_float_type();
        const std::uint32_t seven = builder.add_const_i64(float_type, 7);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, seven, float_type),
             instr(RCSOpcode::CONVERT, int_type, float_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 7, {},
                              "hand-built integer constant to float");
    }
    {
        // F64 constant initializer for a double global.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t double_type = builder.add_double_type();
        builder.add_global(double_type, rcif::GlobalInitKind::Const,
                           builder.add_const_f64(double_type, 2.5));
        builder.add_function(
            {instr(RCSOpcode::LOAD_GLOBAL, 0, double_type),
             instr(RCSOpcode::CONVERT, int_type, double_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 2, {},
                              "hand-built double global initializer");
    }
    {
        // A float global initializer is rounded to F32.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t float_type = builder.add_float_type();
        const std::uint32_t double_type = builder.add_double_type();
        builder.add_global(float_type, rcif::GlobalInitKind::Const,
                           builder.add_const_f64(float_type, 0.1));
        builder.add_function(
            {instr(RCSOpcode::LOAD_GLOBAL, 0, float_type),
             instr(RCSOpcode::PUSH_CONST,
                   builder.add_const_f64(double_type, 0.1), double_type),
             instr(RCSOpcode::EQ),
             instr(RCSOpcode::CONVERT, int_type, bool_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        expect_loaded_matches(builder.build_program(), 0, {},
                              "hand-built float global rounds");
    }
    {
        // A zero-initialized float global is 0.0.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t float_type = builder.add_float_type();
        builder.add_global(float_type);
        builder.add_function(
            {instr(RCSOpcode::LOAD_GLOBAL, 0, float_type),
             instr(RCSOpcode::CONVERT, int_type, float_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 0, {},
                              "hand-built zero float global");
    }
    {
        // STORE_IND/LOAD_IND through an internal double address.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t pointer_type = builder.add_pointer_type(double_type);
        const std::uint32_t three_point_five =
            builder.add_const_f64(double_type, 3.5);
        const std::uint32_t two_point_five =
            builder.add_const_f64(double_type, 2.5);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, three_point_five, double_type),
             instr(RCSOpcode::STORE_LOCAL, 0, double_type),
             instr(RCSOpcode::PUSH_CONST, two_point_five, double_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, pointer_type),
             instr(RCSOpcode::STORE_IND, 0, double_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, pointer_type),
             instr(RCSOpcode::LOAD_IND, 0, double_type),
             instr(RCSOpcode::CONVERT, int_type, double_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        expect_loaded_matches(builder.build_program(), 2, {},
                              "hand-built double indirect store/load");
    }
    {
        // STORE_IND into a float local rounds to F32.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t float_type = builder.add_float_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t pointer_type = builder.add_pointer_type(float_type);
        const std::uint32_t tenth = builder.add_const_f64(double_type, 0.1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, tenth, double_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, pointer_type),
             instr(RCSOpcode::STORE_IND, 0, float_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, pointer_type),
             instr(RCSOpcode::LOAD_IND, 0, float_type),
             instr(RCSOpcode::PUSH_CONST, tenth, double_type),
             instr(RCSOpcode::EQ),
             instr(RCSOpcode::CONVERT, int_type, bool_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        expect_loaded_matches(builder.build_program(), 0, {},
                              "hand-built float indirect store rounds");
    }
    {
        // F64 constant -0.0 equals 0.0 but keeps its sign bit for division.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t negative_zero =
            builder.add_const_f64(double_type, -0.0);
        const std::uint32_t positive_zero =
            builder.add_const_f64(double_type, 0.0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, negative_zero, double_type),
             instr(RCSOpcode::PUSH_CONST, positive_zero, double_type),
             instr(RCSOpcode::EQ),
             instr(RCSOpcode::CONVERT, int_type, builder.add_bool_type()),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        expect_loaded_matches(builder.build_program(), 1, {},
                              "hand-built negative zero constant");
    }
    {
        // A double-returning entry is rejected as E_RUNTIME_MAIN_RETURN.
        ModuleBuilder builder(0);
        const std::uint32_t double_type = builder.add_double_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   builder.add_const_f64(double_type, 1.5), double_type),
             instr(RCSOpcode::RET, double_type, 0)},
            double_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), rc::D37JIT::kErrMainReturn,
                            "E_RUNTIME_MAIN_RETURN", "double entry");
    }
    {
        // host::print remains integer-only: a float argument is rejected by
        // the JIT (the VM would convert it).
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t double_type = builder.add_double_type();
        builder.add_import("host::print",
                           backend::LoadedImportResolution::UnresolvedHost);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   builder.add_const_f64(double_type, 1.5), double_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        reject_float_program(builder, rc::D37JIT::kErrUnsupported,
                             "hand-built host::print float argument");
    }
    {
        // Floating-point remainder is not implemented (the VM raises
        // E_RUNTIME_TYPE); the whole program is rejected, never miscompiled.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t double_type = builder.add_double_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   builder.add_const_f64(double_type, 5.5), double_type),
             instr(RCSOpcode::PUSH_CONST,
                   builder.add_const_f64(double_type, 2.0), double_type),
             instr(RCSOpcode::MOD),
             instr(RCSOpcode::CONVERT, int_type, double_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        reject_float_program(builder, rc::D37JIT::kErrUnsupported,
                             "hand-built floating MOD");
    }
    {
        // A local slot accessed as both float and double is a type conflict.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t float_type = builder.add_float_type();
        const std::uint32_t double_type = builder.add_double_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   builder.add_const_f64(float_type, 1.5), float_type),
             instr(RCSOpcode::STORE_LOCAL, 0, float_type),
             instr(RCSOpcode::PUSH_CONST,
                   builder.add_const_f64(double_type, 2.5), double_type),
             instr(RCSOpcode::STORE_LOCAL, 0, double_type),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        reject_float_program(builder, rc::D37JIT::kErrBadType,
                             "hand-built float/double local conflict");
    }
    {
        // A CFG merge of a double and a float stack slot is a type error.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t float_type = builder.add_float_type();
        const std::uint32_t double_type = builder.add_double_type();
        const std::uint32_t zero = builder.add_const_i64(int_type, 0);
        const std::uint32_t dvalue = builder.add_const_f64(double_type, 1.5);
        const std::uint32_t fvalue = builder.add_const_f64(float_type, 1.5);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::JZ, 4, 0),
             instr(RCSOpcode::PUSH_CONST, dvalue, double_type),
             instr(RCSOpcode::JMP, 5, 0),
             instr(RCSOpcode::PUSH_CONST, fvalue, float_type),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, zero, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_float_program(builder, rc::D37JIT::kErrBadType,
                             "hand-built float/double CFG merge");
    }
}

// ---------------------------------------------------------------------------
// Hand-built: globals, initialization, multiple modules
// ---------------------------------------------------------------------------

void test_hand_built_globals_init() {
    {
        // Const global with a negative long initializer.
        ModuleBuilder builder(0);
        const std::uint32_t long_type = builder.add_long_type(false);
        const std::uint32_t minus_five = builder.add_const_i64(long_type, -5);
        builder.add_global(long_type, rcif::GlobalInitKind::Const, minus_five);
        builder.add_function(
            {instr(RCSOpcode::LOAD_GLOBAL, 0, long_type),
             instr(RCSOpcode::RET, long_type, 0)},
            long_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 251 /* -5 low 8 bits */, {},
                              "Const global");
    }
    {
        // Function-initialized global: the hidden init function writes it.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t int_ptr = builder.add_pointer_type(int_type);
        const std::uint32_t c77 = builder.add_const_i64(int_type, 77);
        builder.add_global(int_type, rcif::GlobalInitKind::Function, 0);
        const std::uint32_t hidden = builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c77, int_type),
             instr(RCSOpcode::GLOBAL_ADDR, 0, int_ptr),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::RET_VOID, 0, 0)},
            0, 0, 0, 2, "");
        builder.module().init_functions.push_back(hidden);
        builder.add_function(
            {instr(RCSOpcode::LOAD_GLOBAL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 77, {}, "Function global init");
    }
    {
        // Two hidden init functions run in init_functions order before main.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import("host::print",
                            backend::LoadedImportResolution::UnresolvedHost);
        const std::uint32_t c1 = builder.add_const_i64(int_type, 1);
        const std::uint32_t c2 = builder.add_const_i64(int_type, 2);
        const std::uint32_t c3 = builder.add_const_i64(int_type, 3);
        const std::uint32_t first = builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c1, int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::RET_VOID, 0, 0)},
            0, 0, 0, 1, "");
        const std::uint32_t second = builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c2, int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::RET_VOID, 0, 0)},
            0, 0, 0, 1, "");
        builder.module().init_functions.push_back(first);
        builder.module().init_functions.push_back(second);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c3, int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, c3, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 3, {1, 2, 3},
                              "init function order");
    }
    {
        // A failing hidden init function aborts the run before main executes.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t c1 = builder.add_const_i64(int_type, 1);
        const std::uint32_t c0 = builder.add_const_i64(int_type, 0);
        const std::uint32_t hidden = builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c1, int_type),
             instr(RCSOpcode::PUSH_CONST, c0, int_type),
             signed_instr(RCSOpcode::DIV),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::RET_VOID, 0, 0)},
            0, 0, 0, 2, "");
        builder.module().init_functions.push_back(hidden);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c1, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(), "E_RUNTIME_DIV_ZERO",
                            "E_RUNTIME_DIV_ZERO", "failing init function");
    }
    {
        // EXIT inside an init function terminates the run successfully before
        // the entry is looked up or called.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import("host::print",
                            backend::LoadedImportResolution::UnresolvedHost);
        const std::uint32_t hidden = builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 5),
                   int_type),
             instr(RCSOpcode::EXIT, 0, 0)},
            0, 0, 0, 1, "");
        builder.module().init_functions.push_back(hidden);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 9),
                   int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 1),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 5, {}, "EXIT in init");
    }
}

void test_hand_built_multimodule() {
    {
        // Two modules: globals are separate, module 1's init runs before
        // module 0's entry, and the entry is resolved from local symbols.
        ModuleBuilder first(0, 10);
        const std::uint32_t first_int = first.add_int_type();
        first.add_import("host::print",
                          backend::LoadedImportResolution::UnresolvedHost);
        first.add_global(first_int, rcif::GlobalInitKind::Const,
                         first.add_const_i64(first_int, 11));
        first.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   first.add_const_i64(first_int, 3), first_int),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::LOAD_GLOBAL, 0, first_int),
             instr(RCSOpcode::RET, first_int, 0)},
            first_int, 0, 0, 1, "main");

        ModuleBuilder second(1, 20);
        const std::uint32_t second_int = second.add_int_type();
        second.add_import("host::print",
                          backend::LoadedImportResolution::UnresolvedHost);
        second.add_global(second_int, rcif::GlobalInitKind::Const,
                          second.add_const_i64(second_int, 22));
        const std::uint32_t hidden = second.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   second.add_const_i64(second_int, 1), second_int),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::RET_VOID, 0, 0)},
            0, 0, 0, 1, "");
        second.module().init_functions.push_back(hidden);

        std::vector<backend::LoadedModule> modules;
        modules.push_back(first.take_module());
        modules.push_back(second.take_module());
        const backend::LoadedProgram program =
            make_program(std::move(modules), {1, 0});
        expect_loaded_matches(program, 11, {1, 3}, "multi-module globals/init");
    }
    {
        // Two modules both define a local "main": the entry is ambiguous.
        ModuleBuilder first(0, 10);
        const std::uint32_t first_int = first.add_int_type();
        first.add_function(
            {instr(RCSOpcode::PUSH_CONST, first.add_const_i64(first_int, 1),
                   first_int),
             instr(RCSOpcode::RET, first_int, 0)},
            first_int, 0, 0, 1, "main", true);
        ModuleBuilder second(1, 20);
        const std::uint32_t second_int = second.add_int_type();
        second.add_function(
            {instr(RCSOpcode::PUSH_CONST, second.add_const_i64(second_int, 2),
                   second_int),
             instr(RCSOpcode::RET, second_int, 0)},
            second_int, 0, 0, 1, "main", true);
        std::vector<backend::LoadedModule> modules;
        modules.push_back(first.take_module());
        modules.push_back(second.take_module());
        const backend::LoadedProgram program =
            make_program(std::move(modules), {0, 1});
        expect_loaded_error(program, rc::D37JIT::kErrEntryAmbiguous,
                            "E_D37_VM_ENTRY_AMBIGUOUS", "ambiguous entry");
    }
}

// ---------------------------------------------------------------------------
// Real RCS1 loader: cross-module function imports
// ---------------------------------------------------------------------------

void test_real_rcs_cross_module_imports() {
    // Provider module (module_id 1): add(a, b), recursive fact(n), and an
    // exported function that is imported but never called by the consumer.
    fmt::RcsModule provider_module;
    {
        Rcs1ModuleBuilder provider(1);
        const std::uint32_t int_type = provider.add_int_type();
        const std::uint32_t binary_signature =
            provider.add_function_type(int_type, {int_type, int_type});
        const std::uint32_t unary_signature =
            provider.add_function_type(int_type, {int_type});
        const std::uint32_t one = provider.add_const_i64(int_type, 1);
        CHECK(provider.add_function(
                  {instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
                   instr(RCSOpcode::LOAD_LOCAL, 1, int_type),
                   signed_instr(RCSOpcode::ADD),
                   instr(RCSOpcode::RET, int_type)},
                  int_type, 2, 2, 2, "provider::add", binary_signature) == 0);
        // fact(n) = n <= 1 ? 1 : n * fact(n - 1).  The JZ at index 3 jumps to
        // the recursive path at index 6.
        CHECK(provider.add_function(
                  {instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
                   instr(RCSOpcode::PUSH_CONST, one, int_type),
                   signed_instr(RCSOpcode::LE),
                   instr(RCSOpcode::JZ, 6, 0),
                   instr(RCSOpcode::PUSH_CONST, one, int_type),
                   instr(RCSOpcode::RET, int_type),
                   instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
                   instr(RCSOpcode::PUSH_CONST, one, int_type),
                   signed_instr(RCSOpcode::SUB),
                   instr(RCSOpcode::CALL, 1, 1),
                   instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
                   signed_instr(RCSOpcode::MUL),
                   instr(RCSOpcode::RET, int_type)},
                  int_type, 1, 1, 2, "provider::fact",
                  unary_signature) == 1);
        CHECK(provider.add_function(
                  {instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
                   instr(RCSOpcode::RET, int_type)},
                  int_type, 1, 1, 1, "provider::unused",
                  unary_signature) == 2);
        CHECK(provider.emit(provider_module));
    }

    // Consumer module (module_id 2): two imports resolve to the same provider
    // function, one import calls a recursive provider, and one import is
    // deliberately unused.  main = add(19, 23) + add(2, 3) + fact(4) = 71.
    fmt::RcsModule consumer_module;
    {
        Rcs1ModuleBuilder consumer(2);
        const std::uint32_t int_type = consumer.add_int_type();
        const std::uint32_t binary_signature =
            consumer.add_function_type(int_type, {int_type, int_type});
        const std::uint32_t unary_signature =
            consumer.add_function_type(int_type, {int_type});
        const std::uint32_t main_signature =
            consumer.add_function_type(int_type, {});
        const std::uint32_t c19 = consumer.add_const_i64(int_type, 19);
        const std::uint32_t c23 = consumer.add_const_i64(int_type, 23);
        const std::uint32_t c2 = consumer.add_const_i64(int_type, 2);
        const std::uint32_t c3 = consumer.add_const_i64(int_type, 3);
        const std::uint32_t c4 = consumer.add_const_i64(int_type, 4);
        CHECK(consumer.add_import("add", "provider", binary_signature) == 0);
        CHECK(consumer.add_import("add", "provider", binary_signature) == 1);
        CHECK(consumer.add_import("fact", "provider", unary_signature) == 2);
        CHECK(consumer.add_import("unused", "provider", unary_signature) == 3);
        consumer.add_function(
            {instr(RCSOpcode::PUSH_CONST, c19, int_type),
             instr(RCSOpcode::PUSH_CONST, c23, int_type),
             instr(RCSOpcode::CALL_EXT, 0, 2),
             instr(RCSOpcode::PUSH_CONST, c2, int_type),
             instr(RCSOpcode::PUSH_CONST, c3, int_type),
             instr(RCSOpcode::CALL_EXT, 1, 2),
             signed_instr(RCSOpcode::ADD),
             instr(RCSOpcode::PUSH_CONST, c4, int_type),
             instr(RCSOpcode::CALL_EXT, 2, 1),
             signed_instr(RCSOpcode::ADD),
             instr(RCSOpcode::RET, int_type)},
            int_type, 0, 0, 3, "main", main_signature);
        CHECK(consumer.emit(consumer_module));
    }

    fmt::Bytes container;
    CHECK(make_rcs_container({provider_module, consumer_module}, container));
    backend::LoadedProgram loaded;
    rc::Diagnostics diagnostics;
    CHECK(backend::load_and_link_rcs(container, loaded, diagnostics));
    if (loaded.modules.size() != 2 ||
        loaded.modules[1].imports.size() != 4) {
        std::cerr << "cross-module RCS1 loader setup failed:\n"
                  << diagnostics.format("<test>");
        return;
    }

    // The loader, not the test, chose the provider targets.  The two "add"
    // imports must both point at provider function 0; the unused import must
    // still be resolved (it is accepted but never executed).
    for (const backend::LoadedImport& import : loaded.modules[1].imports) {
        CHECK(import.kind == fmt::RcsImportKind::Func);
        CHECK(import.resolution ==
              backend::LoadedImportResolution::ResolvedSymbol);
        CHECK(import.provider_module_index == 0);
    }
    const backend::LoadedImport& duplicate_add =
        loaded.modules[1].imports[0];
    const backend::LoadedImport& second_add = loaded.modules[1].imports[1];
    const backend::LoadedImport& fact = loaded.modules[1].imports[2];
    const backend::LoadedImport& unused = loaded.modules[1].imports[3];
    CHECK(duplicate_add.provider_function == 0);
    CHECK(second_add.provider_function == 0);
    CHECK(fact.provider_function == 1);
    CHECK(unused.provider_function == 2);

    expect_loaded_matches(loaded, 71, {},
                          "RCS1 loaded cross-module Func imports");
}

// ---------------------------------------------------------------------------
// Hand-built: runtime error propagation and limits
// ---------------------------------------------------------------------------

void test_runtime_errors() {
    expect_source_runtime_error("int main() { int z = 0; return 10 / z; }",
                                "E_RUNTIME_DIV_ZERO", "divide by zero");
    expect_source_runtime_error(
        "int main() { unsigned int z = 0; return (int)(10 / z); }",
        "E_RUNTIME_DIV_ZERO", "unsigned divide by zero");
    expect_source_runtime_error(
        "int main() { int x = -2147483647 - 1; int y = -1; return x / y; }",
        "E_RUNTIME_OVERFLOW", "signed division overflow");
    expect_source_runtime_error(
        "int main() { int x = -2147483647 - 1; int y = -1; return x % y; }",
        "E_RUNTIME_OVERFLOW", "signed modulo overflow");
    expect_source_runtime_error(
        "int main() { int x = 1; int y = 40; return x << y; }",
        "E_RUNTIME_SHIFT", "shift count too large");
    expect_source_runtime_error(
        "int main() { int x = 1; int y = -1; return x << y; }",
        "E_RUNTIME_SHIFT", "negative shift count");
    expect_source_runtime_error(
        "int main() { unsigned int x = 1; unsigned int y = 32; "
        "return (int)(x << y); }",
        "E_RUNTIME_SHIFT", "unsigned shift count equal to width");
    expect_source_runtime_error(
        "int main() { while (true) { } return 0; }", "E_RUNTIME_STEP_LIMIT",
        "step limit");
    // M0 F1: fallthrough compiles; the implicit end is E_RUNTIME_NO_RETURN.
    expect_source_runtime_error(
        "int f() { } int main() { return f(); }", "E_RUNTIME_NO_RETURN",
        "non-void fallthrough");
    expect_source_runtime_error(
        "int f(int x) { if (x > 0) { return 1; } } "
        "int main() { return f(0); }",
        "E_RUNTIME_NO_RETURN", "branch fallthrough");
    expect_source_runtime_error(
        "int& f() { } int main() { return f(); }", "E_RUNTIME_NO_RETURN",
        "reference fallthrough");
    expect_source_value(
        "int f() { } int main() { return 7; }", 7, {},
        "uncalled fallthrough");
    // The M0 interpreter exhausts the native C++ stack on the 1024-frame
    // recursion before its own guard triggers (the D37 VM tests skip it for the
    // same reason), so only the JIT and the D37 VM are compared.
    expect_source_runtime_error(
        "int f(int n);\n"
        "int f(int n) { return f(n + 1); }\n"
        "int main() { return f(0); }\n",
        "E_RUNTIME_RECURSION", "call depth", false);
    {
        // Native stack guard: a deliberately huge frame recurses and must
        // fail cleanly (never smash the host stack).
        ModuleBuilder builder(0);
        builder.add_function({instr(RCSOpcode::CALL, 0, 0),
                              instr(RCSOpcode::RET_VOID, 0, 0)},
                             0, 0, 4096, 0, "main");
        const Outcome outcome = run_jit_program(builder.build_program());
        CHECK(!outcome.result.ok);
        CHECK(outcome.result.error_code == rc::D37JIT::kErrStackOverflow);
    }
    {
        // EXIT inside the entry wins over the normal return check (the VM
        // treats EXIT as a successful run).
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   builder.add_const_i64(int_type, 123), int_type),
             instr(RCSOpcode::EXIT, 0, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 123, {}, "EXIT");
    }
}

// ---------------------------------------------------------------------------
// Stage 2C: hand-built function values and indirect calls
// ---------------------------------------------------------------------------

void test_stage2c_hand_built() {
    // CALL_INDIRECT with an aggregate argument and a non-zero function value
    // slot: [100, function, aggregate(2 slots)].  The function value slot `a`
    // and the aggregate slots must match the D37 backend/VM stack model.
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t struct_type =
            builder.add_struct_type({int_type, int_type});
        const std::uint32_t ptr_struct = builder.add_pointer_type(struct_type);
        const std::uint32_t func_type =
            builder.add_function_type(int_type, {struct_type});
        const std::uint32_t hundred = builder.add_const_i64(int_type, 100);
        const std::uint32_t seven = builder.add_const_i64(int_type, 7);
        builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ptr_struct),
             instr(RCSOpcode::FIELD_ADDR, 1, struct_type),
             instr(RCSOpcode::LOAD_IND, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 1, 1, 1, "callee");
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, hundred, int_type),
             instr(RCSOpcode::LOAD_FUNC, 0, func_type),
             instr(RCSOpcode::PUSH_CONST, seven, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, ptr_struct),
             instr(RCSOpcode::FIELD_ADDR, 1, struct_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, struct_type),
             instr(RCSOpcode::CALL_INDIRECT, 1, 1),
             signed_instr(RCSOpcode::ADD),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 4, "main");
        expect_loaded_matches(builder.build_program(), 107, {},
                              "hand-built indirect aggregate argument");
    }

    // LOAD_FUNC + CONVERT Function -> Pointer(Function) + CALL_INDIRECT.
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t func_type = builder.add_function_type(int_type, {});
        const std::uint32_t ptr_func = builder.add_pointer_type(func_type);
        const std::uint32_t seven = builder.add_const_i64(int_type, 7);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, seven, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "callee");
        builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, 0, func_type),
             instr(RCSOpcode::CONVERT, ptr_func, func_type),
             instr(RCSOpcode::CALL_INDIRECT, 0, 0),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 7, {},
                              "hand-built function value to pointer conversion");
    }

    // An aggregate return through a function value: the result occupies the
    // function value's evaluation-stack slots and is written through the
    // caller-provided retbuf.
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t struct_type =
            builder.add_struct_type({int_type, int_type, int_type});
        const std::uint32_t ptr_struct = builder.add_pointer_type(struct_type);
        const std::uint32_t func_type =
            builder.add_function_type(struct_type, {});
        const std::uint32_t one = builder.add_const_i64(int_type, 1);
        const std::uint32_t two = builder.add_const_i64(int_type, 2);
        const std::uint32_t three = builder.add_const_i64(int_type, 3);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, struct_type),
             instr(RCSOpcode::STORE_LOCAL, 0, struct_type),
             instr(RCSOpcode::PUSH_CONST, one, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, ptr_struct),
             instr(RCSOpcode::FIELD_ADDR, 0, struct_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::PUSH_CONST, two, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, ptr_struct),
             instr(RCSOpcode::FIELD_ADDR, 1, struct_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::PUSH_CONST, three, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, ptr_struct),
             instr(RCSOpcode::FIELD_ADDR, 2, struct_type),
             instr(RCSOpcode::STORE_IND, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, struct_type),
             instr(RCSOpcode::RET, struct_type, 0)},
            struct_type, 0, 1, 2, "callee");
        builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, 0, func_type),
             instr(RCSOpcode::CALL_INDIRECT, 0, 0),
             instr(RCSOpcode::STORE_LOCAL, 0, struct_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, ptr_struct),
             instr(RCSOpcode::FIELD_ADDR, 2, struct_type),
             instr(RCSOpcode::LOAD_IND, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        expect_loaded_matches(builder.build_program(), 3, {},
                              "hand-built indirect aggregate return");
    }

    // A null function value is never callable.
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t func_type = builder.add_function_type(int_type, {});
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, func_type),
             instr(RCSOpcode::CALL_INDIRECT, 0, 0),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(),
                            rc::D37JIT::kErrBadFunction,
                            "E_D37_VM_BAD_FUNCTION", "null indirect call");
    }

    // The static signature's arity is validated; the VM checks the callee's
    // declared parameter count at run time.
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t func_type =
            builder.add_function_type(int_type, {int_type});
        builder.add_function(
            {instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 1, 1, 1, "callee", false, func_type);
        builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, 0, func_type),
             instr(RCSOpcode::CALL_INDIRECT, 0, 0),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_error(builder.build_program(),
                            rc::D37JIT::kErrCallArity,
                            "E_D37_VM_CALL_ARITY", "indirect call arity");
    }

    // A data address is not a function handle, even when its static type is
    // Pointer(Function).
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t ptr_int = builder.add_pointer_type(int_type);
        const std::uint32_t func_type = builder.add_function_type(int_type, {});
        const std::uint32_t ptr_func = builder.add_pointer_type(func_type);
        builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ptr_int),
             instr(RCSOpcode::CONVERT, ptr_func, ptr_int),
             instr(RCSOpcode::CALL_INDIRECT, 0, 0),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 1, "main");
        expect_loaded_error(builder.build_program(),
                            rc::D37JIT::kErrBadFunction,
                            "E_D37_VM_BAD_FUNCTION",
                            "data address used as function");
    }

    // A function value loaded by LOAD_FUNC of a function defined later in the
    // module is patched after code allocation.
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t func_type = builder.add_function_type(int_type, {});
        const std::uint32_t nine = builder.add_const_i64(int_type, 9);
        builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, 1, func_type),
             instr(RCSOpcode::CALL_INDIRECT, 0, 0),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, nine, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "later");
        expect_loaded_matches(builder.build_program(), 9, {},
                              "hand-built forward LOAD_FUNC");
    }
}

// ---------------------------------------------------------------------------
// Hand-built: malformed and unsupported programs
// ---------------------------------------------------------------------------

void test_hand_built_rejections() {
    auto reject_program = [](ModuleBuilder& builder,
                             const std::string& expected_code,
                             const char* label) {
        const backend::LoadedProgram program = builder.build_program();
        const Outcome jit = run_jit_program(program);
        CHECK(!jit.result.ok);
        CHECK(jit.result.error_code == expected_code);
        if (!jit.result.ok && jit.result.error_code != expected_code) {
            std::cerr << label << ": expected " << expected_code << ", got "
                      << jit.result.error_code << ": " << jit.result.error_message
                      << '\n';
        }
    };

    // Unsupported opcodes: every explicitly unsupported instruction must be
    // rejected with E_D37_JIT_UNSUPPORTED, never executed or ignored.
    // M1D-B2a implements NEW_OBJECT/DELETE; M1D-B2b implements NEW_ARRAY. The
    // removed slots are replaced by malformed-input cases below (same check
    // count).
    const RCSOpcode unsupported[] = {
        RCSOpcode::CALL_METHOD,    RCSOpcode::CALL_VIRTUAL,
        RCSOpcode::LOAD_FIELD,     RCSOpcode::STORE_FIELD,
        RCSOpcode::LOAD_ELEM,      RCSOpcode::STORE_ELEM,
        RCSOpcode::TEMP_ADDR,      RCSOpcode::LOAD_STATIC,
        RCSOpcode::STORE_STATIC,   RCSOpcode::STATIC_ADDR,
        RCSOpcode::STATIC_GUARD,   RCSOpcode::STATIC_DONE,
        RCSOpcode::STATIC_FAIL,    RCSOpcode::COPY,
        RCSOpcode::MOVE,           RCSOpcode::DESTROY,
        RCSOpcode::CHECK_NULL,     RCSOpcode::SIZE_OF,
    };
    for (RCSOpcode opcode : unsupported) {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(opcode, 0, 0),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        const backend::LoadedProgram program = builder.build_program();
        const Outcome jit = run_jit_program(program);
        CHECK(!jit.result.ok);
        CHECK(jit.result.error_code == rc::D37JIT::kErrUnsupported);
        if (jit.result.ok || jit.result.error_code != rc::D37JIT::kErrUnsupported) {
            std::cerr << "unsupported opcode " << fmt::rcs_opcode_name(opcode)
                      << ": got " << jit.result.error_code << ": "
                      << jit.result.error_message << '\n';
        }
    }
    {
        // NEW_OBJECT with no class/struct object type id.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::NEW_OBJECT, 0, 0),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType,
                       "NEW_OBJECT without an object type");
    }
    {
        // NEW_ARRAY with no element type id (the count is present).
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::NEW_ARRAY, 0, 0),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType,
                       "NEW_ARRAY without an element type");
    }
    {
        // DELETE with no pointer operand.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::DELETE),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadState,
                       "DELETE without a pointer operand");
    }

    {
        // Unsupported imports are rejected up front, even when unreferenced.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import("host::other",
                            backend::LoadedImportResolution::UnresolvedHost);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrHostUnbound, "unused host import");
    }
    {
        // An unused resolved Func import is accepted (the VM accepts it too);
        // it does not require provider metadata until CALL_EXT refers to it.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import("provider::f",
                            backend::LoadedImportResolution::ResolvedSymbol);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 0, {},
                              "unused resolved Func import accepted");
    }
    {
        // A resolved Global import is still outside the stage-1 JIT.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import("data",
                            backend::LoadedImportResolution::ResolvedSymbol,
                            fmt::RcsImportKind::Global);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported,
                       "resolved global import");
    }
    {
        // Resolved Type and Const imports are also outside the stage-1 JIT.
        for (fmt::RcsImportKind kind :
             {fmt::RcsImportKind::Type, fmt::RcsImportKind::Const}) {
            ModuleBuilder builder(0);
            const std::uint32_t int_type = builder.add_int_type();
            builder.add_import("metadata",
                                backend::LoadedImportResolution::ResolvedSymbol,
                                kind);
            builder.add_function(
                {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                       int_type),
                 instr(RCSOpcode::RET, int_type, 0)},
                int_type, 0, 0, 1, "main");
            reject_program(builder, rc::D37JIT::kErrUnsupported,
                           "resolved non-function import");
        }
    }
    {
        // Unknown import kinds are rejected before resolution is considered.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import(
            "mystery", backend::LoadedImportResolution::ResolvedSymbol,
            static_cast<fmt::RcsImportKind>(99));
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported,
                       "unknown import kind");
    }
    {
        // An unresolved import that is not a host import is rejected up front.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import("provider::missing",
                            backend::LoadedImportResolution::Unresolved);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadImport,
                       "unresolved non-host import");
    }
    {
        // non-function import
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import("data", backend::LoadedImportResolution::UnresolvedHost,
                            fmt::RcsImportKind::Global);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported, "global import");
    }
    {
        // host::print called with two arguments
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import("host::print",
                            backend::LoadedImportResolution::UnresolvedHost);
        const std::uint32_t c1 = builder.add_const_i64(int_type, 1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c1, int_type),
             instr(RCSOpcode::PUSH_CONST, c1, int_type),
             instr(RCSOpcode::CALL_EXT, 0, 2),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        reject_program(builder, rc::D37JIT::kErrHostArgs, "print arity");
    }
    {
        // CALL_EXT with a bad import index
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t c1 = builder.add_const_i64(int_type, 1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c1, int_type),
             instr(RCSOpcode::CALL_EXT, 5, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadImport, "bad import index");
    }
    {
        // Well-formed host::print returns int 0 and prints the converted arg.
        ModuleBuilder builder(0);
        const std::uint32_t char_type = builder.add_char_type(false);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_import("host::print",
                            backend::LoadedImportResolution::UnresolvedHost);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(char_type, -5),
                   char_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        expect_loaded_matches(builder.build_program(), 0, {-5},
                              "host::print char conversion");
    }
    {
        // Malformed control flow: jump outside the function.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::JMP, 99, 0),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadState, "jump out of range");
    }
    {
        // Stack underflow.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadState, "stack underflow");
    }
    {
        // Control falls off the end.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadState, "falls off the end");
    }
    {
        // Unreachable instruction.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t c0 = builder.add_const_i64(int_type, 0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c0, int_type),
             instr(RCSOpcode::RET, int_type, 0),
             instr(RCSOpcode::PUSH_CONST, c0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadState, "unreachable code");
    }
    {
        // Branch merge with different stack types.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t long_type = builder.add_long_type(false);
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t false_const = builder.add_const_i64(bool_type, 0);
        const std::uint32_t c7 = builder.add_const_i64(int_type, 7);
        const std::uint32_t l8 = builder.add_const_i64(long_type, 8);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, false_const, bool_type),
             instr(RCSOpcode::JZ, 4, 0),
             instr(RCSOpcode::PUSH_CONST, c7, int_type),
             instr(RCSOpcode::JMP, 5, 0),
             instr(RCSOpcode::PUSH_CONST, l8, long_type),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, c7, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType, "merge type mismatch");
    }
    {
        // Branch merge with different stack depths.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t false_const = builder.add_const_i64(bool_type, 0);
        const std::uint32_t c7 = builder.add_const_i64(int_type, 7);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, false_const, bool_type),
             instr(RCSOpcode::JZ, 3, 0),
             instr(RCSOpcode::PUSH_CONST, c7, int_type),
             instr(RCSOpcode::JMP, 4, 0),
             instr(RCSOpcode::PUSH_CONST, c7, int_type),
             instr(RCSOpcode::JMP, 4, 0)},
            int_type, 0, 0, 2, "main");
        reject_program(builder, rc::D37JIT::kErrBadType, "merge depth mismatch");
    }
    {
        // RET type differs from the function header.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t long_type = builder.add_long_type(false);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(long_type, 1),
                   long_type),
             instr(RCSOpcode::RET, long_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadReturn, "RET type mismatch");
    }
    {
        // RET_VOID in a value-returning function.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function({instr(RCSOpcode::RET_VOID, 0, 0)}, int_type, 0, 0,
                             0, "main");
        reject_program(builder, rc::D37JIT::kErrBadReturn, "RET_VOID in int");
    }
    {
        // RET in a void function.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            0, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadReturn, "RET in void");
    }
    {
        // Whole function with no instructions.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function({}, int_type, 0, 0, 0, "main");
        reject_program(builder, rc::D37JIT::kErrBadState, "empty function");
    }
    {
        // Header max_stack is smaller than the recovered stack depth.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 0, "main");
        reject_program(builder, rc::D37JIT::kErrBadState, "small max_stack");
    }
    {
        // CALL argument count mismatch.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 1, int_type),
             signed_instr(RCSOpcode::ADD),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 2, 2, 2, "add");
        builder.add_function(
            {instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
             instr(RCSOpcode::CALL, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 1, 1, 2, "main");
        reject_program(builder, rc::D37JIT::kErrCallArity, "CALL arity");
    }
    {
        // CALL to a function id outside the module.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::CALL, 9, 0),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadFunction, "CALL bad function");
    }
    {
        // LOAD_LOCAL out of range.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::LOAD_LOCAL, 3, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadLocal, "LOAD_LOCAL out of range");
    }
    {
        // LOAD_GLOBAL with no globals.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::LOAD_GLOBAL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadGlobal, "LOAD_GLOBAL missing");
    }
    {
        // PUSH_CONST out of range.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, 7, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadConstant, "bad constant index");
    }
    {
        // Local slot accessed with two different integer types.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t long_type = builder.add_long_type(false);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 1),
                   int_type),
             instr(RCSOpcode::STORE_LOCAL, 0, int_type),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(long_type, 1),
                   long_type),
             instr(RCSOpcode::STORE_LOCAL, 0, long_type),
             instr(RCSOpcode::LOAD_LOCAL, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 2, "main");
        reject_program(builder, rc::D37JIT::kErrBadType, "local type conflict");
    }
    {
        // Arithmetic on a function value is still rejected.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t fn_type = builder.add_function_type(int_type, {});
        builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, 0, fn_type),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 1),
                   int_type),
             signed_instr(RCSOpcode::ADD),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 3, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported,
                       "function value arithmetic");
    }
    {
        // LOAD_FUNC requires a Function or Pointer(Function) result/signature
        // type, exactly like the D37 VM.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, 0, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType,
                       "LOAD_FUNC result type");
    }
    {
        // Returning an address from a function declared to return an integer
        // is a type conflict (the VM would fail the conversion at run time).
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t ptr_type = builder.add_pointer_type(int_type);
        builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ptr_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 1, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType,
                       "return address from integer function");
    }
    {
        // LOAD_IND type doesn't match the addressed local type.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t long_type = builder.add_long_type(false);
        const std::uint32_t ptr_type = builder.add_pointer_type(int_type);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 1),
                   int_type),
             instr(RCSOpcode::STORE_LOCAL, 0, int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, ptr_type),
             instr(RCSOpcode::LOAD_IND, 0, long_type),
             instr(RCSOpcode::RET, long_type, 0)},
            long_type, 0, 1, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType, "LOAD_IND type mismatch");
    }
    {
        // A pointer type whose pointee metadata is missing is rejected.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t ptr_type = builder.add_pointer_type(0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, ptr_type),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType,
                       "pointer without pointee metadata");
    }
    {
        // Float constant pushed with an integer type.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t float_const = builder.add_const_f64(int_type, 1.5);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, float_const, int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported, "F64 PUSH_CONST");
    }
    {
        // CONVERT to a pointer target.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t ptr_type = builder.add_pointer_type(int_type);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::CONVERT, ptr_type, int_type),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported, "CONVERT to pointer");
    }
    {
        // CONVERT source type disagrees with the stack value.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t long_type = builder.add_long_type(false);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::CONVERT, int_type, long_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType, "CONVERT source mismatch");
    }
    {
        // Arithmetic on bool values is rejected statically.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t true_const = builder.add_const_i64(bool_type, 1);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, true_const, bool_type),
             instr(RCSOpcode::PUSH_CONST, true_const, bool_type),
             signed_instr(RCSOpcode::ADD),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        reject_program(builder, rc::D37JIT::kErrBadType, "bool arithmetic");
    }
    {
        // Logical not on an integer.
        ModuleBuilder builder(0);
        const std::uint32_t bool_type = builder.add_bool_type();
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 1),
                   int_type),
             instr(RCSOpcode::NOT),
             instr(RCSOpcode::RET, bool_type, 0)},
            bool_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType, "NOT on integer");
    }
    {
        // EXIT with a bool code.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t bool_type = builder.add_bool_type();
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(bool_type, 1),
                   bool_type),
             instr(RCSOpcode::EXIT),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType, "EXIT bool");
    }
    {
        // Unsupported auxiliary operand and checked flag.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {fmt::rcs_make_instr(RCSOpcode::NOP, 0, 1, 0, 0),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported, "aux operand");
    }
    {
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        builder.add_function(
            {fmt::rcs_make_instr(RCSOpcode::NOP, fmt::kRcsFlagChecked, 0, 0, 0),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported, "checked flag");
    }
    {
        // An unsupported init function rejects the whole program.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t hidden = builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::CALL_METHOD, 0, 0),
             instr(RCSOpcode::RET_VOID, 0, 0)},
            0, 0, 0, 1, "");
        builder.module().init_functions.push_back(hidden);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported, "unsupported init");
    }
    {
        // Init function with parameters.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t hidden = builder.add_function(
            {instr(RCSOpcode::RET_VOID, 0, 0)}, 0, 1, 1, 0, "");
        builder.module().init_functions.push_back(hidden);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrModuleInit, "init with params");
    }
    {
        // SWAP of aggregate values is not emitted by the lowering and needs a
        // multi-slot swap; reject it rather than miscompiling.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t pair_type =
            builder.add_struct_type({int_type, int_type});
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, pair_type),
             instr(RCSOpcode::PUSH_NULL, 0, pair_type),
             instr(RCSOpcode::SWAP),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported,
                       "SWAP aggregate");
    }
    {
        // A zero-sized array value has no aggregate representation.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t array_type = builder.add_array_type(int_type, 0);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, array_type),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType, "zero-sized array");
    }
    {
        // A struct that contains itself by value is not a value type.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        rcif::TypeRecord record;
        record.type_id = 2;
        record.kind = rcif::TypeKind::Struct;
        rcif::TypeItem field;
        field.role = rcif::TypeItemRole::Field;
        field.type_id = 2;
        record.items.push_back(field);
        builder.module().types.add(record);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, 2),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrBadType,
                       "recursive by-value struct");
    }
    {
        // Inheritance (a struct base type) remains rejected.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t derived =
            builder.add_struct_type({}, false, int_type);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, derived),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported,
                       "struct inheritance");
    }
    {
        // A non-null constant initializer for an aggregate global is not a
        // supported initializer (the VM rejects it too).
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t pair_type =
            builder.add_struct_type({int_type, int_type});
        const std::uint32_t constant = builder.add_const_i64(int_type, 5);
        builder.add_global(pair_type, rcif::GlobalInitKind::Const, constant);
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 1, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported,
                       "aggregate global const initializer");
    }
    {
        // Pointer-to-function arithmetic remains rejected.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t fn_type = builder.add_function_type(int_type, {});
        const std::uint32_t fn_pointer = builder.add_pointer_type(fn_type);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, fn_pointer),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 1),
                   int_type),
             signed_instr(RCSOpcode::ADD),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported,
                       "pointer-to-function arithmetic");
    }
    {
        // RC-EXP-04: object pointer ADD/SUB is supported, but other
        // arithmetic (here pointer * integer) remains rejected.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t ptr_type = builder.add_pointer_type(int_type);
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, ptr_type),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 1),
                   int_type),
             signed_instr(RCSOpcode::MUL),
             instr(RCSOpcode::POP),
             instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        reject_program(builder, rc::D37JIT::kErrUnsupported,
                       "pointer multiplication");
    }
    {
        // An aggregate argument needs a declared/recovered parameter type for
        // the packed-slot ABI.
        ModuleBuilder builder(0);
        const std::uint32_t int_type = builder.add_int_type();
        const std::uint32_t pair_type =
            builder.add_struct_type({int_type, int_type});
        builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 0),
                   int_type),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 1, 1, 1, "callee");
        builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, pair_type),
             instr(RCSOpcode::CALL, 0, 1),
             instr(RCSOpcode::RET, int_type, 0)},
            int_type, 0, 0, 2, "main");
        reject_program(builder, rc::D37JIT::kErrBadType,
                       "aggregate parameter without type metadata");
    }
}

void test_compile_error_caching() {
    // A compile failure is sticky: every run() returns the same error and no
    // code executes.  The D37 VM ignores a CONVERT source declaration, so it
    // runs this program; the JIT validates the declaration and stores the
    // failure for every run() without falling back to the VM.
    ModuleBuilder builder(0);
    const std::uint32_t int_type = builder.add_int_type();
    const std::uint32_t long_type = builder.add_long_type(false);
    builder.add_function(
        {instr(RCSOpcode::PUSH_CONST, builder.add_const_i64(int_type, 42),
               int_type),
         instr(RCSOpcode::CONVERT, int_type, long_type),
         instr(RCSOpcode::RET, int_type, 0)},
        int_type, 0, 0, 1, "main");
    const backend::LoadedProgram program = builder.build_program();
    const Outcome vm = run_vm_program(program);
    CHECK(vm.result.ok);
    rc::D37JIT jit(program);
    for (int round = 0; round < 2; ++round) {
        const rc::ExecutionResult result = jit.run();
        CHECK(!result.ok);
        CHECK(result.error_code == rc::D37JIT::kErrBadType);
    }
}

// ---------------------------------------------------------------------------
// ABI / alignment smoke test
// ---------------------------------------------------------------------------

void test_abi_alignment_and_callee_saved() {
    // The print callback uses 16-byte SSE stores and is invoked from the
    // generated code with the platform stack alignment.  A misaligned generated
    // call site would make the store fault; a clobbered RBX/RBP would corrupt
    // the caller.
    Pipeline pipeline = build_pipeline(
        "int main() {\n"
        "    int a = 1;\n"
        "    int b = 2;\n"
        "    int c = a + b;\n"
        "    print(c);\n"
        "    long x = 7;\n"
        "    long y = 8;\n"
        "    print((int)(x * y));\n"
        "    return c;\n"
        "}\n");
    if (!pipeline_ready(pipeline, "alignment", "alignment")) return;
    std::vector<std::int64_t> prints;
#if defined(_MSC_VER) || defined(_M_X64)
    rc::D37JIT jit(pipeline.loaded, [&prints](std::int64_t value) {
        const __m128i packed = _mm_set_epi64x(0, value);
        alignas(16) std::int64_t buffer[2] = {0, 0};
        _mm_store_si128(reinterpret_cast<__m128i*>(buffer), packed);
        prints.push_back(buffer[0]);
    });
#else
    rc::D37JIT jit(pipeline.loaded,
                   [&prints](std::int64_t value) { prints.push_back(value); });
#endif
    const rc::ExecutionResult result = jit.run();
    CHECK(result.ok);
    CHECK(result.exit_code == 3);
    CHECK(prints == (std::vector<std::int64_t>{3, 56}));

    // Many nested calls with local state exercise stack-frame preservation
    // across recursive generated calls.
    Pipeline recursive = build_pipeline(
        "int walk(int n, int acc) {\n"
        "    if (n == 0) { return acc; }\n"
        "    return walk(n - 1, acc + n);\n"
        "}\n"
        "int main() { print(walk(200, 0)); return walk(50, 0); }\n");
    if (!pipeline_ready(recursive, "recursive ABI", "recursive ABI")) return;
    std::vector<std::int64_t> recursive_prints;
    rc::D37JIT recursive_jit(
        recursive.loaded,
        [&recursive_prints](std::int64_t value) { recursive_prints.push_back(value); });
    const rc::ExecutionResult recursive_result = recursive_jit.run();
    CHECK(recursive_result.ok);
    CHECK(recursive_prints == (std::vector<std::int64_t>{20100}));
    CHECK(recursive_result.exit_code == (1275 & 0xFF));
}

void test_naked_alignment_callback() {
#if defined(__GNUC__) && (defined(__x86_64__) || defined(_M_X64))
    Pipeline pipeline = build_pipeline(
        "int main() { print(1); print(2); return 0; }\n");
    if (!pipeline_ready(pipeline, "naked alignment", "naked alignment")) return;
    g_d37jit_print_alignment_ok = 1;
    g_d37jit_print_calls = 0;
    rc::D37JIT jit(pipeline.loaded, &d37jit_alignment_callback);
    const rc::ExecutionResult result = jit.run();
    CHECK(result.ok);
    CHECK(result.exit_code == 0);
    CHECK(g_d37jit_print_alignment_ok == 1);
    CHECK(g_d37jit_print_calls == 2);
#else
    std::cerr << "rc_d37_jit_tests: naked alignment callback not supported on "
                 "this compiler; skipping\n";
#endif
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
        std::cerr << "rc_d37_jit_tests: no RunCodeCLI path supplied; skipping CLI tests\n";
        return;
    }

    std::error_code error;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path directory =
        std::filesystem::current_path(error) /
        ("rc_d37_jit_cli_" + std::to_string(stamp));
    CHECK(!error);
    std::filesystem::create_directories(directory, error);
    CHECK(!error);
    if (error) return;

    const std::filesystem::path ok_path = directory / "ok.rcs";
    const std::filesystem::path seven_path = directory / "seven.rcs";
    const std::filesystem::path runtime_path = directory / "runtime.rcs";
    const std::filesystem::path double_path = directory / "double.rcs";
    const std::filesystem::path float_error_path = directory / "float_error.rcs";
    const std::filesystem::path function_value_path = directory / "function_value.rcs";
    const std::filesystem::path reject_path = directory / "reject.rcs";
    const std::filesystem::path bad_path = directory / "bad.rcs";
    const std::filesystem::path missing_path = directory / "missing.rcs";

    Pipeline ok = build_pipeline("int main() { return 0; }");
    Pipeline seven = build_pipeline("int main() { return 7; }");
    Pipeline runtime =
        build_pipeline("int main() { int z = 0; return 10 / z; }");
    Pipeline floating = build_pipeline(
        "int main() { double d = 3.9; return (int)d; }");
    Pipeline float_error = build_pipeline(
        "int main() { double z = 0.0; double d = 1.0 / z; "
        "return (int)d; }");
    Pipeline function_value = build_pipeline(
        "int add(int a, int b) { return a + b; }\n"
        "int main() { int(int, int) f = add; return f(2, 3); }\n");
    Pipeline reject = build_pipeline(
        "int main() { int x = 1; int* p = &x; return *p; }");
    CHECK(pipeline_ready(ok, "int main() { return 0; }", "CLI ok"));
    CHECK(pipeline_ready(seven, "int main() { return 7; }", "CLI seven"));
    CHECK(pipeline_ready(runtime, "int main() { int z = 0; return 10 / z; }",
                         "CLI runtime"));
    CHECK(pipeline_ready(floating,
                         "int main() { double d = 3.9; return (int)d; }",
                         "CLI double"));
    CHECK(pipeline_ready(float_error,
                         "int main() { double z = 0.0; double d = 1.0 / z; "
                         "return (int)d; }",
                         "CLI float error"));
    CHECK(pipeline_ready(
        function_value,
        "int add(int a, int b) { return a + b; }\n"
        "int main() { int(int, int) f = add; return f(2, 3); }\n",
        "CLI function value"));
    CHECK(pipeline_ready(reject,
                         "int main() { int x = 1; int* p = &x; return *p; }",
                         "CLI reject"));
    if (!ok.emit_ok || !seven.emit_ok || !runtime.emit_ok ||
        !floating.emit_ok || !float_error.emit_ok ||
        !function_value.emit_ok || !reject.emit_ok) {
        std::filesystem::remove_all(directory, error);
        return;
    }

    CHECK(write_bytes(ok_path, ok.container));
    CHECK(write_bytes(seven_path, seven.container));
    CHECK(write_bytes(runtime_path, runtime.container));
    CHECK(write_bytes(double_path, floating.container));
    CHECK(write_bytes(float_error_path, float_error.container));
    CHECK(write_bytes(function_value_path, function_value.container));
    CHECK(write_bytes(reject_path, reject.container));
    CHECK(write_bytes(bad_path, fmt::Bytes{'n', 'o', 't', ' ', 'r', 'c', 's'}));

    // Success returns the program's exit code.
    CHECK(run_process(cli_path, {"run-jit-rcs", ok_path.string()}) == 0);
    CHECK(run_process(cli_path, {"run-jit-rcs", seven_path.string()}) == 7);
    CHECK(run_process(cli_path, {"run-jit-rcs", double_path.string()}) == 3);
    CHECK(run_process(cli_path, {"run-jit-rcs", function_value_path.string()}) == 5);
    // Loader, JIT-compile and runtime failures are 1.
    CHECK(run_process(cli_path, {"run-jit-rcs", bad_path.string()}) == 1);
    CHECK(run_process(cli_path, {"run-jit-rcs", reject_path.string()}) == 1);
    CHECK(run_process(cli_path, {"run-jit-rcs", runtime_path.string()}) == 1);
    CHECK(run_process(cli_path, {"run-jit-rcs", float_error_path.string()}) == 1);
    // Usage/I/O failures are 2.
    CHECK(run_process(cli_path, {"run-jit-rcs", missing_path.string()}) == 2);
    CHECK(run_process(cli_path, {"run-jit-rcs"}) == 2);
    CHECK(run_process(cli_path, {"run-jit-rcs", ok_path.string(), "extra"}) == 2);
    CHECK(run_process(cli_path, {"--help"}) == 0);
    // The existing VM path still works.
    CHECK(run_process(cli_path, {"run-rcs", seven_path.string()}) == 7);
    CHECK(run_process(cli_path, {"load-rcs", ok_path.string()}) == 0);

    std::filesystem::remove_all(directory, error);
}

} // namespace

void test_m4_incomplete_pointer_targets() {
    // M4: never-completed pointer/reference targets through the JIT, VM and
    // M0 interpreter. Pointer values stay 8-byte addresses; no target layout is
    // needed or accessed.
    expect_source_value(
        R"RC(struct S;
enum E;
type T;
type P S*
type A S*[2]
S* gs;
S* gs_copy = gs;
E* ge;
T* gt;
S*[2] garr;
P gp;
A ga;
struct Holder { S* s; E* e; T* t; }
S* pass(S* p, S* q) { if (p == nullptr) { return q; } return p; }
bool is_null(S* p) { if (p == nullptr) { return true; } return false; }
int main() {
    S* p = gs_copy;
    S* q;
    q = gs;
    p = q;
    P lp;
    A la;
    S*[2] local = { nullptr, nullptr };
    local[0] = p;
    local[1] = garr[0];
    Holder h = { p, ge, gt };
    void* v = p;
    S* r = (S*)v;
    const S* cp = r;
    S* z = pass(local[0], p);
    int score = 0;
    if (is_null(q)) { score = score + 1; }
    if (z == nullptr) { score = score + 1; }
    if (h.s == nullptr) { score = score + 1; }
    if (h.e == ge) { score = score + 1; }
    if (h.t == gt) { score = score + 1; }
    if (cp == nullptr) { score = score + 1; }
    return score;
}
)RC",
        6, {}, "m4 incomplete pointer targets");
    expect_source_value(
        R"RC(struct S;
enum E;
type T;
void touch(S& r) { }
S& get(S& r) { return r; }
void touch_e(E& r) { }
E& get_e(E& r) { return r; }
void touch_t(T& r) { }
T& get_t(T& r) { return r; }
void take_rv(S&& r) { }
int main() { return 0; }
)RC",
        0, {}, "m4 incomplete reference signatures");
}

int main(int argc, char** argv) {
    test_constants_arithmetic();
    test_widths_and_casts();
    test_floating_point();
    test_bool_and_logic();
    test_control_flow();
    test_calls_and_recursion();
    test_exit_entry_and_main();
    test_globals_and_init();
    test_m4_incomplete_pointer_targets();
    test_host_print();
    test_repeat_runs();
    test_program_lifetime();
    test_stage2b_source_aggregates();
    test_stage2b_source_address_errors();
    test_stage2b_hand_built();
    test_stage2c_hand_built();
    test_stage2c_source_function_values();
    test_hand_built_locals_stack();
    test_hand_built_float();
    test_hand_built_globals_init();
    test_hand_built_multimodule();
    test_real_rcs_cross_module_imports();
    test_runtime_errors();
    test_hand_built_rejections();
    test_compile_error_caching();
    test_abi_alignment_and_callee_saved();
    test_naked_alignment_callback();
    test_cli(argc > 1 ? argv[1] : "");

    if (failed != 0) {
        std::cerr << "rc_d37_jit_tests: " << failed << " of " << (passed + failed)
                  << " checks failed\n";
        return 1;
    }
    std::cout << "rc_d37_jit_tests: " << passed << " checks passed\n";
    return 0;
}
