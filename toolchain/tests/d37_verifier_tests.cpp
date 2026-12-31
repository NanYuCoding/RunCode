// D37 pre-execution verifier tests.
//
// Self-contained: no test framework.  The first half sweeps every positive
// (run + check) row of the M0 conformance manifest through the real chain
// Compiler -> D17 RCIF1 -> D37 -> RCS1 -> loader and verifies the loaded
// program with verify_loaded_program().  The second half builds loader-shaped
// LoadedProgram values by hand (including imported cross-module providers) to
// cover the verifier's positive rules and each required invalid-input class:
// malformed CFG/jumps, stack underflow/merge mismatch, local/global/constant
// type errors, arithmetic/float/bool/convert errors, aggregate size/field/elem
// errors, pointer/reference/load/store type errors, direct/indirect
// call/import arity and type errors, LOAD_FUNC/CALL_INDIRECT signature errors,
// bad init refs/global types, unsupported/invalid type metadata, unknown or
// unsupported opcodes, and flags/aux.

#include "rc/backend/d37_backend.hpp"
#include "rc/backend/d37_verifier.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/isa.hpp"
#include "rc/format/rcif.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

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
// Real-chain sweep helpers
// ---------------------------------------------------------------------------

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

struct RealPipeline {
    rc::Program program;
    rcif::RcifFile file;
    backend::D37Module module;
    fmt::Bytes container;
    backend::LoadedProgram loaded;
    rc::Diagnostics diagnostics;
    bool ok = false;
};

RealPipeline build_real(const std::string& source, bool require_main) {
    RealPipeline result;
    rc::Compiler compiler;
    rc::HostTable hosts = compiler.hosts();
    result.ok = compiler.compile(source, result.program, result.diagnostics,
                                 require_main);
    if (result.ok) {
        result.ok = rc::lower_to_rcif(result.program, hosts, result.file,
                                      result.diagnostics);
    }
    if (result.ok) {
        result.ok = backend::lower_to_d37(result.file, result.module,
                                          result.diagnostics);
    }
    if (result.ok) {
        result.ok = backend::emit_rcs_container(result.module, result.container,
                                                result.diagnostics);
    }
    if (result.ok) {
        result.ok = backend::load_and_link_rcs(result.container, result.loaded,
                                               result.diagnostics);
    }
    return result;
}

int sweep_manifest(const std::filesystem::path& manifest_path) {
    std::ifstream manifest(manifest_path);
    if (!manifest) {
        std::cerr << "cannot open manifest: " << manifest_path << '\n';
        ++failed;
        return -1;
    }
    const std::filesystem::path base_dir = manifest_path.parent_path();
    int run_rows = 0;
    int check_rows = 0;
    int verified = 0;
    int load_ok = 0;
    std::string line;
    int line_number = 0;
    while (std::getline(manifest, line)) {
        ++line_number;
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> fields = split_tabs(line);
        if (fields.size() != 4) continue;
        const std::string& file_name = fields[1];
        const std::string& mode = fields[2];
        if (mode != "run" && mode != "check") continue;
        if (mode == "run") {
            ++run_rows;
        } else {
            ++check_rows;
        }
        bool read_ok = false;
        const std::string source =
            read_file(base_dir / file_name, read_ok);
        if (!read_ok) {
            std::cerr << "[FAIL] manifest line " << line_number
                      << ": cannot open " << file_name << '\n';
            ++failed;
            continue;
        }
        RealPipeline pipeline = build_real(source, mode == "run");
        if (!pipeline.ok) {
            std::cerr << "[FAIL] " << fields[0] << " " << file_name
                      << ": pipeline failed:\n"
                      << pipeline.diagnostics.format(file_name) << '\n';
            ++failed;
            continue;
        }
        ++load_ok;
        rc::Diagnostics verify_diagnostics;
        if (!backend::verify_loaded_program(pipeline.loaded,
                                            verify_diagnostics)) {
            std::cerr << "[FAIL] " << fields[0] << " " << file_name
                      << ": verifier rejected a real-chain positive:\n"
                      << verify_diagnostics.format(file_name) << '\n';
            ++failed;
        } else if (verify_diagnostics.has_errors()) {
            std::cerr << "[FAIL] " << fields[0] << " " << file_name
                      << ": successful verification appended diagnostics\n";
            ++failed;
        } else {
            ++verified;
        }
    }
    std::cout << "real-chain positives: " << verified << "/"
              << (run_rows + check_rows) << " verified (run=" << run_rows
              << ", check=" << check_rows << ", loaded=" << load_ok << ")\n";
    return verified == run_rows + check_rows ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Hand-built loader-shaped program builder
// ---------------------------------------------------------------------------

RCSInstr instr(RCSOpcode opcode, std::uint32_t a = 0, std::uint32_t b = 0,
               std::uint8_t flags = 0, std::uint16_t aux = 0) {
    return fmt::rcs_make_instr(opcode, flags, aux, a, b);
}

class ModuleBuilder {
public:
    explicit ModuleBuilder(std::uint32_t module_index = 0,
                           std::uint32_t module_id = 1)
        : module_index_(module_index) {
        module_.module_index = module_index;
        module_.container_index = module_index;
        module_.module_id = module_id;
    }

    backend::LoadedModule& module() { return module_; }
    const backend::LoadedModule& module() const { return module_; }
    backend::LoadedProgram program() {
        backend::LoadedProgram program;
        program.modules.push_back(take_module());
        program.init_order.push_back(module_index_);
        return program;
    }
    backend::LoadedModule take_module() {
        module_.module_index = module_index_;
        for (backend::LoadedFunction& function : module_.functions) {
            function.module_index = module_index_;
        }
        for (backend::LoadedGlobal& global : module_.globals) {
            global.module_index = module_index_;
        }
        for (backend::LoadedSymbol& symbol : module_.symbols) {
            symbol.module_index = module_index_;
        }
        for (backend::LoadedImport& import : module_.imports) {
            import.module_index = module_index_;
        }
        backend::LoadedModule moved = std::move(module_);
        module_ = backend::LoadedModule{};
        module_.module_index = module_index_;
        module_.container_index = module_index_;
        return moved;
    }

    std::uint32_t add_type(rcif::TypeKind kind, std::uint16_t flags = 0) {
        rcif::TypeRecord record;
        record.type_id = static_cast<std::uint64_t>(module_.types.types.size()) + 1;
        record.kind = kind;
        record.flags = flags;
        module_.types.add(record);
        return static_cast<std::uint32_t>(record.type_id);
    }
    std::uint32_t add_void_type() { return add_type(rcif::TypeKind::Void); }
    std::uint32_t add_bool_type() { return add_type(rcif::TypeKind::Bool); }
    std::uint32_t add_int_type() { return add_type(rcif::TypeKind::Int); }
    std::uint32_t add_uint_type() {
        return add_type(rcif::TypeKind::Int, rcif::kTypeFlagUnsigned);
    }
    std::uint32_t add_long_type() { return add_type(rcif::TypeKind::Long); }
    std::uint32_t add_float_type() { return add_type(rcif::TypeKind::Float); }
    std::uint32_t add_double_type() { return add_type(rcif::TypeKind::Double); }
    std::uint32_t add_char_type() { return add_type(rcif::TypeKind::Char); }

    std::uint32_t add_pointer_type(std::uint32_t pointee) {
        const std::uint32_t id =
            static_cast<std::uint32_t>(module_.types.types.size()) + 1;
        rcif::TypeRecord record;
        record.type_id = id;
        record.kind = rcif::TypeKind::Pointer;
        record.base_type_id = pointee;
        module_.types.add(record);
        return id;
    }
    std::uint32_t add_reference_type(std::uint32_t target,
                                     bool rvalue = false) {
        const std::uint32_t id =
            static_cast<std::uint32_t>(module_.types.types.size()) + 1;
        rcif::TypeRecord record;
        record.type_id = id;
        record.kind = rvalue ? rcif::TypeKind::RvalueReference
                             : rcif::TypeKind::Reference;
        record.base_type_id = target;
        module_.types.add(record);
        return id;
    }
    std::uint32_t add_array_type(std::uint32_t element,
                                 const std::vector<std::uint64_t>& bounds) {
        const std::uint32_t id =
            static_cast<std::uint32_t>(module_.types.types.size()) + 1;
        rcif::TypeRecord record;
        record.type_id = id;
        record.kind = rcif::TypeKind::Array;
        record.base_type_id = element;
        record.array_bounds = bounds;
        module_.types.add(record);
        return id;
    }
    std::uint32_t add_array_no_bounds(std::uint32_t element) {
        return add_array_type(element, {});
    }
    std::uint32_t add_zero_array(std::uint32_t element) {
        return add_array_type(element, {0});
    }
    std::uint32_t add_struct_type(const std::vector<std::uint32_t>& fields,
                                  std::uint32_t base = 0,
                                  rcif::TypeKind kind = rcif::TypeKind::Struct,
                                  std::uint16_t flags = 0,
                                  bool add_method_item = false,
                                  std::uint32_t method_type = 0) {
        const std::uint32_t id =
            static_cast<std::uint32_t>(module_.types.types.size()) + 1;
        rcif::TypeRecord record;
        record.type_id = id;
        record.kind = kind;
        record.flags = flags;
        record.base_type_id = base;
        for (std::uint32_t field : fields) {
            rcif::TypeItem item;
            item.role = rcif::TypeItemRole::Field;
            item.type_id = field;
            record.items.push_back(item);
        }
        if (add_method_item) {
            rcif::TypeItem item;
            item.role = rcif::TypeItemRole::Method;
            item.type_id = method_type;
            record.items.push_back(item);
        }
        module_.types.add(record);
        return id;
    }
    std::uint32_t add_enum_type(std::uint32_t base = 0,
                                std::uint16_t flags = 0) {
        const std::uint32_t id =
            static_cast<std::uint32_t>(module_.types.types.size()) + 1;
        rcif::TypeRecord record;
        record.type_id = id;
        record.kind = rcif::TypeKind::Enum;
        record.base_type_id = base;
        record.flags = flags;
        module_.types.add(record);
        return id;
    }
    std::uint32_t add_nominal_type(std::uint32_t base) {
        const std::uint32_t id =
            static_cast<std::uint32_t>(module_.types.types.size()) + 1;
        rcif::TypeRecord record;
        record.type_id = id;
        record.kind = rcif::TypeKind::Nominal;
        record.base_type_id = base;
        module_.types.add(record);
        return id;
    }
    std::uint32_t add_function_type(std::uint32_t return_type,
                                    const std::vector<std::uint32_t>& params,
                                    bool method = false) {
        const std::uint32_t id =
            static_cast<std::uint32_t>(module_.types.types.size()) + 1;
        rcif::TypeRecord record;
        record.type_id = id;
        record.kind = method ? rcif::TypeKind::Method : rcif::TypeKind::Function;
        rcif::TypeItem ret;
        ret.role = rcif::TypeItemRole::Return;
        ret.type_id = return_type;
        record.items.push_back(ret);
        for (std::uint32_t param : params) {
            rcif::TypeItem item;
            item.role = rcif::TypeItemRole::Parameter;
            item.type_id = param;
            record.items.push_back(item);
        }
        module_.types.add(record);
        return id;
    }

    std::uint32_t add_const_i64(std::uint32_t type_ref, std::int64_t value) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_i64(
            static_cast<std::uint64_t>(index), type_ref, value));
        return index;
    }
    std::uint32_t add_const_u64(std::uint32_t type_ref, std::uint64_t value) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_u64(
            static_cast<std::uint64_t>(index), type_ref, value));
        return index;
    }
    std::uint32_t add_const_f64(std::uint32_t type_ref, double value) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_f64(
            static_cast<std::uint64_t>(index), type_ref, value));
        return index;
    }
    std::uint32_t add_const_null(std::uint32_t type_ref) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_null(
            static_cast<std::uint64_t>(index), type_ref));
        return index;
    }
    std::uint32_t add_const_string(std::uint32_t type_ref) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_string(
            static_cast<std::uint64_t>(index), type_ref, "text"));
        return index;
    }
    std::uint32_t add_const_bytes(std::uint32_t type_ref) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_bytes(
            static_cast<std::uint64_t>(index), type_ref,
            fmt::Bytes{1, 2, 3}));
        return index;
    }
    std::uint32_t add_const_typeref(std::uint32_t type_ref,
                                    std::uint64_t referenced) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.constants.constants.size());
        module_.constants.add(rcif::Constant::make_type_ref(
            static_cast<std::uint64_t>(index), type_ref, referenced));
        return index;
    }

    std::uint32_t add_global(std::uint32_t type_id,
                             rcif::GlobalInitKind kind =
                                 rcif::GlobalInitKind::Zero,
                             std::uint64_t init_ref = 0) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.globals.size());
        backend::LoadedGlobal global;
        global.module_index = module_index_;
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
    void add_init_function(std::uint32_t function_index) {
        module_.init_functions.push_back(function_index);
    }

    std::uint32_t add_function(const std::vector<RCSInstr>& code,
                               std::uint32_t return_type,
                               const std::vector<std::uint32_t>& params,
                               std::uint32_t max_locals,
                               std::uint32_t max_stack,
                               const std::string& name) {
        const std::uint32_t signature =
            add_function_type(return_type, params);
        return add_function_full(code, return_type,
                                 static_cast<std::uint32_t>(params.size()),
                                 max_locals, max_stack, name, signature);
    }
    std::uint32_t add_hidden_init(const std::vector<RCSInstr>& code,
                                  std::uint32_t max_locals,
                                  std::uint32_t max_stack) {
        return add_function_full(code, 0, 0, max_locals, max_stack, "", 0);
    }
    std::uint32_t add_function_full(const std::vector<RCSInstr>& code,
                                    std::uint32_t return_type,
                                    std::uint32_t parameter_count,
                                    std::uint32_t max_locals,
                                    std::uint32_t max_stack,
                                    const std::string& name,
                                    std::uint32_t signature_type_id,
                                    bool local_symbol = false) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.functions.size());
        backend::LoadedFunction function;
        function.module_index = module_index_;
        function.function_index = index;
        function.module_id = module_.module_id;
        function.symbol_id =
            name.empty() ? 0 : static_cast<std::uint32_t>(index) + 1;
        function.return_type_id = return_type;
        function.parameter_count = parameter_count;
        function.max_locals = max_locals;
        function.max_stack = max_stack;
        function.hidden_init = name.empty();
        function.code = code;
        module_.functions.push_back(function);
        if (!name.empty()) {
            add_symbol_for_function(index, name, signature_type_id,
                                    local_symbol);
        }
        return index;
    }
    void add_symbol_for_function(std::uint32_t function_index,
                                 const std::string& name,
                                 std::uint32_t signature_type_id,
                                 bool local_symbol = false) {
        backend::LoadedSymbol symbol;
        symbol.module_index = module_index_;
        symbol.symbol_index =
            static_cast<std::uint32_t>(module_.symbols.size());
        symbol.name = name;
        symbol.kind = fmt::RcsSymbolKind::Func;
        symbol.binding = local_symbol ? fmt::RcsSymbolBinding::Local
                                      : fmt::RcsSymbolBinding::Global;
        symbol.type_id = signature_type_id;
        symbol.has_definition = true;
        symbol.definition_index = function_index;
        module_.symbols.push_back(symbol);
    }
    std::uint32_t add_import(const std::string& name,
                             backend::LoadedImportResolution resolution,
                             std::uint32_t expected_type,
                             std::uint32_t provider_module = backend::kLoadedNoIndex,
                             std::uint32_t provider_function = backend::kLoadedNoIndex) {
        const std::uint32_t index =
            static_cast<std::uint32_t>(module_.imports.size());
        backend::LoadedImport import;
        import.module_index = module_index_;
        import.import_index = index;
        import.name = name;
        import.kind = fmt::RcsImportKind::Func;
        import.expected_type = expected_type;
        import.resolution = resolution;
        import.provider_module_index = provider_module;
        import.provider_function = provider_function;
        module_.imports.push_back(import);
        return index;
    }

private:
    std::uint32_t module_index_ = 0;
    backend::LoadedModule module_;
};

backend::LoadedProgram assemble(std::vector<backend::LoadedModule> modules,
                                std::vector<std::uint32_t> init_order = {}) {
    backend::LoadedProgram program;
    program.modules = std::move(modules);
    if (init_order.empty()) {
        for (std::uint32_t i = 0;
             i < static_cast<std::uint32_t>(program.modules.size()); ++i) {
            init_order.push_back(i);
        }
    }
    program.init_order = std::move(init_order);
    return program;
}

struct Fixture {
    ModuleBuilder builder;
    std::uint32_t void_type = 0;
    std::uint32_t bool_type = 0;
    std::uint32_t int_type = 0;
    std::uint32_t long_type = 0;
    std::uint32_t float_type = 0;
    std::uint32_t double_type = 0;

    explicit Fixture(std::uint32_t module_index = 0,
                     std::uint32_t module_id = 1)
        : builder(module_index, module_id) {
        void_type = builder.add_void_type();
        bool_type = builder.add_bool_type();
        int_type = builder.add_int_type();
        long_type = builder.add_long_type();
        float_type = builder.add_float_type();
        double_type = builder.add_double_type();
    }
};

// ---------------------------------------------------------------------------
// Verification helpers
// ---------------------------------------------------------------------------

bool verify_ok(const backend::LoadedProgram& program, const char* label) {
    rc::Diagnostics diagnostics;
    const bool ok = backend::verify_loaded_program(program, diagnostics);
    if (!ok) {
        std::cerr << "[FAIL] " << label << ": expected verification success:\n"
                  << diagnostics.format("<verify>") << '\n';
    } else if (diagnostics.has_errors()) {
        std::cerr << "[FAIL] " << label
                  << ": success appended diagnostics:\n"
                  << diagnostics.format("<verify>") << '\n';
    }
    CHECK(ok);
    CHECK(!diagnostics.has_errors());
    return ok;
}

bool verify_bad(const backend::LoadedProgram& program, const char* label) {
    rc::Diagnostics diagnostics;
    const bool ok = backend::verify_loaded_program(program, diagnostics);
    if (ok) {
        std::cerr << "[FAIL] " << label
                  << ": expected verification failure, but it succeeded\n";
    } else if (!diagnostics.has_errors()) {
        std::cerr << "[FAIL] " << label
                  << ": failure appended no diagnostics\n";
    } else if (diagnostics.entries().front().code != "E_D37_VERIFY") {
        std::cerr << "[FAIL] " << label << ": failure used code "
                  << diagnostics.entries().front().code
                  << " instead of E_D37_VERIFY\n";
    }
    CHECK(!ok);
    CHECK(diagnostics.has_errors());
    if (diagnostics.has_errors()) {
        CHECK(diagnostics.entries().front().code == "E_D37_VERIFY");
    }
    return ok;
}

backend::LoadedProgram constant_main(std::int64_t value,
                                     std::uint32_t max_stack = 1) {
    Fixture f;
    const std::uint32_t constant = f.builder.add_const_i64(f.int_type, value);
    f.builder.add_function(
        {instr(RCSOpcode::PUSH_CONST, constant, f.int_type),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, {}, 0, max_stack, "main");
    return f.builder.program();
}

// ---------------------------------------------------------------------------
// Positive hand-built programs
// ---------------------------------------------------------------------------

// M0 F1: the additive UNREACHABLE trap ends a path with no successor and an
// empty stack.  It is a valid terminator for a non-void function that can fall
// through, so the verifier must accept the shape the D17 lowering emits.
void test_positive_unreachable_trap() {
    {
        // Real chain: the D17 lowering emits the reachable UNREACHABLE for a
        // non-void fallthrough, the D37 backend maps it to opcode 68, and the
        // verifier accepts the resulting stream (the called path then reports
        // E_RUNTIME_NO_RETURN from VM/JIT/AOT).
        RealPipeline pipeline =
            build_real("int f() { } int main() { return f(); }", true);
        CHECK(pipeline.ok);
        if (pipeline.ok) {
            rc::Diagnostics diagnostics;
            CHECK(backend::verify_loaded_program(pipeline.loaded, diagnostics));
            CHECK(!diagnostics.has_errors());
        }
    }
    {
        Fixture f;
        f.builder.add_function({instr(RCSOpcode::UNREACHABLE)}, f.int_type, {},
                               0, 0, "fallthrough");
        const std::uint32_t zero =
            f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_ok(f.builder.program(), "reachable UNREACHABLE trap");
    }
    {
        // The same opcode is valid in a non-void entry: main may also fall
        // through the IR (the source-level main implicit 0 is lowered to RET,
        // so this is a hand-built IR shape).
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full({instr(RCSOpcode::UNREACHABLE)},
                                    f.int_type, 0, 0, 0, "main", sig);
        verify_ok(f.builder.program(), "UNREACHABLE in non-void entry");
    }
}

void test_positive_constants() {
    verify_ok(constant_main(0), "constant main");
    verify_ok(constant_main(42), "constant main 42");
}

void test_positive_direct_call() {
    Fixture f;
    const std::uint32_t sig =
        f.builder.add_function_type(f.int_type, {f.int_type, f.int_type});
    const std::uint32_t add = f.builder.add_function_full(
        {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
         instr(RCSOpcode::LOAD_LOCAL, 1, f.int_type),
         instr(RCSOpcode::ADD, 0, 0, fmt::kRcsFlagSigned),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, 2, 2, 2, "add", sig);
    const std::uint32_t a = f.builder.add_const_i64(f.int_type, 2);
    const std::uint32_t b = f.builder.add_const_i64(f.int_type, 3);
    f.builder.add_function(
        {instr(RCSOpcode::PUSH_CONST, a, f.int_type),
         instr(RCSOpcode::PUSH_CONST, b, f.int_type),
         instr(RCSOpcode::CALL, add, 2), instr(RCSOpcode::RET, f.int_type)},
        f.int_type, {}, 0, 3, "main");
    verify_ok(f.builder.program(), "direct CALL with matching signature");
}

void test_positive_indirect_call() {
    Fixture f;
    const std::uint32_t sig =
        f.builder.add_function_type(f.int_type, {f.int_type, f.int_type});
    const std::uint32_t add = f.builder.add_function_full(
        {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
         instr(RCSOpcode::LOAD_LOCAL, 1, f.int_type),
         instr(RCSOpcode::ADD, 0, 0, fmt::kRcsFlagSigned),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, 2, 2, 2, "add", sig);
    const std::uint32_t a = f.builder.add_const_i64(f.int_type, 2);
    const std::uint32_t b = f.builder.add_const_i64(f.int_type, 3);
    f.builder.add_function(
        {instr(RCSOpcode::LOAD_FUNC, add, sig),
         instr(RCSOpcode::PUSH_CONST, a, f.int_type),
         instr(RCSOpcode::PUSH_CONST, b, f.int_type),
         instr(RCSOpcode::CALL_INDIRECT, 0, 2),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, {}, 0, 3, "main");
    verify_ok(f.builder.program(), "LOAD_FUNC + CALL_INDIRECT valid");
}

void test_positive_floats_and_convert() {
    Fixture f;
    const std::uint32_t one = f.builder.add_const_f64(f.double_type, 1.0);
    const std::uint32_t two = f.builder.add_const_f64(f.double_type, 2.0);
    const std::uint32_t calc = f.builder.add_function(
        {instr(RCSOpcode::PUSH_CONST, one, f.double_type),
         instr(RCSOpcode::PUSH_CONST, two, f.double_type),
         instr(RCSOpcode::ADD, 0, 0, 0),
         instr(RCSOpcode::RET, f.double_type)},
        f.double_type, {}, 0, 2, "calc");
    f.builder.add_function(
        {instr(RCSOpcode::CALL, calc, 0),
         instr(RCSOpcode::CONVERT, f.int_type, f.double_type),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, {}, 0, 2, "main");
    verify_ok(f.builder.program(), "floating arithmetic and CONVERT");
}

void test_positive_addresses() {
    {
        Fixture f;
        const std::uint32_t int_ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t value = f.builder.add_const_i64(f.int_type, 42);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, value, f.int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, int_ptr),
             instr(RCSOpcode::STORE_IND, 0, f.int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, int_ptr),
             instr(RCSOpcode::LOAD_IND, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 1, 2, "main");
        verify_ok(f.builder.program(), "local address/load/store");
    }
    {
        Fixture f;
        const std::uint32_t struct_type =
            f.builder.add_struct_type({f.int_type, f.int_type});
        const std::uint32_t struct_ptr =
            f.builder.add_pointer_type(struct_type);
        const std::uint32_t value = f.builder.add_const_i64(f.int_type, 7);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, value, f.int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, struct_ptr),
             instr(RCSOpcode::FIELD_ADDR, 0, struct_type),
             instr(RCSOpcode::STORE_IND, 0, f.int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, struct_ptr),
             instr(RCSOpcode::FIELD_ADDR, 0, struct_type),
             instr(RCSOpcode::LOAD_IND, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 1, 2, "main");
        verify_ok(f.builder.program(), "struct FIELD_ADDR + load/store");
    }
    {
        Fixture f;
        const std::uint32_t array_type =
            f.builder.add_array_type(f.int_type, {3});
        const std::uint32_t array_ptr = f.builder.add_pointer_type(array_type);
        const std::uint32_t value = f.builder.add_const_i64(f.int_type, 9);
        const std::uint32_t index = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, value, f.int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, array_ptr),
             instr(RCSOpcode::PUSH_CONST, index, f.int_type),
             instr(RCSOpcode::ELEM_ADDR, 4, f.int_type),
             instr(RCSOpcode::STORE_IND, 0, f.int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, array_ptr),
             instr(RCSOpcode::PUSH_CONST, index, f.int_type),
             instr(RCSOpcode::ELEM_ADDR, 4, f.int_type),
             instr(RCSOpcode::LOAD_IND, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 1, 3, "main");
        verify_ok(f.builder.program(), "array ELEM_ADDR + load/store");
    }
}

void test_positive_aggregates() {
    Fixture f;
    const std::uint32_t pair =
        f.builder.add_struct_type({f.int_type, f.long_type}); // 16 bytes
    const std::uint32_t make = f.builder.add_function(
        {instr(RCSOpcode::PUSH_NULL, 0, pair),
         instr(RCSOpcode::RET, pair)},
        pair, {}, 0, 2, "make");
    f.builder.add_function(
        {instr(RCSOpcode::CALL, make, 0), instr(RCSOpcode::POP, 0, pair),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, {}, 0, 2, "main");
    // The CALL result is the aggregate, POP discards it, but main still needs
    // an int return value: reorder so the int is produced after the POP.
    f.builder.module().functions.back().code = {
        instr(RCSOpcode::CALL, make, 0), instr(RCSOpcode::POP, 0, pair)};
    const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
    f.builder.module().functions.back().code.push_back(
        instr(RCSOpcode::PUSH_CONST, zero, f.int_type));
    f.builder.module().functions.back().code.push_back(
        instr(RCSOpcode::RET, f.int_type));
    verify_ok(f.builder.program(), "aggregate CALL/POP result");
}

void test_positive_globals() {
    Fixture f;
    f.builder.add_global(f.int_type, rcif::GlobalInitKind::Zero);
    const std::uint32_t constant = f.builder.add_const_i64(f.int_type, 5);
    f.builder.add_global(f.int_type, rcif::GlobalInitKind::Const, constant);
    const std::uint32_t hidden = f.builder.add_hidden_init(
        {instr(RCSOpcode::RET_VOID)}, 0, 0);
    f.builder.add_global(f.int_type, rcif::GlobalInitKind::Function, hidden);
    f.builder.add_init_function(hidden);
    const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
    f.builder.add_function(
        {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, {}, 0, 1, "main");
    verify_ok(f.builder.program(), "Zero/Const/Function global init");
}

void test_positive_host_print_and_imports() {
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        f.builder.add_import("host::print",
                             backend::LoadedImportResolution::UnresolvedHost,
                             sig);
        const std::uint32_t value = f.builder.add_const_i64(f.int_type, 5);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, value, f.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_ok(f.builder.program(), "CALL_EXT unresolved host::print");
    }
    {
        // Module 0 imports one function from module 1.
        Fixture f0(0, 1);
        Fixture f1(1, 2);
        const std::uint32_t sig0 =
            f0.builder.add_function_type(f0.int_type, {f0.int_type});
        const std::uint32_t sig1 =
            f1.builder.add_function_type(f1.int_type, {f1.int_type});
        const std::uint32_t provider = f1.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f1.int_type),
             instr(RCSOpcode::RET, f1.int_type)},
            f1.int_type, 1, 1, 1, "id", sig1);
        f0.builder.add_import("module2::id",
                              backend::LoadedImportResolution::ResolvedSymbol,
                              sig0, 1, provider);
        const std::uint32_t value = f0.builder.add_const_i64(f0.int_type, 3);
        f0.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, value, f0.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f0.int_type)},
            f0.int_type, {}, 0, 1, "main");
        backend::LoadedProgram program =
            assemble({f0.builder.take_module(), f1.builder.take_module()},
                     {1, 0});
        verify_ok(program, "resolved cross-module CALL_EXT");
    }
}

void test_positive_function_values() {
    Fixture f;
    const std::uint32_t sig =
        f.builder.add_function_type(f.int_type, {f.int_type});
    const std::uint32_t add = f.builder.add_function_full(
        {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, 1, 1, 1, "add", sig);
    const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
    const std::uint32_t takes = f.builder.add_function(
        {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, {sig}, 1, 1, "takes");
    f.builder.add_function(
        {instr(RCSOpcode::LOAD_FUNC, add, sig),
         instr(RCSOpcode::CALL, takes, 1),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, {}, 0, 1, "main");
    verify_ok(f.builder.program(), "function-typed parameter");
}

// ---------------------------------------------------------------------------
// Negative: CFG
// ---------------------------------------------------------------------------

void test_cfg_errors() {
    Fixture f;
    f.builder.add_function({instr(RCSOpcode::NOP)}, f.int_type, {}, 0, 0,
                           "main");
    verify_bad(f.builder.program(), "function falls off the end");

    {
        Fixture g;
        g.builder.add_function(
            {instr(RCSOpcode::JMP, 5), instr(RCSOpcode::RET, g.int_type)},
            g.int_type, {}, 0, 0, "main");
        verify_bad(g.builder.program(), "jump target outside the function");
    }
    {
        Fixture g;
        g.builder.add_function({instr(RCSOpcode::JZ, 0)}, g.int_type, {}, 0, 0,
                               "main");
        verify_bad(g.builder.program(),
                   "conditional branch at end (falls off)");
    }
    {
        Fixture g;
        g.builder.add_function(
            {instr(RCSOpcode::JMP, 0), instr(RCSOpcode::RET, g.int_type)},
            g.int_type, {}, 0, 0, "main");
        verify_bad(g.builder.program(), "unreachable instruction");
    }
    {
        Fixture g;
        g.builder.add_function({}, g.int_type, {}, 0, 0, "main");
        verify_bad(g.builder.program(), "empty function body");
    }
    {
        Fixture g;
        g.builder.add_function({instr(RCSOpcode::JMP, 0, 1)},
                               g.int_type, {}, 0, 0, "main");
        verify_bad(g.builder.program(), "jump with nonzero b operand");
    }
    {
        // One branch pushes a value, the other does not, then they meet.
        Fixture g;
        const std::uint32_t c0 = g.builder.add_const_i64(g.int_type, 0);
        const std::uint32_t c1 = g.builder.add_const_i64(g.int_type, 1);
        g.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c0, g.int_type),
             instr(RCSOpcode::JZ, 4),
             instr(RCSOpcode::PUSH_CONST, c1, g.int_type),
             instr(RCSOpcode::JMP, 5),
             instr(RCSOpcode::NOP),
             instr(RCSOpcode::RET, g.int_type)},
            g.int_type, {}, 0, 2, "main");
        verify_bad(g.builder.program(), "merge depth mismatch");
    }
    {
        // One branch pushes int, the other pushes bool.
        Fixture g;
        const std::uint32_t c0 = g.builder.add_const_i64(g.int_type, 0);
        const std::uint32_t c1 = g.builder.add_const_i64(g.int_type, 1);
        const std::uint32_t null_bool = g.builder.add_const_null(g.bool_type);
        g.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c0, g.int_type),
             instr(RCSOpcode::JZ, 4),
             instr(RCSOpcode::PUSH_CONST, c1, g.int_type),
             instr(RCSOpcode::JMP, 5),
             instr(RCSOpcode::PUSH_NULL, 0, g.bool_type),
             instr(RCSOpcode::POP, 0, g.int_type)},
            g.int_type, {}, 0, 2, "main");
        verify_bad(g.builder.program(), "merge type mismatch");
    }
    {
        Fixture g;
        const std::uint32_t c0 = g.builder.add_const_i64(g.int_type, 0);
        g.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c0, g.int_type),
             instr(RCSOpcode::JZ, 3), instr(RCSOpcode::NOP),
             instr(RCSOpcode::RET, g.int_type)},
            g.int_type, {}, 0, 1, "main");
        verify_bad(g.builder.program(), "branch condition is an integer");
    }
    {
        Fixture g;
        g.builder.add_function({instr(RCSOpcode::RET_VOID)}, g.int_type, {}, 0,
                               0, "main");
        verify_bad(g.builder.program(), "RET_VOID in non-void function");
    }
    {
        Fixture g;
        g.builder.add_function({instr(RCSOpcode::RET, g.void_type)},
                               g.void_type, {}, 0, 0, "main");
        verify_bad(g.builder.program(), "RET in void function");
    }
    {
        Fixture g;
        g.builder.add_function({instr(RCSOpcode::RET, g.int_type)}, g.int_type,
                               {}, 0, 0, "main");
        verify_bad(g.builder.program(), "RET with an empty stack");
    }
    {
        Fixture g;
        const std::uint32_t c0 = g.builder.add_const_i64(g.int_type, 0);
        g.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c0, g.int_type),
             instr(RCSOpcode::PUSH_CONST, c0, g.int_type),
             instr(RCSOpcode::RET, g.int_type)},
            g.int_type, {}, 0, 2, "main");
        verify_bad(g.builder.program(), "RET with two stack values");
    }
    {
        Fixture g;
        const std::uint32_t c0 = g.builder.add_const_i64(g.bool_type, 0);
        g.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c0, g.bool_type),
             instr(RCSOpcode::EXIT)},
            g.int_type, {}, 0, 1, "main");
        verify_bad(g.builder.program(), "EXIT with a non-integer code");
    }
}

// ---------------------------------------------------------------------------
// Negative: stack
// ---------------------------------------------------------------------------

void test_stack_errors() {
    {
        Fixture f;
        f.builder.add_function({instr(RCSOpcode::POP, 0, f.int_type)},
                               f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "POP underflow");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::ADD, 0, 0, fmt::kRcsFlagSigned),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "ADD underflow");
    }
    {
        Fixture f;
        f.builder.add_function({instr(RCSOpcode::DUP)}, f.int_type, {}, 0, 1,
                               "main");
        verify_bad(f.builder.program(), "DUP underflow");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::SWAP)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "SWAP underflow");
    }
    {
        Fixture f;
        const std::uint32_t pair =
            f.builder.add_struct_type({f.int_type, f.long_type});
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, pair),
             instr(RCSOpcode::POP, 0, pair),
             instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "aggregate overflow of max_stack");
    }
}

// ---------------------------------------------------------------------------
// Negative: locals, globals, constants
// ---------------------------------------------------------------------------

void test_local_global_const_errors() {
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.long_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "helper", sig);
        verify_bad(f.builder.program(),
                   "LOAD_LOCAL type differs from parameter type");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::STORE_LOCAL, 0, f.long_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 0, 1, 1, "helper", sig);
        verify_bad(f.builder.program(),
                   "one local slot accessed with two types");
    }
    {
        Fixture f;
        f.builder.add_global(f.long_type);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_GLOBAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "LOAD_GLOBAL type mismatch");
    }
    {
        Fixture f;
        f.builder.add_global(f.int_type);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::STORE_GLOBAL, 0, f.long_type),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "STORE_GLOBAL type mismatch");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.long_type),
             instr(RCSOpcode::RET, f.long_type)},
            f.long_type, {}, 0, 1, "helper");
        const std::uint32_t c0 = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "PUSH_CONST type disagrees with constant type");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_f64(f.double_type, 1.0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "F64 constant pushed as int");
    }
    {
        Fixture f;
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, 5, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "PUSH_CONST index out of range");
    }
    {
        Fixture f;
        f.builder.add_global(f.void_type);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "void global type");
    }
    {
        Fixture f;
        f.builder.add_global(999);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "global type outside TYPES");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::LOAD_LOCAL, 1, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 1, 1, "main");
        verify_bad(f.builder.program(), "local slot outside max_locals");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.void_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "PUSH_CONST with void type");
    }
}

// ---------------------------------------------------------------------------
// Negative: scalar/float/bool/convert rules
// ---------------------------------------------------------------------------

void test_scalar_errors() {
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.bool_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.bool_type),
             instr(RCSOpcode::PUSH_CONST, c, f.bool_type),
             instr(RCSOpcode::ADD, 0, 0, 0),
             instr(RCSOpcode::RET, f.bool_type)},
            f.bool_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "ADD on bool operands");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, ptr),
             instr(RCSOpcode::PUSH_NULL, 0, ptr),
             instr(RCSOpcode::ADD, 0, 0, 0),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "ADD on pointer operands");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.bool_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.bool_type),
             instr(RCSOpcode::NEG, 0, 0, 0),
             instr(RCSOpcode::RET, f.bool_type)},
            f.bool_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "NEG on bool");
    }
    {
        Fixture f;
        const std::uint32_t c =
            f.builder.add_const_f64(f.float_type, 1.5);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.float_type),
             instr(RCSOpcode::PUSH_CONST, c, f.float_type),
             instr(RCSOpcode::BAND, 0, 0, 0),
             instr(RCSOpcode::RET, f.float_type)},
            f.float_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "BAND on float operands");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_f64(f.double_type, 1.5);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.double_type),
             instr(RCSOpcode::PUSH_CONST, c, f.double_type),
             instr(RCSOpcode::MOD, 0, 0, 0),
             instr(RCSOpcode::RET, f.double_type)},
            f.double_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "floating-point MOD");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_f64(f.double_type, 1.5);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.double_type),
             instr(RCSOpcode::PUSH_CONST, c, f.double_type),
             instr(RCSOpcode::ADD, 0, 0, fmt::kRcsFlagSigned),
             instr(RCSOpcode::RET, f.double_type)},
            f.double_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "signed flag on floating ADD");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::ADD, 0, 0, 0),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(),
                   "missing signed flag on signed integer ADD");
    }
    {
        Fixture f;
        const std::uint32_t u = f.builder.add_uint_type();
        const std::uint32_t c = f.builder.add_const_u64(u, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, u),
             instr(RCSOpcode::PUSH_CONST, c, u),
             instr(RCSOpcode::ADD, 0, 0, fmt::kRcsFlagSigned),
             instr(RCSOpcode::RET, u)},
            u, {}, 0, 2, "main");
        verify_bad(f.builder.program(),
                   "signed flag on unsigned integer ADD");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::NOT, 0, 0, 0),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "NOT on int");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.bool_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.bool_type),
             instr(RCSOpcode::LT, 0, 0, 0),
             instr(RCSOpcode::RET, f.bool_type)},
            f.bool_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "relational comparison on bool");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        const std::uint32_t b = f.builder.add_const_i64(f.bool_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::PUSH_CONST, b, f.bool_type),
             instr(RCSOpcode::EQ, 0, 0, 0),
             instr(RCSOpcode::RET, f.bool_type)},
            f.bool_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "mixed int/bool equality");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        const std::uint32_t ptr = f.builder.add_pointer_type(f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CONVERT, ptr, f.int_type),
             instr(RCSOpcode::RET, ptr)},
            ptr, {}, 0, 1, "helper");
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, f.builder.add_const_i64(f.int_type, 0),
                   f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "CONVERT integer to pointer");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CONVERT, f.long_type, f.long_type),
             instr(RCSOpcode::RET, f.long_type)},
            f.long_type, {}, 0, 1, "helper");
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, f.builder.add_const_i64(f.int_type, 0),
                   f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "CONVERT declared source disagrees with stack value");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CONVERT, f.long_type, 0),
             instr(RCSOpcode::RET, f.long_type)},
            f.long_type, {}, 0, 1, "helper");
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, f.builder.add_const_i64(f.int_type, 0),
                   f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "CONVERT with missing source type id");
    }
    {
        Fixture f;
        f.builder.add_global(f.int_type);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::SHR, 0, 0, fmt::kRcsFlagSigned),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "shift with one operand");
    }
}

// ---------------------------------------------------------------------------
// Negative: aggregate/address/call/import/invariant/unsupported classes
// ---------------------------------------------------------------------------

void test_aggregate_errors() {
    {
        Fixture f;
        const std::uint32_t s =
            f.builder.add_struct_type({f.int_type, f.int_type});
        const std::uint32_t sp = f.builder.add_pointer_type(s);
        const std::uint32_t ptr = f.builder.add_pointer_type(f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ptr),
             instr(RCSOpcode::FIELD_ADDR, 0, s)},
            f.int_type, {}, 1, 1, "helper");
        verify_bad(f.builder.program(), "FIELD_ADDR field out of range");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ptr),
             instr(RCSOpcode::FIELD_ADDR, 0, f.int_type)},
            f.int_type, {}, 1, 1, "helper");
        verify_bad(f.builder.program(), "FIELD_ADDR owner is not a struct");
    }
    {
        Fixture f;
        const std::uint32_t s = f.builder.add_struct_type({f.long_type});
        const std::uint32_t sp = f.builder.add_pointer_type(s);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, sp),
             instr(RCSOpcode::FIELD_ADDR, 0, s),
             instr(RCSOpcode::POP, 0, sp)},
            f.int_type, {}, 1, 1, "helper");
        verify_bad(f.builder.program(), "FIELD_ADDR base type mismatch");
    }
    {
        Fixture f;
        const std::uint32_t arr =
            f.builder.add_array_type(f.int_type, {3});
        const std::uint32_t ap = f.builder.add_pointer_type(arr);
        const std::uint32_t index = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ap),
             instr(RCSOpcode::PUSH_CONST, index, f.int_type),
             instr(RCSOpcode::ELEM_ADDR, 8, f.int_type)},
            f.int_type, {}, 1, 2, "helper");
        verify_bad(f.builder.program(), "ELEM_ADDR stride mismatch");
    }
    {
        Fixture f;
        const std::uint32_t arr =
            f.builder.add_array_type(f.int_type, {3});
        const std::uint32_t ap = f.builder.add_pointer_type(arr);
        const std::uint32_t index = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ap),
             instr(RCSOpcode::PUSH_CONST, index, f.int_type),
             instr(RCSOpcode::ELEM_ADDR, 0, f.int_type)},
            f.int_type, {}, 1, 2, "helper");
        verify_bad(f.builder.program(), "ELEM_ADDR zero stride");
    }
    {
        Fixture f;
        const std::uint32_t arr =
            f.builder.add_array_type(f.long_type, {3});
        const std::uint32_t ap = f.builder.add_pointer_type(arr);
        const std::uint32_t index = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ap),
             instr(RCSOpcode::PUSH_CONST, index, f.int_type),
             instr(RCSOpcode::ELEM_ADDR, 4, f.int_type)},
            f.int_type, {}, 1, 2, "helper");
        verify_bad(f.builder.program(), "ELEM_ADDR element mismatch");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.long_type);
        const std::uint32_t index = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ptr),
             instr(RCSOpcode::PUSH_CONST, index, f.int_type),
             instr(RCSOpcode::ELEM_ADDR, 4, f.int_type)},
            f.int_type, {}, 1, 2, "helper");
        verify_bad(f.builder.program(),
                   "ELEM_ADDR pointer-to-long indexed as int");
    }
    {
        Fixture f;
        f.builder.add_array_no_bounds(f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::RET_VOID)}, f.void_type, {}, 0, 0, "main");
        verify_bad(f.builder.program(), "array type with no bounds");
    }
    {
        Fixture f;
        f.builder.add_zero_array(f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::RET_VOID)}, f.void_type, {}, 0, 0, "main");
        verify_bad(f.builder.program(), "zero-length array type");
    }
    {
        Fixture f;
        const std::uint32_t base =
            f.builder.add_struct_type({f.int_type});
        f.builder.add_struct_type({f.long_type}, base);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "struct inheritance");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_struct_type({f.int_type}, 0, rcif::TypeKind::Struct, 0,
                                  true, sig);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "struct contains a method item");
    }
    {
        Fixture f;
        f.builder.add_type(rcif::TypeKind::Struct, rcif::kTypeFlagVirtual);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "virtual type flag");
    }
    {
        Fixture f;
        f.builder.add_type(rcif::TypeKind::TypeParam);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "type parameter kind");
    }
}

void test_address_indirect_errors() {
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.long_type);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::LOCAL_ADDR, 0, ptr),
             instr(RCSOpcode::STORE_IND, 0, f.int_type)},
            f.int_type, {}, 1, 2, "helper");
        verify_bad(f.builder.program(),
                   "STORE_IND type differs from pointer pointee");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.long_type);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ptr),
             instr(RCSOpcode::LOAD_IND, 0, f.int_type)},
            f.int_type, {}, 1, 1, "helper");
        verify_bad(f.builder.program(),
                   "LOAD_IND type differs from pointer pointee");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_IND, 0, f.int_type)},
            f.int_type, {}, 0, 1, "helper");
        verify_bad(f.builder.program(), "LOAD_IND with empty stack");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::PUSH_NULL, 0, ptr),
             instr(RCSOpcode::LOAD_IND, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "LOAD_IND through a null address");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::PUSH_NULL, 0, ptr),
             instr(RCSOpcode::STORE_IND, 0, f.int_type)},
            f.int_type, {}, 0, 2, "helper");
        verify_bad(f.builder.program(), "STORE_IND through a null address");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.long_type);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ptr)},
            f.int_type, {}, 1, 1, "helper");
        verify_bad(f.builder.program(),
                   "LOCAL_ADDR pointee differs from local type");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.long_type);
        f.builder.add_global(f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::GLOBAL_ADDR, 0, ptr)},
            f.int_type, {}, 0, 1, "helper");
        verify_bad(f.builder.program(),
                   "GLOBAL_ADDR pointee differs from global type");
    }
    {
        Fixture f;
        const std::uint32_t bad =
            f.builder.add_type(rcif::TypeKind::Pointer);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, bad)},
            f.int_type, {}, 0, 1, "helper");
        verify_bad(f.builder.program(), "pointer type with no pointee");
    }
}

void test_call_errors() {
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t id = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "id", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL, id, 0),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "CALL arity mismatch");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {ptr});
        const std::uint32_t id = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, ptr),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "id", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL, id, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "CALL argument type mismatch");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL, 7, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "CALL function id out of range");
    }
    {
        // A function value with signature (int)->int passed to a parameter of
        // type Function(long)->int.
        Fixture f;
        const std::uint32_t sig_int =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t sig_long =
            f.builder.add_function_type(f.int_type, {f.long_type});
        const std::uint32_t other = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.long_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "other", sig_long);
        const std::uint32_t takes = f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {sig_int}, 1, 1, "takes");
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, other, sig_long),
             instr(RCSOpcode::CALL, takes, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "function value with wrong signature");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t id = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "id", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, id, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        (void)c;
        verify_bad(f.builder.program(), "LOAD_FUNC with non-function type id");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        const std::uint32_t sig2 =
            f.builder.add_function_type(f.long_type, {});
        const std::uint32_t id = f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 0, 0, 1, "id", sig);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, id, sig2),
             instr(RCSOpcode::POP, 0, f.long_type),
             instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "LOAD_FUNC signature disagrees with function signature");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t id = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "id", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::LOAD_FUNC, id, sig),
             instr(RCSOpcode::CALL_INDIRECT, 0, 0),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(),
                   "CALL_INDIRECT function value slot is an argument");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t id = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "id", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, id, sig),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_INDIRECT, 0, 2),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "CALL_INDIRECT argc mismatch");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t id = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "id", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, sig),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_INDIRECT, 0, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        (void)id;
        verify_bad(f.builder.program(),
                   "CALL_INDIRECT through a statically null function value");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_INDIRECT, 0, 0),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "CALL_INDIRECT with a non-function value");
    }
}

void test_import_errors() {
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        f.builder.add_import("host::other",
                             backend::LoadedImportResolution::UnresolvedHost,
                             sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "unbound host import");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        f.builder.add_import("module2::id",
                             backend::LoadedImportResolution::Unresolved, sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "unresolved import");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_EXT, 2, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        (void)sig;
        verify_bad(f.builder.program(), "CALL_EXT import id out of range");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t import = f.builder.add_import(
            "host::print", backend::LoadedImportResolution::UnresolvedHost, sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_EXT, import, 2),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "CALL_EXT argc mismatch");
    }
    {
        // host::print declared with a pointer parameter.
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {ptr});
        f.builder.add_import("host::print",
                             backend::LoadedImportResolution::UnresolvedHost,
                             sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "host::print with a non-scalar parameter");
    }
    {
        // Resolved import whose declared signature disagrees with the
        // provider.
        Fixture f0(0, 1);
        Fixture f1(1, 2);
        const std::uint32_t sig0 =
            f0.builder.add_function_type(f0.int_type, {f0.long_type});
        const std::uint32_t sig1 =
            f1.builder.add_function_type(f1.int_type, {f1.int_type});
        const std::uint32_t provider = f1.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f1.int_type),
             instr(RCSOpcode::RET, f1.int_type)},
            f1.int_type, 1, 1, 1, "id", sig1);
        f0.builder.add_import("module2::id",
                              backend::LoadedImportResolution::ResolvedSymbol,
                              sig0, 1, provider);
        const std::uint32_t c = f0.builder.add_const_i64(f0.int_type, 1);
        f0.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f0.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f0.int_type)},
            f0.int_type, {}, 0, 1, "main");
        backend::LoadedProgram program =
            assemble({f0.builder.take_module(), f1.builder.take_module()},
                     {0, 1});
        verify_bad(program, "resolved import signature mismatch");
    }
    {
        Fixture f0(0, 1);
        Fixture f1(1, 2);
        const std::uint32_t sig0 =
            f0.builder.add_function_type(f0.int_type, {f0.int_type});
        const std::uint32_t sig1 =
            f1.builder.add_function_type(f1.int_type, {f1.int_type});
        f1.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f1.int_type),
             instr(RCSOpcode::RET, f1.int_type)},
            f1.int_type, 1, 1, 1, "id", sig1);
        f0.builder.add_import("module2::id",
                              backend::LoadedImportResolution::ResolvedSymbol,
                              sig0, 1, 9);
        const std::uint32_t c = f0.builder.add_const_i64(f0.int_type, 1);
        f0.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f0.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f0.int_type)},
            f0.int_type, {}, 0, 1, "main");
        backend::LoadedProgram program =
            assemble({f0.builder.take_module(), f1.builder.take_module()},
                     {0, 1});
        verify_bad(program, "resolved import provider function out of range");
    }
}

void test_global_init_errors() {
    {
        Fixture f;
        f.builder.add_global(f.int_type, rcif::GlobalInitKind::Const, 9);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "Const init_ref out of range");
    }
    {
        Fixture f;
        const std::uint32_t s = f.builder.add_struct_type({f.int_type});
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_global(s, rcif::GlobalInitKind::Const, c);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "non-null constant initializer for an aggregate global");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        const std::uint32_t hidden = f.builder.add_hidden_init(
            {instr(RCSOpcode::RET_VOID)}, 0, 0);
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 0, 0, 1, "helper", sig);
        f.builder.add_global(f.int_type, rcif::GlobalInitKind::Function,
                             helper);
        f.builder.add_init_function(hidden);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "Function init_ref does not name the hidden init");
    }
    {
        Fixture f;
        f.builder.add_global(f.int_type, rcif::GlobalInitKind::Function, 9);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "Function init_ref out of range");
    }
    {
        Fixture f;
        f.builder.add_global(f.int_type, rcif::GlobalInitKind::Zero, 4);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "Zero init_ref nonzero");
    }
    {
        Fixture f;
        f.builder.add_global(f.int_type);
        f.builder.module().globals[0].flags = 1;
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "global static/thread-local flag");
    }
    {
        Fixture f;
        const std::uint32_t hidden = f.builder.add_hidden_init(
            {instr(RCSOpcode::RET_VOID)}, 0, 0);
        f.builder.add_global(f.int_type, rcif::GlobalInitKind::Function,
                             hidden);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "Function-initialized global missing from init list");
    }
    {
        Fixture f;
        const std::uint32_t hidden = f.builder.add_hidden_init(
            {instr(RCSOpcode::RET_VOID)}, 0, 0);
        f.builder.add_init_function(hidden);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "init list contains an unreferenced init function");
    }
    {
        Fixture f;
        const std::uint32_t hidden = f.builder.add_hidden_init(
            {instr(RCSOpcode::RET_VOID)}, 0, 0);
        f.builder.add_global(f.int_type, rcif::GlobalInitKind::Function,
                             hidden);
        f.builder.add_init_function(hidden);
        f.builder.add_init_function(hidden);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "duplicate init list entry");
    }
    {
        Fixture f;
        const std::uint32_t hidden = f.builder.add_hidden_init(
            {instr(RCSOpcode::RET_VOID)}, 0, 0);
        f.builder.add_global(f.int_type, rcif::GlobalInitKind::Function,
                             hidden);
        f.builder.add_init_function(hidden);
        backend::LoadedProgram program = f.builder.program();
        program.init_order.push_back(0);
        verify_bad(program, "init order lists a module twice");
    }
    {
        Fixture f;
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        backend::LoadedProgram program = f.builder.program();
        program.init_order.clear();
        verify_bad(program, "init order omits a selected module");
    }
}

void test_function_metadata_errors() {
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::RET_VOID)}, 0, 0, 0, 0, "", 0);
        f.builder.add_symbol_for_function(0, "hidden", sig);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "hidden init has a D39 symbol");
    }
    {
        Fixture f;
        f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::POP, 0, f.int_type),
             instr(RCSOpcode::RET_VOID)},
            0, 1, 1, 1, "", 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "hidden init takes a parameter");
    }
    {
        Fixture f;
        f.builder.add_hidden_init(
            {instr(RCSOpcode::RET, f.int_type)}, 0, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "hidden init has a return type");
    }
    {
        Fixture f;
        f.builder.add_hidden_init({instr(RCSOpcode::RET_VOID)}, 0, 0);
        f.builder.add_hidden_init({instr(RCSOpcode::RET_VOID)}, 0, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "two hidden init functions");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 0, 0, 1, "main", sig);
        f.builder.module().symbols.pop_back();
        verify_bad(f.builder.program(),
                   "symbol-bearing function has no D39 Func symbol");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.long_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 0, 0, 1, "main", sig);
        verify_bad(f.builder.program(),
                   "signature return differs from function header");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "main", sig);
        f.builder.module().functions[0].return_type_id = f.int_type;
        verify_bad(f.builder.program(),
                   "signature parameter count differs from function header");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            0, 0, 0, 1, "main", sig);
        verify_bad(f.builder.program(), "function return type id 0");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 0, 0, 1, "main", 0);
        f.builder.module().symbols[0].type_id = f.int_type;
        verify_bad(f.builder.program(),
                   "D39 Func signature is not a Function/Method record");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 0, 0, 1, "main", sig);
        f.builder.module().symbols[0].has_definition = false;
        verify_bad(f.builder.program(), "D39 Func symbol has no definition");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 0, 0, 1, "main", sig);
        f.builder.add_symbol_for_function(0, "main2", sig);
        verify_bad(f.builder.program(),
                   "two D39 Func symbols define one function");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 0, 0, 1, "main", sig);
        f.builder.module().functions[0].parameter_count = 1;
        verify_bad(f.builder.program(),
                   "parameter_count exceeds max_locals");
    }
    {
        // Entry candidate checks.
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "main", sig);
        verify_bad(f.builder.program(), "entry main takes a parameter");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.bool_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_NULL, 0, f.bool_type),
             instr(RCSOpcode::RET, f.bool_type)},
            f.bool_type, 0, 0, 1, "main", sig);
        verify_bad(f.builder.program(), "entry main returns bool");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.void_type, {});
        f.builder.add_function_full({instr(RCSOpcode::RET_VOID)},
                                    f.void_type, 0, 0, 0, "main", sig);
        verify_bad(f.builder.program(), "entry main returns void");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        for (int i = 0; i < 2; ++i) {
            f.builder.add_function_full(
                {instr(RCSOpcode::PUSH_CONST,
                       f.builder.add_const_i64(f.int_type, 0), f.int_type),
                 instr(RCSOpcode::RET, f.int_type)},
                f.int_type, 0, 0, 1, "main", sig);
        }
        verify_bad(f.builder.program(), "duplicate entry main");
    }
}

void test_unsupported_and_flags() {
    {
        Fixture f;
        f.builder.add_function(
            {fmt::rcs_make_raw_instr(255, 0, 0, 0, 0),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 0, "main");
        verify_bad(f.builder.program(), "unknown opcode byte");
    }
    {
        // M0 F1 UNREACHABLE trap: operands must be zero and the evaluation
        // stack must be empty.
        Fixture f;
        f.builder.add_function({instr(RCSOpcode::UNREACHABLE, 1, 0)},
                               f.int_type, {}, 0, 0, "main");
        verify_bad(f.builder.program(), "UNREACHABLE operand a");
    }
    {
        Fixture f;
        f.builder.add_function({instr(RCSOpcode::UNREACHABLE, 0, 1)},
                               f.int_type, {}, 0, 0, "main");
        verify_bad(f.builder.program(), "UNREACHABLE operand b");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::UNREACHABLE)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "UNREACHABLE with a non-empty evaluation stack");
    }
    const std::vector<RCSOpcode> unsupported = {
        RCSOpcode::CALL_METHOD, RCSOpcode::CALL_VIRTUAL,
        RCSOpcode::NEW_OBJECT,  RCSOpcode::NEW_ARRAY,
        RCSOpcode::LOAD_FIELD,  RCSOpcode::STORE_FIELD,
        RCSOpcode::LOAD_ELEM,   RCSOpcode::STORE_ELEM,
        RCSOpcode::TEMP_ADDR,   RCSOpcode::LOAD_STATIC,
        RCSOpcode::STORE_STATIC, RCSOpcode::STATIC_ADDR,
        RCSOpcode::STATIC_GUARD, RCSOpcode::STATIC_DONE,
        RCSOpcode::STATIC_FAIL, RCSOpcode::COPY,
        RCSOpcode::MOVE,        RCSOpcode::DESTROY,
        RCSOpcode::CHECK_NULL,  RCSOpcode::DELETE,
        RCSOpcode::SIZE_OF,
    };
    for (RCSOpcode opcode : unsupported) {
        Fixture f;
        f.builder.add_function(
            {instr(opcode), instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 0, "main");
        const std::string label =
            std::string("unsupported instruction ") +
            fmt::rcs_opcode_name(opcode);
        verify_bad(f.builder.program(), label.c_str());
    }
    for (std::uint8_t flags : {std::uint8_t{0x02}, std::uint8_t{0x04},
                               std::uint8_t{0x80}}) {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::ADD, 0, 0, flags),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "reserved/checked flag on ADD");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::ADD, 0, 0, fmt::kRcsFlagSigned, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "nonzero aux on ADD");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::ADD, 0, 0, fmt::kRcsFlagSigned),
             instr(RCSOpcode::NOP, 1, 0),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "NOP nonzero operand");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type, 1)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "RET nonzero b operand");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 1, f.int_type),
             instr(RCSOpcode::POP, 0, f.int_type),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "PUSH_NULL nonzero a operand");
    }
    {
        // Type-table structural failures.
        Fixture f;
        const std::uint32_t a = f.builder.add_int_type();
        f.builder.module().types.types.back().type_id =
            f.builder.module().types.types.front().type_id;
        (void)a;
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "duplicate type id");
    }
    {
        Fixture f;
        f.builder.module().types.types.front().type_id = 0;
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "reserved type id 0");
    }
    {
        Fixture f;
        f.builder.add_const_string(f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "string constant");
    }
    {
        Fixture f;
        f.builder.add_const_bytes(f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "bytes constant");
    }
    {
        Fixture f;
        f.builder.add_const_typeref(f.int_type, f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "type-reference constant");
    }
    {
        Fixture f;
        f.builder.add_reference_type(f.void_type);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "reference to void");
    }
    {
        Fixture f;
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        f.builder.module().types.types.front().flags =
            rcif::kTypeFlagThreadLocal;
        verify_bad(f.builder.program(), "thread-local type flag");
    }
}

void test_positive_ret_and_reference_conversions() {
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.long_type, {});
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 7);
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.long_type)},
            f.long_type, 0, 0, 1, "helper", sig);
        f.builder.add_function(
            {instr(RCSOpcode::CALL, helper, 0), instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_ok(f.builder.program(), "RET scalar conversion");
    }
    {
        Fixture f;
        const std::uint32_t rvref =
            f.builder.add_reference_type(f.int_type, true);
        const std::uint32_t sig = f.builder.add_function_type(rvref, {});
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 5);
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            rvref, 0, 0, 1, "helper", sig);
        f.builder.add_function(
            {instr(RCSOpcode::CALL, helper, 0), instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_ok(f.builder.program(), "rvalue-reference return value");
    }
    {
        Fixture f;
        const std::uint32_t int_ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t ref = f.builder.add_reference_type(f.int_type);
        const std::uint32_t sig = f.builder.add_function_type(ref, {});
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::LOCAL_ADDR, 0, int_ptr),
             instr(RCSOpcode::RET, ref)},
            ref, 0, 1, 1, "helper", sig);
        f.builder.add_function(
            {instr(RCSOpcode::CALL, helper, 0),
             instr(RCSOpcode::LOAD_IND, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_ok(f.builder.program(), "lvalue-reference return");
    }
}

void test_positive_indirect_slot_accounting() {
    Fixture f;
    const std::uint32_t pair =
        f.builder.add_struct_type({f.int_type, f.long_type}); // 16 bytes
    const std::uint32_t sig =
        f.builder.add_function_type(f.int_type, {f.int_type, f.int_type});
    const std::uint32_t add = f.builder.add_function_full(
        {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
         instr(RCSOpcode::LOAD_LOCAL, 1, f.int_type),
         instr(RCSOpcode::ADD, 0, 0, fmt::kRcsFlagSigned),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, 2, 2, 2, "add", sig);
    const std::uint32_t a = f.builder.add_const_i64(f.int_type, 2);
    const std::uint32_t b = f.builder.add_const_i64(f.int_type, 3);
    const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
    f.builder.add_function(
        {instr(RCSOpcode::PUSH_NULL, 0, pair),
         instr(RCSOpcode::LOAD_FUNC, add, sig),
         instr(RCSOpcode::PUSH_CONST, a, f.int_type),
         instr(RCSOpcode::PUSH_CONST, b, f.int_type),
         instr(RCSOpcode::CALL_INDIRECT, 2, 2),
         instr(RCSOpcode::POP, 0, f.int_type),
         instr(RCSOpcode::POP, 0, pair),
         instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, {}, 0, 5, "main");
    verify_ok(f.builder.program(),
              "CALL_INDIRECT slot index with an aggregate below");
}

void test_positive_no_main_and_method_signature() {
    {
        Fixture f;
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "helper");
        verify_ok(f.builder.program(), "module without a main entry");
    }
    {
        Fixture f;
        const std::uint32_t sig = f.builder.add_function_type(
            f.int_type, {f.int_type}, true);
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "helper", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL, helper, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_ok(f.builder.program(),
                  "Method type record used as an ordinary function signature");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t sig_ptr = f.builder.add_pointer_type(sig);
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "helper", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, helper, sig_ptr),
             instr(RCSOpcode::POP, 0, sig_ptr),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_ok(f.builder.program(),
                  "LOAD_FUNC with a Pointer(Function) signature");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t sig_ptr = f.builder.add_pointer_type(sig);
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "helper", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, helper, sig),
             instr(RCSOpcode::CONVERT, sig_ptr, sig),
             instr(RCSOpcode::POP, 0, sig_ptr),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_ok(f.builder.program(),
                  "Function value converted to Pointer(Function)");
    }
}

void test_extra_stack_errors() {
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "scalar stack overflow");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::DUP)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "DUP overflow");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::POP, 0, f.long_type),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "POP type mismatch");
    }
    {
        Fixture f;
        const std::uint32_t pair =
            f.builder.add_struct_type({f.int_type, f.int_type});
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, pair),
             instr(RCSOpcode::PUSH_NULL, 0, pair),
             instr(RCSOpcode::SWAP)},
            f.int_type, {}, 0, 4, "main");
        verify_bad(f.builder.program(), "SWAP of aggregate values");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type, f.int_type});
        const std::uint32_t id = f.builder.add_function_full(
            {instr(RCSOpcode::RET, f.int_type)}, f.int_type, 2, 2, 1, "add", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL, id, 2),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "CALL argument stack underflow");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        f.builder.add_import("host::print",
                             backend::LoadedImportResolution::UnresolvedHost,
                             sig);
        f.builder.add_function(
            {instr(RCSOpcode::CALL_EXT, 0, 1), instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 0, "main");
        verify_bad(f.builder.program(), "CALL_EXT argument stack underflow");
    }
}

void test_extra_handle_errors() {
    {
        Fixture f;
        const std::uint32_t a = f.builder.add_struct_type({f.int_type});
        const std::uint32_t b = f.builder.add_struct_type({f.int_type});
        const std::uint32_t ap = f.builder.add_pointer_type(a);
        const std::uint32_t bp = f.builder.add_pointer_type(b);
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.add_function_full(
            {instr(RCSOpcode::LOCAL_ADDR, 0, ap),
             instr(RCSOpcode::LOCAL_ADDR, 0, bp)},
            f.int_type, 0, 1, 1, "helper", sig);
        verify_bad(f.builder.program(),
                   "one local addressed as two distinct same-size structs");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "helper", sig);
        const std::uint32_t int_ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t int_ptr_ptr = f.builder.add_pointer_type(int_ptr);
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, helper, sig),
             instr(RCSOpcode::LOCAL_ADDR, 0, int_ptr_ptr),
             instr(RCSOpcode::STORE_IND, 0, int_ptr),
             instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 1, 2, "main");
        verify_bad(f.builder.program(),
                   "function value stored through an int* pointer");
    }
    {
        Fixture f;
        const std::uint32_t sig1 =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "helper", sig1);
        const std::uint32_t int_ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t sig2 =
            f.builder.add_function_type(f.int_type, {int_ptr});
        const std::uint32_t takes = f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "takes", sig2);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, helper, sig1),
             instr(RCSOpcode::CALL, takes, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "function value passed to an int* parameter");
    }
    {
        Fixture f;
        const std::uint32_t int_ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t long_ptr = f.builder.add_pointer_type(f.long_type);
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {long_ptr});
        const std::uint32_t takes = f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "takes", sig);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, int_ptr),
             instr(RCSOpcode::CALL, takes, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 1, 1, "main");
        verify_bad(f.builder.program(),
                   "int* argument passed to a long* parameter");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        const std::uint32_t hidden = f.builder.add_hidden_init(
            {instr(RCSOpcode::RET_VOID)}, 0, 0);
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, hidden, sig),
             instr(RCSOpcode::POP, 0, sig),
             instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "LOAD_FUNC refers to the hidden init");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, 9, sig),
             instr(RCSOpcode::POP, 0, sig),
             instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "LOAD_FUNC function id out of range");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "helper", sig);
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, helper, sig),
             instr(RCSOpcode::CALL_INDIRECT, 5, 0),
             instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "CALL_INDIRECT function value slot out of range");
    }
    {
        Fixture f;
        const std::uint32_t void_ptr = f.builder.add_pointer_type(f.void_type);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, void_ptr),
             instr(RCSOpcode::CALL_INDIRECT, 0, 0),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "CALL_INDIRECT through a handle with no signature");
    }
    {
        Fixture f;
        const std::uint32_t int_ptr = f.builder.add_pointer_type(f.int_type);
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {int_ptr});
        const std::uint32_t helper = f.builder.add_function_full(
            {instr(RCSOpcode::LOAD_LOCAL, 0, int_ptr),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, 1, 1, 1, "helper", sig);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::LOAD_FUNC, helper, sig),
             instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_INDIRECT, 0, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(),
                   "CALL_INDIRECT argument type mismatch");
    }
}

void test_extra_import_errors() {
    {
        Fixture f;
        f.builder.add_import("host::print",
                             backend::LoadedImportResolution::UnresolvedHost,
                             f.int_type);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "import expected_type is not a signature");
    }
    {
        Fixture f;
        f.builder.add_import("host::print",
                             backend::LoadedImportResolution::UnresolvedHost,
                             0);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "import expected_type is 0");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        f.builder.add_import("host::print",
                             backend::LoadedImportResolution::UnresolvedHost,
                             sig);
        f.builder.module().imports[0].kind = fmt::RcsImportKind::Global;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 1);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "non-function import");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {f.int_type});
        f.builder.add_import("host::print",
                             backend::LoadedImportResolution::UnresolvedHost,
                             sig);
        const std::uint32_t int_ptr = f.builder.add_pointer_type(f.int_type);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, int_ptr),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "CALL_EXT argument type mismatch");
    }
    {
        Fixture f0(0, 1);
        Fixture f1(1, 2);
        const std::uint32_t sig =
            f0.builder.add_function_type(f0.int_type, {f0.int_type});
        const std::uint32_t hidden =
            f1.builder.add_hidden_init({instr(RCSOpcode::RET_VOID)}, 0, 0);
        f0.builder.add_import("module2::hidden",
                              backend::LoadedImportResolution::ResolvedSymbol,
                              sig, 1, hidden);
        const std::uint32_t c = f0.builder.add_const_i64(f0.int_type, 1);
        f0.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f0.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f0.int_type)},
            f0.int_type, {}, 0, 1, "main");
        backend::LoadedProgram program =
            assemble({f0.builder.take_module(), f1.builder.take_module()},
                     {0, 1});
        verify_bad(program, "resolved import points at a hidden init function");
    }
    {
        Fixture f0(0, 1);
        Fixture f1(1, 2);
        const std::uint32_t sig =
            f0.builder.add_function_type(f0.int_type, {f0.int_type});
        f1.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f1.builder.add_const_i64(f1.int_type, 0), f1.int_type),
             instr(RCSOpcode::RET, f1.int_type)},
            f1.int_type, {}, 0, 1, "id");
        f0.builder.add_import("module2::id",
                              backend::LoadedImportResolution::ResolvedSymbol,
                              sig, 9, 0);
        const std::uint32_t c = f0.builder.add_const_i64(f0.int_type, 1);
        f0.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f0.int_type),
             instr(RCSOpcode::CALL_EXT, 0, 1),
             instr(RCSOpcode::RET, f0.int_type)},
            f0.int_type, {}, 0, 1, "main");
        backend::LoadedProgram program =
            assemble({f0.builder.take_module(), f1.builder.take_module()},
                     {0, 1});
        verify_bad(program, "resolved import provider module out of range");
    }
}

void test_extra_type_table_errors() {
    {
        Fixture f;
        f.builder.add_type(rcif::TypeKind::Float, rcif::kTypeFlagUnsigned);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "unsigned flag on a float type");
    }
    {
        Fixture f;
        f.builder.add_int_type();
        f.builder.module().types.types.back().array_bounds.push_back(2);
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "array bounds on a scalar type");
    }
    {
        Fixture f;
        f.builder.add_enum_type();
        rcif::TypeItem item;
        item.role = rcif::TypeItemRole::Parameter;
        item.type_id = f.int_type;
        f.builder.module().types.types.back().items.push_back(item);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "enum carries a non-EnumValue item");
    }
    {
        Fixture f;
        f.builder.add_int_type();
        rcif::TypeItem item;
        item.role = rcif::TypeItemRole::Parameter;
        item.type_id = f.int_type;
        f.builder.module().types.types.back().items.push_back(item);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "scalar type carries type items");
    }
    {
        Fixture f;
        f.builder.add_const_i64(999, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "constant type_ref outside TYPES");
    }
    {
        Fixture f;
        f.builder.add_const_i64(f.float_type, 3);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(),
                   "integer constant declared with a floating type");
    }
    {
        Fixture f;
        f.builder.add_const_null(f.void_type);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "null constant declared with void");
    }
    {
        Fixture f;
        f.builder.add_array_type(f.int_type,
                                 {std::numeric_limits<std::uint64_t>::max(), 2});
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "array element count overflow");
    }
    {
        Fixture f;
        const std::uint32_t huge_array = f.builder.add_array_type(
            f.builder.add_char_type(),
            {std::numeric_limits<std::uint64_t>::max()});
        f.builder.add_struct_type({huge_array, f.builder.add_char_type()});
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "struct layout overflow");
    }
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.int_type, {});
        f.builder.module().types.types.back().base_type_id = f.int_type;
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        (void)sig;
        verify_bad(f.builder.program(), "function type record has a base");
    }
    {
        Fixture f;
        const std::uint32_t ptr = f.builder.add_pointer_type(f.int_type);
        f.builder.add_enum_type(ptr);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST,
                   f.builder.add_const_i64(f.int_type, 0), f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "enum with a non-integer base");
    }
}

void test_extra_metadata_errors() {
    {
        Fixture f;
        const std::uint32_t sig =
            f.builder.add_function_type(f.float_type, {});
        const std::uint32_t c = f.builder.add_const_f64(f.float_type, 1.0);
        f.builder.add_function_full(
            {instr(RCSOpcode::PUSH_CONST, c, f.float_type),
             instr(RCSOpcode::RET, f.float_type)},
            f.float_type, 0, 0, 1, "main", sig);
        verify_bad(f.builder.program(), "entry main returns float");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        backend::LoadedProgram program = f.builder.program();
        backend::LoadedGlobalSymbol entry;
        entry.name = "main";
        entry.kind = fmt::RcsSymbolKind::Func;
        entry.binding = fmt::RcsSymbolBinding::Global;
        entry.module_index = 0;
        entry.module_id = 1;
        entry.symbol_index = 0;
        entry.has_definition = true;
        entry.definition_index = 3;
        program.global_symbols.push_back(entry);
        verify_bad(program, "global entry symbol function out of range");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        f.builder.module().functions[0].symbol_id = 0;
        verify_bad(f.builder.program(),
                   "non-hidden function with symbol_id 0");
    }
    {
        Fixture f;
        const std::uint32_t hidden = f.builder.add_hidden_init(
            {instr(RCSOpcode::RET_VOID)}, 0, 0);
        f.builder.module().functions[hidden].symbol_id = 1;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "hidden init with nonzero symbol_id");
    }
    {
        Fixture f;
        const std::uint32_t c = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, c, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        f.builder.module().functions[0].max_locals =
            static_cast<std::uint32_t>(1u << 20) + 1;
        verify_bad(f.builder.program(), "max_locals above the verifier limit");
    }
}

void test_extra_aggregate_identity_errors() {
    Fixture f;
    const std::uint32_t a = f.builder.add_struct_type({f.int_type});
    const std::uint32_t b = f.builder.add_struct_type({f.int_type});
    const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
    const std::uint32_t sig = f.builder.add_function_type(f.int_type, {});
    f.builder.add_function_full(
        {instr(RCSOpcode::PUSH_NULL, 0, a),
         instr(RCSOpcode::STORE_LOCAL, 0, b),
         instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, 0, 1, 1, "main", sig);
    verify_bad(f.builder.program(),
               "store of one aggregate type into a same-size different type");
}

void test_positive_signature_equivalence() {
    Fixture f;
    const std::uint32_t sig1 =
        f.builder.add_function_type(f.int_type, {f.int_type});
    const std::uint32_t sig2 =
        f.builder.add_function_type(f.int_type, {f.int_type});
    const std::uint32_t helper = f.builder.add_function_full(
        {instr(RCSOpcode::LOAD_LOCAL, 0, f.int_type),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, 1, 1, 1, "helper", sig1);
    const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
    f.builder.add_function(
        {instr(RCSOpcode::LOAD_FUNC, helper, sig2),
         instr(RCSOpcode::POP, 0, sig2),
         instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
         instr(RCSOpcode::RET, f.int_type)},
        f.int_type, {}, 0, 1, "main");
    verify_ok(f.builder.program(),
              "LOAD_FUNC with a structurally equivalent signature record");
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

} // namespace

void test_opaque_incomplete_pointer_types() {
    // Real chain: a never-completed pointer target must load and verify. The
    // opaque D17 record is a non-value pointee identity, not a layout.
    {
        RealPipeline pipeline = build_real(
            "struct S;\n"
            "enum E;\n"
            "type T;\n"
            "S* gs;\n"
            "S* pass(S* p) { return p; }\n"
            "void touch(S& r) { }\n"
            "S& get(S& r) { return r; }\n"
            "int main() {\n"
            "    S* p = nullptr;\n"
            "    S* q = gs;\n"
            "    if (p == q) { return 1; }\n"
            "    return 0;\n"
            "}\n",
            true);
        CHECK(pipeline.ok);
        if (pipeline.ok) {
            verify_ok(pipeline.loaded, "opaque incomplete pointer targets");
        }
    }

    // Hand-built positive: pointer/reference to an opaque Nominal with
    // base_type_id 0 are 8-byte handles; the opaque record itself is only a
    // pointee identity. Reference signatures over the opaque target verify.
    {
        Fixture f;
        const std::uint32_t opaque =
            f.builder.add_type(rcif::TypeKind::Nominal);
        const std::uint32_t opaque_ptr = f.builder.add_pointer_type(opaque);
        const std::uint32_t opaque_ref = f.builder.add_reference_type(opaque);
        const std::uint32_t opaque_rvref =
            f.builder.add_reference_type(opaque, true);
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_global(opaque_ptr);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {opaque_ref}, 1, 2, "touch");
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {opaque_rvref}, 1, 2, "take_rv");
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, opaque_ptr),
             instr(RCSOpcode::STORE_LOCAL, 0, opaque_ptr),
             instr(RCSOpcode::LOAD_LOCAL, 0, opaque_ptr),
             instr(RCSOpcode::POP, 0, opaque_ptr),
             instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 1, 3, "main");
        verify_ok(f.builder.program(),
                  "opaque pointer local/global/reference signatures");
    }

    // Reject value uses of the opaque type. These are the operations the
    // checker forbids (LOAD through a pointer, fields, arrays, globals,
    // by-value parameters/returns); the verifier must not accept hand-built
    // bytecode to them.
    {
        Fixture f;
        const std::uint32_t opaque =
            f.builder.add_type(rcif::TypeKind::Nominal);
        f.builder.add_global(opaque);
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "opaque global type");
    }
    {
        Fixture f;
        const std::uint32_t opaque =
            f.builder.add_type(rcif::TypeKind::Nominal);
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {opaque}, 1, 2, "main");
        verify_bad(f.builder.program(), "opaque by-value parameter");
    }
    {
        Fixture f;
        const std::uint32_t opaque =
            f.builder.add_type(rcif::TypeKind::Nominal);
        const std::uint32_t opaque_ref =
            f.builder.add_reference_type(opaque, true);
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            opaque_ref, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "opaque rvalue-reference return");
    }
    {
        Fixture f;
        const std::uint32_t opaque =
            f.builder.add_type(rcif::TypeKind::Nominal);
        const std::uint32_t opaque_ptr = f.builder.add_pointer_type(opaque);
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, opaque_ptr),
             instr(RCSOpcode::LOAD_IND, 0, opaque),
             instr(RCSOpcode::POP, 0, opaque),
             instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "LOAD_IND of an opaque pointee");
    }
    {
        Fixture f;
        const std::uint32_t opaque =
            f.builder.add_type(rcif::TypeKind::Nominal);
        f.builder.add_struct_type({opaque});
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "struct field of opaque type");
    }
    {
        Fixture f;
        const std::uint32_t opaque =
            f.builder.add_type(rcif::TypeKind::Nominal);
        f.builder.add_array_type(opaque, {2});
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 1, "main");
        verify_bad(f.builder.program(), "array element of opaque type");
    }
    {
        Fixture f;
        const std::uint32_t opaque =
            f.builder.add_type(rcif::TypeKind::Nominal);
        const std::uint32_t opaque_ptr = f.builder.add_pointer_type(opaque);
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::LOCAL_ADDR, 0, opaque_ptr),
             instr(RCSOpcode::POP, 0, opaque_ptr),
             instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 1, 1, "main");
        verify_bad(f.builder.program(), "LOCAL_ADDR of opaque local");
    }
    {
        // Pointer pointee identity is part of assignability: int* does not
        // become S* just because both are 8-byte handles.
        Fixture f;
        const std::uint32_t opaque =
            f.builder.add_type(rcif::TypeKind::Nominal);
        const std::uint32_t opaque_ptr = f.builder.add_pointer_type(opaque);
        const std::uint32_t int_ptr = f.builder.add_pointer_type(f.int_type);
        f.builder.add_global(opaque_ptr);
        const std::uint32_t zero = f.builder.add_const_i64(f.int_type, 0);
        f.builder.add_function(
            {instr(RCSOpcode::PUSH_NULL, 0, int_ptr),
             instr(RCSOpcode::STORE_GLOBAL, 0, opaque_ptr),
             instr(RCSOpcode::PUSH_CONST, zero, f.int_type),
             instr(RCSOpcode::RET, f.int_type)},
            f.int_type, {}, 0, 2, "main");
        verify_bad(f.builder.program(), "int* stored into opaque S* global");
    }
}

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: rc_d37_verifier_tests <manifest.tsv>\n";
        return 2;
    }
    sweep_manifest(argv[1]);

    test_positive_constants();
    test_positive_unreachable_trap();
    test_positive_direct_call();
    test_positive_indirect_call();
    test_positive_floats_and_convert();
    test_positive_addresses();
    test_positive_aggregates();
    test_positive_globals();
    test_positive_host_print_and_imports();
    test_positive_function_values();

    test_cfg_errors();
    test_stack_errors();
    test_local_global_const_errors();
    test_scalar_errors();
    test_aggregate_errors();
    test_address_indirect_errors();
    test_call_errors();
    test_import_errors();
    test_global_init_errors();
    test_function_metadata_errors();
    test_unsupported_and_flags();
    test_positive_ret_and_reference_conversions();
    test_positive_indirect_slot_accounting();
    test_positive_no_main_and_method_signature();
    test_extra_stack_errors();
    test_extra_handle_errors();
    test_extra_import_errors();
    test_extra_type_table_errors();
    test_extra_metadata_errors();
    test_positive_signature_equivalence();
    test_extra_aggregate_identity_errors();
    test_opaque_incomplete_pointer_types();

    std::cout << "checks: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
