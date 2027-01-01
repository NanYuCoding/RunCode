#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

namespace rcif = rc::format::rcif;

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

struct Lowered {
    bool compile_ok = false;
    bool lower_ok = false;
    bool roundtrip = false;
    rc::Program program;
    rc::Diagnostics compile_diagnostics;
    rc::Diagnostics lowering_diagnostics;
    rcif::RcifFile file;
    rc::format::Bytes bytes;
    rcif::RcifFile parsed;
};

Lowered lower_source(const char* source) {
    Lowered result;
    rc::Compiler compiler;
    result.compile_ok = compiler.compile(source, result.program,
                                         result.compile_diagnostics, false);
    if (!result.compile_ok) return result;
    result.lower_ok = rc::lower_to_rcif(result.program, compiler.hosts(),
                                        result.file, result.lowering_diagnostics);
    if (!result.lower_ok) return result;
    result.bytes = result.file.serialize();
    result.parsed = rcif::RcifFile::parse(result.bytes);
    result.roundtrip = true;
    return result;
}

Lowered lower_source_with_hosts(const char* source, const rc::HostTable& hosts) {
    Lowered result;
    rc::Compiler compiler(hosts);
    result.compile_ok = compiler.compile(source, result.program,
                                         result.compile_diagnostics, false);
    if (!result.compile_ok) return result;
    result.lower_ok = rc::lower_to_rcif(result.program, compiler.hosts(),
                                        result.file, result.lowering_diagnostics);
    if (!result.lower_ok) return result;
    result.bytes = result.file.serialize();
    result.parsed = rcif::RcifFile::parse(result.bytes);
    result.roundtrip = true;
    return result;
}

bool expect_lowered(const Lowered& lowered, const char* name) {
    CHECK(lowered.compile_ok);
    if (!lowered.compile_ok) {
        std::cerr << "  compile diagnostics for " << name << ":\n"
                  << lowered.compile_diagnostics.format("<test>");
        return false;
    }
    CHECK(lowered.lower_ok);
    if (!lowered.lower_ok) {
        std::cerr << "  lowering diagnostics for " << name << ":\n"
                  << lowered.lowering_diagnostics.format("<test>");
        return false;
    }
    CHECK(lowered.roundtrip);
    return true;
}

// Checker-level rejection: the front end must already refuse the source, so
// the lowerer never sees it. `expected_code` is matched against the formatted
// diagnostics (empty/null means no code requirement).
void expect_compile_rejected(const char* name, const char* source,
                             const char* expected_code = nullptr) {
    Lowered lowered = lower_source(source);
    CHECK(!lowered.compile_ok);
    if (lowered.compile_ok) {
        std::cerr << "  unexpectedly compiled: " << name << '\n';
        return;
    }
    const std::string formatted = lowered.compile_diagnostics.format("<test>");
    if (expected_code) {
        CHECK(formatted.find(expected_code) != std::string::npos);
        if (formatted.find(expected_code) == std::string::npos) {
            std::cerr << "  compile diagnostics for " << name << ":\n"
                      << formatted;
        }
    }
}

void expect_rejected(const char* name, const char* source, int expected_line = 0) {
    Lowered lowered = lower_source(source);
    CHECK(lowered.compile_ok);
    if (!lowered.compile_ok) {
        std::cerr << "  compile diagnostics for " << name << ":\n"
                  << lowered.compile_diagnostics.format("<test>");
        return;
    }
    CHECK(!lowered.lower_ok);
    if (lowered.lower_ok) {
        std::cerr << "  unexpectedly lowered: " << name << '\n';
        return;
    }
    CHECK(!lowered.lowering_diagnostics.entries().empty());
    if (lowered.lowering_diagnostics.entries().empty()) return;
    CHECK(lowered.lowering_diagnostics.entries().front().code ==
          "E_LOWER_UNSUPPORTED");
    const std::string text = lowered.lowering_diagnostics.format("<test>");
    CHECK(text.find("E_LOWER_UNSUPPORTED") != std::string::npos);
    if (expected_line > 0) {
        CHECK(lowered.lowering_diagnostics.entries().front().location.line ==
              expected_line);
    }
}

void expect_program_rejected(const char* name, const rc::Program& program) {
    rc::Diagnostics diagnostics;
    rcif::RcifFile file;
    const bool lowered =
        rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics);
    CHECK(!lowered);
    if (lowered) {
        std::cerr << "  unexpectedly lowered hand-built program: " << name
                  << '\n';
        return;
    }
    CHECK(!diagnostics.entries().empty());
    if (!diagnostics.entries().empty()) {
        CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
    }
}

std::uint16_t op(rcif::Opcode opcode) {
    return static_cast<std::uint16_t>(opcode);
}

std::vector<std::uint16_t> opcodes(const rcif::Function& function,
                                   std::size_t block_index = 0) {
    std::vector<std::uint16_t> result;
    if (block_index >= function.blocks.size()) return result;
    for (const rcif::Instruction& instruction :
         function.blocks[block_index].instructions) {
        result.push_back(instruction.opcode);
    }
    return result;
}

const rcif::Instruction* instruction_at(const rcif::Function& function,
                                        std::size_t block_index,
                                        std::size_t instruction_index) {
    if (block_index >= function.blocks.size()) return nullptr;
    const rcif::Block& block = function.blocks[block_index];
    if (instruction_index >= block.instructions.size()) return nullptr;
    return &block.instructions[instruction_index];
}

const rcif::Block* block_with_id(const rcif::Function& function,
                                 std::uint64_t block_id) {
    for (const rcif::Block& block : function.blocks) {
        if (block.block_id == block_id) return &block;
    }
    return nullptr;
}

bool ends_with_opcode(const rcif::Block* block, rcif::Opcode opcode) {
    if (!block || block->instructions.empty()) return false;
    return block->instructions.back().opcode == op(opcode);
}

bool ends_with_br(const rcif::Block* block, std::uint64_t target) {
    if (!ends_with_opcode(block, rcif::Opcode::Br)) return false;
    const rcif::Instruction& instruction = block->instructions.back();
    return instruction.operands.size() == 1 &&
           instruction.operands[0].kind == rcif::OperandKind::BlockId &&
           instruction.operands[0].value == target;
}

bool ends_with_cond_br(const rcif::Block* block, std::uint64_t true_target,
                       std::uint64_t false_target) {
    if (!ends_with_opcode(block, rcif::Opcode::CondBr)) return false;
    const rcif::Instruction& instruction = block->instructions.back();
    return instruction.operands.size() == 2 &&
           instruction.operands[0].kind == rcif::OperandKind::BlockId &&
           instruction.operands[0].value == true_target &&
           instruction.operands[1].kind == rcif::OperandKind::BlockId &&
           instruction.operands[1].value == false_target;
}

bool has_opcode(const rcif::Block* block, rcif::Opcode opcode) {
    if (!block) return false;
    for (const rcif::Instruction& instruction : block->instructions) {
        if (instruction.opcode == op(opcode)) return true;
    }
    return false;
}

bool uses_local_slot(const rcif::Block* block, std::uint64_t slot) {
    if (!block) return false;
    for (const rcif::Instruction& instruction : block->instructions) {
        if (instruction.opcode != op(rcif::Opcode::Local)) continue;
        if (instruction.operands.size() == 1 &&
            instruction.operands[0].kind == rcif::OperandKind::Immediate &&
            instruction.operands[0].value == slot) {
            return true;
        }
    }
    return false;
}

bool all_blocks_terminated(const rcif::Function& function) {
    for (const rcif::Block& block : function.blocks) {
        if (block.instructions.empty()) return false;
        if (!rcif::is_terminator_opcode(block.instructions.back().opcode)) {
            return false;
        }
    }
    return true;
}

const rcif::TypeRecord* type_record(const rcif::TypeTable& types,
                                    std::uint64_t id) {
    return types.find(id);
}

bool function_signature_is(const rcif::TypeTable& types,
                           const rcif::Symbol& symbol,
                           const std::vector<rcif::TypeKind>& kinds) {
    const rcif::TypeRecord* record = types.find(symbol.signature_ref);
    if (!record || record->kind != rcif::TypeKind::Function) return false;
    if (record->items.size() != kinds.size()) return false;
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        if (record->items[i].role != rcif::TypeItemRole::Return &&
            record->items[i].role != rcif::TypeItemRole::Parameter) {
            return false;
        }
        const rcif::TypeRecord* item_type = types.find(record->items[i].type_id);
        if (!item_type || item_type->kind != kinds[i]) return false;
    }
    return true;
}

const rcif::TypeRecord* named_type_record(const rcif::TypeTable& types,
                                          const rcif::StringTable& strings,
                                          rcif::TypeKind kind,
                                          const std::string& name) {
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind != kind) continue;
        if (record.name_ref >= strings.size()) continue;
        if (strings.at(static_cast<std::uint32_t>(record.name_ref)) == name) {
            return &record;
        }
    }
    return nullptr;
}

// D17 named pointee const: the const variant of a named record shares the
// name/kind with the non-const record, so tests select by flags as well.
const rcif::TypeRecord* named_type_record_with_flags(
    const rcif::TypeTable& types, const rcif::StringTable& strings,
    rcif::TypeKind kind, const std::string& name, std::uint16_t flags) {
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind != kind) continue;
        if (record.flags != flags) continue;
        if (record.name_ref >= strings.size()) continue;
        if (strings.at(static_cast<std::uint32_t>(record.name_ref)) == name) {
            return &record;
        }
    }
    return nullptr;
}

std::size_t count_named_type_records(const rcif::TypeTable& types,
                                     const rcif::StringTable& strings,
                                     rcif::TypeKind kind,
                                     const std::string& name) {
    std::size_t count = 0;
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind != kind) continue;
        if (record.name_ref >= strings.size()) continue;
        if (strings.at(static_cast<std::uint32_t>(record.name_ref)) == name) {
            ++count;
        }
    }
    return count;
}

const rcif::Symbol* symbol_named(const rcif::SymbolTable& symbols,
                                 const rcif::StringTable& strings,
                                 rcif::SymbolKind kind, const std::string& name) {
    for (const rcif::Symbol& symbol : symbols.symbols) {
        if (symbol.kind != kind) continue;
        if (symbol.name_ref >= strings.size()) continue;
        if (strings.at(static_cast<std::uint32_t>(symbol.name_ref)) == name) {
            return &symbol;
        }
    }
    return nullptr;
}

std::vector<const rcif::Symbol*> symbols_named(
    const rcif::SymbolTable& symbols, const rcif::StringTable& strings,
    rcif::SymbolKind kind, const std::string& name) {
    std::vector<const rcif::Symbol*> result;
    for (const rcif::Symbol& symbol : symbols.symbols) {
        if (symbol.kind != kind) continue;
        if (symbol.name_ref >= strings.size()) continue;
        if (strings.at(static_cast<std::uint32_t>(symbol.name_ref)) == name) {
            result.push_back(&symbol);
        }
    }
    return result;
}

// Returns the Field item of a struct record whose name matches `field`.
const rcif::TypeItem* struct_field_item(const rcif::TypeRecord& record,
                                        const rcif::StringTable& strings,
                                        const std::string& field) {
    if (record.kind != rcif::TypeKind::Struct) return nullptr;
    for (const rcif::TypeItem& item : record.items) {
        if (item.role != rcif::TypeItemRole::Field) continue;
        if (item.name_ref >= strings.size()) continue;
        if (strings.at(static_cast<std::uint32_t>(item.name_ref)) == field) {
            return &item;
        }
    }
    return nullptr;
}

const rcif::TypeRecord* array_type_record(const rcif::TypeTable& types,
                                          std::uint64_t element_type_id,
                                          std::uint64_t bound) {
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind != rcif::TypeKind::Array) continue;
        if (record.base_type_id != element_type_id) continue;
        if (record.array_bounds.size() == 1 &&
            record.array_bounds[0] == bound) {
            return &record;
        }
    }
    return nullptr;
}

const rcif::TypeRecord* pointer_type_record(const rcif::TypeTable& types,
                                            std::uint64_t base_type_id,
                                            std::uint16_t flags = 0) {
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind != rcif::TypeKind::Pointer) continue;
        if (record.base_type_id != base_type_id) continue;
        if (record.flags != flags) continue;
        return &record;
    }
    return nullptr;
}

const rcif::TypeRecord* reference_type_record(const rcif::TypeTable& types,
                                              std::uint64_t base_type_id,
                                              std::uint16_t flags = 0) {
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind != rcif::TypeKind::Reference) continue;
        if (record.base_type_id != base_type_id) continue;
        if (record.flags != flags) continue;
        return &record;
    }
    return nullptr;
}

const rcif::TypeRecord* rvalue_reference_type_record(
    const rcif::TypeTable& types, std::uint64_t base_type_id,
    std::uint16_t flags = 0) {
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind != rcif::TypeKind::RvalueReference) continue;
        if (record.base_type_id != base_type_id) continue;
        if (record.flags != flags) continue;
        return &record;
    }
    return nullptr;
}

std::size_t count_type_kind(const rcif::TypeTable& types,
                            rcif::TypeKind kind) {
    std::size_t count = 0;
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind == kind) ++count;
    }
    return count;
}

bool has_null_constant(const rcif::ConstPool& constants,
                       std::uint64_t type_ref) {
    for (const rcif::Constant& constant : constants.constants) {
        if (constant.kind == rcif::ConstKind::Null &&
            constant.type_ref == type_ref) {
            return true;
        }
    }
    return false;
}

bool has_u64_constant_value(const rcif::ConstPool& constants,
                            std::uint64_t value) {
    for (const rcif::Constant& constant : constants.constants) {
        if (constant.kind == rcif::ConstKind::U64 &&
            constant.u64_value == value) {
            return true;
        }
    }
    return false;
}

bool has_i64_constant_value(const rcif::ConstPool& constants,
                            std::int64_t value) {
    for (const rcif::Constant& constant : constants.constants) {
        if (constant.kind == rcif::ConstKind::I64 &&
            constant.i64_value == value) {
            return true;
        }
    }
    return false;
}

bool has_f64_constant_value(const rcif::ConstPool& constants, double value) {
    for (const rcif::Constant& constant : constants.constants) {
        if (constant.kind == rcif::ConstKind::F64 &&
            constant.f64_value == value) {
            return true;
        }
    }
    return false;
}

bool strings_contain(const rcif::StringTable& strings,
                     const std::string& value) {
    std::uint32_t index = 0;
    return strings.find(value, index);
}

bool has_const_kind(const rcif::ConstPool& constants, rcif::ConstKind kind) {
    for (const rcif::Constant& constant : constants.constants) {
        if (constant.kind == kind) return true;
    }
    return false;
}

bool field_items_are(const rcif::TypeRecord* record,
                     const rcif::StringTable& strings,
                     const std::vector<std::string>& names,
                     const std::vector<std::uint64_t>& type_ids) {
    if (!record || record->items.size() != names.size() ||
        type_ids.size() != names.size()) {
        return false;
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
        const rcif::TypeItem& item = record->items[i];
        if (item.role != rcif::TypeItemRole::Field) return false;
        if (item.name_ref >= strings.size()) return false;
        if (strings.at(static_cast<std::uint32_t>(item.name_ref)) != names[i]) {
            return false;
        }
        if (item.type_id != type_ids[i]) return false;
        if (item.flags != 0) return false;
    }
    return true;
}

bool enum_items_are(const rcif::TypeRecord* record,
                    const rcif::StringTable& strings,
                    const std::vector<std::string>& names,
                    const std::vector<std::uint64_t>& values) {
    if (!record || record->items.size() != names.size() ||
        values.size() != names.size()) {
        return false;
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
        const rcif::TypeItem& item = record->items[i];
        if (item.role != rcif::TypeItemRole::EnumValue) return false;
        if (item.name_ref >= strings.size()) return false;
        if (strings.at(static_cast<std::uint32_t>(item.name_ref)) != names[i]) {
            return false;
        }
        if (item.value_bits != values[i]) return false;
    }
    return true;
}

std::size_t opcode_position_in_block(const rcif::Block& block,
                                     rcif::Opcode opcode,
                                     std::size_t nth = 0) {
    std::size_t seen = 0;
    for (std::size_t i = 0; i < block.instructions.size(); ++i) {
        if (block.instructions[i].opcode != op(opcode)) continue;
        if (seen == nth) return i;
        ++seen;
    }
    return static_cast<std::size_t>(-1);
}

std::size_t count_opcode(const rcif::Function& function, rcif::Opcode opcode) {
    std::size_t count = 0;
    for (const rcif::Block& block : function.blocks) {
        for (const rcif::Instruction& instruction : block.instructions) {
            if (instruction.opcode == op(opcode)) ++count;
        }
    }
    return count;
}



// ---------------------------------------------------------------------------
// Basic return and container shape
// ---------------------------------------------------------------------------

void test_return_42() {
    Lowered lowered = lower_source("int main() { return 42; }");
    if (!expect_lowered(lowered, "return 42")) return;

    const rcif::RcifFile& file = lowered.parsed;
    CHECK(file.header.required_features == rcif::kFeatureCore);
    CHECK(file.header.optional_features == 0);
    CHECK(file.header.flags == 0);
    CHECK(file.header.target_id ==
          static_cast<std::uint16_t>(rcif::TargetId::Portable));
    CHECK(file.has(rcif::SegmentId::Ir));
    CHECK(file.has(rcif::SegmentId::Strings));
    CHECK(file.has(rcif::SegmentId::Const));
    CHECK(file.has(rcif::SegmentId::Types));
    CHECK(file.has(rcif::SegmentId::Symbols));
    CHECK(file.has(rcif::SegmentId::Imports));
    CHECK(file.has(rcif::SegmentId::Depends));
    CHECK(file.has(rcif::SegmentId::Globals));
    CHECK(!file.has(rcif::SegmentId::Exports));
    CHECK(!file.has(rcif::SegmentId::Docs));
    CHECK(!file.has(rcif::SegmentId::Debug));
    CHECK(!file.has(rcif::SegmentId::Templates));
    CHECK(file.segments.size() == 8);
    CHECK(file.imports().empty());
    CHECK(file.depends().empty());
    CHECK(file.globals().empty());

    const rcif::TypeTable types = file.types();
    const rcif::StringTable strings = file.strings();
    const rcif::SymbolTable symbols = file.symbols();
    const rcif::ConstPool constants = file.constants();
    const rcif::IrModule module = file.ir();

    CHECK(types.types.size() == 2);
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type != nullptr);
    if (int_type) {
        CHECK(int_type->kind == rcif::TypeKind::Int);
        CHECK(int_type->flags == 0);
    }
    const rcif::TypeRecord* function_type = type_record(types, 2);
    CHECK(function_type != nullptr);
    if (function_type) {
        CHECK(function_type->kind == rcif::TypeKind::Function);
        CHECK(function_type->flags == 0);
        CHECK(function_type->items.size() == 1);
        if (function_type->items.size() == 1) {
            CHECK(function_type->items[0].role == rcif::TypeItemRole::Return);
            CHECK(function_type->items[0].type_id == 1);
            CHECK(function_type->items[0].flags == 0);
        }
    }

    CHECK(strings.size() == 1);
    if (strings.size() == 1) CHECK(strings.at(0) == "main");

    CHECK(symbols.size() == 1);
    if (symbols.size() == 1) {
        const rcif::Symbol& symbol = symbols.symbols[0];
        CHECK(symbol.symbol_id == 1);
        CHECK(symbol.kind == rcif::SymbolKind::Function);
        CHECK(symbol.flags == 0);
        CHECK(symbol.name_ref == 0);
        CHECK(symbol.signature_ref == 2);
        CHECK(symbol.definition_ref == 1);
    }

    CHECK(constants.size() == 1);
    if (constants.size() == 1) {
        const rcif::Constant& constant = constants.constants[0];
        CHECK(constant.id == 0);
        CHECK(constant.kind == rcif::ConstKind::I64);
        CHECK(constant.type_ref == 1);
        CHECK(constant.i64_value == 42);
    }

    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::Function& function = module.functions[0];
        CHECK(function.func_id == 1);
        CHECK(function.symbol_id == 1);
        CHECK(function.target_id == 0);
        CHECK(function.unit_id == 0);
        CHECK(function.flags == 0);
        CHECK(function.local_count == 0);
        CHECK(function.blocks.size() == 1);
        CHECK(function.blocks[0].block_id == 0);
        CHECK(function.blocks[0].instructions.size() == 2);
        const rcif::Instruction* constant = instruction_at(function, 0, 0);
        CHECK(constant != nullptr);
        if (constant) {
            CHECK(constant->opcode == op(rcif::Opcode::Const));
            CHECK(constant->flags == 0);
            CHECK(constant->type_ref == 1);
            CHECK(constant->operands.size() == 1);
            if (constant->operands.size() == 1) {
                CHECK(constant->operands[0].kind == rcif::OperandKind::ConstId);
                CHECK(constant->operands[0].value == 0);
            }
        }
        const rcif::Instruction* ret = instruction_at(function, 0, 1);
        CHECK(ret != nullptr);
        if (ret) {
            CHECK(ret->opcode == op(rcif::Opcode::Ret));
            CHECK(ret->type_ref == 1);
            CHECK(ret->operands.empty());
            CHECK(rcif::is_terminator_opcode(ret->opcode));
        }
    }
}

void test_main_fallthrough() {
    Lowered lowered = lower_source("int main() { }");
    if (!expect_lowered(lowered, "main fallthrough")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::ConstPool constants = lowered.parsed.constants();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 0);
    CHECK(opcodes(function) ==
          (std::vector<std::uint16_t>{op(rcif::Opcode::Const),
                                      op(rcif::Opcode::Ret)}));
    CHECK(constants.size() == 1);
    if (constants.size() == 1) {
        CHECK(constants.constants[0].kind == rcif::ConstKind::I64);
        CHECK(constants.constants[0].i64_value == 0);
        CHECK(constants.constants[0].type_ref == 1);
    }
}

// M0 F1: a non-void function that can fall off its body must lower, ending the
// reachable path in the D17 UNREACHABLE trap (the implicit-end runtime error).
// The EXIT-path structural UNREACHABLE (after EXIT) is a different form.
void test_nonvoid_fallthrough() {
    {
        Lowered lowered = lower_source(
            "int f() { }\n"
            "int main() { return 0; }\n");
        if (!expect_lowered(lowered, "non-void fallthrough uncalled")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() == 2) {
            const rcif::Function& f = module.functions[0];
            CHECK(f.blocks.size() == 1);
            if (f.blocks.size() == 1) {
                const rcif::Instruction& last =
                    f.blocks[0].instructions.back();
                CHECK(last.opcode == op(rcif::Opcode::Unreachable));
                CHECK(last.type_ref == 0);
                CHECK(last.operands.empty());
            }
            CHECK(count_opcode(f, rcif::Opcode::Exit) == 0);
            CHECK(count_opcode(f, rcif::Opcode::Ret) == 0);
        }
    }
    {
        // An explicit return in one branch does not hide the fallthrough path.
        Lowered lowered = lower_source(
            "int f(int x) { if (x > 0) { return 1; } }\n"
            "int main() { return f(1); }\n");
        if (!expect_lowered(lowered, "non-void branch fallthrough")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() == 2) {
            const rcif::Function& f = module.functions[0];
            CHECK(count_opcode(f, rcif::Opcode::Ret) == 1);
            CHECK(count_opcode(f, rcif::Opcode::Unreachable) == 1);
        }
    }
    {
        // Reference-returning functions use the same implicit-end trap.
        Lowered lowered = lower_source(
            "int& f() { }\n"
            "int main() { return 0; }\n");
        if (!expect_lowered(lowered, "reference fallthrough")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() == 2) {
            CHECK(count_opcode(module.functions[0], rcif::Opcode::Ret) == 0);
            CHECK(count_opcode(module.functions[0],
                               rcif::Opcode::Unreachable) == 1);
        }
    }
    {
        // main's implicit return 0 is unchanged: no UNREACHABLE trap.
        Lowered lowered = lower_source("int main() { }\n");
        if (!expect_lowered(lowered, "main implicit return after F1")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 1);
        if (module.functions.size() == 1) {
            const rcif::Function& main_function = module.functions[0];
            CHECK(count_opcode(main_function, rcif::Opcode::Unreachable) == 0);
            CHECK(count_opcode(main_function, rcif::Opcode::Ret) == 1);
        }
    }
    {
        // A void function's implicit end remains RET_VOID (RET with type 0).
        Lowered lowered = lower_source(
            "void v() { }\n"
            "int main() { v(); return 0; }\n");
        if (!expect_lowered(lowered, "void fallthrough after F1")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() == 2) {
            const rcif::Function& v = module.functions[0];
            CHECK(count_opcode(v, rcif::Opcode::Unreachable) == 0);
            CHECK(count_opcode(v, rcif::Opcode::Ret) == 1);
        }
    }
    {
        // exit's structural UNREACHABLE (immediately after EXIT) is unchanged.
        Lowered lowered = lower_source(
            "void stop() { exit(3); }\n"
            "int main() { stop(); return 0; }\n");
        if (!expect_lowered(lowered, "exit structural unreachable")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() == 2) {
            const rcif::Function& stop = module.functions[0];
            CHECK(count_opcode(stop, rcif::Opcode::Exit) == 1);
            CHECK(count_opcode(stop, rcif::Opcode::Unreachable) == 1);
            const rcif::Block& block = stop.blocks[0];
            CHECK(block.instructions.size() >= 2);
            if (block.instructions.size() >= 2) {
                const std::size_t n = block.instructions.size();
                CHECK(block.instructions[n - 2].opcode ==
                      op(rcif::Opcode::Exit));
                CHECK(block.instructions[n - 1].opcode ==
                      op(rcif::Opcode::Unreachable));
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Arithmetic, calls, recursion, overloads and defaults
// ---------------------------------------------------------------------------

void test_arithmetic_and_call() {
    Lowered lowered = lower_source(
        "int add(int a, int b) { return a + b; } "
        "int main() { return add(2, 3); }");
    if (!expect_lowered(lowered, "arithmetic and call")) return;

    const rcif::RcifFile& file = lowered.parsed;
    const rcif::IrModule module = file.ir();
    const rcif::TypeTable types = file.types();
    const rcif::StringTable strings = file.strings();
    const rcif::SymbolTable symbols = file.symbols();
    const rcif::ConstPool constants = file.constants();

    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& add = module.functions[0];
    const rcif::Function& main_function = module.functions[1];

    CHECK(add.func_id == 1);
    CHECK(add.symbol_id == 1);
    CHECK(add.local_count == 2);
    CHECK(opcodes(add) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Arg), op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store), op(rcif::Opcode::Arg),
              op(rcif::Opcode::AddrLocal), op(rcif::Opcode::Store),
              op(rcif::Opcode::Local), op(rcif::Opcode::Local),
              op(rcif::Opcode::Add), op(rcif::Opcode::Ret)}));

    const rcif::Instruction* arg0 = instruction_at(add, 0, 0);
    if (arg0) {
        CHECK(arg0->type_ref == 1);
        CHECK(arg0->operands.size() == 1);
        if (arg0->operands.size() == 1) {
            CHECK(arg0->operands[0].kind == rcif::OperandKind::Immediate);
            CHECK(arg0->operands[0].value == 0);
        }
    }
    const rcif::Instruction* addr0 = instruction_at(add, 0, 1);
    if (addr0) {
        CHECK(addr0->operands.size() == 1);
        if (addr0->operands.size() == 1) {
            CHECK(addr0->operands[0].kind == rcif::OperandKind::Immediate);
            CHECK(addr0->operands[0].value == 0);
        }
        const rcif::TypeRecord* pointer = types.find(addr0->type_ref);
        CHECK(pointer != nullptr);
        if (pointer) {
            CHECK(pointer->kind == rcif::TypeKind::Pointer);
            CHECK(pointer->base_type_id == 1);
        }
    }
    const rcif::Instruction* store = instruction_at(add, 0, 2);
    if (store) CHECK(store->operands.empty());
    const rcif::Instruction* arg1 = instruction_at(add, 0, 3);
    if (arg1) {
        CHECK(arg1->operands.size() == 1);
        if (arg1->operands.size() == 1) {
            CHECK(arg1->operands[0].kind == rcif::OperandKind::Immediate);
            CHECK(arg1->operands[0].value == 1);
        }
    }
    const rcif::Instruction* local0 = instruction_at(add, 0, 6);
    if (local0) {
        CHECK(local0->type_ref == 1);
        CHECK(local0->operands.size() == 1);
        if (local0->operands.size() == 1) {
            CHECK(local0->operands[0].kind == rcif::OperandKind::Immediate);
            CHECK(local0->operands[0].value == 0);
        }
    }
    const rcif::Instruction* local1 = instruction_at(add, 0, 7);
    if (local1) {
        CHECK(local1->operands.size() == 1);
        if (local1->operands.size() == 1) {
            CHECK(local1->operands[0].kind == rcif::OperandKind::Immediate);
            CHECK(local1->operands[0].value == 1);
        }
    }
    const rcif::Instruction* binary = instruction_at(add, 0, 8);
    if (binary) CHECK(binary->type_ref == 1);
    const rcif::Instruction* ret = instruction_at(add, 0, 9);
    if (ret) CHECK(ret->type_ref == 1);

    CHECK(main_function.func_id == 2);
    CHECK(main_function.symbol_id == 2);
    CHECK(main_function.local_count == 0);
    CHECK(opcodes(main_function) ==
          (std::vector<std::uint16_t>{op(rcif::Opcode::Const),
                                      op(rcif::Opcode::Const),
                                      op(rcif::Opcode::Call),
                                      op(rcif::Opcode::Ret)}));
    const rcif::Instruction* call = instruction_at(main_function, 0, 2);
    CHECK(call != nullptr);
    if (call) {
        CHECK(call->type_ref == 1);
        CHECK(call->operands.size() == 1);
        if (call->operands.size() == 1) {
            CHECK(call->operands[0].kind == rcif::OperandKind::SymbolId);
            CHECK(call->operands[0].value == 1);
        }
    }

    CHECK(constants.size() == 2);
    if (constants.size() == 2) {
        CHECK(constants.constants[0].id == 0);
        CHECK(constants.constants[0].kind == rcif::ConstKind::I64);
        CHECK(constants.constants[0].i64_value == 2);
        CHECK(constants.constants[0].type_ref == 1);
        CHECK(constants.constants[1].id == 1);
        CHECK(constants.constants[1].i64_value == 3);
    }

    CHECK(types.types.size() == 4);
    CHECK(types.find(1) && types.find(1)->kind == rcif::TypeKind::Int);
    CHECK(types.find(4) && types.find(4)->kind == rcif::TypeKind::Pointer &&
          types.find(4)->base_type_id == 1);

    CHECK(strings.size() == 2);
    if (strings.size() == 2) {
        CHECK(strings.at(0) == "add");
        CHECK(strings.at(1) == "main");
    }
    CHECK(symbols.size() == 2);
    if (symbols.size() == 2) {
        const rcif::Symbol& add_symbol = symbols.symbols[0];
        CHECK(add_symbol.name_ref == 0);
        CHECK(add_symbol.signature_ref == 2);
        CHECK(add_symbol.definition_ref == 1);
        const rcif::Symbol& main_symbol = symbols.symbols[1];
        CHECK(main_symbol.name_ref == 1);
        CHECK(main_symbol.signature_ref == 3);
        CHECK(main_symbol.definition_ref == 2);
    }
    const rcif::TypeRecord* add_signature = types.find(2);
    CHECK(add_signature != nullptr);
    if (add_signature) {
        CHECK(add_signature->kind == rcif::TypeKind::Function);
        CHECK(add_signature->items.size() == 3);
        if (add_signature->items.size() == 3) {
            CHECK(add_signature->items[0].role == rcif::TypeItemRole::Return);
            CHECK(add_signature->items[1].role == rcif::TypeItemRole::Parameter);
            CHECK(add_signature->items[2].role == rcif::TypeItemRole::Parameter);
            CHECK(add_signature->items[1].name_ref == 0);
            CHECK(add_signature->items[1].default_kind == 0);
            CHECK(add_signature->items[1].default_ref == 0);
            CHECK(add_signature->items[1].flags == 0);
        }
    }
    if (symbols.size() == 2) {
        CHECK(function_signature_is(types, symbols.symbols[0],
                                    {rcif::TypeKind::Int, rcif::TypeKind::Int,
                                     rcif::TypeKind::Int}));
        CHECK(function_signature_is(types, symbols.symbols[1],
                                    {rcif::TypeKind::Int}));
    }
}

void test_recursion() {
    Lowered lowered = lower_source(
        "int loop(int n) { return loop(n); } int main() { return 0; }");
    if (!expect_lowered(lowered, "recursion")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& loop = module.functions[0];
    CHECK(loop.local_count == 1);
    CHECK(opcodes(loop) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Arg), op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store), op(rcif::Opcode::Local),
              op(rcif::Opcode::Call), op(rcif::Opcode::Ret)}));
    const rcif::Instruction* call = instruction_at(loop, 0, 4);
    CHECK(call != nullptr);
    if (call) {
        CHECK(call->operands.size() == 1);
        if (call->operands.size() == 1) {
            CHECK(call->operands[0].kind == rcif::OperandKind::SymbolId);
            CHECK(call->operands[0].value == 1);
        }
        CHECK(call->type_ref == 1);
    }
}

void test_overloads_and_discarded_result() {
    Lowered lowered = lower_source(
        "int pick(int x) { return 1; } "
        "long pick(long x) { return 2; } "
        "int main() { long y = 3; pick(y); return pick(3); }");
    if (!expect_lowered(lowered, "overloads")) return;

    const rcif::RcifFile& file = lowered.parsed;
    const rcif::IrModule module = file.ir();
    const rcif::TypeTable types = file.types();
    const rcif::StringTable strings = file.strings();
    const rcif::SymbolTable symbols = file.symbols();

    CHECK(module.functions.size() == 3);
    if (module.functions.size() != 3) return;
    const rcif::Function& pick_int = module.functions[0];
    const rcif::Function& pick_long = module.functions[1];
    const rcif::Function& main_function = module.functions[2];

    CHECK(pick_int.func_id == 1);
    CHECK(pick_long.func_id == 2);
    CHECK(main_function.func_id == 3);
    CHECK(pick_int.local_count == 1);
    CHECK(pick_long.local_count == 1);
    CHECK(main_function.local_count == 1);

    // long pick(long) converts its int literal return value to long.
    CHECK(opcodes(pick_long) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Arg), op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store), op(rcif::Opcode::Const),
              op(rcif::Opcode::Cast), op(rcif::Opcode::Ret)}));
    const rcif::Instruction* pick_long_ret = instruction_at(pick_long, 0, 5);
    if (pick_long_ret) CHECK(pick_long_ret->type_ref == 2);

    CHECK(main_function.local_count == 1);
    CHECK(opcodes(main_function) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const), op(rcif::Opcode::Cast),
              op(rcif::Opcode::AddrLocal), op(rcif::Opcode::Store),
              op(rcif::Opcode::Local), op(rcif::Opcode::Call),
              op(rcif::Opcode::Pop), op(rcif::Opcode::Const),
              op(rcif::Opcode::Call), op(rcif::Opcode::Ret)}));

    const rcif::Instruction* conversion = instruction_at(main_function, 0, 1);
    if (conversion) CHECK(conversion->type_ref == 2);
    const rcif::Instruction* long_call = instruction_at(main_function, 0, 5);
    CHECK(long_call != nullptr);
    if (long_call) {
        CHECK(long_call->type_ref == 2);
        CHECK(long_call->operands.size() == 1);
        if (long_call->operands.size() == 1) {
            CHECK(long_call->operands[0].kind == rcif::OperandKind::SymbolId);
            CHECK(long_call->operands[0].value == 2);
        }
    }
    const rcif::Instruction* pop = instruction_at(main_function, 0, 6);
    if (pop) {
        CHECK(pop->operands.empty());
        CHECK(pop->type_ref == 0);
    }
    const rcif::Instruction* int_call = instruction_at(main_function, 0, 8);
    CHECK(int_call != nullptr);
    if (int_call) {
        CHECK(int_call->type_ref == 1);
        CHECK(int_call->operands.size() == 1);
        if (int_call->operands.size() == 1) {
            CHECK(int_call->operands[0].kind == rcif::OperandKind::SymbolId);
            CHECK(int_call->operands[0].value == 1);
        }
    }

    CHECK(strings.size() == 2);
    if (strings.size() == 2) {
        CHECK(strings.at(0) == "pick");
        CHECK(strings.at(1) == "main");
    }
    CHECK(symbols.size() == 3);
    if (symbols.size() == 3) {
        CHECK(symbols.symbols[0].name_ref == 0);
        CHECK(symbols.symbols[1].name_ref == 0);
        CHECK(symbols.symbols[2].name_ref == 1);
        CHECK(symbols.symbols[0].signature_ref == 3);
        CHECK(symbols.symbols[1].signature_ref == 4);
        CHECK(symbols.symbols[2].signature_ref == 5);
        CHECK(function_signature_is(types, symbols.symbols[0],
                                    {rcif::TypeKind::Int, rcif::TypeKind::Int}));
        CHECK(function_signature_is(types, symbols.symbols[1],
                                    {rcif::TypeKind::Long, rcif::TypeKind::Long}));
        CHECK(function_signature_is(types, symbols.symbols[2],
                                    {rcif::TypeKind::Int}));
    }
    // int, long, three function types, int*, long*.
    CHECK(types.types.size() == 7);
    CHECK(types.find(1) && types.find(1)->kind == rcif::TypeKind::Int);
    CHECK(types.find(2) && types.find(2)->kind == rcif::TypeKind::Long);
    CHECK(types.find(6) && types.find(6)->kind == rcif::TypeKind::Pointer &&
          types.find(6)->base_type_id == 1);
    CHECK(types.find(7) && types.find(7)->kind == rcif::TypeKind::Pointer &&
          types.find(7)->base_type_id == 2);
}

void test_default_arguments() {
    {
        Lowered lowered = lower_source(
            "int addd(int a, int b = 5) { return a + b; } "
            "int main() { return addd(2); }");
        if (!expect_lowered(lowered, "default arguments")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        const rcif::ConstPool constants = lowered.parsed.constants();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() != 2) return;
        const rcif::Function& main_function = module.functions[1];
        CHECK(main_function.local_count == 0);
        CHECK(opcodes(main_function) ==
              (std::vector<std::uint16_t>{op(rcif::Opcode::Const),
                                          op(rcif::Opcode::Const),
                                          op(rcif::Opcode::Call),
                                          op(rcif::Opcode::Ret)}));
        const rcif::Instruction* call = instruction_at(main_function, 0, 2);
        if (call) {
            CHECK(call->operands.size() == 1);
            if (call->operands.size() == 1) {
                CHECK(call->operands[0].kind == rcif::OperandKind::SymbolId);
                CHECK(call->operands[0].value == 1);
            }
        }
        CHECK(constants.size() == 2);
        if (constants.size() == 2) {
            CHECK(constants.constants[0].i64_value == 2);
            CHECK(constants.constants[1].i64_value == 5);
        }
        const rcif::TypeTable types = lowered.parsed.types();
        const rcif::TypeRecord* signature = types.find(2);
        if (signature) {
            CHECK(signature->kind == rcif::TypeKind::Function);
            CHECK(signature->items.size() == 3);
            if (signature->items.size() == 3) {
                CHECK(signature->items[1].default_kind == 0);
                CHECK(signature->items[1].default_ref == 0);
                CHECK(signature->items[2].default_kind == 0);
                CHECK(signature->items[2].default_ref == 0);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int f(int a = 4, int b = 5) { return a + b; } "
            "int main() { return f(, 2); }");
        if (!expect_lowered(lowered, "default arguments with empty slot")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        const rcif::ConstPool constants = lowered.parsed.constants();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() != 2) return;
        const rcif::Function& main_function = module.functions[1];
        CHECK(opcodes(main_function) ==
              (std::vector<std::uint16_t>{op(rcif::Opcode::Const),
                                          op(rcif::Opcode::Const),
                                          op(rcif::Opcode::Call),
                                          op(rcif::Opcode::Ret)}));
        CHECK(constants.size() == 2);
        if (constants.size() == 2) {
            CHECK(constants.constants[0].i64_value == 4);
            CHECK(constants.constants[1].i64_value == 2);
        }
    }
    {
        Lowered lowered = lower_source(
            "int f(int a, int b = 5); "
            "int main() { return f(2); } "
            "int f(int a, int b) { return a + b; }");
        if (!expect_lowered(lowered, "default merged from forward declaration")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        const rcif::ConstPool constants = lowered.parsed.constants();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() != 2) return;
        const rcif::Function& main_function = module.functions[1];
        CHECK(opcodes(main_function) ==
              (std::vector<std::uint16_t>{op(rcif::Opcode::Const),
                                          op(rcif::Opcode::Const),
                                          op(rcif::Opcode::Call),
                                          op(rcif::Opcode::Ret)}));
        CHECK(constants.size() == 2);
        if (constants.size() == 2) {
            CHECK(constants.constants[0].i64_value == 2);
            CHECK(constants.constants[1].i64_value == 5);
        }
    }
}

// ---------------------------------------------------------------------------
// Locals, assignment, zero initialization, blocks and unreachable code
// ---------------------------------------------------------------------------

void test_locals_and_assignment() {
    {
        Lowered lowered = lower_source(
            "int main() { int x = 5; x = 6; return x; }");
        if (!expect_lowered(lowered, "local assignment statement")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 1);
        if (module.functions.size() != 1) return;
        const rcif::Function& function = module.functions[0];
        CHECK(function.local_count == 1);
        CHECK(opcodes(function) ==
              (std::vector<std::uint16_t>{
                  op(rcif::Opcode::Const), op(rcif::Opcode::AddrLocal),
                  op(rcif::Opcode::Store), op(rcif::Opcode::Const),
                  op(rcif::Opcode::AddrLocal), op(rcif::Opcode::Store),
                  op(rcif::Opcode::Local), op(rcif::Opcode::Pop),
                  op(rcif::Opcode::Local), op(rcif::Opcode::Ret)}));
        const rcif::Instruction* pop = instruction_at(function, 0, 7);
        if (pop) CHECK(pop->type_ref == 0);
    }
    {
        Lowered lowered = lower_source(
            "int main() { int x = 0; return x = 7; }");
        if (!expect_lowered(lowered, "assignment expression as return")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        if (module.functions.size() != 1) return;
        const rcif::Function& function = module.functions[0];
        CHECK(function.local_count == 1);
        CHECK(opcodes(function) ==
              (std::vector<std::uint16_t>{
                  op(rcif::Opcode::Const), op(rcif::Opcode::AddrLocal),
                  op(rcif::Opcode::Store), op(rcif::Opcode::Const),
                  op(rcif::Opcode::AddrLocal), op(rcif::Opcode::Store),
                  op(rcif::Opcode::Local), op(rcif::Opcode::Ret)}));
        // The store reloads the assigned local; there is no POP because the
        // assignment value is returned.
        for (std::uint16_t opcode : opcodes(function)) {
            CHECK(opcode != op(rcif::Opcode::Pop));
        }
    }
    {
        Lowered lowered = lower_source("int main() { int x; return x; }");
        if (!expect_lowered(lowered, "zero-initialized local")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        const rcif::ConstPool constants = lowered.parsed.constants();
        CHECK(module.functions.size() == 1);
        if (module.functions.size() != 1) return;
        const rcif::Function& function = module.functions[0];
        CHECK(function.local_count == 1);
        CHECK(opcodes(function) ==
              (std::vector<std::uint16_t>{
                  op(rcif::Opcode::Const), op(rcif::Opcode::AddrLocal),
                  op(rcif::Opcode::Store), op(rcif::Opcode::Local),
                  op(rcif::Opcode::Ret)}));
        CHECK(constants.size() == 1);
        if (constants.size() == 1) {
            CHECK(constants.constants[0].kind == rcif::ConstKind::I64);
            CHECK(constants.constants[0].i64_value == 0);
            CHECK(constants.constants[0].type_ref == 1);
        }
    }
    {
        // A negative literal is negated in its own (int) type before the
        // conversion to the narrow target; converting 128 to char first would
        // be implementation-defined/overflowing.
        Lowered lowered = lower_source(
            "int main() { char c = -128; return 0; }");
        if (!expect_lowered(lowered, "narrow negative literal")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        const rcif::TypeTable types = lowered.parsed.types();
        CHECK(module.functions.size() == 1);
        if (module.functions.size() != 1) return;
        const rcif::Function& function = module.functions[0];
        CHECK(function.local_count == 1);
        CHECK(opcodes(function) ==
              (std::vector<std::uint16_t>{
                  op(rcif::Opcode::Const), op(rcif::Opcode::Neg),
                  op(rcif::Opcode::Cast), op(rcif::Opcode::AddrLocal),
                  op(rcif::Opcode::Store), op(rcif::Opcode::Const),
                  op(rcif::Opcode::Ret)}));
        const rcif::Instruction* neg = instruction_at(function, 0, 1);
        if (neg) CHECK(neg->type_ref == 1);
        const rcif::Instruction* cast = instruction_at(function, 0, 2);
        if (cast) {
            const rcif::TypeRecord* target = types.find(cast->type_ref);
            CHECK(target != nullptr);
            if (target) CHECK(target->kind == rcif::TypeKind::Char);
        }
    }
}

void test_blocks_and_empty_statements() {
    Lowered lowered = lower_source(
        "int main() { { int x = 1; x = 2; } ; return 0; }");
    if (!expect_lowered(lowered, "blocks and empty statements")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::ConstPool constants = lowered.parsed.constants();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 1);
    CHECK(opcodes(function) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const), op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store), op(rcif::Opcode::Const),
              op(rcif::Opcode::AddrLocal), op(rcif::Opcode::Store),
              op(rcif::Opcode::Local), op(rcif::Opcode::Pop),
              op(rcif::Opcode::Const), op(rcif::Opcode::Ret)}));
    CHECK(constants.size() == 3);
}

void test_shadowed_locals() {
    Lowered lowered = lower_source(
        "int main() { int x = 1; { int x = 2; x = 3; } return x; }");
    if (!expect_lowered(lowered, "shadowed locals")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::ConstPool constants = lowered.parsed.constants();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 2);
    CHECK(opcodes(function) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const), op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store), op(rcif::Opcode::Const),
              op(rcif::Opcode::AddrLocal), op(rcif::Opcode::Store),
              op(rcif::Opcode::Const), op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store), op(rcif::Opcode::Local),
              op(rcif::Opcode::Pop), op(rcif::Opcode::Local),
              op(rcif::Opcode::Ret)}));
    // The inner x occupies slot 1; the outer x (slot 0) is returned.
    const rcif::Instruction* inner_store = instruction_at(function, 0, 7);
    if (inner_store) {
        CHECK(inner_store->operands.size() == 1);
        if (inner_store->operands.size() == 1) {
            CHECK(inner_store->operands[0].kind == rcif::OperandKind::Immediate);
            CHECK(inner_store->operands[0].value == 1);
        }
    }
    const rcif::Instruction* outer_local = instruction_at(function, 0, 11);
    if (outer_local) {
        CHECK(outer_local->operands.size() == 1);
        if (outer_local->operands.size() == 1) {
            CHECK(outer_local->operands[0].kind == rcif::OperandKind::Immediate);
            CHECK(outer_local->operands[0].value == 0);
        }
    }
    CHECK(constants.size() == 3);
}

void test_return_in_nested_block() {
    Lowered lowered = lower_source(
        "int main() { { return 5; } return 9; }");
    if (!expect_lowered(lowered, "return in nested block")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::ConstPool constants = lowered.parsed.constants();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    CHECK(module.functions[0].local_count == 0);
    CHECK(opcodes(module.functions[0]) ==
          (std::vector<std::uint16_t>{op(rcif::Opcode::Const),
                                      op(rcif::Opcode::Ret)}));
    CHECK(constants.size() == 1);
    if (constants.size() == 1) CHECK(constants.constants[0].i64_value == 5);
}

void test_declaration_without_body_is_skipped() {
    Lowered lowered = lower_source(
        "int declared(int x); int helper() { return 1; } "
        "int main() { return helper(); }");
    if (!expect_lowered(lowered, "declaration without body")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::StringTable strings = lowered.parsed.strings();
    CHECK(module.functions.size() == 2);
    CHECK(strings.size() == 2);
    if (strings.size() == 2) {
        CHECK(strings.at(0) == "helper");
        CHECK(strings.at(1) == "main");
    }
}

void test_unreachable_code_is_ignored() {
    Lowered lowered = lower_source(
        "int main() { return 1; int x = 2; if (true) { return 3; } }");
    if (!expect_lowered(lowered, "unreachable statements")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeTable types = lowered.parsed.types();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 0);
    CHECK(opcodes(function) ==
          (std::vector<std::uint16_t>{op(rcif::Opcode::Const),
                                      op(rcif::Opcode::Ret)}));
    // No pointer type was created for the unreachable local.
    CHECK(types.types.size() == 2);
}

void test_unreachable_unsupported_declaration_is_ignored() {
    Lowered lowered = lower_source(
        "int main() { return 0; int* p = nullptr; }");
    if (!expect_lowered(lowered, "unreachable pointer declaration")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    CHECK(module.functions[0].local_count == 0);
    CHECK(opcodes(module.functions[0]) ==
          (std::vector<std::uint16_t>{op(rcif::Opcode::Const),
                                      op(rcif::Opcode::Ret)}));
}

// ---------------------------------------------------------------------------
// Control flow
// ---------------------------------------------------------------------------

void test_if_else_both_paths() {
    Lowered lowered = lower_source(
        "int main() { int x = 1; if (x > 0) { x = 2; } else { x = 3; } "
        "return x; }");
    if (!expect_lowered(lowered, "if/else both paths")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 1);
    CHECK(function.blocks.size() == 4);
    CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 2));
    CHECK(ends_with_br(block_with_id(function, 1), 3));
    CHECK(ends_with_br(block_with_id(function, 2), 3));
    CHECK(ends_with_opcode(block_with_id(function, 3), rcif::Opcode::Ret));
    CHECK(all_blocks_terminated(function));
}

void test_if_without_else() {
    Lowered lowered = lower_source(
        "int main() { int x = 1; if (x > 0) { x = 2; } return x; }");
    if (!expect_lowered(lowered, "if without else")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.blocks.size() == 3);
    // The false branch of an if without else targets the join block.
    CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 2));
    CHECK(ends_with_br(block_with_id(function, 1), 2));
    CHECK(ends_with_opcode(block_with_id(function, 2), rcif::Opcode::Ret));
    CHECK(all_blocks_terminated(function));
}

void test_nested_if() {
    Lowered lowered = lower_source(
        "int main() { int x = 0; if (true) { if (false) { x = 1; } else "
        "{ x = 2; } } return x; }");
    if (!expect_lowered(lowered, "nested if")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 1);
    CHECK(function.blocks.size() == 6);
    CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 2));
    CHECK(ends_with_cond_br(block_with_id(function, 1), 3, 4));
    CHECK(ends_with_br(block_with_id(function, 3), 5));
    CHECK(ends_with_br(block_with_id(function, 4), 5));
    // The inner join flows to the outer join.
    CHECK(ends_with_br(block_with_id(function, 5), 2));
    CHECK(ends_with_opcode(block_with_id(function, 2), rcif::Opcode::Ret));
    CHECK(all_blocks_terminated(function));
}

void test_while_loop() {
    Lowered lowered = lower_source(
        "int main() { int x = 0; while (x < 3) { x = x + 1; } return x; }");
    if (!expect_lowered(lowered, "while loop")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 1);
    CHECK(function.blocks.size() == 4);
    CHECK(ends_with_br(block_with_id(function, 0), 1));
    CHECK(ends_with_cond_br(block_with_id(function, 1), 2, 3));
    CHECK(has_opcode(block_with_id(function, 1), rcif::Opcode::Lt));
    CHECK(ends_with_br(block_with_id(function, 2), 1));
    CHECK(ends_with_opcode(block_with_id(function, 3), rcif::Opcode::Ret));
    CHECK(all_blocks_terminated(function));
}

void test_do_while() {
    Lowered lowered = lower_source(
        "int main() { int x = 0; do { x = x + 1; } while (x < 3); return x; }");
    if (!expect_lowered(lowered, "do-while loop")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 1);
    CHECK(function.blocks.size() == 4);
    CHECK(ends_with_br(block_with_id(function, 0), 1));
    CHECK(ends_with_br(block_with_id(function, 1), 2));
    CHECK(ends_with_cond_br(block_with_id(function, 2), 1, 3));
    CHECK(ends_with_opcode(block_with_id(function, 3), rcif::Opcode::Ret));
    CHECK(all_blocks_terminated(function));
}

void test_for_with_init_step_and_continue() {
    Lowered lowered = lower_source(
        "int main() { int s = 0; for (int i = 0; i < 4; i = i + 1) { "
        "if (i == 1) { continue; } s = s + i; } return s; }");
    if (!expect_lowered(lowered, "for with init, step and continue")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    // s and the for-init local i.
    CHECK(function.local_count == 2);
    CHECK(function.blocks.size() == 7);
    CHECK(ends_with_br(block_with_id(function, 0), 1));
    CHECK(ends_with_cond_br(block_with_id(function, 1), 2, 4));
    CHECK(uses_local_slot(block_with_id(function, 1), 1));
    CHECK(ends_with_cond_br(block_with_id(function, 2), 5, 6));
    // continue targets the step block, never the condition directly.
    CHECK(ends_with_br(block_with_id(function, 5), 3));
    CHECK(uses_local_slot(block_with_id(function, 3), 1));
    CHECK(ends_with_br(block_with_id(function, 6), 3));
    CHECK(ends_with_br(block_with_id(function, 3), 1));
    CHECK(ends_with_opcode(block_with_id(function, 4), rcif::Opcode::Ret));
    CHECK(all_blocks_terminated(function));
}

void test_break_and_continue_in_nested_loops() {
    Lowered lowered = lower_source(
        "int main() { int i = 0; while (i < 3) { int j = 0; while (j < 3) "
        "{ j = j + 1; if (j == 2) { break; } if (j == 1) { continue; } } "
        "i = i + 1; } return i; }");
    if (!expect_lowered(lowered, "break/continue in nested loops")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 2);
    CHECK(function.blocks.size() == 11);
    CHECK(ends_with_br(block_with_id(function, 0), 1));
    CHECK(ends_with_cond_br(block_with_id(function, 1), 2, 3));
    CHECK(ends_with_br(block_with_id(function, 2), 4));
    CHECK(ends_with_cond_br(block_with_id(function, 4), 5, 6));
    // break jumps to the inner loop end, continue to the inner condition.
    CHECK(ends_with_br(block_with_id(function, 7), 6));
    CHECK(ends_with_br(block_with_id(function, 9), 4));
    // The outer body continues to the outer condition after the inner loop.
    CHECK(ends_with_br(block_with_id(function, 6), 1));
    CHECK(ends_with_opcode(block_with_id(function, 3), rcif::Opcode::Ret));
    CHECK(all_blocks_terminated(function));
}

void test_switch_dispatch_order_default_and_break() {
    Lowered lowered = lower_source(
        "int main() { int x = 2; switch (x) { case 1: x = 10; break; "
        "case 2: x = 20; break; default: x = 30; break; } return x; }");
    if (!expect_lowered(lowered, "switch dispatch, order, default and break"))
        return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    // x plus the hidden switch temp local.
    CHECK(function.local_count == 2);
    CHECK(function.blocks.size() == 6);
    CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 5));
    CHECK(ends_with_cond_br(block_with_id(function, 5), 2, 3));
    CHECK(has_opcode(block_with_id(function, 0), rcif::Opcode::Eq));
    CHECK(has_opcode(block_with_id(function, 5), rcif::Opcode::Eq));
    CHECK(ends_with_br(block_with_id(function, 1), 4));
    CHECK(ends_with_br(block_with_id(function, 2), 4));
    CHECK(ends_with_br(block_with_id(function, 3), 4));
    CHECK(ends_with_opcode(block_with_id(function, 4), rcif::Opcode::Ret));
    bool saw_switch_opcode = false;
    for (const rcif::Block& block : function.blocks) {
        for (const rcif::Instruction& instruction : block.instructions) {
            if (instruction.opcode == op(rcif::Opcode::Switch)) {
                saw_switch_opcode = true;
            }
        }
    }
    CHECK(!saw_switch_opcode);
    CHECK(lowered.parsed.strings().size() == 1);
    CHECK(all_blocks_terminated(function));
}

void test_switch_fallthrough_and_no_default() {
    {
        Lowered lowered = lower_source(
            "int main() { int x = 1; int y = 0; switch (x) { case 1: y = 1; "
            "case 2: y = 2; break; default: y = 3; } return y; }");
        if (!expect_lowered(lowered, "switch fallthrough")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 1);
        if (module.functions.size() != 1) return;
        const rcif::Function& function = module.functions[0];
        CHECK(function.local_count == 3);
        CHECK(function.blocks.size() == 6);
        CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 5));
        CHECK(ends_with_cond_br(block_with_id(function, 5), 2, 3));
        // case 1 falls through to case 2; case 2 breaks to the switch end.
        CHECK(ends_with_br(block_with_id(function, 1), 2));
        CHECK(ends_with_br(block_with_id(function, 2), 4));
        CHECK(ends_with_br(block_with_id(function, 3), 4));
        CHECK(ends_with_opcode(block_with_id(function, 4), rcif::Opcode::Ret));
        CHECK(all_blocks_terminated(function));
    }
    {
        Lowered lowered = lower_source(
            "int main() { int x = 1; int y = 0; switch (x) { case 1: y = 1; "
            "case 2: y = 2; } return y; }");
        if (!expect_lowered(lowered, "switch without default")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 1);
        if (module.functions.size() != 1) return;
        const rcif::Function& function = module.functions[0];
        CHECK(function.blocks.size() == 5);
        // With no default, a missing match goes to the switch end.
        CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 4));
        CHECK(ends_with_cond_br(block_with_id(function, 4), 2, 3));
        CHECK(ends_with_br(block_with_id(function, 1), 2));
        // The last case falls through to the switch end.
        CHECK(ends_with_br(block_with_id(function, 2), 3));
        CHECK(ends_with_opcode(block_with_id(function, 3), rcif::Opcode::Ret));
        CHECK(all_blocks_terminated(function));
    }
    {
        Lowered lowered = lower_source(
            "int main() { int x = 1; int y = 0; switch (x) { case 1: y = 1; "
            "default: y = 2; case 2: y = 3; break; } return y; }");
        if (!expect_lowered(lowered, "switch fallthrough through default"))
            return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 1);
        if (module.functions.size() != 1) return;
        const rcif::Function& function = module.functions[0];
        CHECK(function.blocks.size() == 6);
        CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 5));
        // case 1 falls through to default; default falls through to case 2.
        CHECK(ends_with_br(block_with_id(function, 1), 2));
        CHECK(ends_with_br(block_with_id(function, 2), 3));
        CHECK(ends_with_br(block_with_id(function, 3), 4));
        // Dispatch still compares the non-default cases (1 then 2) in source
        // order and falls back to the default block.
        CHECK(ends_with_cond_br(block_with_id(function, 5), 3, 2));
        CHECK(ends_with_opcode(block_with_id(function, 4), rcif::Opcode::Ret));
        CHECK(all_blocks_terminated(function));
    }
}

void test_switch_inside_loop_and_continue() {
    Lowered lowered = lower_source(
        "int main() { int i = 0; int s = 0; while (i < 3) { switch (i) { "
        "case 0: i = i + 1; continue; default: break; } s = s + 1; "
        "i = i + 1; } return s; }");
    if (!expect_lowered(lowered, "switch inside loop with continue")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    // i, s and the hidden switch temp local.
    CHECK(function.local_count == 3);
    CHECK(function.blocks.size() == 7);
    CHECK(ends_with_cond_br(block_with_id(function, 1), 2, 3));
    // The switch is lowered in the while body; continue must skip the switch
    // context and target the while condition (block 1), not the switch end.
    CHECK(ends_with_cond_br(block_with_id(function, 2), 4, 5));
    CHECK(ends_with_br(block_with_id(function, 4), 1));
    // break targets the switch end (block 6).
    CHECK(ends_with_br(block_with_id(function, 5), 6));
    CHECK(ends_with_br(block_with_id(function, 6), 1));
    CHECK(ends_with_opcode(block_with_id(function, 3), rcif::Opcode::Ret));
    CHECK(all_blocks_terminated(function));
}

void test_early_returns_in_branches() {
    Lowered lowered = lower_source(
        "int f(int x) { if (x > 0) { return 1; } return 0; } "
        "int main() { return f(1); }");
    if (!expect_lowered(lowered, "early returns in branches")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.blocks.size() == 3);
    CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 2));
    const rcif::Block* first_return = block_with_id(function, 1);
    const rcif::Block* fallthrough_return = block_with_id(function, 2);
    CHECK(ends_with_opcode(first_return, rcif::Opcode::Ret));
    CHECK(ends_with_opcode(fallthrough_return, rcif::Opcode::Ret));
    if (first_return) {
        CHECK(first_return->instructions.back().type_ref == 1);
    }
    if (fallthrough_return) {
        CHECK(fallthrough_return->instructions.back().type_ref == 1);
    }
    CHECK(all_blocks_terminated(function));
}

void test_unreachable_statements_after_return_in_branch() {
    Lowered lowered = lower_source(
        "int main() { if (true) { return 1; int x = 2; } return 0; }");
    if (!expect_lowered(lowered, "unreachable statements after return")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 0);
    CHECK(function.blocks.size() == 3);
    CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 2));
    CHECK(ends_with_opcode(block_with_id(function, 1), rcif::Opcode::Ret));
    CHECK(ends_with_opcode(block_with_id(function, 2), rcif::Opcode::Ret));
    CHECK(all_blocks_terminated(function));
}

void test_unreachable_join_for_both_returning_branches() {
    Lowered lowered = lower_source(
        "int main() { if (true) { return 1; } else { return 2; } return 3; }");
    if (!expect_lowered(lowered, "unreachable join for both returning branches"))
        return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    CHECK(function.local_count == 0);
    CHECK(function.blocks.size() == 4);
    CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 2));
    CHECK(ends_with_opcode(block_with_id(function, 1), rcif::Opcode::Ret));
    CHECK(ends_with_opcode(block_with_id(function, 2), rcif::Opcode::Ret));
    const rcif::Block* join = block_with_id(function, 3);
    CHECK(join != nullptr);
    if (join) {
        CHECK(join->instructions.size() == 1);
        if (join->instructions.size() == 1) {
            CHECK(join->instructions[0].opcode == op(rcif::Opcode::Unreachable));
        }
    }
    // The statement after the if is ignored, so no constant 3 is created.
    CHECK(lowered.parsed.constants().size() == 3);
    CHECK(all_blocks_terminated(function));

    {
        Lowered helper = lower_source(
            "int f(int x) { if (x > 0) { return 1; } else { return 2; } } "
            "int main() { return f(1); }");
        if (!expect_lowered(helper, "non-void function with both branches returning"))
            return;
        const rcif::IrModule helper_module = helper.parsed.ir();
        CHECK(helper_module.functions.size() == 2);
        if (helper_module.functions.size() != 2) return;
        const rcif::Function& f = helper_module.functions[0];
        CHECK(f.blocks.size() == 4);
        CHECK(ends_with_cond_br(block_with_id(f, 0), 1, 2));
        CHECK(ends_with_opcode(block_with_id(f, 1), rcif::Opcode::Ret));
        CHECK(ends_with_opcode(block_with_id(f, 2), rcif::Opcode::Ret));
        const rcif::Block* helper_join = block_with_id(f, 3);
        CHECK(helper_join != nullptr);
        if (helper_join) {
            CHECK(helper_join->instructions.size() == 1);
            if (helper_join->instructions.size() == 1) {
                CHECK(helper_join->instructions[0].opcode ==
                      op(rcif::Opcode::Unreachable));
            }
        }
        CHECK(all_blocks_terminated(f));
    }
}

void test_local_scopes_across_control_flow() {
    Lowered lowered = lower_source(
        "int main() { int x = 1; if (true) { int y = 2; x = y; } "
        "{ int y = 3; x = y; } return x; }");
    if (!expect_lowered(lowered, "local scopes across control flow")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    // x, the branch-local y (slot 1) and the later block-local y (slot 2).
    CHECK(function.local_count == 3);
    CHECK(function.blocks.size() == 3);
    CHECK(uses_local_slot(block_with_id(function, 1), 1));
    CHECK(uses_local_slot(block_with_id(function, 2), 2));
    // The first branch-local y is out of scope after the if.
    CHECK(!uses_local_slot(block_with_id(function, 2), 1));
    CHECK(all_blocks_terminated(function));
}

void test_hidden_switch_temp_local_count() {
    Lowered lowered = lower_source(
        "int main() { int x = 1; switch (x) { case 1: break; default: break; } "
        "return x; }");
    if (!expect_lowered(lowered, "hidden switch temp local")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& function = module.functions[0];
    // x (slot 0) plus the hidden temp (slot 1).
    CHECK(function.local_count == 2);
    CHECK(uses_local_slot(block_with_id(function, 0), 1));
    // The hidden temp has no name entry, so the only string is the function.
    CHECK(lowered.parsed.strings().size() == 1);
    CHECK(all_blocks_terminated(function));
}

// ---------------------------------------------------------------------------
// Type flags and constant kinds
// ---------------------------------------------------------------------------

void test_const_and_unsigned_types() {
    {
        Lowered lowered = lower_source(
            "int main() { unsigned int u; return 0; }");
        if (!expect_lowered(lowered, "unsigned zero initialization")) return;
        const rcif::TypeTable types = lowered.parsed.types();
        const rcif::ConstPool constants = lowered.parsed.constants();
        const rcif::IrModule module = lowered.parsed.ir();
        const rcif::TypeRecord* uint_type = types.find(3);
        CHECK(uint_type != nullptr);
        if (uint_type) {
            CHECK(uint_type->kind == rcif::TypeKind::Int);
            CHECK((uint_type->flags & rcif::kTypeFlagUnsigned) != 0);
            CHECK((uint_type->flags & rcif::kTypeFlagConst) == 0);
        }
        CHECK(types.find(4) && types.find(4)->kind == rcif::TypeKind::Pointer &&
              types.find(4)->base_type_id == 3);
        CHECK(constants.size() == 2);
        if (constants.size() == 2) {
            CHECK(constants.constants[0].kind == rcif::ConstKind::U64);
            CHECK(constants.constants[0].type_ref == 3);
            CHECK(constants.constants[0].u64_value == 0);
            CHECK(constants.constants[1].kind == rcif::ConstKind::I64);
            CHECK(constants.constants[1].type_ref == 1);
        }
        CHECK(module.functions.size() == 1);
        if (module.functions.size() == 1) {
            CHECK(opcodes(module.functions[0]) ==
                  (std::vector<std::uint16_t>{
                      op(rcif::Opcode::Const), op(rcif::Opcode::AddrLocal),
                      op(rcif::Opcode::Store), op(rcif::Opcode::Const),
                      op(rcif::Opcode::Ret)}));
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { const int x = 1; return x; }");
        if (!expect_lowered(lowered, "const local")) return;
        const rcif::TypeTable types = lowered.parsed.types();
        const rcif::IrModule module = lowered.parsed.ir();
        const rcif::TypeRecord* const_int = types.find(3);
        CHECK(const_int != nullptr);
        if (const_int) {
            CHECK(const_int->kind == rcif::TypeKind::Int);
            CHECK((const_int->flags & rcif::kTypeFlagConst) != 0);
        }
        CHECK(types.find(4) && types.find(4)->kind == rcif::TypeKind::Pointer &&
              types.find(4)->base_type_id == 3);
        CHECK(module.functions.size() == 1);
        if (module.functions.size() == 1) {
            const rcif::Function& function = module.functions[0];
            CHECK(function.local_count == 1);
            const rcif::Instruction* local = instruction_at(function, 0, 3);
            if (local) {
                CHECK(local->opcode == op(rcif::Opcode::Local));
                CHECK(local->type_ref == 3);
            }
            const rcif::Instruction* ret = instruction_at(function, 0, 4);
            if (ret) CHECK(ret->type_ref == 1);
            for (std::uint16_t opcode : opcodes(function)) {
                CHECK(opcode != op(rcif::Opcode::Cast));
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "unsigned long f(unsigned long x) { return x; } "
            "int main() { return 0; }");
        if (!expect_lowered(lowered, "unsigned long signature")) return;
        const rcif::TypeTable types = lowered.parsed.types();
        const rcif::TypeRecord* ulong_type = types.find(1);
        CHECK(ulong_type != nullptr);
        if (ulong_type) {
            CHECK(ulong_type->kind == rcif::TypeKind::Long);
            CHECK((ulong_type->flags & rcif::kTypeFlagUnsigned) != 0);
        }
        const rcif::StringTable strings = lowered.parsed.strings();
        const rcif::SymbolTable symbols = lowered.parsed.symbols();
        CHECK(strings.size() == 2);
        CHECK(symbols.size() == 2);
        if (symbols.size() == 2) {
            CHECK(function_signature_is(types, symbols.symbols[0],
                                        {rcif::TypeKind::Long,
                                         rcif::TypeKind::Long}));
        }
    }
}

void test_scalar_constant_kinds() {
    {
        Lowered lowered = lower_source(
            "int main() { double d = 1.5; return 0; }");
        if (!expect_lowered(lowered, "double literal")) return;
        const rcif::ConstPool constants = lowered.parsed.constants();
        const rcif::TypeTable types = lowered.parsed.types();
        const rcif::TypeRecord* double_type = types.find(3);
        CHECK(double_type != nullptr);
        if (double_type) CHECK(double_type->kind == rcif::TypeKind::Double);
        CHECK(constants.size() == 2);
        if (constants.size() == 2) {
            CHECK(constants.constants[0].kind == rcif::ConstKind::F64);
            CHECK(constants.constants[0].type_ref == 3);
            CHECK(constants.constants[0].f64_value == 1.5);
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { float f = 1.5; return 0; }");
        if (!expect_lowered(lowered, "float literal")) return;
        const rcif::ConstPool constants = lowered.parsed.constants();
        const rcif::TypeTable types = lowered.parsed.types();
        const rcif::TypeRecord* float_type = types.find(3);
        CHECK(float_type != nullptr);
        if (float_type) CHECK(float_type->kind == rcif::TypeKind::Float);
        CHECK(constants.size() == 2);
        if (constants.size() == 2) {
            CHECK(constants.constants[0].kind == rcif::ConstKind::F64);
            CHECK(constants.constants[0].type_ref == 3);
            CHECK(constants.constants[0].f64_value == 1.5);
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { bool b = true; char c = 'A'; return 0; }");
        if (!expect_lowered(lowered, "bool and char literals")) return;
        const rcif::ConstPool constants = lowered.parsed.constants();
        const rcif::TypeTable types = lowered.parsed.types();
        const rcif::TypeRecord* bool_type = types.find(3);
        const rcif::TypeRecord* char_type = types.find(5);
        CHECK(bool_type != nullptr);
        if (bool_type) CHECK(bool_type->kind == rcif::TypeKind::Bool);
        CHECK(char_type != nullptr);
        if (char_type) CHECK(char_type->kind == rcif::TypeKind::Char);
        CHECK(constants.size() == 3);
        if (constants.size() == 3) {
            CHECK(constants.constants[0].kind == rcif::ConstKind::I64);
            CHECK(constants.constants[0].i64_value == 1);
            CHECK(constants.constants[0].type_ref == 3);
            CHECK(constants.constants[1].kind == rcif::ConstKind::I64);
            CHECK(constants.constants[1].i64_value == 65);
            CHECK(constants.constants[1].type_ref == 5);
        }
    }
}

// ---------------------------------------------------------------------------
// Scalar global variables
// ---------------------------------------------------------------------------

void test_global_read() {
    Lowered lowered = lower_source("int g = 7; int main() { return g; }");
    if (!expect_lowered(lowered, "global read")) return;

    const rcif::RcifFile& file = lowered.parsed;
    const rcif::TypeTable types = file.types();
    const rcif::ConstPool constants = file.constants();
    const rcif::StringTable strings = file.strings();
    const rcif::SymbolTable symbols = file.symbols();
    const rcif::GlobalTable globals = file.globals();
    const rcif::IrModule module = file.ir();

    CHECK(types.size() == 2);
    CHECK(types.find(1) && types.find(1)->kind == rcif::TypeKind::Int);
    CHECK(types.find(2) && types.find(2)->kind == rcif::TypeKind::Function);

    CHECK(constants.size() == 1);
    if (constants.size() == 1) {
        CHECK(constants.constants[0].kind == rcif::ConstKind::I64);
        CHECK(constants.constants[0].type_ref == 1);
        CHECK(constants.constants[0].i64_value == 7);
    }

    CHECK(strings.size() == 2);
    if (strings.size() == 2) {
        CHECK(strings.at(0) == "main");
        CHECK(strings.at(1) == "g");
    }

    CHECK(symbols.size() == 2);
    if (symbols.size() == 2) {
        CHECK(symbols.symbols[0].symbol_id == 1);
        CHECK(symbols.symbols[0].kind == rcif::SymbolKind::Function);
        CHECK(symbols.symbols[0].name_ref == 0);
        CHECK(symbols.symbols[0].signature_ref == 2);
        CHECK(symbols.symbols[0].definition_ref == 1);

        CHECK(symbols.symbols[1].symbol_id == 2);
        CHECK(symbols.symbols[1].kind == rcif::SymbolKind::Global);
        CHECK(symbols.symbols[1].flags == 0);
        CHECK(symbols.symbols[1].name_ref == 1);
        CHECK(symbols.symbols[1].signature_ref == 1);
        CHECK(symbols.symbols[1].definition_ref == 1);
    }

    CHECK(globals.size() == 1);
    const rcif::Global* global = globals.find(1);
    CHECK(global != nullptr);
    if (global) {
        CHECK(global->global_id == 1);
        CHECK(global->symbol_id == 2);
        CHECK(global->type_id == 1);
        CHECK(global->init_kind == rcif::GlobalInitKind::Const);
        CHECK(global->init_ref == 0);
        CHECK(global->flags == 0);
    }

    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::Function& main = module.functions[0];
        CHECK(main.func_id == 1);
        CHECK(main.symbol_id == 1);
        CHECK(main.local_count == 0);
        CHECK(opcodes(main) == (std::vector<std::uint16_t>{
                                    op(rcif::Opcode::Global),
                                    op(rcif::Opcode::Ret)}));
        const rcif::Instruction* read = instruction_at(main, 0, 0);
        if (read) {
            CHECK(read->opcode == op(rcif::Opcode::Global));
            CHECK(read->type_ref == 1);
            CHECK(read->operands.size() == 1);
            if (read->operands.size() == 1) {
                CHECK(read->operands[0].kind == rcif::OperandKind::SymbolId);
                CHECK(read->operands[0].value == 2);
            }
        }
    }
}

void test_global_zero_initialization() {
    {
        Lowered lowered = lower_source("int g; int main() { return g; }");
        if (!expect_lowered(lowered, "zero-initialized global")) return;

        const rcif::ConstPool constants = lowered.parsed.constants();
        const rcif::GlobalTable globals = lowered.parsed.globals();
        const rcif::SymbolTable symbols = lowered.parsed.symbols();
        CHECK(constants.size() == 0);
        CHECK(globals.size() == 1);
        const rcif::Global* global = globals.find(1);
        CHECK(global != nullptr);
        if (global) {
            CHECK(global->symbol_id == 2);
            CHECK(global->type_id == 1);
            CHECK(global->init_kind == rcif::GlobalInitKind::Zero);
            CHECK(global->init_ref == 0);
        }
        CHECK(symbols.size() == 2);
        if (symbols.size() == 2) {
            CHECK(symbols.symbols[1].kind == rcif::SymbolKind::Global);
            CHECK(symbols.symbols[1].definition_ref == 1);
        }
    }
    {
        // An explicit zero initializer is a Const initialization, distinct
        // from an absent initializer (Zero with init_ref 0).
        Lowered lowered = lower_source("int g = 0; int main() { return g; }");
        if (!expect_lowered(lowered, "explicit zero global")) return;

        const rcif::ConstPool constants = lowered.parsed.constants();
        const rcif::GlobalTable globals = lowered.parsed.globals();
        CHECK(constants.size() == 1);
        if (constants.size() == 1) {
            CHECK(constants.constants[0].kind == rcif::ConstKind::I64);
            CHECK(constants.constants[0].type_ref == 1);
            CHECK(constants.constants[0].i64_value == 0);
        }
        const rcif::Global* global = globals.find(1);
        CHECK(global != nullptr);
        if (global) {
            CHECK(global->init_kind == rcif::GlobalInitKind::Const);
            CHECK(global->init_ref == 0);
        }
    }
}

void test_const_global() {
    Lowered lowered =
        lower_source("const int limit = 5; int main() { return limit; }");
    if (!expect_lowered(lowered, "const global")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();

    CHECK(types.size() == 3);
    const rcif::TypeRecord* const_int = types.find(3);
    CHECK(const_int != nullptr);
    if (const_int) {
        CHECK(const_int->kind == rcif::TypeKind::Int);
        CHECK((const_int->flags & rcif::kTypeFlagConst) != 0);
        CHECK((const_int->flags & rcif::kTypeFlagUnsigned) == 0);
    }

    CHECK(constants.size() == 1);
    if (constants.size() == 1) {
        CHECK(constants.constants[0].kind == rcif::ConstKind::I64);
        CHECK(constants.constants[0].type_ref == 3);
        CHECK(constants.constants[0].i64_value == 5);
    }

    CHECK(symbols.size() == 2);
    if (symbols.size() == 2) {
        CHECK(symbols.symbols[1].kind == rcif::SymbolKind::Global);
        CHECK(symbols.symbols[1].flags == rcif::kSymbolFlagConst);
        CHECK(symbols.symbols[1].signature_ref == 3);
        CHECK(symbols.symbols[1].definition_ref == 1);
    }

    const rcif::Global* global = globals.find(1);
    CHECK(global != nullptr);
    if (global) {
        CHECK(global->type_id == 3);
        CHECK(global->init_kind == rcif::GlobalInitKind::Const);
        CHECK(global->init_ref == 0);
    }

    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::Function& main = module.functions[0];
        CHECK(opcodes(main) == (std::vector<std::uint16_t>{
                                    op(rcif::Opcode::Global),
                                    op(rcif::Opcode::Ret)}));
        const rcif::Instruction* read = instruction_at(main, 0, 0);
        if (read) {
            CHECK(read->type_ref == 3);
            CHECK(read->operands.size() == 1);
            if (read->operands.size() == 1) {
                CHECK(read->operands[0].kind == rcif::OperandKind::SymbolId);
                CHECK(read->operands[0].value == 2);
            }
        }
        const rcif::Instruction* ret = instruction_at(main, 0, 1);
        if (ret) CHECK(ret->type_ref == 1);
        for (std::uint16_t opcode : opcodes(main)) {
            CHECK(opcode != op(rcif::Opcode::Cast));
        }
    }
}

void test_global_scalar_types() {
    Lowered lowered = lower_source(
        "signed char sc = -1;\n"
        "unsigned char uc = 2;\n"
        "short ss = -3;\n"
        "unsigned short us = 4;\n"
        "int si = -5;\n"
        "unsigned int ui = 6;\n"
        "long sl = -7;\n"
        "unsigned long ul = 8;\n"
        "bool bb = true;\n"
        "char cc = 'A';\n"
        "float ff = 1.5;\n"
        "double dd = 2.5;\n"
        "const double cd = 3.5;\n"
        "int main() { return 0; }\n");
    if (!expect_lowered(lowered, "global scalar types")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::GlobalTable globals = lowered.parsed.globals();

    CHECK(types.size() == 13);
    CHECK(types.find(3) && types.find(3)->kind == rcif::TypeKind::Char &&
          (types.find(3)->flags & (rcif::kTypeFlagUnsigned | rcif::kTypeFlagConst)) == 0);
    CHECK(types.find(4) && types.find(4)->kind == rcif::TypeKind::Char &&
          (types.find(4)->flags & rcif::kTypeFlagUnsigned) != 0 &&
          (types.find(4)->flags & rcif::kTypeFlagConst) == 0);
    CHECK(types.find(5) && types.find(5)->kind == rcif::TypeKind::Short &&
          (types.find(5)->flags & rcif::kTypeFlagUnsigned) == 0);
    CHECK(types.find(6) && types.find(6)->kind == rcif::TypeKind::Short &&
          (types.find(6)->flags & rcif::kTypeFlagUnsigned) != 0);
    CHECK(types.find(1) && types.find(1)->kind == rcif::TypeKind::Int &&
          (types.find(1)->flags & rcif::kTypeFlagUnsigned) == 0);
    CHECK(types.find(7) && types.find(7)->kind == rcif::TypeKind::Int &&
          (types.find(7)->flags & rcif::kTypeFlagUnsigned) != 0);
    CHECK(types.find(8) && types.find(8)->kind == rcif::TypeKind::Long &&
          (types.find(8)->flags & rcif::kTypeFlagUnsigned) == 0);
    CHECK(types.find(9) && types.find(9)->kind == rcif::TypeKind::Long &&
          (types.find(9)->flags & rcif::kTypeFlagUnsigned) != 0);
    CHECK(types.find(10) && types.find(10)->kind == rcif::TypeKind::Bool);
    CHECK(types.find(11) && types.find(11)->kind == rcif::TypeKind::Float);
    CHECK(types.find(12) && types.find(12)->kind == rcif::TypeKind::Double &&
          (types.find(12)->flags & rcif::kTypeFlagConst) == 0);
    CHECK(types.find(13) && types.find(13)->kind == rcif::TypeKind::Double &&
          (types.find(13)->flags & rcif::kTypeFlagConst) != 0);

    CHECK(globals.size() == 13);
    if (globals.size() == 13) {
        const std::uint64_t expected_types[13] = {3, 4, 5,  6,  1, 7, 8,
                                                  9, 10, 3, 11, 12, 13};
        for (std::size_t i = 0; i < globals.globals.size(); ++i) {
            const rcif::Global& global = globals.globals[i];
            CHECK(global.global_id == i + 1);
            CHECK(global.symbol_id == i + 2);
            CHECK(global.type_id == expected_types[i]);
            CHECK(global.init_kind == rcif::GlobalInitKind::Const);
            CHECK(global.init_ref == i);
            CHECK(global.flags == 0);
        }
    }

    // Initializer constants are in global declaration order, followed by
    // main's zero return constant.
    CHECK(constants.size() == 14);
    if (constants.size() == 14) {
        const rcif::ConstPool& pool = constants;
        CHECK(pool.constants[0].kind == rcif::ConstKind::I64);
        CHECK(pool.constants[0].type_ref == 3);
        CHECK(pool.constants[0].i64_value == -1);
        CHECK(pool.constants[1].kind == rcif::ConstKind::U64);
        CHECK(pool.constants[1].type_ref == 4);
        CHECK(pool.constants[1].u64_value == 2);
        CHECK(pool.constants[2].kind == rcif::ConstKind::I64);
        CHECK(pool.constants[2].type_ref == 5);
        CHECK(pool.constants[2].i64_value == -3);
        CHECK(pool.constants[3].kind == rcif::ConstKind::U64);
        CHECK(pool.constants[3].type_ref == 6);
        CHECK(pool.constants[3].u64_value == 4);
        CHECK(pool.constants[4].kind == rcif::ConstKind::I64);
        CHECK(pool.constants[4].type_ref == 1);
        CHECK(pool.constants[4].i64_value == -5);
        CHECK(pool.constants[5].kind == rcif::ConstKind::U64);
        CHECK(pool.constants[5].type_ref == 7);
        CHECK(pool.constants[5].u64_value == 6);
        CHECK(pool.constants[6].kind == rcif::ConstKind::I64);
        CHECK(pool.constants[6].type_ref == 8);
        CHECK(pool.constants[6].i64_value == -7);
        CHECK(pool.constants[7].kind == rcif::ConstKind::U64);
        CHECK(pool.constants[7].type_ref == 9);
        CHECK(pool.constants[7].u64_value == 8);
        CHECK(pool.constants[8].kind == rcif::ConstKind::I64);
        CHECK(pool.constants[8].type_ref == 10);
        CHECK(pool.constants[8].i64_value == 1);
        CHECK(pool.constants[9].kind == rcif::ConstKind::I64);
        CHECK(pool.constants[9].type_ref == 3);
        CHECK(pool.constants[9].i64_value == 65);
        CHECK(pool.constants[10].kind == rcif::ConstKind::F64);
        CHECK(pool.constants[10].type_ref == 11);
        CHECK(pool.constants[10].f64_value == 1.5);
        CHECK(pool.constants[11].kind == rcif::ConstKind::F64);
        CHECK(pool.constants[11].type_ref == 12);
        CHECK(pool.constants[11].f64_value == 2.5);
        CHECK(pool.constants[12].kind == rcif::ConstKind::F64);
        CHECK(pool.constants[12].type_ref == 13);
        CHECK(pool.constants[12].f64_value == 3.5);
        CHECK(pool.constants[13].kind == rcif::ConstKind::I64);
        CHECK(pool.constants[13].type_ref == 1);
        CHECK(pool.constants[13].i64_value == 0);
    }

    CHECK(strings.size() == 14);
    if (strings.size() == 14) {
        CHECK(strings.at(0) == "main");
        CHECK(strings.at(1) == "sc");
        CHECK(strings.at(9) == "bb");
        CHECK(strings.at(10) == "cc");
        CHECK(strings.at(13) == "cd");
    }

    CHECK(symbols.size() == 14);
    if (symbols.size() == 14) {
        CHECK(symbols.symbols[0].kind == rcif::SymbolKind::Function);
        CHECK(symbols.symbols[0].symbol_id == 1);
        for (std::size_t i = 1; i < 14; ++i) {
            CHECK(symbols.symbols[i].kind == rcif::SymbolKind::Global);
            CHECK(symbols.symbols[i].symbol_id == i + 1);
            CHECK(symbols.symbols[i].name_ref == i);
            CHECK(symbols.symbols[i].signature_ref ==
                  globals.globals[i - 1].type_id);
            CHECK(symbols.symbols[i].definition_ref == i);
        }
        CHECK(symbols.symbols[13].flags == rcif::kSymbolFlagConst);
        CHECK(symbols.symbols[1].flags == 0);
        CHECK(symbols.symbols[12].flags == 0);
    }
}

void test_global_assignment() {
    Lowered lowered = lower_source(
        "int g = 1;\n"
        "int main() {\n"
        "  int x = (g = 5);\n"
        "  g = 6;\n"
        "  return x + g;\n"
        "}\n");
    if (!expect_lowered(lowered, "global assignment")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();

    CHECK(types.size() == 3);
    CHECK(types.find(3) && types.find(3)->kind == rcif::TypeKind::Pointer &&
          types.find(3)->base_type_id == 1);

    CHECK(constants.size() == 3);
    if (constants.size() == 3) {
        CHECK(constants.constants[0].i64_value == 1);
        CHECK(constants.constants[1].i64_value == 5);
        CHECK(constants.constants[2].i64_value == 6);
    }
    const rcif::Global* global = globals.find(1);
    CHECK(global != nullptr);
    if (global) {
        CHECK(global->init_kind == rcif::GlobalInitKind::Const);
        CHECK(global->init_ref == 0);
    }
    CHECK(symbols.size() == 2);
    if (symbols.size() == 2) {
        CHECK(symbols.symbols[1].symbol_id == 2);
        CHECK(symbols.symbols[1].kind == rcif::SymbolKind::Global);
    }

    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::Function& main = module.functions[0];
        CHECK(main.local_count == 1);
        CHECK(opcodes(main) ==
              (std::vector<std::uint16_t>{
                  op(rcif::Opcode::Const),       op(rcif::Opcode::AddrGlobal),
                  op(rcif::Opcode::Store),       op(rcif::Opcode::Global),
                  op(rcif::Opcode::AddrLocal),   op(rcif::Opcode::Store),
                  op(rcif::Opcode::Const),       op(rcif::Opcode::AddrGlobal),
                  op(rcif::Opcode::Store),       op(rcif::Opcode::Global),
                  op(rcif::Opcode::Pop),         op(rcif::Opcode::Local),
                  op(rcif::Opcode::Global),      op(rcif::Opcode::Add),
                  op(rcif::Opcode::Ret)}));
        const rcif::Instruction* addr = instruction_at(main, 0, 1);
        if (addr) {
            CHECK(addr->opcode == op(rcif::Opcode::AddrGlobal));
            CHECK(addr->type_ref == 3);
            CHECK(addr->operands.size() == 1);
            if (addr->operands.size() == 1) {
                CHECK(addr->operands[0].kind == rcif::OperandKind::SymbolId);
                CHECK(addr->operands[0].value == 2);
            }
        }
        const rcif::Instruction* store = instruction_at(main, 0, 2);
        if (store) CHECK(store->type_ref == 0);
        const rcif::Instruction* reload = instruction_at(main, 0, 3);
        if (reload) {
            CHECK(reload->opcode == op(rcif::Opcode::Global));
            CHECK(reload->type_ref == 1);
        }
    }
}

void test_global_local_shadowing() {
    Lowered lowered = lower_source(
        "int g = 1;\n"
        "int read() { return g; }\n"
        "int main() {\n"
        "  int g = 2;\n"
        "  g = 3;\n"
        "  return g;\n"
        "}\n");
    if (!expect_lowered(lowered, "global local shadowing")) return;

    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::ConstPool constants = lowered.parsed.constants();

    CHECK(globals.size() == 1);
    CHECK(constants.size() == 3);
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;

    const rcif::Function& read = module.functions[0];
    const rcif::Function& main = module.functions[1];
    CHECK(read.func_id == 1);
    CHECK(read.symbol_id == 1);
    CHECK(read.local_count == 0);
    CHECK(opcodes(read) == (std::vector<std::uint16_t>{
                               op(rcif::Opcode::Global),
                               op(rcif::Opcode::Ret)}));
    const rcif::Instruction* read_global = instruction_at(read, 0, 0);
    if (read_global) {
        CHECK(read_global->operands.size() == 1);
        if (read_global->operands.size() == 1) {
            CHECK(read_global->operands[0].kind == rcif::OperandKind::SymbolId);
            // Two function symbols come first, so global id 1 is symbol 3.
            CHECK(read_global->operands[0].value == 3);
        }
    }

    CHECK(main.func_id == 2);
    CHECK(main.symbol_id == 2);
    CHECK(main.local_count == 1);
    CHECK(opcodes(main) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const),     op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store),     op(rcif::Opcode::Const),
              op(rcif::Opcode::AddrLocal), op(rcif::Opcode::Store),
              op(rcif::Opcode::Local),     op(rcif::Opcode::Pop),
              op(rcif::Opcode::Local),     op(rcif::Opcode::Ret)}));
    for (const rcif::Block& block : main.blocks) {
        CHECK(!has_opcode(&block, rcif::Opcode::Global));
        CHECK(!has_opcode(&block, rcif::Opcode::AddrGlobal));
    }
}

void test_globals_in_control_flow_and_calls() {
    Lowered lowered = lower_source(
        "int limit = 2;\n"
        "bool enabled = true;\n"
        "int bump(int x) { return x + limit; }\n"
        "int main() {\n"
        "  if (enabled) { limit = limit - 1; }\n"
        "  while (limit > 0) { limit = limit - 1; }\n"
        "  return bump(1);\n"
        "}\n");
    if (!expect_lowered(lowered, "globals in control flow and calls")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();

    CHECK(types.size() == 5);
    CHECK(types.find(4) && types.find(4)->kind == rcif::TypeKind::Bool);
    CHECK(types.find(5) && types.find(5)->kind == rcif::TypeKind::Pointer &&
          types.find(5)->base_type_id == 1);

    CHECK(constants.size() == 4);
    if (constants.size() == 4) {
        CHECK(constants.constants[0].type_ref == 1);
        CHECK(constants.constants[0].i64_value == 2);
        CHECK(constants.constants[1].kind == rcif::ConstKind::I64);
        CHECK(constants.constants[1].type_ref == 4);
        CHECK(constants.constants[1].i64_value == 1);
        CHECK(constants.constants[2].type_ref == 1);
        CHECK(constants.constants[2].i64_value == 1);
        CHECK(constants.constants[3].type_ref == 1);
        CHECK(constants.constants[3].i64_value == 0);
    }

    CHECK(globals.size() == 2);
    if (globals.size() == 2) {
        const rcif::Global* limit = globals.find(1);
        const rcif::Global* enabled = globals.find(2);
        CHECK(limit != nullptr);
        CHECK(enabled != nullptr);
        if (limit) {
            CHECK(limit->symbol_id == 3);
            CHECK(limit->type_id == 1);
            CHECK(limit->init_ref == 0);
        }
        if (enabled) {
            CHECK(enabled->symbol_id == 4);
            CHECK(enabled->type_id == 4);
            CHECK(enabled->init_ref == 1);
        }
    }

    CHECK(symbols.size() == 4);
    if (symbols.size() == 4) {
        CHECK(symbols.symbols[0].kind == rcif::SymbolKind::Function);
        CHECK(symbols.symbols[0].symbol_id == 1);
        CHECK(symbols.symbols[1].kind == rcif::SymbolKind::Function);
        CHECK(symbols.symbols[1].symbol_id == 2);
        CHECK(symbols.symbols[2].kind == rcif::SymbolKind::Global);
        CHECK(symbols.symbols[2].symbol_id == 3);
        CHECK(symbols.symbols[3].kind == rcif::SymbolKind::Global);
        CHECK(symbols.symbols[3].symbol_id == 4);
    }

    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;

    const rcif::Function& bump = module.functions[0];
    const rcif::Function& main = module.functions[1];
    CHECK(bump.func_id == 1);
    CHECK(bump.symbol_id == 1);
    CHECK(bump.local_count == 1);
    CHECK(opcodes(bump) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Arg),        op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store),      op(rcif::Opcode::Local),
              op(rcif::Opcode::Global),     op(rcif::Opcode::Add),
              op(rcif::Opcode::Ret)}));

    CHECK(main.func_id == 2);
    CHECK(main.symbol_id == 2);
    CHECK(main.local_count == 0);
    CHECK(main.blocks.size() == 6);
    CHECK(all_blocks_terminated(main));
    CHECK(has_opcode(block_with_id(main, 0), rcif::Opcode::Global));
    CHECK(has_opcode(block_with_id(main, 1), rcif::Opcode::AddrGlobal));
    CHECK(has_opcode(block_with_id(main, 3), rcif::Opcode::Global));
    CHECK(has_opcode(block_with_id(main, 4), rcif::Opcode::Store));
    CHECK(has_opcode(block_with_id(main, 5), rcif::Opcode::Call));
    const rcif::Block* call_block = block_with_id(main, 5);
    CHECK(call_block != nullptr && ends_with_opcode(call_block, rcif::Opcode::Ret));
}

void test_global_namespaces() {
    Lowered lowered = lower_source(
        "namespace N {\n"
        "  int g = 2;\n"
        "  int get() { return g; }\n"
        "}\n"
        "int main() { return N::g + N::get(); }\n");
    if (!expect_lowered(lowered, "namespaced globals")) return;

    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();

    CHECK(strings.size() == 3);
    if (strings.size() == 3) {
        CHECK(strings.at(0) == "N::get");
        CHECK(strings.at(1) == "main");
        CHECK(strings.at(2) == "N::g");
    }
    CHECK(symbols.size() == 3);
    if (symbols.size() == 3) {
        CHECK(symbols.symbols[0].kind == rcif::SymbolKind::Function);
        CHECK(symbols.symbols[1].kind == rcif::SymbolKind::Function);
        CHECK(symbols.symbols[2].kind == rcif::SymbolKind::Global);
        CHECK(symbols.symbols[2].symbol_id == 3);
        CHECK(symbols.symbols[2].definition_ref == 1);
    }
    CHECK(globals.size() == 1);
    const rcif::Global* global = globals.find(1);
    CHECK(global != nullptr);
    if (global) {
        CHECK(global->symbol_id == 3);
        CHECK(global->init_kind == rcif::GlobalInitKind::Const);
        CHECK(global->init_ref == 0);
    }
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    CHECK(opcodes(module.functions[0]) ==
          (std::vector<std::uint16_t>{op(rcif::Opcode::Global),
                                      op(rcif::Opcode::Ret)}));
    CHECK(opcodes(module.functions[1]) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Global), op(rcif::Opcode::Call),
              op(rcif::Opcode::Add), op(rcif::Opcode::Ret)}));

    // A global declared in an outer namespace is visible from a nested
    // namespace through the checker's namespace prefix search.
    {
        Lowered nested = lower_source(
            "namespace A {\n"
            "  int g = 4;\n"
            "  namespace B {\n"
            "    int read() { return g; }\n"
            "  }\n"
            "}\n"
            "int main() { return A::B::read() + A::g; }\n");
        if (!expect_lowered(nested, "nested namespace global")) return;

        const rcif::StringTable nested_strings = nested.parsed.strings();
        const rcif::SymbolTable nested_symbols = nested.parsed.symbols();
        const rcif::GlobalTable nested_globals = nested.parsed.globals();
        const rcif::IrModule nested_module = nested.parsed.ir();
        CHECK(nested_strings.size() == 3);
        if (nested_strings.size() == 3) {
            CHECK(nested_strings.at(0) == "A::B::read");
            CHECK(nested_strings.at(1) == "main");
            CHECK(nested_strings.at(2) == "A::g");
        }
        CHECK(nested_symbols.size() == 3);
        if (nested_symbols.size() == 3) {
            CHECK(nested_symbols.symbols[0].kind == rcif::SymbolKind::Function);
            CHECK(nested_symbols.symbols[1].kind == rcif::SymbolKind::Function);
            CHECK(nested_symbols.symbols[2].kind == rcif::SymbolKind::Global);
            CHECK(nested_symbols.symbols[2].symbol_id == 3);
        }
        CHECK(nested_globals.size() == 1);
        CHECK(nested_module.functions.size() == 2);
        if (nested_module.functions.size() == 2) {
            CHECK(opcodes(nested_module.functions[0]) ==
                  (std::vector<std::uint16_t>{op(rcif::Opcode::Global),
                                              op(rcif::Opcode::Ret)}));
            CHECK(opcodes(nested_module.functions[1]) ==
                  (std::vector<std::uint16_t>{
                      op(rcif::Opcode::Call), op(rcif::Opcode::Global),
                      op(rcif::Opcode::Add), op(rcif::Opcode::Ret)}));
        }
    }
}

// ---------------------------------------------------------------------------
// Void functions, forward declarations and missing main
// ---------------------------------------------------------------------------

void test_void_function() {
    Lowered lowered = lower_source(
        "void note() { } int main() { note(); return 0; }");
    if (!expect_lowered(lowered, "void function")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::TypeRecord* void_type = types.find(1);
    CHECK(void_type != nullptr);
    if (void_type) CHECK(void_type->kind == rcif::TypeKind::Void);
    CHECK(types.find(3) && types.find(3)->kind == rcif::TypeKind::Function);
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& note = module.functions[0];
    CHECK(note.local_count == 0);
    CHECK(opcodes(note) ==
          (std::vector<std::uint16_t>{op(rcif::Opcode::Ret)}));
    const rcif::Instruction* note_ret = instruction_at(note, 0, 0);
    if (note_ret) CHECK(note_ret->type_ref == 0);
    const rcif::Function& main_function = module.functions[1];
    CHECK(opcodes(main_function) ==
          (std::vector<std::uint16_t>{op(rcif::Opcode::Call),
                                      op(rcif::Opcode::Const),
                                      op(rcif::Opcode::Ret)}));
    const rcif::Instruction* call = instruction_at(main_function, 0, 0);
    if (call) {
        CHECK(call->type_ref == 0);
        CHECK(call->operands.size() == 1);
        if (call->operands.size() == 1) {
            CHECK(call->operands[0].kind == rcif::OperandKind::SymbolId);
            CHECK(call->operands[0].value == 1);
        }
    }
    for (std::uint16_t opcode : opcodes(main_function)) {
        CHECK(opcode != op(rcif::Opcode::Pop));
    }
    CHECK(symbols.size() == 2);
    if (symbols.size() == 2) {
        CHECK(function_signature_is(types, symbols.symbols[0],
                                    {rcif::TypeKind::Void}));
    }
}

void test_forward_declaration_is_deduplicated() {
    Lowered lowered = lower_source(
        "int later(int x); int main() { return later(9); } "
        "int later(int x) { return x + 1; }");
    if (!expect_lowered(lowered, "forward declaration")) return;
    const rcif::RcifFile& file = lowered.parsed;
    const rcif::IrModule module = file.ir();
    const rcif::StringTable strings = file.strings();
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    CHECK(module.functions[0].func_id == 1);
    CHECK(module.functions[1].func_id == 2);
    CHECK(opcodes(module.functions[1]) ==
          (std::vector<std::uint16_t>{op(rcif::Opcode::Const),
                                      op(rcif::Opcode::Call),
                                      op(rcif::Opcode::Ret)}));
    const rcif::Instruction* call = instruction_at(module.functions[1], 0, 1);
    if (call) {
        CHECK(call->operands.size() == 1);
        if (call->operands.size() == 1) {
            CHECK(call->operands[0].kind == rcif::OperandKind::SymbolId);
            CHECK(call->operands[0].value == 1);
        }
    }
    CHECK(strings.size() == 2);
    if (strings.size() == 2) {
        CHECK(strings.at(0) == "later");
        CHECK(strings.at(1) == "main");
    }
}

void test_no_main_required() {
    Lowered lowered = lower_source(
        "int helper(int x) { return x + 1; }");
    if (!expect_lowered(lowered, "helper without main")) return;
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        CHECK(module.functions[0].local_count == 1);
    }
}

// ---------------------------------------------------------------------------
// Composite types: struct, enum, nominal scalar
// ---------------------------------------------------------------------------

void test_composite_type_table() {
    Lowered lowered = lower_source(
        "enum Color { Red, Green = 5, Blue }\n"
        "type UserID long\n"
        "struct Point { int x; int y; Color color; UserID id; }\n"
        "struct Box { Point origin; Point corner; }\n"
        "struct Forward;\n"
        "struct Forward { int value; }\n"
        "enum Mode;\n"
        "enum Mode { Off, On }\n"
        "type FwdType;\n"
        "type FwdType int\n"
        "int main() { return 0; }\n");
    if (!expect_lowered(lowered, "composite type table")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::GlobalTable globals = lowered.parsed.globals();

    // 1 int, 2 Color, 3 long, 4 UserID, 5 Point, 6 Box, 7 Forward, 8 Mode,
    // 9 FwdType, 10 Function(main).
    CHECK(types.size() == 10);
    CHECK(types.find(1) && types.find(1)->kind == rcif::TypeKind::Int);
    CHECK(types.find(3) && types.find(3)->kind == rcif::TypeKind::Long);
    CHECK(globals.empty());
    // Types are not symbols in this pass; only function/global symbols exist.
    CHECK(symbols.size() == 1);
    if (symbols.size() == 1) {
        CHECK(symbols.symbols[0].kind == rcif::SymbolKind::Function);
        CHECK(symbols.symbols[0].symbol_id == 1);
    }

    // Function name first, then named type/member names in declaration order.
    CHECK(strings.size() == 20);
    if (strings.size() == 20) {
        CHECK(strings.at(0) == "main");
        CHECK(strings.at(1) == "Color");
        CHECK(strings.at(2) == "Red");
        CHECK(strings.at(3) == "Green");
        CHECK(strings.at(4) == "Blue");
        CHECK(strings.at(5) == "UserID");
        CHECK(strings.at(6) == "Point");
        CHECK(strings.at(7) == "x");
        CHECK(strings.at(8) == "y");
        CHECK(strings.at(9) == "color");
        CHECK(strings.at(10) == "id");
        CHECK(strings.at(11) == "Box");
        CHECK(strings.at(12) == "origin");
        CHECK(strings.at(13) == "corner");
        CHECK(strings.at(14) == "Forward");
        CHECK(strings.at(15) == "value");
        CHECK(strings.at(16) == "Mode");
        CHECK(strings.at(17) == "Off");
        CHECK(strings.at(18) == "On");
        CHECK(strings.at(19) == "FwdType");
    }

    const rcif::TypeRecord* color = named_type_record(
        types, strings, rcif::TypeKind::Enum, "Color");
    CHECK(color != nullptr);
    if (color) {
        CHECK(color->type_id == 2);
        CHECK(color->base_type_id == 1);
        CHECK(color->flags == 0);
        CHECK(enum_items_are(color, strings, {"Red", "Green", "Blue"},
                             {0, 5, 6}));
    }

    const rcif::TypeRecord* user_id = named_type_record(
        types, strings, rcif::TypeKind::Nominal, "UserID");
    CHECK(user_id != nullptr);
    if (user_id) {
        CHECK(user_id->type_id == 4);
        CHECK(user_id->base_type_id == 3);
        CHECK(user_id->flags == 0);
        CHECK(user_id->items.empty());
    }

    const rcif::TypeRecord* point = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Point");
    CHECK(point != nullptr);
    if (point) {
        CHECK(point->type_id == 5);
        CHECK(point->base_type_id == 0);
        CHECK(point->flags == 0);
        CHECK(field_items_are(point, strings, {"x", "y", "color", "id"},
                              {1, 1, 2, 4}));
    }

    const rcif::TypeRecord* box = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Box");
    CHECK(box != nullptr);
    if (box) {
        CHECK(box->type_id == 6);
        CHECK(field_items_are(box, strings, {"origin", "corner"}, {5, 5}));
    }

    // The complete definition wins over the forward declaration.
    const rcif::TypeRecord* forward = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Forward");
    CHECK(forward != nullptr);
    if (forward) {
        CHECK(forward->type_id == 7);
        CHECK(field_items_are(forward, strings, {"value"}, {1}));
    }

    const rcif::TypeRecord* mode = named_type_record(
        types, strings, rcif::TypeKind::Enum, "Mode");
    CHECK(mode != nullptr);
    if (mode) {
        CHECK(mode->type_id == 8);
        CHECK(mode->base_type_id == 1);
        CHECK(enum_items_are(mode, strings, {"Off", "On"}, {0, 1}));
    }

    const rcif::TypeRecord* fwd_type = named_type_record(
        types, strings, rcif::TypeKind::Nominal, "FwdType");
    CHECK(fwd_type != nullptr);
    if (fwd_type) {
        CHECK(fwd_type->type_id == 9);
        CHECK(fwd_type->base_type_id == 1);
        CHECK(fwd_type->items.empty());
    }
    CHECK(types.find(10) && types.find(10)->kind == rcif::TypeKind::Function);
}

void test_unused_unsupported_named_types_are_skipped() {
    Lowered lowered = lower_source(
        "struct Bad { int(int)* fp; }\n"
        "struct Only;\n"
        "struct Good { int x; }\n"
        "enum UnusedEnum { U1, U2 }\n"
        "type UnusedNominal int\n"
        "int main() { return 0; }\n");
    if (!expect_lowered(lowered, "unused unsupported named types")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();

    // A struct with a function pointer field is representable, so Bad is
    // emitted even when unused. The forward-only struct still produces no
    // record or strings; representable named types are emitted when unused.
    // Bad adds its Function and Function-pointer records (3 types total).
    CHECK(named_type_record(types, strings, rcif::TypeKind::Struct, "Bad") !=
          nullptr);
    CHECK(named_type_record(types, strings, rcif::TypeKind::Struct, "Only") ==
          nullptr);
    CHECK(named_type_record(types, strings, rcif::TypeKind::Struct, "Good") !=
          nullptr);
    CHECK(named_type_record(types, strings, rcif::TypeKind::Enum,
                            "UnusedEnum") != nullptr);
    CHECK(named_type_record(types, strings, rcif::TypeKind::Nominal,
                            "UnusedNominal") != nullptr);
    CHECK(types.size() == 8);
    bool has_bad_string = false;
    bool has_only_string = false;
    for (const std::string& entry : strings.entries) {
        if (entry == "Bad") has_bad_string = true;
        if (entry == "Only") has_only_string = true;
    }
    CHECK(has_bad_string);
    CHECK(!has_only_string);
}

void test_struct_local_initialization_copy_and_fields() {
    Lowered lowered = lower_source(
        "struct Inner { int a; int b; }\n"
        "struct Outer { Inner inner; int z; }\n"
        "int main() {\n"
        "  Outer o = { { 1 }, 2 };\n"
        "  Outer p = o;\n"
        "  Outer q;\n"
        "  q = p;\n"
        "  q.inner.b = 3;\n"
        "  q.z = q.inner.a;\n"
        "  return q.inner.b;\n"
        "}\n");
    if (!expect_lowered(lowered, "struct local initialization")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Inner, 3 Outer, 4 Function, then Pointer(Outer),
    // Pointer(Inner), Pointer(int).
    CHECK(types.size() == 7);
    CHECK(types.find(4) && types.find(4)->kind == rcif::TypeKind::Function);
    CHECK(types.find(5) && types.find(5)->kind == rcif::TypeKind::Pointer &&
          types.find(5)->base_type_id == 3);
    CHECK(types.find(6) && types.find(6)->kind == rcif::TypeKind::Pointer &&
          types.find(6)->base_type_id == 2);
    CHECK(types.find(7) && types.find(7)->kind == rcif::TypeKind::Pointer &&
          types.find(7)->base_type_id == 1);

    const rcif::TypeRecord* inner = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Inner");
    const rcif::TypeRecord* outer = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Outer");
    CHECK(inner && inner->type_id == 2);
    CHECK(inner && field_items_are(inner, strings, {"a", "b"}, {1, 1}));
    CHECK(outer && outer->type_id == 3);
    CHECK(outer && field_items_are(outer, strings, {"inner", "z"}, {2, 1}));

    CHECK(constants.size() == 4);
    if (constants.size() == 4) {
        CHECK(constants.constants[0].i64_value == 1);
        CHECK(constants.constants[1].i64_value == 0);
        CHECK(constants.constants[2].i64_value == 2);
        CHECK(constants.constants[3].i64_value == 3);
        for (const rcif::Constant& constant : constants.constants) {
            CHECK(constant.type_ref == 1);
            CHECK(constant.kind == rcif::ConstKind::I64);
        }
    }

    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 3);
    CHECK(all_blocks_terminated(main_function));
    CHECK(count_opcode(main_function, rcif::Opcode::AddrField) == 20);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 7);
    CHECK(count_opcode(main_function, rcif::Opcode::Store) == 10);
    CHECK(count_opcode(main_function, rcif::Opcode::MakeRecord) == 0);
    CHECK(count_opcode(main_function, rcif::Opcode::Extract) == 0);
    CHECK(count_opcode(main_function, rcif::Opcode::Field) == 0);

    // o = { {1}, 2 }: field a=1, missing b zero, then z=2.
    const rcif::Instruction* c1 = instruction_at(main_function, 0, 0);
    CHECK(c1 && c1->opcode == op(rcif::Opcode::Const) && c1->type_ref == 1);
    if (c1 && !c1->operands.empty()) CHECK(c1->operands[0].value == 0);
    const rcif::Instruction* addr0 = instruction_at(main_function, 0, 1);
    CHECK(addr0 && addr0->opcode == op(rcif::Opcode::AddrLocal) &&
          addr0->type_ref == 5);
    if (addr0 && !addr0->operands.empty()) CHECK(addr0->operands[0].value == 0);
    const rcif::Instruction* field_a = instruction_at(main_function, 0, 2);
    CHECK(field_a && field_a->opcode == op(rcif::Opcode::AddrField) &&
          field_a->type_ref == 6);
    if (field_a && !field_a->operands.empty()) {
        CHECK(field_a->operands[0].kind == rcif::OperandKind::Immediate);
        CHECK(field_a->operands[0].value == 0);
    }
    const rcif::Instruction* field_b = instruction_at(main_function, 0, 3);
    CHECK(field_b && field_b->opcode == op(rcif::Opcode::AddrField) &&
          field_b->type_ref == 7);
    if (field_b && !field_b->operands.empty()) CHECK(field_b->operands[0].value == 0);
    const rcif::Instruction* store0 = instruction_at(main_function, 0, 4);
    CHECK(store0 && store0->opcode == op(rcif::Opcode::Store) &&
          store0->type_ref == 0);
    const rcif::Instruction* zero_b = instruction_at(main_function, 0, 5);
    CHECK(zero_b && zero_b->opcode == op(rcif::Opcode::Const));
    if (zero_b && !zero_b->operands.empty()) CHECK(zero_b->operands[0].value == 1);
    // The struct copy p = o loads the whole aggregate with the struct type.
    const rcif::Instruction* copy_load = instruction_at(main_function, 0, 15);
    CHECK(copy_load && copy_load->opcode == op(rcif::Opcode::Load) &&
          copy_load->type_ref == 3);
}

void test_struct_global_zero_and_field_access() {
    Lowered lowered = lower_source(
        "struct Pair { int a; int b; }\n"
        "Pair g;\n"
        "int main() {\n"
        "  g.a = 4;\n"
        "  return g.a + g.b;\n"
        "}\n");
    if (!expect_lowered(lowered, "struct global zero and field access")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::ConstPool constants = lowered.parsed.constants();

    // 1 int, 2 Pair, 3 Function, 4 Pointer(Pair), 5 Pointer(int).
    CHECK(types.size() == 5);
    CHECK(types.find(4) && types.find(4)->kind == rcif::TypeKind::Pointer &&
          types.find(4)->base_type_id == 2);
    CHECK(types.find(5) && types.find(5)->kind == rcif::TypeKind::Pointer &&
          types.find(5)->base_type_id == 1);
    CHECK(strings.size() == 5);
    if (strings.size() == 5) {
        CHECK(strings.at(0) == "main");
        CHECK(strings.at(1) == "g");
        CHECK(strings.at(2) == "Pair");
        CHECK(strings.at(3) == "a");
        CHECK(strings.at(4) == "b");
    }

    CHECK(globals.size() == 1);
    const rcif::Global* global = globals.find(1);
    CHECK(global != nullptr);
    if (global) {
        CHECK(global->type_id == 2);
        CHECK(global->symbol_id == 2);
        CHECK(global->init_kind == rcif::GlobalInitKind::Zero);
        CHECK(global->init_ref == 0);
    }
    CHECK(symbols.size() == 2);
    if (symbols.size() == 2) {
        CHECK(symbols.symbols[1].kind == rcif::SymbolKind::Global);
        CHECK(symbols.symbols[1].symbol_id == 2);
        CHECK(symbols.symbols[1].signature_ref == 2);
        CHECK(symbols.symbols[1].definition_ref == 1);
    }
    CHECK(constants.size() == 1);
    if (constants.size() == 1) {
        CHECK(constants.constants[0].i64_value == 4);
        CHECK(constants.constants[0].type_ref == 1);
    }

    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 0);
    CHECK(all_blocks_terminated(main_function));
    CHECK(opcodes(main_function) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const),       op(rcif::Opcode::AddrGlobal),
              op(rcif::Opcode::AddrField),   op(rcif::Opcode::Store),
              op(rcif::Opcode::AddrGlobal),  op(rcif::Opcode::AddrField),
              op(rcif::Opcode::Load),        op(rcif::Opcode::Pop),
              op(rcif::Opcode::AddrGlobal),  op(rcif::Opcode::AddrField),
              op(rcif::Opcode::Load),        op(rcif::Opcode::AddrGlobal),
              op(rcif::Opcode::AddrField),   op(rcif::Opcode::Load),
              op(rcif::Opcode::Add),         op(rcif::Opcode::Ret)}));
    CHECK(count_opcode(main_function, rcif::Opcode::MakeRecord) == 0);
    const rcif::Instruction* first_addr = instruction_at(main_function, 0, 1);
    CHECK(first_addr && first_addr->opcode == op(rcif::Opcode::AddrGlobal));
    if (first_addr) {
        CHECK(first_addr->type_ref == 4);
        CHECK(first_addr->operands.size() == 1);
        if (!first_addr->operands.empty()) {
            CHECK(first_addr->operands[0].kind == rcif::OperandKind::SymbolId);
            CHECK(first_addr->operands[0].value == 2);
        }
    }
}

void test_struct_initializer_list_missing_nested() {
    Lowered lowered = lower_source(
        "struct Inner { int a; int b; }\n"
        "struct Outer { Inner inner; int z; }\n"
        "int main() {\n"
        "  Outer o = { };\n"
        "  return o.inner.a;\n"
        "}\n");
    if (!expect_lowered(lowered, "struct initializer list missing nested")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Inner, 3 Outer, 4 Function, 5 Pointer(Outer),
    // 6 Pointer(Inner), 7 Pointer(int).
    CHECK(types.size() == 7);
    const rcif::TypeRecord* inner = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Inner");
    const rcif::TypeRecord* outer = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Outer");
    CHECK(inner && inner->type_id == 2);
    CHECK(outer && outer->type_id == 3);
    CHECK(constants.size() == 1);
    if (constants.size() == 1) {
        CHECK(constants.constants[0].type_ref == 1);
        CHECK(constants.constants[0].i64_value == 0);
    }
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 1);
    CHECK(opcodes(main_function) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const),      op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::AddrField),  op(rcif::Opcode::AddrField),
              op(rcif::Opcode::Store),      op(rcif::Opcode::Const),
              op(rcif::Opcode::AddrLocal),  op(rcif::Opcode::AddrField),
              op(rcif::Opcode::AddrField),  op(rcif::Opcode::Store),
              op(rcif::Opcode::Const),      op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::AddrField),  op(rcif::Opcode::Store),
              op(rcif::Opcode::AddrLocal),  op(rcif::Opcode::AddrField),
              op(rcif::Opcode::AddrField),  op(rcif::Opcode::Load),
              op(rcif::Opcode::Ret)}));
}

void test_struct_global_copy_and_read() {
    Lowered lowered = lower_source(
        "struct Pair { int a; int b; }\n"
        "Pair g;\n"
        "Pair h;\n"
        "int main() {\n"
        "  h.a = 7;\n"
        "  g = h;\n"
        "  return g.a;\n"
        "}\n");
    if (!expect_lowered(lowered, "struct global copy and read")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Pair, 3 Function, 4 Pointer(Pair), 5 Pointer(int).
    CHECK(types.size() == 5);
    CHECK(globals.size() == 2);
    if (globals.size() == 2) {
        CHECK(globals.find(1) && globals.find(1)->type_id == 2 &&
              globals.find(1)->init_kind == rcif::GlobalInitKind::Zero);
        CHECK(globals.find(2) && globals.find(2)->type_id == 2 &&
              globals.find(2)->init_kind == rcif::GlobalInitKind::Zero);
    }
    CHECK(symbols.size() == 3);
    if (symbols.size() == 3) {
        CHECK(symbols.symbols[1].symbol_id == 2);
        CHECK(symbols.symbols[2].symbol_id == 3);
    }
    CHECK(constants.size() == 1);
    if (constants.size() == 1) CHECK(constants.constants[0].i64_value == 7);
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(all_blocks_terminated(main_function));
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 4);
    CHECK(opcodes(main_function) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const),       op(rcif::Opcode::AddrGlobal),
              op(rcif::Opcode::AddrField),   op(rcif::Opcode::Store),
              op(rcif::Opcode::AddrGlobal),  op(rcif::Opcode::AddrField),
              op(rcif::Opcode::Load),        op(rcif::Opcode::Pop),
              op(rcif::Opcode::AddrGlobal),  op(rcif::Opcode::Load),
              op(rcif::Opcode::AddrGlobal),  op(rcif::Opcode::Store),
              op(rcif::Opcode::AddrGlobal),  op(rcif::Opcode::Load),
              op(rcif::Opcode::Pop),         op(rcif::Opcode::AddrGlobal),
              op(rcif::Opcode::AddrField),   op(rcif::Opcode::Load),
              op(rcif::Opcode::Ret)}));
    // g = h loads the whole struct with the struct type, then stores it.
    const rcif::Instruction* copy_load = instruction_at(main_function, 0, 9);
    CHECK(copy_load && copy_load->opcode == op(rcif::Opcode::Load) &&
          copy_load->type_ref == 2);
    const rcif::Instruction* reload = instruction_at(main_function, 0, 13);
    CHECK(reload && reload->opcode == op(rcif::Opcode::Load) &&
          reload->type_ref == 2);
}

void test_enum_values_fields_params_and_returns() {
    Lowered lowered = lower_source(
        "enum Color { Red, Green, Blue }\n"
        "struct Pixel { Color c; int n; }\n"
        "Color choose(Color c) {\n"
        "  if (c == Color::Green) { return Color::Blue; }\n"
        "  return Color::Red;\n"
        "}\n"
        "int main() {\n"
        "  Color c = Color::Green;\n"
        "  Pixel p = { c, 2 };\n"
        "  if (p.c == Color::Green) { c = choose(c); }\n"
        "  p.c = Color::Red;\n"
        "  return (int)c + p.n;\n"
        "}\n");
    if (!expect_lowered(lowered, "enum values fields params and returns")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Color, 3 Pixel, 4 Function(choose), 5 Function(main),
    // 6 Pointer(Color), 7 Bool, 8 Pointer(Pixel), 9 Pointer(int).
    CHECK(types.size() == 9);
    CHECK(types.find(7) && types.find(7)->kind == rcif::TypeKind::Bool);
    CHECK(types.find(6) && types.find(6)->kind == rcif::TypeKind::Pointer &&
          types.find(6)->base_type_id == 2);
    CHECK(types.find(8) && types.find(8)->kind == rcif::TypeKind::Pointer &&
          types.find(8)->base_type_id == 3);
    CHECK(types.find(9) && types.find(9)->kind == rcif::TypeKind::Pointer &&
          types.find(9)->base_type_id == 1);

    const rcif::TypeRecord* color = named_type_record(
        types, strings, rcif::TypeKind::Enum, "Color");
    CHECK(color && color->type_id == 2 && color->base_type_id == 1);
    CHECK(color && enum_items_are(color, strings, {"Red", "Green", "Blue"},
                                  {0, 1, 2}));
    const rcif::TypeRecord* pixel = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Pixel");
    CHECK(pixel && pixel->type_id == 3);
    CHECK(pixel && field_items_are(pixel, strings, {"c", "n"}, {2, 1}));

    CHECK(strings.size() == 9);
    if (strings.size() == 9) {
        CHECK(strings.at(0) == "choose");
        CHECK(strings.at(1) == "main");
        CHECK(strings.at(2) == "Color");
        CHECK(strings.at(3) == "Red");
        CHECK(strings.at(4) == "Green");
        CHECK(strings.at(5) == "Blue");
        CHECK(strings.at(6) == "Pixel");
        CHECK(strings.at(7) == "c");
        CHECK(strings.at(8) == "n");
    }

    // Green (enum), Blue (enum), Red (enum), then the int literal 2.
    CHECK(constants.size() == 4);
    if (constants.size() == 4) {
        CHECK(constants.constants[0].type_ref == 2);
        CHECK(constants.constants[0].i64_value == 1);
        CHECK(constants.constants[1].type_ref == 2);
        CHECK(constants.constants[1].i64_value == 2);
        CHECK(constants.constants[2].type_ref == 2);
        CHECK(constants.constants[2].i64_value == 0);
        CHECK(constants.constants[3].type_ref == 1);
        CHECK(constants.constants[3].i64_value == 2);
    }

    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& choose = module.functions[0];
    const rcif::Function& main_function = module.functions[1];
    CHECK(choose.local_count == 1);
    CHECK(choose.blocks.size() == 3);
    CHECK(opcodes(choose, 0) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Arg), op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store), op(rcif::Opcode::Local),
              op(rcif::Opcode::Cast), op(rcif::Opcode::Const),
              op(rcif::Opcode::Cast), op(rcif::Opcode::Eq),
              op(rcif::Opcode::CondBr)}));
    const rcif::Instruction* enum_local = instruction_at(choose, 0, 3);
    CHECK(enum_local && enum_local->opcode == op(rcif::Opcode::Local) &&
          enum_local->type_ref == 2);
    const rcif::Instruction* enum_cast = instruction_at(choose, 0, 4);
    CHECK(enum_cast && enum_cast->opcode == op(rcif::Opcode::Cast) &&
          enum_cast->type_ref == 1);
    const rcif::Instruction* ret_blue = instruction_at(choose, 1, 1);
    CHECK(ret_blue && ret_blue->opcode == op(rcif::Opcode::Ret) &&
          ret_blue->type_ref == 2);

    CHECK(main_function.local_count == 2);
    CHECK(main_function.blocks.size() == 3);
    CHECK(all_blocks_terminated(main_function));
    CHECK(opcodes(main_function, 0) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const),      op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store),      op(rcif::Opcode::Local),
              op(rcif::Opcode::AddrLocal),  op(rcif::Opcode::AddrField),
              op(rcif::Opcode::Store),      op(rcif::Opcode::Const),
              op(rcif::Opcode::AddrLocal),  op(rcif::Opcode::AddrField),
              op(rcif::Opcode::Store),      op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::AddrField),  op(rcif::Opcode::Load),
              op(rcif::Opcode::Cast),       op(rcif::Opcode::Const),
              op(rcif::Opcode::Cast),       op(rcif::Opcode::Eq),
              op(rcif::Opcode::CondBr)}));
    const rcif::Instruction* p_c_read = instruction_at(main_function, 0, 13);
    CHECK(p_c_read && p_c_read->opcode == op(rcif::Opcode::Load) &&
          p_c_read->type_ref == 2);
    CHECK(opcodes(main_function, 1) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Local),     op(rcif::Opcode::Call),
              op(rcif::Opcode::AddrLocal), op(rcif::Opcode::Store),
              op(rcif::Opcode::Local),     op(rcif::Opcode::Pop),
              op(rcif::Opcode::Br)}));
    const rcif::Instruction* call = instruction_at(main_function, 1, 1);
    CHECK(call && call->opcode == op(rcif::Opcode::Call) &&
          call->type_ref == 2);
    CHECK(opcodes(main_function, 2) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const),     op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::AddrField), op(rcif::Opcode::Store),
              op(rcif::Opcode::AddrLocal), op(rcif::Opcode::AddrField),
              op(rcif::Opcode::Load),      op(rcif::Opcode::Pop),
              op(rcif::Opcode::Local),     op(rcif::Opcode::Cast),
              op(rcif::Opcode::AddrLocal), op(rcif::Opcode::AddrField),
              op(rcif::Opcode::Load),      op(rcif::Opcode::Add),
              op(rcif::Opcode::Ret)}));
}

void test_enum_globals_and_unary_constants() {
    Lowered lowered = lower_source(
        "enum Color { Red, Green, Blue }\n"
        "Color g = Color::Blue;\n"
        "int n = Color::Red;\n"
        "int m = -Color::Green;\n"
        "Color z;\n"
        "int main() { return n + m + (int)z; }\n");
    if (!expect_lowered(lowered, "enum globals and unary constants")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();

    CHECK(types.size() == 3);
    CHECK(types.find(1) && types.find(1)->kind == rcif::TypeKind::Int);
    CHECK(types.find(2) && types.find(2)->kind == rcif::TypeKind::Enum);
    CHECK(types.find(3) && types.find(3)->kind == rcif::TypeKind::Function);
    CHECK(strings.size() == 9);
    if (strings.size() == 9) {
        CHECK(strings.at(0) == "main");
        CHECK(strings.at(1) == "g");
        CHECK(strings.at(2) == "n");
        CHECK(strings.at(3) == "m");
        CHECK(strings.at(4) == "z");
        CHECK(strings.at(5) == "Color");
        CHECK(strings.at(6) == "Red");
        CHECK(strings.at(7) == "Green");
        CHECK(strings.at(8) == "Blue");
    }

    CHECK(constants.size() == 3);
    if (constants.size() == 3) {
        CHECK(constants.constants[0].type_ref == 2);
        CHECK(constants.constants[0].i64_value == 2);
        CHECK(constants.constants[1].type_ref == 1);
        CHECK(constants.constants[1].i64_value == 0);
        CHECK(constants.constants[2].type_ref == 1);
        CHECK(constants.constants[2].i64_value == -1);
    }

    CHECK(globals.size() == 4);
    if (globals.size() == 4) {
        const rcif::Global* g = globals.find(1);
        const rcif::Global* n = globals.find(2);
        const rcif::Global* m = globals.find(3);
        const rcif::Global* z = globals.find(4);
        CHECK(g && g->type_id == 2 && g->init_kind == rcif::GlobalInitKind::Const &&
              g->init_ref == 0);
        CHECK(n && n->type_id == 1 && n->init_kind == rcif::GlobalInitKind::Const &&
              n->init_ref == 1);
        CHECK(m && m->type_id == 1 && m->init_kind == rcif::GlobalInitKind::Const &&
              m->init_ref == 2);
        CHECK(z && z->type_id == 2 && z->init_kind == rcif::GlobalInitKind::Zero &&
              z->init_ref == 0);
    }
    CHECK(symbols.size() == 5);
    if (symbols.size() == 5) {
        for (std::size_t i = 1; i < 5; ++i) {
            CHECK(symbols.symbols[i].kind == rcif::SymbolKind::Global);
            CHECK(symbols.symbols[i].symbol_id == i + 1);
        }
        CHECK(symbols.symbols[1].signature_ref == 2);
        CHECK(symbols.symbols[2].signature_ref == 1);
        CHECK(symbols.symbols[3].signature_ref == 1);
        CHECK(symbols.symbols[4].signature_ref == 2);
    }

    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    CHECK(opcodes(module.functions[0]) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Global), op(rcif::Opcode::Global),
              op(rcif::Opcode::Add), op(rcif::Opcode::Global),
              op(rcif::Opcode::Cast), op(rcif::Opcode::Add),
              op(rcif::Opcode::Ret)}));
}

void test_nominal_scalar_casts_params_and_returns() {
    Lowered lowered = lower_source(
        "type UserID int\n"
        "type Score long\n"
        "UserID to_user(int x) { return (UserID)x; }\n"
        "int from_user(UserID u) { return (int)u; }\n"
        "Score mix(UserID u, Score s) {\n"
        "  return (Score)((long)(int)u + (long)s);\n"
        "}\n"
        "int main() {\n"
        "  UserID u = (UserID)7;\n"
        "  u = (UserID)((int)u + 1);\n"
        "  return from_user(u);\n"
        "}\n");
    if (!expect_lowered(lowered, "nominal scalar casts params and returns")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();

    // 1 int, 2 UserID, 3 long, 4 Score, 5..8 four Function types,
    // 9 Pointer(int), 10 Pointer(UserID), 11 Pointer(Score).
    CHECK(types.size() == 11);
    CHECK(types.find(3) && types.find(3)->kind == rcif::TypeKind::Long);
    const rcif::TypeRecord* user_id = named_type_record(
        types, strings, rcif::TypeKind::Nominal, "UserID");
    const rcif::TypeRecord* score = named_type_record(
        types, strings, rcif::TypeKind::Nominal, "Score");
    CHECK(user_id && user_id->type_id == 2 && user_id->base_type_id == 1);
    CHECK(score && score->type_id == 4 && score->base_type_id == 3);
    CHECK(user_id && user_id->items.empty());
    CHECK(score && score->items.empty());
    CHECK(types.find(9) && types.find(9)->kind == rcif::TypeKind::Pointer &&
          types.find(9)->base_type_id == 1);
    CHECK(types.find(10) && types.find(10)->kind == rcif::TypeKind::Pointer &&
          types.find(10)->base_type_id == 2);
    CHECK(types.find(11) && types.find(11)->kind == rcif::TypeKind::Pointer &&
          types.find(11)->base_type_id == 4);

    CHECK(strings.size() == 6);
    if (strings.size() == 6) {
        CHECK(strings.at(0) == "to_user");
        CHECK(strings.at(1) == "from_user");
        CHECK(strings.at(2) == "mix");
        CHECK(strings.at(3) == "main");
        CHECK(strings.at(4) == "UserID");
        CHECK(strings.at(5) == "Score");
    }
    CHECK(constants.size() == 2);
    if (constants.size() == 2) {
        CHECK(constants.constants[0].type_ref == 1);
        CHECK(constants.constants[0].i64_value == 7);
        CHECK(constants.constants[1].type_ref == 1);
        CHECK(constants.constants[1].i64_value == 1);
    }
    CHECK(symbols.size() == 4);
    CHECK(module.functions.size() == 4);
    if (module.functions.size() != 4) return;

    const rcif::Function& to_user = module.functions[0];
    const rcif::Function& from_user = module.functions[1];
    const rcif::Function& main_function = module.functions[3];
    CHECK(opcodes(to_user) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Arg), op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store), op(rcif::Opcode::Local),
              op(rcif::Opcode::Cast), op(rcif::Opcode::Ret)}));
    const rcif::Instruction* to_user_cast = instruction_at(to_user, 0, 4);
    CHECK(to_user_cast && to_user_cast->opcode == op(rcif::Opcode::Cast) &&
          to_user_cast->type_ref == 2);
    const rcif::Instruction* to_user_ret = instruction_at(to_user, 0, 5);
    CHECK(to_user_ret && to_user_ret->opcode == op(rcif::Opcode::Ret) &&
          to_user_ret->type_ref == 2);
    CHECK(opcodes(from_user) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Arg), op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store), op(rcif::Opcode::Local),
              op(rcif::Opcode::Cast), op(rcif::Opcode::Ret)}));
    const rcif::Instruction* from_user_cast = instruction_at(from_user, 0, 4);
    CHECK(from_user_cast && from_user_cast->opcode == op(rcif::Opcode::Cast) &&
          from_user_cast->type_ref == 1);

    CHECK(main_function.local_count == 1);
    CHECK(opcodes(main_function) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const),     op(rcif::Opcode::Cast),
              op(rcif::Opcode::AddrLocal), op(rcif::Opcode::Store),
              op(rcif::Opcode::Local),     op(rcif::Opcode::Cast),
              op(rcif::Opcode::Const),     op(rcif::Opcode::Add),
              op(rcif::Opcode::Cast),      op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store),     op(rcif::Opcode::Local),
              op(rcif::Opcode::Pop),       op(rcif::Opcode::Local),
              op(rcif::Opcode::Call),      op(rcif::Opcode::Ret)}));
    const rcif::Instruction* main_cast = instruction_at(main_function, 0, 1);
    CHECK(main_cast && main_cast->type_ref == 2);
    const rcif::Instruction* extra_cast = instruction_at(main_function, 0, 8);
    CHECK(extra_cast && extra_cast->type_ref == 2);
}

void test_enum_arithmetic_and_switch() {
    Lowered lowered = lower_source(
        "enum Color { Red, Green, Blue }\n"
        "int describe(Color c) {\n"
        "  switch (c) {\n"
        "    case Color::Red: return 1;\n"
        "    case Color::Green: return 2;\n"
        "    default: return 3;\n"
        "  }\n"
        "  return 4;\n"
        "}\n"
        "int main() {\n"
        "  Color c = Color::Blue;\n"
        "  int x = c + Color::Green;\n"
        "  return x + describe(c);\n"
        "}\n");
    if (!expect_lowered(lowered, "enum arithmetic and switch")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Color, 3 Function(describe), 4 Function(main),
    // 5 Pointer(Color), 6 Bool, 7 Pointer(int).
    CHECK(types.size() == 7);
    CHECK(types.find(6) && types.find(6)->kind == rcif::TypeKind::Bool);
    CHECK(types.find(7) && types.find(7)->kind == rcif::TypeKind::Pointer &&
          types.find(7)->base_type_id == 1);
    const rcif::TypeRecord* color = named_type_record(
        types, strings, rcif::TypeKind::Enum, "Color");
    CHECK(color && color->type_id == 2);

    // Red, Green, then the four int return constants, then Blue.
    CHECK(constants.size() == 7);
    if (constants.size() == 7) {
        CHECK(constants.constants[0].type_ref == 2);
        CHECK(constants.constants[0].i64_value == 0);
        CHECK(constants.constants[1].type_ref == 2);
        CHECK(constants.constants[1].i64_value == 1);
        CHECK(constants.constants[2].type_ref == 1);
        CHECK(constants.constants[2].i64_value == 1);
        CHECK(constants.constants[3].type_ref == 1);
        CHECK(constants.constants[3].i64_value == 2);
        CHECK(constants.constants[4].type_ref == 1);
        CHECK(constants.constants[4].i64_value == 3);
        CHECK(constants.constants[5].type_ref == 1);
        CHECK(constants.constants[5].i64_value == 4);
        CHECK(constants.constants[6].type_ref == 2);
        CHECK(constants.constants[6].i64_value == 2);
    }

    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& describe = module.functions[0];
    const rcif::Function& main_function = module.functions[1];
    CHECK(describe.local_count == 2); // parameter plus hidden switch temp
    CHECK(all_blocks_terminated(describe));
    CHECK(count_opcode(describe, rcif::Opcode::Eq) == 2);
    // The switch expression plus the two dispatch comparisons.
    CHECK(count_opcode(describe, rcif::Opcode::Local) == 3);
    CHECK(count_opcode(main_function, rcif::Opcode::Add) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) >= 2);
}

void test_nominal_scalar_field() {
    Lowered lowered = lower_source(
        "type UserID int\n"
        "struct Record { UserID id; }\n"
        "int main() {\n"
        "  Record r = { (UserID)5 };\n"
        "  r.id = (UserID)((int)r.id + 1);\n"
        "  return (int)r.id;\n"
        "}\n");
    if (!expect_lowered(lowered, "nominal scalar field")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 UserID, 3 Record, 4 Function, 5 Pointer(Record),
    // 6 Pointer(UserID).
    CHECK(types.size() == 6);
    const rcif::TypeRecord* user_id = named_type_record(
        types, strings, rcif::TypeKind::Nominal, "UserID");
    const rcif::TypeRecord* record = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Record");
    CHECK(user_id && user_id->type_id == 2 && user_id->base_type_id == 1);
    CHECK(record && record->type_id == 3);
    CHECK(record && field_items_are(record, strings, {"id"}, {2}));
    CHECK(types.find(5) && types.find(5)->kind == rcif::TypeKind::Pointer &&
          types.find(5)->base_type_id == 3);
    CHECK(types.find(6) && types.find(6)->kind == rcif::TypeKind::Pointer &&
          types.find(6)->base_type_id == 2);

    CHECK(constants.size() == 2);
    if (constants.size() == 2) {
        CHECK(constants.constants[0].type_ref == 1);
        CHECK(constants.constants[0].i64_value == 5);
        CHECK(constants.constants[1].type_ref == 1);
        CHECK(constants.constants[1].i64_value == 1);
    }
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) == 4);
    const rcif::Instruction* field_load = instruction_at(main_function, 0, 7);
    CHECK(field_load && field_load->opcode == op(rcif::Opcode::Load) &&
          field_load->type_ref == 2);
}

void test_nominal_scalar_derived_base() {
    Lowered lowered = lower_source(
        "type UserID int\n"
        "type AccountID UserID\n"
        "AccountID from_user(UserID u) { return (AccountID)u; }\n"
        "int to_int(AccountID a) { return (int)(UserID)a; }\n"
        "int main() { return to_int(from_user((UserID)3)); }\n");
    if (!expect_lowered(lowered, "nominal scalar derived base")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::TypeRecord* user_id = named_type_record(
        types, strings, rcif::TypeKind::Nominal, "UserID");
    const rcif::TypeRecord* account_id = named_type_record(
        types, strings, rcif::TypeKind::Nominal, "AccountID");
    CHECK(user_id && user_id->type_id == 2 && user_id->base_type_id == 1);
    CHECK(account_id && account_id->type_id == 3 && account_id->base_type_id == 2);
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 3);
    if (module.functions.size() == 3) {
        CHECK(count_opcode(module.functions[0], rcif::Opcode::Cast) == 1);
        CHECK(count_opcode(module.functions[1], rcif::Opcode::Cast) == 2);
        CHECK(count_opcode(module.functions[2], rcif::Opcode::Cast) == 1);
    }
}

void test_explicit_scalar_cast_expression() {
    {
        Lowered lowered = lower_source("int main() { return (int)1; }");
        if (!expect_lowered(lowered, "explicit scalar cast")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 1);
        if (module.functions.size() == 1) {
            CHECK(opcodes(module.functions[0]) ==
                  (std::vector<std::uint16_t>{op(rcif::Opcode::Const),
                                              op(rcif::Opcode::Cast),
                                              op(rcif::Opcode::Ret)}));
            const rcif::Instruction* cast = instruction_at(module.functions[0], 0, 1);
            CHECK(cast && cast->opcode == op(rcif::Opcode::Cast) &&
                  cast->type_ref == 1);
        }
    }
    {
        Lowered lowered = lower_source(
            "int f(int a = (int)1) { return a; } int main() { return f(); }");
        if (!expect_lowered(lowered, "explicit cast default argument")) return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() == 2) {
            // The default expression is lowered at the call site and emits CAST.
            CHECK(count_opcode(module.functions[1], rcif::Opcode::Cast) == 1);
        }
    }
}

void test_namespaced_enum() {
    Lowered lowered = lower_source(
        "namespace N { enum Color { Red, Green } }\n"
        "int main() {\n"
        "  N::Color c = N::Color::Green;\n"
        "  if (c == N::Color::Green) { return 1; }\n"
        "  return 0;\n"
        "}\n");
    if (!expect_lowered(lowered, "namespaced enum")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::TypeRecord* color = named_type_record(
        types, strings, rcif::TypeKind::Enum, "N::Color");
    CHECK(color != nullptr);
    if (color) {
        CHECK(color->base_type_id == 1);
        CHECK(enum_items_are(color, strings, {"Red", "Green"}, {0, 1}));
    }
    CHECK(strings.size() == 4);
    if (strings.size() == 4) {
        CHECK(strings.at(0) == "main");
        CHECK(strings.at(1) == "N::Color");
        CHECK(strings.at(2) == "Red");
        CHECK(strings.at(3) == "Green");
    }
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::ConstPool constants = lowered.parsed.constants();
        CHECK(constants.size() == 3);
        if (constants.size() == 3) {
            CHECK(constants.constants[0].type_ref == 2);
            CHECK(constants.constants[0].i64_value == 1);
            CHECK(constants.constants[1].type_ref == 1);
            CHECK(constants.constants[1].i64_value == 1);
            CHECK(constants.constants[2].type_ref == 1);
            CHECK(constants.constants[2].i64_value == 0);
        }
    }
}

void test_recursive_struct_zero_initialization() {
    Lowered lowered = lower_source(
        "enum E { A }\n"
        "type N int\n"
        "struct Leaf { E e; N n; int i; }\n"
        "struct Mid { Leaf a; Leaf b; }\n"
        "struct Top { Mid m; }\n"
        "int main() { Top t; return 0; }\n");
    if (!expect_lowered(lowered, "recursive struct zero initialization")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 E, 3 N, 4 Leaf, 5 Mid, 6 Top, 7 Function, then the six
    // pointer types needed by the field address chains.
    CHECK(types.size() == 13);
    const rcif::TypeRecord* leaf = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Leaf");
    const rcif::TypeRecord* mid = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Mid");
    const rcif::TypeRecord* top = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Top");
    CHECK(leaf && leaf->type_id == 4);
    CHECK(leaf && field_items_are(leaf, strings, {"e", "n", "i"}, {2, 3, 1}));
    CHECK(mid && mid->type_id == 5);
    CHECK(mid && field_items_are(mid, strings, {"a", "b"}, {4, 4}));
    CHECK(top && top->type_id == 6);
    CHECK(top && field_items_are(top, strings, {"m"}, {5}));

    // Enum zero, nominal zero, int zero, deduplicated across all six leaves.
    CHECK(constants.size() == 3);
    if (constants.size() == 3) {
        CHECK(constants.constants[0].type_ref == 2);
        CHECK(constants.constants[0].i64_value == 0);
        CHECK(constants.constants[1].type_ref == 3);
        CHECK(constants.constants[1].i64_value == 0);
        CHECK(constants.constants[2].type_ref == 1);
        CHECK(constants.constants[2].i64_value == 0);
    }
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 1);
    // Six zero constants for the six leaf fields plus the return 0 constant.
    CHECK(count_opcode(main_function, rcif::Opcode::Const) == 7);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrLocal) == 6);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrField) == 18);
    CHECK(count_opcode(main_function, rcif::Opcode::Store) == 6);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 0);
}

// ---------------------------------------------------------------------------
// Fixed 1D arrays
// ---------------------------------------------------------------------------

rc::Program manual_main_program(std::vector<rc::StmtPtr> body) {
    rc::Program program;
    auto function = std::make_shared<rc::FunctionDecl>();
    function->name = "main";
    function->return_type = rc::makeScalar(rc::TypeKind::Int);
    function->has_body = true;
    function->body = std::move(body);
    rc::TopDecl top;
    top.kind = rc::TopKind::Function;
    top.function = function;
    program.declarations.push_back(std::move(top));
    return program;
}

rc::StmtPtr manual_local_decl(rc::TypePtr type, const std::string& name,
                              rc::ExprPtr init = nullptr) {
    auto statement = std::make_shared<rc::Stmt>();
    statement->kind = rc::StmtKind::VarDecl;
    auto variable = std::make_shared<rc::VariableDecl>();
    variable->type = std::move(type);
    variable->name = name;
    variable->init = std::move(init);
    statement->var = variable;
    return statement;
}

rc::ExprPtr manual_int_literal(std::int64_t value, rc::TypePtr type) {
    auto literal = std::make_shared<rc::Expr>();
    literal->kind = rc::ExprKind::IntLiteral;
    literal->int_value = value;
    literal->type = std::move(type);
    return literal;
}

void test_local_array_initializers() {
    Lowered lowered = lower_source(
        "int main() {\n"
        "  int[3] a = {1, 2};\n"
        "  int[3] b;\n"
        "  int[3] c = null;\n"
        "  int[3] d = {};\n"
        "  return a[0] + a[1] + a[2] + b[0] + b[2] + c[1] + d[2];\n"
        "}\n");
    if (!expect_lowered(lowered, "local array initializers")) return;

    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeTable types = lowered.parsed.types();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::Function& main_function = module.functions[0];
        CHECK(main_function.local_count == 4);
        // a: zero 3 + set 2; b/c/d: zero 3 each; seven element reads.
        CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 21);
        CHECK(count_opcode(main_function, rcif::Opcode::Store) == 14);
        CHECK(count_opcode(main_function, rcif::Opcode::Load) == 7);
    }
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type != nullptr && int_type->kind == rcif::TypeKind::Int);
    const rcif::TypeRecord* array = array_type_record(types, 1, 3);
    CHECK(array != nullptr);
    if (array) {
        CHECK(array->kind == rcif::TypeKind::Array);
        CHECK(array->base_type_id == 1);
        CHECK(array->array_bounds.size() == 1);
        if (array->array_bounds.size() == 1) {
            CHECK(array->array_bounds[0] == 3);
        }
        CHECK(array->name_ref == 0);
        CHECK(array->flags == 0);
        CHECK(array->items.empty());
    }
}

void test_array_dynamic_index_read_write() {
    Lowered lowered = lower_source(
        "int main() {\n"
        "  int i = 1;\n"
        "  int[3] a = {10, 20, 30};\n"
        "  a[i] = a[0] + a[2];\n"
        "  return a[i];\n"
        "}\n");
    if (!expect_lowered(lowered, "array dynamic index read/write")) return;

    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::Function& main_function = module.functions[0];
        CHECK(main_function.local_count == 2);
        // Three zero stores + three initializer stores + one element store;
        // only the two RHS reads and the final read load a value, so the
        // assignment's address chain was emitted exactly once.
        CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 10);
        CHECK(count_opcode(main_function, rcif::Opcode::Store) == 8);
        CHECK(count_opcode(main_function, rcif::Opcode::Load) == 3);
    }
}

void test_nested_array_lvalue_paths() {
    Lowered lowered = lower_source(
        "struct P { int x; int y; }\n"
        "struct Box { P[2] ps; int[2] keys; }\n"
        "int main() {\n"
        "  int i = 1;\n"
        "  P[2] arr;\n"
        "  arr[i].y = 5;\n"
        "  Box b;\n"
        "  b.ps[i].x = 6;\n"
        "  b.keys[i] = 7;\n"
        "  return arr[i].y + b.ps[i].x + b.keys[i];\n"
        "}\n");
    if (!expect_lowered(lowered, "nested struct/array lvalue paths")) return;

    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::Function& main_function = module.functions[0];
        CHECK(main_function.local_count == 3);
        // arr zero (4 fields), Box zero (ps 4 fields + keys 2), three writes,
        // three reads, plus the scalar i initializer store.
        CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 16);
        CHECK(count_opcode(main_function, rcif::Opcode::Store) == 14);
        CHECK(count_opcode(main_function, rcif::Opcode::Load) == 3);
    }
}

void test_array_of_structs_nested_initializer() {
    Lowered lowered = lower_source(
        "struct Inner { int x; int y; }\n"
        "struct S { Inner in; int[2] arr; }\n"
        "int main() {\n"
        "  S[2] sa = { { {1, 2}, {3, 4} } };\n"
        "  return sa[0].in.x + sa[0].arr[1] + sa[1].in.y;\n"
        "}\n");
    if (!expect_lowered(lowered, "array of structs nested initializer")) return;

    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::Function& main_function = module.functions[0];
        CHECK(main_function.local_count == 1);
        // Zero all four scalar leaves of both S elements, then initialize the
        // provided element's nested struct and its array field.
        CHECK(count_opcode(main_function, rcif::Opcode::Store) == 14);
        CHECK(count_opcode(main_function, rcif::Opcode::Load) == 3);
        CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 26);
    }
}

void test_array_fields_in_struct() {
    Lowered lowered = lower_source(
        "struct S { int[3] a; int x; }\n"
        "int main() {\n"
        "  S s = { {1, 2}, 9 };\n"
        "  s.a[1] = 5;\n"
        "  s.x = s.a[0] + s.a[2];\n"
        "  return s.x;\n"
        "}\n");
    if (!expect_lowered(lowered, "array fields in struct")) return;

    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::Function& main_function = module.functions[0];
        CHECK(main_function.local_count == 1);
        CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 8);
        CHECK(count_opcode(main_function, rcif::Opcode::Store) == 8);
        // RHS reads (2), the non-index field assignment's expression-value
        // reload (1), and the return read (1).
        CHECK(count_opcode(main_function, rcif::Opcode::Load) == 4);
    }
}

void test_enum_and_nominal_scalar_arrays() {
    Lowered lowered = lower_source(
        "enum E { A, B }\n"
        "type N int\n"
        "int main() {\n"
        "  E[2] es = { E::A, E::B };\n"
        "  N[2] ns = { (N)1, (N)2 };\n"
        "  return (int)es[1] + (int)ns[0];\n"
        "}\n");
    if (!expect_lowered(lowered, "enum and nominal scalar arrays")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::TypeRecord* enum_type =
        named_type_record(types, strings, rcif::TypeKind::Enum, "E");
    const rcif::TypeRecord* nominal_type =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "N");
    CHECK(enum_type != nullptr);
    CHECK(nominal_type != nullptr);
    if (enum_type) {
        const rcif::TypeRecord* array =
            array_type_record(types, enum_type->type_id, 2);
        CHECK(array != nullptr);
        if (array) CHECK(array->base_type_id == enum_type->type_id);
    }
    if (nominal_type) {
        const rcif::TypeRecord* array =
            array_type_record(types, nominal_type->type_id, 2);
        CHECK(array != nullptr);
        if (array) CHECK(array->base_type_id == nominal_type->type_id);
    }
    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        CHECK(module.functions[0].local_count == 2);
    }
}

void test_global_zero_arrays() {
    Lowered lowered = lower_source(
        "int[2] ga;\n"
        "int[3] gb = null;\n"
        "int[2] gc = {0, 0};\n"
        "int[3] gd = {};\n"
        "int main() { return ga[0] + gb[2] + gc[1] + gd[0]; }\n");
    if (!expect_lowered(lowered, "global zero arrays")) return;

    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::TypeTable types = lowered.parsed.types();
    CHECK(globals.globals.size() == 4);
    const std::uint64_t expected_bounds[] = {2, 3, 2, 3};
    for (std::size_t i = 0; i < globals.globals.size() && i < 4; ++i) {
        CHECK(globals.globals[i].init_kind == rcif::GlobalInitKind::Zero);
        CHECK(globals.globals[i].init_ref == 0);
        const rcif::TypeRecord* type = types.find(globals.globals[i].type_id);
        CHECK(type != nullptr);
        if (type) {
            CHECK(type->kind == rcif::TypeKind::Array);
            CHECK(type->array_bounds.size() == 1);
            if (type->array_bounds.size() == 1) {
                CHECK(type->array_bounds[0] == expected_bounds[i]);
            }
        }
    }
    CHECK(array_type_record(types, 1, 2) != nullptr);
    CHECK(array_type_record(types, 1, 3) != nullptr);

    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        const rcif::Function& main_function = module.functions[0];
        // Global arrays emit no runtime initialization; only the four reads.
        CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 4);
        CHECK(count_opcode(main_function, rcif::Opcode::Load) == 4);
        CHECK(count_opcode(main_function, rcif::Opcode::Store) == 0);
    }
}

void test_array_type_table_and_addr_elem_shape() {
    Lowered lowered = lower_source("int main() { int[3] a; return a[1]; }");
    if (!expect_lowered(lowered, "array TypeTable and ADDR_ELEM shape")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* array = array_type_record(types, 1, 3);
    CHECK(array != nullptr);
    if (!array) return;
    CHECK(array->kind == rcif::TypeKind::Array);
    CHECK(array->base_type_id == 1);
    CHECK(array->array_bounds.size() == 1);
    if (array->array_bounds.size() == 1) {
        CHECK(array->array_bounds[0] == 3);
    }
    CHECK(array->name_ref == 0);
    CHECK(array->flags == 0);
    CHECK(array->items.empty());

    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 1);
    // 3 x (AddrLocal, Const index, AddrElem, Const zero, Store) for zeroing,
    // then AddrLocal, Const index, AddrElem, Load for the read, then Ret.
    CHECK(main_function.blocks.size() == 1);
    if (main_function.blocks.size() != 1) return;
    CHECK(main_function.blocks[0].instructions.size() == 20);
    const rcif::Instruction* addr_local =
        instruction_at(main_function, 0, 15);
    const rcif::Instruction* index_const =
        instruction_at(main_function, 0, 16);
    const rcif::Instruction* addr_elem = instruction_at(main_function, 0, 17);
    const rcif::Instruction* load = instruction_at(main_function, 0, 18);
    const rcif::Instruction* ret = instruction_at(main_function, 0, 19);
    CHECK(addr_local && addr_local->opcode == op(rcif::Opcode::AddrLocal));
    if (addr_local) {
        const rcif::TypeRecord* pointer = types.find(addr_local->type_ref);
        CHECK(pointer && pointer->kind == rcif::TypeKind::Pointer &&
              pointer->base_type_id == array->type_id);
    }
    CHECK(index_const && index_const->opcode == op(rcif::Opcode::Const));
    if (index_const) {
        CHECK(index_const->type_ref == 1);
        CHECK(index_const->operands.size() == 1);
        if (index_const->operands.size() == 1 &&
            index_const->operands[0].kind == rcif::OperandKind::ConstId) {
            const rcif::Constant* constant =
                constants.find(index_const->operands[0].value);
            CHECK(constant && constant->kind == rcif::ConstKind::I64 &&
                  constant->i64_value == 1);
        }
    }
    // ADDR_ELEM type_ref is Pointer(element type); the preceding operands are
    // [base_address, index] and no bounds-check instruction is inserted.
    CHECK(addr_elem && addr_elem->opcode == op(rcif::Opcode::AddrElem));
    if (addr_elem) {
        CHECK(addr_elem->type_ref != 0);
        const rcif::TypeRecord* pointer = types.find(addr_elem->type_ref);
        CHECK(pointer && pointer->kind == rcif::TypeKind::Pointer &&
              pointer->base_type_id == 1);
        CHECK(addr_elem->operands.empty());
    }
    CHECK(load && load->opcode == op(rcif::Opcode::Load) && load->type_ref == 1);
    CHECK(ret && ret->opcode == op(rcif::Opcode::Ret));
}

// ---------------------------------------------------------------------------
// Pointers
// ---------------------------------------------------------------------------

void test_pointer_local_and_global_zero() {
    Lowered lowered = lower_source(
        "int* gp;\n"
        "int* gn = nullptr;\n"
        "void* gv = nullptr;\n"
        "int main() {\n"
        "  int* p;\n"
        "  int* q = nullptr;\n"
        "  return 0;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer locals and globals zero")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::GlobalTable globals = lowered.parsed.globals();

    // 1 int, 2 Function(main), 3 Pointer(int), 4 void, 5 Pointer(void),
    // 6 Pointer(Pointer(int)).
    CHECK(types.size() == 6);
    CHECK(pointer_type_record(types, 1) != nullptr);
    CHECK(pointer_type_record(types, 3) != nullptr);
    const rcif::TypeRecord* void_type = types.find(4);
    CHECK(void_type && void_type->kind == rcif::TypeKind::Void);
    CHECK(pointer_type_record(types, 4) != nullptr);

    // The null pointer constant is a Constant::Null typed as the pointer.
    CHECK(constants.size() == 2);
    if (constants.size() == 2) {
        CHECK(constants.constants[0].kind == rcif::ConstKind::Null);
        CHECK(constants.constants[0].type_ref == 3);
        CHECK(constants.constants[1].kind == rcif::ConstKind::I64);
        CHECK(constants.constants[1].type_ref == 1);
        CHECK(constants.constants[1].i64_value == 0);
    }

    // Pointer globals are GlobalInitKind::Zero, with no runtime initializer.
    CHECK(globals.size() == 3);
    if (globals.size() == 3) {
        CHECK(globals.globals[0].type_id == 3);
        CHECK(globals.globals[1].type_id == 3);
        CHECK(globals.globals[2].type_id == 5);
        for (const rcif::Global& global : globals.globals) {
            CHECK(global.init_kind == rcif::GlobalInitKind::Zero);
            CHECK(global.init_ref == 0);
        }
    }

    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 2);
    CHECK(opcodes(main_function) ==
          (std::vector<std::uint16_t>{
              op(rcif::Opcode::Const), op(rcif::Opcode::AddrLocal),
              op(rcif::Opcode::Store), op(rcif::Opcode::Const),
              op(rcif::Opcode::AddrLocal), op(rcif::Opcode::Store),
              op(rcif::Opcode::Const), op(rcif::Opcode::Ret)}));
    const rcif::Instruction* null_constant = instruction_at(main_function, 0, 0);
    CHECK(null_constant && null_constant->type_ref == 3);
    if (null_constant && null_constant->operands.size() == 1 &&
        null_constant->operands[0].kind == rcif::OperandKind::ConstId) {
        const rcif::Constant* constant =
            constants.find(null_constant->operands[0].value);
        CHECK(constant && constant->kind == rcif::ConstKind::Null);
    }
    const rcif::Instruction* slot_address = instruction_at(main_function, 0, 1);
    CHECK(slot_address && slot_address->type_ref == 6);
    // The second pointer local reuses the same null pointer constant.
    const rcif::Instruction* second_null = instruction_at(main_function, 0, 3);
    CHECK(second_null && second_null->type_ref == 3);
}

void test_pointer_global_array_zero() {
    Lowered lowered = lower_source(
        "int*[2] ga = { nullptr, nullptr };\n"
        "int main() { return 0; }\n");
    if (!expect_lowered(lowered, "global array of pointers zero")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::GlobalTable globals = lowered.parsed.globals();

    // 1 int, 2 Function(main), 3 Pointer(int), 4 Array(Pointer(int), 2).
    CHECK(types.size() == 4);
    const rcif::TypeRecord* pointer = pointer_type_record(types, 1);
    CHECK(pointer != nullptr);
    if (!pointer) return;
    const rcif::TypeRecord* array = array_type_record(types, pointer->type_id, 2);
    CHECK(array != nullptr);
    CHECK(globals.size() == 1);
    if (globals.size() == 1) {
        CHECK(globals.globals[0].type_id == 4);
        CHECK(globals.globals[0].init_kind == rcif::GlobalInitKind::Zero);
        CHECK(globals.globals[0].init_ref == 0);
    }
    // No constant is emitted for the all-zero global array.
    CHECK(constants.size() == 1);
    if (constants.size() == 1) {
        CHECK(constants.constants[0].kind == rcif::ConstKind::I64);
        CHECK(constants.constants[0].i64_value == 0);
    }
}

void test_pointer_params_returns_and_defaults() {
    Lowered lowered = lower_source(
        "int* identity(int* p) { return p; }\n"
        "int* pick(int* p = nullptr) { return p; }\n"
        "int main() {\n"
        "  int x = 5;\n"
        "  int* p = &x;\n"
        "  int* q = identity(p);\n"
        "  if (pick() == nullptr) { return *q; }\n"
        "  return 0;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer params returns and defaults")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();

    // 1 int, 2 Pointer(int), 3 Function(identity), 4 Function(pick),
    // 5 Pointer(Pointer(int)), 6 Bool.
    CHECK(types.size() == 6);
    const rcif::TypeRecord* int_pointer = pointer_type_record(types, 1);
    CHECK(int_pointer != nullptr);
    CHECK(int_pointer && int_pointer->type_id == 2);
    CHECK(pointer_type_record(types, 2) != nullptr);
    CHECK(types.find(6) && types.find(6)->kind == rcif::TypeKind::Bool);

    CHECK(symbols.size() == 3);
    if (symbols.size() == 3) {
        CHECK(function_signature_is(types, symbols.symbols[0],
                                    {rcif::TypeKind::Pointer,
                                     rcif::TypeKind::Pointer}));
        CHECK(function_signature_is(types, symbols.symbols[1],
                                    {rcif::TypeKind::Pointer,
                                     rcif::TypeKind::Pointer}));
        CHECK(function_signature_is(types, symbols.symbols[2],
                                    {rcif::TypeKind::Int}));
    }

    // A nullptr default and a nullptr comparison both lower to a null pointer
    // constant typed as the pointer involved.
    CHECK(constants.size() == 3);
    CHECK(has_null_constant(constants, 2));

    CHECK(module.functions.size() == 3);
    if (module.functions.size() != 3) return;
    const rcif::Function& identity = module.functions[0];
    const rcif::Function& pick = module.functions[1];
    const rcif::Function& main_function = module.functions[2];

    // ARG/CALL/RET/LOCAL carry pointer type refs through the existing paths.
    for (const rcif::Function* function : {&identity, &pick}) {
        CHECK(function->local_count == 1);
        CHECK(opcodes(*function) ==
              (std::vector<std::uint16_t>{
                  op(rcif::Opcode::Arg), op(rcif::Opcode::AddrLocal),
                  op(rcif::Opcode::Store), op(rcif::Opcode::Local),
                  op(rcif::Opcode::Ret)}));
        const rcif::Instruction* arg = instruction_at(*function, 0, 0);
        CHECK(arg && arg->type_ref == 2);
        const rcif::Instruction* ret = instruction_at(*function, 0, 4);
        CHECK(ret && ret->type_ref == 2);
    }

    CHECK(main_function.local_count == 3);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) == 0);
    const rcif::Instruction* default_null = instruction_at(main_function, 0, 10);
    CHECK(default_null && default_null->opcode == op(rcif::Opcode::Const) &&
          default_null->type_ref == 2);
    const rcif::Instruction* call_pick = instruction_at(main_function, 0, 11);
    CHECK(call_pick && call_pick->opcode == op(rcif::Opcode::Call));
    const rcif::Instruction* compare_null = instruction_at(main_function, 0, 12);
    CHECK(compare_null && compare_null->opcode == op(rcif::Opcode::Const) &&
          compare_null->type_ref == 2);
    const rcif::Instruction* comparison = instruction_at(main_function, 0, 13);
    CHECK(comparison && comparison->opcode == op(rcif::Opcode::Eq) &&
          comparison->type_ref == 6);
}

void test_pointer_address_of_forms() {
    Lowered lowered = lower_source(
        "int g = 1;\n"
        "struct S { int x; int[2] arr; }\n"
        "int main() {\n"
        "  int x = 2;\n"
        "  int[2] a = { 3, 4 };\n"
        "  S s = { 5, { 6, 7 } };\n"
        "  int* p1 = &x;\n"
        "  int* p2 = &a[1];\n"
        "  int* p3 = &s.x;\n"
        "  int* p4 = &s.arr[0];\n"
        "  int* p5 = &*p1;\n"
        "  int* p6 = &g;\n"
        "  if (p5 != p1) { return 1; }\n"
        "  return *p2 + *p3 + *p4 + *p6;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer address-of forms")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Array(int,2), 3 S, 4 Function, 5 Pointer(int),
    // 6 Pointer(Array(int,2)), 7 Pointer(S), 8 Pointer(Pointer(int)),
    // 9 Bool.
    CHECK(types.size() == 9);
    const rcif::TypeRecord* array = array_type_record(types, 1, 2);
    CHECK(array != nullptr);
    const rcif::TypeRecord* int_pointer = pointer_type_record(types, 1);
    CHECK(int_pointer != nullptr);
    if (array) CHECK(pointer_type_record(types, array->type_id) != nullptr);
    const rcif::TypeRecord* struct_s = named_type_record(
        types, lowered.parsed.strings(), rcif::TypeKind::Struct, "S");
    CHECK(struct_s != nullptr);
    if (struct_s) {
        CHECK(pointer_type_record(types, struct_s->type_id) != nullptr);
    }
    if (int_pointer) {
        CHECK(pointer_type_record(types, int_pointer->type_id) != nullptr);
    }
    // No local pointer is zero-initialized here, so no null constant exists.
    for (const rcif::Constant& constant : constants.constants) {
        CHECK(constant.kind != rcif::ConstKind::Null);
    }

    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 9);
    // &*p1 is just p1: no additional LOAD/ADDR instruction is emitted for it.
    // The four LOADs are the four dereferences in the return expression, and
    // the seven LOCALs are p1 (in &*p1), the two comparison operands and the
    // four return dereference operands.
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 4);
    CHECK(count_opcode(main_function, rcif::Opcode::Local) == 7);
    // Only &g emits ADDR_GLOBAL.
    CHECK(count_opcode(main_function, rcif::Opcode::AddrGlobal) == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrField) == 7);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 10);
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) == 0);
}

void test_pointer_deref_member_and_index_paths() {
    Lowered lowered = lower_source(
        "struct Inner { int v; }\n"
        "struct Holder { int* p; int[2] arr; Inner in; }\n"
        "int main() {\n"
        "  int x = 1;\n"
        "  int* px = &x;\n"
        "  Inner in = { 2 };\n"
        "  Holder h = { px, { 3, 4 }, { 5 } };\n"
        "  Holder* ph = &h;\n"
        "  *px = 10;\n"
        "  ph->p = px;\n"
        "  ph->arr[1] = 20;\n"
        "  ph->in.v = 30;\n"
        "  (*ph).in.v = 40;\n"
        "  (*ph).arr[0] = 50;\n"
        "  ph[0].in.v = 60;\n"
        "  int a = *px;\n"
        "  int b = *ph->p;\n"
        "  int c = ph->arr[1];\n"
        "  int d = (*ph).in.v;\n"
        "  int e = ph[0].arr[0];\n"
        "  return a + b + c + d + e;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer deref member and index paths")) return;

    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 10);
    // Address chains use ADDR_FIELD/ADDR_ELEM and LOAD/STORE for every pointee
    // read and write; no bounds check instruction is emitted.
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 6);
    CHECK(count_opcode(main_function, rcif::Opcode::Store) == 22);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrField) == 22);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 10);
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) == 0);
}

void test_pointer_comparison_and_casts() {
    Lowered lowered = lower_source(
        "int main() {\n"
        "  int x = 1;\n"
        "  int* p = &x;\n"
        "  const int* c = p;\n"
        "  void* v = p;\n"
        "  int* q = (int*)v;\n"
        "  int* r = (int*)c;\n"
        "  if (p == nullptr) { return 1; }\n"
        "  if (nullptr != q) { return 2; }\n"
        "  if (c != p) { return 3; }\n"
        "  if (v == p) { return 4; }\n"
        "  if (r != p) { return 5; }\n"
        "  return 0;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer comparison and casts")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Function, 3 Pointer(int), 4 Pointer(Pointer(int)),
    // 5 const int, 6 Pointer(const int), 7 Pointer(Pointer(const int)),
    // 8 void, 9 Pointer(void), 10 Pointer(Pointer(void)), 11 Bool.
    CHECK(types.size() == 11);
    const rcif::TypeRecord* const_int = types.find(5);
    CHECK(const_int && const_int->kind == rcif::TypeKind::Int &&
          (const_int->flags & rcif::kTypeFlagConst) != 0);
    const rcif::TypeRecord* const_pointer = pointer_type_record(types, 5);
    CHECK(const_pointer != nullptr);
    const rcif::TypeRecord* void_type = types.find(8);
    CHECK(void_type && void_type->kind == rcif::TypeKind::Void);
    CHECK(pointer_type_record(types, 8) != nullptr);
    CHECK(pointer_type_record(types, 1) != nullptr);
    CHECK(pointer_type_record(types, 3) != nullptr);
    CHECK(has_null_constant(constants, 3));

    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 6);
    // Implicit T* -> const T* / T* -> void* and explicit pointer casts all
    // emit a no-op 8-byte CAST to the target pointer type record.
    std::vector<std::uint64_t> cast_targets;
    for (const rcif::Block& block : main_function.blocks) {
        for (const rcif::Instruction& instruction : block.instructions) {
            if (instruction.opcode == op(rcif::Opcode::Cast)) {
                cast_targets.push_back(instruction.type_ref);
            }
        }
    }
    CHECK(cast_targets ==
          (std::vector<std::uint64_t>{6, 9, 3, 3}));
    CHECK(count_opcode(main_function, rcif::Opcode::Eq) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Ne) == 3);
}

void test_pointer_struct_void_and_indirect_params() {
    Lowered lowered = lower_source(
        "struct S { int x; }\n"
        "void* idv(void* p) { return p; }\n"
        "S* ids(S* p) { return p; }\n"
        "int** idpp(int** p) { return p; }\n"
        "int main() {\n"
        "  int x = 1;\n"
        "  int* p = &x;\n"
        "  void* v = idv(p);\n"
        "  int* q = (int*)v;\n"
        "  S s = { 2 };\n"
        "  S* sp = ids(&s);\n"
        "  int** pp = &p;\n"
        "  int** qq = idpp(pp);\n"
        "  if (qq == nullptr) { return 0; }\n"
        "  return *q + sp->x;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer struct void and indirect params"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();

    // 1 int, 2 S, 3 void, 4 Pointer(void), 5 Pointer(S), 6 Pointer(int),
    // 7 Pointer(Pointer(int)), 8 Function(idv), 9 Function(ids),
    // 10 Function(idpp), 11 Function(main), 12 Pointer(Pointer(void)),
    // 13 Pointer(Pointer(S)), 14 Pointer(Pointer(Pointer(int))), 15 Bool.
    CHECK(types.size() == 15);
    const rcif::TypeRecord* struct_s =
        named_type_record(types, strings, rcif::TypeKind::Struct, "S");
    CHECK(struct_s != nullptr);
    const rcif::TypeRecord* void_type = types.find(3);
    CHECK(void_type && void_type->kind == rcif::TypeKind::Void);
    CHECK(pointer_type_record(types, 3) != nullptr);
    if (struct_s) {
        CHECK(pointer_type_record(types, struct_s->type_id) != nullptr);
    }
    const rcif::TypeRecord* int_pointer = pointer_type_record(types, 1);
    CHECK(int_pointer != nullptr);
    if (int_pointer) {
        CHECK(pointer_type_record(types, int_pointer->type_id) != nullptr);
    }

    CHECK(symbols.size() == 4);
    if (symbols.size() == 4) {
        CHECK(function_signature_is(types, symbols.symbols[0],
                                    {rcif::TypeKind::Pointer,
                                     rcif::TypeKind::Pointer}));
        CHECK(function_signature_is(types, symbols.symbols[1],
                                    {rcif::TypeKind::Pointer,
                                     rcif::TypeKind::Pointer}));
        CHECK(function_signature_is(types, symbols.symbols[2],
                                    {rcif::TypeKind::Pointer,
                                     rcif::TypeKind::Pointer}));
        CHECK(function_signature_is(types, symbols.symbols[3],
                                    {rcif::TypeKind::Int}));
    }

    CHECK(module.functions.size() == 4);
    if (module.functions.size() != 4) return;
    for (const rcif::Function* function :
         {&module.functions[0], &module.functions[1], &module.functions[2]}) {
        CHECK(function->local_count == 1);
        CHECK(opcodes(*function) ==
              (std::vector<std::uint16_t>{
                  op(rcif::Opcode::Arg), op(rcif::Opcode::AddrLocal),
                  op(rcif::Opcode::Store), op(rcif::Opcode::Local),
                  op(rcif::Opcode::Ret)}));
        const rcif::Instruction* arg = instruction_at(*function, 0, 0);
        const rcif::Instruction* ret = instruction_at(*function, 0, 4);
        CHECK(arg && ret && arg->type_ref == ret->type_ref);
    }
    const rcif::Function& main_function = module.functions[3];
    CHECK(main_function.local_count == 8);
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Eq) == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::Ne) == 0);
    const rcif::Instruction* idv_arg = instruction_at(module.functions[0], 0, 0);
    CHECK(idv_arg && idv_arg->type_ref == 4);
    const rcif::Instruction* ids_arg = instruction_at(module.functions[1], 0, 0);
    CHECK(ids_arg && ids_arg->type_ref == 5);
    const rcif::Instruction* idpp_arg =
        instruction_at(module.functions[2], 0, 0);
    CHECK(idpp_arg && idpp_arg->type_ref == 7);
}

void test_pointer_struct_fields_and_arrays() {
    Lowered lowered = lower_source(
        "struct Holder { int* p; int*[2] arr; }\n"
        "int main() {\n"
        "  int x = 1;\n"
        "  int y = 2;\n"
        "  Holder h;\n"
        "  Holder h2 = { &x, { &y, nullptr } };\n"
        "  h.p = &x;\n"
        "  h.arr[0] = &y;\n"
        "  h.arr[1] = nullptr;\n"
        "  int*[3] a;\n"
        "  a[0] = &x;\n"
        "  a[1] = &y;\n"
        "  a[2] = nullptr;\n"
        "  int* q = a[1];\n"
        "  return *h.p + *h.arr[0] + *h2.p + *q;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer struct fields and arrays")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Pointer(int), 3 Array(Pointer(int), 2), 4 Holder,
    // 5 Function, 6 Pointer(Holder), 7 Pointer(Pointer(int)),
    // 8 Pointer(Array(Pointer(int), 2)), 9 Array(Pointer(int), 3),
    // 10 Pointer(Array(Pointer(int), 3)).
    CHECK(types.size() == 10);
    const rcif::TypeRecord* int_pointer = pointer_type_record(types, 1);
    CHECK(int_pointer != nullptr);
    if (!int_pointer) return;
    const rcif::TypeRecord* pointer_array =
        array_type_record(types, int_pointer->type_id, 2);
    CHECK(pointer_array != nullptr);
    const rcif::TypeRecord* holder =
        named_type_record(types, strings, rcif::TypeKind::Struct, "Holder");
    CHECK(holder != nullptr);
    if (holder && pointer_array) {
        CHECK(field_items_are(holder, strings, {"p", "arr"},
                              {int_pointer->type_id, pointer_array->type_id}));
    }
    CHECK(array_type_record(types, int_pointer->type_id, 3) != nullptr);

    // Null pointer constants are deduplicated across pointer fields/elements.
    std::size_t null_constants = 0;
    for (const rcif::Constant& constant : constants.constants) {
        if (constant.kind == rcif::ConstKind::Null) ++null_constants;
        if (constant.kind == rcif::ConstKind::Null) {
            CHECK(constant.type_ref == int_pointer->type_id);
        }
    }
    CHECK(null_constants == 1);

    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 6);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 9);
    CHECK(count_opcode(main_function, rcif::Opcode::Store) == 20);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrField) == 15);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 16);
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) == 0);
}

void test_pointer_struct_global_zero() {
    Lowered lowered = lower_source(
        "struct G { int* p; int*[2] arr; }\n"
        "G g;\n"
        "int main() {\n"
        "  if (g.p != nullptr) { return 1; }\n"
        "  if (g.arr[0] != nullptr) { return 2; }\n"
        "  return 0;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer struct global zero")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Pointer(int), 3 Array(Pointer(int), 2), 4 G, 5 Function,
    // 6 Pointer(G), 7 Pointer(Pointer(int)), 8 Bool,
    // 9 Pointer(Array(Pointer(int), 2)).
    CHECK(types.size() == 9);
    const rcif::TypeRecord* int_pointer = pointer_type_record(types, 1);
    CHECK(int_pointer != nullptr);
    if (!int_pointer) return;
    const rcif::TypeRecord* pointer_array =
        array_type_record(types, int_pointer->type_id, 2);
    CHECK(pointer_array != nullptr);
    const rcif::TypeRecord* g =
        named_type_record(types, strings, rcif::TypeKind::Struct, "G");
    CHECK(g != nullptr);
    if (g && pointer_array) {
        CHECK(field_items_are(g, strings, {"p", "arr"},
                              {int_pointer->type_id, pointer_array->type_id}));
    }

    // A struct global with pointer fields stays GlobalInitKind::Zero; no
    // runtime initialization or global null constant is emitted.
    CHECK(globals.size() == 1);
    if (globals.size() == 1) {
        CHECK(g && globals.globals[0].type_id == g->type_id);
        CHECK(globals.globals[0].init_kind == rcif::GlobalInitKind::Zero);
        CHECK(globals.globals[0].init_ref == 0);
    }
    // The only null constant is the nullptr in the comparisons.
    CHECK(has_null_constant(constants, int_pointer->type_id));
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        CHECK(count_opcode(module.functions[0], rcif::Opcode::Cast) == 0);
    }
}

void test_pointer_to_pointer_array_struct_and_void() {
    Lowered lowered = lower_source(
        "struct Inner { int v; }\n"
        "struct Outer { Inner in; }\n"
        "int main() {\n"
        "  int x = 3;\n"
        "  int* p = &x;\n"
        "  int** pp = &p;\n"
        "  **pp = 4;\n"
        "  int* q = *pp;\n"
        "  int[2] a = { 5, 6 };\n"
        "  int[2]* ap = &a;\n"
        "  (*ap)[1] = 7;\n"
        "  Outer o = { { 8 } };\n"
        "  Outer* op = &o;\n"
        "  op->in.v = 9;\n"
        "  void* v = p;\n"
        "  if (v != p) { return 1; }\n"
        "  return *q + (*ap)[1] + op->in.v;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer to pointer array struct and void"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Inner, 3 Outer, 4 Function, 5 Pointer(int),
    // 6 Pointer(Pointer(int)), 7 Pointer(Pointer(Pointer(int))),
    // 8 Array(int,2), 9 Pointer(Array(int,2)),
    // 10 Pointer(Pointer(Array(int,2))), 11 Pointer(Outer),
    // 12 Pointer(Inner), 13 Pointer(Pointer(Outer)), 14 void,
    // 15 Pointer(void), 16 Pointer(Pointer(void)), 17 Bool.
    CHECK(types.size() == 17);
    const rcif::TypeRecord* inner = named_type_record(
        types, lowered.parsed.strings(), rcif::TypeKind::Struct, "Inner");
    const rcif::TypeRecord* outer = named_type_record(
        types, lowered.parsed.strings(), rcif::TypeKind::Struct, "Outer");
    CHECK(inner != nullptr);
    CHECK(outer != nullptr);
    const rcif::TypeRecord* int_pointer = pointer_type_record(types, 1);
    CHECK(int_pointer != nullptr);
    if (int_pointer) {
        CHECK(pointer_type_record(types, int_pointer->type_id) != nullptr);
    }
    const rcif::TypeRecord* array = array_type_record(types, 1, 2);
    CHECK(array != nullptr);
    if (array) {
        const rcif::TypeRecord* array_pointer =
            pointer_type_record(types, array->type_id);
        CHECK(array_pointer != nullptr);
        if (array_pointer) {
            CHECK(pointer_type_record(types, array_pointer->type_id) !=
                  nullptr);
        }
    }
    if (inner) CHECK(pointer_type_record(types, inner->type_id) != nullptr);
    if (outer) CHECK(pointer_type_record(types, outer->type_id) != nullptr);
    const rcif::TypeRecord* void_type = types.find(14);
    CHECK(void_type && void_type->kind == rcif::TypeKind::Void);
    CHECK(pointer_type_record(types, 14) != nullptr);

    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 9);
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::Ne) == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 5);
    CHECK(count_opcode(main_function, rcif::Opcode::Store) == 15);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 6);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrField) == 6);
}

void test_self_referential_struct_pointer() {
    Lowered lowered = lower_source(
        "struct Node { int v; Node* next; }\n"
        "int main() {\n"
        "  Node n;\n"
        "  n.v = 1;\n"
        "  n.next = nullptr;\n"
        "  Node* p = &n;\n"
        "  return p->v;\n"
        "}\n");
    if (!expect_lowered(lowered, "self referential struct pointer")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 Node, 3 Pointer(Node), 4 Function, 5 Pointer(int),
    // 6 Pointer(Pointer(Node)).
    CHECK(types.size() == 6);
    const rcif::TypeRecord* node =
        named_type_record(types, strings, rcif::TypeKind::Struct, "Node");
    CHECK(node != nullptr);
    if (node) {
        CHECK(node->type_id == 2);
        const rcif::TypeRecord* self_pointer =
            pointer_type_record(types, node->type_id);
        CHECK(self_pointer != nullptr);
        if (self_pointer) {
            CHECK(field_items_are(node, strings, {"v", "next"},
                                  {1, self_pointer->type_id}));
            CHECK(self_pointer->type_id == 3);
            CHECK(self_pointer->base_type_id == node->type_id);
        }
    }
    CHECK(has_null_constant(constants, 3));

    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 3);
    CHECK(count_opcode(main_function, rcif::Opcode::Store) == 5);
}

void test_pointer_with_by_value_struct_recursion() {
    Lowered lowered = lower_source(
        "struct B;\n"
        "struct A { B* b; }\n"
        "struct B { A a; }\n"
        "int main() {\n"
        "  A a;\n"
        "  B b;\n"
        "  b.a = a;\n"
        "  return 0;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer with by-value struct recursion"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::TypeRecord* a =
        named_type_record(types, strings, rcif::TypeKind::Struct, "A");
    const rcif::TypeRecord* b =
        named_type_record(types, strings, rcif::TypeKind::Struct, "B");
    CHECK(a != nullptr);
    CHECK(b != nullptr);
    if (a && b) {
        // A contains B* by value (8-byte pointer) and B contains A by value;
        // the pointer breaks the size cycle.
        CHECK(a->items.size() == 1);
        CHECK(b->items.size() == 1);
        const rcif::TypeRecord* b_pointer =
            pointer_type_record(types, b->type_id);
        CHECK(b_pointer != nullptr);
        if (a->items.size() == 1 && b_pointer) {
            CHECK(a->items[0].type_id == b_pointer->type_id);
        }
        if (b->items.size() == 1) {
            CHECK(b->items[0].type_id == a->type_id);
        }
    }
}

void test_pointer_to_array_params_and_indexing() {
    Lowered lowered = lower_source(
        "int[3]* f(int[3]* p) { return p; }\n"
        "int main() {\n"
        "  int[3] a = {1,2,3};\n"
        "  int[3]* p = &a;\n"
        "  (*p)[1] = 9;\n"
        "  int[3]* q = f(p);\n"
        "  return (*q)[1];\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer to array params and indexing"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();

    // 1 int, 2 Array(int,3), 3 Pointer(Array(int,3)), 4 Function(f),
    // 5 Function(main), 6 Pointer(Pointer(Array(int,3))),
    // 7 Pointer(int).
    CHECK(types.size() == 7);
    const rcif::TypeRecord* array = array_type_record(types, 1, 3);
    CHECK(array != nullptr);
    if (!array) return;
    const rcif::TypeRecord* array_pointer =
        pointer_type_record(types, array->type_id);
    CHECK(array_pointer != nullptr);
    if (!array_pointer) return;
    CHECK(pointer_type_record(types, 1) != nullptr);
    const rcif::TypeRecord* function_type = types.find(4);
    CHECK(function_type && function_type->kind == rcif::TypeKind::Function);
    if (function_type && array_pointer) {
        CHECK(function_type->items.size() == 2);
        if (function_type->items.size() == 2) {
            CHECK(function_type->items[0].role == rcif::TypeItemRole::Return);
            CHECK(function_type->items[1].role == rcif::TypeItemRole::Parameter);
            CHECK(function_type->items[0].type_id == array_pointer->type_id);
            CHECK(function_type->items[1].type_id == array_pointer->type_id);
        }
    }
    CHECK(symbols.size() == 2);
    if (symbols.size() == 2) {
        CHECK(function_signature_is(types, symbols.symbols[0],
                                    {rcif::TypeKind::Pointer,
                                     rcif::TypeKind::Pointer}));
        CHECK(function_signature_is(types, symbols.symbols[1],
                                    {rcif::TypeKind::Int}));
    }

    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& f = module.functions[0];
    const rcif::Function& main_function = module.functions[1];
    CHECK(f.local_count == 1);
    CHECK(opcodes(f) == (std::vector<std::uint16_t>{
                            op(rcif::Opcode::Arg),
                            op(rcif::Opcode::AddrLocal),
                            op(rcif::Opcode::Store),
                            op(rcif::Opcode::Local),
                            op(rcif::Opcode::Ret)}));
    const rcif::Instruction* arg = instruction_at(f, 0, 0);
    CHECK(arg && arg->type_ref == array_pointer->type_id);
    const rcif::Instruction* ret = instruction_at(f, 0, 4);
    CHECK(ret && ret->type_ref == array_pointer->type_id);
    CHECK(main_function.local_count == 3);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::Store) == 9);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 8);
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) == 0);
}

void test_pointer_to_enum_and_nominal_scalar() {
    Lowered lowered = lower_source(
        "enum E { A, B }\n"
        "type U int\n"
        "int main() {\n"
        "  E e = E::A;\n"
        "  E* pe = &e;\n"
        "  *pe = E::B;\n"
        "  U u = (U)3;\n"
        "  U* pu = &u;\n"
        "  *pu = (U)4;\n"
        "  return (int)*pe + (int)*pu;\n"
        "}\n");
    if (!expect_lowered(lowered, "pointer to enum and nominal scalar")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::IrModule module = lowered.parsed.ir();

    // 1 int, 2 E, 3 U, 4 Function, 5 Pointer(E), 6 Pointer(Pointer(E)),
    // 7 Pointer(U), 8 Pointer(Pointer(U)).
    CHECK(types.size() == 8);
    const rcif::TypeRecord* enum_e =
        named_type_record(types, strings, rcif::TypeKind::Enum, "E");
    const rcif::TypeRecord* nominal_u =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "U");
    CHECK(enum_e != nullptr);
    CHECK(nominal_u != nullptr);
    if (enum_e) {
        CHECK(pointer_type_record(types, enum_e->type_id) != nullptr);
    }
    if (nominal_u) {
        CHECK(pointer_type_record(types, nominal_u->type_id) != nullptr);
    }
    CHECK(module.functions.size() == 1);
    if (module.functions.size() == 1) {
        CHECK(module.functions[0].local_count == 4);
        CHECK(count_opcode(module.functions[0], rcif::Opcode::Store) == 6);
    }
}

void test_pointer_global_runtime_initialization() {
    {
        Lowered lowered = lower_source(
            "int g;\nint* gp = &g;\nint main() { return 0; }\n");
        if (expect_lowered(lowered, "pointer global initialized with address of global")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(globals.globals.size() == 2);
            if (globals.globals.size() == 2) {
                CHECK(globals.globals[0].init_kind ==
                      rcif::GlobalInitKind::Zero);
                CHECK(globals.globals[1].init_kind ==
                      rcif::GlobalInitKind::Function);
                CHECK(globals.globals[1].init_ref == 2);
            }
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                CHECK(module.functions[1].func_id == 2);
                CHECK(module.functions[1].symbol_id == 0);
                CHECK(module.functions[1].local_count == 0);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int[2] ga;\nint* gp = &ga[1];\nint main() { return 0; }\n");
        if (expect_lowered(lowered, "pointer global initialized with address of element")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            CHECK(globals.globals.size() == 2);
            if (globals.globals.size() == 2) {
                CHECK(globals.globals[1].init_kind ==
                      rcif::GlobalInitKind::Function);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int g;\nvoid* gp = &g;\nint main() { return 0; }\n");
        if (expect_lowered(lowered, "void pointer global initialized with address of global")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            CHECK(globals.globals.size() == 2);
            if (globals.globals.size() == 2) {
                CHECK(globals.globals[1].init_kind ==
                      rcif::GlobalInitKind::Function);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int g;\nint*[2] ga = { &g, nullptr };\nint main() { return 0; }\n");
        if (expect_lowered(lowered, "array global of pointers with a nonzero element")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            CHECK(globals.globals.size() == 2);
            if (globals.globals.size() == 2) {
                CHECK(globals.globals[1].init_kind ==
                      rcif::GlobalInitKind::Function);
                CHECK(globals.globals[1].init_ref == 2);
            }
        }
    }
}

void test_reference_local_bind_read_write_address() {
    Lowered lowered = lower_source(
        "int main() {\n"
        "  int x = 1;\n"
        "  int& r = x;\n"
        "  r = 5;\n"
        "  int y = r;\n"
        "  int* p = &r;\n"
        "  return y + *p;\n"
        "}\n");
    if (!expect_lowered(lowered, "reference local bind/read/write/&r")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::ConstPool constants = lowered.parsed.constants();
    // No Reference record is needed for a reference local: its slot is an
    // internal Pointer(target) binding, and its target value is loaded.
    CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 0);
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 0);
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* int_pointer =
        pointer_type_record(types, int_type->type_id);
    const rcif::TypeRecord* pointer_pointer =
        pointer_type_record(types, int_pointer ? int_pointer->type_id : 0);
    CHECK(int_pointer != nullptr);
    CHECK(pointer_pointer != nullptr);
    if (!int_pointer || !pointer_pointer) return;

    // Reference binding never zero-initializes: only the two authored integer
    // constants (1 and 5) exist.
    CHECK(constants.constants.size() == 2);
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 4);
    // r = 5 reload (1), int y = r (1), *p (1).
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 3);
    CHECK(main_function.blocks.size() == 1);
    if (main_function.blocks.size() != 1) return;
    const rcif::Block& block = main_function.blocks[0];
    CHECK(block.instructions.size() == 24);
    if (block.instructions.size() != 24) return;

    // 0..2: int x = 1;
    CHECK(block.instructions[0].opcode == op(rcif::Opcode::Const));
    CHECK(block.instructions[1].opcode == op(rcif::Opcode::AddrLocal));
    CHECK(block.instructions[1].type_ref == int_pointer->type_id);
    CHECK(block.instructions[2].opcode == op(rcif::Opcode::Store));
    // 3..5: int& r = x;  (x's address stored into r's binding slot)
    CHECK(block.instructions[3].opcode == op(rcif::Opcode::AddrLocal));
    CHECK(block.instructions[3].type_ref == int_pointer->type_id);
    CHECK(block.instructions[3].operands.size() == 1 &&
          block.instructions[3].operands[0].value == 0);
    CHECK(block.instructions[4].opcode == op(rcif::Opcode::AddrLocal));
    CHECK(block.instructions[4].type_ref == pointer_pointer->type_id);
    CHECK(block.instructions[4].operands.size() == 1 &&
          block.instructions[4].operands[0].value == 1);
    CHECK(block.instructions[5].opcode == op(rcif::Opcode::Store));
    // 6..8: r = 5;  (stored through the reference's target address)
    CHECK(block.instructions[6].opcode == op(rcif::Opcode::Const));
    CHECK(block.instructions[7].opcode == op(rcif::Opcode::Local));
    CHECK(block.instructions[7].type_ref == int_pointer->type_id);
    CHECK(block.instructions[7].operands.size() == 1 &&
          block.instructions[7].operands[0].value == 1);
    CHECK(block.instructions[8].opcode == op(rcif::Opcode::Store));
    // 9..11: reload the assignment expression value through the address.
    CHECK(block.instructions[9].opcode == op(rcif::Opcode::Local));
    CHECK(block.instructions[9].type_ref == int_pointer->type_id);
    CHECK(block.instructions[10].opcode == op(rcif::Opcode::Load));
    CHECK(block.instructions[10].type_ref == int_type->type_id);
    CHECK(block.instructions[11].opcode == op(rcif::Opcode::Pop));
    // 12..15: int y = r;  (read the target value)
    CHECK(block.instructions[12].opcode == op(rcif::Opcode::Local));
    CHECK(block.instructions[12].type_ref == int_pointer->type_id);
    CHECK(block.instructions[13].opcode == op(rcif::Opcode::Load));
    CHECK(block.instructions[13].type_ref == int_type->type_id);
    CHECK(block.instructions[14].opcode == op(rcif::Opcode::AddrLocal));
    CHECK(block.instructions[15].opcode == op(rcif::Opcode::Store));
    // 16..18: int* p = &r;  (&r is the stored target address, no LOAD)
    CHECK(block.instructions[16].opcode == op(rcif::Opcode::Local));
    CHECK(block.instructions[16].type_ref == int_pointer->type_id);
    CHECK(block.instructions[17].opcode == op(rcif::Opcode::AddrLocal));
    CHECK(block.instructions[17].operands.size() == 1 &&
          block.instructions[17].operands[0].value == 3);
    CHECK(block.instructions[18].opcode == op(rcif::Opcode::Store));
    // 19..23: return y + *p;
    CHECK(block.instructions[19].opcode == op(rcif::Opcode::Local));
    CHECK(block.instructions[20].opcode == op(rcif::Opcode::Local));
    CHECK(block.instructions[20].type_ref == int_pointer->type_id);
    CHECK(block.instructions[21].opcode == op(rcif::Opcode::Load));
    CHECK(block.instructions[21].type_ref == int_type->type_id);
    CHECK(block.instructions[22].opcode == op(rcif::Opcode::Add));
    CHECK(block.instructions[23].opcode == op(rcif::Opcode::Ret));
}

void test_reference_parameter_mutation_and_calls() {
    Lowered lowered = lower_source(
        "int bump(int& x) { x = x + 1; return x; }\n"
        "int main() { int a = 4; int b = bump(a); return b; }\n");
    if (!expect_lowered(lowered, "reference parameter mutation and calls"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* reference =
        reference_type_record(types, int_type->type_id);
    const rcif::TypeRecord* int_pointer =
        pointer_type_record(types, int_type->type_id);
    const rcif::TypeRecord* pointer_pointer =
        pointer_type_record(types, int_pointer ? int_pointer->type_id : 0);
    CHECK(reference != nullptr);
    CHECK(int_pointer != nullptr);
    CHECK(pointer_pointer != nullptr);
    if (!reference || !int_pointer || !pointer_pointer) return;
    CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 1);
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 0);

    CHECK(symbols.size() == 2);
    if (symbols.size() != 2) return;
    const rcif::TypeRecord* bump_type = types.find(symbols.symbols[0].signature_ref);
    CHECK(bump_type && bump_type->kind == rcif::TypeKind::Function);
    if (bump_type) {
        CHECK(bump_type->items.size() == 2);
        if (bump_type->items.size() == 2) {
            CHECK(bump_type->items[0].role == rcif::TypeItemRole::Return);
            CHECK(bump_type->items[0].type_id == int_type->type_id);
            CHECK(bump_type->items[1].role == rcif::TypeItemRole::Parameter);
            CHECK(bump_type->items[1].type_id == reference->type_id);
        }
    }
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& bump = module.functions[0];
    const rcif::Function& main_function = module.functions[1];
    CHECK(bump.local_count == 1);
    CHECK(count_opcode(bump, rcif::Opcode::Load) == 3);
    CHECK(count_opcode(bump, rcif::Opcode::Store) == 2);
    CHECK(bump.blocks.size() == 1);
    if (bump.blocks.size() == 1) {
        const rcif::Block& block = bump.blocks[0];
        CHECK(block.instructions.size() == 15);
        if (block.instructions.size() == 15) {
            // The incoming reference argument is an address stored into the
            // binding slot; ARG is typed as the Reference parameter type.
            CHECK(block.instructions[0].opcode == op(rcif::Opcode::Arg));
            CHECK(block.instructions[0].type_ref == reference->type_id);
            CHECK(block.instructions[1].opcode == op(rcif::Opcode::AddrLocal));
            CHECK(block.instructions[1].type_ref == pointer_pointer->type_id);
            CHECK(block.instructions[2].opcode == op(rcif::Opcode::Store));
            // x = x + 1 writes through the reference address.
            CHECK(block.instructions[3].opcode == op(rcif::Opcode::Local));
            CHECK(block.instructions[3].type_ref == int_pointer->type_id);
            CHECK(block.instructions[7].opcode == op(rcif::Opcode::Local));
            CHECK(block.instructions[8].opcode == op(rcif::Opcode::Store));
            // return x reads the target value through the address.
            CHECK(block.instructions[12].opcode == op(rcif::Opcode::Local));
            CHECK(block.instructions[13].opcode == op(rcif::Opcode::Load));
            CHECK(block.instructions[13].type_ref == int_type->type_id);
            CHECK(block.instructions[14].opcode == op(rcif::Opcode::Ret));
            CHECK(block.instructions[14].type_ref == int_type->type_id);
        }
    }
    CHECK(main_function.local_count == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 0);
    CHECK(main_function.blocks.size() == 1);
    if (main_function.blocks.size() == 1) {
        const rcif::Block& block = main_function.blocks[0];
        CHECK(block.instructions.size() == 9);
        if (block.instructions.size() == 9) {
            CHECK(block.instructions[3].opcode == op(rcif::Opcode::AddrLocal));
            CHECK(block.instructions[3].type_ref == int_pointer->type_id);
            CHECK(block.instructions[3].operands.size() == 1 &&
                  block.instructions[3].operands[0].value == 0);
            CHECK(block.instructions[4].opcode == op(rcif::Opcode::Call));
            CHECK(block.instructions[4].type_ref == int_type->type_id);
        }
    }
}

void test_reference_return_and_lvalue_call_forms() {
    Lowered lowered = lower_source(
        "int& get(int& x) { return x; }\n"
        "int main() {\n"
        "  int a = 3;\n"
        "  get(a) = 10;\n"
        "  int b = get(a);\n"
        "  return b;\n"
        "}\n");
    if (!expect_lowered(lowered, "reference return and lvalue call forms"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* reference =
        reference_type_record(types, int_type->type_id);
    const rcif::TypeRecord* int_pointer =
        pointer_type_record(types, int_type->type_id);
    CHECK(reference != nullptr);
    CHECK(int_pointer != nullptr);
    if (!reference || !int_pointer) return;
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 0);
    CHECK(symbols.size() == 2);
    if (symbols.size() != 2) return;
    const rcif::TypeRecord* get_type = types.find(symbols.symbols[0].signature_ref);
    CHECK(get_type && get_type->kind == rcif::TypeKind::Function);
    if (get_type) {
        CHECK(get_type->items.size() == 2);
        if (get_type->items.size() == 2) {
            CHECK(get_type->items[0].role == rcif::TypeItemRole::Return);
            CHECK(get_type->items[0].type_id == reference->type_id);
            CHECK(get_type->items[1].role == rcif::TypeItemRole::Parameter);
            CHECK(get_type->items[1].type_id == reference->type_id);
        }
    }
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& get = module.functions[0];
    const rcif::Function& main_function = module.functions[1];
    CHECK(get.local_count == 1);
    CHECK(count_opcode(get, rcif::Opcode::Load) == 0);
    CHECK(get.blocks.size() == 1);
    if (get.blocks.size() == 1) {
        const rcif::Block& block = get.blocks[0];
        CHECK(block.instructions.size() == 5);
        if (block.instructions.size() == 5) {
            CHECK(block.instructions[0].opcode == op(rcif::Opcode::Arg));
            CHECK(block.instructions[0].type_ref == reference->type_id);
            CHECK(block.instructions[3].opcode == op(rcif::Opcode::Local));
            CHECK(block.instructions[3].type_ref == int_pointer->type_id);
            CHECK(block.instructions[4].opcode == op(rcif::Opcode::Ret));
            CHECK(block.instructions[4].type_ref == reference->type_id);
        }
    }
    CHECK(main_function.local_count == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 1);
    CHECK(main_function.blocks.size() == 1);
    if (main_function.blocks.size() == 1) {
        const rcif::Block& block = main_function.blocks[0];
        CHECK(block.instructions.size() == 14);
        if (block.instructions.size() == 14) {
            // get(a) = 10;  is an assignment-statement through the returned
            // reference address: CALL is followed directly by STORE.
            CHECK(block.instructions[5].opcode == op(rcif::Opcode::Call));
            CHECK(block.instructions[5].type_ref == reference->type_id);
            CHECK(block.instructions[6].opcode == op(rcif::Opcode::Store));
            // int b = get(a);  is a value context: CALL then LOAD the target.
            CHECK(block.instructions[8].opcode == op(rcif::Opcode::Call));
            CHECK(block.instructions[8].type_ref == reference->type_id);
            CHECK(block.instructions[9].opcode == op(rcif::Opcode::Load));
            CHECK(block.instructions[9].type_ref == int_type->type_id);
        }
    }
}

void test_reference_chain_calls() {
    Lowered lowered = lower_source(
        "int& id(int& x) { return x; }\n"
        "int sum(int& a, int& b) { return a + b; }\n"
        "int main() {\n"
        "  int x = 1;\n"
        "  int y = 2;\n"
        "  int& r = id(x);\n"
        "  r = 3;\n"
        "  int z = sum(id(x), id(y));\n"
        "  int& q = id(id(x));\n"
        "  return z + q;\n"
        "}\n");
    if (!expect_lowered(lowered, "reference chains and reference arguments"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* int_pointer =
        pointer_type_record(types, int_type->type_id);
    const rcif::TypeRecord* pointer_pointer =
        pointer_type_record(types, int_pointer ? int_pointer->type_id : 0);
    const rcif::TypeRecord* reference =
        reference_type_record(types, int_type->type_id);
    CHECK(int_pointer != nullptr);
    CHECK(pointer_pointer != nullptr);
    CHECK(reference != nullptr);
    if (!reference) return;
    CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 1);
    CHECK(module.functions.size() == 3);
    if (module.functions.size() != 3) return;
    const rcif::Function& id = module.functions[0];
    const rcif::Function& sum = module.functions[1];
    const rcif::Function& main_function = module.functions[2];
    CHECK(id.local_count == 1);
    CHECK(sum.local_count == 2);
    CHECK(main_function.local_count == 5);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 6);
    CHECK(main_function.blocks.size() == 1);
    if (main_function.blocks.size() == 1) {
        const rcif::Block& block = main_function.blocks[0];
        std::size_t reference_calls = 0;
        std::size_t scalar_calls = 0;
        for (const rcif::Instruction& instruction : block.instructions) {
            if (instruction.opcode != op(rcif::Opcode::Call)) continue;
            if (instruction.type_ref == reference->type_id) ++reference_calls;
            if (instruction.type_ref == int_type->type_id) ++scalar_calls;
        }
        CHECK(reference_calls == 5);
        CHECK(scalar_calls == 1);
        // int& q = id(id(x)); binds the outer call's address directly into q's
        // slot (no LOAD of the target).
        const std::size_t last_call =
            opcode_position_in_block(block, rcif::Opcode::Call, 5);
        CHECK(last_call != static_cast<std::size_t>(-1));
        if (last_call != static_cast<std::size_t>(-1) &&
            last_call + 2 < block.instructions.size()) {
            CHECK(block.instructions[last_call + 1].opcode ==
                  op(rcif::Opcode::AddrLocal));
            CHECK(block.instructions[last_call + 1].type_ref ==
                  (pointer_pointer ? pointer_pointer->type_id : 0));
            CHECK(block.instructions[last_call + 1].operands.size() == 1 &&
                  block.instructions[last_call + 1].operands[0].value == 4);
            CHECK(block.instructions[last_call + 2].opcode ==
                  op(rcif::Opcode::Store));
        }
    }
}

void test_reference_overloads_and_const_binding() {
    Lowered lowered = lower_source(
        "int pick(int& x) { return 1; }\n"
        "int pick(const int& x) { return 2; }\n"
        "int main() {\n"
        "  int a = 1;\n"
        "  const int b = 2;\n"
        "  return pick(a) + pick(b);\n"
        "}\n");
    if (!expect_lowered(lowered, "reference overloads and const binding"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* const_int = nullptr;
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind == rcif::TypeKind::Int &&
            (record.flags & rcif::kTypeFlagConst) != 0) {
            const_int = &record;
        }
    }
    CHECK(const_int != nullptr);
    if (!const_int) return;
    const rcif::TypeRecord* reference =
        reference_type_record(types, int_type->type_id);
    const rcif::TypeRecord* const_reference =
        reference_type_record(types, const_int->type_id, 0);
    CHECK(reference != nullptr);
    CHECK(const_reference != nullptr);
    CHECK(reference && const_reference &&
          reference->type_id != const_reference->type_id);
    CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 2);
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 0);
    CHECK(symbols.size() == 3);
    if (symbols.size() == 3) {
        const rcif::TypeRecord* pick_ref =
            types.find(symbols.symbols[0].signature_ref);
        const rcif::TypeRecord* pick_const_ref =
            types.find(symbols.symbols[1].signature_ref);
        if (pick_ref && pick_ref->items.size() == 2) {
            CHECK(pick_ref->items[1].type_id == reference->type_id);
        }
        if (pick_const_ref && pick_const_ref->items.size() == 2) {
            CHECK(pick_const_ref->items[1].type_id ==
                  const_reference->type_id);
        }
    }
    CHECK(module.functions.size() == 3);
    if (module.functions.size() != 3) return;
    const rcif::Function& main_function = module.functions[2];
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 0);
}

void test_reference_auto_and_folding() {
    Lowered lowered = lower_source(
        "int main() {\n"
        "  int x = 1;\n"
        "  auto& r = x;\n"
        "  r = 2;\n"
        "  int& & rr = x;\n"
        "  rr = 3;\n"
        "  return x;\n"
        "}\n");
    if (!expect_lowered(lowered, "auto& and reference folding")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::ConstPool constants = lowered.parsed.constants();
    CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 0);
    CHECK(constants.constants.size() == 3);
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    const rcif::Function& main_function = module.functions[0];
    CHECK(main_function.local_count == 3);
    // The two assignment-expression reloads read through the binding; returning
    // the ordinary local x uses LOCAL, not LOAD.
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Store) == 5);
}

void test_reference_signatures_for_all_target_kinds() {
    Lowered lowered = lower_source(
        "struct S { int v; }\n"
        "enum Color { Red, Green }\n"
        "type User int\n"
        "int& f_int(int& x) { return x; }\n"
        "int[2]& f_arr(int[2]& x) { return x; }\n"
        "S& f_struct(S& x) { return x; }\n"
        "int*& f_ptr(int*& x) { return x; }\n"
        "Color& f_enum(Color& x) { return x; }\n"
        "User& f_nominal(User& x) { return x; }\n"
        "const int& f_const(const int& x) { return x; }\n"
        "int main() { return 0; }\n");
    if (!expect_lowered(lowered, "reference signatures for all target kinds"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* const_int = nullptr;
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind == rcif::TypeKind::Int &&
            (record.flags & rcif::kTypeFlagConst) != 0) {
            const_int = &record;
        }
    }
    const rcif::TypeRecord* struct_s =
        named_type_record(types, strings, rcif::TypeKind::Struct, "S");
    const rcif::TypeRecord* enum_color =
        named_type_record(types, strings, rcif::TypeKind::Enum, "Color");
    const rcif::TypeRecord* nominal_user =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "User");
    const rcif::TypeRecord* int_array = array_type_record(types, int_type->type_id, 2);
    const rcif::TypeRecord* int_pointer =
        pointer_type_record(types, int_type->type_id);
    CHECK(const_int != nullptr);
    CHECK(struct_s != nullptr);
    CHECK(enum_color != nullptr);
    CHECK(nominal_user != nullptr);
    CHECK(int_array != nullptr);
    CHECK(int_pointer != nullptr);
    if (!const_int || !struct_s || !enum_color || !nominal_user || !int_array ||
        !int_pointer) {
        return;
    }
    CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 7);
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 0);

    auto function_type_for = [&](const std::string& name)
        -> const rcif::TypeRecord* {
        for (const rcif::Symbol& symbol : symbols.symbols) {
            if (symbol.kind != rcif::SymbolKind::Function) continue;
            if (symbol.name_ref >= strings.size()) continue;
            if (strings.at(static_cast<std::uint32_t>(symbol.name_ref)) != name)
                continue;
            return types.find(symbol.signature_ref);
        }
        return nullptr;
    };
    struct Expected {
        const char* name;
        std::uint64_t base_type_id;
        std::uint16_t flags;
    };
    const Expected expected[] = {
        {"f_int", int_type->type_id, 0},
        {"f_arr", int_array->type_id, 0},
        {"f_struct", struct_s->type_id, 0},
        {"f_ptr", int_pointer->type_id, 0},
        {"f_enum", enum_color->type_id, 0},
        {"f_nominal", nominal_user->type_id, 0},
        {"f_const", const_int->type_id, 0},
    };
    for (const Expected& entry : expected) {
        const rcif::TypeRecord* function_type = function_type_for(entry.name);
        CHECK(function_type && function_type->kind == rcif::TypeKind::Function);
        if (!function_type) continue;
        CHECK(function_type->items.size() == 2);
        if (function_type->items.size() != 2) continue;
        CHECK(function_type->items[0].role == rcif::TypeItemRole::Return);
        CHECK(function_type->items[1].role == rcif::TypeItemRole::Parameter);
        const rcif::TypeRecord* return_type =
            types.find(function_type->items[0].type_id);
        const rcif::TypeRecord* param_type =
            types.find(function_type->items[1].type_id);
        CHECK(return_type && return_type->kind == rcif::TypeKind::Reference);
        CHECK(param_type && param_type->kind == rcif::TypeKind::Reference);
        CHECK(return_type && return_type->base_type_id == entry.base_type_id);
        CHECK(param_type && param_type->base_type_id == entry.base_type_id);
        CHECK(return_type && return_type->flags == entry.flags);
        CHECK(param_type && param_type->flags == entry.flags);
        CHECK(return_type && param_type &&
              return_type->type_id == param_type->type_id);
    }
}

void test_reference_struct_field_and_array_element_targets() {
    Lowered lowered = lower_source(
        "struct S { int v; }\n"
        "enum Color { Red, Green }\n"
        "type User int\n"
        "int main() {\n"
        "  int[2] a = { 1, 2 };\n"
        "  int[2]& ar = a;\n"
        "  ar[1] = 5;\n"
        "  int& elem = a[0];\n"
        "  elem = 8;\n"
        "  int av = ar[0] + ar[1];\n"
        "  S s = { 3 };\n"
        "  S& sr = s;\n"
        "  sr.v = 4;\n"
        "  int& field = s.v;\n"
        "  field = 7;\n"
        "  int sv = sr.v;\n"
        "  int* p = &sv;\n"
        "  int*& pr = p;\n"
        "  *pr = 6;\n"
        "  int pv = *pr;\n"
        "  Color c = Color::Green;\n"
        "  Color& cr = c;\n"
        "  cr = Color::Red;\n"
        "  int cv = (int)cr;\n"
        "  User u = (User)1;\n"
        "  User& ur = u;\n"
        "  ur = (User)2;\n"
        "  int uv = (int)ur;\n"
        "  return av + sv + pv + cv + uv;\n"
        "}\n");
    if (!expect_lowered(lowered,
                        "reference targets: fields, members, array elements"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* struct_s =
        named_type_record(types, strings, rcif::TypeKind::Struct, "S");
    const rcif::TypeRecord* enum_color =
        named_type_record(types, strings, rcif::TypeKind::Enum, "Color");
    const rcif::TypeRecord* nominal_user =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "User");
    CHECK(struct_s != nullptr);
    CHECK(enum_color != nullptr);
    CHECK(nominal_user != nullptr);
    CHECK(array_type_record(types, 1, 2) != nullptr);
    CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 0);
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 0);
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    CHECK(module.functions[0].local_count == 17);
    CHECK(count_opcode(module.functions[0], rcif::Opcode::Call) == 0);
}

void test_reference_recursive_params() {
    Lowered lowered = lower_source(
        "int sum_to(int n, int& acc) {\n"
        "  if (n <= 0) { return acc; }\n"
        "  acc = acc + n;\n"
        "  return sum_to(n - 1, acc);\n"
        "}\n"
        "int main() { int total = 0; return sum_to(3, total); }\n");
    if (!expect_lowered(lowered, "recursive function with reference parameter"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* reference =
        reference_type_record(types, int_type->type_id);
    const rcif::TypeRecord* int_pointer =
        pointer_type_record(types, int_type->type_id);
    CHECK(reference != nullptr);
    CHECK(int_pointer != nullptr);
    if (!reference || !int_pointer) return;
    CHECK(symbols.size() == 2);
    if (symbols.size() == 2) {
        const rcif::TypeRecord* sum_type =
            types.find(symbols.symbols[0].signature_ref);
        CHECK(sum_type && sum_type->kind == rcif::TypeKind::Function);
        if (sum_type && sum_type->items.size() == 3) {
            CHECK(sum_type->items[0].type_id == int_type->type_id);
            CHECK(sum_type->items[1].type_id == int_type->type_id);
            CHECK(sum_type->items[2].type_id == reference->type_id);
        } else {
            CHECK(false);
        }
    }
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& sum_to = module.functions[0];
    const rcif::Function& main_function = module.functions[1];
    CHECK(sum_to.local_count == 2);
    CHECK(main_function.local_count == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 0);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 1);
    CHECK(count_opcode(sum_to, rcif::Opcode::Call) == 1);
    CHECK(sum_to.blocks.size() >= 3);
    bool found_recursive_argument = false;
    for (const rcif::Block& block : sum_to.blocks) {
        const std::size_t call =
            opcode_position_in_block(block, rcif::Opcode::Call, 0);
        if (call == static_cast<std::size_t>(-1) || call == 0) continue;
        const rcif::Instruction& previous = block.instructions[call - 1];
        if (previous.opcode == op(rcif::Opcode::Local) &&
            previous.type_ref == int_pointer->type_id) {
            found_recursive_argument = true;
        }
    }
    CHECK(found_recursive_argument);
}

void test_reference_call_lvalue_chains() {
    Lowered lowered = lower_source(
        "struct S { int v; }\n"
        "int& get_int(int& x) { return x; }\n"
        "S& get_struct(S& s) { return s; }\n"
        "int[2]& get_arr(int[2]& a) { return a; }\n"
        "int main() {\n"
        "  int x = 1;\n"
        "  int* p = &get_int(x);\n"
        "  *p = 2;\n"
        "  int y = get_int(x);\n"
        "  S s = { 3 };\n"
        "  get_struct(s).v = 4;\n"
        "  int sv = get_struct(s).v;\n"
        "  int[2] a = { 5, 6 };\n"
        "  get_arr(a)[1] = 7;\n"
        "  int av = get_arr(a)[0] + get_arr(a)[1];\n"
        "  int* ep = &get_arr(a)[0];\n"
        "  *ep = 8;\n"
        "  return y + sv + av + x;\n"
        "}\n");
    if (!expect_lowered(lowered, "reference-returning call lvalue chains"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* reference =
        reference_type_record(types, int_type->type_id);
    CHECK(reference != nullptr);
    CHECK(module.functions.size() == 4);
    if (module.functions.size() != 4) return;
    const rcif::Function& main_function = module.functions[3];
    CHECK(main_function.local_count == 8);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 8);
    CHECK(main_function.blocks.size() == 1);
    if (main_function.blocks.size() == 1) {
        const rcif::Block& block = main_function.blocks[0];
        // &get_int(x): the call's reference result is the address, with no
        // LOAD of the target before the pointer store.
        const std::size_t first_call =
            opcode_position_in_block(block, rcif::Opcode::Call, 0);
        CHECK(first_call != static_cast<std::size_t>(-1));
        if (first_call != static_cast<std::size_t>(-1) &&
            first_call + 2 < block.instructions.size()) {
            CHECK(block.instructions[first_call].type_ref ==
                  (reference ? reference->type_id : 0));
            CHECK(block.instructions[first_call + 1].opcode ==
                  op(rcif::Opcode::AddrLocal));
            CHECK(block.instructions[first_call + 2].opcode ==
                  op(rcif::Opcode::Store));
        }
    }
}

void test_reference_value_use_assignment_edge_cases() {
    {
        Lowered lowered = lower_source(
            "int& get(int& x) { return x; }\n"
            "int main() { int a = 1; int b = (get(a) = 5); return b; }\n");
        expect_lowered(lowered, "reference-returning call assignment used as a value");
    }
    {
        Lowered lowered = lower_source(
            "struct S { int v; }\n"
            "S& get(S& s) { return s; }\n"
            "int main() { S s = { 1 }; int b = (get(s).v = 5); return b; }\n");
        expect_lowered(lowered, "reference-returning member assignment used as a value");
    }
    {
        Lowered lowered = lower_source(
            "int[2]& get(int[2]& a) { return a; }\n"
            "int main() { int[2] a = { 1, 2 }; int b = (get(a)[0] = 5); return b; }\n");
        expect_lowered(lowered, "reference-returning index assignment used as a value");
    }
    {
        // An rvalue-reference return is now supported: it returns the target
        // value by value and keeps the RvalueReference signature record.
        Lowered lowered = lower_source(
            "int&& give() { return 1; }\n"
            "int main() { int x = give(); return x; }\n");
        if (expect_lowered(lowered, "rvalue reference return")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
            CHECK(symbols.size() == 2);
            if (symbols.size() == 2) {
                const rcif::TypeRecord* give =
                    types.find(symbols.symbols[0].signature_ref);
                if (give && give->items.size() == 1) {
                    const rcif::TypeRecord* ret =
                        types.find(give->items[0].type_id);
                    CHECK(ret && ret->kind == rcif::TypeKind::RvalueReference);
                } else {
                    CHECK(false);
                }
            }
        }
    }
}

void test_reference_handbuilt_rejections() {
    auto int_type = rc::makeScalar(rc::TypeKind::Int);
    {
        // A reference local requires initialization (no zero-initialized
        // reference binding).
        rc::Program program = manual_main_program(
            {manual_local_decl(rc::makeReference(int_type, false), "r")});
        expect_program_rejected("reference local without initializer", program);
    }
    {
        // Reference binding only from an lvalue.
        auto literal = std::make_shared<rc::Expr>();
        literal->kind = rc::ExprKind::IntLiteral;
        literal->int_value = 1;
        literal->type = int_type;
        rc::Program program = manual_main_program(
            {manual_local_decl(rc::makeReference(int_type, false), "r",
                               literal)});
        expect_program_rejected("reference local from a non-lvalue", program);
    }
    {
        // No reference globals.
        auto variable = std::make_shared<rc::VariableDecl>();
        variable->type = rc::makeReference(int_type, false);
        variable->name = "gr";
        rc::TopDecl top;
        top.kind = rc::TopKind::Variable;
        top.variable = variable;
        rc::Program program = manual_main_program({});
        program.declarations.push_back(top);
        expect_program_rejected("global reference variable", program);
    }
    {
        // No reference fields in a struct (the struct is rejected when used).
        auto struct_decl = std::make_shared<rc::StructDecl>();
        struct_decl->name = "S";
        struct_decl->complete = true;
        rc::Field field;
        field.type = rc::makeReference(int_type, false);
        field.name = "r";
        struct_decl->fields.push_back(field);
        rc::TopDecl top;
        top.kind = rc::TopKind::Struct;
        top.struct_decl = struct_decl;
        rc::Program program = manual_main_program(
            {manual_local_decl(rc::makeStructType("S"), "s")});
        program.declarations.push_back(top);
        expect_program_rejected("struct with a reference field", program);
    }
    {
        // No arrays of references.
        rc::Program program = manual_main_program({manual_local_decl(
            rc::makeArray(rc::makeReference(int_type, false), 2), "a")});
        expect_program_rejected("array of references", program);
    }
    {
        // No pointers to references.
        rc::Program program = manual_main_program({manual_local_decl(
            rc::makePointer(rc::makeReference(int_type, false)), "p")});
        expect_program_rejected("pointer to reference", program);
    }
    {
        // Reference to void.
        rc::Program program = manual_main_program({});
        program.declarations[0].function->return_type =
            rc::makeReference(rc::makeScalar(rc::TypeKind::Void), false);
        expect_program_rejected("reference to void", program);
    }
    {
        // Reference to a function type.
        auto function_type = rc::makeFunctionType(
            int_type, {rc::makeScalar(rc::TypeKind::Int)});
        rc::Program program = manual_main_program({});
        program.declarations[0].function->return_type =
            rc::makeReference(function_type, false);
        expect_program_rejected("reference to function type", program);
    }
    {
        // Reference to a reference that the checker did not fold away.
        auto inner = rc::makeReference(int_type, false);
        auto outer = std::make_shared<rc::Type>();
        outer->kind = rc::TypeKind::Reference;
        outer->element = inner;
        outer->is_rvalue = false;
        outer->is_complete = true;
        rc::Program program = manual_main_program({});
        program.declarations[0].function->return_type = outer;
        expect_program_rejected("reference to reference", program);
    }
    {
        // An rvalue reference parameter is accepted when supplied directly to
        // the lowerer, and its Function signature keeps the RvalueReference
        // record distinct from Reference.
        rc::Program program = manual_main_program({});
        auto& function = program.declarations[0].function;
        rc::Param param;
        param.type = rc::makeReference(int_type, true);
        param.name = "x";
        function->params.push_back(param);
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        const bool lowered =
            rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics);
        CHECK(lowered);
        if (lowered) {
            const rcif::TypeTable types = file.types();
            CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
            CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 0);
        }
    }
    {
        // An rvalue reference return is accepted when supplied directly to the
        // lowerer and lowers to a target-value RET.
        auto literal = std::make_shared<rc::Expr>();
        literal->kind = rc::ExprKind::IntLiteral;
        literal->int_value = 1;
        literal->type = int_type;
        auto ret = std::make_shared<rc::Stmt>();
        ret->kind = rc::StmtKind::Return;
        ret->expr = literal;
        rc::Program program = manual_main_program({ret});
        program.declarations[0].function->return_type =
            rc::makeReference(int_type, true);
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        const bool lowered =
            rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics);
        CHECK(lowered);
        if (lowered) {
            const rcif::TypeTable types = file.types();
            CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
            const rcif::TypeRecord* int_record = nullptr;
            for (const rcif::TypeRecord& record : types.types) {
                if (record.kind == rcif::TypeKind::Int &&
                    (record.flags & rcif::kTypeFlagConst) == 0) {
                    int_record = &record;
                }
            }
            CHECK(int_record != nullptr);
            const rcif::IrModule module = file.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1 &&
                !module.functions[0].blocks.empty()) {
                const rcif::Block& block = module.functions[0].blocks[0];
                CHECK(!block.instructions.empty());
                if (!block.instructions.empty()) {
                    CHECK(block.instructions.back().opcode ==
                          op(rcif::Opcode::Ret));
                    CHECK(int_record != nullptr &&
                          block.instructions.back().type_ref ==
                              int_record->type_id);
                }
            }
        }
    }
    {
        // A reference to a nominal-composite type (nominal whose base is a
        // struct) is rejected explicitly.
        auto struct_decl = std::make_shared<rc::StructDecl>();
        struct_decl->name = "S";
        struct_decl->complete = true;
        rc::Field field;
        field.type = int_type;
        field.name = "v";
        struct_decl->fields.push_back(field);
        rc::TopDecl struct_top;
        struct_top.kind = rc::TopKind::Struct;
        struct_top.struct_decl = struct_decl;
        auto type_decl = std::make_shared<rc::TypeDecl>();
        type_decl->name = "N";
        type_decl->underlying = rc::makeStructType("S");
        type_decl->complete = true;
        rc::TopDecl type_top;
        type_top.kind = rc::TopKind::Type;
        type_top.type_decl = type_decl;
        rc::Program program = manual_main_program({});
        program.declarations.push_back(struct_top);
        program.declarations.push_back(type_top);
        program.declarations[0].function->return_type = rc::makeReference(
            rc::makeNominalType("N", rc::makeStructType("S"), true), false);
        expect_program_rejected("reference to nominal-composite type", program);
    }
    {
        // Reference parameters cannot have defaults (checker-rejected; the
        // lowerer keeps its own explicit guard).
        auto function = std::make_shared<rc::FunctionDecl>();
        function->name = "f";
        function->return_type = int_type;
        function->has_body = true;
        rc::Param param;
        param.type = rc::makeReference(int_type, false);
        param.name = "x";
        auto default_value = std::make_shared<rc::Expr>();
        default_value->kind = rc::ExprKind::IntLiteral;
        default_value->int_value = 1;
        default_value->type = int_type;
        param.default_value = default_value;
        function->params.push_back(param);
        rc::TopDecl top;
        top.kind = rc::TopKind::Function;
        top.function = function;
        rc::Program program = manual_main_program({});
        program.declarations.push_back(top);
        expect_program_rejected("reference parameter default", program);
    }
    {
        // Casts to reference types are rejected (the checker also rejects
        // them; this is the lowerer's guard).
        auto reference_type = rc::makeReference(int_type, false);
        auto literal = std::make_shared<rc::Expr>();
        literal->kind = rc::ExprKind::IntLiteral;
        literal->int_value = 1;
        literal->type = int_type;
        auto cast = std::make_shared<rc::Expr>();
        cast->kind = rc::ExprKind::Cast;
        cast->lhs = literal;
        cast->target_type = reference_type;
        cast->type = reference_type;
        rc::Program program = manual_main_program(
            {manual_local_decl(int_type, "v", cast)});
        expect_program_rejected("cast to reference type", program);
    }
}

void test_rvalue_reference_parameter_temporary_lowering() {
    Lowered lowered = lower_source(
        "int take(int&& x) { return x; }\n"
        "int main() { int a = take(5); return a; }\n");
    if (!expect_lowered(lowered,
                        "rvalue-reference parameter temporary lowering")) {
        return;
    }

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* rvalue_reference =
        rvalue_reference_type_record(types, int_type->type_id);
    const rcif::TypeRecord* int_pointer =
        pointer_type_record(types, int_type->type_id);
    const rcif::TypeRecord* pointer_pointer =
        pointer_type_record(types, int_pointer ? int_pointer->type_id : 0);
    CHECK(rvalue_reference != nullptr);
    CHECK(int_pointer != nullptr);
    CHECK(pointer_pointer != nullptr);
    if (!rvalue_reference || !int_pointer || !pointer_pointer) return;
    CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 0);
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
    CHECK(rvalue_reference->base_type_id == int_type->type_id);
    CHECK(rvalue_reference->flags == 0);
    // Only the literal 5 exists; the hidden temp adds no constant of its own.
    CHECK(constants.constants.size() == 1);

    CHECK(symbols.size() == 2);
    if (symbols.size() == 2) {
        const rcif::TypeRecord* take_type =
            types.find(symbols.symbols[0].signature_ref);
        CHECK(take_type && take_type->kind == rcif::TypeKind::Function);
        if (take_type && take_type->items.size() == 2) {
            CHECK(take_type->items[0].type_id == int_type->type_id);
            CHECK(take_type->items[1].type_id == rvalue_reference->type_id);
        } else {
            CHECK(false);
        }
    }

    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& take = module.functions[0];
    const rcif::Function& main_function = module.functions[1];

    // Callee: the rvalue parameter is an ordinary reference-style binding whose
    // slot holds the incoming address; reads load from it.
    CHECK(take.local_count == 1);
    CHECK(take.blocks.size() == 1);
    if (take.blocks.size() == 1) {
        const rcif::Block& block = take.blocks[0];
        CHECK(block.instructions.size() == 6);
        if (block.instructions.size() == 6) {
            CHECK(block.instructions[0].opcode == op(rcif::Opcode::Arg));
            CHECK(block.instructions[0].type_ref == rvalue_reference->type_id);
            CHECK(block.instructions[1].opcode == op(rcif::Opcode::AddrLocal));
            CHECK(block.instructions[1].type_ref == pointer_pointer->type_id);
            CHECK(block.instructions[1].operands.size() == 1 &&
                  block.instructions[1].operands[0].value == 0);
            CHECK(block.instructions[2].opcode == op(rcif::Opcode::Store));
            CHECK(block.instructions[3].opcode == op(rcif::Opcode::Local));
            CHECK(block.instructions[3].type_ref == int_pointer->type_id);
            CHECK(block.instructions[3].operands.size() == 1 &&
                  block.instructions[3].operands[0].value == 0);
            CHECK(block.instructions[4].opcode == op(rcif::Opcode::Load));
            CHECK(block.instructions[4].type_ref == int_type->type_id);
            CHECK(block.instructions[5].opcode == op(rcif::Opcode::Ret));
            CHECK(block.instructions[5].type_ref == int_type->type_id);
        }
    }

    // Caller: slot 0 is 'a', slot 1 is the hidden rvalue-argument temporary.
    CHECK(main_function.local_count == 2);
    CHECK(main_function.blocks.size() == 1);
    if (main_function.blocks.size() == 1) {
        const rcif::Block& block = main_function.blocks[0];
        CHECK(block.instructions.size() == 9);
        if (block.instructions.size() == 9) {
            CHECK(block.instructions[0].opcode == op(rcif::Opcode::Const));
            CHECK(block.instructions[1].opcode == op(rcif::Opcode::AddrLocal));
            CHECK(block.instructions[1].type_ref == int_pointer->type_id);
            CHECK(block.instructions[1].operands.size() == 1 &&
                  block.instructions[1].operands[0].value == 1);
            CHECK(block.instructions[2].opcode == op(rcif::Opcode::Store));
            CHECK(block.instructions[3].opcode == op(rcif::Opcode::AddrLocal));
            CHECK(block.instructions[3].operands.size() == 1 &&
                  block.instructions[3].operands[0].value == 1);
            CHECK(block.instructions[4].opcode == op(rcif::Opcode::Call));
            CHECK(block.instructions[4].type_ref == int_type->type_id);
            CHECK(block.instructions[4].operands.size() == 1 &&
                  block.instructions[4].operands[0].value ==
                      symbols.symbols[0].symbol_id);
            CHECK(block.instructions[5].opcode == op(rcif::Opcode::AddrLocal));
            CHECK(block.instructions[5].operands.size() == 1 &&
                  block.instructions[5].operands[0].value == 0);
            CHECK(block.instructions[6].opcode == op(rcif::Opcode::Store));
            CHECK(block.instructions[7].opcode == op(rcif::Opcode::Local));
            CHECK(block.instructions[8].opcode == op(rcif::Opcode::Ret));
        }
    }
}

void test_rvalue_reference_parameter_value_forms() {
    {
        // Pointer target: the caller materializes the address expression in a
        // hidden temporary and passes that temporary's address.
        Lowered lowered = lower_source(
            "int read(int*&& p) { return *p; }\n"
            "int main() { int v = 3; return read(&v); }\n");
        if (expect_lowered(lowered, "rvalue-reference pointer parameter")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::IrModule module = lowered.parsed.ir();
            const rcif::TypeRecord* int_type = type_record(types, 1);
            CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
            if (int_type) {
                const rcif::TypeRecord* int_pointer =
                    pointer_type_record(types, int_type->type_id);
                CHECK(int_pointer != nullptr);
                if (int_pointer) {
                    CHECK(rvalue_reference_type_record(
                              types, int_pointer->type_id) != nullptr);
                }
            }
            CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                const rcif::Function& main_function = module.functions[1];
                CHECK(main_function.local_count == 2);
                if (!main_function.blocks.empty()) {
                    const rcif::Block& block = main_function.blocks[0];
                    const std::size_t call =
                        opcode_position_in_block(block, rcif::Opcode::Call, 0);
                    CHECK(call != static_cast<std::size_t>(-1));
                    if (call != static_cast<std::size_t>(-1) && call > 0) {
                        const rcif::Instruction& previous =
                            block.instructions[call - 1];
                        CHECK(previous.opcode == op(rcif::Opcode::AddrLocal));
                        CHECK(previous.operands.size() == 1 &&
                              previous.operands[0].value == 1);
                    }
                }
            }
        }
    }
    {
        // nullptr (as a pointer cast) is materialized as a null pointer value
        // in the hidden temporary.
        Lowered lowered = lower_source(
            "int is_null(int*&& p) { return (int)(p == nullptr); }\n"
            "int main() { int r = is_null((int*)nullptr); return r; }\n");
        if (expect_lowered(lowered, "rvalue-reference nullptr pointer parameter")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::ConstPool constants = lowered.parsed.constants();
            const rcif::TypeRecord* int_type = type_record(types, 1);
            CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
            if (int_type) {
                const rcif::TypeRecord* int_pointer =
                    pointer_type_record(types, int_type->type_id);
                CHECK(int_pointer != nullptr);
                if (int_pointer) {
                    CHECK(has_null_constant(constants, int_pointer->type_id));
                    CHECK(rvalue_reference_type_record(
                              types, int_pointer->type_id) != nullptr);
                }
            }
            CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
        }
    }
    {
        // Enum target.
        Lowered lowered = lower_source(
            "enum E { A, B }\n"
            "int read(E&& e) { return (int)e; }\n"
            "int main() { return read(E::B); }\n");
        if (expect_lowered(lowered, "rvalue-reference enum parameter")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::TypeRecord* enum_type =
                named_type_record(types, strings, rcif::TypeKind::Enum, "E");
            CHECK(enum_type != nullptr);
            if (enum_type) {
                CHECK(rvalue_reference_type_record(
                          types, enum_type->type_id) != nullptr);
            }
            CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
        }
    }
    {
        // Nominal-scalar target.
        Lowered lowered = lower_source(
            "type U int\n"
            "int read(U&& u) { return (int)u; }\n"
            "int main() { return read((U)3); }\n");
        if (expect_lowered(lowered, "rvalue-reference nominal-scalar parameter")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::TypeRecord* nominal_type =
                named_type_record(types, strings, rcif::TypeKind::Nominal, "U");
            CHECK(nominal_type != nullptr);
            if (nominal_type) {
                CHECK(rvalue_reference_type_record(
                          types, nominal_type->type_id) != nullptr);
            }
            CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
        }
    }
    {
        // const rvalue-reference parameter: const sits on the target.
        Lowered lowered = lower_source(
            "int read(const int&& x) { return x; }\n"
            "int main() { return read(5); }\n");
        if (expect_lowered(lowered, "const rvalue-reference parameter")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::TypeRecord* const_int = nullptr;
            for (const rcif::TypeRecord& record : types.types) {
                if (record.kind == rcif::TypeKind::Int &&
                    (record.flags & rcif::kTypeFlagConst) != 0) {
                    const_int = &record;
                }
            }
            CHECK(const_int != nullptr);
            if (const_int) {
                const rcif::TypeRecord* rvalue_reference =
                    rvalue_reference_type_record(types, const_int->type_id);
                CHECK(rvalue_reference != nullptr);
                if (rvalue_reference) {
                    CHECK(rvalue_reference->flags == 0);
                }
            }
            CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
        }
    }
}

void test_rvalue_reference_temporary_copy_and_mutation() {
    Lowered lowered = lower_source(
        "int bump(int&& x) { x = x + 1; return x; }\n"
        "int main() { int v = 5; return bump(v + 0) + v; }\n");
    if (!expect_lowered(lowered,
                        "rvalue-reference temporary copy and mutation")) {
        return;
    }

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& bump = module.functions[0];
    const rcif::Function& main_function = module.functions[1];
    // bump writes through the parameter binding (assignment x = x + 1) and the
    // prologue stores the incoming address.
    CHECK(bump.local_count == 1);
    CHECK(count_opcode(bump, rcif::Opcode::Store) == 2);
    CHECK(main_function.local_count == 2);
    if (!main_function.blocks.empty()) {
        const rcif::Block& block = main_function.blocks[0];
        const std::size_t call =
            opcode_position_in_block(block, rcif::Opcode::Call, 0);
        CHECK(call != static_cast<std::size_t>(-1));
        if (call != static_cast<std::size_t>(-1) && call > 0) {
            const rcif::Instruction& previous = block.instructions[call - 1];
            // The call passes the hidden temporary (slot 1), never v (slot 0);
            // the callee's mutation therefore cannot touch the caller object.
            CHECK(previous.opcode == op(rcif::Opcode::AddrLocal));
            CHECK(previous.operands.size() == 1 &&
                  previous.operands[0].value == 1);
        }
    }

    // The (otherwise lvalue) parameter name may bind an lvalue reference in
    // the callee; it still names the hidden temporary, so writes stay in it.
    Lowered named = lower_source(
        "int f(int&& x) { int& r = x; r = 9; return x; }\n"
        "int main() { return f(1); }\n");
    if (expect_lowered(named, "reference bound to an rvalue parameter")) {
        const rcif::TypeTable types = named.parsed.types();
        const rcif::IrModule module = named.parsed.ir();
        CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
        CHECK(module.functions.size() == 2);
        if (module.functions.size() == 2) {
            // Parameter binding slot plus the lvalue-reference local slot.
            CHECK(module.functions[0].local_count == 2);
        }
    }
}

void test_rvalue_reference_multiple_nested_recursive_calls() {
    Lowered lowered = lower_source(
        "int add(int&& a, int&& b) { return a + b; }\n"
        "int twice(int&& x) { return add(x + 0, x + 0); }\n"
        "int rec(int&& x, int n) {\n"
        "  if (n <= 0) { return x; }\n"
        "  return rec(x + 0, n - 1);\n"
        "}\n"
        "int main() {\n"
        "  int s = add(1, 2);\n"
        "  int t = twice(3);\n"
        "  int u = rec(4, 2);\n"
        "  return s + t + u;\n"
        "}\n");
    if (!expect_lowered(lowered,
                        "rvalue-reference multiple/nested/recursive calls")) {
        return;
    }

    const rcif::IrModule module = lowered.parsed.ir();
    CHECK(module.functions.size() == 4);
    if (module.functions.size() != 4) return;
    const rcif::Function& add = module.functions[0];
    const rcif::Function& twice = module.functions[1];
    const rcif::Function& rec = module.functions[2];
    const rcif::Function& main_function = module.functions[3];
    CHECK(add.local_count == 2);
    CHECK(twice.local_count == 3);
    CHECK(rec.local_count == 3);
    // Slot 0 is s; its initializer's two add(1, 2) temps are slots 1 and 2.
    // Slot 3 is t plus twice(3)'s temp slot 4. Slot 5 is u plus rec(4, 2)'s
    // single rvalue argument temp slot 6 (the second parameter is by value).
    CHECK(main_function.local_count == 7);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 3);
    CHECK(count_opcode(twice, rcif::Opcode::Call) == 1);
    CHECK(count_opcode(rec, rcif::Opcode::Call) == 1);

    if (!main_function.blocks.empty()) {
        const rcif::Block& block = main_function.blocks[0];
        const std::size_t call =
            opcode_position_in_block(block, rcif::Opcode::Call, 0);
        CHECK(call != static_cast<std::size_t>(-1));
        if (call != static_cast<std::size_t>(-1) && call >= 5) {
            // Second argument temp is slot 2, first argument temp is slot 1.
            CHECK(block.instructions[call - 1].opcode ==
                  op(rcif::Opcode::AddrLocal));
            CHECK(block.instructions[call - 1].operands.size() == 1 &&
                  block.instructions[call - 1].operands[0].value == 2);
            CHECK(block.instructions[call - 5].opcode ==
                  op(rcif::Opcode::AddrLocal));
            CHECK(block.instructions[call - 5].operands.size() == 1 &&
                  block.instructions[call - 5].operands[0].value == 1);
        }
    }
}

void test_rvalue_reference_overloads_and_signature_distinction() {
    Lowered lowered = lower_source(
        "int pick(int& x) { return 1; }\n"
        "int pick(int&& x) { return 2; }\n"
        "int main() { int v = 1; return pick(v) + pick(3); }\n");
    if (!expect_lowered(lowered,
                        "rvalue-reference overloads and T&/T&& distinction")) {
        return;
    }

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* reference =
        reference_type_record(types, int_type->type_id);
    const rcif::TypeRecord* rvalue_reference =
        rvalue_reference_type_record(types, int_type->type_id);
    CHECK(reference != nullptr);
    CHECK(rvalue_reference != nullptr);
    if (!reference || !rvalue_reference) return;
    CHECK(reference->type_id != rvalue_reference->type_id);
    CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 1);
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);

    CHECK(symbols.size() == 3);
    if (symbols.size() == 3) {
        const rcif::TypeRecord* pick_ref =
            types.find(symbols.symbols[0].signature_ref);
        const rcif::TypeRecord* pick_rvalue =
            types.find(symbols.symbols[1].signature_ref);
        CHECK(pick_ref != nullptr && pick_rvalue != nullptr);
        if (pick_ref && pick_rvalue) {
            CHECK(pick_ref->type_id != pick_rvalue->type_id);
            if (pick_ref->items.size() == 2 && pick_rvalue->items.size() == 2) {
                CHECK(pick_ref->items[1].type_id == reference->type_id);
                CHECK(pick_rvalue->items[1].type_id ==
                      rvalue_reference->type_id);
            } else {
                CHECK(false);
            }
        }
    }
    CHECK(module.functions.size() == 3);
    if (module.functions.size() != 3) return;
    const rcif::Function& main_function = module.functions[2];
    // v (slot 0) plus the hidden temporary for pick(3) (slot 1).
    CHECK(main_function.local_count == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 2);
}

void test_rvalue_reference_return_lowering() {
    Lowered lowered = lower_source(
        "int&& value() { return 42; }\n"
        "int take(int&& x) { return x; }\n"
        "int main() {\n"
        "  int a = value();\n"
        "  int b = a + value();\n"
        "  int c = take(value());\n"
        "  return value() + b + c;\n"
        "}\n");
    if (!expect_lowered(lowered, "rvalue-reference return value lowering")) {
        return;
    }

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* rvalue_reference =
        rvalue_reference_type_record(types, int_type->type_id);
    CHECK(rvalue_reference != nullptr);
    if (!rvalue_reference) return;
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 1);
    CHECK(module.functions.size() == 3);
    if (module.functions.size() != 3) return;

    CHECK(symbols.size() == 3);
    if (symbols.size() == 3) {
        const rcif::TypeRecord* value_type =
            types.find(symbols.symbols[0].signature_ref);
        CHECK(value_type && value_type->items.size() == 1);
        if (value_type && value_type->items.size() == 1) {
            const rcif::TypeRecord* ret =
                types.find(value_type->items[0].type_id);
            CHECK(ret && ret->kind == rcif::TypeKind::RvalueReference);
        }
    }

    const rcif::Function& value = module.functions[0];
    const rcif::Function& take = module.functions[1];
    const rcif::Function& main_function = module.functions[2];
    CHECK(value.local_count == 0);
    CHECK(take.local_count == 1);
    CHECK(main_function.local_count == 4);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 5);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 0);

    // The rvalue BODY returns the target value: RET uses the target type, not
    // the RvalueReference signature record. Caller CALLs likewise produce the
    // target value.
    if (!value.blocks.empty()) {
        const rcif::Block& block = value.blocks[0];
        CHECK(!block.instructions.empty());
        if (!block.instructions.empty()) {
            CHECK(block.instructions.back().opcode == op(rcif::Opcode::Ret));
            CHECK(block.instructions.back().type_ref == int_type->type_id);
        }
    }
    for (const rcif::Function& function : module.functions) {
        for (const rcif::Block& block : function.blocks) {
            for (const rcif::Instruction& instruction : block.instructions) {
                if (instruction.opcode == op(rcif::Opcode::Call) ||
                    instruction.opcode == op(rcif::Opcode::Ret)) {
                    // No CALL/RET uses the RvalueReference signature record as
                    // its run-time value type.
                    CHECK(instruction.type_ref != rvalue_reference->type_id);
                }
            }
        }
    }
}

void test_rvalue_reference_signature_target_kinds() {
    Lowered lowered = lower_source(
        "enum Color { Red, Green }\n"
        "type User int\n"
        "int&& f_int() { return 1; }\n"
        "Color&& f_enum() { return Color::Green; }\n"
        "User&& f_nominal() { return (User)2; }\n"
        "int*&& f_ptr() { return (int*)nullptr; }\n"
        "int main() { return 0; }\n");
    if (!expect_lowered(lowered, "rvalue-reference signature target kinds")) {
        return;
    }

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::TypeRecord* int_type = type_record(types, 1);
    CHECK(int_type && int_type->kind == rcif::TypeKind::Int);
    if (!int_type) return;
    const rcif::TypeRecord* enum_color =
        named_type_record(types, strings, rcif::TypeKind::Enum, "Color");
    const rcif::TypeRecord* nominal_user =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "User");
    const rcif::TypeRecord* int_pointer =
        pointer_type_record(types, int_type->type_id);
    CHECK(enum_color != nullptr);
    CHECK(nominal_user != nullptr);
    CHECK(int_pointer != nullptr);
    if (!enum_color || !nominal_user || !int_pointer) return;
    CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) == 4);
    CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 0);
    CHECK(rvalue_reference_type_record(types, int_type->type_id) != nullptr);
    CHECK(rvalue_reference_type_record(types, enum_color->type_id) != nullptr);
    CHECK(rvalue_reference_type_record(types, nominal_user->type_id) != nullptr);
    CHECK(rvalue_reference_type_record(types, int_pointer->type_id) != nullptr);
    CHECK(symbols.size() == 5);
    for (std::size_t i = 0; i < 4 && i < symbols.size(); ++i) {
        const rcif::TypeRecord* function_type =
            types.find(symbols.symbols[i].signature_ref);
        CHECK(function_type && function_type->items.size() == 1);
        if (function_type && function_type->items.size() == 1) {
            const rcif::TypeRecord* ret =
                types.find(function_type->items[0].type_id);
            CHECK(ret && ret->kind == rcif::TypeKind::RvalueReference);
        }
    }
}

void test_rvalue_reference_rejections() {
    // Struct and nominal-array targets are supported (see
    // test_rvalue_reference_struct_* and test_nominal_array_value_abi); plain
    // arrays still have no value ABI and are rejected by the checker.
    expect_compile_rejected(
        "rvalue reference parameter with array target",
        "int f(int[2]&& x) { return 0; }\n"
        "int main() { return 0; }\n",
        "E_SEMA_PARAM_ARRAY");
    auto int_type = rc::makeScalar(rc::TypeKind::Int);
    {
        rc::Program program = manual_main_program(
            {manual_local_decl(rc::makeReference(int_type, true), "r",
                               manual_int_literal(1, int_type))});
        expect_program_rejected("rvalue reference local", program);
    }
    {
        auto variable = std::make_shared<rc::VariableDecl>();
        variable->type = rc::makeReference(int_type, true);
        variable->name = "gr";
        rc::TopDecl top;
        top.kind = rc::TopKind::Variable;
        top.variable = variable;
        rc::Program program = manual_main_program({});
        program.declarations.push_back(top);
        expect_program_rejected("rvalue reference global variable", program);
    }
    {
        auto struct_decl = std::make_shared<rc::StructDecl>();
        struct_decl->name = "S";
        struct_decl->complete = true;
        rc::Field field;
        field.type = rc::makeReference(int_type, true);
        field.name = "r";
        struct_decl->fields.push_back(field);
        rc::TopDecl top;
        top.kind = rc::TopKind::Struct;
        top.struct_decl = struct_decl;
        rc::Program program = manual_main_program(
            {manual_local_decl(rc::makeStructType("S"), "s")});
        program.declarations.push_back(top);
        expect_program_rejected("struct with an rvalue reference field", program);
    }
    {
        rc::Program program = manual_main_program({manual_local_decl(
            rc::makeArray(rc::makeReference(int_type, true), 2), "a")});
        expect_program_rejected("array of rvalue references", program);
    }
    {
        rc::Program program = manual_main_program({manual_local_decl(
            rc::makeReference(rc::makeAutoType(), true), "r",
            manual_int_literal(1, int_type))});
        expect_program_rejected("auto&& local", program);
    }
    {
        // An rvalue-reference parameter cannot have a default (the checker
        // rejects it; the lowerer keeps its own guard).
        auto function = std::make_shared<rc::FunctionDecl>();
        function->name = "f";
        function->return_type = int_type;
        function->has_body = true;
        rc::Param param;
        param.type = rc::makeReference(int_type, true);
        param.name = "x";
        param.default_value = manual_int_literal(1, int_type);
        function->params.push_back(param);
        rc::TopDecl top;
        top.kind = rc::TopKind::Function;
        top.function = function;
        rc::Program program = manual_main_program({});
        program.declarations.push_back(top);
        expect_program_rejected("rvalue-reference parameter default", program);
    }
    {
        // A cast to an rvalue-reference type is rejected.
        auto reference_type = rc::makeReference(int_type, true);
        auto cast = std::make_shared<rc::Expr>();
        cast->kind = rc::ExprKind::Cast;
        cast->lhs = manual_int_literal(1, int_type);
        cast->target_type = reference_type;
        cast->type = reference_type;
        rc::Program program = manual_main_program(
            {manual_local_decl(int_type, "v", cast)});
        expect_program_rejected("cast to rvalue reference type", program);
    }
    {
        // An rvalue-reference return whose target is an array is rejected.
        rc::Program program = manual_main_program({});
        program.declarations[0].function->return_type =
            rc::makeReference(rc::makeArray(int_type, 2), true);
        expect_program_rejected("rvalue reference return to array", program);
    }
    {
        // ... and a function target.
        auto function_type = rc::makeFunctionType(
            int_type, {rc::makeScalar(rc::TypeKind::Int)});
        rc::Program program = manual_main_program({});
        program.declarations[0].function->return_type =
            rc::makeReference(function_type, true);
        expect_program_rejected("rvalue reference return to function type",
                                program);
    }
    {
        // ... and void.
        rc::Program program = manual_main_program({});
        program.declarations[0].function->return_type =
            rc::makeReference(rc::makeScalar(rc::TypeKind::Void), true);
        expect_program_rejected("rvalue reference return to void", program);
    }
    {
        // An unfolded rvalue reference to a reference.
        auto inner = rc::makeReference(int_type, false);
        auto outer = std::make_shared<rc::Type>();
        outer->kind = rc::TypeKind::Reference;
        outer->element = inner;
        outer->is_rvalue = true;
        outer->is_complete = true;
        rc::Program program = manual_main_program({});
        program.declarations[0].function->return_type = outer;
        expect_program_rejected("rvalue reference to reference", program);
    }
    {
        // An rvalue reference to a nominal-composite type.
        auto struct_decl = std::make_shared<rc::StructDecl>();
        struct_decl->name = "S";
        struct_decl->complete = true;
        rc::Field field;
        field.type = int_type;
        field.name = "v";
        struct_decl->fields.push_back(field);
        rc::TopDecl struct_top;
        struct_top.kind = rc::TopKind::Struct;
        struct_top.struct_decl = struct_decl;
        auto type_decl = std::make_shared<rc::TypeDecl>();
        type_decl->name = "N";
        type_decl->underlying = rc::makeStructType("S");
        type_decl->complete = true;
        rc::TopDecl type_top;
        type_top.kind = rc::TopKind::Type;
        type_top.type_decl = type_decl;
        rc::Program program = manual_main_program({});
        program.declarations.push_back(struct_top);
        program.declarations.push_back(type_top);
        program.declarations[0].function->return_type = rc::makeReference(
            rc::makeNominalType("N", rc::makeStructType("S"), true), true);
        expect_program_rejected("rvalue reference to nominal-composite type",
                                program);
    }

    auto make_value = [&]() {
        auto value = std::make_shared<rc::FunctionDecl>();
        value->name = "value";
        value->return_type = rc::makeReference(int_type, true);
        value->has_body = true;
        auto ret = std::make_shared<rc::Stmt>();
        ret->kind = rc::StmtKind::Return;
        ret->expr = manual_int_literal(42, int_type);
        value->body.push_back(ret);
        return value;
    };
    {
        // A call returning an rvalue reference is not an lvalue: it cannot be
        // the target of an assignment.
        auto value = make_value();
        rc::TopDecl value_top;
        value_top.kind = rc::TopKind::Function;
        value_top.function = value;
        auto callee_name = std::make_shared<rc::Expr>();
        callee_name->kind = rc::ExprKind::Name;
        callee_name->name = "value";
        auto call = std::make_shared<rc::Expr>();
        call->kind = rc::ExprKind::Call;
        call->lhs = callee_name;
        call->callee = value;
        call->type = int_type;
        auto assign = std::make_shared<rc::Expr>();
        assign->kind = rc::ExprKind::Assign;
        assign->op = "=";
        assign->lhs = call;
        assign->rhs = manual_int_literal(1, int_type);
        assign->type = int_type;
        auto stmt = std::make_shared<rc::Stmt>();
        stmt->kind = rc::StmtKind::Expr;
        stmt->expr = assign;
        rc::Program program = manual_main_program({stmt});
        program.declarations.insert(program.declarations.begin(), value_top);
        expect_program_rejected(
            "assignment through rvalue-reference-returning call", program);
    }
    {
        // ... nor addressable.
        auto value = make_value();
        rc::TopDecl value_top;
        value_top.kind = rc::TopKind::Function;
        value_top.function = value;
        auto callee_name = std::make_shared<rc::Expr>();
        callee_name->kind = rc::ExprKind::Name;
        callee_name->name = "value";
        auto call = std::make_shared<rc::Expr>();
        call->kind = rc::ExprKind::Call;
        call->lhs = callee_name;
        call->callee = value;
        call->type = int_type;
        auto address = std::make_shared<rc::Expr>();
        address->kind = rc::ExprKind::Unary;
        address->op = "&";
        address->lhs = call;
        address->type = rc::makePointer(int_type);
        auto stmt = std::make_shared<rc::Stmt>();
        stmt->kind = rc::StmtKind::Expr;
        stmt->expr = address;
        rc::Program program = manual_main_program({stmt});
        program.declarations.insert(program.declarations.begin(), value_top);
        expect_program_rejected(
            "address of rvalue-reference-returning call", program);
    }
}

void test_pointer_rejections() {
    {
        // A reference parameter is now supported; verify the Function type
        // carries a Reference item for it.
        Lowered lowered = lower_source(
            "int f(int& x) { return x; }\nint main() { return 0; }\n");
        if (expect_lowered(lowered, "reference parameter")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            const rcif::TypeRecord* function_type =
                symbols.size() > 0
                    ? types.find(symbols.symbols[0].signature_ref)
                    : nullptr;
            CHECK(function_type && function_type->kind ==
                  rcif::TypeKind::Function);
            if (function_type && function_type->items.size() == 2) {
                const rcif::TypeRecord* param = types.find(
                    function_type->items[1].type_id);
                CHECK(param && param->kind == rcif::TypeKind::Reference);
            } else {
                CHECK(false);
            }
        }
    }
    {
        // An rvalue-reference parameter is now supported; the Function type
        // carries an RvalueReference item distinct from a Reference item.
        Lowered lowered = lower_source(
            "int f(int&& x) { return x; }\nint main() { return 0; }\n");
        if (expect_lowered(lowered, "rvalue reference parameter")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            const rcif::TypeRecord* function_type =
                symbols.size() > 0
                    ? types.find(symbols.symbols[0].signature_ref)
                    : nullptr;
            CHECK(function_type && function_type->kind ==
                  rcif::TypeKind::Function);
            if (function_type && function_type->items.size() == 2) {
                const rcif::TypeRecord* param = types.find(
                    function_type->items[1].type_id);
                CHECK(param && param->kind == rcif::TypeKind::RvalueReference);
                CHECK(reference_type_record(types, 1) == nullptr);
            } else {
                CHECK(false);
            }
        }
    }
    {
        // A reference return is now supported; verify the Function type.
        Lowered lowered = lower_source(
            "int& f() { int x = 1; return x; }\nint main() { return 0; }\n");
        if (expect_lowered(lowered, "reference return")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            const rcif::TypeRecord* function_type =
                symbols.size() > 0
                    ? types.find(symbols.symbols[0].signature_ref)
                    : nullptr;
            CHECK(function_type && function_type->kind ==
                  rcif::TypeKind::Function);
            if (function_type && function_type->items.size() == 1) {
                const rcif::TypeRecord* ret = types.find(
                    function_type->items[0].type_id);
                CHECK(ret && ret->kind == rcif::TypeKind::Reference);
            } else {
                CHECK(false);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int f(int x) { return x; }\n"
            "int main() { int(int)* p = &f; return 0; }\n");
        expect_lowered(lowered, "function pointer local");
    }
    {
        Lowered lowered = lower_source(
            "int f(int x) { return x; }\n"
            "int take(int(int)* p) { return 0; }\n"
            "int main() { return 0; }\n");
        expect_lowered(lowered, "function pointer parameter");
    }
    {
        Lowered lowered = lower_source(
            "int f(int x) { return x; }\n"
            "int(int)* give() { return &f; }\n"
            "int main() { return 0; }\n");
        expect_lowered(lowered, "function pointer return");
    }
    {
        Lowered lowered = lower_source(
            "struct S { int(int)* fp; }\n"
            "int main() { S s; return 0; }\n");
        expect_lowered(lowered, "struct with function pointer field used");
    }
    {
        Lowered lowered = lower_source(
            "int f(int x) { return x; }\nint main() { f; return 0; }\n");
        expect_lowered(lowered, "function value expression");
    }
    {
        Lowered lowered = lower_source(
            "int f(int x) { return x; }\nint main() { &f; return 0; }\n");
        expect_lowered(lowered, "address of function");
    }
    // M0 §2: void* is not dereferenceable and does not support indexing.
    // The checker rejects both before lowering now.
    expect_compile_rejected(
        "void pointer dereference",
        "int main() { int x = 1; void* p = &x; *p; return 0; }\n",
        "E_SEMA_DEREF_TYPE");
    expect_compile_rejected(
        "void pointer indexing",
        "int main() { int x = 1; void* p = &x; p[0]; return 0; }\n",
        "E_SEMA_INDEX_BASE");
    // M8: void-element arrays (including through a pointer to array) are
    // rejected by the checker before lowering.
    expect_compile_rejected(
        "pointer to void array",
        "int main() { void[2]* p = nullptr; return 0; }\n",
        "E_SEMA_ARRAY_ELEMENT");
    {
        Lowered lowered = lower_source(
            "int main() { int x = 1; int* p = &x; int y = (*p = 2); return y; }\n");
        expect_lowered(lowered, "pointer deref assignment used as an expression");
    }
    {
        Lowered lowered = lower_source(
            "struct S { int x; }\n"
            "int main() { S s; S* p = &s; int y = (p->x = 2); return y; }\n");
        expect_lowered(lowered, "pointer member assignment used as an expression");
    }
    {
        Lowered lowered = lower_source(
            "int main() { int x = 1; int* p = &x; int y = (p[0] = 2); return y; }\n");
        expect_lowered(lowered, "pointer index assignment used as an expression");
    }
}

void test_pointer_lowering_guards() {
    {
        // RC-EXP-04 supports pointer + / - with an integral offset, but a
        // hand-built Program must never make the lowering emit an arithmetic
        // opcode for an unsupported pointer shape (here pointer * int).
        auto pointer_type = rc::makePointer(rc::makeScalar(rc::TypeKind::Int));
        auto int_type = rc::makeScalar(rc::TypeKind::Int);
        auto name = std::make_shared<rc::Expr>();
        name->kind = rc::ExprKind::Name;
        name->name = "p";
        name->type = pointer_type;
        auto one = std::make_shared<rc::Expr>();
        one->kind = rc::ExprKind::IntLiteral;
        one->int_value = 1;
        one->type = int_type;
        auto sum = std::make_shared<rc::Expr>();
        sum->kind = rc::ExprKind::Binary;
        sum->op = "*";
        sum->lhs = name;
        sum->rhs = one;
        sum->type = pointer_type; // pretend the checker permitted pointer arithmetic
        auto ret = std::make_shared<rc::Stmt>();
        ret->kind = rc::StmtKind::Return;
        ret->expr = sum;
        rc::Program program = manual_main_program(
            {manual_local_decl(pointer_type, "p"), ret});
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(!rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(!diagnostics.entries().empty());
        if (!diagnostics.entries().empty()) {
            CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
        }
    }
    {
        // `null` is the ordinary zero value, never a pointer. It cannot
        // initialize a pointer even though the checker normally rejects it.
        auto pointer_type = rc::makePointer(rc::makeScalar(rc::TypeKind::Int));
        auto null_expr = std::make_shared<rc::Expr>();
        null_expr->kind = rc::ExprKind::NullLiteral;
        null_expr->null_value = true;
        null_expr->type = rc::makeNullType();
        rc::Program program = manual_main_program(
            {manual_local_decl(pointer_type, "p", null_expr)});
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(!rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(!diagnostics.entries().empty());
        if (!diagnostics.entries().empty()) {
            CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
        }
    }
    {
        // Array ABI remains rejected: an array parameter is not a scalar or
        // pointer parameter.
        rc::Program program = manual_main_program({});
        auto& function = program.declarations[0].function;
        rc::Param param;
        param.type = rc::makeArray(rc::makeScalar(rc::TypeKind::Int), 2);
        param.name = "a";
        function->params.push_back(param);
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(!rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(!diagnostics.entries().empty());
        if (!diagnostics.entries().empty()) {
            CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
        }
    }
    {
        // Array ABI remains rejected for a return type as well.
        rc::Program program = manual_main_program({});
        program.declarations[0].function->return_type =
            rc::makeArray(rc::makeScalar(rc::TypeKind::Int), 2);
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(!rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(!diagnostics.entries().empty());
        if (!diagnostics.entries().empty()) {
            CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
        }
    }
    {
        // A by-value self-containment cycle is still rejected; only a pointer
        // may break a recursive struct cycle.
        auto struct_decl = std::make_shared<rc::StructDecl>();
        struct_decl->name = "Self";
        struct_decl->complete = true;
        rc::Field field;
        field.type = rc::makeStructType("Self");
        field.name = "self";
        struct_decl->fields.push_back(field);
        rc::TopDecl top;
        top.kind = rc::TopKind::Struct;
        top.struct_decl = struct_decl;
        rc::Program program = manual_main_program(
            {manual_local_decl(rc::makeStructType("Self"), "s")});
        program.declarations.push_back(top);
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(!rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(!diagnostics.entries().empty());
        if (!diagnostics.entries().empty()) {
            CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
        }
    }
    {
        // A global pointer with a zero literal initializer is accepted as
        // GlobalInitKind::Zero. The checker normally rejects integer zero for a
        // pointer, so this is the documented hand-built zero-initializer path.
        auto variable = std::make_shared<rc::VariableDecl>();
        variable->type = rc::makePointer(rc::makeScalar(rc::TypeKind::Int));
        variable->name = "gp";
        auto zero = std::make_shared<rc::Expr>();
        zero->kind = rc::ExprKind::IntLiteral;
        zero->int_value = 0;
        zero->type = rc::makeScalar(rc::TypeKind::Int);
        variable->init = zero;
        rc::TopDecl top;
        top.kind = rc::TopKind::Variable;
        top.variable = variable;
        rc::Program program = manual_main_program({});
        program.declarations.push_back(top);
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(file.globals().size() == 1);
        if (file.globals().size() == 1) {
            CHECK(file.globals().globals[0].init_kind ==
                  rcif::GlobalInitKind::Zero);
            CHECK(file.globals().globals[0].init_ref == 0);
        }
    }
    {
        // A pointer type node's own const flag is preserved in its TYPES
        // record (the parser cannot spell this today, but hand-built Programs
        // still go through the same interning path).
        auto pointer_type = rc::makePointer(rc::makeScalar(rc::TypeKind::Int));
        pointer_type->is_const = true;
        rc::Program program = manual_main_program(
            {manual_local_decl(pointer_type, "p")});
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        const rcif::TypeTable types = file.types();
        const rcif::TypeRecord* const_pointer =
            pointer_type_record(types, 1, rcif::kTypeFlagConst);
        CHECK(const_pointer != nullptr);
        CHECK(const_pointer && const_pointer->base_type_id == 1);
    }
}

void test_lowering_rejects_nested_arrays_and_array_copies() {
    {
        // M0 permits at most one array dimension. The parser rejects
        // multi-dimensional arrays, so exercise the lowering guard directly.
        rc::Program program = manual_main_program(
            {manual_local_decl(
                rc::makeArray(rc::makeArray(rc::makeScalar(rc::TypeKind::Int), 2),
                              2),
                "a")});
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(!rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(!diagnostics.entries().empty());
        if (!diagnostics.entries().empty()) {
            CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
        }
    }
    {
        // A whole-array initializer expression is rejected by the lowering
        // even though the checker normally rejects it first.
        auto array_type = rc::makeArray(rc::makeScalar(rc::TypeKind::Int), 2);
        auto initializer = std::make_shared<rc::Expr>();
        initializer->kind = rc::ExprKind::Name;
        initializer->name = "a";
        initializer->type = array_type;
        rc::Program program = manual_main_program(
            {manual_local_decl(array_type, "a"),
             manual_local_decl(array_type, "b", initializer)});
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(!rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(!diagnostics.entries().empty());
        if (!diagnostics.entries().empty()) {
            CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
        }
    }
}

// ---------------------------------------------------------------------------
// Global variable rejections
// ---------------------------------------------------------------------------

void test_global_runtime_initialization() {
    const auto expect_runtime = [](const Lowered& lowered, const char* name) {
        if (!expect_lowered(lowered, name)) return;
        const rcif::GlobalTable globals = lowered.parsed.globals();
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(!globals.globals.empty());
        if (!globals.globals.empty()) {
            CHECK(globals.globals.back().init_kind ==
                  rcif::GlobalInitKind::Function);
            CHECK(globals.globals.back().init_ref ==
                  static_cast<std::uint64_t>(module.functions.size()));
        }
    };
    {
        Lowered lowered = lower_source(
            "int[2] ga = {1, 2};\nint main() { return ga[0]; }\n");
        expect_runtime(lowered, "array global non-zero initializer");
    }
    {
        Lowered lowered = lower_source(
            "int[2] ga = {0, 1};\nint main() { return ga[0]; }\n");
        expect_runtime(lowered, "array global partial non-zero initializer");
    }
    {
        Lowered lowered = lower_source(
            "int g = 1 + 2; int main() { return g; }");
        expect_runtime(lowered, "global binary initializer");
    }
    {
        Lowered lowered = lower_source(
            "int a = 1;\nint b = a;\nint main() { return b; }\n");
        if (expect_lowered(lowered, "global name initializer")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            CHECK(globals.globals.size() == 2);
            if (globals.globals.size() == 2) {
                CHECK(globals.globals[0].init_kind ==
                      rcif::GlobalInitKind::Const);
                CHECK(globals.globals[1].init_kind ==
                      rcif::GlobalInitKind::Function);
                CHECK(globals.globals[1].init_ref == 2);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int f() { return 1; }\nint g = f();\nint main() { return g; }\n");
        if (expect_lowered(lowered, "global call initializer")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(globals.globals.size() == 1);
            if (globals.globals.size() == 1) {
                CHECK(globals.globals[0].init_kind ==
                      rcif::GlobalInitKind::Function);
                CHECK(globals.globals[0].init_ref == 3);
            }
            CHECK(module.functions.size() == 3);
        }
    }
    {
        Lowered lowered = lower_source(
            "int g = (int)1; int main() { return g; }");
        expect_runtime(lowered, "global cast initializer");
    }
    {
        // `null` is the ordinary zero value: as a scalar global initializer it
        // becomes a zero constant of the checker-resolved target type.
        Lowered lowered = lower_source(
            "bool g = null; int main() { return 0; }");
        if (expect_lowered(lowered, "global null initializer")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            CHECK(globals.globals.size() == 1);
            if (globals.globals.size() == 1) {
                CHECK(globals.globals[0].init_kind ==
                      rcif::GlobalInitKind::Const);
            }
        }
    }
    {
        // A nonconstant initializer nested inside a supported unary operator
        // now runs in the hidden init function.
        Lowered lowered = lower_source(
            "int a = 1;\nint b = -a;\nint main() { return b; }\n");
        if (expect_lowered(lowered, "nested nonconstant global initializer")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            CHECK(globals.globals.size() == 2);
            if (globals.globals.size() == 2) {
                CHECK(globals.globals[1].init_kind ==
                      rcif::GlobalInitKind::Function);
                CHECK(globals.globals[1].init_ref == 2);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Rejections
// ---------------------------------------------------------------------------

void test_composite_rejections() {
    {
        Lowered lowered = lower_source(
            "struct S { int a; }\n"
            "S g = { 1 };\n"
            "int main() { return 0; }\n");
        if (expect_lowered(lowered, "struct global initializer")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            CHECK(globals.globals.size() == 1);
            if (globals.globals.size() == 1) {
                CHECK(globals.globals[0].init_kind ==
                      rcif::GlobalInitKind::Function);
            }
        }
    }
    {
        // An all-zero struct initializer list is representable as Zero and
        // does not create the hidden init function.
        Lowered lowered = lower_source(
            "struct S { int a; }\n"
            "S g = { };\n"
            "int main() { return 0; }\n");
        if (expect_lowered(lowered, "struct global empty initializer list")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(globals.globals.size() == 1);
            if (globals.globals.size() == 1) {
                CHECK(globals.globals[0].init_kind ==
                      rcif::GlobalInitKind::Zero);
                CHECK(globals.globals[0].init_ref == 0);
            }
            CHECK(module.functions.size() == 1);
        }
    }
    {
        // Struct-by-value ABI: parameters and returns are now representable.
        Lowered lowered = lower_source(
            "struct S { int a; }\n"
            "int take(S s) { return s.a; }\n"
            "int main() { return 0; }\n");
        expect_lowered(lowered, "struct parameter");
    }
    {
        Lowered lowered = lower_source(
            "struct S { int a; }\n"
            "S give() { S s; return s; }\n"
            "int main() { return 0; }\n");
        expect_lowered(lowered, "struct return");
    }
    expect_rejected("struct cast",
                    "struct S { int a; }\n"
                    "int main() { S s; S t = (S)s; return 0; }\n");
    {
        // Nominal pointer/array bases now have local storage and sizeof.
        Lowered lowered = lower_source(
            "type P int*\n"
            "int main() { P p; return 0; }\n");
        expect_lowered(lowered, "nominal with pointer base");
    }
    {
        Lowered lowered = lower_source(
            "type A int[2]\n"
            "int main() { A a; return 0; }\n");
        expect_lowered(lowered, "nominal with array base");
    }
    {
        // A nominal-scalar cast initializer now runs in the hidden init
        // function instead of being rejected.
        Lowered lowered = lower_source(
            "type U int\n"
            "U g = (U)1;\n"
            "int main() { return 0; }\n");
        if (expect_lowered(lowered, "nominal global cast initializer")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            CHECK(globals.globals.size() == 1);
            if (globals.globals.size() == 1) {
                CHECK(globals.globals[0].init_kind ==
                      rcif::GlobalInitKind::Function);
                CHECK(globals.globals[0].init_ref == 2);
            }
        }
    }
}

void test_rejections() {
    {
        // ++/-- in a for step is now lowered; the step expression is a
        // discarded postfix update.
        Lowered lowered = lower_source(
            "int main() { for (int i = 0; i < 1; i++) { } return 0; }");
        expect_lowered(lowered, "increment in for step");
    }
    {
        // A reference local is now supported (it binds x's address and the
        // return reads the target through it).
        Lowered lowered = lower_source(
            "int main() { int x = 1; int& r = x; return r; }");
        if (expect_lowered(lowered, "reference local")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                CHECK(module.functions[0].local_count == 2);
                CHECK(count_opcode(module.functions[0], rcif::Opcode::Load) ==
                      1);
            }
        }
    }
    // M8: void-element arrays are rejected by the checker before lowering.
    expect_compile_rejected("array of void elements",
                            "int main() { void[2] v; return 0; }",
                            "E_SEMA_ARRAY_ELEMENT");
    {
        Lowered lowered = lower_source(
            "int main() { int[2] a; int x = (a[0] = 1); return x; }");
        expect_lowered(lowered, "array element assignment used as an expression");
    }
    expect_rejected(
        "call to declaration without definition",
        "int f(int x); int main() { return f(1); }");
    {
        // M0 F1: fallthrough is lowered to the reachable UNREACHABLE trap
        // (E_RUNTIME_NO_RETURN at run time), not rejected at compile time.
        Lowered lowered =
            lower_source("int f() { } int main() { return 0; }");
        expect_lowered(lowered, "non-void function fallthrough");
    }

    // The remaining M0 expression/statement forms are now lowered. They have
    // dedicated positive tests below; keep a simple smoke check here so this
    // function still covers the former rejection list in one place.
    const char* supported[] = {
        "int main() { print(1); return 0; }",
        "int main() { unsigned long s = sizeof(int); return 0; }",
        "int main() { bool b = null; return 0; }",
        "int main() { return true ? 1 : 2; }",
        "bool both(bool a, bool b) { return a && b; } int main() { return 0; }",
        "bool either(bool a, bool b) { return a || b; } int main() { return 0; }",
        "int main() { int x = 0; x += 1; return x; }",
        "int main() { int x = 0; x++; return x; }",
        "int main() { exit(0); }",
        "int f(int a = true ? 1 : 2) { return a; } int main() { return f(); }",
        "int main() {\n  int x = 1;\n  x += 1;\n  return 0;\n}\n",
    };
    for (const char* source : supported) {
        Lowered lowered = lower_source(source);
        expect_lowered(lowered, "newly supported M0 form");
    }
}

// ---------------------------------------------------------------------------
// M0 ternary, short-circuit logical operators, compound assignment,
// increment/decrement, sizeof, null zero, exit and host imports
// ---------------------------------------------------------------------------

void test_ternary_lowering() {
    {
        Lowered lowered = lower_source(
            "int main() { int x = true ? 10 : 20; return x; }");
        if (expect_lowered(lowered, "ternary basic")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(function.local_count == 2);
                CHECK(function.blocks.size() == 4);
                CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 2));
                CHECK(ends_with_br(block_with_id(function, 1), 3));
                CHECK(ends_with_br(block_with_id(function, 2), 3));
                CHECK(ends_with_opcode(block_with_id(function, 3),
                                       rcif::Opcode::Ret));
                CHECK(count_opcode(function, rcif::Opcode::CondBr) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Land) == 0);
                CHECK(count_opcode(function, rcif::Opcode::Lor) == 0);
                CHECK(all_blocks_terminated(function));
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { long l = 2; long x = true ? 1 : l; return (int)x; }");
        if (expect_lowered(lowered, "ternary branch conversion")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(function.local_count == 3);
                CHECK(function.blocks.size() == 4);
                CHECK(has_opcode(block_with_id(function, 1),
                                 rcif::Opcode::Cast));
                CHECK(!has_opcode(block_with_id(function, 2),
                                  rcif::Opcode::Cast));
                CHECK(all_blocks_terminated(function));
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "struct S { int a; } "
            "int main() { S a = {1}; S b = {2}; S c = true ? a : b; "
            "return c.a; }");
        if (expect_lowered(lowered, "ternary struct result")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(function.local_count == 4);
                CHECK(function.blocks.size() == 4);
                CHECK(count_opcode(function, rcif::Opcode::CondBr) == 1);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { int x = 1; int* p = &x; "
            "int* q = true ? p : nullptr; "
            "return (q == nullptr) ? 0 : 1; }");
        if (expect_lowered(lowered, "ternary pointer result")) {
            CHECK(has_const_kind(lowered.parsed.constants(),
                                 rcif::ConstKind::Null));
        }
    }
}

void test_logical_short_circuit_lowering() {
    {
        Lowered lowered = lower_source(
            "bool both(bool a, bool b) { return a && b; } "
            "int main() { return 0; }");
        if (expect_lowered(lowered, "short-circuit and")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                const rcif::Function& function = module.functions[0];
                CHECK(function.local_count == 3);
                CHECK(function.blocks.size() == 3);
                CHECK(ends_with_cond_br(block_with_id(function, 0), 1, 2));
                CHECK(ends_with_br(block_with_id(function, 1), 2));
                CHECK(ends_with_opcode(block_with_id(function, 2),
                                       rcif::Opcode::Ret));
                CHECK(count_opcode(function, rcif::Opcode::Land) == 0);
                CHECK(count_opcode(function, rcif::Opcode::Lor) == 0);
                CHECK(count_opcode(function, rcif::Opcode::CondBr) == 1);
                CHECK(all_blocks_terminated(function));
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "bool either(bool a, bool b) { return a || b; } "
            "int main() { return 0; }");
        if (expect_lowered(lowered, "short-circuit or")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                const rcif::Function& function = module.functions[0];
                CHECK(function.local_count == 3);
                CHECK(function.blocks.size() == 3);
                CHECK(ends_with_cond_br(block_with_id(function, 0), 2, 1));
                CHECK(ends_with_br(block_with_id(function, 1), 2));
                CHECK(count_opcode(function, rcif::Opcode::Land) == 0);
                CHECK(count_opcode(function, rcif::Opcode::Lor) == 0);
                CHECK(all_blocks_terminated(function));
            }
        }
    }
    {
        // The rhs is only reachable from the short-circuit block: a false lhs
        // for && must not execute the call.
        Lowered lowered = lower_source(
            "bool f() { return true; } "
            "int main() { bool x = false && f(); return 0; }");
        if (expect_lowered(lowered, "short-circuit and side effect")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                const rcif::Function& main_function = module.functions[1];
                const rcif::Block* join =
                    block_with_id(main_function, 2);
                CHECK(ends_with_cond_br(block_with_id(main_function, 0), 1, 2));
                CHECK(block_with_id(main_function, 1) != nullptr &&
                      has_opcode(block_with_id(main_function, 1),
                                 rcif::Opcode::Call));
                CHECK(join != nullptr && !has_opcode(join, rcif::Opcode::Call));
                CHECK(count_opcode(main_function, rcif::Opcode::Call) == 1);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "bool f() { return true; } "
            "int main() { bool x = true || f(); return 0; }");
        if (expect_lowered(lowered, "short-circuit or side effect")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                const rcif::Function& main_function = module.functions[1];
                CHECK(ends_with_cond_br(block_with_id(main_function, 0), 2, 1));
                CHECK(block_with_id(main_function, 1) != nullptr &&
                      has_opcode(block_with_id(main_function, 1),
                                 rcif::Opcode::Call));
                CHECK(block_with_id(main_function, 2) != nullptr &&
                      !has_opcode(block_with_id(main_function, 2),
                                  rcif::Opcode::Call));
            }
        }
    }
    {
        // The checker resolves null to bool in logical contexts; the null
        // operand lowers to a false bool constant, never to a pointer.
        Lowered lowered = lower_source(
            "bool f(bool a, bool b) { return a && (null || b); } "
            "int main() { bool x = null || null; if (null) { return 1; } "
            "return 0; }");
        expect_lowered(lowered, "null-bool short circuit");
        CHECK(!has_const_kind(lowered.parsed.constants(),
                              rcif::ConstKind::Null));
    }
}

void test_compound_assignment_lowering() {
    {
        Lowered lowered = lower_source(
            "int main() { int x = 1; "
            "x += 2; x -= 3; x *= 4; x /= 5; x %= 6; "
            "x &= 7; x |= 8; x ^= 9; x <<= 1; x >>= 1; return x; }");
        if (expect_lowered(lowered, "compound assignment all operators")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(function.local_count == 21);
                CHECK(function.blocks.size() == 1);
                CHECK(count_opcode(function, rcif::Opcode::Add) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Sub) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Mul) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Div) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Mod) == 1);
                CHECK(count_opcode(function, rcif::Opcode::And) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Or) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Xor) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Shl) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Shr) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Land) == 0);
                CHECK(count_opcode(function, rcif::Opcode::Lor) == 0);
            }
        }
    }
    {
        // A reference-returning call in the lvalue chain is evaluated once.
        Lowered lowered = lower_source(
            "int g = 0; int& get() { g++; return g; } "
            "int main() { get() += 2; return 0; }");
        if (expect_lowered(lowered, "compound assignment side-effectful lvalue")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                const rcif::Function& main_function = module.functions[1];
                CHECK(count_opcode(main_function, rcif::Opcode::Call) == 1);
                CHECK(count_opcode(main_function, rcif::Opcode::Add) == 1);
                CHECK(all_blocks_terminated(main_function));
            }
        }
    }
    {
        // The index increment is part of the lvalue address chain and runs
        // once; the compound add itself is the second ADD instruction.
        Lowered lowered = lower_source(
            "int main() { int[2] a = {1, 2}; int i = 0; "
            "a[i++] += 5; return 0; }");
        if (expect_lowered(lowered, "compound assignment index side effect")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(count_opcode(function, rcif::Opcode::Add) == 2);
                CHECK(count_opcode(function, rcif::Opcode::Div) == 0);
            }
        }
    }
    {
        // M12: char += int has an int common type and is a narrowing target
        // conversion, exactly like `c = c + 2`, so the front end rejects it.
        Lowered lowered = lower_source(
            "int main() { char c = 1; c += 2; c -= 1; c *= 3; c /= 2; "
            "c %= 2; c &= 7; c |= 8; c ^= 1; c <<= 1; c >>= 1; return c; }");
        CHECK(!lowered.compile_ok);
        expect_compile_rejected(
            "compound assignment narrow target conversions",
            "int main() { char c = 1; c += 2; c -= 1; c *= 3; c /= 2; "
            "c %= 2; c &= 7; c |= 8; c ^= 1; c <<= 1; c >>= 1; return c; }",
            "E_SEMA_COMPOUND_TYPE");
    }
    {
        // Valid widening/same-width compound results still lower.
        Lowered lowered = lower_source(
            "int main() { long l = 1; l += 2; unsigned int u = 1; u += 2; "
            "double d = 1.0; d += 2.0; return (int)(l + (long)u + (long)d); }");
        expect_lowered(lowered, "compound assignment widening/same-width result");
    }
    {
        Lowered lowered = lower_source(
            "int main() { double d = 1.0; d += 2; d -= 0.5; d *= 3; "
            "d /= 2; return (int)d; }");
        if (expect_lowered(lowered, "compound assignment floating target")) {
            CHECK(has_f64_constant_value(lowered.parsed.constants(), 1.0));
        }
    }
    {
        // A floating common type has no M0 %= or bitwise compound semantics.
        expect_rejected("floating compound modulo",
                        "int main() { double d = 1.0; d %= 2; return 0; }");
    }
}

void test_incdec_lowering() {
    {
        Lowered lowered = lower_source(
            "int main() { int x = 5; int y = x++; return y; }");
        if (expect_lowered(lowered, "postfix increment value")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                // x, y, hidden address temp, hidden old-value temp.
                CHECK(module.functions[0].local_count == 4);
                CHECK(count_opcode(module.functions[0], rcif::Opcode::Add) == 1);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { int x = 5; int y = ++x; return y; }");
        if (expect_lowered(lowered, "prefix increment value")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                // x, y and the hidden address temp; prefix does not preserve
                // the old value.
                CHECK(module.functions[0].local_count == 3);
                CHECK(count_opcode(module.functions[0], rcif::Opcode::Add) == 1);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { int x = 5; x++; return 0; }");
        if (expect_lowered(lowered, "postfix increment discarded")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                // The old value is not needed, so only the address temp exists.
                CHECK(module.functions[0].local_count == 2);
                CHECK(count_opcode(module.functions[0], rcif::Opcode::Pop) == 0);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int g = 0; int& get() { g++; return g; } "
            "int main() { int x = get()++; return x; }");
        if (expect_lowered(lowered, "incdec side-effectful lvalue")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                const rcif::Function& main_function = module.functions[1];
                CHECK(count_opcode(main_function, rcif::Opcode::Call) == 1);
                CHECK(count_opcode(main_function, rcif::Opcode::Add) == 1);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { int[2] a = {1, 2}; int i = 0; "
            "a[i++]++; return 0; }");
        if (expect_lowered(lowered, "incdec index side effect")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                // One ADD for the index increment, one for the element update.
                CHECK(count_opcode(function, rcif::Opcode::Add) == 2);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "enum E { A, B } struct S { int v; } int g = 1; "
            "int main() { int x = 1; int& r = x; int[2] a = {1, 2}; "
            "int* p = &x; S s = {1}; E e = E::A; int i = 0; "
            "x++; g--; s.v++; a[i]++; (*p)++; r++; "
            "e = (E)((int)e + 1); "
            "return x + g + s.v + a[i] + (int)e; }");
        expect_lowered(lowered, "incdec all lvalue target kinds");
    }
    {
        Lowered lowered = lower_source(
            "int main() { double d = 1.0; d++; ++d; d--; return (int)d; }");
        if (expect_lowered(lowered, "incdec floating")) {
            CHECK(has_f64_constant_value(lowered.parsed.constants(), 1.0));
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { for (int i = 0; i < 2; i++) { } return 0; }");
        expect_lowered(lowered, "incdec for step");
    }
}

void test_sizeof_lowering() {
    {
        Lowered lowered = lower_source(
            "int main() { return (int)(sizeof(char) + sizeof(short) + "
            "sizeof(int) + sizeof(long) + sizeof(float) + sizeof(double) + "
            "sizeof(bool)); }");
        if (expect_lowered(lowered, "sizeof scalar types")) {
            const rcif::ConstPool constants = lowered.parsed.constants();
            CHECK(has_u64_constant_value(constants, 1));
            CHECK(has_u64_constant_value(constants, 2));
            CHECK(has_u64_constant_value(constants, 4));
            CHECK(has_u64_constant_value(constants, 8));
        }
    }
    {
        Lowered lowered = lower_source(
            "unsigned long g = sizeof(int); int main() { return 0; }");
        if (expect_lowered(lowered, "sizeof global initializer")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            CHECK(globals.globals.size() == 1);
            if (globals.globals.size() == 1) {
                CHECK(globals.globals[0].init_kind ==
                      rcif::GlobalInitKind::Const);
            }
            CHECK(has_u64_constant_value(lowered.parsed.constants(), 4));
        }
    }
    {
        Lowered lowered = lower_source(
            "enum E { A, B } int main() { return (int)sizeof(E); }");
        if (expect_lowered(lowered, "sizeof enum")) {
            CHECK(has_u64_constant_value(lowered.parsed.constants(), 4));
        }
    }
    {
        Lowered lowered = lower_source(
            "struct S { char c; int i; char d; } "
            "int main() { return (int)sizeof(S); }");
        if (expect_lowered(lowered, "sizeof padded struct")) {
            CHECK(has_u64_constant_value(lowered.parsed.constants(), 12));
        }
    }
    {
        Lowered lowered = lower_source(
            "struct T { char c; int[3] a; short s; } "
            "int main() { return (int)sizeof(T); }");
        if (expect_lowered(lowered, "sizeof struct with array field")) {
            CHECK(has_u64_constant_value(lowered.parsed.constants(), 20));
        }
    }
    {
        Lowered lowered = lower_source(
            "struct E { } int main() { return (int)sizeof(E); }");
        if (expect_lowered(lowered, "sizeof empty struct")) {
            // M0 empty-record layout: size 1 (alignment 1).
            CHECK(has_u64_constant_value(lowered.parsed.constants(), 1));
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { return (int)(sizeof(int[3]) + sizeof(int*[2])); }");
        if (expect_lowered(lowered, "sizeof arrays")) {
            const rcif::ConstPool constants = lowered.parsed.constants();
            CHECK(has_u64_constant_value(constants, 12));
            CHECK(has_u64_constant_value(constants, 16));
        }
    }
    {
        Lowered lowered = lower_source(
            "type Buffer char[16] type U char type P int* "
            "int main() { return (int)(sizeof(Buffer) + sizeof(U) + "
            "sizeof(P)); }");
        if (expect_lowered(lowered, "sizeof nominal underlying types")) {
            const rcif::ConstPool constants = lowered.parsed.constants();
            CHECK(has_u64_constant_value(constants, 16));
            CHECK(has_u64_constant_value(constants, 1));
            CHECK(has_u64_constant_value(constants, 8));
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { return (int)(sizeof(int*) + "
            "sizeof(int(int, int)*) + sizeof(int&)); }");
        if (expect_lowered(lowered, "sizeof pointer function-pointer reference")) {
            CHECK(has_u64_constant_value(lowered.parsed.constants(), 8));
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { int x = 1; unsigned long s = sizeof(x++); "
            "return (int)s; }");
        if (expect_lowered(lowered, "sizeof expression is not evaluated")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(function.local_count == 2);
                CHECK(count_opcode(function, rcif::Opcode::Add) == 0);
                CHECK(count_opcode(function, rcif::Opcode::Const) == 2);
            }
            CHECK(has_u64_constant_value(lowered.parsed.constants(), 4));
        }
    }
    {
        // Hand-built incomplete struct types are rejected with the stable
        // lowering error even when the checker is bypassed.
        rc::Program program = manual_main_program({});
        auto struct_decl = std::make_shared<rc::StructDecl>();
        struct_decl->name = "Incomplete";
        struct_decl->complete = false;
        rc::TopDecl top;
        top.kind = rc::TopKind::Struct;
        top.struct_decl = struct_decl;
        program.declarations.push_back(top);
        auto size_expr = std::make_shared<rc::Expr>();
        size_expr->kind = rc::ExprKind::Sizeof;
        size_expr->target_type = rc::makeStructType("Incomplete");
        size_expr->type = rc::makeScalar(rc::TypeKind::Long, true);
        auto ret = std::make_shared<rc::Stmt>();
        ret->kind = rc::StmtKind::Return;
        ret->expr = size_expr;
        program.declarations[0].function->body.push_back(ret);
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(!rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(!diagnostics.entries().empty());
        if (!diagnostics.entries().empty()) {
            CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
        }
    }
    {
        // sizeof of a function value type is not representable (a function
        // pointer, handled above, is 8).
        rc::Program program = manual_main_program({});
        auto size_expr = std::make_shared<rc::Expr>();
        size_expr->kind = rc::ExprKind::Sizeof;
        size_expr->target_type = rc::makeFunctionType(
            rc::makeScalar(rc::TypeKind::Int), {});
        size_expr->type = rc::makeScalar(rc::TypeKind::Long, true);
        auto ret = std::make_shared<rc::Stmt>();
        ret->kind = rc::StmtKind::Return;
        ret->expr = size_expr;
        program.declarations[0].function->body.push_back(ret);
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(!rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(!diagnostics.entries().empty());
        if (!diagnostics.entries().empty()) {
            CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
        }
    }
}

void test_null_scalar_lowering() {
    {
        Lowered lowered = lower_source(
            "int take(int x) { return x; } "
            "int main() { int i = null; bool b = null; char c = null; "
            "double d = null; i = null; i = take(null); "
            "if (null) { return 1; } "
            "bool e = null && true; bool f = !null; bool g = (null == b); "
            "return i + (int)b + (int)c + (int)d + (int)e + (int)f + "
            "(int)g; }");
        if (expect_lowered(lowered, "null scalar zero contexts")) {
            const rcif::ConstPool constants = lowered.parsed.constants();
            CHECK(!has_const_kind(constants, rcif::ConstKind::Null));
            CHECK(has_i64_constant_value(constants, 0));
            CHECK(has_f64_constant_value(constants, 0.0));
        }
    }
    {
        Lowered lowered = lower_source(
            "int f() { return null; } int main() { return f(); }");
        if (expect_lowered(lowered, "null return scalar zero")) {
            CHECK(has_i64_constant_value(lowered.parsed.constants(), 0));
        }
    }
    {
        Lowered lowered = lower_source(
            "bool g = null; int gi = null; double gd = null; "
            "int main() { return 0; }");
        if (expect_lowered(lowered, "global null scalar zero")) {
            const rcif::GlobalTable globals = lowered.parsed.globals();
            CHECK(globals.globals.size() == 3);
            if (globals.globals.size() == 3) {
                for (const rcif::Global& global : globals.globals) {
                    CHECK(global.init_kind == rcif::GlobalInitKind::Const);
                }
            }
            CHECK(has_i64_constant_value(lowered.parsed.constants(), 0));
            CHECK(has_f64_constant_value(lowered.parsed.constants(), 0.0));
        }
    }
    {
        // The checker does not admit null for enums, but a hand-built Program
        // can: null still lowers to a zero constant of the enum target type.
        auto enum_decl = std::make_shared<rc::EnumDecl>();
        enum_decl->name = "E";
        enum_decl->complete = true;
        rc::EnumMember member;
        member.name = "A";
        member.value = 0;
        enum_decl->members.push_back(member);
        rc::TopDecl enum_top;
        enum_top.kind = rc::TopKind::Enum;
        enum_top.enum_decl = enum_decl;
        auto null_expr = std::make_shared<rc::Expr>();
        null_expr->kind = rc::ExprKind::NullLiteral;
        null_expr->null_value = true;
        null_expr->type = rc::makeNullType();
        rc::Program program = manual_main_program(
            {manual_local_decl(rc::makeEnumType("E"), "e", null_expr)});
        program.declarations.push_back(enum_top);
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        if (diagnostics.entries().empty()) {
            CHECK(has_i64_constant_value(file.constants(), 0));
        }
    }
    {
        Lowered lowered = lower_source(
            "struct S { int a; } int main() { S s = null; s = null; "
            "return s.a; }");
        expect_lowered(lowered, "null struct aggregate zero");
    }
    {
        // A hand-built ternary with a null branch resolves the branch to the
        // checker-resolved scalar result type.
        rc::Program program = manual_main_program({});
        auto int_type = rc::makeScalar(rc::TypeKind::Int);
        auto bool_type = rc::makeScalar(rc::TypeKind::Bool);
        auto cond = std::make_shared<rc::Expr>();
        cond->kind = rc::ExprKind::BoolLiteral;
        cond->bool_value = true;
        cond->type = bool_type;
        auto yes = std::make_shared<rc::Expr>();
        yes->kind = rc::ExprKind::IntLiteral;
        yes->int_value = 7;
        yes->type = int_type;
        auto no = std::make_shared<rc::Expr>();
        no->kind = rc::ExprKind::NullLiteral;
        no->null_value = true;
        no->type = rc::makeNullType();
        auto ternary = std::make_shared<rc::Expr>();
        ternary->kind = rc::ExprKind::Ternary;
        ternary->lhs = cond;
        ternary->rhs = yes;
        ternary->third = no;
        ternary->type = int_type;
        auto ret = std::make_shared<rc::Stmt>();
        ret->kind = rc::StmtKind::Return;
        ret->expr = ternary;
        program.declarations[0].function->body.push_back(ret);
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        if (diagnostics.entries().empty()) {
            const rcif::IrModule module = file.ir();
            CHECK(!module.functions.empty());
        }
    }
    {
        // Keep null invalid for pointers; nullptr remains the pointer-only
        // literal. The checker normally rejects this, so exercise a hand-built
        // Program.
        auto pointer_type = rc::makePointer(rc::makeScalar(rc::TypeKind::Int));
        auto null_expr = std::make_shared<rc::Expr>();
        null_expr->kind = rc::ExprKind::NullLiteral;
        null_expr->null_value = true;
        null_expr->type = rc::makeNullType();
        rc::Program program = manual_main_program(
            {manual_local_decl(pointer_type, "p", null_expr)});
        rc::Diagnostics diagnostics;
        rcif::RcifFile file;
        CHECK(!rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics));
        CHECK(!diagnostics.entries().empty());
        if (!diagnostics.entries().empty()) {
            CHECK(diagnostics.entries().front().code == "E_LOWER_UNSUPPORTED");
        }
    }
}

void test_exit_lowering() {
    {
        Lowered lowered = lower_source(
            "int main() { exit(3); return 0; }");
        if (expect_lowered(lowered, "exit basic")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                const rcif::Block* block = block_with_id(function, 0);
                CHECK(block != nullptr);
                CHECK(has_opcode(block, rcif::Opcode::Exit));
                CHECK(ends_with_opcode(block, rcif::Opcode::Unreachable));
                if (block) {
                    const std::size_t exit_pos = opcode_position_in_block(
                        *block, rcif::Opcode::Exit);
                    const std::size_t unreachable_pos =
                        opcode_position_in_block(*block,
                                                 rcif::Opcode::Unreachable);
                    CHECK(exit_pos != static_cast<std::size_t>(-1));
                    CHECK(unreachable_pos != static_cast<std::size_t>(-1));
                    CHECK(exit_pos + 1 == unreachable_pos);
                    CHECK(block->instructions[exit_pos].type_ref == 0);
                    CHECK(block->instructions[exit_pos].operands.empty());
                }
                CHECK(count_opcode(function, rcif::Opcode::Exit) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Ret) == 0);
                CHECK(all_blocks_terminated(function));
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { if (true) { exit(1); } else { exit(2); } "
            "return 3; }");
        if (expect_lowered(lowered, "exit in branches")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(count_opcode(function, rcif::Opcode::Exit) == 2);
                CHECK(count_opcode(function, rcif::Opcode::Ret) == 0);
                CHECK(count_opcode(function, rcif::Opcode::Unreachable) == 3);
                CHECK(ends_with_opcode(block_with_id(function, 1),
                                       rcif::Opcode::Unreachable));
                CHECK(ends_with_opcode(block_with_id(function, 2),
                                       rcif::Opcode::Unreachable));
                CHECK(ends_with_opcode(block_with_id(function, 3),
                                       rcif::Opcode::Unreachable));
                CHECK(!has_i64_constant_value(lowered.parsed.constants(), 3));
                CHECK(all_blocks_terminated(function));
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { exit(0); int x = 1; return x; }");
        if (expect_lowered(lowered, "exit ignores unreachable statements")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(function.local_count == 0);
                CHECK(count_opcode(function, rcif::Opcode::AddrLocal) == 0);
                CHECK(!has_i64_constant_value(lowered.parsed.constants(), 1));
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { int i = 0; while (i < 3) { exit(1); } "
            "return 0; }");
        if (expect_lowered(lowered, "exit in loop")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(has_opcode(block_with_id(function, 2),
                                 rcif::Opcode::Exit));
                CHECK(ends_with_opcode(block_with_id(function, 2),
                                       rcif::Opcode::Unreachable));
                CHECK(ends_with_opcode(block_with_id(function, 3),
                                       rcif::Opcode::Ret));
                CHECK(count_opcode(function, rcif::Opcode::Exit) == 1);
                CHECK(all_blocks_terminated(function));
            }
        }
    }
}

void test_named_pointee_const_type_records() {
    {
        // Regression guard: a program without any const named target keeps
        // the historical TYPES ids (int = 1, struct S = 2). The const variant
        // is created lazily and never shifts these ids.
        Lowered lowered = lower_source(
            "struct S { int v; }\n"
            "int main() { S s = {1}; s.v = 2; return s.v; }\n");
        if (expect_lowered(lowered, "named type ids without const target")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::TypeRecord* int_record = types.find(1);
            CHECK(int_record && int_record->kind == rcif::TypeKind::Int);
            const rcif::TypeRecord* s_record =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "S", 0);
            CHECK(s_record != nullptr);
            if (s_record) {
                CHECK(s_record->type_id == 2);
                CHECK(s_record->flags == 0);
                CHECK(named_type_record_with_flags(
                          types, strings, rcif::TypeKind::Struct, "S",
                          rcif::kTypeFlagConst) == nullptr);
                CHECK(count_named_type_records(
                          types, strings, rcif::TypeKind::Struct, "S") == 1);
            }
        }
    }
    {
        // `const S*` points at a distinct const-qualified Struct record; the
        // non-const record keeps its old id.
        Lowered lowered = lower_source(
            "struct S { int v; }\n"
            "int main() { const S s = {1}; const S* p = &s; return p->v; }\n");
        if (expect_lowered(lowered, "const struct pointer type records")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::TypeRecord* plain =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "S", 0);
            const rcif::TypeRecord* qualified =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "S",
                                             rcif::kTypeFlagConst);
            CHECK(plain != nullptr);
            CHECK(qualified != nullptr);
            if (plain && qualified) {
                CHECK(plain->type_id == 2);
                CHECK(plain->type_id != qualified->type_id);
                CHECK(count_named_type_records(
                          types, strings, rcif::TypeKind::Struct, "S") == 2);
                CHECK(pointer_type_record(types, qualified->type_id, 0) !=
                      nullptr);
                CHECK(pointer_type_record(types, plain->type_id, 0) ==
                      nullptr);
                // The const record describes the same fields as the plain one.
                CHECK(qualified->items.size() == plain->items.size());
            }
        }
    }
    {
        // Const enum and const nominal targets also get their own records.
        Lowered lowered = lower_source(
            "enum Color { Red, Green }\n"
            "type Num int\n"
            "int main() {\n"
            "    const Color c = Color::Red;\n"
            "    const Num n = (Num)1;\n"
            "    return (int)c + (int)n;\n"
            "}\n");
        if (expect_lowered(lowered, "const enum and nominal type records")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            CHECK(named_type_record_with_flags(types, strings,
                                               rcif::TypeKind::Enum, "Color",
                                               0) != nullptr);
            CHECK(named_type_record_with_flags(types, strings,
                                               rcif::TypeKind::Enum, "Color",
                                               rcif::kTypeFlagConst) != nullptr);
            CHECK(count_named_type_records(
                      types, strings, rcif::TypeKind::Enum, "Color") == 2);
            CHECK(named_type_record_with_flags(types, strings,
                                               rcif::TypeKind::Nominal, "Num",
                                               0) != nullptr);
            CHECK(named_type_record_with_flags(types, strings,
                                               rcif::TypeKind::Nominal, "Num",
                                               rcif::kTypeFlagConst) != nullptr);
            CHECK(count_named_type_records(
                      types, strings, rcif::TypeKind::Nominal, "Num") == 2);
        }
    }
    {
        // Recursive const pointer: `struct Node { const Node* next; }` needs a
        // const Node placeholder while the non-const record is being built.
        // Both records must end up with the same field type id, and that id
        // must be the single Pointer(const Node) record.
        Lowered lowered = lower_source(
            "struct Node { int v; const Node* next; }\n"
            "int readn(const Node* n) { return n->v; }\n"
            "int main() {\n"
            "    Node n = {1, nullptr};\n"
            "    const Node c = {2, &n};\n"
            "    return readn(&c) + readn(c.next);\n"
            "}\n");
        if (expect_lowered(lowered, "recursive const Node pointer")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::TypeRecord* plain =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "Node", 0);
            const rcif::TypeRecord* qualified =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "Node",
                                             rcif::kTypeFlagConst);
            CHECK(plain != nullptr);
            CHECK(qualified != nullptr);
            if (plain && qualified) {
                CHECK(plain->type_id != qualified->type_id);
                CHECK(count_named_type_records(
                          types, strings, rcif::TypeKind::Struct, "Node") == 2);
                const rcif::TypeRecord* next_pointer =
                    pointer_type_record(types, qualified->type_id, 0);
                CHECK(next_pointer != nullptr);
                if (next_pointer) {
                    const rcif::TypeItem* plain_field =
                        struct_field_item(*plain, strings, "next");
                    const rcif::TypeItem* qualified_field =
                        struct_field_item(*qualified, strings, "next");
                    CHECK(plain_field != nullptr);
                    CHECK(qualified_field != nullptr);
                    if (plain_field && qualified_field) {
                        CHECK(plain_field->type_id == next_pointer->type_id);
                        CHECK(qualified_field->type_id == next_pointer->type_id);
                    }
                }
                // readn's parameter type is the same const Node pointer.
                const rcif::SymbolTable symbols = lowered.parsed.symbols();
                const rcif::Symbol* readn = symbol_named(
                    symbols, strings, rcif::SymbolKind::Function, "readn");
                CHECK(readn != nullptr);
                if (readn && next_pointer) {
                    const rcif::TypeRecord* signature =
                        types.find(readn->signature_ref);
                    CHECK(signature && signature->items.size() == 2);
                    if (signature && signature->items.size() == 2) {
                        CHECK(signature->items[1].type_id ==
                              next_pointer->type_id);
                    }
                }
            }
        }
    }
    {
        // Overload selection by constness: S& / const S& / S* / const S* /
        // S&& / const S&& must produce six distinct Function signatures whose
        // parameter records are the distinct reference/pointer/rvalue records.
        Lowered lowered = lower_source(
            "struct S { int v; }\n"
            "int pick(S& s) { return 1; }\n"
            "int pick(const S& s) { return 2; }\n"
            "int pick(S* p) { return 3; }\n"
            "int pick(const S* p) { return 4; }\n"
            "int pick(S&& s) { return 5; }\n"
            "int pick(const S&& s) { return 6; }\n"
            "S make() { S s = {0}; return s; }\n"
            "const S makec() { S s = {0}; return s; }\n"
            "int main() {\n"
            "    S a = {0};\n"
            "    const S b = {0};\n"
            "    return pick(a) + pick(b) + pick(&a) + pick(&b) +\n"
            "           pick(make()) + pick(makec());\n"
            "}\n");
        if (expect_lowered(lowered, "const overload signature records")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            const rcif::TypeRecord* plain =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "S", 0);
            const rcif::TypeRecord* qualified =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "S",
                                             rcif::kTypeFlagConst);
            CHECK(plain != nullptr);
            CHECK(qualified != nullptr);
            if (plain && qualified) {
                const rcif::TypeRecord* ref_plain =
                    reference_type_record(types, plain->type_id, 0);
                const rcif::TypeRecord* ref_const =
                    reference_type_record(types, qualified->type_id, 0);
                const rcif::TypeRecord* ptr_plain =
                    pointer_type_record(types, plain->type_id, 0);
                const rcif::TypeRecord* ptr_const =
                    pointer_type_record(types, qualified->type_id, 0);
                const rcif::TypeRecord* rv_plain =
                    rvalue_reference_type_record(types, plain->type_id, 0);
                const rcif::TypeRecord* rv_const =
                    rvalue_reference_type_record(types, qualified->type_id, 0);
                CHECK(ref_plain != nullptr);
                CHECK(ref_const != nullptr);
                CHECK(ptr_plain != nullptr);
                CHECK(ptr_const != nullptr);
                CHECK(rv_plain != nullptr);
                CHECK(rv_const != nullptr);
                CHECK(count_type_kind(types, rcif::TypeKind::Reference) == 2);
                CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) ==
                      2);
                const std::vector<const rcif::Symbol*> picks = symbols_named(
                    symbols, strings, rcif::SymbolKind::Function, "pick");
                CHECK(picks.size() == 6);
                std::vector<std::uint64_t> signatures;
                for (const rcif::Symbol* pick : picks) {
                    signatures.push_back(pick->signature_ref);
                }
                for (std::size_t i = 0; i < signatures.size(); ++i) {
                    for (std::size_t j = i + 1; j < signatures.size(); ++j) {
                        CHECK(signatures[i] != signatures[j]);
                    }
                }
                const std::uint64_t expected[6] = {
                    ref_plain ? ref_plain->type_id : 0,
                    ref_const ? ref_const->type_id : 0,
                    ptr_plain ? ptr_plain->type_id : 0,
                    ptr_const ? ptr_const->type_id : 0,
                    rv_plain ? rv_plain->type_id : 0,
                    rv_const ? rv_const->type_id : 0,
                };
                for (std::uint64_t expected_id : expected) {
                    CHECK(expected_id != 0);
                    std::size_t matches = 0;
                    for (std::uint64_t signature_id : signatures) {
                        const rcif::TypeRecord* signature =
                            types.find(signature_id);
                        if (!signature || signature->items.size() != 2) continue;
                        if (signature->items[1].type_id == expected_id) {
                            ++matches;
                        }
                    }
                    CHECK(matches == 1);
                }
            }
        }
    }
}

void test_rvalue_reference_struct_targets() {
    {
        // S&& parameter: the caller materializes the returned struct into a
        // hidden local temp and passes its address; the callee reads members
        // through the bound reference.
        Lowered lowered = lower_source(
            "struct S { int v; int[2] arr; }\n"
            "int take(S&& s) { return s.v + s.arr[0]; }\n"
            "S make() { S s = {3, {4, 5}}; return s; }\n"
            "int main() { return take(make()); }\n");
        if (expect_lowered(lowered, "rvalue reference struct parameter")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            const rcif::TypeRecord* s_record =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "S", 0);
            CHECK(s_record != nullptr);
            if (s_record) {
                const rcif::TypeRecord* rv =
                    rvalue_reference_type_record(types, s_record->type_id, 0);
                CHECK(rv != nullptr);
                const rcif::Symbol* take = symbol_named(
                    symbols, strings, rcif::SymbolKind::Function, "take");
                CHECK(take != nullptr);
                if (take && rv) {
                    const rcif::TypeRecord* signature =
                        types.find(take->signature_ref);
                    CHECK(signature && signature->items.size() == 2);
                    if (signature && signature->items.size() == 2) {
                        CHECK(signature->items[1].type_id == rv->type_id);
                    }
                }
            }
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 3);
            if (module.functions.size() == 3) {
                const rcif::Function& main_function = module.functions[2];
                CHECK(main_function.local_count == 1);
                // Materialize into the hidden temp: ADDR_LOCAL + STORE, then
                // ADDR_LOCAL again to pass the temporary's address.
                CHECK(count_opcode(main_function, rcif::Opcode::AddrLocal) ==
                      2);
                CHECK(count_opcode(main_function, rcif::Opcode::Store) == 1);
                CHECK(count_opcode(main_function, rcif::Opcode::Call) == 2);
            }
        }
    }
    {
        // const S&& parameter and S&& / const S&& returns all lower.
        Lowered lowered = lower_source(
            "struct S { int v; }\n"
            "S make() { S s = {9}; return s; }\n"
            "const S makec() { S s = {8}; return s; }\n"
            "int take(S&& s) { return s.v; }\n"
            "int takec(const S&& s) { return s.v; }\n"
            "S&& pass() { return make(); }\n"
            "const S&& passc() { return makec(); }\n"
            "int main() {\n"
            "    S&&() g = pass;\n"
            "    const S&&() gc = passc;\n"
            "    return take(make()) + takec(makec()) + g().v + gc().v;\n"
            "}\n");
        if (expect_lowered(lowered, "rvalue reference struct returns")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            const rcif::TypeRecord* plain =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "S", 0);
            const rcif::TypeRecord* qualified =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "S",
                                             rcif::kTypeFlagConst);
            CHECK(plain != nullptr);
            CHECK(qualified != nullptr);
            if (plain && qualified) {
                const rcif::TypeRecord* rv_plain =
                    rvalue_reference_type_record(types, plain->type_id, 0);
                const rcif::TypeRecord* rv_const =
                    rvalue_reference_type_record(types, qualified->type_id, 0);
                CHECK(rv_plain != nullptr);
                CHECK(rv_const != nullptr);
                CHECK(count_type_kind(types, rcif::TypeKind::RvalueReference) ==
                      2);
                const rcif::Symbol* pass = symbol_named(
                    symbols, strings, rcif::SymbolKind::Function, "pass");
                const rcif::Symbol* passc = symbol_named(
                    symbols, strings, rcif::SymbolKind::Function, "passc");
                CHECK(pass != nullptr);
                CHECK(passc != nullptr);
                if (pass && passc && rv_plain && rv_const) {
                    const rcif::TypeRecord* pass_sig =
                        types.find(pass->signature_ref);
                    const rcif::TypeRecord* passc_sig =
                        types.find(passc->signature_ref);
                    CHECK(pass_sig && pass_sig->items.size() == 1);
                    CHECK(passc_sig && passc_sig->items.size() == 1);
                    if (pass_sig && pass_sig->items.size() == 1) {
                        CHECK(pass_sig->items[0].type_id == rv_plain->type_id);
                    }
                    if (passc_sig && passc_sig->items.size() == 1) {
                        CHECK(passc_sig->items[0].type_id == rv_const->type_id);
                    }
                }
            }
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(count_opcode(module.functions[0], rcif::Opcode::Ret) >= 1);
        }
    }
    {
        // Multiple rvalue-reference arguments each get their own hidden temp.
        Lowered lowered = lower_source(
            "struct S { int v; }\n"
            "int sum(S&& a, const S&& b) { return a.v + b.v; }\n"
            "S make() { S s = {3}; return s; }\n"
            "const S makec() { S s = {4}; return s; }\n"
            "int main() { return sum(make(), makec()); }\n");
        if (expect_lowered(lowered, "rvalue reference struct multiple args")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            const rcif::Symbol* sum = symbol_named(
                symbols, strings, rcif::SymbolKind::Function, "sum");
            CHECK(sum != nullptr);
            if (sum) {
                const rcif::TypeRecord* signature =
                    types.find(sum->signature_ref);
                CHECK(signature && signature->items.size() == 3);
                if (signature && signature->items.size() == 3) {
                    const rcif::TypeRecord* first =
                        types.find(signature->items[1].type_id);
                    const rcif::TypeRecord* second =
                        types.find(signature->items[2].type_id);
                    CHECK(first &&
                          first->kind == rcif::TypeKind::RvalueReference);
                    CHECK(second &&
                          second->kind == rcif::TypeKind::RvalueReference);
                    if (first && second) {
                        CHECK(first->base_type_id != second->base_type_id);
                    }
                }
            }
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 4);
            if (module.functions.size() == 4) {
                const rcif::Function& main_function = module.functions[3];
                CHECK(main_function.local_count == 2);
                // Two hidden temps: two ADDR_LOCAL+STORE pairs plus the two
                // ADDR_LOCAL address pushes.
                CHECK(count_opcode(main_function, rcif::Opcode::AddrLocal) ==
                      4);
                CHECK(count_opcode(main_function, rcif::Opcode::Store) == 2);
            }
        }
    }
    {
        // Function-value signatures with RvalueReference(Struct) parameters
        // and returns: direct values, pointers and function-value parameters.
        Lowered lowered = lower_source(
            "struct S { int v; }\n"
            "int take(S&& s) { return s.v; }\n"
            "int takec(const S&& s) { return s.v + 100; }\n"
            "S make() { S s = {9}; return s; }\n"
            "const S makec() { S s = {8}; return s; }\n"
            "int apply(int(S&&) f) { return f(make()); }\n"
            "int applyc(int(const S&&) f) { return f(makec()); }\n"
            "int main() {\n"
            "    int(S&&) g = take;\n"
            "    int(const S&&) gc = takec;\n"
            "    int(S&&)* p = &take;\n"
            "    return g(make()) + (*p)(make()) + apply(take) +\n"
            "           gc(makec()) + applyc(takec);\n"
            "}\n");
        if (expect_lowered(lowered, "rvalue reference struct function values")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            const rcif::TypeRecord* plain =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "S", 0);
            const rcif::TypeRecord* qualified =
                named_type_record_with_flags(types, strings,
                                             rcif::TypeKind::Struct, "S",
                                             rcif::kTypeFlagConst);
            CHECK(plain != nullptr);
            CHECK(qualified != nullptr);
            if (plain && qualified) {
                const rcif::TypeRecord* rv_plain =
                    rvalue_reference_type_record(types, plain->type_id, 0);
                const rcif::TypeRecord* rv_const =
                    rvalue_reference_type_record(types, qualified->type_id, 0);
                CHECK(rv_plain != nullptr);
                CHECK(rv_const != nullptr);
                const rcif::Symbol* apply = symbol_named(
                    symbols, strings, rcif::SymbolKind::Function, "apply");
                const rcif::Symbol* applyc = symbol_named(
                    symbols, strings, rcif::SymbolKind::Function, "applyc");
                CHECK(apply != nullptr);
                CHECK(applyc != nullptr);
                if (apply && applyc && rv_plain && rv_const) {
                    const rcif::TypeRecord* apply_sig =
                        types.find(apply->signature_ref);
                    CHECK(apply_sig && apply_sig->items.size() == 2);
                    if (apply_sig && apply_sig->items.size() == 2) {
                        const rcif::TypeRecord* function_param =
                            types.find(apply_sig->items[1].type_id);
                        CHECK(function_param &&
                              function_param->kind ==
                                  rcif::TypeKind::Function);
                        if (function_param &&
                            function_param->items.size() == 2) {
                            CHECK(function_param->items[1].type_id ==
                                  rv_plain->type_id);
                        }
                    }
                    const rcif::TypeRecord* applyc_sig =
                        types.find(applyc->signature_ref);
                    CHECK(applyc_sig && applyc_sig->items.size() == 2);
                    if (applyc_sig && applyc_sig->items.size() == 2) {
                        const rcif::TypeRecord* function_param =
                            types.find(applyc_sig->items[1].type_id);
                        CHECK(function_param &&
                              function_param->kind ==
                                  rcif::TypeKind::Function);
                        if (function_param &&
                            function_param->items.size() == 2) {
                            CHECK(function_param->items[1].type_id ==
                                  rv_const->type_id);
                        }
                    }
                }
            }
            const rcif::IrModule module = lowered.parsed.ir();
            const rcif::Function& main_function = module.functions.back();
            CHECK(count_opcode(main_function, rcif::Opcode::LoadFunc) >= 3);
            CHECK(count_opcode(main_function, rcif::Opcode::CallIndirect) >= 1);
        }
    }
}

void test_host_import_lowering() {
    {
        Lowered lowered = lower_source(
            "int main() { print(1); return 0; }");
        if (expect_lowered(lowered, "host print call")) {
            const rcif::RcifFile& file = lowered.parsed;
            const rcif::ImportTable imports = file.imports();
            CHECK(imports.imports.size() == 1);
            if (imports.imports.size() == 1) {
                const rcif::Import& import = imports.imports[0];
                CHECK(import.import_id == 1);
                CHECK(import.kind == 0);
                CHECK(import.flags == 0);
                const rcif::StringTable strings = file.strings();
                CHECK(import.name_ref < strings.size());
                CHECK(import.provider_ref < strings.size());
                if (import.name_ref < strings.size()) {
                    CHECK(strings.at(static_cast<std::uint32_t>(import.name_ref)) ==
                          "print");
                }
                if (import.provider_ref < strings.size()) {
                    CHECK(strings.at(static_cast<std::uint32_t>(
                                         import.provider_ref)) == "host");
                }
                const rcif::TypeTable types = file.types();
                const rcif::TypeRecord* signature =
                    types.find(import.signature_ref);
                CHECK(signature != nullptr);
                if (signature) {
                    CHECK(signature->kind == rcif::TypeKind::Function);
                    CHECK(signature->items.size() == 2);
                    if (signature->items.size() == 2) {
                        CHECK(signature->items[0].role ==
                              rcif::TypeItemRole::Return);
                        CHECK(signature->items[1].role ==
                              rcif::TypeItemRole::Parameter);
                    }
                }
            }
            CHECK(file.depends().empty());
            CHECK(strings_contain(file.strings(), "print"));
            CHECK(strings_contain(file.strings(), "host"));
            const rcif::IrModule module = file.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(count_opcode(function, rcif::Opcode::CallNative) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Pop) == 1);
                const rcif::Block* block = block_with_id(function, 0);
                if (block) {
                    const std::size_t pos =
                        opcode_position_in_block(*block,
                                                 rcif::Opcode::CallNative);
                    CHECK(pos != static_cast<std::size_t>(-1));
                    if (pos != static_cast<std::size_t>(-1)) {
                        const rcif::Instruction& call =
                            block->instructions[pos];
                        CHECK(call.operands.size() == 1);
                        if (call.operands.size() == 1) {
                            CHECK(call.operands[0].kind ==
                                  rcif::OperandKind::ImportId);
                            CHECK(call.operands[0].value == 1);
                        }
                    }
                }
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { int x = print(7); return x; }");
        if (expect_lowered(lowered, "host call as value")) {
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                const rcif::Function& function = module.functions[0];
                CHECK(count_opcode(function, rcif::Opcode::CallNative) == 1);
                CHECK(count_opcode(function, rcif::Opcode::Pop) == 0);
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int main() { print(1); print(2); return 0; }");
        if (expect_lowered(lowered, "host import deduplication")) {
            CHECK(lowered.parsed.imports().imports.size() == 1);
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                CHECK(count_opcode(module.functions[0],
                                   rcif::Opcode::CallNative) == 2);
            }
        }
    }
    {
        // sizeof never evaluates its operand, so a host call inside sizeof
        // creates no import and no CALL_NATIVE.
        Lowered lowered = lower_source(
            "int main() { unsigned long s = sizeof(print(1)); "
            "return (int)s; }");
        if (expect_lowered(lowered, "host call inside sizeof")) {
            CHECK(lowered.parsed.imports().imports.empty());
            CHECK(!strings_contain(lowered.parsed.strings(), "host"));
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 1);
            if (module.functions.size() == 1) {
                CHECK(count_opcode(module.functions[0],
                                   rcif::Opcode::CallNative) == 0);
            }
            CHECK(has_u64_constant_value(lowered.parsed.constants(), 4));
        }
    }
    {
        // Multiple host functions use the HostTable signatures, first-use
        // import ids starting at 1 and stable provider/name strings.
        rc::HostTable hosts;
        rc::HostFunction emit;
        emit.name = "emit";
        emit.return_type = rc::makeScalar(rc::TypeKind::Void);
        emit.param_types.push_back(rc::makeScalar(rc::TypeKind::Int));
        hosts.push_back(emit);
        rc::HostFunction twice;
        twice.name = "twice";
        twice.return_type = rc::makeScalar(rc::TypeKind::Int);
        twice.param_types.push_back(rc::makeScalar(rc::TypeKind::Int));
        hosts.push_back(twice);
        Lowered lowered = lower_source_with_hosts(
            "int main() { emit(1); int x = twice(2); return x; }", hosts);
        if (expect_lowered(lowered, "custom host imports")) {
            const rcif::ImportTable imports = lowered.parsed.imports();
            CHECK(imports.imports.size() == 2);
            const rcif::StringTable strings = lowered.parsed.strings();
            CHECK(strings_contain(strings, "emit"));
            CHECK(strings_contain(strings, "twice"));
            CHECK(strings_contain(strings, "host"));
            if (imports.imports.size() == 2) {
                CHECK(imports.imports[0].import_id == 1);
                CHECK(imports.imports[1].import_id == 2);
                CHECK(imports.imports[0].kind == 0);
                CHECK(imports.imports[1].kind == 0);
                CHECK(imports.imports[0].flags == 0);
                CHECK(imports.imports[1].flags == 0);
                CHECK(imports.imports[0].name_ref < strings.size());
                CHECK(imports.imports[1].name_ref < strings.size());
                if (imports.imports[0].name_ref < strings.size()) {
                    CHECK(strings.at(static_cast<std::uint32_t>(
                                         imports.imports[0].name_ref)) == "emit");
                }
                if (imports.imports[1].name_ref < strings.size()) {
                    CHECK(strings.at(static_cast<std::uint32_t>(
                                         imports.imports[1].name_ref)) == "twice");
                }
                // emit returns void: its CALL_NATIVE has type_ref 0.
                const rcif::IrModule module = lowered.parsed.ir();
                CHECK(module.functions.size() == 1);
                if (module.functions.size() == 1) {
                    const rcif::Function& function = module.functions[0];
                    CHECK(count_opcode(function, rcif::Opcode::CallNative) == 2);
                    const rcif::Block* block = block_with_id(function, 0);
                    if (block) {
                        const std::size_t pos = opcode_position_in_block(
                            *block, rcif::Opcode::CallNative);
                        CHECK(pos != static_cast<std::size_t>(-1));
                        if (pos != static_cast<std::size_t>(-1)) {
                            CHECK(block->instructions[pos].type_ref == 0);
                        }
                    }
                }
            }
        }
    }
    {
        // Lowering the same source twice with the same HostTable produces the
        // same imports (deterministic ids and signature references).
        rc::HostTable hosts;
        rc::HostFunction emit;
        emit.name = "emit";
        emit.return_type = rc::makeScalar(rc::TypeKind::Void);
        emit.param_types.push_back(rc::makeScalar(rc::TypeKind::Int));
        hosts.push_back(emit);
        Lowered first = lower_source_with_hosts(
            "int main() { emit(1); emit(2); return 0; }", hosts);
        Lowered second = lower_source_with_hosts(
            "int main() { emit(1); emit(2); return 0; }", hosts);
        if (expect_lowered(first, "deterministic host imports first") &&
            expect_lowered(second, "deterministic host imports second")) {
            const rcif::ImportTable a = first.parsed.imports();
            const rcif::ImportTable b = second.parsed.imports();
            CHECK(a.imports.size() == 1);
            CHECK(b.imports.size() == 1);
            if (a.imports.size() == 1 && b.imports.size() == 1) {
                CHECK(a.imports[0].import_id == b.imports[0].import_id);
                CHECK(a.imports[0].name_ref == b.imports[0].name_ref);
                CHECK(a.imports[0].provider_ref == b.imports[0].provider_ref);
                CHECK(a.imports[0].signature_ref == b.imports[0].signature_ref);
            }
        }
    }
    {
        // Host function values (M0 surface): `print` used as a function value
        // lowers to a synthesized hidden wrapper function whose body is the
        // direct CALL_NATIVE. The wrapper gets a real symbol so LoadFunc can
        // take its code address; no new import kind/opcode is introduced.
        Lowered lowered = lower_source(
            "int main() { int(int) f = print; int r = f(3); return r; }\n");
        if (expect_lowered(lowered, "host function value wrapper")) {
            const rcif::ImportTable imports = lowered.parsed.imports();
            CHECK(imports.imports.size() == 1);
            if (imports.imports.size() == 1) {
                CHECK(imports.imports[0].import_id == 1);
                CHECK(imports.imports[0].kind == 0);
            }
            const rcif::StringTable strings = lowered.parsed.strings();
            CHECK(strings_contain(strings, "print"));
            CHECK(strings_contain(strings, "$host$value$print"));
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            CHECK(symbols.size() == 2);
            const rcif::Symbol* wrapper = symbol_named(
                symbols, strings, rcif::SymbolKind::Function,
                "$host$value$print");
            CHECK(wrapper != nullptr);
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2 && wrapper) {
                const rcif::Function& main_function = module.functions[0];
                const rcif::Function& wrapper_function = module.functions[1];
                CHECK(main_function.func_id == 1);
                CHECK(wrapper_function.func_id == 2);
                CHECK(wrapper_function.symbol_id == wrapper->symbol_id);
                CHECK(count_opcode(main_function, rcif::Opcode::LoadFunc) == 1);
                CHECK(count_opcode(main_function, rcif::Opcode::CallIndirect) == 1);
                CHECK(count_opcode(main_function, rcif::Opcode::CallNative) == 0);
                CHECK(count_opcode(wrapper_function, rcif::Opcode::CallNative) == 1);
                CHECK(count_opcode(wrapper_function, rcif::Opcode::LoadFunc) == 0);
                // The LoadFunc operand names the wrapper's symbol id.
                const rcif::Block* main_block = block_with_id(main_function, 0);
                if (main_block) {
                    bool load_uses_wrapper = false;
                    for (const rcif::Instruction& instruction :
                         main_block->instructions) {
                        if (instruction.opcode != op(rcif::Opcode::LoadFunc)) continue;
                        if (instruction.operands.size() == 1 &&
                            instruction.operands[0].kind ==
                                rcif::OperandKind::SymbolId &&
                            instruction.operands[0].value ==
                                wrapper->symbol_id) {
                            load_uses_wrapper = true;
                        }
                    }
                    CHECK(load_uses_wrapper);
                }
                // Wrapper signature is int(int), the same Function record the
                // checker used for the host function value expression.
                const rcif::TypeRecord* wrapper_type =
                    lowered.parsed.types().find(wrapper->signature_ref);
                CHECK(wrapper_type &&
                      wrapper_type->kind == rcif::TypeKind::Function);
                if (wrapper_type) {
                    CHECK(wrapper_type->items.size() == 2);
                    if (wrapper_type->items.size() == 2) {
                        CHECK(wrapper_type->items[0].role ==
                              rcif::TypeItemRole::Return);
                        CHECK(wrapper_type->items[1].role ==
                              rcif::TypeItemRole::Parameter);
                    }
                }
            }
        }
    }
    {
        // `&print` produces a Pointer(Function) function value whose code
        // address is the wrapper, and the indirect call goes through the
        // normal CALL_INDIRECT path.
        Lowered lowered = lower_source(
            "int main() { int(int)* fp = &print; return (*fp)(1); }\n");
        if (expect_lowered(lowered, "host function pointer wrapper")) {
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            CHECK(symbol_named(symbols, strings, rcif::SymbolKind::Function,
                               "$host$value$print") != nullptr);
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                CHECK(count_opcode(module.functions[0],
                                   rcif::Opcode::LoadFunc) == 1);
                CHECK(count_opcode(module.functions[0],
                                   rcif::Opcode::CallIndirect) == 1);
                CHECK(count_opcode(module.functions[1],
                                   rcif::Opcode::CallNative) == 1);
            }
            CHECK(lowered.parsed.imports().imports.size() == 1);
        }
    }
    {
        // A host function value used in a global initializer is discovered by
        // the wrapper scan and initialized by the hidden global-init function.
        Lowered lowered = lower_source(
            "int(int) g = print;\n"
            "int main() { return g(2); }\n");
        if (expect_lowered(lowered, "host function value global")) {
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            CHECK(symbol_named(symbols, strings, rcif::SymbolKind::Function,
                               "$host$value$print") != nullptr);
            const rcif::IrModule module = lowered.parsed.ir();
            // main + wrapper + hidden global-init function.
            CHECK(module.functions.size() == 3);
            if (module.functions.size() == 3) {
                CHECK(count_opcode(module.functions[0],
                                   rcif::Opcode::CallIndirect) == 1);
                CHECK(count_opcode(module.functions[1],
                                   rcif::Opcode::CallNative) == 1);
                CHECK(count_opcode(module.functions[2],
                                   rcif::Opcode::LoadFunc) == 1);
            }
            CHECK(lowered.parsed.globals().globals.size() == 1);
            if (lowered.parsed.globals().globals.size() == 1) {
                CHECK(lowered.parsed.globals().globals[0].init_kind ==
                      rcif::GlobalInitKind::Function);
            }
        }
    }
    {
        // Custom host with a void return and two parameters: the wrapper
        // mirrors the host signature and forwards both arguments by name.
        rc::HostTable hosts;
        rc::HostFunction emit;
        emit.name = "emit2";
        emit.return_type = rc::makeScalar(rc::TypeKind::Void);
        emit.param_types.push_back(rc::makeScalar(rc::TypeKind::Int));
        emit.param_types.push_back(rc::makeScalar(rc::TypeKind::Int));
        hosts.push_back(emit);
        Lowered lowered = lower_source_with_hosts(
            "int main() { void(int, int) f = emit2; f(1, 2); return 0; }\n",
            hosts);
        if (expect_lowered(lowered, "host void two-parameter wrapper")) {
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            const rcif::Symbol* wrapper = symbol_named(
                symbols, strings, rcif::SymbolKind::Function,
                "$host$value$emit2");
            CHECK(wrapper != nullptr);
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                CHECK(count_opcode(module.functions[1],
                                   rcif::Opcode::CallNative) == 1);
                const rcif::Block* wrapper_block =
                    block_with_id(module.functions[1], 0);
                if (wrapper_block) {
                    bool void_ret = false;
                    for (const rcif::Instruction& instruction :
                         wrapper_block->instructions) {
                        if (instruction.opcode == op(rcif::Opcode::Ret) &&
                            instruction.type_ref == 0) {
                            void_ret = true;
                        }
                    }
                    CHECK(void_ret);
                }
            }
            CHECK(lowered.parsed.imports().imports.size() == 1);
        }
    }
    {
        // Host reference parameter used as a function value: the wrapper
        // keeps the Reference record and forwards the bound address.
        rc::HostTable hosts;
        rc::HostFunction setter;
        setter.name = "setval";
        setter.return_type = rc::makeScalar(rc::TypeKind::Void);
        setter.param_types.push_back(
            rc::makeReference(rc::makeScalar(rc::TypeKind::Int), false));
        hosts.push_back(setter);
        Lowered lowered = lower_source_with_hosts(
            "int main() { int x = 1; void(int&) f = setval; f(x); return x; }\n",
            hosts);
        if (expect_lowered(lowered, "host reference parameter wrapper")) {
            const rcif::StringTable strings = lowered.parsed.strings();
            const rcif::SymbolTable symbols = lowered.parsed.symbols();
            CHECK(symbol_named(symbols, strings, rcif::SymbolKind::Function,
                               "$host$value$setval") != nullptr);
            const rcif::TypeTable types = lowered.parsed.types();
            CHECK(count_type_kind(types, rcif::TypeKind::Reference) >= 1);
            CHECK(lowered.parsed.imports().imports.size() == 1);
            const rcif::IrModule module = lowered.parsed.ir();
            CHECK(module.functions.size() == 2);
            if (module.functions.size() == 2) {
                CHECK(count_opcode(module.functions[1],
                                   rcif::Opcode::CallNative) == 1);
            }
        }
    }
}

void test_function_value_type_table_and_calls() {
    CHECK(static_cast<std::uint16_t>(rcif::Opcode::LoadFunc) == 0x3E);
    Lowered lowered = lower_source(
        "int add(int a, int b) { return a + b; }\n"
        "int sub(int a, int b) { return a - b; }\n"
        "int inc(int x) { return x + 1; }\n"
        "int main() {\n"
        "    int(int, int) f = add;\n"
        "    int(int, int)* p = &add;\n"
        "    int(int, int)* q = &sub;\n"
        "    int(int) g = inc;\n"
        "    int(int)* gp = &g;\n"
        "    if (p == q) { return 1; }\n"
        "    if (p == nullptr) { return 2; }\n"
        "    void* raw = (void*)p;\n"
        "    int(int, int)* back = (int(int, int)*)raw;\n"
        "    return f(1, 2) + (*p)(3, 4) + (*back)(5, 6) + g(7) + (*gp)(8);\n"
        "}\n");
    if (!expect_lowered(lowered, "function value type table and calls")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::Symbol* add_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "add");
    const rcif::Symbol* sub_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "sub");
    const rcif::Symbol* inc_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "inc");
    CHECK(add_symbol && add_symbol->symbol_id == 1);
    CHECK(sub_symbol && sub_symbol->symbol_id == 2);
    CHECK(inc_symbol && inc_symbol->symbol_id == 3);
    if (!add_symbol || !sub_symbol || !inc_symbol) return;

    const rcif::TypeRecord* add_type = types.find(add_symbol->signature_ref);
    CHECK(add_type && add_type->kind == rcif::TypeKind::Function);
    CHECK(add_type && add_type->items.size() == 3);
    if (add_type) {
        if (add_type->items.size() == 3) {
            CHECK(add_type->items[0].role == rcif::TypeItemRole::Return);
            CHECK(add_type->items[1].role == rcif::TypeItemRole::Parameter);
            CHECK(add_type->items[2].role == rcif::TypeItemRole::Parameter);
        }
    }
    const std::uint64_t int_type_id =
        add_type && !add_type->items.empty() ? add_type->items[0].type_id : 0;
    const rcif::TypeRecord* add_pointer =
        pointer_type_record(types, add_symbol->signature_ref);
    const rcif::TypeRecord* inc_pointer =
        pointer_type_record(types, inc_symbol->signature_ref);
    CHECK(add_pointer != nullptr);
    CHECK(inc_pointer != nullptr);

    CHECK(module.functions.size() == 4);
    if (module.functions.size() != 4) return;
    const rcif::Function& main_function = module.functions[3];
    CHECK(main_function.local_count == 7);
    CHECK(all_blocks_terminated(main_function));
    CHECK(count_opcode(main_function, rcif::Opcode::LoadFunc) == 4);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 0);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 0);

    const rcif::Block& block = main_function.blocks[0];
    const rcif::Instruction* add_value = instruction_at(
        main_function, 0, opcode_position_in_block(block, rcif::Opcode::LoadFunc, 0));
    const rcif::Instruction* add_address = instruction_at(
        main_function, 0, opcode_position_in_block(block, rcif::Opcode::LoadFunc, 1));
    const rcif::Instruction* sub_address = instruction_at(
        main_function, 0, opcode_position_in_block(block, rcif::Opcode::LoadFunc, 2));
    const rcif::Instruction* inc_value = instruction_at(
        main_function, 0, opcode_position_in_block(block, rcif::Opcode::LoadFunc, 3));
    CHECK(add_value && add_value->type_ref == add_symbol->signature_ref);
    CHECK(inc_value && inc_value->type_ref == inc_symbol->signature_ref);
    CHECK(add_address && add_pointer &&
          add_address->type_ref == add_pointer->type_id);
    CHECK(sub_address && add_pointer &&
          sub_address->type_ref == add_pointer->type_id);
    if (add_value && add_value->operands.size() == 1) {
        CHECK(add_value->operands[0].kind == rcif::OperandKind::SymbolId);
        CHECK(add_value->operands[0].value == add_symbol->symbol_id);
    }
    if (sub_address && sub_address->operands.size() == 1) {
        CHECK(sub_address->operands[0].value == sub_symbol->symbol_id);
    }
    if (inc_value && inc_value->operands.size() == 1) {
        CHECK(inc_value->operands[0].value == inc_symbol->symbol_id);
    }

    std::size_t indirect_calls = 0;
    for (const rcif::Block& each : main_function.blocks) {
        for (const rcif::Instruction& instruction : each.instructions) {
            if (instruction.opcode != op(rcif::Opcode::CallIndirect)) continue;
            ++indirect_calls;
            CHECK(instruction.type_ref == int_type_id);
            CHECK(instruction.operands.size() == 1);
            if (instruction.operands.size() == 1) {
                CHECK(instruction.operands[0].kind ==
                      rcif::OperandKind::Immediate);
                CHECK(instruction.operands[0].value == 1 ||
                      instruction.operands[0].value == 2);
            }
        }
    }
    CHECK(indirect_calls == 5);
}

void test_function_value_params_returns_and_target_selection() {
    Lowered lowered = lower_source(
        "int f(int x) { return 10 + x; }\n"
        "int f(double x) { return 20 + (int)x; }\n"
        "int add(int a, int b) { return a + b; }\n"
        "int apply(int(int) cb, int x) { return cb(x); }\n"
        "int(int) pick() { return f; }\n"
        "int(int, int) pick_add() { return add; }\n"
        "int(int, int)* pick_ptr() { return &add; }\n"
        "int main() {\n"
        "    int(int) g = f;\n"
        "    int(int) h = (int(int))f;\n"
        "    int r = apply(g, 1) + apply(f, 2) + pick()(3) + pick_add()(4, 5)\n"
        "          + (*pick_ptr())(6, 7) + h(8);\n"
        "    return r;\n"
        "}\n");
    if (!expect_lowered(lowered, "function value params returns and targets"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::Symbol* f_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "f");
    const rcif::Symbol* add_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "add");
    const rcif::Symbol* apply_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "apply");
    const rcif::Symbol* pick_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "pick");
    const rcif::Symbol* pick_add_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "pick_add");
    const rcif::Symbol* pick_ptr_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "pick_ptr");
    CHECK(f_symbol && f_symbol->symbol_id == 1);
    CHECK(add_symbol && add_symbol->symbol_id == 3);
    CHECK(apply_symbol && pick_symbol && pick_add_symbol && pick_ptr_symbol);
    if (!f_symbol || !add_symbol || !apply_symbol || !pick_symbol ||
        !pick_add_symbol || !pick_ptr_symbol) {
        return;
    }

    const rcif::TypeRecord* apply_type = types.find(apply_symbol->signature_ref);
    CHECK(apply_type && apply_type->kind == rcif::TypeKind::Function);
    CHECK(apply_type && apply_type->items.size() == 3);
    if (apply_type && apply_type->items.size() == 3) {
        CHECK(apply_type->items[0].role == rcif::TypeItemRole::Return);
        CHECK(apply_type->items[1].role == rcif::TypeItemRole::Parameter);
        CHECK(apply_type->items[2].role == rcif::TypeItemRole::Parameter);
        const rcif::TypeRecord* function_param =
            types.find(apply_type->items[1].type_id);
        CHECK(function_param &&
              function_param->kind == rcif::TypeKind::Function);
        if (function_param) {
            CHECK(function_param->items.size() == 2);
            if (function_param->items.size() == 2) {
                CHECK(function_param->items[0].role ==
                      rcif::TypeItemRole::Return);
                CHECK(function_param->items[1].role ==
                      rcif::TypeItemRole::Parameter);
            }
        }
        const rcif::TypeRecord* pick_type =
            types.find(pick_symbol->signature_ref);
        CHECK(pick_type && pick_type->items.size() == 1);
        if (pick_type && pick_type->items.size() == 1) {
            CHECK(pick_type->items[0].type_id == apply_type->items[1].type_id);
        }
        const rcif::TypeRecord* pick_add_type =
            types.find(pick_add_symbol->signature_ref);
        CHECK(pick_add_type && pick_add_type->items.size() == 1);
        if (pick_add_type && pick_add_type->items.size() == 1) {
            CHECK(pick_add_type->items[0].type_id ==
                  add_symbol->signature_ref);
        }
        const rcif::TypeRecord* pick_ptr_type =
            types.find(pick_ptr_symbol->signature_ref);
        const rcif::TypeRecord* add_pointer =
            pointer_type_record(types, add_symbol->signature_ref);
        CHECK(pick_ptr_type && pick_ptr_type->items.size() == 1);
        CHECK(add_pointer != nullptr);
        if (pick_ptr_type && pick_ptr_type->items.size() == 1 &&
            add_pointer) {
            CHECK(pick_ptr_type->items[0].type_id == add_pointer->type_id);
        }
    }

    CHECK(module.functions.size() == 8);
    if (module.functions.size() != 8) return;
    const rcif::Function& main_function = module.functions[7];
    const rcif::TypeRecord* add_type = types.find(add_symbol->signature_ref);
    const std::uint64_t int_type_id =
        add_type && !add_type->items.empty() ? add_type->items[0].type_id : 0;

    std::size_t main_loads = 0;
    std::size_t main_indirect = 0;
    for (const rcif::Block& each : main_function.blocks) {
        for (const rcif::Instruction& instruction : each.instructions) {
            if (instruction.opcode == op(rcif::Opcode::LoadFunc)) {
                ++main_loads;
                // Every selected target is the int(int) overload (symbol 1).
                CHECK(instruction.operands.size() == 1);
                if (instruction.operands.size() == 1) {
                    CHECK(instruction.operands[0].kind ==
                          rcif::OperandKind::SymbolId);
                    CHECK(instruction.operands[0].value == 1);
                }
                const rcif::TypeRecord* value_type =
                    types.find(instruction.type_ref);
                CHECK(value_type &&
                      value_type->kind == rcif::TypeKind::Function);
            }
            if (instruction.opcode == op(rcif::Opcode::CallIndirect)) {
                ++main_indirect;
                CHECK(instruction.type_ref == int_type_id);
            }
        }
    }
    CHECK(main_loads == 3);
    CHECK(main_indirect == 4);

    const rcif::Function& apply_function = module.functions[3];
    CHECK(count_opcode(apply_function, rcif::Opcode::CallIndirect) == 1);
    auto check_return_value_load = [&](const rcif::Function& function,
                                       std::uint64_t expected_symbol) {
        CHECK(count_opcode(function, rcif::Opcode::LoadFunc) == 1);
        for (const rcif::Block& each : function.blocks) {
            for (const rcif::Instruction& instruction : each.instructions) {
                if (instruction.opcode != op(rcif::Opcode::LoadFunc)) continue;
                CHECK(instruction.operands.size() == 1);
                if (instruction.operands.size() == 1) {
                    CHECK(instruction.operands[0].value == expected_symbol);
                }
            }
        }
    };
    check_return_value_load(module.functions[4], f_symbol->symbol_id);
    check_return_value_load(module.functions[5], add_symbol->symbol_id);
    check_return_value_load(module.functions[6], add_symbol->symbol_id);
    {
        // Direct calls pass an 8-byte function pointer to a function-pointer
        // parameter, and the callee invokes it through CALL_INDIRECT.
        Lowered pointer_param = lower_source(
            "int add(int a, int b) { return a + b; }\n"
            "int applyp(int(int, int)* f, int a, int b) { return (*f)(a, b); }\n"
            "int main() { return applyp(&add, 3, 4); }\n");
        if (!expect_lowered(pointer_param, "function pointer parameter")) return;
        const rcif::TypeTable local_types = pointer_param.parsed.types();
        const rcif::StringTable local_strings = pointer_param.parsed.strings();
        const rcif::SymbolTable local_symbols = pointer_param.parsed.symbols();
        const rcif::IrModule local_module = pointer_param.parsed.ir();
        const rcif::Symbol* local_add = symbol_named(
            local_symbols, local_strings, rcif::SymbolKind::Function, "add");
        const rcif::Symbol* local_applyp = symbol_named(
            local_symbols, local_strings, rcif::SymbolKind::Function, "applyp");
        CHECK(local_add && local_applyp);
        if (local_add && local_applyp) {
            const rcif::TypeRecord* applyp_type =
                local_types.find(local_applyp->signature_ref);
            CHECK(applyp_type && applyp_type->items.size() == 4);
            if (applyp_type && applyp_type->items.size() == 4) {
                const rcif::TypeRecord* pointer_param_type =
                    local_types.find(applyp_type->items[1].type_id);
                CHECK(pointer_param_type &&
                      pointer_param_type->kind == rcif::TypeKind::Pointer);
                CHECK(pointer_param_type &&
                      pointer_param_type->base_type_id ==
                          local_add->signature_ref);
            }
        }
        CHECK(local_module.functions.size() == 3);
        if (local_module.functions.size() == 3) {
            CHECK(count_opcode(local_module.functions[1], rcif::Opcode::CallIndirect) ==
                  1);
            const rcif::Function& local_main = local_module.functions[2];
            CHECK(count_opcode(local_main, rcif::Opcode::LoadFunc) == 1);
            CHECK(count_opcode(local_main, rcif::Opcode::Call) == 1);
        }
    }
}

void test_function_value_struct_array_and_global_init() {
    Lowered lowered = lower_source(
        "int add(int a, int b) { return a + b; }\n"
        "int sub(int a, int b) { return a - b; }\n"
        "struct Ops { int(int, int) f; int(int, int)* p; }\n"
        "Ops gops = { add, &add };\n"
        "int(int, int)*[2] garr = { &add, &sub };\n"
        "int(int, int) gfn = add;\n"
        "int main() {\n"
        "    Ops ops = { add, &add };\n"
        "    int(int, int)*[2] a = { &add, &sub };\n"
        "    return ops.f(1, 2) + (*ops.p)(3, 4) + gops.f(1, 1) + (*gops.p)(2, 2)\n"
        "         + (*a[0])(5, 2) + (*a[1])(5, 2) + gfn(6, 7) + (*garr[0])(8, 9);\n"
        "}\n");
    if (!expect_lowered(lowered, "function value struct/array and global init"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::Symbol* add_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "add");
    const rcif::Symbol* sub_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "sub");
    CHECK(add_symbol && sub_symbol);
    CHECK(module.functions.size() == 4);
    CHECK(globals.globals.size() == 3);
    if (!add_symbol || !sub_symbol || module.functions.size() != 4 ||
        globals.globals.size() != 3) {
        return;
    }

    const rcif::Function& hidden = module.functions[3];
    CHECK(hidden.func_id == 4);
    CHECK(hidden.symbol_id == 0);
    CHECK(hidden.local_count == 2);
    CHECK(all_blocks_terminated(hidden));
    CHECK(ends_with_opcode(hidden.blocks.empty() ? nullptr : &hidden.blocks[0],
                           rcif::Opcode::Ret));
    CHECK(count_opcode(hidden, rcif::Opcode::LoadFunc) == 5);
    for (const rcif::Global& global : globals.globals) {
        CHECK(global.init_kind == rcif::GlobalInitKind::Function);
        CHECK(global.init_ref == 4);
    }

    const rcif::TypeRecord* add_type = types.find(add_symbol->signature_ref);
    const rcif::TypeRecord* add_pointer =
        pointer_type_record(types, add_symbol->signature_ref);
    const rcif::TypeRecord* ops_type = named_type_record(
        types, strings, rcif::TypeKind::Struct, "Ops");
    CHECK(add_type != nullptr);
    CHECK(add_pointer != nullptr);
    CHECK(ops_type && ops_type->items.size() == 2);
    if (ops_type && ops_type->items.size() == 2 && add_type && add_pointer) {
        const rcif::TypeRecord* field0 =
            types.find(ops_type->items[0].type_id);
        const rcif::TypeRecord* field1 =
            types.find(ops_type->items[1].type_id);
        CHECK(field0 && field0->kind == rcif::TypeKind::Function);
        CHECK(field1 && field1->kind == rcif::TypeKind::Pointer);
        CHECK(field0 && field0->type_id == add_type->type_id);
        CHECK(field1 && field1->base_type_id == add_type->type_id);
    }
    if (add_pointer) {
        CHECK(array_type_record(types, add_pointer->type_id, 2) != nullptr);
    }

    const rcif::Function& main_function = module.functions[2];
    CHECK(main_function.local_count == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::LoadFunc) == 4);
    CHECK(count_opcode(main_function, rcif::Opcode::CallIndirect) == 8);
    {
        // Struct values containing function-value and function-pointer fields
        // copy through aggregate LOAD/STORE.
        Lowered copy = lower_source(
            "int add(int a, int b) { return a + b; }\n"
            "struct Ops { int(int, int) f; int(int, int)* p; }\n"
            "Ops gops = { add, &add };\n"
            "int main() {\n"
            "    Ops local = gops;\n"
            "    Ops again = local;\n"
            "    return again.f(1, 2) + (*again.p)(3, 4);\n"
            "}\n");
        if (!expect_lowered(copy, "struct copy with function fields")) return;
        const rcif::IrModule copy_module = copy.parsed.ir();
        CHECK(copy_module.functions.size() == 3);
        if (copy_module.functions.size() == 3) {
            // Functions are add (1), main (2), hidden init (3).
            const rcif::Function& copy_main = copy_module.functions[1];
            CHECK(count_opcode(copy_main, rcif::Opcode::Load) >= 2);
            CHECK(count_opcode(copy_main, rcif::Opcode::Store) >= 2);
            CHECK(count_opcode(copy_main, rcif::Opcode::CallIndirect) == 2);
        }
    }
}

void test_global_init_hidden_function_shape() {
    {
        Lowered lowered = lower_source(
            "int add(int a, int b) { return a + b; }\n"
            "int a = 1;\n"
            "int b;\n"
            "int c = 1 + 2;\n"
            "int* p = &a;\n"
            "int[2] arr = { 3, 4 };\n"
            "struct S { int x; int(int, int)* fp; }\n"
            "S s = { 5, &add };\n"
            "int main() { return 0; }\n");
        if (!expect_lowered(lowered, "global init hidden function shape")) return;

        const rcif::TypeTable types = lowered.parsed.types();
        const rcif::StringTable strings = lowered.parsed.strings();
        const rcif::SymbolTable symbols = lowered.parsed.symbols();
        const rcif::GlobalTable globals = lowered.parsed.globals();
        const rcif::IrModule module = lowered.parsed.ir();
        const rcif::Symbol* add_symbol = symbol_named(
            symbols, strings, rcif::SymbolKind::Function, "add");
        const rcif::Symbol* main_symbol = symbol_named(
            symbols, strings, rcif::SymbolKind::Function, "main");
        CHECK(add_symbol && add_symbol->symbol_id == 1);
        CHECK(main_symbol && main_symbol->symbol_id == 2);
        CHECK(module.functions.size() == 3);
        CHECK(globals.globals.size() == 6);
        CHECK(symbols.size() == 8);
        if (module.functions.size() != 3 || globals.globals.size() != 6) return;

        const rcif::Function& hidden = module.functions[2];
        CHECK(hidden.func_id == 3);
        CHECK(hidden.symbol_id == 0);
        CHECK(hidden.local_count == 2);
        CHECK(all_blocks_terminated(hidden));
        CHECK(count_opcode(hidden, rcif::Opcode::LoadFunc) == 1);
        CHECK(count_opcode(hidden, rcif::Opcode::Store) == 16);
        CHECK(globals.globals[0].init_kind == rcif::GlobalInitKind::Const);
        CHECK(globals.globals[1].init_kind == rcif::GlobalInitKind::Zero);
        for (std::size_t i = 2; i < 6; ++i) {
            CHECK(globals.globals[i].init_kind ==
                  rcif::GlobalInitKind::Function);
            CHECK(globals.globals[i].init_ref == 3);
        }
        bool hidden_has_symbol = false;
        for (const rcif::Symbol& symbol : symbols.symbols) {
            if (symbol.kind == rcif::SymbolKind::Function &&
                symbol.definition_ref == 3) {
                hidden_has_symbol = true;
            }
        }
        CHECK(!hidden_has_symbol);
        const rcif::TypeRecord* void_s_record = named_type_record(
            types, strings, rcif::TypeKind::Struct, "S");
        CHECK(void_s_record != nullptr);
    }
    {
        // No runtime initializer: no hidden function and no extra function id.
        Lowered lowered = lower_source(
            "int a = 1;\n"
            "int b;\n"
            "int[2] arr = { 0, 0 };\n"
            "int main() { return 0; }\n");
        if (!expect_lowered(lowered, "zero-only globals keep Zero")) return;
        const rcif::GlobalTable globals = lowered.parsed.globals();
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(globals.globals.size() == 3);
        if (globals.globals.size() == 3) {
            CHECK(globals.globals[0].init_kind ==
                  rcif::GlobalInitKind::Const);
            CHECK(globals.globals[1].init_kind ==
                  rcif::GlobalInitKind::Zero);
            CHECK(globals.globals[2].init_kind ==
                  rcif::GlobalInitKind::Zero);
        }
        CHECK(module.functions.size() == 1);
    }
    {
        // A function-value global defaults to the empty function value and a
        // function-pointer global defaults to nullptr; both stay Zero and add
        // no hidden init function.
        Lowered lowered = lower_source(
            "int add(int a, int b) { return a + b; }\n"
            "int(int, int)* p = nullptr;\n"
            "int(int, int) v;\n"
            "int main() { return 0; }\n");
        if (!expect_lowered(lowered, "function-value zero defaults")) return;
        const rcif::GlobalTable globals = lowered.parsed.globals();
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(globals.globals.size() == 2);
        if (globals.globals.size() == 2) {
            CHECK(globals.globals[0].init_kind ==
                  rcif::GlobalInitKind::Zero);
            CHECK(globals.globals[1].init_kind ==
                  rcif::GlobalInitKind::Zero);
        }
        CHECK(module.functions.size() == 2);
    }
}

void test_function_value_reference_and_indirect_reference_returns() {
    Lowered lowered = lower_source(
        "int add(int a, int b) { return a + b; }\n"
        "int g = 1;\n"
        "int& ref(int x) { g = x; return g; }\n"
        "int inc(int& x) { x = x + 1; return x; }\n"
        "int&(int) fv = ref;\n"
        "int&(int)* fp = &ref;\n"
        "int(int&) rv = inc;\n"
        "int main() {\n"
        "    int x = 4;\n"
        "    int n = rv(x);\n"
        "    fv(5) = 7;\n"
        "    (*fp)(9) = 4;\n"
        "    return x * 10 + n + g;\n"
        "}\n");
    if (!expect_lowered(lowered, "function value references and reference returns"))
        return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::Symbol* ref_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "ref");
    const rcif::Symbol* inc_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "inc");
    const rcif::Symbol* fv_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Global, "fv");
    const rcif::Symbol* fp_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Global, "fp");
    const rcif::Symbol* rv_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Global, "rv");
    CHECK(ref_symbol && inc_symbol && fv_symbol && fp_symbol && rv_symbol);
    CHECK(module.functions.size() == 5);
    CHECK(globals.globals.size() == 4);
    if (!ref_symbol || !inc_symbol || !fv_symbol || !fp_symbol || !rv_symbol ||
        module.functions.size() != 5 || globals.globals.size() != 4) {
        return;
    }

    const rcif::Function& hidden = module.functions[4];
    CHECK(hidden.func_id == 5);
    CHECK(hidden.symbol_id == 0);
    CHECK(hidden.local_count == 0);
    CHECK(count_opcode(hidden, rcif::Opcode::LoadFunc) == 3);
    CHECK(globals.globals[0].init_kind == rcif::GlobalInitKind::Const);
    for (std::size_t i = 1; i < 4; ++i) {
        CHECK(globals.globals[i].init_kind ==
              rcif::GlobalInitKind::Function);
        CHECK(globals.globals[i].init_ref == 5);
    }

    const rcif::TypeRecord* fv_type = types.find(fv_symbol->signature_ref);
    const rcif::TypeRecord* rv_type = types.find(rv_symbol->signature_ref);
    CHECK(fv_type && fv_type->kind == rcif::TypeKind::Function);
    CHECK(rv_type && rv_type->kind == rcif::TypeKind::Function);
    if (fv_type && fv_type->items.size() == 2) {
        const rcif::TypeRecord* ret = types.find(fv_type->items[0].type_id);
        CHECK(ret && ret->kind == rcif::TypeKind::Reference);
    } else {
        CHECK(false);
    }
    if (rv_type && rv_type->items.size() == 2) {
        const rcif::TypeRecord* param =
            types.find(rv_type->items[1].type_id);
        CHECK(param && param->kind == rcif::TypeKind::Reference);
    } else {
        CHECK(false);
    }

    const rcif::TypeRecord* int_type =
        types.find(static_cast<std::uint64_t>(1));
    const rcif::TypeRecord* reference_type =
        reference_type_record(types, int_type ? int_type->type_id : 1);
    CHECK(reference_type != nullptr);
    const rcif::Function& main_function = module.functions[3];
    std::size_t indirect_calls = 0;
    for (const rcif::Block& each : main_function.blocks) {
        for (const rcif::Instruction& instruction : each.instructions) {
            if (instruction.opcode != op(rcif::Opcode::CallIndirect)) continue;
            ++indirect_calls;
            CHECK(instruction.operands.size() == 1);
            if (instruction.operands.size() == 1) {
                CHECK(instruction.operands[0].kind ==
                      rcif::OperandKind::Immediate);
                CHECK(instruction.operands[0].value == 1);
            }
            CHECK(reference_type &&
                  (instruction.type_ref == reference_type->type_id ||
                   (int_type && instruction.type_ref == int_type->type_id)));
        }
    }
    CHECK(indirect_calls == 3);
}

void test_function_value_nominal_callback_and_sizeof() {
    Lowered lowered = lower_source(
        "int add(int a, int b) { return a + b; }\n"
        "type Callback int(int, int)*\n"
        "int main() {\n"
        "    int(int, int)* nz;\n"
        "    Callback zero;\n"
        "    zero;\n"
        "    Callback cb = (Callback)&add;\n"
        "    int(int, int)* p = (int(int, int)*)cb;\n"
        "    Callback cb2 = (Callback)p;\n"
        "    return (*p)(1, 2) + (int)sizeof(int(int, int)*) + (int)sizeof(Callback)\n"
        "         + (int)sizeof(cb2) + (int)sizeof(nz);\n"
        "}\n");
    if (!expect_lowered(lowered, "nominal Callback pointer and sizeof")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::Symbol* add_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "add");
    CHECK(add_symbol != nullptr);
    const rcif::TypeRecord* callback = named_type_record(
        types, strings, rcif::TypeKind::Nominal, "Callback");
    CHECK(callback != nullptr);
    const rcif::TypeRecord* function_pointer =
        add_symbol ? pointer_type_record(types, add_symbol->signature_ref)
                   : nullptr;
    CHECK(function_pointer != nullptr);
    if (callback && function_pointer) {
        CHECK(callback->base_type_id == function_pointer->type_id);
        CHECK(callback->items.empty());
        CHECK(types.find(callback->base_type_id) != nullptr);
        CHECK(types.find(callback->base_type_id)->kind ==
              rcif::TypeKind::Pointer);
        CHECK(types.find(callback->base_type_id)->base_type_id ==
              add_symbol->signature_ref);
    }
    CHECK(callback != nullptr &&
          has_null_constant(constants, callback->type_id));
    CHECK(function_pointer != nullptr &&
          has_null_constant(constants, function_pointer->type_id));
    CHECK(has_u64_constant_value(constants, 8));
    CHECK(module.functions.size() == 2);
    if (module.functions.size() != 2) return;
    const rcif::Function& main_function = module.functions[1];
    CHECK(main_function.local_count == 5);
    CHECK(count_opcode(main_function, rcif::Opcode::LoadFunc) == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::CallIndirect) == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 0);
    // Three pointer/nominal pointer casts, the *p function-value CAST, and
    // four (int)sizeof(...) conversions from unsigned long.
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) == 8);
}

void test_function_value_forward_void_and_nested_returns() {
    {
        Lowered lowered = lower_source(
            "int f(int x) { return x; }\n"
            "int main() {\n"
            "    int(int)* p = &f;\n"
            "    int(int)* q = &f;\n"
            "    int(int)* n = nullptr;\n"
            "    if (p != q) { return 1; }\n"
            "    if (p == n) { return 2; }\n"
            "    return (*p)(3);\n"
            "}\n");
        if (!expect_lowered(lowered, "function pointer identity and nullptr"))
            return;
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() == 2) {
            const rcif::Function& main_function = module.functions[1];
            CHECK(count_opcode(main_function, rcif::Opcode::LoadFunc) == 2);
            CHECK(count_opcode(main_function, rcif::Opcode::Ne) == 1);
            CHECK(count_opcode(main_function, rcif::Opcode::Eq) == 1);
            CHECK(count_opcode(main_function, rcif::Opcode::CallIndirect) == 1);
        }
    }
    {
        Lowered lowered = lower_source(
            "int later(int x);\n"
            "int(int) g = later;\n"
            "int main() { return g(4); }\n"
            "int later(int x) { return x + 6; }\n");
        if (!expect_lowered(lowered, "function value forward declaration")) return;
        const rcif::GlobalTable globals = lowered.parsed.globals();
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(globals.globals.size() == 1);
        CHECK(module.functions.size() == 3);
        if (globals.globals.size() == 1 && module.functions.size() == 3) {
            CHECK(globals.globals[0].init_kind ==
                  rcif::GlobalInitKind::Function);
            CHECK(globals.globals[0].init_ref == 3);
            const rcif::Function& hidden = module.functions[2];
            CHECK(hidden.func_id == 3);
            CHECK(hidden.symbol_id == 0);
            CHECK(count_opcode(hidden, rcif::Opcode::LoadFunc) == 1);
            for (const rcif::Block& block : hidden.blocks) {
                for (const rcif::Instruction& instruction : block.instructions) {
                    if (instruction.opcode != op(rcif::Opcode::LoadFunc)) continue;
                    CHECK(instruction.operands.size() == 1);
                    if (instruction.operands.size() == 1) {
                        CHECK(instruction.operands[0].value == 1);
                    }
                }
            }
        }
    }
    {
        Lowered lowered = lower_source(
            "int g = 0;\n"
            "void set(int x) { g = x; }\n"
            "void(int) vf = set;\n"
            "void(int)* vp = &set;\n"
            "int main() { vf(3); (*vp)(4); return g; }\n");
        if (!expect_lowered(lowered, "void function values")) return;
        const rcif::GlobalTable globals = lowered.parsed.globals();
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(globals.globals.size() == 3);
        CHECK(module.functions.size() == 3);
        if (globals.globals.size() == 3 && module.functions.size() == 3) {
            CHECK(globals.globals[0].init_kind ==
                  rcif::GlobalInitKind::Const);
            CHECK(globals.globals[1].init_kind ==
                  rcif::GlobalInitKind::Function);
            CHECK(globals.globals[2].init_kind ==
                  rcif::GlobalInitKind::Function);
            CHECK(globals.globals[1].init_ref == 3);
            CHECK(globals.globals[2].init_ref == 3);
            const rcif::Function& hidden = module.functions[2];
            CHECK(count_opcode(hidden, rcif::Opcode::LoadFunc) == 2);
            const rcif::Function& main_function = module.functions[1];
            std::size_t indirect_calls = 0;
            for (const rcif::Block& each : main_function.blocks) {
                for (const rcif::Instruction& instruction : each.instructions) {
                    if (instruction.opcode != op(rcif::Opcode::CallIndirect)) {
                        continue;
                    }
                    ++indirect_calls;
                    CHECK(instruction.type_ref == 0);
                }
            }
            CHECK(indirect_calls == 2);
        }
    }
    {
        Lowered lowered = lower_source(
            "int add(int a, int b) { return a + b; }\n"
            "int(int, int)* pick(int which) {\n"
            "    if (which == 0) { return &add; }\n"
            "    return &add;\n"
            "}\n"
            "int(int, int)*(int) fp = pick;\n"
            "int main() { return (*fp(0))(3, 4); }\n");
        if (!expect_lowered(lowered, "function pointer nested return")) return;
        const rcif::GlobalTable globals = lowered.parsed.globals();
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(globals.globals.size() == 1);
        CHECK(module.functions.size() == 4);
        if (globals.globals.size() == 1 && module.functions.size() == 4) {
            CHECK(globals.globals[0].init_kind ==
                  rcif::GlobalInitKind::Function);
            CHECK(globals.globals[0].init_ref == 4);
            const rcif::Function& hidden = module.functions[3];
            CHECK(hidden.func_id == 4);
            CHECK(hidden.symbol_id == 0);
            CHECK(count_opcode(hidden, rcif::Opcode::LoadFunc) == 1);
            CHECK(count_opcode(module.functions[2], rcif::Opcode::CallIndirect) ==
                  2);
        }
    }
}

// ---------------------------------------------------------------------------
// Struct-by-value ABI and nominal array/pointer bases
// ---------------------------------------------------------------------------

void test_struct_abi_direct_calls_params_and_returns() {
    Lowered lowered = lower_source(
        "struct S { int a; int b; }\n"
        "S make(int x) { S s = { x, x + 1 }; return s; }\n"
        "int take(S s) { return s.a + s.b; }\n"
        "int main() { S s = make(3); return take(s); }\n");
    if (!expect_lowered(lowered, "struct-by-value direct calls")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* s_type =
        named_type_record(types, strings, rcif::TypeKind::Struct, "S");
    const rcif::Symbol* make_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "make");
    const rcif::Symbol* take_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "take");
    const rcif::Symbol* main_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "main");
    CHECK(s_type != nullptr);
    CHECK(make_symbol && take_symbol && main_symbol);
    if (!s_type || !make_symbol || !take_symbol || !main_symbol) return;

    // A struct parameter/return is a first-class part of the Function record.
    CHECK(function_signature_is(
        types, *make_symbol, {rcif::TypeKind::Struct, rcif::TypeKind::Int}));
    CHECK(function_signature_is(
        types, *take_symbol, {rcif::TypeKind::Int, rcif::TypeKind::Struct}));
    const rcif::TypeRecord* make_signature =
        types.find(make_symbol->signature_ref);
    const rcif::TypeRecord* take_signature =
        types.find(take_symbol->signature_ref);
    const rcif::TypeRecord* main_signature =
        types.find(main_symbol->signature_ref);
    CHECK(make_signature && make_signature->items.size() == 2);
    CHECK(take_signature && take_signature->items.size() == 2);
    CHECK(main_signature && main_signature->items.size() == 1);
    if (make_signature && make_signature->items.size() == 2) {
        CHECK(make_signature->items[0].type_id == s_type->type_id);
    }
    if (take_signature && take_signature->items.size() == 2) {
        CHECK(take_signature->items[1].type_id == s_type->type_id);
    }
    const rcif::TypeRecord* s_pointer =
        pointer_type_record(types, s_type->type_id);
    CHECK(s_pointer != nullptr);
    const rcif::TypeRecord* int_type =
        main_signature && !main_signature->items.empty()
            ? types.find(main_signature->items[0].type_id)
            : nullptr;
    CHECK(int_type != nullptr);

    CHECK(module.functions.size() == 3);
    if (module.functions.size() != 3) return;
    const rcif::Function& make_function = module.functions[0];
    const rcif::Function& take_function = module.functions[1];
    const rcif::Function& main_function = module.functions[2];
    CHECK(make_function.local_count == 2);
    CHECK(take_function.local_count == 1);
    CHECK(main_function.local_count == 1);

    // The struct parameter is copied into a local slot with ARG + STORE and
    // the struct type; no 8-byte conversion is involved.
    CHECK(count_opcode(take_function, rcif::Opcode::Arg) == 1);
    const rcif::Instruction* struct_arg = instruction_at(take_function, 0, 0);
    CHECK(struct_arg && struct_arg->opcode == op(rcif::Opcode::Arg) &&
          struct_arg->type_ref == s_type->type_id);
    const rcif::Instruction* struct_binding =
        instruction_at(take_function, 0, 1);
    CHECK(struct_binding &&
          struct_binding->opcode == op(rcif::Opcode::AddrLocal));
    CHECK(struct_binding && s_pointer &&
          struct_binding->type_ref == s_pointer->type_id);
    CHECK(count_opcode(take_function, rcif::Opcode::Cast) == 0);
    CHECK(count_opcode(make_function, rcif::Opcode::Cast) == 0);

    // The return value is returned by value (RET uses the struct record).
    bool struct_return = false;
    for (const rcif::Block& block : make_function.blocks) {
        for (const rcif::Instruction& instruction : block.instructions) {
            if (instruction.opcode == op(rcif::Opcode::Ret) &&
                instruction.type_ref == s_type->type_id) {
                struct_return = true;
            }
        }
    }
    CHECK(struct_return);

    // main: CALL make returns a struct, CALL take consumes a struct value.
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Cast) == 0);
    std::size_t struct_calls = 0;
    std::size_t int_calls = 0;
    for (const rcif::Block& block : main_function.blocks) {
        for (const rcif::Instruction& instruction : block.instructions) {
            if (instruction.opcode != op(rcif::Opcode::Call)) continue;
            if (instruction.type_ref == s_type->type_id) ++struct_calls;
            if (int_type && instruction.type_ref == int_type->type_id) {
                ++int_calls;
            }
        }
    }
    CHECK(struct_calls == 1);
    CHECK(int_calls == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) >= 1);
}

void test_struct_abi_indirect_calls_and_function_values() {
    Lowered lowered = lower_source(
        "struct S { int a; int b; }\n"
        "S plus(S s, int k) { s.a = s.a + k; return s; }\n"
        "struct Ops { S(S, int) f; S(S, int)* p; }\n"
        "Ops gops = { plus, &plus };\n"
        "int main() {\n"
        "  S s = { 1, 2 };\n"
        "  Ops local = gops;\n"
        "  S t = local.f(s, 3);\n"
        "  S(S, int) sv = plus;\n"
        "  S u = sv(t, 1);\n"
        "  S(S, int)* fp = &plus;\n"
        "  S v = (*fp)(u, 2);\n"
        "  S[2] arr = { v, plus(v, 1) };\n"
        "  return arr[1].a + arr[0].b;\n"
        "}\n");
    if (!expect_lowered(lowered, "struct function values and pointers")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* s_type =
        named_type_record(types, strings, rcif::TypeKind::Struct, "S");
    const rcif::TypeRecord* ops_type =
        named_type_record(types, strings, rcif::TypeKind::Struct, "Ops");
    const rcif::Symbol* plus_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "plus");
    const rcif::Symbol* main_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "main");
    CHECK(s_type && ops_type && plus_symbol && main_symbol);
    if (!s_type || !ops_type || !plus_symbol || !main_symbol) return;
    CHECK(function_signature_is(
        types, *plus_symbol,
        {rcif::TypeKind::Struct, rcif::TypeKind::Struct, rcif::TypeKind::Int}));
    CHECK(ops_type->items.size() == 2);
    if (ops_type->items.size() == 2) {
        const rcif::TypeRecord* fv_field =
            types.find(ops_type->items[0].type_id);
        const rcif::TypeRecord* fp_field =
            types.find(ops_type->items[1].type_id);
        CHECK(fv_field && fv_field->kind == rcif::TypeKind::Function);
        CHECK(fp_field && fp_field->kind == rcif::TypeKind::Pointer);
        if (fv_field && fp_field) {
            CHECK(fv_field->type_id == plus_symbol->signature_ref);
            CHECK(fp_field->base_type_id == plus_symbol->signature_ref);
            CHECK(fv_field->items.size() == 3);
            if (fv_field->items.size() == 3) {
                CHECK(fv_field->items[0].type_id == s_type->type_id);
                CHECK(fv_field->items[1].type_id == s_type->type_id);
            }
        }
    }

    CHECK(module.functions.size() == 3);
    if (module.functions.size() != 3) return;
    const rcif::Function& plus_function = module.functions[0];
    const rcif::Function& main_function = module.functions[1];
    const rcif::Function& hidden = module.functions[2];
    CHECK(count_opcode(plus_function, rcif::Opcode::Cast) == 0);
    // s, local, t, sv, u, fp, v, arr.
    CHECK(main_function.local_count == 8);
    CHECK(count_opcode(main_function, rcif::Opcode::CallIndirect) == 3);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 1);
    CHECK(count_opcode(hidden, rcif::Opcode::LoadFunc) == 2);
    std::size_t indirect_calls = 0;
    for (const rcif::Block& block : main_function.blocks) {
        for (const rcif::Instruction& instruction : block.instructions) {
            if (instruction.opcode != op(rcif::Opcode::CallIndirect)) continue;
            ++indirect_calls;
            CHECK(instruction.type_ref == s_type->type_id);
            CHECK(instruction.operands.size() == 1);
            if (instruction.operands.size() == 1) {
                CHECK(instruction.operands[0].kind ==
                      rcif::OperandKind::Immediate);
                CHECK(instruction.operands[0].value == 2);
            }
        }
    }
    CHECK(indirect_calls == 3);
}

void test_struct_return_rvalue_member_and_index_access() {
    Lowered lowered = lower_source(
        "struct S { int a; int[2] arr; }\n"
        "S make(int x) { S s = { x, { x + 1, x + 2 } }; return s; }\n"
        "int main() { return make(5).a + make(6).arr[1]; }\n");
    if (!expect_lowered(lowered, "struct return rvalue member/index access")) {
        return;
    }
    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* s_type =
        named_type_record(types, strings, rcif::TypeKind::Struct, "S");
    const rcif::Symbol* make_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "make");
    CHECK(s_type && make_symbol);
    CHECK(module.functions.size() == 2);
    if (!s_type || !make_symbol || module.functions.size() != 2) return;
    const rcif::Function& main_function = module.functions[1];
    // One hidden temp per returned-temporary access chain.
    CHECK(main_function.local_count == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Call) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::Store) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrField) == 2);
    CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 1);
    CHECK(count_opcode(main_function, rcif::Opcode::Load) == 2);
    // Each call is materialized by the immediately following
    // ADDR_LOCAL + STORE pair (never a second call or a reload of the callee).
    const rcif::Block& block = main_function.blocks[0];
    std::size_t calls = 0;
    for (std::size_t i = 0; i + 2 < block.instructions.size(); ++i) {
        if (block.instructions[i].opcode != op(rcif::Opcode::Call)) continue;
        ++calls;
        CHECK(block.instructions[i + 1].opcode ==
              op(rcif::Opcode::AddrLocal));
        CHECK(block.instructions[i + 2].opcode == op(rcif::Opcode::Store));
    }
    CHECK(calls == 2);
    std::size_t struct_calls = 0;
    for (const rcif::Block& each : main_function.blocks) {
        for (const rcif::Instruction& instruction : each.instructions) {
            if (instruction.opcode == op(rcif::Opcode::Call) &&
                instruction.type_ref == s_type->type_id) {
                ++struct_calls;
            }
        }
    }
    CHECK(struct_calls == 2);
}

void test_struct_abi_defaults_globals_ternary_and_element_stores() {
    {
        Lowered lowered = lower_source(
            "struct S { int a; int b; }\n"
            "S take(S s = null) { return s; }\n"
            "S g = take();\n"
            "int main() { S s = take(); return s.a + g.a; }\n");
        if (!expect_lowered(
                lowered,
                "struct default argument and global runtime init")) {
            return;
        }
        const rcif::IrModule module = lowered.parsed.ir();
        const rcif::GlobalTable globals = lowered.parsed.globals();
        CHECK(globals.globals.size() == 1);
        CHECK(module.functions.size() == 3);
        if (globals.globals.size() == 1) {
            CHECK(globals.globals[0].init_kind ==
                  rcif::GlobalInitKind::Function);
            CHECK(globals.globals[0].init_ref == 3);
        }
        if (module.functions.size() == 3) {
            // take(), main, hidden init.
            CHECK(count_opcode(module.functions[1], rcif::Opcode::Call) == 1);
            CHECK(module.functions[1].local_count == 2);
            CHECK(count_opcode(module.functions[2], rcif::Opcode::Call) == 1);
        }
    }
    {
        Lowered lowered = lower_source(
            "struct S { int a; int b; }\n"
            "int main() {\n"
            "  S a = { 1, 2 };\n"
            "  S b = { 3, 4 };\n"
            "  bool c = true;\n"
            "  S s = c ? a : b;\n"
            "  S[2] arr;\n"
            "  arr[1] = s;\n"
            "  arr[0] = a = b;\n"
            "  return arr[1].a + s.b;\n"
            "}\n");
        if (!expect_lowered(
                lowered,
                "struct ternary assignments and element stores")) {
            return;
        }
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 1);
        if (module.functions.size() == 1) {
            // a, b, c, s, arr, and the ternary result temp.
            CHECK(module.functions[0].local_count == 6);
            CHECK(all_blocks_terminated(module.functions[0]));
            CHECK(count_opcode(module.functions[0], rcif::Opcode::Store) >= 8);
        }
    }
    {
        Lowered lowered = lower_source(
            "struct S { int a; }\n"
            "struct W { S s; int x; }\n"
            "S make() { S s = { 7 }; return s; }\n"
            "int main() { W w; w.s = make(); return w.s.a; }\n");
        if (!expect_lowered(lowered, "struct return into struct field")) {
            return;
        }
        const rcif::IrModule module = lowered.parsed.ir();
        CHECK(module.functions.size() == 2);
        if (module.functions.size() == 2) {
            CHECK(count_opcode(module.functions[1], rcif::Opcode::Call) == 1);
        }
    }
}

void test_nominal_array_and_pointer_storage() {
    Lowered lowered = lower_source(
        "type Buffer char[16]\n"
        "type Callback int(int, int)*\n"
        "int add(int a, int b) { return a + b; }\n"
        "Buffer gb;\n"
        "Callback gcb = (Callback)&add;\n"
        "int main() {\n"
        "  Buffer b;\n"
        "  Callback cb = (Callback)&add;\n"
        "  Callback zero;\n"
        "  return (int)(sizeof(Buffer) + sizeof(Callback)) + "
        "(int)sizeof(b) + (int)sizeof(cb) + (int)sizeof(zero) + "
        "(int)sizeof((Buffer)b) + (int)sizeof((char[16])b);\n"
        "}\n");
    if (!expect_lowered(lowered, "nominal array and pointer storage")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* buffer_type =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "Buffer");
    const rcif::TypeRecord* callback_type =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "Callback");
    CHECK(buffer_type && callback_type);
    if (!buffer_type || !callback_type) return;

    // Nominal records preserve the underlying array/pointer identity.
    const rcif::TypeRecord* buffer_base = types.find(buffer_type->base_type_id);
    CHECK(buffer_base && buffer_base->kind == rcif::TypeKind::Array);
    if (buffer_base) {
        CHECK(buffer_base->array_bounds.size() == 1);
        if (buffer_base->array_bounds.size() == 1) {
            CHECK(buffer_base->array_bounds[0] == 16);
        }
        const rcif::TypeRecord* element = types.find(buffer_base->base_type_id);
        CHECK(element && element->kind == rcif::TypeKind::Char);
    }
    const rcif::TypeRecord* callback_base =
        types.find(callback_type->base_type_id);
    CHECK(callback_base && callback_base->kind == rcif::TypeKind::Pointer);
    if (callback_base) {
        const rcif::TypeRecord* function =
            types.find(callback_base->base_type_id);
        CHECK(function && function->kind == rcif::TypeKind::Function);
        if (function) {
            CHECK(function->items.size() == 3);
            if (function->items.size() == 3) {
                CHECK(function->items[0].role ==
                      rcif::TypeItemRole::Return);
                CHECK(function->items[1].role ==
                      rcif::TypeItemRole::Parameter);
                CHECK(function->items[2].role ==
                      rcif::TypeItemRole::Parameter);
            }
        }
    }
    CHECK(has_u64_constant_value(constants, 16));
    CHECK(has_u64_constant_value(constants, 8));
    CHECK(has_null_constant(constants, callback_type->type_id));

    // The global Buffer is zero and the global Callback runs the hidden init
    // function for its nonzero function-pointer value.
    CHECK(globals.globals.size() == 2);
    if (globals.globals.size() == 2) {
        CHECK(globals.globals[0].type_id == buffer_type->type_id);
        CHECK(globals.globals[1].type_id == callback_type->type_id);
        CHECK(globals.globals[0].init_kind ==
              rcif::GlobalInitKind::Zero);
        CHECK(globals.globals[1].init_kind ==
              rcif::GlobalInitKind::Function);
        CHECK(globals.globals[1].init_ref == 3);
    }
    CHECK(module.functions.size() == 3);
    if (module.functions.size() == 3) {
        // add, main, hidden init.
        const rcif::Function& main_function = module.functions[1];
        CHECK(main_function.local_count == 3);
        CHECK(count_opcode(main_function, rcif::Opcode::AddrElem) == 16);
        const rcif::TypeRecord* buffer_pointer =
            pointer_type_record(types, buffer_type->type_id);
        CHECK(buffer_pointer != nullptr);
        // The Buffer local is zeroed element by element through an ADDR_LOCAL
        // typed as Pointer(Buffer) (never as a pointer to char or a scalar).
        bool buffer_address = false;
        for (const rcif::Block& block : main_function.blocks) {
            for (const rcif::Instruction& instruction : block.instructions) {
                if (instruction.opcode == op(rcif::Opcode::AddrLocal) &&
                    buffer_pointer &&
                    instruction.type_ref == buffer_pointer->type_id) {
                    buffer_address = true;
                }
            }
        }
        CHECK(buffer_address);
    }
}

void test_nominal_pointer_casts_and_type_table() {
    Lowered lowered = lower_source(
        "type P int*\n"
        "type C int(int)*\n"
        "int f(int x) { return x + 1; }\n"
        "int main() {\n"
        "  int x = 3;\n"
        "  int* q = &x;\n"
        "  P p = (P)q;\n"
        "  int* r = (int*)p;\n"
        "  C fc = (C)&f;\n"
        "  int(int)* fp = (int(int)*)fc;\n"
        "  return (r == q) ? (int)(sizeof(P) + sizeof(C) + sizeof(p)) : 0;\n"
        "}\n");
    if (!expect_lowered(lowered, "nominal pointer casts and sizeof")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::ConstPool constants = lowered.parsed.constants();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* p_type =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "P");
    const rcif::TypeRecord* c_type =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "C");
    CHECK(p_type && c_type);
    if (!p_type || !c_type) return;
    const rcif::TypeRecord* p_base = types.find(p_type->base_type_id);
    const rcif::TypeRecord* c_base = types.find(c_type->base_type_id);
    CHECK(p_base && p_base->kind == rcif::TypeKind::Pointer);
    CHECK(c_base && c_base->kind == rcif::TypeKind::Pointer);
    if (p_base) {
        const rcif::TypeRecord* pointee = types.find(p_base->base_type_id);
        CHECK(pointee && pointee->kind == rcif::TypeKind::Int);
    }
    if (c_base) {
        const rcif::TypeRecord* pointee = types.find(c_base->base_type_id);
        CHECK(pointee && pointee->kind == rcif::TypeKind::Function);
    }
    CHECK(has_u64_constant_value(constants, 8));
    CHECK(module.functions.size() == 2);
    if (module.functions.size() == 2) {
        const rcif::Function& main_function = module.functions[1];
        bool cast_to_p = false;
        bool cast_to_c = false;
        bool cast_to_int_pointer = false;
        bool cast_to_function_pointer = false;
        for (const rcif::Block& block : main_function.blocks) {
            for (const rcif::Instruction& instruction : block.instructions) {
                if (instruction.opcode != op(rcif::Opcode::Cast)) continue;
                if (instruction.type_ref == p_type->type_id) cast_to_p = true;
                if (instruction.type_ref == c_type->type_id) cast_to_c = true;
                if (p_base && instruction.type_ref == p_base->type_id) {
                    cast_to_int_pointer = true;
                }
                if (c_base && instruction.type_ref == c_base->type_id) {
                    cast_to_function_pointer = true;
                }
            }
        }
        CHECK(cast_to_p);
        CHECK(cast_to_c);
        CHECK(cast_to_int_pointer);
        CHECK(cast_to_function_pointer);
    }
}

void test_nominal_pointer_parameters_and_nominal_array_pointers() {
    Lowered lowered = lower_source(
        "type P int*\n"
        "type Buffer char[4]\n"
        "P pass(P p) { return p; }\n"
        "int main() {\n"
        "  int x = 1;\n"
        "  P p = (P)&x;\n"
        "  P q = pass(p);\n"
        "  Buffer b;\n"
        "  Buffer* bp = &b;\n"
        "  char* cp = (char*)bp;\n"
        "  return (int)(sizeof(P) + sizeof(Buffer) + sizeof(q) + "
        "sizeof(bp)) + (cp == nullptr ? 0 : 1);\n"
        "}\n");
    if (!expect_lowered(
            lowered,
            "nominal pointer parameters and nominal array pointers")) {
        return;
    }
    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::SymbolTable symbols = lowered.parsed.symbols();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* p_type =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "P");
    const rcif::TypeRecord* buffer_type =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "Buffer");
    const rcif::Symbol* pass_symbol = symbol_named(
        symbols, strings, rcif::SymbolKind::Function, "pass");
    CHECK(p_type && buffer_type && pass_symbol);
    if (!p_type || !buffer_type || !pass_symbol) return;
    CHECK(function_signature_is(
        types, *pass_symbol, {rcif::TypeKind::Nominal, rcif::TypeKind::Nominal}));
    CHECK(pointer_type_record(types, buffer_type->type_id) != nullptr);
    CHECK(module.functions.size() == 2);
    if (module.functions.size() == 2) {
        CHECK(module.functions[0].local_count == 1);
        CHECK(count_opcode(module.functions[1], rcif::Opcode::Call) == 1);
    }
}

void test_nominal_array_value_abi() {
    Lowered lowered = lower_source(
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
        "}\n");
    if (!expect_lowered(lowered, "nominal array value ABI")) return;

    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeRecord* buffer =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "Buf");
    const rcif::TypeRecord* holder =
        named_type_record(types, strings, rcif::TypeKind::Struct, "Holder");
    CHECK(buffer && holder);
    if (buffer) {
        const rcif::TypeRecord* base = types.find(buffer->base_type_id);
        CHECK(base && base->kind == rcif::TypeKind::Array);
        if (base) {
            CHECK(base->array_bounds.size() == 1 && base->array_bounds[0] == 2);
        }
    }
    CHECK(globals.globals.size() == 3);
    CHECK(module.functions.size() == 7);
    if (module.functions.size() == 7) {
        // make, sum, sum_rr, pass, pass_rr, main, hidden global-init.
        const rcif::Function& main_function = module.functions[5];
        CHECK(count_opcode(main_function, rcif::Opcode::CallIndirect) == 2);
        CHECK(count_opcode(main_function, rcif::Opcode::Cast) > 0);
    }
}

void test_nominal_array_checker_rules() {
    // An implicit base-array -> nominal-array conversion stays illegal; the
    // explicit cast and the aggregate initializer list are the valid forms.
    expect_compile_rejected(
        "nominal array implicit base conversion",
        "type B int[2]\n"
        "int main() { int[2] a = {1, 2}; B b = a; return 0; }\n",
        "E_SEMA_INITIALIZER_TYPE");
    expect_compile_rejected(
        "nominal array wrong-size base cast",
        "type B int[2]\n"
        "int main() { int[3] a = {1, 2, 3}; B b = (B)a; return 0; }\n",
        "E_SEMA_CAST");
    expect_compile_rejected(
        "const nominal array assignment",
        "type B int[2]\n"
        "int main() { B a = {1, 2}; const B b = {3, 4}; b = a; return 0; }\n",
        "E_SEMA_ASSIGN_CONST");
    expect_compile_rejected(
        "nominal array const pointer drop",
        "type B int[2]\n"
        "int main() { const B b = {1, 2}; B* p = &b; *p = null; return 0; }\n",
        "E_SEMA_INITIALIZER_TYPE");
}

void test_nominal_composite_array_storage() {
    // Arrays whose element is a nominal composite (a hand-built Program: the
    // checker forbids `type Name Struct` as a base, so this shape cannot come
    // from RC source). The existing aggregate field element machinery lays
    // out and zero-initializes the array without a new ABI.
    auto struct_decl = std::make_shared<rc::StructDecl>();
    struct_decl->name = "S";
    struct_decl->complete = true;
    rc::Field field;
    field.type = rc::makeScalar(rc::TypeKind::Int);
    field.name = "v";
    struct_decl->fields.push_back(field);
    rc::TopDecl struct_top;
    struct_top.kind = rc::TopKind::Struct;
    struct_top.struct_decl = struct_decl;

    auto type_decl = std::make_shared<rc::TypeDecl>();
    type_decl->name = "N";
    type_decl->underlying = rc::makeStructType("S");
    type_decl->complete = true;
    rc::TopDecl type_top;
    type_top.kind = rc::TopKind::Type;
    type_top.type_decl = type_decl;

    auto element_type = rc::makeNominalType("N", rc::makeStructType("S"), true);
    auto array_type = rc::makeArray(element_type, 2);
    rc::Program program =
        manual_main_program({manual_local_decl(array_type, "arr")});
    program.declarations.push_back(struct_top);
    program.declarations.push_back(type_top);

    rc::Diagnostics diagnostics;
    rcif::RcifFile file;
    const bool lowered =
        rc::lower_to_rcif(program, rc::HostTable{}, file, diagnostics);
    CHECK(lowered);
    if (!lowered) {
        std::cerr << "  lowering diagnostics for nominal composite array:\n"
                  << diagnostics.format("<test>");
        return;
    }
    const rcif::RcifFile parsed = rcif::RcifFile::parse(file.serialize());
    const rcif::TypeTable types = parsed.types();
    const rcif::StringTable strings = parsed.strings();
    const rcif::TypeRecord* nominal =
        named_type_record(types, strings, rcif::TypeKind::Nominal, "N");
    CHECK(nominal != nullptr);
    if (nominal) {
        CHECK(array_type_record(types, nominal->type_id, 2) != nullptr);
    }
}

void test_nominal_array_and_pointer_unsupported_cases() {
    // An array of nominal arrays would be a second array dimension. The
    // checker rejects it (E_SEMA_ARRAY_ELEMENT) and the lowerer keeps the
    // matching storage guard, so the compiler never accepts a form the
    // lowerer cannot represent.
    expect_compile_rejected("nominal array of nominal-array element base",
                            "type B char[2]\n"
                            "type C B[2]\n"
                            "int main() { C c; return 0; }\n",
                            "E_SEMA_ARRAY_ELEMENT");
    expect_compile_rejected("nominal array of nominal-array local",
                            "type B int[2]\n"
                            "int main() { B[2] a; return 0; }\n",
                            "E_SEMA_ARRAY_ELEMENT");
    // A nominal over a function type is not a value type.
    rc::Program program = manual_main_program(
        {manual_local_decl(
            rc::makeNominalType(
                "F",
                rc::makeFunctionType(rc::makeScalar(rc::TypeKind::Int),
                                     {rc::makeScalar(rc::TypeKind::Int)}),
                true),
            "f")});
    auto type_decl = std::make_shared<rc::TypeDecl>();
    type_decl->name = "F";
    type_decl->underlying = rc::makeFunctionType(
        rc::makeScalar(rc::TypeKind::Int),
        {rc::makeScalar(rc::TypeKind::Int)});
    type_decl->complete = true;
    rc::TopDecl type_top;
    type_top.kind = rc::TopKind::Type;
    type_top.type_decl = type_decl;
    program.declarations.push_back(type_top);
    expect_program_rejected("nominal with function-type base", program);
}

void test_incomplete_pointer_targets() {
    {
        // M4: never-completed struct/enum/type targets become the canonical
        // opaque D17 record. They are only reachable through pointer/reference
        // types; no layout or fields are invented.
        Lowered lowered = lower_source(
            "struct S;\n"
            "enum E;\n"
            "type T;\n"
            "S* gs;\n"
            "E* ge;\n"
            "T* gt;\n"
            "const S* gc;\n"
            "type P S*\n"
            "type A S*[2]\n"
            "P gp;\n"
            "A ga;\n"
            "int main() { S* p = nullptr; E* e; T* t; return 0; }\n");
        if (!expect_lowered(lowered, "incomplete pointer targets")) return;
        const rcif::TypeTable types = lowered.parsed.types();
        const rcif::StringTable strings = lowered.parsed.strings();
        const rcif::GlobalTable globals = lowered.parsed.globals();
        const rcif::IrModule module = lowered.parsed.ir();

        const rcif::TypeRecord* opaque_s =
            named_type_record(types, strings, rcif::TypeKind::Nominal, "S");
        const rcif::TypeRecord* opaque_e =
            named_type_record(types, strings, rcif::TypeKind::Nominal, "E");
        const rcif::TypeRecord* opaque_t =
            named_type_record(types, strings, rcif::TypeKind::Nominal, "T");
        CHECK(opaque_s != nullptr);
        CHECK(opaque_e != nullptr);
        CHECK(opaque_t != nullptr);
        if (opaque_s) {
            CHECK(opaque_s->base_type_id == 0);
            CHECK(opaque_s->items.empty());
            CHECK(opaque_s->flags == 0);
            CHECK(pointer_type_record(types, opaque_s->type_id) != nullptr);
        }
        if (opaque_e) {
            CHECK(opaque_e->base_type_id == 0);
            CHECK(pointer_type_record(types, opaque_e->type_id) != nullptr);
        }
        if (opaque_t) {
            CHECK(opaque_t->base_type_id == 0);
            CHECK(pointer_type_record(types, opaque_t->type_id) != nullptr);
        }
        // const S* uses a distinct const opaque record and const pointer.
        const rcif::TypeRecord* opaque_s_const = named_type_record_with_flags(
            types, strings, rcif::TypeKind::Nominal, "S",
            rcif::kTypeFlagConst);
        CHECK(opaque_s_const != nullptr);
        if (opaque_s_const) {
            CHECK(opaque_s_const->base_type_id == 0);
            CHECK(pointer_type_record(types, opaque_s_const->type_id) != nullptr);
        }
        // type P S* and type A S*[2] keep the pointer/array record identity.
        const rcif::TypeRecord* p_alias =
            named_type_record(types, strings, rcif::TypeKind::Nominal, "P");
        const rcif::TypeRecord* a_alias =
            named_type_record(types, strings, rcif::TypeKind::Nominal, "A");
        CHECK(p_alias != nullptr);
        CHECK(a_alias != nullptr);
        if (p_alias && opaque_s) {
            const rcif::TypeRecord* base = types.find(p_alias->base_type_id);
            CHECK(base != nullptr && base->kind == rcif::TypeKind::Pointer);
            if (base) CHECK(base->base_type_id == opaque_s->type_id);
        }
        const rcif::TypeRecord* s_pointer =
            opaque_s ? pointer_type_record(types, opaque_s->type_id) : nullptr;
        if (a_alias && s_pointer) {
            const rcif::TypeRecord* base = types.find(a_alias->base_type_id);
            CHECK(base != nullptr && base->kind == rcif::TypeKind::Array);
            if (base) CHECK(base->base_type_id == s_pointer->type_id);
        }
        // gs ge gt gc gp ga
        CHECK(globals.globals.size() == 6);
        CHECK(module.functions.size() == 1);
        if (module.functions.size() == 1) {
            CHECK(module.functions[0].local_count == 3);
        }
    }
    {
        // Opaque records are interned lazily: an unused forward declaration
        // adds no TYPES entry.
        Lowered lowered = lower_source("struct U;\nint main() { return 0; }\n");
        if (expect_lowered(lowered, "unused incomplete named type")) {
            const rcif::TypeTable types = lowered.parsed.types();
            const rcif::StringTable strings = lowered.parsed.strings();
            CHECK(named_type_record(types, strings, rcif::TypeKind::Nominal,
                                    "U") == nullptr);
        }
    }
    {
        // M4: lvalue-reference parameters/returns and rvalue-reference
        // parameters over never-completed targets lower as 8-byte addresses
        // whose target is the opaque record.
        Lowered lowered = lower_source(
            "struct S;\n"
            "void touch(S& r) { }\n"
            "S& get(S& r) { return r; }\n"
            "void take_rv(S&& r) { }\n"
            "int main() { return 0; }\n");
        if (!expect_lowered(lowered, "incomplete reference signatures")) return;
        const rcif::TypeTable types = lowered.parsed.types();
        const rcif::StringTable strings = lowered.parsed.strings();
        const rcif::SymbolTable symbols = lowered.parsed.symbols();
        const rcif::TypeRecord* opaque_s =
            named_type_record(types, strings, rcif::TypeKind::Nominal, "S");
        CHECK(opaque_s != nullptr);
        const rcif::Symbol* touch =
            symbol_named(symbols, strings, rcif::SymbolKind::Function, "touch");
        const rcif::Symbol* get =
            symbol_named(symbols, strings, rcif::SymbolKind::Function, "get");
        const rcif::Symbol* take_rv =
            symbol_named(symbols, strings, rcif::SymbolKind::Function, "take_rv");
        CHECK(touch != nullptr);
        CHECK(get != nullptr);
        CHECK(take_rv != nullptr);
        if (touch && opaque_s) {
            const rcif::TypeRecord* sig = types.find(touch->signature_ref);
            CHECK(sig != nullptr && sig->kind == rcif::TypeKind::Function);
            if (sig && sig->items.size() == 2) {
                const rcif::TypeRecord* param =
                    types.find(sig->items[1].type_id);
                CHECK(param != nullptr &&
                      param->kind == rcif::TypeKind::Reference);
                if (param) CHECK(param->base_type_id == opaque_s->type_id);
            } else {
                CHECK(false);
            }
        }
        if (get && opaque_s) {
            const rcif::TypeRecord* sig = types.find(get->signature_ref);
            CHECK(sig != nullptr && sig->kind == rcif::TypeKind::Function);
            if (sig && sig->items.size() == 2) {
                const rcif::TypeRecord* ret =
                    types.find(sig->items[0].type_id);
                CHECK(ret != nullptr &&
                      ret->kind == rcif::TypeKind::Reference);
                if (ret) CHECK(ret->base_type_id == opaque_s->type_id);
            } else {
                CHECK(false);
            }
        }
        if (take_rv && opaque_s) {
            const rcif::TypeRecord* sig = types.find(take_rv->signature_ref);
            CHECK(sig != nullptr && sig->kind == rcif::TypeKind::Function);
            if (sig && sig->items.size() == 2) {
                const rcif::TypeRecord* param =
                    types.find(sig->items[1].type_id);
                CHECK(param != nullptr &&
                      param->kind == rcif::TypeKind::RvalueReference);
                if (param) CHECK(param->base_type_id == opaque_s->type_id);
            } else {
                CHECK(false);
            }
        }
    }
    {
        // An rvalue-reference return to a never-completed type is represented
        // as a value return by the M0 backend ABI and has no layout; the
        // lowering rejects it with the stable lowering error.
        Lowered lowered = lower_source(
            "struct S;\nS&& f() { exit(0); }\nint main() { return 0; }\n");
        CHECK(lowered.compile_ok);
        CHECK(!lowered.lower_ok);
        if (!lowered.lower_ok) {
            const auto& entries = lowered.lowering_diagnostics.entries();
            CHECK(!entries.empty());
            if (!entries.empty()) {
                CHECK(entries.front().code == "E_LOWER_UNSUPPORTED");
            }
        }
    }
}

void test_class_object_global_lowering() {
    Lowered lowered = lower_source(
        "class C {\n"
        "    int x;\n"
        "    public {\n"
        "        C(int v) : x(v) { }\n"
        "        int get() const { return x; }\n"
        "    }\n"
        "}\n"
        "C g(5);\n"
        "int main() { return g.get(); }\n");
    if (!expect_lowered(lowered, "class-object global with argument constructor")) {
        return;
    }
    const rcif::GlobalTable globals = lowered.parsed.globals();
    const rcif::IrModule module = lowered.parsed.ir();
    const rcif::TypeTable types = lowered.parsed.types();
    const rcif::StringTable strings = lowered.parsed.strings();
    CHECK(globals.globals.size() == 1);
    if (globals.globals.size() == 1) {
        const rcif::Global& global = globals.globals[0];
        CHECK(global.init_kind == rcif::GlobalInitKind::Function);
        CHECK(global.init_ref == static_cast<std::uint64_t>(module.functions.size()));
        const rcif::TypeRecord* record = types.find(global.type_id);
        CHECK(record != nullptr && record->kind == rcif::TypeKind::Class);
        if (record) {
            // Class globals keep non-const storage (constructors receive C*);
            // the type record carries the declared field and no method items.
            CHECK(record->flags == 0);
            std::size_t fields = 0;
            bool has_x = false;
            for (const rcif::TypeItem& item : record->items) {
                if (item.role != rcif::TypeItemRole::Field) continue;
                ++fields;
                if (item.name_ref < strings.size() &&
                    strings.at(static_cast<std::uint32_t>(item.name_ref)) ==
                        "x") {
                    has_x = true;
                }
            }
            CHECK(fields == 1);
            CHECK(has_x);
        }
    }
    CHECK(module.functions.size() >= 2);
    if (!module.functions.empty()) {
        const rcif::Function& hidden = module.functions.back();
        CHECK(hidden.symbol_id == 0);
        CHECK(count_opcode(hidden, rcif::Opcode::AddrGlobal) >= 1);
        CHECK(count_opcode(hidden, rcif::Opcode::Call) >= 1);
    }
    {
        Lowered virtual_lowered = lower_source(
            "class B {\n"
            "    public {\n"
            "        virtual int f() const { return 1; }\n"
            "    }\n"
            "}\n"
            "B b;\n"
            "int main() { return b.f(); }\n");
        if (expect_lowered(virtual_lowered,
                           "virtual class-object global class-id store")) {
            const rcif::IrModule virtual_module = virtual_lowered.parsed.ir();
            CHECK(!virtual_module.functions.empty());
            if (!virtual_module.functions.empty()) {
                const rcif::Function& hidden = virtual_module.functions.back();
                CHECK(hidden.symbol_id == 0);
                CHECK(count_opcode(hidden, rcif::Opcode::AddrGlobal) >= 1);
                CHECK(count_opcode(hidden, rcif::Opcode::AddrField) >= 1);
                CHECK(count_opcode(hidden, rcif::Opcode::Store) >= 1);
            }
        }
    }
}

} // namespace

int main() {
    test_return_42();
    test_class_object_global_lowering();
    test_main_fallthrough();
    test_nonvoid_fallthrough();
    test_arithmetic_and_call();
    test_recursion();
    test_overloads_and_discarded_result();
    test_default_arguments();
    test_locals_and_assignment();
    test_blocks_and_empty_statements();
    test_shadowed_locals();
    test_return_in_nested_block();
    test_declaration_without_body_is_skipped();
    test_unreachable_code_is_ignored();
    test_unreachable_unsupported_declaration_is_ignored();
    test_if_else_both_paths();
    test_if_without_else();
    test_nested_if();
    test_while_loop();
    test_do_while();
    test_for_with_init_step_and_continue();
    test_break_and_continue_in_nested_loops();
    test_switch_dispatch_order_default_and_break();
    test_switch_fallthrough_and_no_default();
    test_switch_inside_loop_and_continue();
    test_early_returns_in_branches();
    test_unreachable_statements_after_return_in_branch();
    test_unreachable_join_for_both_returning_branches();
    test_local_scopes_across_control_flow();
    test_hidden_switch_temp_local_count();
    test_const_and_unsigned_types();
    test_scalar_constant_kinds();
    test_global_read();
    test_global_zero_initialization();
    test_const_global();
    test_global_scalar_types();
    test_global_assignment();
    test_global_local_shadowing();
    test_globals_in_control_flow_and_calls();
    test_global_namespaces();
    test_void_function();
    test_forward_declaration_is_deduplicated();
    test_no_main_required();
    test_composite_type_table();
    test_unused_unsupported_named_types_are_skipped();
    test_struct_local_initialization_copy_and_fields();
    test_struct_initializer_list_missing_nested();
    test_struct_global_zero_and_field_access();
    test_struct_global_copy_and_read();
    test_enum_values_fields_params_and_returns();
    test_enum_globals_and_unary_constants();
    test_enum_arithmetic_and_switch();
    test_nominal_scalar_casts_params_and_returns();
    test_nominal_scalar_field();
    test_nominal_scalar_derived_base();
    test_explicit_scalar_cast_expression();
    test_namespaced_enum();
    test_recursive_struct_zero_initialization();
    test_local_array_initializers();
    test_array_dynamic_index_read_write();
    test_nested_array_lvalue_paths();
    test_array_of_structs_nested_initializer();
    test_array_fields_in_struct();
    test_enum_and_nominal_scalar_arrays();
    test_global_zero_arrays();
    test_array_type_table_and_addr_elem_shape();
    test_pointer_local_and_global_zero();
    test_pointer_global_array_zero();
    test_pointer_params_returns_and_defaults();
    test_pointer_address_of_forms();
    test_pointer_deref_member_and_index_paths();
    test_pointer_comparison_and_casts();
    test_pointer_struct_void_and_indirect_params();
    test_pointer_struct_fields_and_arrays();
    test_pointer_struct_global_zero();
    test_pointer_to_pointer_array_struct_and_void();
    test_self_referential_struct_pointer();
    test_pointer_with_by_value_struct_recursion();
    test_pointer_to_array_params_and_indexing();
    test_pointer_to_enum_and_nominal_scalar();
    test_pointer_global_runtime_initialization();
    test_pointer_rejections();
    test_pointer_lowering_guards();
    test_lowering_rejects_nested_arrays_and_array_copies();
    test_reference_local_bind_read_write_address();
    test_reference_parameter_mutation_and_calls();
    test_reference_return_and_lvalue_call_forms();
    test_reference_chain_calls();
    test_reference_overloads_and_const_binding();
    test_reference_auto_and_folding();
    test_reference_signatures_for_all_target_kinds();
    test_reference_struct_field_and_array_element_targets();
    test_reference_recursive_params();
    test_reference_call_lvalue_chains();
    test_reference_value_use_assignment_edge_cases();
    test_reference_handbuilt_rejections();
    test_rvalue_reference_parameter_temporary_lowering();
    test_rvalue_reference_parameter_value_forms();
    test_rvalue_reference_temporary_copy_and_mutation();
    test_rvalue_reference_multiple_nested_recursive_calls();
    test_rvalue_reference_overloads_and_signature_distinction();
    test_rvalue_reference_return_lowering();
    test_rvalue_reference_signature_target_kinds();
    test_rvalue_reference_rejections();
    test_global_runtime_initialization();
    test_composite_rejections();
    test_rejections();
    test_ternary_lowering();
    test_logical_short_circuit_lowering();
    test_compound_assignment_lowering();
    test_incdec_lowering();
    test_sizeof_lowering();
    test_null_scalar_lowering();
    test_exit_lowering();
    test_function_value_type_table_and_calls();
    test_function_value_params_returns_and_target_selection();
    test_function_value_struct_array_and_global_init();
    test_global_init_hidden_function_shape();
    test_function_value_reference_and_indirect_reference_returns();
    test_function_value_nominal_callback_and_sizeof();
    test_function_value_forward_void_and_nested_returns();
    test_struct_abi_direct_calls_params_and_returns();
    test_struct_abi_indirect_calls_and_function_values();
    test_struct_return_rvalue_member_and_index_access();
    test_struct_abi_defaults_globals_ternary_and_element_stores();
    test_nominal_array_and_pointer_storage();
    test_nominal_pointer_casts_and_type_table();
    test_nominal_pointer_parameters_and_nominal_array_pointers();
    test_nominal_array_value_abi();
    test_nominal_array_checker_rules();
    test_nominal_composite_array_storage();
    test_nominal_array_and_pointer_unsupported_cases();
    test_named_pointee_const_type_records();
    test_rvalue_reference_struct_targets();
    test_incomplete_pointer_targets();
    test_host_import_lowering();

    std::cout << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
