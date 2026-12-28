#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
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
// Global variable rejections
// ---------------------------------------------------------------------------

void test_global_rejections() {
    expect_rejected("pointer global",
                    "int* gp; int main() { return 0; }", 1);
    expect_rejected("array global",
                    "int[2] ga; int main() { return 0; }", 1);
    expect_rejected("global binary initializer",
                    "int g = 1 + 2; int main() { return g; }", 1);
    expect_rejected("global name initializer",
                    "int a = 1;\nint b = a;\nint main() { return b; }\n", 2);
    expect_rejected("global call initializer",
                    "int f() { return 1; }\nint g = f();\nint main() { return g; }\n",
                    2);
    expect_rejected("global cast initializer",
                    "int g = (int)1; int main() { return g; }", 1);
    expect_rejected("global null initializer",
                    "bool g = null; int main() { return 0; }", 1);
    // An unsupported initializer must fail at its own location even when it is
    // nested inside a supported unary operator.
    expect_rejected("nested unsupported global initializer",
                    "int a = 1;\nint b = -a;\nint main() { return b; }\n", 2);
}

// ---------------------------------------------------------------------------
// Rejections
// ---------------------------------------------------------------------------

void test_rejections() {
    expect_rejected("increment in for step",
                    "int main() { for (int i = 0; i < 1; i++) { } return 0; }");
    expect_rejected("top-level struct",
                    "struct S { int a; } int main() { return 0; }");
    expect_rejected("top-level enum",
                    "enum E { A, B } int main() { return 0; }");
    expect_rejected("top-level type declaration",
                    "type UserID int int main() { return 0; }");
    expect_rejected("pointer local",
                    "int main() { int x = 1; int* p = &x; return x; }");
    expect_rejected("reference local",
                    "int main() { int x = 1; int& r = x; return r; }");
    expect_rejected("array local",
                    "int main() { int[2] a = {1, 2}; return 0; }");
    expect_rejected("host call",
                    "int main() { print(1); return 0; }");
    expect_rejected("explicit cast",
                    "int main() { return (int)1; }");
    expect_rejected("sizeof",
                    "int main() { unsigned long s = sizeof(int); return 0; }");
    expect_rejected("null literal",
                    "int main() { bool b = null; return 0; }");
    expect_rejected("ternary",
                    "int main() { return true ? 1 : 2; }");
    expect_rejected(
        "short-circuit and",
        "bool both(bool a, bool b) { return a && b; } "
        "int main() { return 0; }");
    expect_rejected(
        "short-circuit or",
        "bool either(bool a, bool b) { return a || b; } "
        "int main() { return 0; }");
    expect_rejected("compound assignment",
                    "int main() { int x = 0; x += 1; return x; }");
    expect_rejected("increment",
                    "int main() { int x = 0; x++; return x; }");
    expect_rejected("exit statement",
                    "int main() { exit(0); }");
    expect_rejected(
        "call to declaration without definition",
        "int f(int x); int main() { return f(1); }");
    expect_rejected(
        "non-void function fallthrough",
        "int f() { } int main() { return 0; }");
    expect_rejected(
        "unsupported default expression",
        "int f(int a = (int)1) { return a; } int main() { return f(); }");
    expect_rejected(
        "unsupported construct location",
        "int main() {\n"
        "  int x = 1;\n"
        "  x += 1;\n"
        "  return 0;\n"
        "}\n",
        3);
}

} // namespace

int main() {
    test_return_42();
    test_main_fallthrough();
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
    test_global_rejections();
    test_rejections();

    std::cout << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
