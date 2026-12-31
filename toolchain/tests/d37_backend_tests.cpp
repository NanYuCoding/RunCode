// D37 backend stage-1 tests (D17 RCIF1 IR -> D37 instructions).
//
// Self-contained: no test framework.  Source programs are compiled with the
// real compiler + D17 lowering, then passed to rc::backend::lower_to_d37.
// Hand-built RcifFile mutations cover rejection paths and unreachable blocks.

#include "rc/backend/d37_backend.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {

namespace rcif = rc::format::rcif;
using rc::format::RCSInstr;
using rc::format::RCSOpcode;
using rc::format::RCSVerifyLimits;
using rc::format::RCSVerifyResult;
using rc::format::rcs_flags;
using rc::format::rcs_opcode;
using rc::format::rcs_opcode_name;
using rc::format::rcs_verify_stream;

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
    rc::Program program;
    rc::Diagnostics compile_diagnostics;
    rc::Diagnostics lowering_diagnostics;
    rcif::RcifFile file;
};

Lowered lower_source(const char* source,
                     const rc::HostTable& hosts = rc::defaultHostTable()) {
    Lowered result;
    rc::Compiler compiler(hosts);
    result.compile_ok = compiler.compile(source, result.program,
                                         result.compile_diagnostics, false);
    if (!result.compile_ok) return result;
    result.lower_ok = rc::lower_to_rcif(result.program, compiler.hosts(),
                                        result.file, result.lowering_diagnostics);
    return result;
}

bool verify_module(const rc::backend::D37Module& module) {
    RCSVerifyLimits limits;
    limits.constant_count = static_cast<std::uint32_t>(module.constants.size());
    limits.global_count = static_cast<std::uint32_t>(module.globals.size());
    limits.function_count = static_cast<std::uint32_t>(module.functions.size());
    limits.import_count = static_cast<std::uint32_t>(module.imports.size());
    for (const rc::backend::D37Function& function : module.functions) {
        limits.local_count = function.max_locals;
        const RCSVerifyResult result = rcs_verify_stream(function.code, limits);
        if (!result.ok) {
            std::cerr << "stream verification failed for function "
                      << function.d17_func_id << " at pc " << result.pc << ": "
                      << rc::format::rcs_verify_error_name(result.error) << ": "
                      << result.detail << '\n';
            return false;
        }
        if (function.code.empty() || function.blocks.empty()) return false;
        if (function.blocks.front().start != 0) return false;
        std::set<std::uint32_t> starts;
        std::uint64_t cursor = 0;
        for (const rc::backend::D37Block& block : function.blocks) {
            if (block.count == 0) return false;
            if (block.start != cursor) return false;
            if (static_cast<std::uint64_t>(block.start) + block.count >
                function.code.size()) {
                return false;
            }
            starts.insert(block.start);
            cursor = static_cast<std::uint64_t>(block.start) + block.count;
        }
        if (cursor != function.code.size()) return false;
        for (const RCSInstr& instruction : function.code) {
            const std::uint8_t opcode = rcs_opcode(instruction);
            if (opcode != static_cast<std::uint8_t>(RCSOpcode::JMP) &&
                opcode != static_cast<std::uint8_t>(RCSOpcode::JZ) &&
                opcode != static_cast<std::uint8_t>(RCSOpcode::JNZ)) {
                continue;
            }
            if (instruction.a >= function.code.size()) return false;
            if (starts.find(instruction.a) == starts.end()) return false;
        }
    }
    return true;
}

bool compile_to_d37(const char* source, rc::backend::D37Module& module,
                    rcif::RcifFile* file_out = nullptr,
                    const rc::HostTable& hosts = rc::defaultHostTable()) {
    Lowered lowered = lower_source(source, hosts);
    if (!lowered.compile_ok) {
        std::cerr << "compile diagnostics:\n"
                  << lowered.compile_diagnostics.format("<test>");
        return false;
    }
    if (!lowered.lower_ok) {
        std::cerr << "lowering diagnostics:\n"
                  << lowered.lowering_diagnostics.format("<test>");
        return false;
    }
    rc::Diagnostics diagnostics;
    if (!rc::backend::lower_to_d37(lowered.file, module, diagnostics)) {
        std::cerr << "backend diagnostics:\n" << diagnostics.format("<test>");
        return false;
    }
    if (!verify_module(module)) {
        std::cerr << "module verification failed\n";
        return false;
    }
    if (file_out != nullptr) *file_out = lowered.file;
    return true;
}

const rc::backend::D37Function* find_function(const rc::backend::D37Module& module,
                                              const std::string& name) {
    for (const rcif::Symbol& symbol : module.symbols.symbols) {
        if (symbol.kind != rcif::SymbolKind::Function) continue;
        if (symbol.definition_ref >= module.functions.size()) continue;
        if (symbol.name_ref >= module.strings.entries.size()) continue;
        if (module.strings.entries[static_cast<std::size_t>(symbol.name_ref)] != name) {
            continue;
        }
        return &module.functions[static_cast<std::size_t>(symbol.definition_ref)];
    }
    return nullptr;
}

const rcif::Symbol* find_symbol(const rc::backend::D37Module& module,
                               const std::string& name, rcif::SymbolKind kind) {
    for (const rcif::Symbol& symbol : module.symbols.symbols) {
        if (symbol.kind != kind) continue;
        if (symbol.name_ref >= module.strings.entries.size()) continue;
        if (module.strings.entries[static_cast<std::size_t>(symbol.name_ref)] == name) {
            return &symbol;
        }
    }
    return nullptr;
}

bool find_global_index(const rc::backend::D37Module& module, const std::string& name,
                       std::uint64_t& index) {
    const rcif::Symbol* symbol = find_symbol(module, name, rcif::SymbolKind::Global);
    if (symbol == nullptr || symbol->definition_ref >= module.globals.size()) {
        return false;
    }
    index = symbol->definition_ref;
    return true;
}

const RCSInstr* find_instruction(const rc::backend::D37Function& function,
                                 RCSOpcode opcode) {
    for (const RCSInstr& instruction : function.code) {
        if (rcs_opcode(instruction) == static_cast<std::uint8_t>(opcode)) {
            return &instruction;
        }
    }
    return nullptr;
}

int count_opcode(const rc::backend::D37Function& function, RCSOpcode opcode) {
    int count = 0;
    for (const RCSInstr& instruction : function.code) {
        if (rcs_opcode(instruction) == static_cast<std::uint8_t>(opcode)) {
            ++count;
        }
    }
    return count;
}

int count_opcode(const rc::backend::D37Module& module, RCSOpcode opcode) {
    int count = 0;
    for (const rc::backend::D37Function& function : module.functions) {
        count += count_opcode(function, opcode);
    }
    return count;
}

std::uint64_t find_type_id(const rc::backend::D37Module& module,
                           rcif::TypeKind kind) {
    for (const rcif::TypeRecord& record : module.types.types) {
        if (record.kind != kind) continue;
        if ((record.flags & (rcif::kTypeFlagConst | rcif::kTypeFlagUnsigned)) != 0) {
            continue;
        }
        return record.type_id;
    }
    for (const rcif::TypeRecord& record : module.types.types) {
        if (record.kind == kind) return record.type_id;
    }
    return ~std::uint64_t{0};
}

const rcif::TypeRecord* find_type_record(const rc::backend::D37Module& module,
                                         std::uint64_t type_id) {
    for (const rcif::TypeRecord& record : module.types.types) {
        if (record.type_id == type_id) return &record;
    }
    return nullptr;
}

std::uint64_t find_type_id_in_file(const rcif::RcifFile& file,
                                   rcif::TypeKind kind) {
    const rcif::TypeTable types = file.types();
    for (const rcif::TypeRecord& record : types.types) {
        if (record.kind == kind) return record.type_id;
    }
    return ~std::uint64_t{0};
}

void test_arithmetic_and_signedness() {
    rc::backend::D37Module module;
    const bool ok = compile_to_d37(
        R"(
int add(int a, int b) { return a + b; }
int sub(int a, int b) { return a - b; }
int mul(int a, int b) { return a * b; }
int divi(int a, int b) { return a / b; }
int modi(int a, int b) { return a % b; }
int neg(int a) { return -a; }
int band(int a, int b) { return a & b; }
int bor(int a, int b) { return a | b; }
int bxor(int a, int b) { return a ^ b; }
int bnot(int a) { return ~a; }
int shl(int a, int b) { return a << b; }
int shr(int a, int b) { return a >> b; }
bool eq(int a, int b) { return a == b; }
bool ne(int a, int b) { return a != b; }
bool lt(int a, int b) { return a < b; }
bool le(int a, int b) { return a <= b; }
bool gt(int a, int b) { return a > b; }
bool ge(int a, int b) { return a >= b; }
bool lnot(bool a) { return !a; }
unsigned int udiv(unsigned int a, unsigned int b) { return a / b; }
int sdiv(int a, int b) { return a / b; }
unsigned int ushr(unsigned int a, unsigned int b) { return a >> b; }
int sshr(int a, int b) { return a >> b; }
bool ult(unsigned int a, unsigned int b) { return a < b; }
long lmul(long a, long b) { return a * b; }
)",
        module);
    CHECK(ok);
    if (!ok) return;

    CHECK(count_opcode(module, RCSOpcode::ADD) == 1);
    CHECK(count_opcode(module, RCSOpcode::SUB) == 1);
    CHECK(count_opcode(module, RCSOpcode::MUL) == 2);
    CHECK(count_opcode(module, RCSOpcode::DIV) == 3);
    CHECK(count_opcode(module, RCSOpcode::MOD) == 1);
    CHECK(count_opcode(module, RCSOpcode::NEG) == 1);
    CHECK(count_opcode(module, RCSOpcode::BAND) == 1);
    CHECK(count_opcode(module, RCSOpcode::BOR) == 1);
    CHECK(count_opcode(module, RCSOpcode::BXOR) == 1);
    CHECK(count_opcode(module, RCSOpcode::BNOT) == 1);
    CHECK(count_opcode(module, RCSOpcode::SHL) == 1);
    CHECK(count_opcode(module, RCSOpcode::SHR) == 3);
    CHECK(count_opcode(module, RCSOpcode::EQ) == 1);
    CHECK(count_opcode(module, RCSOpcode::NE) == 1);
    CHECK(count_opcode(module, RCSOpcode::LT) == 2);
    CHECK(count_opcode(module, RCSOpcode::LE) == 1);
    CHECK(count_opcode(module, RCSOpcode::GT) == 1);
    CHECK(count_opcode(module, RCSOpcode::GE) == 1);
    CHECK(count_opcode(module, RCSOpcode::NOT) == 1);

    const rc::backend::D37Function* divi = find_function(module, "divi");
    const rc::backend::D37Function* udiv = find_function(module, "udiv");
    const rc::backend::D37Function* sdiv = find_function(module, "sdiv");
    const rc::backend::D37Function* shr = find_function(module, "shr");
    const rc::backend::D37Function* ushr = find_function(module, "ushr");
    const rc::backend::D37Function* sshr = find_function(module, "sshr");
    const rc::backend::D37Function* lmul = find_function(module, "lmul");
    const rc::backend::D37Function* ult = find_function(module, "ult");
    const rc::backend::D37Function* eq = find_function(module, "eq");
    const rc::backend::D37Function* lnot = find_function(module, "lnot");
    const rc::backend::D37Function* bnot = find_function(module, "bnot");
    CHECK(divi != nullptr && udiv != nullptr && sdiv != nullptr);
    CHECK(shr != nullptr && ushr != nullptr && sshr != nullptr);
    CHECK(lmul != nullptr && ult != nullptr && eq != nullptr);
    CHECK(lnot != nullptr && bnot != nullptr);
    if (divi == nullptr || udiv == nullptr || sdiv == nullptr || shr == nullptr ||
        ushr == nullptr || sshr == nullptr || lmul == nullptr || ult == nullptr ||
        eq == nullptr || lnot == nullptr || bnot == nullptr) {
        return;
    }
    const RCSInstr* divi_div = find_instruction(*divi, RCSOpcode::DIV);
    const RCSInstr* udiv_div = find_instruction(*udiv, RCSOpcode::DIV);
    const RCSInstr* sdiv_div = find_instruction(*sdiv, RCSOpcode::DIV);
    const RCSInstr* shr_shift = find_instruction(*shr, RCSOpcode::SHR);
    const RCSInstr* ushr_shift = find_instruction(*ushr, RCSOpcode::SHR);
    const RCSInstr* sshr_shift = find_instruction(*sshr, RCSOpcode::SHR);
    const RCSInstr* lmul_mul = find_instruction(*lmul, RCSOpcode::MUL);
    const RCSInstr* ult_lt = find_instruction(*ult, RCSOpcode::LT);
    const RCSInstr* eq_eq = find_instruction(*eq, RCSOpcode::EQ);
    const RCSInstr* lnot_not = find_instruction(*lnot, RCSOpcode::NOT);
    const RCSInstr* bnot_bnot = find_instruction(*bnot, RCSOpcode::BNOT);
    CHECK(divi_div != nullptr && udiv_div != nullptr && sdiv_div != nullptr);
    CHECK(shr_shift != nullptr && ushr_shift != nullptr && sshr_shift != nullptr);
    CHECK(lmul_mul != nullptr && ult_lt != nullptr && eq_eq != nullptr);
    CHECK(lnot_not != nullptr && bnot_bnot != nullptr);
    if (divi_div != nullptr) CHECK((rcs_flags(*divi_div) & rc::format::kRcsFlagSigned) != 0);
    if (udiv_div != nullptr) CHECK((rcs_flags(*udiv_div) & rc::format::kRcsFlagSigned) == 0);
    if (sdiv_div != nullptr) CHECK((rcs_flags(*sdiv_div) & rc::format::kRcsFlagSigned) != 0);
    if (shr_shift != nullptr) CHECK((rcs_flags(*shr_shift) & rc::format::kRcsFlagSigned) != 0);
    if (ushr_shift != nullptr) CHECK((rcs_flags(*ushr_shift) & rc::format::kRcsFlagSigned) == 0);
    if (sshr_shift != nullptr) CHECK((rcs_flags(*sshr_shift) & rc::format::kRcsFlagSigned) != 0);
    if (lmul_mul != nullptr) CHECK((rcs_flags(*lmul_mul) & rc::format::kRcsFlagSigned) != 0);
    if (ult_lt != nullptr) CHECK((rcs_flags(*ult_lt) & rc::format::kRcsFlagSigned) == 0);
    if (eq_eq != nullptr) CHECK((rcs_flags(*eq_eq) & rc::format::kRcsFlagSigned) != 0);
    if (lnot_not != nullptr) CHECK((rcs_flags(*lnot_not) & rc::format::kRcsFlagSigned) == 0);
    if (bnot_bnot != nullptr) CHECK((rcs_flags(*bnot_bnot) & rc::format::kRcsFlagSigned) != 0);
}

void test_locals_params_and_direct_calls() {
    rc::backend::D37Module module;
    rcif::RcifFile file;
    const bool ok = compile_to_d37(
        R"(
int fact(int n) {
    if (n <= 1) {
        return 1;
    }
    return n * fact(n - 1);
}
int add(int a, int b) {
    int c = a;
    c = c + b;
    return c;
}
int main() { return add(fact(4), 5); }
)",
        module, &file);
    CHECK(ok);
    if (!ok) return;

    CHECK(module.functions.size() == 3);
    CHECK(module.functions[0].func_id == 0);
    CHECK(module.functions[1].func_id == 1);
    CHECK(module.functions[2].func_id == 2);
    CHECK(module.functions[0].d17_func_id == 1);
    CHECK(module.functions[1].d17_func_id == 2);
    CHECK(module.functions[2].d17_func_id == 3);
    for (std::size_t i = 0; i < module.functions.size(); ++i) {
        CHECK(module.functions[i].func_id == i);
    }

    const rc::backend::D37Function* fact = find_function(module, "fact");
    const rc::backend::D37Function* add = find_function(module, "add");
    const rc::backend::D37Function* main = find_function(module, "main");
    CHECK(fact != nullptr && add != nullptr && main != nullptr);
    if (fact == nullptr || add == nullptr || main == nullptr) return;
    CHECK(fact->parameter_count == 1);
    CHECK(add->parameter_count == 2);
    CHECK(main->parameter_count == 0);
    CHECK(add->max_locals == 3);
    CHECK(add->max_stack == 2);

    // ARG 0/1 -> LOAD_LOCAL 0/1, then the parameter binding (LOCAL_ADDR +
    // STORE_IND) and the local c at slot 2.
    CHECK(add->code.size() >= 6);
    if (add->code.size() >= 6) {
        CHECK(rcs_opcode(add->code[0]) == static_cast<std::uint8_t>(RCSOpcode::LOAD_LOCAL));
        CHECK(add->code[0].a == 0);
        CHECK(rcs_opcode(add->code[1]) == static_cast<std::uint8_t>(RCSOpcode::LOCAL_ADDR));
        CHECK(add->code[1].a == 0);
        CHECK(rcs_opcode(add->code[2]) == static_cast<std::uint8_t>(RCSOpcode::STORE_IND));
        CHECK(rcs_opcode(add->code[3]) == static_cast<std::uint8_t>(RCSOpcode::LOAD_LOCAL));
        CHECK(add->code[3].a == 1);
        CHECK(rcs_opcode(add->code[4]) == static_cast<std::uint8_t>(RCSOpcode::LOCAL_ADDR));
        CHECK(add->code[4].a == 1);
        CHECK(rcs_opcode(add->code[5]) == static_cast<std::uint8_t>(RCSOpcode::STORE_IND));
    }
    bool add_loads_local2 = false;
    bool add_addresses_local2 = false;
    for (const RCSInstr& instruction : add->code) {
        const std::uint8_t opcode = rcs_opcode(instruction);
        if (opcode == static_cast<std::uint8_t>(RCSOpcode::LOAD_LOCAL) &&
            instruction.a == 2) {
            add_loads_local2 = true;
        }
        if (opcode == static_cast<std::uint8_t>(RCSOpcode::LOCAL_ADDR) &&
            instruction.a == 2) {
            add_addresses_local2 = true;
        }
    }
    CHECK(add_loads_local2);
    CHECK(add_addresses_local2);

    // Direct calls use the D37 function id, not the D17 func_id.  `fact` is
    // D37 id 0 (D17 id 1) and recurses through CALL a=0.
    CHECK(count_opcode(*fact, RCSOpcode::CALL) == 1);
    const RCSInstr* recursive = find_instruction(*fact, RCSOpcode::CALL);
    CHECK(recursive != nullptr);
    if (recursive != nullptr) {
        CHECK(recursive->a == 0);
        CHECK(recursive->b == 1);
    }
    const RCSInstr* add_call = find_instruction(*add, RCSOpcode::CALL);
    CHECK(add_call == nullptr);
    // main calls add (D37 id 1, argc 2) and fact (D37 id 0, argc 1).
    bool main_calls_add = false;
    bool main_calls_fact = false;
    for (const RCSInstr& instruction : main->code) {
        if (rcs_opcode(instruction) != static_cast<std::uint8_t>(RCSOpcode::CALL)) {
            continue;
        }
        if (instruction.a == 1 && instruction.b == 2) main_calls_add = true;
        if (instruction.a == 0 && instruction.b == 1) main_calls_fact = true;
    }
    CHECK(main_calls_add);
    CHECK(main_calls_fact);

    // Function symbols' definition_ref is remapped to the D37 function id.
    const rcif::Symbol* fact_symbol =
        find_symbol(module, "fact", rcif::SymbolKind::Function);
    CHECK(fact_symbol != nullptr);
    if (fact_symbol != nullptr) {
        CHECK(fact_symbol->definition_ref == 0);
        CHECK(module.functions[0].symbol_id == fact_symbol->symbol_id);
    }

    // max_locals preserves the D17 local_count (including hidden temps).
    const rcif::IrModule ir = file.ir();
    for (const rc::backend::D37Function& function : module.functions) {
        for (const rcif::Function& source : ir.functions) {
            if (source.func_id != function.d17_func_id) continue;
            CHECK(function.max_locals >= source.local_count);
            CHECK(function.max_locals >= function.parameter_count);
        }
    }
}

void test_control_flow_and_branch_boundaries() {
    rc::backend::D37Module module;
    const bool ok = compile_to_d37(
        R"(
int f(int n) {
    int s = 0;
    int i = 0;
    while (i < n) {
        if (i % 2 == 0) {
            s = s + i;
        }
        i = i + 1;
    }
    return s;
}
)",
        module);
    CHECK(ok);
    if (!ok) return;
    const rc::backend::D37Function* f = find_function(module, "f");
    CHECK(f != nullptr);
    if (f == nullptr) return;
    CHECK(f->blocks.size() >= 5);
    CHECK(f->max_locals == 3);
    CHECK(f->max_stack == 2);
    CHECK(count_opcode(*f, RCSOpcode::JZ) == 2);
    CHECK(count_opcode(*f, RCSOpcode::JMP) >= 4);
    const RCSInstr* lt = find_instruction(*f, RCSOpcode::LT);
    const RCSInstr* mod = find_instruction(*f, RCSOpcode::MOD);
    CHECK(lt != nullptr && mod != nullptr);
    if (lt != nullptr) CHECK((rcs_flags(*lt) & rc::format::kRcsFlagSigned) != 0);
    if (mod != nullptr) CHECK((rcs_flags(*mod) & rc::format::kRcsFlagSigned) != 0);

    // Every D17 COND_BR becomes JZ <false> immediately followed by
    // JMP <true>.
    for (std::size_t i = 0; i < f->code.size(); ++i) {
        if (rcs_opcode(f->code[i]) != static_cast<std::uint8_t>(RCSOpcode::JZ)) {
            continue;
        }
        CHECK(i + 1 < f->code.size());
        if (i + 1 < f->code.size()) {
            CHECK(rcs_opcode(f->code[i + 1]) ==
                  static_cast<std::uint8_t>(RCSOpcode::JMP));
        }
    }
    // verify_module already checked targets, but assert the block map is
    // exhaustive and every branch lands on a block start.
    std::set<std::uint32_t> starts;
    for (const rc::backend::D37Block& block : f->blocks) starts.insert(block.start);
    CHECK(starts.size() == f->blocks.size());
    CHECK(starts.count(0) == 1);
    for (const RCSInstr& instruction : f->code) {
        const std::uint8_t opcode = rcs_opcode(instruction);
        if (opcode == static_cast<std::uint8_t>(RCSOpcode::JMP) ||
            opcode == static_cast<std::uint8_t>(RCSOpcode::JZ) ||
            opcode == static_cast<std::uint8_t>(RCSOpcode::JNZ)) {
            CHECK(instruction.a < f->code.size());
            CHECK(starts.count(instruction.a) == 1);
        }
    }
}

void test_unreachable_join_is_skipped() {
    rc::backend::D37Module module;
    rcif::RcifFile file;
    const bool ok = compile_to_d37(
        R"(
int f(int x) {
    if (x > 0) {
        return 1;
    } else {
        return 2;
    }
    return 3;
}
)",
        module, &file);
    CHECK(ok);
    if (!ok) return;
    const rc::backend::D37Function* f = find_function(module, "f");
    CHECK(f != nullptr);
    if (f == nullptr) return;
    const rcif::IrModule ir = file.ir();
    CHECK(ir.functions.size() == 1);
    if (ir.functions.size() == 1) {
        CHECK(ir.functions[0].blocks.size() == 4);
        CHECK(ir.functions[0].blocks[3].instructions.back().opcode ==
              static_cast<std::uint16_t>(rcif::Opcode::Unreachable));
    }
    CHECK(f->blocks.size() == 3);
    for (const rc::backend::D37Block& block : f->blocks) {
        CHECK(block.d17_block_id != 3);
    }
    CHECK(count_opcode(*f, RCSOpcode::RET) == 2);
}

void test_globals_zero_const_and_address() {
    rc::backend::D37Module module;
    const bool ok = compile_to_d37(
        R"(
int g;
int h = 5;
int* p() { return &g; }
int f() { return g + h; }
)",
        module);
    CHECK(ok);
    if (!ok) return;
    CHECK(module.globals.size() == 2);
    if (module.globals.size() != 2) return;
    std::uint64_t g_index = 0;
    std::uint64_t h_index = 0;
    CHECK(find_global_index(module, "g", g_index));
    CHECK(find_global_index(module, "h", h_index));
    CHECK(g_index == 0);
    CHECK(h_index == 1);
    CHECK(module.globals[0].global_id == 1);
    CHECK(module.globals[1].global_id == 2);
    CHECK(module.globals[0].init_kind == rcif::GlobalInitKind::Zero);
    CHECK(module.globals[0].init_ref == 0);
    CHECK(module.globals[1].init_kind == rcif::GlobalInitKind::Const);
    CHECK(module.globals[1].init_ref < module.constants.size());
    if (module.globals[1].init_ref < module.constants.size()) {
        const rcif::Constant& constant =
            module.constants[static_cast<std::size_t>(module.globals[1].init_ref)];
        CHECK(constant.kind == rcif::ConstKind::I64);
        CHECK(constant.i64_value == 5);
    }
    CHECK(module.globals[0].type_id == find_type_id(module, rcif::TypeKind::Int));
    CHECK(find_type_record(module, module.globals[0].type_id) != nullptr);

    const rcif::Symbol* g_symbol =
        find_symbol(module, "g", rcif::SymbolKind::Global);
    const rcif::Symbol* h_symbol =
        find_symbol(module, "h", rcif::SymbolKind::Global);
    CHECK(g_symbol != nullptr && h_symbol != nullptr);
    if (g_symbol != nullptr) CHECK(g_symbol->definition_ref == 0);
    if (h_symbol != nullptr) CHECK(h_symbol->definition_ref == 1);

    const rc::backend::D37Function* p = find_function(module, "p");
    const rc::backend::D37Function* f = find_function(module, "f");
    CHECK(p != nullptr && f != nullptr);
    if (p == nullptr || f == nullptr) return;
    const RCSInstr* addr = find_instruction(*p, RCSOpcode::GLOBAL_ADDR);
    CHECK(addr != nullptr);
    if (addr != nullptr) CHECK(addr->a == 0);
    bool loads_g = false;
    bool loads_h = false;
    for (const RCSInstr& instruction : f->code) {
        if (rcs_opcode(instruction) != static_cast<std::uint8_t>(RCSOpcode::LOAD_GLOBAL)) {
            continue;
        }
        if (instruction.a == 0) loads_g = true;
        if (instruction.a == 1) loads_h = true;
    }
    CHECK(loads_g);
    CHECK(loads_h);
    // Type ids of globals stay D17 type ids.
    CHECK(module.globals[0].type_id != 0);
    CHECK(module.globals[1].type_id != 0);
}

void test_runtime_global_init_function() {
    rc::backend::D37Module module;
    const bool ok = compile_to_d37(
        R"(
int f() { return 4; }
int h = f();
int main() { return h; }
)",
        module);
    CHECK(ok);
    if (!ok) return;
    CHECK(module.functions.size() == 3);
    if (module.functions.size() != 3) return;
    const rc::backend::D37Function* hidden = nullptr;
    for (const rc::backend::D37Function& function : module.functions) {
        if (function.symbol_id == 0) {
            hidden = &function;
            break;
        }
    }
    CHECK(hidden != nullptr);
    if (hidden == nullptr) return;
    CHECK(hidden->func_id == 2);
    CHECK(hidden->d17_func_id == 3);
    CHECK(hidden->parameter_count == 0);
    CHECK(hidden->return_type_id == 0);
    CHECK(hidden->blocks.size() == 1);
    CHECK(find_instruction(*hidden, RCSOpcode::RET_VOID) != nullptr);
    CHECK(count_opcode(*hidden, RCSOpcode::CALL) == 1);
    const RCSInstr* call = find_instruction(*hidden, RCSOpcode::CALL);
    CHECK(call != nullptr);
    if (call != nullptr) {
        CHECK(call->a == 0); // f's D37 id
        CHECK(call->b == 0);
    }
    CHECK(module.globals.size() == 1);
    if (module.globals.size() == 1) {
        CHECK(module.globals[0].init_kind == rcif::GlobalInitKind::Function);
        CHECK(module.globals[0].init_ref == 2);
    }
    const rcif::Symbol* h_symbol =
        find_symbol(module, "h", rcif::SymbolKind::Global);
    CHECK(h_symbol != nullptr);
    if (h_symbol != nullptr) CHECK(h_symbol->definition_ref == 0);
}

void test_exit_and_ordinary_returns() {
    rc::backend::D37Module module;
    const bool ok = compile_to_d37(
        R"(
void v() { }
int f() { return 1; }
int main() { exit(7); return 0; }
)",
        module);
    CHECK(ok);
    if (!ok) return;
    const rc::backend::D37Function* v = find_function(module, "v");
    const rc::backend::D37Function* f = find_function(module, "f");
    const rc::backend::D37Function* main = find_function(module, "main");
    CHECK(v != nullptr && f != nullptr && main != nullptr);
    if (v == nullptr || f == nullptr || main == nullptr) return;
    CHECK(count_opcode(*v, RCSOpcode::RET_VOID) == 1);
    CHECK(count_opcode(*v, RCSOpcode::RET) == 0);
    const rcif::TypeRecord* void_return = find_type_record(module, v->return_type_id);
    CHECK(void_return != nullptr);
    if (void_return != nullptr) CHECK(void_return->kind == rcif::TypeKind::Void);
    CHECK(count_opcode(*f, RCSOpcode::EXIT) == 0);
    CHECK(count_opcode(*f, RCSOpcode::RET) == 1);
    CHECK(count_opcode(*main, RCSOpcode::EXIT) == 1);
    CHECK(count_opcode(*main, RCSOpcode::RET) == 0);
    CHECK(count_opcode(*main, RCSOpcode::RET_VOID) == 0);
    const RCSInstr* last = &main->code.back();
    CHECK(rcs_opcode(*last) == static_cast<std::uint8_t>(RCSOpcode::EXIT));
    // The D17 UNREACHABLE emitted after EXIT is a structural terminator and is
    // dropped; main has a single block ending in EXIT.
    CHECK(main->blocks.size() == 1);
    CHECK(main->max_stack == 1);
    CHECK(main->return_type_id == find_type_id(module, rcif::TypeKind::Int));
}

// M0 F1: reachable D17 UNREACHABLE without a preceding EXIT is the fallthrough
// trap and must map to the additive D37 UNREACHABLE, while main's implicit 0
// and void implicit returns keep their ordinary RET forms.
void test_nonvoid_fallthrough() {
    {
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            "int f(bool x) { if (x) { return 1; } }\n"
            "int main() { return 0; }\n",
            module);
        CHECK(ok);
        if (!ok) return;
        const rc::backend::D37Function* f = find_function(module, "f");
        const rc::backend::D37Function* main_function =
            find_function(module, "main");
        CHECK(f != nullptr && main_function != nullptr);
        if (f == nullptr || main_function == nullptr) return;
        CHECK(count_opcode(*f, RCSOpcode::RET) == 1);
        CHECK(count_opcode(*f, RCSOpcode::UNREACHABLE) == 1);
        CHECK(count_opcode(*f, RCSOpcode::EXIT) == 0);
        CHECK(count_opcode(*main_function, RCSOpcode::RET) == 1);
        CHECK(count_opcode(*main_function, RCSOpcode::UNREACHABLE) == 0);
    }
    {
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            "void v() { }\n"
            "int& r() { }\n"
            "int main() { return 0; }\n",
            module);
        CHECK(ok);
        if (!ok) return;
        const rc::backend::D37Function* v = find_function(module, "v");
        const rc::backend::D37Function* r = find_function(module, "r");
        CHECK(v != nullptr && r != nullptr);
        if (v == nullptr || r == nullptr) return;
        CHECK(count_opcode(*v, RCSOpcode::RET_VOID) == 1);
        CHECK(count_opcode(*v, RCSOpcode::UNREACHABLE) == 0);
        CHECK(count_opcode(*r, RCSOpcode::RET) == 0);
        CHECK(count_opcode(*r, RCSOpcode::RET_VOID) == 0);
        CHECK(count_opcode(*r, RCSOpcode::UNREACHABLE) == 1);
    }
}

void test_casts() {
    rc::backend::D37Module module;
    const bool ok = compile_to_d37(
        R"(
long f(int a) { return (long)a; }
int g(long a) { return (int)a; }
void* h(int* p) { return (void*)p; }
)",
        module);
    CHECK(ok);
    if (!ok) return;
    const rc::backend::D37Function* f = find_function(module, "f");
    const rc::backend::D37Function* g = find_function(module, "g");
    const rc::backend::D37Function* h = find_function(module, "h");
    CHECK(f != nullptr && g != nullptr && h != nullptr);
    if (f == nullptr || g == nullptr || h == nullptr) return;
    CHECK(f->max_stack == 2);
    CHECK(count_opcode(*f, RCSOpcode::CONVERT) == 1);
    const RCSInstr* convert_f = find_instruction(*f, RCSOpcode::CONVERT);
    CHECK(convert_f != nullptr);
    if (convert_f != nullptr) {
        CHECK(convert_f->a == f->return_type_id);
        CHECK(convert_f->b == find_type_id(module, rcif::TypeKind::Int));
    }
    const RCSInstr* convert_g = find_instruction(*g, RCSOpcode::CONVERT);
    CHECK(convert_g != nullptr);
    if (convert_g != nullptr) {
        CHECK(convert_g->a == find_type_id(module, rcif::TypeKind::Int));
        CHECK(convert_g->b == find_type_id(module, rcif::TypeKind::Long));
    }
    const RCSInstr* convert_h = find_instruction(*h, RCSOpcode::CONVERT);
    CHECK(convert_h != nullptr);
    if (convert_h != nullptr) {
        const rcif::TypeRecord* target = find_type_record(module, convert_h->a);
        const rcif::TypeRecord* source = find_type_record(module, convert_h->b);
        CHECK(target != nullptr && source != nullptr);
        if (target != nullptr) CHECK(target->kind == rcif::TypeKind::Pointer);
        if (source != nullptr) CHECK(source->kind == rcif::TypeKind::Pointer);
        CHECK(convert_h->a == h->return_type_id);
    }
}

void test_pointers_arrays_structs_and_aggregate_stack() {
    {
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            R"(
int f(int* p, int v) { *p = v; return *p; }
)",
            module);
        CHECK(ok);
        if (!ok) return;
        const rc::backend::D37Function* f = find_function(module, "f");
        CHECK(f != nullptr);
        if (f == nullptr) return;
        CHECK(f->parameter_count == 2);
        CHECK(f->max_stack == 2);
        CHECK(count_opcode(*f, RCSOpcode::LOAD_IND) == 1);
        // Two parameter bindings plus `*p = v`.
        CHECK(count_opcode(*f, RCSOpcode::STORE_IND) == 3);
        bool indirect_store = false;
        for (const RCSInstr& instruction : f->code) {
            if (rcs_opcode(instruction) == static_cast<std::uint8_t>(RCSOpcode::STORE_IND) &&
                instruction.b == find_type_id(module, rcif::TypeKind::Int)) {
                indirect_store = true;
            }
        }
        CHECK(indirect_store);
    }
    {
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            R"(
int f() { int[3] a; a[1] = 5; return a[1]; }
)",
            module);
        CHECK(ok);
        if (!ok) return;
        const rc::backend::D37Function* f = find_function(module, "f");
        CHECK(f != nullptr);
        if (f == nullptr) return;
        const std::uint64_t int_type = find_type_id(module, rcif::TypeKind::Int);
        CHECK(int_type != ~std::uint64_t{0});
        CHECK(f->max_locals == 1);
        CHECK(f->max_stack == 3);
        bool saw_elem = false;
        for (const RCSInstr& instruction : f->code) {
            if (rcs_opcode(instruction) != static_cast<std::uint8_t>(RCSOpcode::ELEM_ADDR)) {
                continue;
            }
            saw_elem = true;
            CHECK(instruction.a == 4); // sizeof(int) D17 layout stride
            CHECK(instruction.b == int_type);
        }
        CHECK(saw_elem);
        CHECK(count_opcode(*f, RCSOpcode::STORE_IND) == 4);
        CHECK(count_opcode(*f, RCSOpcode::LOAD_IND) == 1);
    }
    {
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            R"(
struct S { int a; int b; }
int f() { S s; s.a = 1; s.b = 2; return s.a + s.b; }
)",
            module);
        CHECK(ok);
        if (!ok) return;
        const rc::backend::D37Function* f = find_function(module, "f");
        CHECK(f != nullptr);
        if (f == nullptr) return;
        const std::uint64_t struct_type = find_type_id(module, rcif::TypeKind::Struct);
        CHECK(struct_type != ~std::uint64_t{0});
        CHECK(f->max_locals == 1);
        CHECK(f->max_stack == 2);
        bool saw_field0 = false;
        bool saw_field1 = false;
        for (const RCSInstr& instruction : f->code) {
            if (rcs_opcode(instruction) != static_cast<std::uint8_t>(RCSOpcode::FIELD_ADDR)) {
                continue;
            }
            CHECK(instruction.b == struct_type);
            if (instruction.a == 0) saw_field0 = true;
            if (instruction.a == 1) saw_field1 = true;
        }
        CHECK(saw_field0);
        CHECK(saw_field1);
        const rcif::TypeRecord* record = find_type_record(module, struct_type);
        CHECK(record != nullptr);
        if (record != nullptr) {
            int fields = 0;
            for (const rcif::TypeItem& item : record->items) {
                if (item.role == rcif::TypeItemRole::Field) ++fields;
            }
            CHECK(fields == 2);
        }
    }
    {
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            R"(
struct T { int a; int b; int c; }
T f(T x) { return x; }
)",
            module);
        CHECK(ok);
        if (!ok) return;
        const rc::backend::D37Function* f = find_function(module, "f");
        CHECK(f != nullptr);
        if (f == nullptr) return;
        CHECK(f->parameter_count == 1);
        CHECK(f->max_locals == 1);
        // A 3-int struct is 12 bytes -> align_up(12,8)/8 = 2 slots.  ARG
        // pushes it (2) and LOCAL_ADDR adds the binding address (1).
        CHECK(f->max_stack == 3);
        CHECK(find_instruction(*f, RCSOpcode::LOAD_IND) != nullptr);
        CHECK(find_instruction(*f, RCSOpcode::RET) != nullptr);
    }
}

void test_function_values_indirect_calls_and_load_func() {
    {
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            R"(
int add(int a, int b) { return a + b; }
int apply(int(int, int)* f, int a, int b) { return (*f)(a, b); }
int main() { return apply(&add, 3, 4); }
)",
            module);
        CHECK(ok);
        if (!ok) return;
        const rc::backend::D37Function* add = find_function(module, "add");
        const rc::backend::D37Function* apply = find_function(module, "apply");
        const rc::backend::D37Function* main = find_function(module, "main");
        CHECK(add != nullptr && apply != nullptr && main != nullptr);
        if (add == nullptr || apply == nullptr || main == nullptr) return;
        CHECK(count_opcode(module, RCSOpcode::LOAD_FUNC) == 1);
        CHECK(count_opcode(module, RCSOpcode::CALL_INDIRECT) == 1);

        const rcif::Symbol* add_symbol =
            find_symbol(module, "add", rcif::SymbolKind::Function);
        CHECK(add_symbol != nullptr);
        const RCSInstr* load_func = find_instruction(*main, RCSOpcode::LOAD_FUNC);
        CHECK(load_func != nullptr);
        if (load_func != nullptr && add_symbol != nullptr) {
            CHECK(load_func->a == 0); // add's D37 id
            CHECK(load_func->b == add_symbol->signature_ref);
        }
        const RCSInstr* indirect = find_instruction(*apply, RCSOpcode::CALL_INDIRECT);
        CHECK(indirect != nullptr);
        if (indirect != nullptr) {
            CHECK(indirect->a == 0);
            CHECK(indirect->b == 2);
        }
        const RCSInstr* convert = find_instruction(*apply, RCSOpcode::CONVERT);
        CHECK(convert != nullptr);
        if (convert != nullptr) {
            const rcif::TypeRecord* target = find_type_record(module, convert->a);
            const rcif::TypeRecord* source = find_type_record(module, convert->b);
            CHECK(target != nullptr && source != nullptr);
            if (target != nullptr) CHECK(target->kind == rcif::TypeKind::Function);
            if (source != nullptr) {
                CHECK(source->kind == rcif::TypeKind::Pointer);
                if (source->kind == rcif::TypeKind::Pointer) {
                    const rcif::TypeRecord* base = find_type_record(module, source->base_type_id);
                    CHECK(base != nullptr);
                    if (base != nullptr) CHECK(base->kind == rcif::TypeKind::Function);
                }
            }
        }
        // main calls apply with three arguments.
        bool main_calls_apply = false;
        for (const RCSInstr& instruction : main->code) {
            if (rcs_opcode(instruction) != static_cast<std::uint8_t>(RCSOpcode::CALL)) {
                continue;
            }
            if (instruction.a == 1 && instruction.b == 3) main_calls_apply = true;
        }
        CHECK(main_calls_apply);
    }
    {
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            R"(
int add(int a, int b) { return a + b; }
int main() {
    int(int, int) f = add;
    return f(2, 3);
}
)",
            module);
        CHECK(ok);
        if (!ok) return;
        const rc::backend::D37Function* main = find_function(module, "main");
        CHECK(main != nullptr);
        if (main == nullptr) return;
        CHECK(find_instruction(*main, RCSOpcode::LOAD_FUNC) != nullptr);
        const RCSInstr* indirect = find_instruction(*main, RCSOpcode::CALL_INDIRECT);
        CHECK(indirect != nullptr);
        if (indirect != nullptr) {
            CHECK(indirect->a == 0); // the function value sits in stack slot 0
            CHECK(indirect->b == 2);
        }
        CHECK(main->max_stack == 3);
    }
}

void test_native_imports() {
    {
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            R"(
int main() { int x = 3; print(x); return 0; }
)",
            module);
        CHECK(ok);
        if (!ok) return;
        CHECK(module.imports.size() == 1);
        if (module.imports.size() != 1) return;
        CHECK(module.imports[0].index == 0);
        CHECK(module.imports[0].import_id == 1);
        CHECK(module.imports[0].kind == 0);
        const rcif::TypeRecord* signature =
            find_type_record(module, module.imports[0].signature_ref);
        CHECK(signature != nullptr);
        if (signature != nullptr) {
            CHECK(signature->kind == rcif::TypeKind::Function);
            int parameters = 0;
            for (const rcif::TypeItem& item : signature->items) {
                if (item.role == rcif::TypeItemRole::Parameter) ++parameters;
            }
            CHECK(parameters == 1);
        }
        const rc::backend::D37Function* main = find_function(module, "main");
        CHECK(main != nullptr);
        if (main == nullptr) return;
        const RCSInstr* call_ext = find_instruction(*main, RCSOpcode::CALL_EXT);
        CHECK(call_ext != nullptr);
        if (call_ext != nullptr) {
            CHECK(call_ext->a == 0);
            CHECK(call_ext->b == 1);
        }
        CHECK(count_opcode(*main, RCSOpcode::CALL) == 0);
        CHECK(find_instruction(*main, RCSOpcode::POP) != nullptr);
    }
    {
        rc::HostTable hosts = rc::defaultHostTable();
        hosts.push_back(rc::HostFunction{
            "combine", rc::makeScalar(rc::TypeKind::Int),
            {rc::makeScalar(rc::TypeKind::Int), rc::makeScalar(rc::TypeKind::Int)}});
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            R"(
int main() { return combine(1, 2); }
)",
            module, nullptr, hosts);
        CHECK(ok);
        if (!ok) return;
        CHECK(module.imports.size() == 1);
        if (module.imports.size() != 1) return;
        CHECK(module.imports[0].import_id == 1);
        const rc::backend::D37Function* main = find_function(module, "main");
        CHECK(main != nullptr);
        if (main == nullptr) return;
        const RCSInstr* call_ext = find_instruction(*main, RCSOpcode::CALL_EXT);
        CHECK(call_ext != nullptr);
        if (call_ext != nullptr) {
            CHECK(call_ext->a == 0);
            CHECK(call_ext->b == 2);
        }
        CHECK(count_opcode(*main, RCSOpcode::CALL) == 0);
    }
}

void test_metadata_mapping() {
    rc::backend::D37Module module;
    rcif::RcifFile file;
    const bool ok = compile_to_d37(
        R"(
int f() { return 1234; }
int g(int x) { return x + 7; }
int main() { return f(); }
)",
        module, &file);
    CHECK(ok);
    if (!ok) return;

    const rcif::IrModule ir = file.ir();
    const rcif::ConstPool constants = file.constants();
    const rcif::TypeTable types = file.types();
    const rcif::SymbolTable symbols = file.symbols();
    const rcif::StringTable strings = file.strings();

    CHECK(module.functions.size() == ir.functions.size());
    CHECK(module.constants.size() == constants.constants.size());
    CHECK(module.types.types.size() == types.types.size());
    CHECK(module.symbols.symbols.size() == symbols.symbols.size());
    CHECK(module.strings.entries == strings.entries);
    for (std::size_t i = 0; i < ir.functions.size(); ++i) {
        CHECK(module.functions[i].func_id == i);
        CHECK(module.functions[i].d17_func_id == ir.functions[i].func_id);
        CHECK(module.functions[i].symbol_id == ir.functions[i].symbol_id);
        CHECK(module.functions[i].target_id == ir.functions[i].target_id);
    }
    for (std::size_t i = 0; i < constants.constants.size(); ++i) {
        CHECK(module.constants[i].id == constants.constants[i].id);
        CHECK(module.constants[i].kind == constants.constants[i].kind);
        CHECK(module.constants[i].type_ref == constants.constants[i].type_ref);
        CHECK(module.constants[i].i64_value == constants.constants[i].i64_value);
    }
    for (std::size_t i = 0; i < types.types.size(); ++i) {
        CHECK(module.types.types[i].type_id == types.types[i].type_id);
        CHECK(module.types.types[i].kind == types.types[i].kind);
        CHECK(module.types.types[i].flags == types.types[i].flags);
        CHECK(module.types.types[i].base_type_id == types.types[i].base_type_id);
    }
    for (std::size_t i = 0; i < symbols.symbols.size(); ++i) {
        const rcif::Symbol& source = symbols.symbols[i];
        const rcif::Symbol& mapped = module.symbols.symbols[i];
        CHECK(mapped.symbol_id == source.symbol_id);
        CHECK(mapped.name_ref == source.name_ref);
        CHECK(mapped.kind == source.kind);
        CHECK(mapped.signature_ref == source.signature_ref);
        if (source.kind == rcif::SymbolKind::Function) {
            CHECK(mapped.definition_ref < module.functions.size());
            if (mapped.definition_ref < module.functions.size()) {
                CHECK(module.functions[static_cast<std::size_t>(mapped.definition_ref)]
                          .d17_func_id == source.definition_ref);
            }
        } else if (source.kind == rcif::SymbolKind::Global) {
            CHECK(mapped.definition_ref < module.globals.size());
            if (mapped.definition_ref < module.globals.size()) {
                CHECK(module.globals[static_cast<std::size_t>(mapped.definition_ref)]
                          .global_id == source.definition_ref);
            }
        }
    }
    const rc::backend::D37Function* f = find_function(module, "f");
    const rc::backend::D37Function* main = find_function(module, "main");
    CHECK(f != nullptr && main != nullptr);
    if (f == nullptr || main == nullptr) return;
    const RCSInstr* push = find_instruction(*f, RCSOpcode::PUSH_CONST);
    CHECK(push != nullptr);
    if (push != nullptr) {
        CHECK(push->a < module.constants.size());
        if (push->a < module.constants.size()) {
            CHECK(module.constants[static_cast<std::size_t>(push->a)].i64_value == 1234);
        }
        CHECK(push->b == find_type_id(module, rcif::TypeKind::Int));
    }
    CHECK(count_opcode(*f, RCSOpcode::CALL) == 0);
    bool calls_f = false;
    for (const RCSInstr& instruction : main->code) {
        if (rcs_opcode(instruction) == static_cast<std::uint8_t>(RCSOpcode::CALL)) {
            CHECK(instruction.a == 0); // f's D37 id
            CHECK(instruction.b == 0);
            calls_f = true;
        }
    }
    CHECK(calls_f);
}

void test_null_constant_uses_push_null() {
    rc::backend::D37Module module;
    const bool ok = compile_to_d37(
        R"(
int* f() { return nullptr; }
)",
        module);
    CHECK(ok);
    if (!ok) return;
    const rc::backend::D37Function* f = find_function(module, "f");
    CHECK(f != nullptr);
    if (f == nullptr) return;
    CHECK(count_opcode(*f, RCSOpcode::PUSH_NULL) == 1);
    CHECK(count_opcode(*f, RCSOpcode::PUSH_CONST) == 0);
    const RCSInstr* push_null = find_instruction(*f, RCSOpcode::PUSH_NULL);
    CHECK(push_null != nullptr);
    if (push_null != nullptr) {
        CHECK(push_null->a == 0);
        CHECK(push_null->b == f->return_type_id);
        const rcif::TypeRecord* type = find_type_record(module, push_null->b);
        CHECK(type != nullptr);
        if (type != nullptr) CHECK(type->kind == rcif::TypeKind::Pointer);
    }
    CHECK(f->max_stack == 1);
}

void test_max_locals_with_hidden_temps() {
    rc::backend::D37Module module;
    rcif::RcifFile file;
    const bool ok = compile_to_d37(
        R"(
int f(int x) { x += 2; return x; }
)",
        module, &file);
    CHECK(ok);
    if (!ok) return;
    const rc::backend::D37Function* f = find_function(module, "f");
    CHECK(f != nullptr);
    if (f == nullptr) return;
    const rcif::IrModule ir = file.ir();
    CHECK(ir.functions.size() == 1);
    if (ir.functions.size() == 1) {
        CHECK(ir.functions[0].local_count == 3);
    }
    CHECK(f->max_locals == 3);
    CHECK(f->max_locals == ir.functions[0].local_count);
    CHECK(f->max_stack == 2);
    CHECK(f->parameter_count == 1);
    bool addresses_hidden_slot = false;
    for (const RCSInstr& instruction : f->code) {
        if (rcs_opcode(instruction) == static_cast<std::uint8_t>(RCSOpcode::LOCAL_ADDR) &&
            instruction.a == 2) {
            addresses_hidden_slot = true;
        }
    }
    CHECK(addresses_hidden_slot);
}

void test_unreachable_block_with_unsupported_instruction_is_skipped() {
    Lowered lowered = lower_source("int main() { return 0; }\n");
    CHECK(lowered.compile_ok);
    CHECK(lowered.lower_ok);
    if (!lowered.compile_ok || !lowered.lower_ok) return;
    rcif::RcifFile file = lowered.file;
    rcif::IrModule ir = file.ir();
    CHECK(!ir.functions.empty());
    if (ir.functions.empty()) return;
    rcif::Block extra;
    extra.block_id = 1;
    rcif::Instruction bad;
    bad.opcode = static_cast<std::uint16_t>(rcif::Opcode::Land);
    rcif::Instruction unreachable;
    unreachable.opcode = static_cast<std::uint16_t>(rcif::Opcode::Unreachable);
    extra.instructions.push_back(bad);
    extra.instructions.push_back(unreachable);
    ir.functions[0].blocks.push_back(extra);
    file.set_ir(ir);

    rc::backend::D37Module module;
    rc::Diagnostics diagnostics;
    const bool ok = rc::backend::lower_to_d37(file, module, diagnostics);
    CHECK(ok);
    if (!ok) {
        std::cerr << diagnostics.format("<test>");
        return;
    }
    CHECK(module.functions.size() == 1);
    if (module.functions.size() != 1) return;
    CHECK(module.functions[0].blocks.size() == 1);
    CHECK(module.functions[0].blocks[0].d17_block_id == 0);
    CHECK(verify_module(module));
}

template <typename Mutation>
void expect_rejected(const char* name, const char* source, Mutation mutate) {
    (void)name;
    Lowered lowered = lower_source(source);
    CHECK(lowered.compile_ok);
    CHECK(lowered.lower_ok);
    if (!lowered.compile_ok || !lowered.lower_ok) return;
    rcif::RcifFile file = lowered.file;
    try {
        mutate(file);
    } catch (const std::exception& error) {
        CHECK(false);
        std::cerr << "mutation threw: " << error.what() << '\n';
        return;
    }
    // Pre-fill the output to make sure a failing run clears it.
    rc::backend::D37Module module;
    rc::Diagnostics prefill;
    Lowered good_lowered = lower_source("int main() { return 0; }\n");
    CHECK(good_lowered.compile_ok && good_lowered.lower_ok);
    if (good_lowered.compile_ok && good_lowered.lower_ok) {
        CHECK(rc::backend::lower_to_d37(good_lowered.file, module, prefill));
    }
    rc::Diagnostics diagnostics;
    const bool ok = rc::backend::lower_to_d37(file, module, diagnostics);
    CHECK(!ok);
    CHECK(!diagnostics.entries().empty());
    if (!diagnostics.entries().empty()) {
        CHECK(diagnostics.entries().front().code == "E_BACKEND_UNSUPPORTED");
        const std::string text = diagnostics.format("<test>");
        CHECK(text.find("E_BACKEND_UNSUPPORTED") != std::string::npos);
    }
    CHECK(module.functions.empty());
    CHECK(module.constants.empty());
    CHECK(module.types.types.empty());
    CHECK(module.symbols.symbols.empty());
    CHECK(module.strings.empty());
    CHECK(module.globals.empty());
    CHECK(module.imports.empty());
}

void test_rejection_paths() {
    const char* main_source = "int main() { return 0; }\n";

    // Unsupported reachable D17 instructions (the M0 lowering never emits
    // these, but the backend must reject them rather than guess).
    expect_rejected("Land", main_source, [](rcif::RcifFile& file) {
        rcif::IrModule ir = file.ir();
        rcif::Instruction bad;
        bad.opcode = static_cast<std::uint16_t>(rcif::Opcode::Land);
        auto& instructions = ir.functions[0].blocks[0].instructions;
        instructions.insert(instructions.begin() + 1, bad);
        file.set_ir(ir);
    });
    expect_rejected("CallMethod", main_source, [](rcif::RcifFile& file) {
        rcif::IrModule ir = file.ir();
        rcif::Instruction bad;
        bad.opcode = static_cast<std::uint16_t>(rcif::Opcode::CallMethod);
        auto& instructions = ir.functions[0].blocks[0].instructions;
        instructions.insert(instructions.begin() + 1, bad);
        file.set_ir(ir);
    });
    expect_rejected("Field", main_source, [](rcif::RcifFile& file) {
        rcif::IrModule ir = file.ir();
        rcif::Instruction bad;
        bad.opcode = static_cast<std::uint16_t>(rcif::Opcode::Field);
        auto& instructions = ir.functions[0].blocks[0].instructions;
        instructions.insert(instructions.begin() + 1, bad);
        file.set_ir(ir);
    });

    // M0 F1: a reachable UNREACHABLE without a preceding EXIT is the
    // fallthrough trap, not a rejection.  It maps to the additive D37
    // UNREACHABLE opcode.
    {
        rc::backend::D37Module module;
        CHECK(compile_to_d37("int f() { } int main() { return 0; }\n",
                             module));
        const rc::backend::D37Function* f = find_function(module, "f");
        CHECK(f != nullptr);
        if (f != nullptr) {
            CHECK(count_opcode(*f, RCSOpcode::UNREACHABLE) == 1);
            CHECK(count_opcode(*f, RCSOpcode::RET) == 0);
            CHECK(f->code.size() == 1);
            if (!f->code.empty()) {
                CHECK(rcs_opcode(f->code.back()) ==
                      static_cast<std::uint8_t>(RCSOpcode::UNREACHABLE));
            }
        }
    }

    // A reachable block that ends in SWITCH is an unsupported terminator.
    expect_rejected("reachable Switch", main_source, [](rcif::RcifFile& file) {
        rcif::IrModule ir = file.ir();
        rcif::Instruction sw;
        sw.opcode = static_cast<std::uint16_t>(rcif::Opcode::Switch);
        ir.functions[0].blocks[0].instructions.clear();
        ir.functions[0].blocks[0].instructions.push_back(sw);
        file.set_ir(ir);
    });

    // A block that leaves a value on the stack at its terminator is rejected.
    expect_rejected("stack not empty", main_source, [](rcif::RcifFile& file) {
        rcif::IrModule ir = file.ir();
        auto& instructions = ir.functions[0].blocks[0].instructions;
        rcif::Instruction extra = instructions[0];
        instructions.insert(instructions.begin() + 1, extra);
        file.set_ir(ir);
    });

    // Unresolved constant ids are rejected.
    expect_rejected("unknown constant", main_source, [](rcif::RcifFile& file) {
        rcif::IrModule ir = file.ir();
        auto& instructions = ir.functions[0].blocks[0].instructions;
        for (rcif::Instruction& instruction : instructions) {
            if (instruction.opcode ==
                static_cast<std::uint16_t>(rcif::Opcode::Const)) {
                if (!instruction.operands.empty()) {
                    instruction.operands[0].value = 999;
                }
            }
        }
        file.set_ir(ir);
    });

    // A direct call naming an unknown function symbol is rejected.
    expect_rejected("unknown function symbol",
                    "int f() { return 1; } int main() { return f(); }\n",
                    [](rcif::RcifFile& file) {
        rcif::IrModule ir = file.ir();
        bool mutated = false;
        for (rcif::Function& function : ir.functions) {
            for (rcif::Block& block : function.blocks) {
                for (rcif::Instruction& instruction : block.instructions) {
                    if (instruction.opcode ==
                            static_cast<std::uint16_t>(rcif::Opcode::Call) &&
                        !instruction.operands.empty()) {
                        instruction.operands[0].value = 999;
                        mutated = true;
                    }
                }
            }
        }
        CHECK(mutated);
        file.set_ir(ir);
    });

    // Function flags (template bodies) are rejected.
    expect_rejected("template function flags", main_source,
                    [](rcif::RcifFile& file) {
        rcif::IrModule ir = file.ir();
        ir.functions[0].flags = rcif::kFunctionFlagTemplateBody;
        file.set_ir(ir);
    });

    // Exception records are rejected.
    expect_rejected("exception records", main_source, [](rcif::RcifFile& file) {
        rcif::IrModule ir = file.ir();
        rcif::ExceptionRecord exception;
        exception.try_block = 0;
        exception.catch_block = 0;
        exception.cleanup_block = 0;
        ir.functions[0].exceptions.push_back(exception);
        file.set_ir(ir);
    });

    // Nonzero D17 global flags are rejected.
    expect_rejected("global flags",
                    "int g; int main() { return 0; }\n",
                    [](rcif::RcifFile& file) {
        rcif::GlobalTable globals = file.globals();
        CHECK(globals.globals.size() == 1);
        if (!globals.globals.empty()) {
            globals.globals[0].flags = rcif::kGlobalFlagStaticLocal;
        }
        file.set_globals(globals);
    });

    // Symbol kinds other than Function/Global are rejected.
    expect_rejected("Type symbol", main_source, [](rcif::RcifFile& file) {
        rcif::SymbolTable symbols = file.symbols();
        rcif::Symbol extra;
        extra.symbol_id = 999;
        extra.name_ref = 0;
        extra.kind = rcif::SymbolKind::Type;
        symbols.add(extra);
        file.set_symbols(symbols);
    });

    // Non-Function symbol signatures for imports are rejected.
    expect_rejected("non-function import signature",
                    "int main() { return 0; }\n",
                    [](rcif::RcifFile& file) {
        rcif::ImportTable imports = file.imports();
        rcif::Import import;
        import.import_id = 7;
        import.name_ref = 0;
        import.provider_ref = 0;
        import.kind = 0;
        import.signature_ref = find_type_id_in_file(file, rcif::TypeKind::Int);
        imports.add(import);
        file.set_imports(imports);
    });

    // A Global init reference that does not resolve is rejected.
    expect_rejected("global init ref", "int h = 1; int main() { return 0; }\n",
                    [](rcif::RcifFile& file) {
        rcif::GlobalTable globals = file.globals();
        CHECK(globals.globals.size() == 1);
        if (!globals.globals.empty()) {
            globals.globals[0].init_kind = rcif::GlobalInitKind::Const;
            globals.globals[0].init_ref = 999;
        }
        file.set_globals(globals);
    });
}

void test_incomplete_pointer_target_types() {
    {
        // M4: never-completed pointer targets lower through D37. The opaque
        // D17 record is only a pointer pointee; D37 type translation and stream
        // verification must accept it without inventing a layout.
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            R"(
struct S;
S* gs;
S* pass(S* p) { return p; }
int main() {
    S* p = nullptr;
    S* q = gs;
    void* v = p;
    S* r = (S*)v;
    if (r == q) { return 1; }
    return 0;
}
)",
            module);
        CHECK(ok);
        if (!ok) return;
        std::uint64_t opaque_id = 0;
        for (const rcif::TypeRecord& record : module.types.types) {
            if (record.kind == rcif::TypeKind::Nominal &&
                record.base_type_id == 0) {
                opaque_id = record.type_id;
                break;
            }
        }
        CHECK(opaque_id != 0);
        if (opaque_id != 0) {
            bool pointer_found = false;
            for (const rcif::TypeRecord& record : module.types.types) {
                if (record.kind == rcif::TypeKind::Pointer &&
                    record.base_type_id == opaque_id) {
                    pointer_found = true;
                    break;
                }
            }
            CHECK(pointer_found);
        }
        const rc::backend::D37Function* pass =
            find_function(module, "pass");
        const rc::backend::D37Function* main =
            find_function(module, "main");
        CHECK(pass != nullptr);
        CHECK(main != nullptr);
        if (pass != nullptr) CHECK(pass->parameter_count == 1);
    }
    {
        // M4: reference parameters/returns over never-completed targets lower
        // as 8-byte addresses; D37 carries the Reference/RvalueReference record
        // with the opaque target id.
        rc::backend::D37Module module;
        const bool ok = compile_to_d37(
            R"(
struct S;
void touch(S& r) { }
S& get(S& r) { return r; }
void take_rv(S&& r) { }
int main() { return 0; }
)",
            module);
        CHECK(ok);
        if (!ok) return;
        CHECK(find_function(module, "touch") != nullptr);
        CHECK(find_function(module, "get") != nullptr);
        CHECK(find_function(module, "take_rv") != nullptr);
    }
}

} // namespace

int main() {
    test_arithmetic_and_signedness();
    test_locals_params_and_direct_calls();
    test_control_flow_and_branch_boundaries();
    test_unreachable_join_is_skipped();
    test_globals_zero_const_and_address();
    test_runtime_global_init_function();
    test_exit_and_ordinary_returns();
    test_nonvoid_fallthrough();
    test_casts();
    test_pointers_arrays_structs_and_aggregate_stack();
    test_function_values_indirect_calls_and_load_func();
    test_native_imports();
    test_metadata_mapping();
    test_null_constant_uses_push_null();
    test_max_locals_with_hidden_temps();
    test_unreachable_block_with_unsupported_instruction_is_skipped();
    test_rejection_paths();
    test_incomplete_pointer_target_types();

    if (failed != 0) {
        std::cerr << "d37_backend_tests: " << failed << " of "
                  << (passed + failed) << " checks failed\n";
        return 1;
    }
    std::cout << "d37_backend_tests: " << passed << " checks passed\n";
    return 0;
}
