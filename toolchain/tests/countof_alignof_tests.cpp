// RC-TYP-10 countof/alignof focused suite.
//
// The manifest conformance target exercises the full execution surface
// (AST interpreter, D17 RCIF1 -> D37 -> RCS1, verifier, VM, JIT, AOT). This
// in-process suite pins the pieces a run-only comparison cannot see:
//   * the checker result type is unsigned long (not int) for both queries;
//   * expression vs type operands are recorded separately and the operand is
//     never evaluated/expanded;
//   * sizeof/countof/alignof array bounds are evaluated into fixed array
//     sizes, with no bound expression left on the resolved type;
//   * D17 lowering folds countof/alignof into the same compile-time constant
//     representation as sizeof (GLOBALS init_kind Const + U64 constant);
//   * the AST interpreter produces the same constant values;
//   * staged pack/group/typeof/typecast forms and rejected operands keep
//     failing with their canonical diagnostics.
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/rcif.hpp"
#include "rc/runner/interpreter.hpp"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace rcif = rc::format::rcif;

namespace {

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

struct Compiled {
    rc::HostTable hosts = rc::defaultHostTable();
    rc::Program program;
    rc::Diagnostics diagnostics;
    bool ok = false;
};

Compiled compile_source(const std::string& source, bool require_main = true) {
    Compiled compiled;
    rc::Compiler compiler(compiled.hosts);
    compiled.ok = compiler.compile(source, compiled.program,
                                   compiled.diagnostics, require_main);
    return compiled;
}

void report_compile_failure(const Compiled& compiled, const char* label) {
    if (!compiled.ok) {
        std::cerr << label << ": compile failed:\n"
                  << compiled.diagnostics.format("<test>") << '\n';
    }
}

const rc::VariableDecl* find_global(const rc::Program& program,
                                    const std::string& name) {
    for (const rc::TopDecl& top : program.declarations) {
        if (top.kind == rc::TopKind::Variable && top.variable &&
            top.variable->name == name) {
            return top.variable.get();
        }
    }
    return nullptr;
}

const rc::StructDecl* find_struct(const rc::Program& program,
                                  const std::string& name) {
    for (const rc::TopDecl& top : program.declarations) {
        if (top.kind == rc::TopKind::Struct && top.struct_decl &&
            top.struct_decl->name == name) {
            return top.struct_decl.get();
        }
    }
    return nullptr;
}

const rc::FunctionDecl* find_function(const rc::Program& program,
                                      const std::string& name) {
    for (const rc::TopDecl& top : program.declarations) {
        if (top.kind == rc::TopKind::Function && top.function &&
            top.function->name == name) {
            return top.function.get();
        }
    }
    return nullptr;
}

// True when `expr` is the query node with an unsigned long result type.
bool is_query_result_type(const rc::ExprPtr& expr,
                          rc::ExprKind kind, std::int64_t expected) {
    if (!expr || expr->kind != kind || !expr->type) return false;
    if (expr->type->kind != rc::TypeKind::Long || !expr->type->is_unsigned) {
        return false;
    }
    return expr->int_value == expected;
}

void expect_compile_error(const std::string& source,
                          const std::string& expected_code,
                          const char* label) {
    Compiled compiled = compile_source(source);
    CHECK(!compiled.ok);
    const std::string formatted = compiled.diagnostics.format("<test>");
    CHECK(formatted.find(expected_code) != std::string::npos);
    if (compiled.ok || formatted.find(expected_code) == std::string::npos) {
        std::cerr << label << ": expected " << expected_code << ", got:\n"
                  << formatted << '\n';
    }
}

// ---------------------------------------------------------------------------
// AST: expression vs type operands, compile-time values, unsigned long result
// ---------------------------------------------------------------------------
void test_ast_query_nodes() {
    const std::string source =
        "type Row int[4]\n"
        "struct P { int a; double b; }\n"
        "int[3] ga = { 1, 2, 3 };\n"
        "unsigned long gc = countof(ga);\n"
        "unsigned long gs = countof(\"abc\");\n"
        "unsigned long gt = countof(int[4]);\n"
        "unsigned long gr = countof(Row);\n"
        "unsigned long gp = countof(int*);\n"
        "unsigned long ga1 = alignof(P);\n"
        "unsigned long ga2 = alignof(double);\n"
        "unsigned long ga3 = alignof(ga);\n"
        "unsigned long ga4 = alignof(int[5]);\n"
        "int main() { return 0; }\n";
    Compiled compiled = compile_source(source);
    CHECK(compiled.ok);
    report_compile_failure(compiled, "ast query nodes");
    if (!compiled.ok) return;

    const rc::VariableDecl* gc = find_global(compiled.program, "gc");
    CHECK(gc != nullptr);
    if (gc) {
        const rc::ExprPtr& init = gc->init;
        CHECK(is_query_result_type(init, rc::ExprKind::Countof, 3));
        CHECK(init && init->target_type == nullptr && init->lhs != nullptr);
        CHECK(init && init->lhs && init->lhs->kind == rc::ExprKind::Name);
        CHECK(init && init->lhs && init->lhs->type &&
              init->lhs->type->kind == rc::TypeKind::Array &&
              init->lhs->type->array_size == 3);
    }

    const rc::VariableDecl* gs = find_global(compiled.program, "gs");
    CHECK(gs != nullptr);
    if (gs) {
        const rc::ExprPtr& init = gs->init;
        CHECK(is_query_result_type(init, rc::ExprKind::Countof, 4));
        CHECK(init && init->target_type == nullptr && init->lhs != nullptr);
        CHECK(init && init->lhs && init->lhs->kind == rc::ExprKind::StringLiteral);
        CHECK(init && init->lhs && init->lhs->type &&
              init->lhs->type->kind == rc::TypeKind::Array &&
              init->lhs->type->array_size == 4);
    }

    const rc::VariableDecl* gt = find_global(compiled.program, "gt");
    CHECK(gt != nullptr);
    if (gt) {
        const rc::ExprPtr& init = gt->init;
        CHECK(is_query_result_type(init, rc::ExprKind::Countof, 4));
        CHECK(init && init->target_type != nullptr && init->lhs == nullptr);
        CHECK(init && init->target_type &&
              init->target_type->kind == rc::TypeKind::Array);
    }

    const rc::VariableDecl* gr = find_global(compiled.program, "gr");
    CHECK(gr != nullptr);
    if (gr) {
        const rc::ExprPtr& init = gr->init;
        CHECK(is_query_result_type(init, rc::ExprKind::Countof, 4));
        CHECK(init && init->target_type != nullptr && init->lhs == nullptr);
        CHECK(init && init->target_type &&
              init->target_type->kind == rc::TypeKind::Nominal);
    }

    const rc::VariableDecl* gp = find_global(compiled.program, "gp");
    CHECK(gp != nullptr);
    if (gp) {
        const rc::ExprPtr& init = gp->init;
        CHECK(is_query_result_type(init, rc::ExprKind::Countof, 1));
        CHECK(init && init->target_type &&
              init->target_type->kind == rc::TypeKind::Pointer);
    }

    const rc::VariableDecl* ga1 = find_global(compiled.program, "ga1");
    CHECK(ga1 != nullptr);
    if (ga1) {
        const rc::ExprPtr& init = ga1->init;
        CHECK(is_query_result_type(init, rc::ExprKind::Alignof, 8));
        CHECK(init && init->target_type != nullptr && init->lhs == nullptr);
        CHECK(init && init->target_type &&
              init->target_type->kind == rc::TypeKind::Struct);
    }

    const rc::VariableDecl* ga2 = find_global(compiled.program, "ga2");
    CHECK(ga2 != nullptr);
    if (ga2) {
        const rc::ExprPtr& init = ga2->init;
        CHECK(is_query_result_type(init, rc::ExprKind::Alignof, 8));
        CHECK(init && init->target_type &&
              init->target_type->kind == rc::TypeKind::Double);
    }

    const rc::VariableDecl* ga3 = find_global(compiled.program, "ga3");
    CHECK(ga3 != nullptr);
    if (ga3) {
        const rc::ExprPtr& init = ga3->init;
        CHECK(is_query_result_type(init, rc::ExprKind::Alignof, 4));
        CHECK(init && init->target_type == nullptr && init->lhs != nullptr);
        CHECK(init && init->lhs && init->lhs->type &&
              init->lhs->type->kind == rc::TypeKind::Array);
    }

    const rc::VariableDecl* ga4 = find_global(compiled.program, "ga4");
    CHECK(ga4 != nullptr);
    if (ga4) {
        const rc::ExprPtr& init = ga4->init;
        CHECK(is_query_result_type(init, rc::ExprKind::Alignof, 4));
        CHECK(init && init->target_type &&
              init->target_type->kind == rc::TypeKind::Array &&
              init->target_type->array_size == 5);
    }
}

// ---------------------------------------------------------------------------
// AST: resolved array lengths carry fixed sizes, not the bound expression
// ---------------------------------------------------------------------------
void test_array_length_resolution() {
    const std::string source =
        "struct P { int a; double b; }\n"
        "int[3] ga = { 1, 2, 3 };\n"
        "struct H { int[countof(ga)] a; double[alignof(P)] b; "
        "int[sizeof(short)] c; }\n"
        "int[countof(ga)] g1 = { 1, 2, 3 };\n"
        "int[alignof(double)] g2 = { 1, 2, 3, 4, 5, 6, 7, 8 };\n"
        "int[sizeof(int)] g3 = { 1, 2, 3, 4 };\n"
        "int main() {\n"
        "    int[countof(ga) + 1] local = { 1, 2, 3, 4 };\n"
        "    return (int)countof(local);\n"
        "}\n";
    Compiled compiled = compile_source(source);
    CHECK(compiled.ok);
    report_compile_failure(compiled, "array length resolution");
    if (!compiled.ok) return;

    const rc::StructDecl* holder = find_struct(compiled.program, "H");
    CHECK(holder != nullptr);
    if (holder && holder->fields.size() == 3) {
        CHECK(holder->fields[0].type &&
              holder->fields[0].type->kind == rc::TypeKind::Array &&
              holder->fields[0].type->array_size == 3);
        CHECK(holder->fields[0].type &&
              holder->fields[0].type->array_bound == nullptr);
        CHECK(holder->fields[1].type &&
              holder->fields[1].type->kind == rc::TypeKind::Array &&
              holder->fields[1].type->array_size == 8);
        CHECK(holder->fields[1].type &&
              holder->fields[1].type->array_bound == nullptr);
        CHECK(holder->fields[2].type &&
              holder->fields[2].type->kind == rc::TypeKind::Array &&
              holder->fields[2].type->array_size == 2);
    }

    const rc::VariableDecl* g1 = find_global(compiled.program, "g1");
    const rc::VariableDecl* g2 = find_global(compiled.program, "g2");
    const rc::VariableDecl* g3 = find_global(compiled.program, "g3");
    CHECK(g1 && g1->type && g1->type->kind == rc::TypeKind::Array &&
          g1->type->array_size == 3);
    CHECK(g1 && g1->type && g1->type->array_bound == nullptr);
    CHECK(g2 && g2->type && g2->type->kind == rc::TypeKind::Array &&
          g2->type->array_size == 8);
    CHECK(g3 && g3->type && g3->type->kind == rc::TypeKind::Array &&
          g3->type->array_size == 4);

    const rc::FunctionDecl* main_fn = find_function(compiled.program, "main");
    CHECK(main_fn != nullptr);
    bool found_local = false;
    if (main_fn) {
        for (const rc::StmtPtr& stmt : main_fn->body) {
            if (stmt && stmt->kind == rc::StmtKind::VarDecl && stmt->var &&
                stmt->var->name == "local") {
                found_local = true;
                CHECK(stmt->var->type &&
                      stmt->var->type->kind == rc::TypeKind::Array &&
                      stmt->var->type->array_size == 4);
                CHECK(stmt->var->type &&
                      stmt->var->type->array_bound == nullptr);
            }
        }
    }
    CHECK(found_local);
}

// ---------------------------------------------------------------------------
// D17: countof/alignof lower to the compile-time Const global representation
// ---------------------------------------------------------------------------
void expect_folded_global(const rcif::RcifFile& file,
                          const std::string& name,
                          std::uint64_t expected) {
    const rcif::StringTable strings = file.strings();
    const rcif::SymbolTable symbols = file.symbols();
    const rcif::GlobalTable globals = file.globals();
    const rcif::ConstPool constants = file.constants();
    const rcif::TypeTable types = file.types();

    std::uint64_t symbol_id = 0;
    for (const rcif::Symbol& symbol : symbols.symbols) {
        if (symbol.name_ref < strings.size() &&
            strings.at(static_cast<std::uint32_t>(symbol.name_ref)) == name) {
            symbol_id = symbol.symbol_id;
            break;
        }
    }
    CHECK(symbol_id != 0);
    if (symbol_id == 0) return;

    const rcif::Global* found = nullptr;
    for (const rcif::Global& global : globals.globals) {
        if (global.symbol_id == symbol_id) {
            found = &global;
            break;
        }
    }
    CHECK(found != nullptr);
    if (!found) return;
    CHECK(found->init_kind == rcif::GlobalInitKind::Const);
    if (found->init_kind != rcif::GlobalInitKind::Const) return;

    const rcif::Constant* constant = constants.find(found->init_ref);
    CHECK(constant != nullptr);
    if (!constant) return;
    // The query result is unsigned long: the D17 constant is a U64 whose
    // type record is an unsigned Long.
    CHECK(constant->kind == rcif::ConstKind::U64);
    CHECK(constant->u64_value == expected);
    const rcif::TypeRecord* type = types.find(constant->type_ref);
    CHECK(type != nullptr);
    if (type) {
        CHECK(type->kind == rcif::TypeKind::Long);
        CHECK((type->flags & rcif::kTypeFlagUnsigned) != 0);
    }
}

void test_d17_constant_lowering() {
    const std::string source =
        "struct P { int a; double b; }\n"
        "int[3] ga = { 1, 2, 3 };\n"
        "unsigned long gc = countof(ga);\n"
        "unsigned long gs = countof(\"abc\");\n"
        "unsigned long gal = alignof(P);\n"
        "int main() { return (int)(gc + gs + gal); }\n";
    Compiled compiled = compile_source(source);
    CHECK(compiled.ok);
    report_compile_failure(compiled, "d17 constant lowering");
    if (!compiled.ok) return;

    rcif::RcifFile file;
    rc::Diagnostics lowering_diagnostics;
    const bool lowered = rc::lower_to_rcif(compiled.program, compiled.hosts,
                                           file, lowering_diagnostics);
    CHECK(lowered);
    if (!lowered) {
        std::cerr << "d17 constant lowering: lowering failed:\n"
                  << lowering_diagnostics.format("<test>") << '\n';
        return;
    }
    expect_folded_global(file, "gc", 3);
    expect_folded_global(file, "gs", 4);
    expect_folded_global(file, "gal", 8);
}

// ---------------------------------------------------------------------------
// AST interpreter: same values, and operands are never evaluated
// ---------------------------------------------------------------------------
void test_interpreter_values() {
    const std::string source =
        "int calls = 0;\n"
        "int tick() { calls = calls + 1; return 5; }\n"
        "struct P { int a; double b; }\n"
        "int[3] ga = { 1, 2, 3 };\n"
        "int main() {\n"
        "    unsigned long n = countof(tick());\n"
        "    unsigned long m = alignof(tick());\n"
        "    unsigned long k = countof(ga);\n"
        "    unsigned long e = countof(\"abc\");\n"
        "    print((int)n);\n"
        "    print((int)m);\n"
        "    print((int)k);\n"
        "    print((int)e);\n"
        "    print(calls);\n"
        "    return 0;\n"
        "}\n";
    Compiled compiled = compile_source(source);
    CHECK(compiled.ok);
    report_compile_failure(compiled, "interpreter values");
    if (!compiled.ok) return;

    std::vector<std::int64_t> printed;
    rc::Interpreter interpreter(compiled.program, compiled.hosts,
                                [&printed](std::int64_t value) {
                                    printed.push_back(value);
                                });
    const rc::ExecutionResult result = interpreter.run();
    CHECK(result.ok);
    CHECK(result.exit_code == 0);
    const std::vector<std::int64_t> expected = {1, 4, 3, 4, 0};
    CHECK(printed == expected);
    if (printed != expected) {
        std::cerr << "interpreter values: prints";
        for (std::int64_t value : printed) std::cerr << ' ' << value;
        std::cerr << '\n';
    }
}

// ---------------------------------------------------------------------------
// Rejected operands and staged forms
// ---------------------------------------------------------------------------
void test_rejections() {
    expect_compile_error("int main() { return (int)countof(void); }",
                         "E_SEMA_COUNTOF_VOID", "countof void");
    expect_compile_error("int main() { return (int)alignof(void); }",
                         "E_SEMA_ALIGNOF_VOID", "alignof void");
    expect_compile_error("int main() { return (int)countof(int(int)); }",
                         "E_SEMA_COUNTOF_FUNCTION", "countof function type");
    expect_compile_error("int main() { return (int)alignof(int(int)); }",
                         "E_SEMA_ALIGNOF_FUNCTION", "alignof function type");
    expect_compile_error("class C; int main() { return (int)alignof(C); }",
                         "E_SEMA_INCOMPLETE_TYPE", "alignof incomplete class");
    expect_compile_error("struct S; int main() { S* p = nullptr; return (int)alignof(*p); }",
                         "E_SEMA_INCOMPLETE_TYPE", "alignof incomplete expr");
    expect_compile_error("class C; int main() { return (int)countof(C); }",
                         "E_SEMA_INCOMPLETE_TYPE", "countof incomplete class");
    expect_compile_error("int main() { return (int)countof(int...); }",
                         "E_PARSE_UNSUPPORTED_OPERATOR", "countof type pack");
    expect_compile_error("int main() { return (int)alignof(int...); }",
                         "E_PARSE_UNSUPPORTED_OPERATOR", "alignof type pack");
    expect_compile_error("int main() { int[2] a = { 1, 2 }; return (int)countof(a...); }",
                         "E_PARSE_UNSUPPORTED_OPERATOR", "countof value pack");
    expect_compile_error("int main() { return (int)countof((int, int)); }",
                         "E_PARSE_EXPECTED_TOKEN", "countof group");
    expect_compile_error("int main() { return (int)alignof((int, int)); }",
                         "E_PARSE_EXPECTED_TOKEN", "alignof group");
    expect_compile_error("int main() { return (int)typeof(int); }",
                         "E_PARSE_UNSUPPORTED_OPERATOR", "typeof staged");
    expect_compile_error("class A { public { int x; } } int main() { A* p = nullptr; A* q = typecast<A>(p); return 0; }",
                         "E_PARSE_UNSUPPORTED_OPERATOR", "typecast staged");
    expect_compile_error("int main() { return (int)countof(int[2][3]); }",
                         "E_PARSE_MULTIDIM_ARRAY", "countof multidim array");
    expect_compile_error("int main() { int x = 1; int[sizeof(int) + x] a; return 0; }",
                         "E_SEMA_ARRAY_SIZE", "non-constant array bound");
    expect_compile_error("int main() { int[sizeof(int) - 4] a; return 0; }",
                         "E_SEMA_ARRAY_SIZE", "zero array bound");
    expect_compile_error("int main() { int[countof(1) == 1] a; return 0; }",
                         "E_SEMA_ARRAY_SIZE", "bool array bound");
    expect_compile_error("int main() { int[3] a = { 1, 2, 3 }; auto[countof(a)] b = { 1, 2, 3 }; return 0; }",
                         "E_SEMA_AUTO_DEDUCTION", "auto explicit query bound");
}

} // namespace

int main() {
    test_ast_query_nodes();
    test_array_length_resolution();
    test_d17_constant_lowering();
    test_interpreter_values();
    test_rejections();

    std::cout << "countof/alignof focused suite: " << passed
              << " checks passed"
              << (failed == 0 ? "" : ", " + std::to_string(failed) + " failed")
              << '\n';
    return failed == 0 ? 0 : 1;
}
