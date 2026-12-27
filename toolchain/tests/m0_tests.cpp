#include "rc/compiler/compiler.hpp"
#include "rc/runner/interpreter.hpp"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

struct TestCase {
    const char* name;
    const char* source;
    bool compile_ok;
    int expected_exit = 0;
    const char* expected_compile_code = nullptr;
    const char* expected_runtime_code = nullptr;
    bool require_main = true;
};

int failures = 0;
int passed = 0;

bool contains(const std::string& text, const char* needle) {
    return needle == nullptr || text.find(needle) != std::string::npos;
}

void run_case(const TestCase& test) {
    rc::Program program;
    rc::Diagnostics diagnostics;
    rc::Compiler compiler;
    const bool compiled = compiler.compile(test.source, program, diagnostics, test.require_main);
    if (compiled != test.compile_ok) {
        ++failures;
        std::cerr << "[FAIL] " << test.name << ": compile expected "
                  << (test.compile_ok ? "ok" : "error") << ", got "
                  << (compiled ? "ok" : "error") << '\n';
        if (diagnostics.has_errors()) std::cerr << diagnostics.format("<test>");
        return;
    }

    if (!test.compile_ok) {
        const std::string formatted = diagnostics.format("<test>");
        if (!contains(formatted, test.expected_compile_code)) {
            ++failures;
            std::cerr << "[FAIL] " << test.name << ": expected diagnostic "
                      << (test.expected_compile_code ? test.expected_compile_code : "(none)")
                      << "\n" << formatted;
            return;
        }
        ++passed;
        return;
    }

    std::vector<int64_t> printed;
    rc::Interpreter interpreter(
        program, compiler.hosts(),
        [&](int64_t value) { printed.push_back(value); });
    const rc::ExecutionResult result = interpreter.run();
    if (!result.ok) {
        if (!contains(result.error_code, test.expected_runtime_code)) {
            ++failures;
            std::cerr << "[FAIL] " << test.name << ": runtime error "
                      << result.error_code << ": " << result.error_message << '\n';
            return;
        }
        ++passed;
        return;
    }

    if (result.exit_code != test.expected_exit) {
        ++failures;
        std::cerr << "[FAIL] " << test.name << ": exit expected " << test.expected_exit
                  << ", got " << result.exit_code << '\n';
        return;
    }
    ++passed;
}

} // namespace

int main() {
    const TestCase cases[] = {
        {"return_42", "int main() { return 42; }", true, 42},
        {"return_implicit_zero", "int main() { }", true, 0},
        {"arithmetic", "int main() { return 1 + 2 * 3; }", true, 7},
        {"function_call", "int add(int a, int b) { return a + b; } "
                          "int main() { return add(2, 3); }", true, 5},
        {"recursion", "int fact(int n) { if (n <= 1) { return 1; } "
                      "return n * fact(n - 1); } "
                      "int main() { return fact(5); }", true, 120},
        {"globals", "int g = 7; int main() { g = g + 1; return g; }", true, 8},
        {"while_loop", "int main() { int i = 0; int s = 0; "
                       "while (i < 5) { s = s + i; i++; } return s; }", true, 10},
        {"for_loop", "int main() { int s = 0; "
                     "for (int i = 0; i < 5; i++) { s = s + i; } return s; }", true, 10},
        {"do_while", "int main() { int i = 0; int s = 0; "
                     "do { s++; i++; } while (i < 3); return s; }", true, 3},
        {"if_else", "int main() { int x = 3; "
                    "if (x > 2) { return 1; } else { return 2; } }", true, 1},
        {"switch", "int main() { int x = 2; "
                   "switch (x) { case 1: return 10; case 2: return 20; default: return 30; } }",
         true, 20},
        {"break_continue", "int main() { int s = 0; "
                           "for (int i = 0; i < 6; i++) { "
                           "if (i == 2) { continue; } if (i == 5) { break; } s = s + i; } "
                           "return s; }", true, 8},
        {"array", "int main() { int[3] a = {1, 2, 3}; a[1] = 5; return a[1]; }", true, 5},
        {"pointer", "int main() { int x = 5; int* p = &x; *p = 7; return x; }", true, 7},
        {"array_pointer", "int main() { int[3] a = {4, 5, 6}; int* p = &a[1]; "
                          "p[1] = 9; return a[2]; }", true, 9},
        {"struct", "struct Pair { int a; int b; } "
                   "int main() { Pair p = {3, 4}; p.a = p.a + p.b; return p.a; }",
         true, 7},
        {"enum", "enum Color { Red, Green, Blue } "
                 "int main() { Color c = Color::Green; if (c == Color::Green) { return 7; } return 0; }",
         true, 7},
        {"sizeof", "int main() { return (int)(sizeof(int) + sizeof(char)); }", true, 5},
        {"print", "int main() { print(123); return 0; }", true, 0},
        {"forward_decl", "int later(int x); int main() { return later(9); } "
                         "int later(int x) { return x + 1; }", true, 10},
        {"no_main", "int helper() { return 1; }", false, 0, "E_SEMA_NO_MAIN"},
        {"type_error", "int main() { int x = true; return 0; }", false, 0,
         "E_SEMA_INITIALIZER_TYPE"},
        {"narrowing", "int main() { int x = 200; char c = x; return 0; }", false, 0,
         "E_SEMA_INITIALIZER_TYPE"},
        {"undeclared", "int main() { return x; }", false, 0, "E_SEMA_UNDECLARED_NAME"},
        {"return_missing", "int main() { return; }", false, 0,
         "E_SEMA_RETURN_VALUE_MISSING"},
        {"class_unsupported", "class C { int x; } int main() { return 0; }", false, 0,
         "E_PARSE_UNSUPPORTED_CLASS"},
        {"block_comment", "/* nope */ int main() { return 0; }", false, 0,
         "E_LEX_BLOCK_COMMENT"},
        {"array_assign", "int main() { int[2] a = {1, 2}; int[2] b = {3, 4}; a = b; return 0; }",
         false, 0, "E_SEMA_ASSIGN_ARRAY"},
        {"null_pointer", "int main() { int* p = nullptr; if (p == nullptr) { return 1; } return 0; }",
         true, 1},
        {"division_zero", "int main() { int x = 0; return 1 / x; }", true, 0, nullptr,
         "E_RUNTIME_DIV_ZERO"},
        {"struct_value", "struct Pair { int a; int b; } "
                         "Pair make_pair(int x) { Pair p = {x, x + 1}; return p; } "
                         "int sum_pair(Pair p) { return p.a + p.b; } "
                         "int main() { Pair p = make_pair(3); return sum_pair(p); }",
         true, 7},
        {"void_function", "int g = 0; void set() { g = 5; } "
                          "int main() { set(); return g; }", true, 5},
        {"float_value", "int main() { float f = 1.5f; return (int)(f * 2.0f); }", true, 3},
        {"unsigned_value", "int main() { unsigned int u = 4; return (int)(u + 1); }", true, 5},
        {"exit_statement", "int main() { exit(3); return 0; }", true, 3},
        {"const_assign", "int main() { const int x = 1; x = 2; return 0; }", false, 0,
         "E_SEMA_ASSIGN_CONST"},
        {"nominal_type", "type UserID int "
                         "int main() { UserID id = (UserID)42; return (int)id; }", true, 42},
        {"nominal_chain", "type UserID int type UserID2 UserID "
                          "int main() { UserID id = (UserID)7; "
                          "UserID2 id2 = (UserID2)id; return (int)(UserID)id2; }", true, 7},
        {"nominal_sizeof", "type Buffer char[16] "
                           "int main() { Buffer b; return (int)sizeof(Buffer); }", true, 16},
        {"nominal_forward", "type T; type T int "
                            "int main() { T x = (T)3; return (int)x; }", true, 3},
        {"nominal_implicit", "type UserID int "
                             "int main() { UserID id = 42; return 0; }", false, 0,
         "E_SEMA_INITIALIZER_TYPE"},
        {"nominal_base", "struct Pair { int a; int b; } type Bad Pair "
                         "int main() { return 0; }", false, 0,
         "E_SEMA_TYPE_BASE"},
        {"nominal_void", "type Bad void int main() { return 0; }", false, 0,
         "E_SEMA_TYPE_BASE"},
        {"nominal_pointer", "type Handle void* "
                            "int main() { return (int)sizeof(Handle); }", true, 8},
        {"sizeof_unsigned", "int main() { unsigned long n = sizeof(int); return (int)n; }",
         true, 4},
        {"auto_local", "int main() { auto x = 42; return x; }", true, 42},
        {"auto_pointer", "int main() { int x = 1; auto* p = &x; *p = 7; return x; }", true, 7},
        {"auto_array", "int main() { auto[] a = {1, 2, 3}; return a[1] + a[2]; }", true, 5},
        {"auto_global", "auto g = 1; int main() { return 0; }", false, 0,
         "E_PARSE_AUTO_SCOPE"},
        {"auto_no_init", "int main() { auto x; return 0; }", false, 0,
         "E_SEMA_AUTO_INIT"},
        {"auto_pointer_type", "int main() { auto* p = 3; return 0; }", false, 0,
         "E_SEMA_AUTO_DEDUCTION"},
        {"auto_array_empty", "int main() { auto[] a = {}; return 0; }", false, 0,
         "E_SEMA_AUTO_DEDUCTION"},
        {"auto_parameter", "int f(auto x) { return 0; } int main() { return 0; }", false,
         0, "E_SEMA_AUTO_SCOPE"},
        {"auto_void", "void f() { } int main() { auto x = f(); return 0; }", false, 0,
         "E_SEMA_AUTO_DEDUCTION"},
        {"auto_field", "struct S { auto x; } int main() { return 0; }", false, 0,
         "E_SEMA_AUTO_SCOPE"},
        {"auto_cast", "int main() { auto x = 1; return (auto)x; }", false, 0,
         "E_SEMA_AUTO_SCOPE"},
        {"auto_sizeof", "int main() { auto x = 1; return (int)sizeof(auto); }", false, 0,
         "E_SEMA_AUTO_SCOPE"},
        {"auto_null", "int main() { auto x = nullptr; return 0; }", false, 0,
         "E_SEMA_AUTO_DEDUCTION"},
        {"auto_initlist", "int main() { auto x = {1, 2}; return 0; }", false, 0,
         "E_SEMA_AUTO_DEDUCTION"},
        {"auto_from_array", "int main() { int[2] a = {1, 2}; auto x = a; return 0; }", false,
         0, "E_SEMA_AUTO_DEDUCTION"},
        {"auto_type_base", "type T auto int main() { return 0; }", false, 0,
         "E_SEMA_TYPE_BASE"},
        {"ref_local", "int main() { int x = 1; int& r = x; r = 2; return x; }", true, 2},
        {"ref_const_local", "int main() { int x = 5; const int& r = x; return r; }", true, 5},
        {"ref_param", "void inc(int& v) { v = v + 1; } int main() { int x = 4; inc(x); return x; }",
         true, 5},
        {"ref_param_const", "int read(const int& v) { return v; } int main() { int x = 6; return read(x); }",
         true, 6},
        {"ref_auto", "int main() { int x = 3; auto& r = x; r = 8; return x; }", true, 8},
        {"ref_fold", "int main() { int x = 1; int& & r = x; int& && r2 = x; r2 = 9; return r; }",
         true, 9},
        {"ref_fold3", "int main() { int x = 1; int&&& r = x; r = 6; return x; }", true, 6},
        {"ref_auto_const", "int main() { int x = 1; const auto& r = x; return r; }", true, 1},
        {"ref_aggregate", "int main() { int[3] a = {1, 2, 3}; int[3]& r = a; r[1] = 7; return a[1]; }",
         true, 7},
        {"ref_global_target", "int g = 1; int main() { int& r = g; r = 6; return g; }", true, 6},
        {"ref_bind_rvalue", "int main() { int& r = 1; return 0; }", false, 0,
         "E_SEMA_REFERENCE_BIND"},
        {"ref_bind_const", "int main() { const int x = 1; int& r = x; return 0; }", false, 0,
         "E_SEMA_REFERENCE_CONST"},
        {"ref_const_assign", "int main() { int x = 1; const int& r = x; r = 2; return 0; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"ref_rvalue", "int main() { int&& r = 1; return 0; }", false, 0,
         "E_SEMA_REFERENCE_RVALUE"},
        {"ref_param_rvalue", "int f(int&& x) { return 0; } int main() { return 0; }", true,
         0},
        {"ref_return", "int& f() { int x = 1; return x; } int main() { return 0; }", true,
         0},
        {"ref_field", "struct S { int& r; } int main() { return 0; }", false, 0,
         "E_SEMA_REFERENCE_FIELD"},
        {"ref_global", "int& g; int main() { return 0; }", false, 0,
         "E_SEMA_REFERENCE_SCOPE"},
        {"ref_pointer", "int main() { int&* p; return 0; }", false, 0,
         "E_SEMA_REFERENCE_COMPOSITE"},
        {"ref_auto_rvalue", "int main() { auto& r = 1; return 0; }", false, 0,
         "E_SEMA_AUTO_DEDUCTION"},
        {"ref_return_assign", "int& get(int& x) { return x; } int main() { int x = 1; get(x) = 5; return x; }",
         true, 5},
        {"ref_return_value", "int& get(int& x) { return x; } int main() { int x = 1; int n = get(x); return n; }",
         true, 1},
        {"ref_return_const", "const int& read(const int& x) { return x; } int main() { int x = 1; return read(x); }",
         true, 1},
        {"ref_return_addr", "int& get(int& x) { return x; } int main() { int x = 1; int* p = &get(x); *p = 7; return x; }",
         true, 7},
        {"ref_return_auto", "int& get(int& x) { return x; } int main() { int x = 1; auto& r = get(x); r = 8; return x; }",
         true, 8},
        {"ref_return_member", "struct S { int x; } int& get(S& s) { return s.x; } "
                              "int main() { S s = {1}; get(s) = 7; return s.x; }", true, 7},
        {"ref_return_array", "int& at(int[3]& a) { return a[1]; } "
                             "int main() { int[3] a = {1, 2, 3}; at(a) = 9; return a[1]; }", true, 9},
        {"ref_return_global", "int g = 1; int& get() { return g; } int main() { get() = 6; return g; }",
         true, 6},
        {"ref_return_nested", "int& id(int& x) { return x; } int& get(int& x) { return id(x); } "
                              "int main() { int x = 1; get(x) = 4; return x; }", true, 4},
        {"ref_return_lvalue", "int& f() { return 1; } int main() { return 0; }", false, 0,
         "E_SEMA_RETURN_REFERENCE_LVALUE"},
        {"ref_return_const_target", "int& f() { const int x = 1; return x; } int main() { return 0; }",
         false, 0, "E_SEMA_RETURN_REFERENCE_CONST"},
        {"ref_return_rvalue_type", "int&& f() { int x = 1; return x; } int main() { return 0; }",
         false, 0, "E_SEMA_REFERENCE_RVALUE"},
        {"ref_return_type", "int& f() { int* p = nullptr; return p; } int main() { return 0; }",
         false, 0, "E_SEMA_RETURN_TYPE"},
        {"rvalue_param", "int take(int&& x) { x = x + 1; return x; } int main() { return take(4); }",
         true, 5},
        {"rvalue_param_lvalue", "int take(int&& x) { return x; } int main() { int y = 1; return take(y); }",
         false, 0, "E_SEMA_REFERENCE_RVALUE"},
        {"rvalue_param_const", "int take(const int&& x) { return x; } int main() { return take(1); }",
         true, 1},
        {"rvalue_param_const_drop", "int take(int&& x) { return x; } "
                                    "int main() { return take((const int)1); }", false, 0,
         "E_SEMA_REFERENCE_CONST"},
        {"rvalue_return", "int&& value() { return 42; } int main() { int n = value(); return n; }",
         true, 42},
        {"rvalue_return_param", "int&& value() { return 42; } int take(int&& x) { return x; } "
                                "int main() { return take(value()); }", true, 42},
        {"rvalue_return_lvalue", "int&& value() { int x = 1; return x; } int main() { return 0; }",
         false, 0, "E_SEMA_REFERENCE_RVALUE"},
        {"rvalue_call_lvalue", "int&& value() { return 42; } int main() { value() = 1; return 0; }",
         false, 0, "E_SEMA_ASSIGN_LVALUE"},
        {"rvalue_call_address", "int&& value() { return 42; } int main() { int* p = &value(); return 0; }",
         false, 0, "E_SEMA_ADDRESS_OF_RVALUE"},
        {"rvalue_return_type", "int&& value() { int* p = nullptr; return p; } int main() { return 0; }",
         false, 0, "E_SEMA_RETURN_TYPE"},
        {"auto_rvalue", "int main() { auto&& x = 1; return 0; }", false, 0,
         "E_SEMA_REFERENCE_RVALUE"},
        {"rvalue_return_const", "const int&& value() { return 1; } int main() { return value(); }",
         true, 1},
        {"rvalue_return_const_drop", "int&& value() { return (const int)1; } int main() { return 0; }",
         false, 0, "E_SEMA_REFERENCE_CONST"},
        {"rvalue_param_named", "int f(int&& x) { int& r = x; r = 9; return x; } "
                               "int main() { return f(1); }", true, 9},
        {"rvalue_return_from_lvalue_ref", "int& lref(int& x) { return x; } "
                                          "int&& value(int& x) { return lref(x); } "
                                          "int main() { int x = 1; return 0; }", false, 0,
         "E_SEMA_REFERENCE_RVALUE"},
        {"default_zero", "int f(int a = 1, int b = 2) { return a + b; } "
                         "int main() { return f(); }", true, 3},
        {"default_empty_slot", "int f(int a = 1, int b = 2) { return a + b; } "
                               "int main() { return f(, 5); }", true, 6},
        {"default_any_position", "int f(int a = 1, int b) { return a * 10 + b; } "
                                 "int main() { return f(, 5); }", true, 15},
        {"default_decl", "int f(int a = 2); int f(int a) { return a; } "
                         "int main() { return f(); }", true, 2},
        {"default_pointer", "int* f(int* p = nullptr) { return p; } "
                            "int main() { return f() == nullptr ? 0 : 1; }", true, 0},
        {"default_float", "double f(double x = 1.5) { return x; } "
                          "int main() { return (int)f(); }", true, 1},
        {"default_sizeof", "int f(int a = (int)sizeof(int)) { return a; } "
                           "int main() { return f(); }", true, 4},
        {"default_enum", "enum E { A, B } int f(E e = E::B) { return (int)e; } "
                         "int main() { return f(); }", true, 1},
        {"overload_int", "int f(int x) { return 10 + x; } "
                         "int f(double x) { return 20 + (int)x; } "
                         "int main() { return f(1); }", true, 11},
        {"overload_double", "int f(int x) { return 10 + x; } "
                            "int f(double x) { return 20 + (int)x; } "
                            "int main() { return f(1.0); }", true, 21},
        {"overload_zero", "int f() { return 1; } int f(int x = 2) { return 10 + x; } "
                          "int main() { return f(); }", true, 1},
        {"overload_all_default", "int f(int x = 2) { return 10 + x; } "
                                 "int main() { return f(); }", true, 12},
        {"overload_ambiguous", "int f(int x = 2) { return 10 + x; } "
                               "int f(int x = 3, int y = 4) { return 20 + x + y; } "
                               "int main() { return f(); }", false, 0,
         "E_SEMA_AMBIGUOUS_OVERLOAD"},
        {"overload_ref", "int f(int& x) { return 1; } "
                         "int f(const int& x) { return 2; } "
                         "int main() { int x = 0; return f(x); }", true, 1},
        {"overload_ref_const", "int f(int& x) { return 1; } "
                               "int f(const int& x) { return 2; } "
                               "int main() { const int x = 0; return f(x); }", true, 2},
        {"overload_default_rank", "int f(int x = 1) { return 10 + x; } "
                                  "int f(double x = 2) { return 20 + (int)x; } "
                                  "int main() { return f(5); }", true, 15},
        {"overload_unresolved", "int f(int x) { return 1; } "
                                "int f(double x) { return 2; } "
                                "int main() { return f(nullptr); }", false, 0,
         "E_SEMA_OVERLOAD_UNRESOLVED"},
        {"overload_return", "int f(int x) { return 1; } double f(int x) { return 2; } "
                            "int main() { return 0; }", false, 0,
         "E_SEMA_OVERLOAD_RETURN"},
        {"default_missing", "int f(int a = 1, int b) { return a + b; } "
                            "int main() { return f(); }", false, 0,
         "E_SEMA_MISSING_ARGUMENT"},
        {"default_duplicate", "int f(int a = 1); int f(int a = 2); "
                              "int main() { return 0; }", false, 0,
         "E_SEMA_DEFAULT_REDEFINITION"},
        {"default_not_const", "int g = 1; int f(int a = g) { return a; } "
                              "int main() { return 0; }", false, 0,
         "E_SEMA_DEFAULT_NOT_CONSTANT"},
        {"default_reference", "int f(int& a = 1) { return a; } "
                              "int main() { return 0; }", false, 0,
         "E_SEMA_DEFAULT_REFERENCE"},
        {"default_type", "int f(int a = 1.5) { return a; } "
                         "int main() { return 0; }", false, 0,
         "E_SEMA_DEFAULT_TYPE"},
        {"main_overload", "int main() { return 0; } int main(int x) { return x; }", false,
         0, "E_SEMA_MAIN_OVERLOAD"},
        {"namespace_function", "namespace N { int add(int a, int b) { return a + b; } } "
                               "int main() { return N::add(2, 3); }", true, 5},
        {"namespace_nested", "namespace A { namespace B { int f() { return 4; } } } "
                             "int main() { return A::B::f(); }", true, 4},
        {"namespace_merge", "namespace A { int x = 1; } namespace A { int y = 2; } "
                            "int main() { return A::x + A::y; }", true, 3},
        {"namespace_global", "namespace A { int g = 6; } int main() { return A::g; }",
         true, 6},
        {"namespace_type", "namespace A { struct S { int x; } } "
                           "int main() { A::S s = {7}; return s.x; }", true, 7},
        {"namespace_type_alias", "namespace A { type ID int } "
                                 "int main() { A::ID id = (A::ID)9; return (int)id; }",
         true, 9},
        {"namespace_enum", "namespace A { enum E { X, Y } } int main() { return (int)A::E::Y; }",
         true, 1},
        {"namespace_default", "namespace A { enum E { X, Y } int f(E e = E::Y) { return (int)e; } } "
                              "int main() { return A::f(); }", true, 1},
        {"namespace_overload", "namespace A { int f(int x) { return 1; } "
                               "int f(double x) { return 2; } } "
                               "int main() { return A::f(1); }", true, 1},
        {"namespace_outer", "namespace A { int g = 7; namespace B { int f() { return g; } } } "
                            "int main() { return A::B::f(); }", true, 7},
        {"namespace_recursion", "namespace A { int fact(int n) { "
                                "if (n <= 1) { return 1; } return n * fact(n - 1); } } "
                                "int main() { return A::fact(5); }", true, 120},
        {"namespace_main", "namespace A { int main() { return 1; } } "
                           "int main() { return 0; }", true, 0},
        {"namespace_using", "namespace A { int f() { return 1; } } using A::f; "
                            "int main() { return f(); }", false, 0,
         "E_PARSE_UNSUPPORTED_ALIAS"},
        {"namespace_global_undeclared", "namespace A { int x = 1; } "
                                        "int main() { return x; }", false, 0,
         "E_SEMA_UNDECLARED_NAME"},
    };

    for (const TestCase& test : cases) {
        run_case(test);
    }

    std::cout << "M0 tests: " << passed << " passed, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}
