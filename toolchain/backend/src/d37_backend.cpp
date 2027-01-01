#include "rc/backend/d37_backend.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rc::backend {
namespace {

namespace rcif = rc::format::rcif;

using rc::format::RCSInstr;
using rc::format::RCSOpcode;
using rc::format::RCSVerifyLimits;
using rc::format::RCSVerifyResult;
using rc::format::kRcsFlagSigned;
using rc::format::rcs_decode_stream;
using rc::format::rcs_encode_stream;
using rc::format::rcs_make_instr;
using rc::format::rcs_verify_error_name;
using rc::format::rcs_verify_stream;

const char* d17_opcode_name(std::uint16_t opcode) {
    static const char* const names[] = {
        "NOP",          "CONST",      "ARG",         "LOCAL",      "GLOBAL",
        "LOAD",         "STORE",      "ADDR_LOCAL",  "ADDR_GLOBAL", "ADDR_FIELD",
        "ADDR_ELEM",    "FIELD",      "ELEM",        "ADD",        "SUB",
        "MUL",          "DIV",        "MOD",         "NEG",        "AND",
        "OR",           "XOR",        "NOT",         "SHL",        "SHR",
        "EQ",           "NE",         "LT",          "LE",         "GT",
        "GE",           "LAND",       "LOR",         "LNOT",       "CAST",
        "BITCAST",      "CALL",       "CALL_INDIRECT", "CALL_METHOD", "CALL_NATIVE",
        "RET",          "BR",         "COND_BR",     "SWITCH",     "UNREACHABLE",
        "NEW",          "DELETE",     "CONSTRUCT",   "DESTRUCT",   "COPY",
        "MOVE",         "MAKE_RECORD", "EXTRACT",    "MAKE_ARRAY", "THROW",
        "TRY_BEGIN",    "TRY_END",    "CATCH",       "CLEANUP",    "TYPEID",
        "POP",          "EXIT",       "LOAD_FUNC",   "NEW_ARRAY",
        "ARRAY_LENGTH",
    };
    const std::size_t count = sizeof(names) / sizeof(names[0]);
    if (opcode < count) return names[opcode];
    return "UNKNOWN";
}

struct StackEntry {
    std::uint64_t type_id = 0;
    std::uint32_t slots = 0;
};

struct VStack {
    std::vector<StackEntry> entries;
    std::uint64_t depth = 0; // in 8-byte slots
    std::uint64_t max = 0;
};

struct Fixup {
    std::size_t instruction = 0; // index within the block's code
    std::uint64_t target_block_id = 0;
};

struct Layout {
    std::uint64_t size = 0;
    std::uint64_t align = 1;
};

class Lowerer {
public:
    Lowerer(const rcif::RcifFile& file, D37Module& module, rc::Diagnostics& diagnostics)
        : file_(file), out_(module), diagnostics_(diagnostics) {}

    bool run();

private:
    bool fail(const std::string& message);
    bool fail_verify(const std::string& message);

    bool decode();
    bool validate();
    bool index_tables();
    bool build_functions();
    bool build_constants();
    bool build_globals();
    bool build_imports();
    bool build_symbols();
    bool translate_functions();
    bool translate_function(D37Function& function);
    bool translate_block(const rcif::Function& source, std::size_t block_index,
                         D37Function& function, std::vector<RCSInstr>& code,
                         std::vector<Fixup>& fixups, std::uint64_t& max_locals,
                         std::uint64_t& max_stack);
    bool verify();

    const rcif::TypeRecord* find_type(std::uint64_t type_id) const;
    bool function_signature(std::uint64_t type_id, const std::string& context,
                            std::uint32_t& parameter_count,
                            std::uint64_t& return_type_id);
    bool to_u32(std::uint64_t value, const std::string& what, std::uint32_t& out);
    bool layout_of(std::uint64_t type_id, Layout& out);
    bool layout_of_impl(std::uint64_t type_id, Layout& out,
                        std::vector<std::uint64_t>& visiting);
    bool value_slots(std::uint64_t type_id, std::uint32_t& slots,
                     const std::string& context);
    bool pointer_pointee(std::uint64_t type_id, std::uint64_t& pointee,
                         const std::string& context);
    bool function_value_type(std::uint64_t type_id, const std::string& context);
    bool signed_integer_type(std::uint64_t type_id);
    bool integer_type(std::uint64_t type_id);
    bool resolve_global_symbol(std::uint64_t symbol_id, std::uint32_t& index,
                               const std::string& context);
    bool resolve_function_symbol(std::uint64_t symbol_id, std::uint32_t& index,
                                 std::uint64_t* signature,
                                 const std::string& context);
    bool push_value(VStack& stack, std::uint64_t type_id,
                    const std::string& context);
    bool pop_value(VStack& stack, StackEntry& out, const std::string& context);
    bool check_operands(const rcif::Instruction& instruction,
                        std::initializer_list<rcif::OperandKind> kinds,
                        const std::string& context);

    const rcif::RcifFile& file_;
    D37Module& out_;
    rc::Diagnostics& diagnostics_;

    // Decoded D17 tables (source).
    rcif::IrModule ir_;
    rcif::StringTable strings_;
    rcif::ConstPool consts_;
    rcif::TypeTable types_;
    rcif::SymbolTable symbols_;
    rcif::ImportTable imports_src_;
    rcif::GlobalTable globals_src_;

    // Indexes into the decoded D17 tables.
    std::unordered_map<std::uint64_t, const rcif::TypeRecord*> type_by_id_;
    std::unordered_map<std::uint64_t, const rcif::Symbol*> symbol_by_id_;
    std::unordered_map<std::uint64_t, std::size_t> d17_func_index_;
    std::unordered_map<std::uint64_t, std::size_t> global_index_by_id_;
    std::unordered_map<std::uint64_t, std::size_t> const_index_by_id_;
    std::unordered_map<std::uint64_t, std::size_t> import_index_by_id_;
    std::unordered_map<std::uint64_t, std::uint64_t> symbol_d37_def_;

    // D37 outputs built before the final move.
    std::vector<D37Function> functions_;
    rcif::SymbolTable d37_symbols_;
    std::vector<rcif::Constant> constants_;
    std::vector<D37Global> globals_;
    std::vector<D37Import> imports_;
    std::vector<std::uint32_t> import_parameter_counts_;

    // Layout memoization.
    std::unordered_map<std::uint64_t, Layout> layouts_;
};

bool Lowerer::fail(const std::string& message) {
    diagnostics_.error("E_BACKEND_UNSUPPORTED", rc::SourceLocation{},
                       "D37 backend: " + message);
    return false;
}

bool Lowerer::fail_verify(const std::string& message) {
    diagnostics_.error("E_BACKEND_VERIFY", rc::SourceLocation{},
                       "D37 backend: " + message);
    return false;
}

const rcif::TypeRecord* Lowerer::find_type(std::uint64_t type_id) const {
    auto found = type_by_id_.find(type_id);
    return found == type_by_id_.end() ? nullptr : found->second;
}

bool Lowerer::to_u32(std::uint64_t value, const std::string& what,
                     std::uint32_t& out) {
    if (value > std::numeric_limits<std::uint32_t>::max()) {
        return fail(what + " " + std::to_string(value) +
                    " exceeds the 32-bit D37 operand range");
    }
    out = static_cast<std::uint32_t>(value);
    return true;
}

bool Lowerer::decode() {
    try {
        ir_ = file_.ir();
        strings_ = file_.strings();
        consts_ = file_.constants();
        types_ = file_.types();
        symbols_ = file_.symbols();
        imports_src_ = file_.imports();
        globals_src_ = file_.globals();
    } catch (const rcif::Error& error) {
        return fail("D17 input could not be decoded: " + std::string(error.what()));
    }
    return true;
}

bool Lowerer::validate() {
    try {
        rcif::validate_ir(ir_);
        rcif::validate_types(types_);
        rcif::validate_symbols(symbols_);
        rcif::validate_globals(globals_src_);
        rcif::validate_imports(imports_src_);
    } catch (const rcif::Error& error) {
        return fail("D17 input is structurally invalid: " +
                    std::string(error.what()));
    }
    return true;
}

bool Lowerer::index_tables() {
    for (const rcif::TypeRecord& record : types_.types) {
        type_by_id_.emplace(record.type_id, &record);
    }
    for (const rcif::Symbol& symbol : symbols_.symbols) {
        symbol_by_id_.emplace(symbol.symbol_id, &symbol);
    }
    if (ir_.functions.size() > std::numeric_limits<std::uint32_t>::max()) {
        return fail("the D17 function table has more than 2^32-1 functions");
    }
    for (std::size_t i = 0; i < ir_.functions.size(); ++i) {
        if (!d17_func_index_.emplace(ir_.functions[i].func_id, i).second) {
            return fail("duplicate D17 function id " +
                        std::to_string(ir_.functions[i].func_id));
        }
    }
    for (std::size_t i = 0; i < globals_src_.globals.size(); ++i) {
        global_index_by_id_.emplace(globals_src_.globals[i].global_id, i);
    }
    for (std::size_t i = 0; i < consts_.constants.size(); ++i) {
        if (!const_index_by_id_.emplace(consts_.constants[i].id, i).second) {
            return fail("duplicate D17 constant id " +
                        std::to_string(consts_.constants[i].id));
        }
    }
    for (std::size_t i = 0; i < imports_src_.imports.size(); ++i) {
        import_index_by_id_.emplace(imports_src_.imports[i].import_id, i);
    }

    // Resolve every symbol's definition reference now.  The D17 lowering only
    // emits Function and Global symbols; anything else has no D37 definition
    // mapping in this stage.
    for (const rcif::Symbol& symbol : symbols_.symbols) {
        if (symbol.kind == rcif::SymbolKind::Function) {
            auto found = d17_func_index_.find(symbol.definition_ref);
            if (found == d17_func_index_.end()) {
                return fail("Function symbol " + std::to_string(symbol.symbol_id) +
                            " has definition_ref " +
                            std::to_string(symbol.definition_ref) +
                            ", which is not a D17 function id");
            }
            if (ir_.functions[found->second].symbol_id != symbol.symbol_id) {
                return fail("Function symbol " + std::to_string(symbol.symbol_id) +
                            " points at function " +
                            std::to_string(symbol.definition_ref) +
                            ", whose symbol_id is " +
                            std::to_string(ir_.functions[found->second].symbol_id));
            }
            symbol_d37_def_.emplace(symbol.symbol_id, found->second);
            continue;
        }
        if (symbol.kind == rcif::SymbolKind::Global) {
            auto found = global_index_by_id_.find(symbol.definition_ref);
            if (found == global_index_by_id_.end()) {
                return fail("Global symbol " + std::to_string(symbol.symbol_id) +
                            " has definition_ref " +
                            std::to_string(symbol.definition_ref) +
                            ", which is not a D17 global id");
            }
            if (globals_src_.globals[found->second].symbol_id != symbol.symbol_id) {
                return fail("Global symbol " + std::to_string(symbol.symbol_id) +
                            " points at global " +
                            std::to_string(symbol.definition_ref) +
                            ", whose symbol_id is " +
                            std::to_string(globals_src_.globals[found->second].symbol_id));
            }
            symbol_d37_def_.emplace(symbol.symbol_id, found->second);
            continue;
        }
        return fail("symbol " + std::to_string(symbol.symbol_id) +
                    " has a kind other than Function/Global, which is not mapped "
                    "by the D37 stage");
    }
    return true;
}

bool Lowerer::function_signature(std::uint64_t type_id,
                                 const std::string& context,
                                 std::uint32_t& parameter_count,
                                 std::uint64_t& return_type_id) {
    const rcif::TypeRecord* record = find_type(type_id);
    if (record == nullptr) {
        return fail(context + ": signature type id " + std::to_string(type_id) +
                    " is not in the D17 TYPES table");
    }
    if (record->kind != rcif::TypeKind::Function) {
        return fail(context + ": signature type id " + std::to_string(type_id) +
                    " is not a Function TypeRecord");
    }
    std::uint64_t return_items = 0;
    std::uint64_t return_id = 0;
    std::uint64_t parameters = 0;
    for (const rcif::TypeItem& item : record->items) {
        if (item.role == rcif::TypeItemRole::Return) {
            ++return_items;
            return_id = item.type_id;
        } else if (item.role == rcif::TypeItemRole::Parameter) {
            ++parameters;
        }
    }
    if (return_items != 1) {
        return fail(context + ": Function signature must have exactly one Return "
                    "item, found " + std::to_string(return_items));
    }
    if (return_id == 0) {
        return fail(context + ": Function signature Return item has no type id");
    }
    if (parameters > std::numeric_limits<std::uint32_t>::max()) {
        return fail(context + ": Function signature has more than 2^32-1 parameters");
    }
    parameter_count = static_cast<std::uint32_t>(parameters);
    return_type_id = return_id;
    return true;
}

bool Lowerer::build_functions() {
    functions_.clear();
    functions_.reserve(ir_.functions.size());
    for (std::size_t i = 0; i < ir_.functions.size(); ++i) {
        const rcif::Function& source = ir_.functions[i];
        const std::string context = "function " + std::to_string(source.func_id);
        // M1D-B2b: the one supported D17 function flag is the module-teardown
        // marker. Template-body/specialization flags and any other bit stay
        // unsupported. A teardown function must be symbol-less.
        const bool module_teardown =
            (source.flags & rcif::kFunctionFlagModuleTeardown) != 0;
        if ((source.flags &
             static_cast<std::uint16_t>(
                 ~rcif::kFunctionFlagModuleTeardown)) != 0) {
            return fail(context + ": D17 function flags " +
                        std::to_string(source.flags) +
                        " (template bodies/specializations) are not supported");
        }
        if (module_teardown && source.symbol_id != 0) {
            return fail(context +
                        ": D17 module-teardown flag requires symbol_id 0");
        }
        if (!source.exceptions.empty()) {
            return fail(context + ": D17 exception records are not supported");
        }
        if (source.local_count > std::numeric_limits<std::uint32_t>::max()) {
            return fail(context + ": local_count " +
                        std::to_string(source.local_count) +
                        " exceeds the 32-bit D37 local range");
        }
        D37Function function;
        function.func_id = static_cast<std::uint64_t>(i);
        function.d17_func_id = source.func_id;
        function.symbol_id = source.symbol_id;
        function.target_id = source.target_id;
        if (source.symbol_id == 0) {
            // Symbol-less functions (the hidden global-init function and the
            // additive hidden module-teardown function) have no signature;
            // they are void-like. The D17 flag is the only thing that
            // distinguishes the teardown function from the init function.
            function.return_type_id = 0;
            function.parameter_count = 0;
            function.hidden_teardown = module_teardown;
        } else {
            auto found = symbol_by_id_.find(source.symbol_id);
            if (found == symbol_by_id_.end()) {
                return fail(context + ": symbol id " +
                            std::to_string(source.symbol_id) +
                            " is not in the D17 SYMBOLS table");
            }
            const rcif::Symbol& symbol = *found->second;
            if (symbol.kind != rcif::SymbolKind::Function) {
                return fail(context + ": symbol id " +
                            std::to_string(source.symbol_id) +
                            " is not a Function symbol");
            }
            if (symbol.definition_ref != source.func_id) {
                return fail(context + ": symbol " +
                            std::to_string(source.symbol_id) +
                            " does not name this function (definition_ref " +
                            std::to_string(symbol.definition_ref) + ")");
            }
            std::uint32_t parameters = 0;
            std::uint64_t return_type = 0;
            if (!function_signature(symbol.signature_ref, context, parameters,
                                    return_type)) {
                return false;
            }
            function.parameter_count = parameters;
            function.return_type_id = return_type;
        }
        functions_.push_back(std::move(function));
    }
    return true;
}

bool Lowerer::build_constants() {
    constants_ = consts_.constants;
    for (const rcif::Constant& constant : constants_) {
        const unsigned kind = static_cast<unsigned>(constant.kind);
        if (kind > static_cast<unsigned>(rcif::ConstKind::Null)) {
            return fail("constant " + std::to_string(constant.id) +
                        " has D17 kind " + std::to_string(kind) +
                        ", which is not a D17 constant kind");
        }
    }
    return true;
}

bool Lowerer::build_globals() {
    globals_.clear();
    globals_.reserve(globals_src_.globals.size());
    for (std::size_t i = 0; i < globals_src_.globals.size(); ++i) {
        const rcif::Global& source = globals_src_.globals[i];
        const std::string context = "global " + std::to_string(source.global_id);
        D37Global global;
        global.index = static_cast<std::uint32_t>(i);
        global.global_id = source.global_id;
        global.symbol_id = source.symbol_id;
        global.type_id = source.type_id;
        global.init_kind = source.init_kind;
        global.flags = source.flags;
        if (source.flags != 0) {
            return fail(context + ": D17 global flags " +
                        std::to_string(source.flags) +
                        " (static/thread-local/init-guard) are not supported");
        }
        if (find_type(source.type_id) == nullptr) {
            return fail(context + ": type id " + std::to_string(source.type_id) +
                        " is not in the D17 TYPES table");
        }
        switch (source.init_kind) {
        case rcif::GlobalInitKind::Zero:
            global.init_ref = 0;
            break;
        case rcif::GlobalInitKind::Const: {
            auto found = const_index_by_id_.find(source.init_ref);
            if (found == const_index_by_id_.end()) {
                return fail(context + ": init constant id " +
                            std::to_string(source.init_ref) +
                            " is not in the D17 CONST table");
            }
            global.init_ref = found->second;
            break;
        }
        case rcif::GlobalInitKind::Function: {
            auto found = d17_func_index_.find(source.init_ref);
            if (found == d17_func_index_.end()) {
                return fail(context + ": init function id " +
                            std::to_string(source.init_ref) +
                            " is not a D17 function id");
            }
            global.init_ref = found->second;
            break;
        }
        }
        globals_.push_back(global);
    }
    return true;
}

bool Lowerer::build_imports() {
    imports_.clear();
    import_parameter_counts_.clear();
    imports_.reserve(imports_src_.imports.size());
    import_parameter_counts_.reserve(imports_src_.imports.size());
    for (std::size_t i = 0; i < imports_src_.imports.size(); ++i) {
        const rcif::Import& source = imports_src_.imports[i];
        const std::string context = "import " + std::to_string(source.import_id);
        std::uint32_t parameters = 0;
        std::uint64_t return_type = 0;
        if (!function_signature(source.signature_ref, context, parameters,
                                return_type)) {
            return false;
        }
        D37Import import;
        import.index = static_cast<std::uint32_t>(i);
        import.import_id = source.import_id;
        import.name_ref = source.name_ref;
        import.provider_ref = source.provider_ref;
        import.signature_ref = source.signature_ref;
        import.kind = source.kind;
        import.flags = source.flags;
        imports_.push_back(import);
        import_parameter_counts_.push_back(parameters);
    }
    return true;
}

bool Lowerer::build_symbols() {
    d37_symbols_ = rcif::SymbolTable{};
    for (const rcif::Symbol& source : symbols_.symbols) {
        rcif::Symbol symbol = source;
        auto found = symbol_d37_def_.find(source.symbol_id);
        if (found == symbol_d37_def_.end()) {
            return fail("symbol " + std::to_string(source.symbol_id) +
                        " has no D37 definition mapping");
        }
        symbol.definition_ref = found->second;
        d37_symbols_.add(symbol);
    }
    return true;
}

bool Lowerer::run() {
    out_ = D37Module{};
    if (!decode()) return false;
    if (!validate()) return false;
    if (!index_tables()) return false;
    if (!build_functions()) return false;
    if (!build_constants()) return false;
    if (!build_globals()) return false;
    if (!build_imports()) return false;
    if (!build_symbols()) return false;
    if (!translate_functions()) return false;
    if (!verify()) return false;

    out_.functions = std::move(functions_);
    out_.constants = std::move(constants_);
    out_.types = std::move(types_);
    out_.symbols = std::move(d37_symbols_);
    out_.strings = std::move(strings_);
    out_.globals = std::move(globals_);
    out_.imports = std::move(imports_);
    return true;
}

bool Lowerer::translate_functions() {
    for (D37Function& function : functions_) {
        if (!translate_function(function)) return false;
    }
    return true;
}

bool Lowerer::translate_function(D37Function& function) {
    const rcif::Function& source = ir_.functions[static_cast<std::size_t>(function.func_id)];
    if (source.func_id != function.d17_func_id) {
        return fail("internal function index mismatch");
    }
    const std::string context = "function " + std::to_string(source.func_id);
    if (source.blocks.empty()) {
        return fail(context + ": the D17 function has no blocks");
    }

    std::unordered_map<std::uint64_t, std::size_t> block_index;
    for (std::size_t i = 0; i < source.blocks.size(); ++i) {
        if (!block_index.emplace(source.blocks[i].block_id, i).second) {
            return fail(context + ": duplicate D17 block id " +
                        std::to_string(source.blocks[i].block_id));
        }
    }

    // Reachability from the first block.  Reachable terminators determine the
    // successor edges; unsupported terminators are rejected here, while
    // UNREACHABLE is accepted in both forms: after EXIT it closes an exit path
    // structurally, and without EXIT it is the M0 F1 runtime trap for a
    // non-void function reaching its implicit end.  Unreachable blocks are
    // skipped completely.
    std::vector<bool> reachable(source.blocks.size(), false);
    std::vector<std::size_t> work;
    reachable[0] = true;
    work.push_back(0);
    auto mark_target = [&](std::uint64_t target_id) -> bool {
        auto found = block_index.find(target_id);
        if (found == block_index.end()) {
            return fail(context + ": branch target block " +
                        std::to_string(target_id) + " does not exist");
        }
        if (!reachable[found->second]) {
            reachable[found->second] = true;
            work.push_back(found->second);
        }
        return true;
    };
    for (std::size_t cursor = 0; cursor < work.size(); ++cursor) {
        const rcif::Block& block = source.blocks[work[cursor]];
        if (block.instructions.empty()) {
            return fail(context + " block " + std::to_string(block.block_id) +
                        ": empty D17 block");
        }
        const rcif::Instruction& terminator = block.instructions.back();
        const rcif::Opcode opcode = static_cast<rcif::Opcode>(terminator.opcode);
        switch (opcode) {
        case rcif::Opcode::Ret:
            if (!terminator.operands.empty()) {
                return fail(context + " block " + std::to_string(block.block_id) +
                            ": RET terminator must not have operands");
            }
            break;
        case rcif::Opcode::Br:
            if (!terminator.operands.empty() &&
                terminator.operands.size() == 1 &&
                terminator.operands[0].kind == rcif::OperandKind::BlockId) {
                if (!mark_target(terminator.operands[0].value)) return false;
            } else {
                return fail(context + " block " + std::to_string(block.block_id) +
                            ": BR terminator must have exactly one BlockId operand");
            }
            break;
        case rcif::Opcode::CondBr:
            if (terminator.operands.size() == 2 &&
                terminator.operands[0].kind == rcif::OperandKind::BlockId &&
                terminator.operands[1].kind == rcif::OperandKind::BlockId) {
                if (!mark_target(terminator.operands[0].value)) return false;
                if (!mark_target(terminator.operands[1].value)) return false;
            } else {
                return fail(context + " block " + std::to_string(block.block_id) +
                            ": COND_BR terminator must have two BlockId operands");
            }
            break;
        case rcif::Opcode::Unreachable: {
            if (!terminator.operands.empty()) {
                return fail(context + " block " + std::to_string(block.block_id) +
                            ": UNREACHABLE must not have operands");
            }
            // Both the structural EXIT+follower form and the reachable
            // fallthrough trap are accepted; the instruction lowering below
            // drops the former and maps the latter to D37 UNREACHABLE.
            break;
        }
        case rcif::Opcode::Switch:
        case rcif::Opcode::Throw:
            return fail(context + " block " + std::to_string(block.block_id) +
                        ": reachable D17 block ends with " +
                        d17_opcode_name(terminator.opcode) +
                        ", which is not supported by the D37 stage");
        default:
            return fail(context + " block " + std::to_string(block.block_id) +
                        ": unsupported D17 block terminator " +
                        d17_opcode_name(terminator.opcode));
        }
    }

    std::vector<std::vector<RCSInstr>> block_code(source.blocks.size());
    std::vector<std::vector<Fixup>> block_fixups(source.blocks.size());
    std::uint64_t max_locals = function.parameter_count;
    if (source.local_count > max_locals) max_locals = source.local_count;
    std::uint64_t max_stack = 0;
    for (std::size_t i = 0; i < source.blocks.size(); ++i) {
        if (!reachable[i]) continue;
        if (!translate_block(source, i, function, block_code[i], block_fixups[i],
                             max_locals, max_stack)) {
            return false;
        }
    }

    std::vector<std::uint64_t> starts(source.blocks.size(), 0);
    std::uint64_t cursor = 0;
    for (std::size_t i = 0; i < source.blocks.size(); ++i) {
        if (!reachable[i]) continue;
        if (block_code[i].empty()) {
            return fail(context + " block " +
                        std::to_string(source.blocks[i].block_id) +
                        ": reachable block produced no D37 instructions");
        }
        if (cursor > std::numeric_limits<std::uint32_t>::max()) {
            return fail(context + ": D37 instruction stream exceeds 2^32-1 instructions");
        }
        starts[i] = cursor;
        if (block_code[i].size() >
            std::numeric_limits<std::uint64_t>::max() - cursor) {
            return fail(context + ": D37 instruction stream size overflow");
        }
        cursor += block_code[i].size();
    }
    if (cursor > std::numeric_limits<std::uint32_t>::max()) {
        return fail(context + ": D37 instruction stream exceeds 2^32-1 instructions");
    }

    function.code.clear();
    function.code.reserve(static_cast<std::size_t>(cursor));
    function.blocks.clear();
    for (std::size_t i = 0; i < source.blocks.size(); ++i) {
        if (!reachable[i]) continue;
        const std::uint64_t base = starts[i];
        for (const RCSInstr& instruction : block_code[i]) {
            function.code.push_back(instruction);
        }
        for (const Fixup& fixup : block_fixups[i]) {
            auto found = block_index.find(fixup.target_block_id);
            if (found == block_index.end() || !reachable[found->second]) {
                return fail(context + ": branch target block " +
                            std::to_string(fixup.target_block_id) +
                            " is not reachable");
            }
            const std::uint64_t target = starts[found->second];
            if (target > std::numeric_limits<std::uint32_t>::max()) {
                return fail(context + ": branch target index does not fit 32 bits");
            }
            const std::uint64_t index = base + fixup.instruction;
            if (index >= function.code.size()) {
                return fail(context + ": internal branch fixup index out of range");
            }
            function.code[static_cast<std::size_t>(index)].a =
                static_cast<std::uint32_t>(target);
        }
        D37Block block;
        block.d17_block_id = source.blocks[i].block_id;
        block.start = static_cast<std::uint32_t>(starts[i]);
        block.count = static_cast<std::uint32_t>(block_code[i].size());
        function.blocks.push_back(block);
    }
    if (max_locals > std::numeric_limits<std::uint32_t>::max()) {
        return fail(context + ": max_locals " + std::to_string(max_locals) +
                    " exceeds the 32-bit D37 local range");
    }
    if (max_stack > std::numeric_limits<std::uint32_t>::max()) {
        return fail(context + ": max_stack " + std::to_string(max_stack) +
                    " exceeds the 32-bit D37 stack range");
    }
    function.max_locals = static_cast<std::uint32_t>(max_locals);
    function.max_stack = static_cast<std::uint32_t>(max_stack);
    return true;
}

bool Lowerer::push_value(VStack& stack, std::uint64_t type_id,
                         const std::string& context) {
    if (type_id == 0) {
        return fail(context + ": value has no type id");
    }
    std::uint32_t slots = 0;
    if (!value_slots(type_id, slots, context)) return false;
    if (slots == 0) {
        return fail(context + ": value of type id " + std::to_string(type_id) +
                    " is void and cannot be pushed");
    }
    if (stack.depth > std::numeric_limits<std::uint64_t>::max() - slots) {
        return fail(context + ": evaluation stack depth overflow");
    }
    StackEntry entry;
    entry.type_id = type_id;
    entry.slots = slots;
    stack.entries.push_back(entry);
    stack.depth += slots;
    if (stack.depth > stack.max) stack.max = stack.depth;
    return true;
}

bool Lowerer::pop_value(VStack& stack, StackEntry& out,
                        const std::string& context) {
    if (stack.entries.empty()) {
        return fail(context + ": evaluation stack underflow");
    }
    out = stack.entries.back();
    stack.entries.pop_back();
    if (stack.depth < out.slots) {
        return fail(context + ": internal evaluation stack depth mismatch");
    }
    stack.depth -= out.slots;
    return true;
}

bool Lowerer::check_operands(const rcif::Instruction& instruction,
                             std::initializer_list<rcif::OperandKind> kinds,
                             const std::string& context) {
    if (instruction.operands.size() != kinds.size()) {
        return fail(context + ": expected " + std::to_string(kinds.size()) +
                    " operand(s), found " +
                    std::to_string(instruction.operands.size()));
    }
    std::size_t index = 0;
    for (rcif::OperandKind kind : kinds) {
        if (instruction.operands[index].kind != kind) {
            return fail(context + ": operand " + std::to_string(index) +
                        " has the wrong D17 operand kind");
        }
        ++index;
    }
    return true;
}

bool Lowerer::pointer_pointee(std::uint64_t type_id, std::uint64_t& pointee,
                              const std::string& context) {
    const rcif::TypeRecord* record = find_type(type_id);
    if (record == nullptr) {
        return fail(context + ": type id " + std::to_string(type_id) +
                    " is not in the D17 TYPES table");
    }
    if (record->kind != rcif::TypeKind::Pointer &&
        record->kind != rcif::TypeKind::Reference &&
        record->kind != rcif::TypeKind::RvalueReference) {
        return fail(context + ": type id " + std::to_string(type_id) +
                    " is not a pointer or reference type");
    }
    if (record->base_type_id == 0) {
        return fail(context + ": pointer/reference type " +
                    std::to_string(type_id) + " has no pointee type");
    }
    pointee = record->base_type_id;
    return true;
}

bool Lowerer::function_value_type(std::uint64_t type_id,
                                  const std::string& context) {
    const rcif::TypeRecord* record = find_type(type_id);
    if (record == nullptr) {
        return fail(context + ": type id " + std::to_string(type_id) +
                    " is not in the D17 TYPES table");
    }
    if (record->kind == rcif::TypeKind::Function) return true;
    if (record->kind == rcif::TypeKind::Pointer) {
        const rcif::TypeRecord* base = find_type(record->base_type_id);
        if (base != nullptr && base->kind == rcif::TypeKind::Function) return true;
    }
    return fail(context + ": type id " + std::to_string(type_id) +
                " is not a Function or Pointer(Function) value type");
}

bool Lowerer::signed_integer_type(std::uint64_t type_id) {
    std::uint64_t current = type_id;
    for (std::size_t guard = 0; guard <= types_.types.size(); ++guard) {
        const rcif::TypeRecord* record = find_type(current);
        if (record == nullptr) return false;
        switch (record->kind) {
        case rcif::TypeKind::Char:
        case rcif::TypeKind::Short:
        case rcif::TypeKind::Int:
        case rcif::TypeKind::Long:
            return (record->flags & rcif::kTypeFlagUnsigned) == 0;
        case rcif::TypeKind::Enum:
            return (record->flags & rcif::kTypeFlagUnsigned) == 0;
        case rcif::TypeKind::Nominal:
            if (record->base_type_id == 0) return false;
            current = record->base_type_id;
            continue;
        default:
            return false;
        }
    }
    return false;
}

bool Lowerer::integer_type(std::uint64_t type_id) {
    std::uint64_t current = type_id;
    for (std::size_t guard = 0; guard <= types_.types.size(); ++guard) {
        const rcif::TypeRecord* record = find_type(current);
        if (record == nullptr) return false;
        switch (record->kind) {
        case rcif::TypeKind::Char:
        case rcif::TypeKind::Short:
        case rcif::TypeKind::Int:
        case rcif::TypeKind::Long:
        case rcif::TypeKind::Enum:
            return true;
        case rcif::TypeKind::Nominal:
            if (record->base_type_id == 0) return false;
            current = record->base_type_id;
            continue;
        default:
            return false;
        }
    }
    return false;
}

bool Lowerer::layout_of(std::uint64_t type_id, Layout& out) {
    std::vector<std::uint64_t> visiting;
    return layout_of_impl(type_id, out, visiting);
}

bool Lowerer::layout_of_impl(std::uint64_t type_id, Layout& out,
                             std::vector<std::uint64_t>& visiting) {
    auto cached = layouts_.find(type_id);
    if (cached != layouts_.end()) {
        out = cached->second;
        return true;
    }
    if (std::find(visiting.begin(), visiting.end(), type_id) != visiting.end()) {
        return fail("type id " + std::to_string(type_id) +
                    " has a recursive by-value layout");
    }
    const rcif::TypeRecord* record = find_type(type_id);
    if (record == nullptr) {
        return fail("type id " + std::to_string(type_id) +
                    " is not in the D17 TYPES table");
    }
    visiting.push_back(type_id);
    Layout result;
    bool ok = true;
    auto child = [&](std::uint64_t child_id, Layout& child_layout) -> bool {
        return layout_of_impl(child_id, child_layout, visiting);
    };
    switch (record->kind) {
    case rcif::TypeKind::Void:
        result.size = 0;
        result.align = 1;
        break;
    case rcif::TypeKind::Bool:
    case rcif::TypeKind::Char:
        result.size = 1;
        result.align = 1;
        break;
    case rcif::TypeKind::Short:
        result.size = 2;
        result.align = 2;
        break;
    case rcif::TypeKind::Int:
    case rcif::TypeKind::Float:
        result.size = 4;
        result.align = 4;
        break;
    case rcif::TypeKind::Long:
    case rcif::TypeKind::Double:
        result.size = 8;
        result.align = 8;
        break;
    case rcif::TypeKind::Enum: {
        if (record->base_type_id != 0) {
            Layout base;
            if (!child(record->base_type_id, base)) {
                ok = false;
                break;
            }
            result = base;
        } else {
            result.size = 4;
            result.align = 4;
        }
        break;
    }
    case rcif::TypeKind::Struct:
    case rcif::TypeKind::Class: {
        if (record->base_type_id != 0) {
            fail("type id " + std::to_string(type_id) +
                 " is a struct/class with a base type, whose D17 layout is not "
                 "defined by the D37 stage");
            ok = false;
            break;
        }
        std::uint64_t offset = 0;
        std::uint64_t max_align = 1;
        std::uint64_t fields = 0;
        for (const rcif::TypeItem& item : record->items) {
            if (item.role != rcif::TypeItemRole::Field) continue;
            ++fields;
            Layout field;
            if (!child(item.type_id, field)) {
                ok = false;
                break;
            }
            if (field.align == 0) {
                fail("type id " + std::to_string(item.type_id) +
                     " has zero alignment");
                ok = false;
                break;
            }
            if (offset > std::numeric_limits<std::uint64_t>::max() - (field.align - 1)) {
                fail("struct/class layout overflow for type id " +
                     std::to_string(type_id));
                ok = false;
                break;
            }
            const std::uint64_t aligned =
                (offset + field.align - 1) / field.align * field.align;
            if (aligned > std::numeric_limits<std::uint64_t>::max() - field.size) {
                fail("struct/class layout overflow for type id " +
                     std::to_string(type_id));
                ok = false;
                break;
            }
            offset = aligned + field.size;
            if (field.align > max_align) max_align = field.align;
        }
        if (!ok) break;
        if (fields == 0) {
            result.size = 1;
            result.align = 1;
            break;
        }
        if (offset > std::numeric_limits<std::uint64_t>::max() - (max_align - 1)) {
            fail("struct/class layout overflow for type id " +
                 std::to_string(type_id));
            ok = false;
            break;
        }
        std::uint64_t size =
            (offset + max_align - 1) / max_align * max_align;
        if (size == 0) size = 1;
        result.size = size;
        result.align = max_align;
        break;
    }
    case rcif::TypeKind::Nominal: {
        if (record->base_type_id == 0) {
            // M4 canonical opaque record (never-completed named type): it is
            // valid only as a pointer/reference pointee and has no D37 value
            // layout. Pointers/references to it are 8-byte handles, so this
            // path is reached only by an illegal by-value use.
            fail("nominal type id " + std::to_string(type_id) +
                 " is an opaque never-completed type and has no D37 layout");
            ok = false;
            break;
        }
        Layout base;
        if (!child(record->base_type_id, base)) {
            ok = false;
            break;
        }
        result = base;
        break;
    }
    case rcif::TypeKind::Pointer:
    case rcif::TypeKind::Reference:
    case rcif::TypeKind::RvalueReference:
        result.size = 8;
        result.align = 8;
        break;
    case rcif::TypeKind::Array: {
        if (record->base_type_id == 0) {
            fail("array type id " + std::to_string(type_id) +
                 " has no element type");
            ok = false;
            break;
        }
        Layout element;
        if (!child(record->base_type_id, element)) {
            ok = false;
            break;
        }
        if (record->array_bounds.empty()) {
            fail("array type id " + std::to_string(type_id) +
                 " has no array bounds");
            ok = false;
            break;
        }
        std::uint64_t count = 1;
        for (std::uint64_t bound : record->array_bounds) {
            if (bound != 0 &&
                count > std::numeric_limits<std::uint64_t>::max() / bound) {
                fail("array layout overflow for type id " +
                     std::to_string(type_id));
                ok = false;
                break;
            }
            count *= bound;
        }
        if (!ok) break;
        if (count != 0 &&
            element.size > std::numeric_limits<std::uint64_t>::max() / count) {
            fail("array layout overflow for type id " +
                 std::to_string(type_id));
            ok = false;
            break;
        }
        result.size = count == 0 ? 0 : element.size * count;
        result.align = element.align;
        break;
    }
    case rcif::TypeKind::Function:
    case rcif::TypeKind::Method:
        result.size = 8;
        result.align = 8;
        break;
    default:
        fail("type id " + std::to_string(type_id) + " has D17 kind " +
             std::to_string(static_cast<unsigned>(record->kind)) +
             ", which has no D17 value layout in the D37 stage");
        ok = false;
        break;
    }
    visiting.pop_back();
    if (!ok) return false;
    layouts_.emplace(type_id, result);
    out = result;
    return true;
}

bool Lowerer::value_slots(std::uint64_t type_id, std::uint32_t& slots,
                          const std::string& context) {
    if (type_id == 0) {
        return fail(context + ": type id 0 is not a value type");
    }
    const rcif::TypeRecord* record = find_type(type_id);
    if (record == nullptr) {
        return fail(context + ": type id " + std::to_string(type_id) +
                    " is not in the D17 TYPES table");
    }
    if (record->kind == rcif::TypeKind::Void) {
        slots = 0;
        return true;
    }
    Layout layout;
    if (!layout_of(type_id, layout)) return false;
    if (layout.size == 0) {
        return fail(context + ": type id " + std::to_string(type_id) +
                    " has zero size");
    }
    if (layout.size > std::numeric_limits<std::uint64_t>::max() - 7) {
        return fail(context + ": type size overflow for type id " +
                    std::to_string(type_id));
    }
    const std::uint64_t count = (layout.size + 7) / 8;
    if (count > std::numeric_limits<std::uint32_t>::max()) {
        return fail(context + ": type id " + std::to_string(type_id) +
                    " occupies more than 2^32-1 stack slots");
    }
    slots = static_cast<std::uint32_t>(count);
    return true;
}

bool Lowerer::resolve_global_symbol(std::uint64_t symbol_id,
                                    std::uint32_t& index,
                                    const std::string& context) {
    auto found = symbol_by_id_.find(symbol_id);
    if (found == symbol_by_id_.end()) {
        return fail(context + ": symbol id " + std::to_string(symbol_id) +
                    " is not in the D17 SYMBOLS table");
    }
    const rcif::Symbol& symbol = *found->second;
    if (symbol.kind != rcif::SymbolKind::Global) {
        return fail(context + ": symbol id " + std::to_string(symbol_id) +
                    " is not a Global symbol");
    }
    auto mapped = global_index_by_id_.find(symbol.definition_ref);
    if (mapped == global_index_by_id_.end()) {
        return fail(context + ": Global symbol " + std::to_string(symbol_id) +
                    " definition_ref " + std::to_string(symbol.definition_ref) +
                    " is not in the D17 GLOBALS table");
    }
    if (globals_[mapped->second].symbol_id != symbol_id) {
        return fail(context + ": Global symbol " + std::to_string(symbol_id) +
                    " does not match its D17 Global record");
    }
    return to_u32(mapped->second, "global index", index);
}

bool Lowerer::resolve_function_symbol(std::uint64_t symbol_id,
                                      std::uint32_t& index,
                                      std::uint64_t* signature,
                                      const std::string& context) {
    auto found = symbol_by_id_.find(symbol_id);
    if (found == symbol_by_id_.end()) {
        return fail(context + ": symbol id " + std::to_string(symbol_id) +
                    " is not in the D17 SYMBOLS table");
    }
    const rcif::Symbol& symbol = *found->second;
    if (symbol.kind != rcif::SymbolKind::Function) {
        return fail(context + ": symbol id " + std::to_string(symbol_id) +
                    " is not a Function symbol");
    }
    auto mapped = d17_func_index_.find(symbol.definition_ref);
    if (mapped == d17_func_index_.end()) {
        return fail(context + ": Function symbol " + std::to_string(symbol_id) +
                    " definition_ref " + std::to_string(symbol.definition_ref) +
                    " is not a D17 function id");
    }
    std::uint32_t function_index = 0;
    if (!to_u32(mapped->second, "function id", function_index)) return false;
    if (functions_[function_index].symbol_id != symbol_id) {
        return fail(context + ": Function symbol " + std::to_string(symbol_id) +
                    " does not match its D17 function record");
    }
    if (signature != nullptr) {
        std::uint32_t parameters = 0;
        std::uint64_t return_type = 0;
        if (!function_signature(symbol.signature_ref, context, parameters,
                                return_type)) {
            return false;
        }
        *signature = symbol.signature_ref;
    }
    index = function_index;
    return true;
}

bool Lowerer::translate_block(const rcif::Function& source,
                              std::size_t block_index, D37Function& function,
                              std::vector<RCSInstr>& code,
                              std::vector<Fixup>& fixups,
                              std::uint64_t& max_locals,
                              std::uint64_t& max_stack) {
    const rcif::Block& block = source.blocks[block_index];
    const std::string block_context =
        "function " + std::to_string(source.func_id) + " block " +
        std::to_string(block.block_id);
    VStack stack;
    const std::size_t count = block.instructions.size();
    for (std::size_t index = 0; index < count; ++index) {
        const rcif::Instruction& instruction = block.instructions[index];
        const bool last = index + 1 == count;
        const rcif::Opcode opcode = static_cast<rcif::Opcode>(instruction.opcode);
        const std::string context =
            block_context + " instruction " + std::to_string(index) + " (" +
            d17_opcode_name(instruction.opcode) + ")";
        auto emit = [&](RCSOpcode out_opcode, std::uint8_t flags,
                        std::uint16_t aux, std::uint32_t a, std::uint32_t b) {
            code.push_back(rcs_make_instr(out_opcode, flags, aux, a, b));
        };

        if (rcif::is_terminator_opcode(instruction.opcode) && !last) {
            return fail(context + ": terminator appears before the end of the block");
        }

        switch (opcode) {
        case rcif::Opcode::Nop:
            if (!check_operands(instruction, {}, context)) return false;
            emit(RCSOpcode::NOP, 0, 0, 0, 0);
            break;
        case rcif::Opcode::Const: {
            if (!check_operands(instruction, {rcif::OperandKind::ConstId},
                                context)) {
                return false;
            }
            const std::uint64_t constant_id = instruction.operands[0].value;
            auto found = const_index_by_id_.find(constant_id);
            if (found == const_index_by_id_.end()) {
                return fail(context + ": constant id " +
                            std::to_string(constant_id) +
                            " is not in the D17 CONST table");
            }
            const rcif::Constant& constant = consts_.constants[found->second];
            if (instruction.type_ref != 0 && constant.type_ref != 0 &&
                instruction.type_ref != constant.type_ref) {
                return fail(context + ": type_ref " +
                            std::to_string(instruction.type_ref) +
                            " disagrees with the constant's type_ref " +
                            std::to_string(constant.type_ref));
            }
            const std::uint64_t type_id =
                instruction.type_ref != 0 ? instruction.type_ref : constant.type_ref;
            if (type_id == 0) {
                return fail(context + ": CONST has no type id");
            }
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            if (!to_u32(found->second, "constant index", a)) return false;
            if (!to_u32(type_id, "type id", b)) return false;
            if (constant.kind == rcif::ConstKind::Null) {
                emit(RCSOpcode::PUSH_NULL, 0, 0, 0, b);
            } else {
                emit(RCSOpcode::PUSH_CONST, 0, 0, a, b);
            }
            if (!push_value(stack, type_id, context)) return false;
            break;
        }
        case rcif::Opcode::Arg: {
            if (!check_operands(instruction, {rcif::OperandKind::Immediate},
                                context)) {
                return false;
            }
            const std::uint64_t slot = instruction.operands[0].value;
            if (slot >= function.parameter_count) {
                return fail(context + ": ARG slot " + std::to_string(slot) +
                            " is outside the " +
                            std::to_string(function.parameter_count) +
                            " parameter slots of the function");
            }
            if (instruction.type_ref == 0) {
                return fail(context + ": ARG has no value type id");
            }
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            if (!to_u32(slot, "parameter slot", a)) return false;
            if (!to_u32(instruction.type_ref, "type id", b)) return false;
            emit(RCSOpcode::LOAD_LOCAL, 0, 0, a, b);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            max_locals = std::max<std::uint64_t>(max_locals, slot + 1);
            break;
        }
        case rcif::Opcode::Local: {
            if (!check_operands(instruction, {rcif::OperandKind::Immediate},
                                context)) {
                return false;
            }
            const std::uint64_t slot = instruction.operands[0].value;
            if (instruction.type_ref == 0) {
                return fail(context + ": LOCAL has no value type id");
            }
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            if (!to_u32(slot, "local slot", a)) return false;
            if (!to_u32(instruction.type_ref, "type id", b)) return false;
            emit(RCSOpcode::LOAD_LOCAL, 0, 0, a, b);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            max_locals = std::max<std::uint64_t>(max_locals, slot + 1);
            break;
        }
        case rcif::Opcode::Global: {
            if (!check_operands(instruction, {rcif::OperandKind::SymbolId},
                                context)) {
                return false;
            }
            std::uint32_t a = 0;
            if (!resolve_global_symbol(instruction.operands[0].value, a, context)) {
                return false;
            }
            if (instruction.type_ref == 0) {
                return fail(context + ": GLOBAL has no value type id");
            }
            std::uint32_t b = 0;
            if (!to_u32(instruction.type_ref, "type id", b)) return false;
            emit(RCSOpcode::LOAD_GLOBAL, 0, 0, a, b);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::Load: {
            if (!check_operands(instruction, {}, context)) return false;
            StackEntry address;
            if (!pop_value(stack, address, context)) return false;
            std::uint64_t pointee = 0;
            if (!pointer_pointee(address.type_id, pointee, context)) return false;
            if (instruction.type_ref == 0) {
                return fail(context + ": LOAD has no value type id");
            }
            std::uint32_t b = 0;
            if (!to_u32(instruction.type_ref, "type id", b)) return false;
            emit(RCSOpcode::LOAD_IND, 0, 0, 0, b);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::Store: {
            if (!check_operands(instruction, {}, context)) return false;
            StackEntry address;
            if (!pop_value(stack, address, context)) return false;
            std::uint64_t pointee = 0;
            if (!pointer_pointee(address.type_id, pointee, context)) return false;
            StackEntry value;
            if (!pop_value(stack, value, context)) return false;
            std::uint32_t b = 0;
            if (!to_u32(pointee, "type id", b)) return false;
            emit(RCSOpcode::STORE_IND, 0, 0, 0, b);
            break;
        }
        case rcif::Opcode::AddrLocal: {
            if (!check_operands(instruction, {rcif::OperandKind::Immediate},
                                context)) {
                return false;
            }
            const std::uint64_t slot = instruction.operands[0].value;
            if (instruction.type_ref == 0) {
                return fail(context + ": ADDR_LOCAL has no pointer type id");
            }
            std::uint64_t pointee = 0;
            if (!pointer_pointee(instruction.type_ref, pointee, context)) {
                return false;
            }
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            if (!to_u32(slot, "local slot", a)) return false;
            if (!to_u32(instruction.type_ref, "type id", b)) return false;
            emit(RCSOpcode::LOCAL_ADDR, 0, 0, a, b);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            max_locals = std::max<std::uint64_t>(max_locals, slot + 1);
            break;
        }
        case rcif::Opcode::AddrGlobal: {
            if (!check_operands(instruction, {rcif::OperandKind::SymbolId},
                                context)) {
                return false;
            }
            std::uint32_t a = 0;
            if (!resolve_global_symbol(instruction.operands[0].value, a, context)) {
                return false;
            }
            if (instruction.type_ref == 0) {
                return fail(context + ": ADDR_GLOBAL has no pointer type id");
            }
            std::uint64_t pointee = 0;
            if (!pointer_pointee(instruction.type_ref, pointee, context)) {
                return false;
            }
            std::uint32_t b = 0;
            if (!to_u32(instruction.type_ref, "type id", b)) return false;
            emit(RCSOpcode::GLOBAL_ADDR, 0, 0, a, b);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::AddrField: {
            if (!check_operands(instruction, {rcif::OperandKind::Immediate},
                                context)) {
                return false;
            }
            StackEntry base;
            if (!pop_value(stack, base, context)) return false;
            std::uint64_t owner = 0;
            if (!pointer_pointee(base.type_id, owner, context)) return false;
            const rcif::TypeRecord* owner_record = find_type(owner);
            if (owner_record == nullptr) {
                return fail(context + ": field owner type id " +
                            std::to_string(owner) +
                            " is not in the D17 TYPES table");
            }
            if (owner_record->kind != rcif::TypeKind::Struct &&
                owner_record->kind != rcif::TypeKind::Class) {
                return fail(context + ": field owner type id " +
                            std::to_string(owner) +
                            " is not a struct/class type");
            }
            std::uint64_t field_count = 0;
            for (const rcif::TypeItem& item : owner_record->items) {
                if (item.role == rcif::TypeItemRole::Field) ++field_count;
            }
            const std::uint64_t field_index = instruction.operands[0].value;
            if (field_index >= field_count) {
                return fail(context + ": field index " +
                            std::to_string(field_index) +
                            " is outside type id " + std::to_string(owner) +
                            "'s " + std::to_string(field_count) + " fields");
            }
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            if (!to_u32(field_index, "field id", a)) return false;
            if (!to_u32(owner, "owner type id", b)) return false;
            emit(RCSOpcode::FIELD_ADDR, 0, 0, a, b);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::AddrElem: {
            if (!check_operands(instruction, {}, context)) return false;
            StackEntry index;
            if (!pop_value(stack, index, context)) return false;
            StackEntry base;
            if (!pop_value(stack, base, context)) return false;
            if (instruction.type_ref == 0) {
                return fail(context + ": ADDR_ELEM has no result pointer type id");
            }
            std::uint64_t element = 0;
            if (!pointer_pointee(instruction.type_ref, element, context)) {
                return false;
            }
            Layout element_layout;
            if (!layout_of(element, element_layout)) return false;
            if (element_layout.size == 0) {
                return fail(context + ": element type id " +
                            std::to_string(element) + " has zero size");
            }
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            if (!to_u32(element_layout.size, "element stride", a)) return false;
            if (!to_u32(element, "element type id", b)) return false;
            emit(RCSOpcode::ELEM_ADDR, 0, 0, a, b);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::Add:
        case rcif::Opcode::Sub:
        case rcif::Opcode::Mul:
        case rcif::Opcode::Div:
        case rcif::Opcode::Mod:
        case rcif::Opcode::And:
        case rcif::Opcode::Or:
        case rcif::Opcode::Xor:
        case rcif::Opcode::Shl:
        case rcif::Opcode::Shr:
        case rcif::Opcode::Eq:
        case rcif::Opcode::Ne:
        case rcif::Opcode::Lt:
        case rcif::Opcode::Le:
        case rcif::Opcode::Gt:
        case rcif::Opcode::Ge: {
            if (!check_operands(instruction, {}, context)) return false;
            StackEntry rhs;
            if (!pop_value(stack, rhs, context)) return false;
            StackEntry lhs;
            if (!pop_value(stack, lhs, context)) return false;
            RCSOpcode target = RCSOpcode::ADD;
            bool comparison = false;
            switch (opcode) {
            case rcif::Opcode::Add: target = RCSOpcode::ADD; break;
            case rcif::Opcode::Sub: target = RCSOpcode::SUB; break;
            case rcif::Opcode::Mul: target = RCSOpcode::MUL; break;
            case rcif::Opcode::Div: target = RCSOpcode::DIV; break;
            case rcif::Opcode::Mod: target = RCSOpcode::MOD; break;
            case rcif::Opcode::And: target = RCSOpcode::BAND; break;
            case rcif::Opcode::Or: target = RCSOpcode::BOR; break;
            case rcif::Opcode::Xor: target = RCSOpcode::BXOR; break;
            case rcif::Opcode::Shl: target = RCSOpcode::SHL; break;
            case rcif::Opcode::Shr: target = RCSOpcode::SHR; break;
            case rcif::Opcode::Eq: target = RCSOpcode::EQ; comparison = true; break;
            case rcif::Opcode::Ne: target = RCSOpcode::NE; comparison = true; break;
            case rcif::Opcode::Lt: target = RCSOpcode::LT; comparison = true; break;
            case rcif::Opcode::Le: target = RCSOpcode::LE; comparison = true; break;
            case rcif::Opcode::Gt: target = RCSOpcode::GT; comparison = true; break;
            case rcif::Opcode::Ge: target = RCSOpcode::GE; comparison = true; break;
            default: break;
            }
            const std::uint64_t signed_type =
                comparison ? lhs.type_id : instruction.type_ref;
            const std::uint8_t flags =
                signed_integer_type(signed_type) ? kRcsFlagSigned : 0;
            emit(target, flags, 0, 0, 0);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::Neg:
        case rcif::Opcode::Not:
        case rcif::Opcode::Lnot: {
            if (!check_operands(instruction, {}, context)) return false;
            StackEntry operand;
            if (!pop_value(stack, operand, context)) return false;
            RCSOpcode target = RCSOpcode::NEG;
            if (opcode == rcif::Opcode::Not) target = RCSOpcode::BNOT;
            if (opcode == rcif::Opcode::Lnot) target = RCSOpcode::NOT;
            const std::uint8_t flags =
                (opcode != rcif::Opcode::Lnot &&
                 signed_integer_type(instruction.type_ref))
                    ? kRcsFlagSigned
                    : 0;
            emit(target, flags, 0, 0, 0);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::Cast: {
            if (!check_operands(instruction, {}, context)) return false;
            StackEntry source_value;
            if (!pop_value(stack, source_value, context)) return false;
            if (instruction.type_ref == 0) {
                return fail(context + ": CAST has no target type id");
            }
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            if (!to_u32(instruction.type_ref, "target type id", a)) return false;
            if (!to_u32(source_value.type_id, "source type id", b)) return false;
            emit(RCSOpcode::CONVERT, 0, 0, a, b);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::Call: {
            if (!check_operands(instruction, {rcif::OperandKind::SymbolId},
                                context)) {
                return false;
            }
            std::uint32_t callee = 0;
            if (!resolve_function_symbol(instruction.operands[0].value, callee,
                                         nullptr, context)) {
                return false;
            }
            const std::uint32_t argc = functions_[callee].parameter_count;
            for (std::uint32_t i = 0; i < argc; ++i) {
                StackEntry argument;
                if (!pop_value(stack, argument, context)) return false;
            }
            emit(RCSOpcode::CALL, 0, 0, callee, argc);
            if (instruction.type_ref != 0) {
                if (!push_value(stack, instruction.type_ref, context)) return false;
            }
            break;
        }
        case rcif::Opcode::CallIndirect: {
            if (!check_operands(instruction, {rcif::OperandKind::Immediate},
                                context)) {
                return false;
            }
            const std::uint64_t argc64 = instruction.operands[0].value;
            if (argc64 > std::numeric_limits<std::uint32_t>::max()) {
                return fail(context + ": CALL_INDIRECT argc " +
                            std::to_string(argc64) + " exceeds 32 bits");
            }
            const std::size_t argc = static_cast<std::size_t>(argc64);
            if (stack.entries.size() < argc + 1) {
                return fail(context + ": CALL_INDIRECT needs " +
                            std::to_string(argc + 1) +
                            " values (function value plus arguments) on the stack, "
                            "found " + std::to_string(stack.entries.size()));
            }
            const std::size_t function_entry_index =
                stack.entries.size() - argc - 1;
            const StackEntry function_entry = stack.entries[function_entry_index];
            if (function_entry.slots != 1) {
                return fail(context + ": CALL_INDIRECT function value occupies " +
                            std::to_string(function_entry.slots) +
                            " slots; expected 1");
            }
            if (!function_value_type(function_entry.type_id, context)) return false;
            std::uint64_t argument_slots = 0;
            for (std::size_t i = function_entry_index + 1;
                 i < stack.entries.size(); ++i) {
                argument_slots += stack.entries[i].slots;
            }
            if (stack.depth < argument_slots + 1) {
                return fail(context + ": internal CALL_INDIRECT stack mismatch");
            }
            const std::uint64_t slot_index =
                stack.depth - argument_slots - 1;
            for (std::size_t i = 0; i < argc + 1; ++i) {
                StackEntry discarded;
                if (!pop_value(stack, discarded, context)) return false;
            }
            if (stack.depth != slot_index) {
                return fail(context + ": internal CALL_INDIRECT stack mismatch");
            }
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            if (!to_u32(slot_index, "function value stack slot", a)) return false;
            if (!to_u32(argc, "argument count", b)) return false;
            emit(RCSOpcode::CALL_INDIRECT, 0, 0, a, b);
            if (instruction.type_ref != 0) {
                if (!push_value(stack, instruction.type_ref, context)) return false;
            }
            break;
        }
        case rcif::Opcode::CallNative: {
            if (!check_operands(instruction, {rcif::OperandKind::ImportId},
                                context)) {
                return false;
            }
            const std::uint64_t import_id = instruction.operands[0].value;
            auto found = import_index_by_id_.find(import_id);
            if (found == import_index_by_id_.end()) {
                return fail(context + ": import id " +
                            std::to_string(import_id) +
                            " is not in the D17 IMPORTS table");
            }
            const std::uint32_t argc = import_parameter_counts_[found->second];
            for (std::uint32_t i = 0; i < argc; ++i) {
                StackEntry argument;
                if (!pop_value(stack, argument, context)) return false;
            }
            std::uint32_t a = 0;
            if (!to_u32(found->second, "import id", a)) return false;
            emit(RCSOpcode::CALL_EXT, 0, 0, a, argc);
            if (instruction.type_ref != 0) {
                if (!push_value(stack, instruction.type_ref, context)) return false;
            }
            break;
        }
        case rcif::Opcode::Ret: {
            if (!check_operands(instruction, {}, context)) return false;
            if (instruction.type_ref != 0) {
                StackEntry value;
                if (!pop_value(stack, value, context)) return false;
                std::uint32_t a = 0;
                if (!to_u32(instruction.type_ref, "return type id", a)) return false;
                emit(RCSOpcode::RET, 0, 0, a, 0);
            } else {
                emit(RCSOpcode::RET_VOID, 0, 0, 0, 0);
            }
            break;
        }
        case rcif::Opcode::Br: {
            if (!check_operands(instruction, {rcif::OperandKind::BlockId},
                                context)) {
                return false;
            }
            Fixup fixup;
            fixup.instruction = code.size();
            fixup.target_block_id = instruction.operands[0].value;
            fixups.push_back(fixup);
            emit(RCSOpcode::JMP, 0, 0, 0, 0);
            break;
        }
        case rcif::Opcode::CondBr: {
            if (!check_operands(instruction,
                                {rcif::OperandKind::BlockId,
                                 rcif::OperandKind::BlockId},
                                context)) {
                return false;
            }
            StackEntry condition;
            if (!pop_value(stack, condition, context)) return false;
            const std::uint64_t true_block = instruction.operands[0].value;
            const std::uint64_t false_block = instruction.operands[1].value;
            Fixup false_fixup;
            false_fixup.instruction = code.size();
            false_fixup.target_block_id = false_block;
            fixups.push_back(false_fixup);
            emit(RCSOpcode::JZ, 0, 0, 0, 0);
            Fixup true_fixup;
            true_fixup.instruction = code.size();
            true_fixup.target_block_id = true_block;
            fixups.push_back(true_fixup);
            emit(RCSOpcode::JMP, 0, 0, 0, 0);
            break;
        }
        case rcif::Opcode::Unreachable: {
            if (!check_operands(instruction, {}, context)) return false;
            const bool follows_exit =
                index != 0 &&
                block.instructions[index - 1].opcode ==
                    static_cast<std::uint16_t>(rcif::Opcode::Exit);
            if (follows_exit) {
                // The D17 lowering closes an exit path with EXIT +
                // UNREACHABLE.  D37 EXIT already ends the path, so the
                // structural terminator is dropped.
                break;
            }
            // M0 F1: a reachable D17 UNREACHABLE without a preceding EXIT is
            // the runtime trap for a non-void function that reaches its
            // implicit end.  It has no operands, no stack effect and no
            // successor; VM/JIT/AOT raise E_RUNTIME_NO_RETURN.
            emit(RCSOpcode::UNREACHABLE, 0, 0, 0, 0);
            break;
        }
        case rcif::Opcode::Pop: {
            if (!check_operands(instruction, {}, context)) return false;
            StackEntry value;
            if (!pop_value(stack, value, context)) return false;
            std::uint32_t b = 0;
            if (!to_u32(value.type_id, "discarded value type id", b)) return false;
            emit(RCSOpcode::POP, 0, 0, 0, b);
            break;
        }
        case rcif::Opcode::Exit: {
            if (!check_operands(instruction, {}, context)) return false;
            StackEntry exit_code;
            if (!pop_value(stack, exit_code, context)) return false;
            emit(RCSOpcode::EXIT, 0, 0, 0, 0);
            break;
        }
        case rcif::Opcode::LoadFunc: {
            if (!check_operands(instruction, {rcif::OperandKind::SymbolId},
                                context)) {
                return false;
            }
            std::uint32_t callee = 0;
            std::uint64_t signature = 0;
            if (!resolve_function_symbol(instruction.operands[0].value, callee,
                                         &signature, context)) {
                return false;
            }
            if (instruction.type_ref == 0) {
                return fail(context + ": LOAD_FUNC has no result type id");
            }
            if (!function_value_type(instruction.type_ref, context)) return false;
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            if (!to_u32(callee, "function id", a)) return false;
            if (!to_u32(signature, "function signature type id", b)) return false;
            emit(RCSOpcode::LOAD_FUNC, 0, 0, a, b);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::New: {
            // M1D-B2b: D17 New carries the result pointer type in type_ref for
            // both class and non-class objects. D37 NEW_OBJECT takes the object
            // type id in `a` and pushes its pointer; the allocated object is
            // zero-initialized by every engine.
            if (!check_operands(instruction, {}, context)) return false;
            if (instruction.type_ref == 0) {
                return fail(context + ": NEW has no result pointer type id");
            }
            std::uint64_t pointee = 0;
            if (!pointer_pointee(instruction.type_ref, pointee, context)) {
                return false;
            }
            const rcif::TypeRecord* object = find_type(pointee);
            if (object == nullptr || object->kind == rcif::TypeKind::Void ||
                object->kind == rcif::TypeKind::Reference ||
                object->kind == rcif::TypeKind::RvalueReference ||
                object->kind == rcif::TypeKind::Function ||
                object->kind == rcif::TypeKind::Method) {
                return fail(context + ": NEW object type id " +
                            std::to_string(pointee) +
                            " is not an allocatable object type");
            }
            std::uint32_t a = 0;
            if (!to_u32(pointee, "NEW object type id", a)) return false;
            Layout layout;
            if (!layout_of(pointee, layout)) return false;
            emit(RCSOpcode::NEW_OBJECT, 0, 0, a, 0);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::NewArray: {
            // M1D-B2b: D17 NewArray carries the result pointer type in type_ref
            // and leaves the runtime element count on the stack. D37 NEW_ARRAY
            // takes the element type id in `a` and pops that count.
            if (!check_operands(instruction, {}, context)) return false;
            if (instruction.type_ref == 0) {
                return fail(context +
                            ": NEW_ARRAY has no result pointer type id");
            }
            std::uint64_t element = 0;
            if (!pointer_pointee(instruction.type_ref, element, context)) {
                return false;
            }
            const rcif::TypeRecord* object = find_type(element);
            if (object == nullptr || object->kind == rcif::TypeKind::Void ||
                object->kind == rcif::TypeKind::Reference ||
                object->kind == rcif::TypeKind::RvalueReference ||
                object->kind == rcif::TypeKind::Function ||
                object->kind == rcif::TypeKind::Method) {
                return fail(context + ": NEW_ARRAY element type id " +
                            std::to_string(element) +
                            " is not an allocatable element type");
            }
            StackEntry count;
            if (!pop_value(stack, count, context)) return false;
            if (!integer_type(count.type_id)) {
                return fail(context + ": NEW_ARRAY element count type id " +
                            std::to_string(count.type_id) +
                            " is not an integer type");
            }
            std::uint32_t a = 0;
            if (!to_u32(element, "NEW_ARRAY element type id", a)) return false;
            Layout layout;
            if (!layout_of(element, layout)) return false;
            emit(RCSOpcode::NEW_ARRAY, 0, 0, a, 0);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::ArrayLength: {
            // M1D-B2b: D17 ARRAY_LENGTH carries the result integer type in
            // type_ref and pops one pointer to a live heap allocation. D37
            // ARRAY_LENGTH has a = b = 0 and pushes the 64-bit element count;
            // the lowering always uses D17 long, so require that exact width and
            // signedness to keep the D17 stack type and the D37 verifier's
            // pushed type in agreement.
            if (!check_operands(instruction, {}, context)) return false;
            if (instruction.type_ref == 0) {
                return fail(context + ": ARRAY_LENGTH has no result type id");
            }
            Layout result_layout;
            if (!layout_of(instruction.type_ref, result_layout) ||
                result_layout.size != 8 ||
                !signed_integer_type(instruction.type_ref)) {
                return fail(context + ": ARRAY_LENGTH result type id " +
                            std::to_string(instruction.type_ref) +
                            " is not a 64-bit signed integer");
            }
            StackEntry operand;
            if (!pop_value(stack, operand, context)) return false;
            std::uint64_t pointee = 0;
            if (!pointer_pointee(operand.type_id, pointee, context)) {
                return false;
            }
            const rcif::TypeRecord* object = find_type(pointee);
            if (object == nullptr || object->kind == rcif::TypeKind::Void ||
                object->kind == rcif::TypeKind::Reference ||
                object->kind == rcif::TypeKind::RvalueReference ||
                object->kind == rcif::TypeKind::Function ||
                object->kind == rcif::TypeKind::Method) {
                return fail(context + ": ARRAY_LENGTH operand points at type id " +
                            std::to_string(pointee) +
                            ", which is not an allocatable object type");
            }
            emit(RCSOpcode::ARRAY_LENGTH, 0, 0, 0, 0);
            if (!push_value(stack, instruction.type_ref, context)) return false;
            break;
        }
        case rcif::Opcode::Delete: {
            // M1D-B2b: DELETE frees one object/array allocation. The destructor
            // chain (class targets) was already emitted by the D17 lowering;
            // null is a runtime no-op and a non-heap/stale/interior pointer is
            // rejected by each engine's allocation registry.
            if (!check_operands(instruction, {}, context)) return false;
            if (instruction.type_ref != 0) {
                std::uint64_t pointee = 0;
                if (!pointer_pointee(instruction.type_ref, pointee, context)) {
                    return false;
                }
                const rcif::TypeRecord* object = find_type(pointee);
                if (object == nullptr || object->kind == rcif::TypeKind::Void ||
                    object->kind == rcif::TypeKind::Reference ||
                    object->kind == rcif::TypeKind::RvalueReference ||
                    object->kind == rcif::TypeKind::Function ||
                    object->kind == rcif::TypeKind::Method) {
                    return fail(context + ": DELETE pointee type id " +
                                std::to_string(pointee) +
                                " is not a deletable object type");
                }
            }
            StackEntry value;
            if (!pop_value(stack, value, context)) return false;
            if (instruction.type_ref != 0 &&
                value.type_id != instruction.type_ref) {
                return fail(context + ": DELETE type_ref " +
                            std::to_string(instruction.type_ref) +
                            " disagrees with the operand type id " +
                            std::to_string(value.type_id));
            }
            emit(RCSOpcode::DELETE, 0, 0, 0, 0);
            break;
        }
        default:
            return fail(context + ": D17 instruction " +
                        d17_opcode_name(instruction.opcode) +
                        " is not supported by the D37 stage");
        }
    }
    if (!stack.entries.empty() || stack.depth != 0) {
        return fail(block_context + ": block leaves " +
                    std::to_string(stack.entries.size()) +
                    " value(s) on the evaluation stack at its terminator");
    }
    if (stack.max > max_stack) max_stack = stack.max;
    return true;
}

bool Lowerer::verify() {
    if (constants_.size() > std::numeric_limits<std::uint32_t>::max() ||
        globals_.size() > std::numeric_limits<std::uint32_t>::max() ||
        imports_.size() > std::numeric_limits<std::uint32_t>::max() ||
        functions_.size() > std::numeric_limits<std::uint32_t>::max()) {
        return fail("module table exceeds a 32-bit D37 count");
    }
    for (const D37Function& function : functions_) {
        const rc::format::Bytes encoded = rcs_encode_stream(function.code);
        std::vector<RCSInstr> decoded;
        std::string detail;
        if (!rcs_decode_stream(encoded, decoded, &detail)) {
            return fail_verify("function " + std::to_string(function.d17_func_id) +
                               " instruction stream does not decode: " + detail);
        }
        if (decoded.size() != function.code.size()) {
            return fail_verify("function " + std::to_string(function.d17_func_id) +
                               " instruction stream changed size on round-trip");
        }
        for (std::size_t i = 0; i < decoded.size(); ++i) {
            if (decoded[i].op != function.code[i].op ||
                decoded[i].a != function.code[i].a ||
                decoded[i].b != function.code[i].b) {
                return fail_verify("function " +
                                   std::to_string(function.d17_func_id) +
                                   " instruction " + std::to_string(i) +
                                   " changed on round-trip");
            }
        }
        RCSVerifyLimits limits;
        limits.constant_count = static_cast<std::uint32_t>(constants_.size());
        limits.local_count = function.max_locals;
        limits.global_count = static_cast<std::uint32_t>(globals_.size());
        limits.function_count = static_cast<std::uint32_t>(functions_.size());
        limits.import_count = static_cast<std::uint32_t>(imports_.size());
        const RCSVerifyResult result = rcs_verify_stream(decoded, limits);
        if (!result.ok) {
            return fail_verify("function " +
                               std::to_string(function.d17_func_id) +
                               " failed D37 stream verification at pc " +
                               std::to_string(result.pc) + ": " +
                               rcs_verify_error_name(result.error) + ": " +
                               result.detail);
        }
    }
    return true;
}

} // namespace

bool lower_to_d37(const rc::format::rcif::RcifFile& file, D37Module& module,
                  rc::Diagnostics& diagnostics) {
    Lowerer lowerer(file, module, diagnostics);
    return lowerer.run();
}

} // namespace rc::backend
