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
    // Optional expected host print stream, one decimal value per line. A
    // nullptr value means the case does not assert printed output.
    const char* expected_stdout = nullptr;
};

int failures = 0;
int passed = 0;

bool contains(const std::string& text, const char* needle) {
    return needle == nullptr || text.find(needle) != std::string::npos;
}

std::string escape_for_message(const std::string& text) {
    std::string escaped;
    for (const char ch : text) {
        switch (ch) {
        case '\n': escaped += "\\n"; break;
        case '\r': escaped += "\\r"; break;
        case '\t': escaped += "\\t"; break;
        case '\\': escaped += "\\\\"; break;
        default: escaped.push_back(ch); break;
        }
    }
    return escaped;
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
        if (test.expected_runtime_code == nullptr) {
            ++failures;
            std::cerr << "[FAIL] " << test.name << ": unexpected runtime error "
                      << result.error_code << ": " << result.error_message << '\n';
            return;
        }
        if (!contains(result.error_code, test.expected_runtime_code)) {
            ++failures;
            std::cerr << "[FAIL] " << test.name << ": runtime error "
                      << result.error_code << ": " << result.error_message << '\n';
            return;
        }
        ++passed;
        return;
    }

    if (test.expected_runtime_code != nullptr) {
        ++failures;
        std::cerr << "[FAIL] " << test.name << ": expected runtime error "
                  << test.expected_runtime_code << ", but the program finished with exit "
                  << result.exit_code << '\n';
        return;
    }

    if (result.exit_code != test.expected_exit) {
        ++failures;
        std::cerr << "[FAIL] " << test.name << ": exit expected " << test.expected_exit
                  << ", got " << result.exit_code << '\n';
        return;
    }

    if (test.expected_stdout != nullptr) {
        std::string actual_stdout;
        for (const int64_t value : printed) {
            actual_stdout += std::to_string(value);
            actual_stdout.push_back('\n');
        }
        if (actual_stdout != test.expected_stdout) {
            ++failures;
            std::cerr << "[FAIL] " << test.name << ": stdout expected \""
                      << escape_for_message(test.expected_stdout)
                      << "\", got \"" << escape_for_message(actual_stdout)
                      << "\"\n";
            return;
        }
    }
    ++passed;
}

// Host signature validation that needs a custom HostTable (the default host
// table only binds print(int)).
void run_host_signature_checks() {
    {
        // Host reference returns are not M0: the checker must reject the
        // HostTable entry before the lowerer ever sees the Program.
        rc::HostTable hosts;
        rc::HostFunction host;
        host.name = "refhost";
        host.return_type =
            rc::makeReference(rc::makeScalar(rc::TypeKind::Int), false);
        hosts.push_back(host);
        rc::Program program;
        rc::Diagnostics diagnostics;
        rc::Compiler compiler(hosts);
        const bool compiled = compiler.compile(
            "int main() { return refhost(); }", program, diagnostics, true);
        const std::string formatted = diagnostics.format("<test>");
        if (compiled ||
            formatted.find("E_SEMA_HOST_REFERENCE_RETURN") == std::string::npos) {
            ++failures;
            std::cerr << "[FAIL] host_reference_return: expected compile error "
                         "E_SEMA_HOST_REFERENCE_RETURN\n"
                      << formatted;
        } else {
            ++passed;
        }
    }
    {
        // Host reference parameters remain accepted by the checker.
        rc::HostTable hosts;
        rc::HostFunction host;
        host.name = "touch";
        host.return_type = rc::makeScalar(rc::TypeKind::Void);
        host.param_types.push_back(
            rc::makeReference(rc::makeScalar(rc::TypeKind::Int), false));
        hosts.push_back(host);
        rc::Program program;
        rc::Diagnostics diagnostics;
        rc::Compiler compiler(hosts);
        const bool compiled = compiler.compile(
            "int main() { int x = 1; touch(x); return x; }", program,
            diagnostics, true);
        if (!compiled) {
            ++failures;
            std::cerr << "[FAIL] host_reference_parameter: expected compile ok\n"
                      << diagnostics.format("<test>");
        } else {
            ++passed;
        }
    }
}

} // namespace

int main() {
    const TestCase cases[] = {
        {"return_42", "int main() { return 42; }", true, 42},
        {"return_implicit_zero", "int main() { }", true, 0},
        // M0 F1: fallthrough compiles; only reaching the implicit end fails.
        {"nonvoid_fallthrough_uncalled", "int f() { } int main() { return 7; }",
         true, 7},
        {"nonvoid_fallthrough_called", "int f() { } int main() { return f(); }",
         true, 0, nullptr, "E_RUNTIME_NO_RETURN"},
        {"nonvoid_fallthrough_branch",
         "int f(int x) { if (x > 0) { return 1; } } "
         "int main() { return f(0); }",
         true, 0, nullptr, "E_RUNTIME_NO_RETURN"},
        {"nonvoid_fallthrough_branch_return",
         "int f(int x) { if (x > 0) { return 1; } } "
         "int main() { return f(1); }",
         true, 1},
        {"nonvoid_fallthrough_nested_bypass",
         "int f() { } "
         "int g(bool x) { if (x) { return f(); } return 3; } "
         "int main() { return g(false); }",
         true, 3},
        {"nonvoid_fallthrough_nested_reached",
         "int f() { } "
         "int g(bool x) { if (x) { return f(); } return 3; } "
         "int main() { return g(true); }",
         true, 0, nullptr, "E_RUNTIME_NO_RETURN"},
        {"reference_fallthrough_called",
         "int& f() { } int main() { return f(); }",
         true, 0, nullptr, "E_RUNTIME_NO_RETURN"},
        {"void_fallthrough_unchanged",
         "void v() { } int main() { v(); return 5; }", true, 5},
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
        {"print", "int main() { print(123); return 0; }", true, 0, nullptr, nullptr,
         true, "123\n"},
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
        {"empty_struct_layout", "struct E { } struct O { E e; int x; } "
                                "int main() { O o = { {}, 5 }; "
                                "return (int)(sizeof(E) * 100 + sizeof(O)) + o.x; }",
         true, 113},
        {"void_function", "int g = 0; void set() { g = 5; } "
                          "int main() { set(); return g; }", true, 5},
        {"float_value", "int main() { float f = 1.5; return (int)(f * 2.0); }", true, 3},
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
        {"fn_value_local", "int add(int a, int b) { return a + b; } "
                           "int main() { int(int, int) f = add; return f(2, 3); }", true, 5},
        {"fn_pointer_local", "int add(int a, int b) { return a + b; } "
                             "int main() { int(int, int)* p = &add; return (*p)(4, 5); }", true, 9},
        {"fn_param_value", "int add(int a, int b) { return a + b; } "
                           "int apply(int(int, int) f, int a, int b) { return f(a, b); } "
                           "int main() { return apply(add, 3, 4); }", true, 7},
        {"fn_param_pointer", "int add(int a, int b) { return a + b; } "
                             "int apply(int(int, int)* f, int a, int b) { return (*f)(a, b); } "
                             "int main() { return apply(&add, 3, 4); }", true, 7},
        {"fn_return_pointer", "int add(int a, int b) { return a + b; } "
                              "int(int, int)* pick() { return &add; } "
                              "int main() { return (*pick())(2, 3); }", true, 5},
        {"fn_global_value_pointer", "int add(int a, int b) { return a + b; } "
                                    "int(int, int) gf = add; int(int, int)* gp = &add; "
                                    "int main() { return gf(1, 2) + (*gp)(3, 4); }", true, 10},
        {"fn_struct_field", "int add(int a, int b) { return a + b; } "
                            "struct Ops { int(int, int) f; int(int, int)* p; } "
                            "Ops gops = { add, &add }; "
                            "int main() { Ops ops = { add, &add }; "
                            "return ops.f(1, 2) + (*ops.p)(3, 4) + gops.f(1, 1) + (*gops.p)(2, 2); }",
         true, 16},
        {"fn_target_initializer", "int f(int x) { return 10 + x; } "
                                  "int f(double x) { return 20 + (int)x; } "
                                  "int(int) g = f; "
                                  "int main() { int(int) h = f; return g(5) + h(6); }", true, 31},
        {"fn_target_assignment", "int f(int x) { return 10 + x; } "
                                 "int f(double x) { return 20 + (int)x; } "
                                 "int base(int x) { return x; } "
                                 "int main() { int(int) g = base; g = f; return g(5); }", true, 15},
        {"fn_target_return", "int f(int x) { return 10 + x; } "
                             "int f(double x) { return 20 + (int)x; } "
                             "int(int)* pick() { return &f; } "
                             "int main() { return (*pick())(5); }", true, 15},
        {"fn_target_return_value", "int f(int x) { return 10 + x; } "
                                   "int f(double x) { return 20 + (int)x; } "
                                   "int(int) pick() { return f; } "
                                   "int main() { return pick()(5); }", true, 15},
        {"fn_target_cast", "int f(int x) { return 10 + x; } "
                           "int f(double x) { return 20 + (int)x; } "
                           "int main() { int(int) a = (int(int))f; "
                           "int(int)* p = (int(int)*)&f; return a(5) + (*p)(6); }", true, 31},
        {"fn_target_argument", "int f(int x) { return 10 + x; } "
                               "int f(double x) { return 20 + (int)x; } "
                               "int apply(int(int) cb) { return cb(5); } "
                               "int main() { return apply(f); }", true, 15},
        {"fn_target_field_init", "int f(int x) { return 10 + x; } "
                                 "int f(double x) { return 20 + (int)x; } "
                                 "struct S { int(int) cb; } S gs = { f }; "
                                 "int main() { S s = { f }; return gs.cb(5) + s.cb(6); }", true, 31},
        {"fn_target_field_assign", "int f(int x) { return 10 + x; } "
                                   "int f(double x) { return 20 + (int)x; } "
                                   "int base(int x) { return x; } "
                                   "struct S { int(int) cb; } "
                                   "int main() { S s = { base }; s.cb = f; return s.cb(5); }", true,
         15},
        {"fn_auto_unique", "int add(int a, int b) { return a + b; } "
                           "int main() { auto g = add; auto p = &add; return g(1, 2) + (*p)(3, 4); }",
         true, 10},
        {"fn_auto_cast", "int f(int x) { return 10 + x; } "
                         "int f(double x) { return 20 + (int)x; } "
                         "int main() { auto g = (int(int))f; return g(5); }", true, 15},
        {"fn_auto_ambiguous", "int f(int x) { return x; } int f(double x) { return 2; } "
                              "int main() { auto g = f; return 0; }", false, 0,
         "E_SEMA_AMBIGUOUS_OVERLOAD"},
        {"fn_namespace", "namespace N { int f(int x) { return 10 + x; } "
                         "int f(double x) { return 20 + (int)x; } "
                         "int(int) g = f; int(int)* p = &f; } "
                         "int main() { return N::g(1) + (*N::p)(2); }", true, 23},
        {"fn_defaults", "int f(int a = 1, int b = 2) { return a * 10 + b; } "
                        "int main() { int(int, int) g = f; return f() + g(3, 4); }", true, 46},
        {"fn_defaults_value_missing", "int f(int a = 1, int b = 2) { return a; } "
                                      "int main() { int(int, int) g = f; return g(3); }", false, 0,
         "E_SEMA_MISSING_ARGUMENT"},
        {"fn_ref_param_value", "int inc(int& x) { x = x + 1; return x; } "
                               "int(int&) rv = inc; "
                               "int main() { int x = 4; int n = rv(x); return x * 10 + n; }", true,
         55},
        {"fn_ref_to_pointer", "int add(int a, int b) { return a + b; } "
                              "int sub(int a, int b) { return a - b; } "
                              "int main() { int(int, int)* p = &add; int(int, int)*& r = p; "
                              "r = &sub; return (*r)(5, 2); }", true, 3},
        {"fn_pointer_identity", "int add(int a, int b) { return a + b; } "
                                "int main() { int(int, int)* p = &add; int(int, int)* q = &add; "
                                "if (p != q) { return 1; } if (p == nullptr) { return 2; } return 7; }",
         true, 7},
        {"fn_sizeof_pointer", "int main() { return sizeof(int(int, int)*) == 8 ? 1 : 0; }", true, 1},
        {"fn_void_pointer_roundtrip", "int add(int a, int b) { return a + b; } "
                                      "int main() { int(int, int)* p = &add; void* raw = (void*)p; "
                                      "int(int, int)* q = (int(int, int)*)raw; return (*q)(2, 3); }",
         true, 5},
        {"fn_pointer_array", "int add(int a, int b) { return a + b; } "
                             "int sub(int a, int b) { return a - b; } "
                             "int main() { int(int, int)*[2] a = { &add, &sub }; "
                             "return (*a[0])(5, 2) + (*a[1])(5, 2); }", true, 10},
        {"fn_void_return", "int g = 0; void set(int x) { g = x; } "
                           "void(int) vf = set; void(int)* vp = &set; "
                           "int main() { vf(3); (*vp)(4); return g; }", true, 4},
        {"fn_nested_return", "int add(int a, int b) { return a + b; } "
                             "int(int, int)* pick(int which) { if (which == 0) { return &add; } "
                             "return &add; } "
                             "int(int, int)*(int) fp = pick; "
                             "int main() { return (*fp(0))(3, 4); }", true, 7},
        {"fn_forward", "int later(int x); int(int) g = later; "
                       "int main() { return g(4); } int later(int x) { return x + 6; }", true, 10},
        {"fn_nominal_callback", "int add(int a, int b) { return a + b; } "
                                "type Callback int(int, int)* "
                                "int main() { Callback cb = (Callback)&add; "
                                "return sizeof(Callback) == 8 ? 1 : 0; }", true, 1},
        {"fn_null_pointer_call", "int main() { int(int, int)* p = nullptr; return (*p)(1, 2); }",
         true, 0, nullptr, "E_RUNTIME_NULL"},
        {"fn_empty_value_call", "int main() { int(int, int) f; return f(1, 2); }", true, 0,
         nullptr, "E_RUNTIME_NULL_FUNCTION"},
        {"fn_sizeof_value", "int main() { int(int) f; return (int)sizeof(f); }", false, 0,
         "E_SEMA_SIZEOF_FUNCTION"},
        {"fn_sizeof_type", "int main() { return (int)sizeof(int(int)); }", false, 0,
         "E_SEMA_SIZEOF_FUNCTION"},
        {"fn_array_of_function", "int(int)[2] a; int main() { return 0; }", false, 0,
         "E_SEMA_FUNCTION_ARRAY"},
        {"fn_reference", "int(int)& r; int main() { return 0; }", false, 0,
         "E_SEMA_FUNCTION_REFERENCE"},
        {"fn_return_value", "int add(int a, int b) { return a + b; } "
                            "int(int, int) pick() { return add; } "
                            "int main() { return pick()(2, 3); }", true, 5},
        {"fn_return_array", "int[3](int) g; int main() { return 0; }", false, 0,
         "E_SEMA_FUNCTION_RETURN_ARRAY"},
        {"fn_value_to_pointer", "int add(int a, int b) { return a + b; } "
                                "int main() { int(int, int) f = add; int(int, int)* p = f; return 0; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"fn_pointer_to_value", "int add(int a, int b) { return a + b; } "
                                "int main() { int(int, int)* p = &add; int(int, int) f = p; return 0; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"fn_pointer_direct_call", "int add(int a, int b) { return a + b; } "
                                   "int main() { int(int, int)* p = &add; return p(1, 2); }",
         false, 0, "E_SEMA_CALL_POINTER"},
        {"fn_value_missing_arg", "int add(int a, int b) { return a + b; } "
                                 "int main() { int(int, int) g = add; return g(1); }", false, 0,
         "E_SEMA_MISSING_ARGUMENT"},
        {"fn_value_too_many_args", "int add(int a, int b) { return a + b; } "
                                   "int main() { int(int, int) g = add; return g(1, 2, 3); }",
         false, 0, "E_SEMA_ARGUMENT_COUNT"},
        {"fn_default_not_shortened", "int add(int a, int b = 1) { return a + b; } "
                                     "int main() { int(int)* p = &add; return 0; }", false, 0,
         "E_SEMA_OVERLOAD_UNRESOLVED"},
        {"fn_wrong_target", "int f(int x) { return x; } int f(double x) { return 2; } "
                            "int main() { int(long) g = f; return 0; }", false, 0,
         "E_SEMA_OVERLOAD_UNRESOLVED"},
        {"fn_cast_value_pointer", "int add(int a, int b) { return a + b; } "
                                  "int main() { int(int, int) f = add; "
                                  "int(int, int)* p = (int(int, int)*)f; return 0; }", false, 0,
         "E_SEMA_CAST"},
        {"fn_cast_pointer_value", "int add(int a, int b) { return a + b; } "
                                  "int main() { int(int, int)* p = &add; "
                                  "int(int, int) f = (int(int, int))p; return 0; }", false, 0,
         "E_SEMA_CAST"},
        {"fn_pointer_index", "int add(int a, int b) { return a + b; } "
                             "int main() { int(int, int)* p = &add; "
                             "return p[0] == nullptr ? 1 : 0; }", false, 0,
         "E_SEMA_FUNCTION_POINTER_ARITH"},
        {"fn_pointer_arithmetic", "int add(int a, int b) { return a + b; } "
                                  "int main() { int(int, int)* p = &add; p = p + 1; return 0; }",
         false, 0, "E_SEMA_ARITHMETIC_TYPE"},
        {"fn_pointer_void_implicit", "int add(int a, int b) { return a + b; } "
                                     "int main() { int(int, int)* p = &add; void* raw = p; return 0; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"fn_void_to_pointer_implicit", "int main() { void* raw = nullptr; int(int)* p = raw; return 0; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"fn_type_base", "type F int(int) int main() { return 0; }", false, 0,
         "E_SEMA_TYPE_BASE"},
        {"fn_param_name", "int apply(int(int x) f) { return 0; } int main() { return 0; }",
         false, 0, "E_PARSE_FUNCTION_TYPE_PARAM"},
        {"fn_param_default", "int apply(int(int = 0) f) { return 0; } int main() { return 0; }",
         false, 0, "E_PARSE_FUNCTION_TYPE_PARAM"},
        {"fn_param_void", "int apply(int(void) f) { return 0; } int main() { return 0; }",
         false, 0, "E_SEMA_FUNCTION_PARAM_VOID"},
        // RC-TYP-02: an array parameter (also in a function type) is adjusted
        // to a pointer; an array rvalue reference remains rejected and keeps
        // this negative case meaningful.
        {"fn_param_array", "int apply(int(int[2]&&) f) { return 0; } int main() { return 0; }",
         false, 0, "E_SEMA_FUNCTION_PARAM_ARRAY"},
        {"fn_assign_through_pointer", "int add(int a, int b) { return a + b; } "
                                      "int main() { int(int, int)* p = &add; int(int, int) g = add; "
                                      "*p = g; return 0; }", false, 0,
         "E_SEMA_ASSIGN_FUNCTION"},
        {"fn_call_nonfunction", "int main() { int x = 1; return x(2); }", false, 0,
         "E_SEMA_CALL_TARGET"},
        {"fn_call_undeclared", "int main() { return nope(1); }", false, 0,
         "E_SEMA_UNDECLARED_FUNCTION"},
        {"fn_grouped_return_type", "int add(int a, int b) { return a + b; } "
                                   "int(int, int)* pick(int which) { return &add; } "
                                   "(int(int, int)*)(int) fp = pick; "
                                   "int main() { (int(int, int)*)(int) lp = pick; "
                                   "return (*fp(0))(3, 4) + (*lp(0))(1, 2); }", true, 10},
        {"fn_grouped_function_return", "int add(int a, int b) { return a + b; } "
                                       "int(int, int) pick(int which) { return add; } "
                                       "(int(int, int))(int) fp = pick; "
                                       "int main() { return fp(0)(2, 3); }", true, 5},
        {"fn_grouped_cast_statement", "int main() { int x = 3; (int)x; return x; }", true, 3},
        {"fn_value_signature_mismatch", "int f(int x) { return x; } double g(int x) { return (double)x; } "
                                        "int main() { int(int) a = f; double(int) b = g; a = b; return 0; }",
         false, 0, "E_SEMA_ASSIGN_TYPE"},
        {"fn_pointer_signature_mismatch", "int f(int x) { return x; } double g(int x) { return (double)x; } "
                                          "int main() { int(int)* p = &f; double(int)* q = &g; "
                                          "p = q; return 0; }", false, 0,
         "E_SEMA_ASSIGN_TYPE"},
        {"fn_ref_return", "int g = 1; int& ref(int x) { g = x; return g; } "
                          "int&(int) fv = ref; int&(int)* fp = &ref; "
                          "int main() { fv(5) = 7; (*fp)(9) = 4; return g; }", true, 4},

        {"null_scalar_zero", "int main() { int x = null; bool b = null; char c = null; "
                             "float f = null; return x + (b ? 1 : 0) + (int)c + (int)f; }",
         true, 0},
        {"null_struct_zero", "struct S { int a; int b; } "
                             "int main() { S s = null; return s.a + s.b; }", true, 0},
        {"null_array_zero", "int main() { int[3] a = null; return a[0] + a[1] + a[2]; }",
         true, 0},
        {"null_bool_context", "int main() { bool a = (null ? true : false); bool b = !null; "
                              "bool c = (null && true); bool d = (null || true); "
                              "if (a) { return 1; } if (!b) { return 2; } "
                              "if (c) { return 3; } if (!d) { return 4; } return 0; }",
         true, 0},
        {"null_bool_compare", "int main() { bool b = null; if (b != null) { return 1; } "
                              "if (null == true) { return 2; } return 0; }", true, 0},
        {"null_to_pointer_error", "int main() { int* p = null; return 0; }", false, 0,
         "E_SEMA_INITIALIZER_TYPE"},
        {"null_explicit_pointer_error", "int main() { int* p = (int*)null; return 0; }",
         false, 0, "E_SEMA_CAST"},
        {"nullptr_to_scalar_error", "int main() { int x = nullptr; return 0; }", false, 0,
         "E_SEMA_INITIALIZER_TYPE"},
        {"integer_zero_to_pointer_error", "int main() { int* p = 0; return 0; }", false, 0,
         "E_SEMA_INITIALIZER_TYPE"},

        {"const_pointer_add_ok", "int main() { int x = 7; int* p = &x; const int* q = p; "
                                 "*p = 9; return *q; }", true, 9},
        {"const_pointer_drop_error", "int main() { int x = 1; const int* p = &x; "
                                     "int* q = p; return 0; }", false, 0,
         "E_SEMA_INITIALIZER_TYPE"},
        {"const_pointer_compare", "int main() { int x = 1; int* p = &x; const int* q = p; "
                                  "return p == q ? 1 : 0; }", true, 1},
        {"const_pointer_ternary", "int main() { int x = 3; int* p = &x; const int* q = p; "
                                  "bool c = true; const int* r = c ? p : q; return *r; }",
         true, 3},
        {"const_pointer_overload", "int f(int* p) { return 1; } "
                                   "int f(const int* p) { return 2; } "
                                   "int main() { int x = 1; int* p = &x; const int* q = p; "
                                   "return f(p) * 10 + f(q); }", true, 12},
        {"const_void_pointer_error", "int main() { const void* p = nullptr; return 0; }",
         false, 0, "E_SEMA_CONST_VOID"},
        {"const_void_error", "int main() { const void x; return 0; }", false, 0,
         "E_SEMA_CONST_VOID"},

        {"number_suffix_u_error", "int main() { int x = 1u; return x; }", false, 0,
         "E_LEX_BAD_NUMBER"},
        {"number_suffix_upper_u_error", "int main() { int x = 1U; return x; }", false, 0,
         "E_LEX_BAD_NUMBER"},
        {"number_suffix_l_error", "int main() { long x = 1L; return 0; }", false, 0,
         "E_LEX_BAD_NUMBER"},
        {"number_suffix_f_error", "int main() { float f = 1.5f; return 0; }", false, 0,
         "E_LEX_BAD_NUMBER"},
        {"number_suffix_hex_error", "int main() { int x = 0xFFu; return 0; }", false, 0,
         "E_LEX_BAD_NUMBER"},
        {"numbers_without_suffix", "int main() { int a = 10; long b = 0x10; double c = 1.5; "
                                   "return a + (int)b + (int)c; }", true, 27},
        {"float_literal_target", "int main() { float f = 1.5; double d = 2.5; "
                                 "return (int)(f * 2.0) + (int)d; }", true, 5},
        {"float_literal_negative_target", "int main() { float f = -1.5; "
                                          "double d = +2.5; "
                                          "return (int)(f * 2.0) + 5 + (int)d; }", true, 4},

        {"negative_int_min", "int main() { int x = -2147483648; "
                             "return x == -2147483648 ? 7 : 0; }", true, 7},
        {"negative_width_min", "int main() { short s = -32768; char c = -128; "
                               "long l = -2147483648; if (s != -32768) { return 1; } "
                               "if (c != -128) { return 2; } "
                               "if (l != -2147483648) { return 3; } return 0; }", true, 0},
        {"negative_min_auto_int", "int main() { auto x = -2147483648; "
                                  "return sizeof(x) == 4 ? 1 : 0; }", true, 1},
        {"negative_min_parenthesized_error", "int main() { int x = -(2147483648); return 0; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"positive_min_literal_long", "int main() { long x = 2147483648; "
                                      "return x == 2147483648 ? 1 : 0; }", true, 1},
        {"positive_min_literal_int_error", "int main() { int x = 2147483648; return 0; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"negative_long_min", "int main() { long x = -9223372036854775808; "
                              "return x == -9223372036854775807 - 1 ? 1 : 0; }", true, 1},
        {"negative_long_min_hex", "int main() { long x = -0x8000000000000000; "
                                  "return x == -9223372036854775807 - 1 ? 1 : 0; }", true, 1},
        {"unsigned_long_int64_min_magnitude", "int main() { "
                                              "unsigned long x = 9223372036854775808; "
                                              "return (int)(x >> 63); }", true, 1},
        // M16: unsuffixed integer literals in [2^63, 2^64-1] are accepted
        // lexically; the checker accepts them only for an unsigned long
        // target and constant paths keep the unsigned bit pattern.
        {"m16_unsigned_long_uint64_max",
         "int main() { unsigned long x = 18446744073709551615; "
         "unsigned long y = 0xFFFFFFFFFFFFFFFF; "
         "unsigned long z = 0b1111111111111111111111111111111111111111111111111111111111111111; "
         "if (x != y || y != z) { return 1; } "
         "if ((x >> 63) != 1) { return 2; } "
         "if (x + 1 != 0) { return 3; } "
         "if (x / 3 != 6148914691236517205) { return 4; } "
         "if (x % 10 != 5) { return 5; } "
         "if (!(x > 9223372036854775807)) { return 6; } "
         "return 0; }",
         true, 0},
        {"m16_unsigned_long_global_folding",
         "unsigned long g = 18446744073709551615; "
         "unsigned long h = 0xFFFFFFFFFFFFFFFF; "
         "int main() { return (g == h && (g >> 63) == 1) ? 0 : 1; }",
         true, 0},
        {"m16_unsigned_long_switch_case",
         "int main() { unsigned long x = 18446744073709551615; "
         "switch (x) { case 18446744073709551615: return 0; default: return 1; } }",
         true, 0},
        {"m16_unsigned_long_switch_fold_unsigned",
         "int main() { unsigned long q = 6148914691236517205; "
         "switch (q) { "
         "case (unsigned long)18446744073709551615 / 3: break; "
         "default: return 1; } "
         "unsigned long one = 1; "
         "switch (one) { "
         "case (unsigned long)18446744073709551615 >> 63: break; "
         "default: return 2; } "
         "return 0; }",
         true, 0},
        {"m16_unsigned_long_above_min_magnitude",
         "int main() { unsigned long a = 9223372036854775808; "
         "unsigned long b = 9223372036854775809; "
         "return (int)((a >> 63) + (b & 1)); }",
         true, 2},
        {"m16_unsigned_long_cast_target_ok",
         "int main() { unsigned long x = (unsigned long)18446744073709551615; "
         "return (int)(x >> 63); }",
         true, 1},
        {"m16_unsigned_long_signed_target_error",
         "int main() { long x = 18446744073709551615; return 0; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m16_unsigned_long_narrow_unsigned_target_error",
         "int main() { unsigned int x = 18446744073709551615; return 0; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m16_unsigned_long_overflow_lex_error",
         "int main() { unsigned long x = 18446744073709551616; return 0; }",
         false, 0, "E_LEX_BAD_NUMBER"},
        {"m16_unsigned_long_no_target_error",
         "int main() { return 18446744073709551615 == 0 ? 0 : 1; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m16_unsigned_long_signed_cast_error",
         "int main() { long x = (long)18446744073709551615; return 0; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m16_unsigned_long_negative_error",
         "int main() { unsigned long x = -18446744073709551615; return 0; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},

        // M18: local grouped-type declarations parse (the grammar's
        // grouped_type form) while "(int)x;" remains a cast expression.
        {"m18_local_grouped_int", "int main() { (int) x = 3; return x; }",
         true, 3},
        {"m18_local_grouped_array",
         "int main() { (int[2]) a = {1, 2}; return a[1]; }", true, 2},
        {"m18_local_grouped_pointer",
         "int main() { int x = 4; (int*) p = &x; return *p; }", true, 4},
        {"m18_local_grouped_reference",
         "int main() { int x = 4; (int&) r = x; r = 7; return x; }", true, 7},
        {"m18_local_grouped_for_init",
         "int main() { int s = 0; "
         "for ((int) i = 0; i < 3; i = i + 1) { s = s + i; } return s; }",
         true, 3},
        {"m18_local_grouped_function_value",
         "int add(int a, int b) { return a + b; } "
         "int main() { (int(int, int)) f = add; return f(2, 3); }",
         true, 5},

        {"positive_int64_min_magnitude_error", "int main() { "
                                               "long x = 9223372036854775808; return 0; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"parenthesized_long_min_error", "int main() { long x = -(9223372036854775808); "
                                         "return 0; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},

        {"runtime_int_min_division", "int main() { int x = -2147483648; return x / -1; }",
         true, 0, nullptr, "E_RUNTIME_OVERFLOW"},
        {"runtime_int_min_modulo", "int main() { int x = -2147483648; return x % -1; }",
         true, 0, nullptr, "E_RUNTIME_OVERFLOW"},
        {"runtime_int_min_divide_assign", "int main() { int x = -2147483648; "
                                          "x /= -1; return x; }",
         true, 0, nullptr, "E_RUNTIME_OVERFLOW"},
        {"runtime_long_min_division", "int main() { long x = -9223372036854775807 - 1; "
                                      "return (int)(x / -1); }",
         true, 0, nullptr, "E_RUNTIME_OVERFLOW"},
        {"runtime_long_min_modulo", "int main() { long x = -9223372036854775807 - 1; "
                                    "return (int)(x % -1); }",
         true, 0, nullptr, "E_RUNTIME_OVERFLOW"},
        {"short_min_division_ok", "int main() { short s = -32768; "
                                  "return (s / -1) == 32768 ? 1 : 0; }", true, 1},

        {"invalid_utf8_comment", "// \x80\nint main() { return 0; }", false, 0,
         "E_LEX_UTF8"},
        {"invalid_utf8_truncated", "// \xE4\xB8\nint main() { return 0; }", false, 0,
         "E_LEX_UTF8"},
        {"invalid_utf8_continuation", "// \xC3\x28\nint main() { return 0; }", false, 0,
         "E_LEX_UTF8"},
        {"valid_utf8_comment", "// \xE4\xB8\xAD\xE6\x96\x87\nint main() { return 0; }",
         true, 0},
        {"constant_div_zero", "int main() { int x = 1 / 0; return 0; }", false, 0,
         "E_SEMA_CONST_DIV_ZERO"},
        {"constant_mod_zero", "int main() { int x = 1 % 0; return 0; }", false, 0,
         "E_SEMA_CONST_DIV_ZERO"},
        {"constant_int_min_division", "int main() { int x = -2147483648 / -1; return 0; }",
         false, 0, "E_SEMA_CONST_OVERFLOW"},
        {"constant_long_min_division", "int main() { long x = -9223372036854775808 / -1; return 0; }",
         false, 0, "E_SEMA_CONST_OVERFLOW"},
        {"constant_division_ok", "int main() { int x = 4 / 2; return x; }", true, 2},

        // M0.1 semantic closure: const through member/index lvalues.
        {"const_member_assign",
         "struct S { int v; }\n"
         "int main() { const S s = {1}; s.v = 2; return 0; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"const_pointer_member_assign",
         "struct S { int v; }\n"
         "int main() { S a = {1}; const S* p = &a; p->v = 2; return 0; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"const_reference_member_assign",
         "struct S { int v; }\n"
         "int main() { S a = {1}; const S& r = a; r.v = 2; return 0; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"const_pointer_index_assign",
         "int main() { int x = 1; const int* p = &x; p[0] = 2; return 0; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"const_array_index_assign",
         "int main() { const int[2] a = {1, 2}; a[0] = 3; return 0; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"const_pointer_deref_assign",
         "int main() { int x = 1; const int* p = &x; *p = 2; return 0; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"const_nested_field_assign",
         "struct Inner { int v; }\n"
         "struct S { Inner in; }\n"
         "int main() { const S s = {{1}}; s.in.v = 2; return 0; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"const_nested_array_field_assign",
         "struct S { int[2] arr; }\n"
         "int main() { const S s = {{1, 2}}; s.arr[0] = 3; return 0; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"const_member_incdec",
         "struct S { int v; }\n"
         "int main() { const S s = {1}; s.v++; return 0; }",
         false, 0, "E_SEMA_INCDEC_CONST"},
        {"const_array_element_incdec",
         "int main() { const int[2] a = {1, 2}; a[0]++; return 0; }",
         false, 0, "E_SEMA_INCDEC_CONST"},
        {"const_member_reference_bind",
         "struct S { int v; }\n"
         "int main() { const S s = {1}; int& r = s.v; return 0; }",
         false, 0, "E_SEMA_REFERENCE_CONST"},
        {"const_array_reference_bind",
         "int main() { const int[2] a = {1, 2}; int& r = a[0]; return 0; }",
         false, 0, "E_SEMA_REFERENCE_CONST"},
        {"const_struct_reads",
         "struct S { int v; int[2] arr; }\n"
         "int main() { const S s = {7, {2, 3}}; const int[2] a = {4, 5}; "
         "return s.v + s.arr[1] + a[0]; }",
         true, 14},
        {"const_pointer_reads",
         "struct S { int v; }\n"
         "int main() { S a = {6}; const S* p = &a; return p->v; }",
         true, 6},
        {"const_reference_reads",
         "struct S { int v; }\n"
         "int main() { S a = {5}; const S& r = a; return r.v; }",
         true, 5},
        {"const_array_reads",
         "int main() { const int[2] a = {4, 5}; return a[1]; }",
         true, 5},
        {"int_pointer_deref_write_ok",
         "int main() { int x = 1; int* p = &x; *p = 2; p[0] = 3; return x; }",
         true, 3},
        {"const_reference_overload",
         "struct S { int v; }\n"
         "int pick(S& s) { return 1; }\n"
         "int pick(const S& s) { return 2; }\n"
         "int main() { S a = {0}; const S b = {0}; "
         "return pick(a) * 10 + pick(b); }",
         true, 12},

        // M0.1 checker closure: array return declarations and void* misuse.
        {"array_return_type_function_decl",
         "int[2] f() { int[2] a = {1, 2}; return a; }\n"
         "int main() { return 0; }",
         false, 0, "E_SEMA_FUNCTION_RETURN_ARRAY"},
        {"void_pointer_deref",
         "int main() { int x = 1; void* p = &x; *p; return 0; }",
         false, 0, "E_SEMA_DEREF_TYPE"},
        {"void_pointer_index",
         "int main() { int x = 1; void* p = &x; p[0]; return 0; }",
         false, 0, "E_SEMA_INDEX_BASE"},
        {"array_rvalue_reference_param",
         "int f(int[2]&& x) { return x[0]; }\n"
         "int main() { return 0; }",
         false, 0, "E_SEMA_PARAM_ARRAY"},
        {"array_rvalue_reference_return",
         "int[2]&& f() { int[2] a = {1, 2}; return a; }\n"
         "int main() { return 0; }",
         false, 0, "E_SEMA_FUNCTION_RETURN_ARRAY"},

        // M0.1: struct rvalue-reference targets.
        {"rvalue_struct_member_and_params",
         "struct S { int v; int[2] arr; }\n"
         "int take(S&& s) { return s.v + s.arr[0]; }\n"
         "S make() { S s = {3, {4, 5}}; return s; }\n"
         "int main() { return take(make()); }",
         true, 7},
        {"rvalue_struct_const_and_overload",
         "struct S { int v; }\n"
         "int pick(S&& s) { return 1; }\n"
         "int pick(const S&& s) { return 2; }\n"
         "S make() { S s = {3}; return s; }\n"
         "const S makec() { S s = {4}; return s; }\n"
         "int main() { return pick(make()) * 10 + pick(makec()); }",
         true, 12},
        {"rvalue_struct_return",
         "struct S { int v; }\n"
         "S make() { S s = {9}; return s; }\n"
         "S&& pass() { return make(); }\n"
         "int main() { return pass().v; }",
         true, 9},
        {"rvalue_struct_multiple_args",
         "struct S { int v; }\n"
         "int sum(S&& a, const S&& b) { return a.v + b.v; }\n"
         "S make() { S s = {3}; return s; }\n"
         "const S makec() { S s = {4}; return s; }\n"
         "int main() { return sum(make(), makec()); }",
         true, 7},
        {"rvalue_struct_function_values",
         "struct S { int v; }\n"
         "int take(S&& s) { return s.v; }\n"
         "int takec(const S&& s) { return s.v + 100; }\n"
         "S make() { S s = {6}; return s; }\n"
         "const S makec() { S s = {7}; return s; }\n"
         "int apply(int(S&&) f) { return f(make()); }\n"
         "int applyc(int(const S&&) f) { return f(makec()); }\n"
         "int main() { int(S&&) g = take; int(const S&&) gc = takec; "
         "int(S&&)* p = &take; "
         "return g(make()) + (*p)(make()) + apply(take) + "
         "gc(makec()) + applyc(takec); }",
         true, 232},
        {"rvalue_struct_function_value_return",
         "struct S { int v; }\n"
         "S make() { S s = {9}; return s; }\n"
         "const S makec() { S s = {8}; return s; }\n"
         "S&& pass() { return make(); }\n"
         "const S&& passc() { return makec(); }\n"
         "int main() { S&&() g = pass; const S&&() gc = passc; "
         "return g().v + gc().v; }",
         true, 17},

        // M0.1: value-returning call used as a member/index base.
        {"call_result_member_base",
         "struct S { int v; }\n"
         "S make() { S s = {4}; return s; }\n"
         "int main() { return make().v; }",
         true, 4},
        {"call_result_member_index_base",
         "struct S { int v; int[2] arr; }\n"
         "S make() { S s = {5, {6, 7}}; return s; }\n"
         "int main() { return make().v + make().arr[1]; }",
         true, 12},
        {"call_result_member_chain",
         "struct S { int[2] arr; }\n"
         "S make() { S s = {{6, 7}}; return s; }\n"
         "int main() { return make().arr[0] + make().arr[1]; }",
         true, 13},

        // Namespace-scoped globals used through unqualified names inside
        // their namespace must resolve to the same lvalue as qualified names.
        {"namespace_global_lvalue",
         "namespace A { int g = 1; int f() { int* p = &g; *p = 2; g = 3; return g; } }\n"
         "int main() { return A::f(); }",
         true, 3},
        {"namespace_global_aggregate",
         "namespace A { struct S { int v; } S s = {1}; int[2] g = {2, 3}; "
         "int f() { s.v = 4; g[1] = 5; return s.v + g[1]; } }\n"
         "int main() { return A::f(); }",
         true, 9},

        // A local or parameter shadows a same-named function. A non-function
        // local is not callable; a function-value local/parameter is called
        // indirectly instead of selecting the outer function.
        {"local_shadow_non_function_call",
         "int f(int x) { return x + 1; } int main() { int f = 5; return f(1); }",
         false, 0, "E_SEMA_CALL_TARGET"},
        {"local_function_shadow",
         "int outer(int x) { return x + 1; } int other(int x) { return x + 10; }\n"
         "int main() { int(int) outer = other; return outer(1); }",
         true, 11},
        {"parameter_function_shadow",
         "int outer(int x) { return x + 1; } "
         "int apply(int(int) outer) { return outer(1); } "
         "int other(int x) { return x + 10; }\n"
         "int main() { return apply(other); }",
         true, 11},

        // A user function named print in a namespace is not the host symbol.
        {"namespace_print_is_not_host",
         "namespace A { int print(int x) { return x + 100; } "
         "int f() { return print(1); } }\n"
         "int main() { return A::f(); }",
         true, 101},

        // Assignment is an expression and must evaluate the RHS and lvalue
        // address chain exactly once, including index/deref/pointer-member
        // targets and a reference-returning call.
        {"assignment_expression_lvalues",
         "int& at(int[3]& a) { return a[1]; } struct S { int v; }\n"
         "int main() { int[3] a = {1, 2, 3}; S s = {4}; S* p = &s; int* q = &s.v;\n"
         "int x = (a[0] = 7); int y = (p->v = 5); int z = (*q = 6);\n"
         "int w = (at(a) = 9);\n"
         "return x + y + z + w + a[0] + s.v + a[1]; }",
         true, 49},

        // Host function values in the interpreter (the lowering wrapper is
        // covered by rcif_lowering_tests). The printed values are 7 and 8;
        // both calls return 0.
        {"host_value_print",
         "int main() { int(int) f = print; int(int)* p = &print; "
         "return f(7) + (*p)(8); }",
         true, 0, nullptr, nullptr, true, "7\n8\n"},

        // M7: a whole-struct assignment writes every field, so a struct with a
        // const field is not assignable. Copying *from* it remains valid.
        {"m7_struct_assign_const_field",
         "struct S { const int v; }\n"
         "int main() { S a = {1}; S b = {2}; a = b; return a.v; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"m7_struct_assign_const_field_pointer",
         "struct S { const int v; }\n"
         "int main() { S a = {1}; S b = {2}; S* p = &a; *p = b; return a.v; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"m7_struct_assign_const_field_reference",
         "struct S { const int v; }\n"
         "int main() { S a = {1}; S b = {2}; S& r = a; r = b; return a.v; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"m7_struct_assign_const_field_ref_return",
         "struct S { const int v; }\n"
         "S& get(S& s) { return s; }\n"
         "int main() { S a = {1}; S b = {2}; get(a) = b; return a.v; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"m7_struct_assign_const_field_nested",
         "struct I { const int v; } struct O { I i; int w; }\n"
         "int main() { O a = {{1}, 2}; O b = {{3}, 4}; a = b; return a.w; }",
         false, 0, "E_SEMA_ASSIGN_CONST"},
        {"m7_struct_copy_const_field_ok",
         "struct S { const int v; }\n"
         "int main() { S a = {1}; S b = a; return b.v; }",
         true, 1},
        {"m7_struct_assign_pointer_to_const_field_ok",
         "struct S { const int* p; int v; }\n"
         "int main() { int x = 1; int y = 2; S a = {&x, 1}; S b = {&y, 2}; "
         "a = b; return *a.p; }",
         true, 2},

        // M8: zero-length and void-element arrays are rejected wherever the
        // array type is formed, while arrays of void pointers stay valid.
        {"m8_zero_length_array",
         "int main() { int[0] a = {}; return 0; }",
         false, 0, "E_SEMA_ARRAY_SIZE"},
        {"m8_zero_length_array_alias",
         "type A int[0]\nint main() { return 0; }",
         false, 0, "E_SEMA_ARRAY_SIZE"},
        {"m8_zero_length_array_pointer",
         "int main() { int[0]* p = nullptr; return 0; }",
         false, 0, "E_SEMA_ARRAY_SIZE"},
        {"m8_empty_array_inference",
         "int main() { int[] a = {}; return 0; }",
         false, 0, "E_SEMA_ARRAY_SIZE"},
        {"m8_void_array",
         "int main() { void[2] v; return 0; }",
         false, 0, "E_SEMA_ARRAY_ELEMENT"},
        {"m8_void_array_field",
         "struct S { void[2] v; }\nint main() { return 0; }",
         false, 0, "E_SEMA_ARRAY_ELEMENT"},
        {"m8_void_array_alias",
         "type V void[2]\nint main() { return 0; }",
         false, 0, "E_SEMA_ARRAY_ELEMENT"},
        {"m8_void_array_pointer",
         "int main() { void[2]* p = nullptr; return 0; }",
         false, 0, "E_SEMA_ARRAY_ELEMENT"},
        {"m8_void_pointer_array_ok",
         "int main() { void*[2] p = { nullptr, nullptr }; "
         "if (p[0] != nullptr) { return 1; } return 3; }",
         true, 3},

        // M14: pointer equality is limited to compatible object pointers,
        // nullptr, and the same function pointer type.
        {"m14_pointer_compare_unrelated",
         "int main() { int x = 1; char c = 1; int* p = &x; char* q = &c; "
         "return p == q ? 1 : 0; }",
         false, 0, "E_SEMA_COMPARE_TYPE"},
        {"m14_pointer_compare_function_object",
         "int add(int a, int b) { return a + b; }\n"
         "int main() { int x = 1; int* p = &x; int(int, int)* f = &add; "
         "return p == f ? 1 : 0; }",
         false, 0, "E_SEMA_COMPARE_TYPE"},
        {"m14_pointer_compare_function_mismatch",
         "int one(int a) { return a; } int two(int a, int b) { return a + b; }\n"
         "int main() { int(int)* p = &one; int(int, int)* q = &two; "
         "return p != q ? 1 : 0; }",
         false, 0, "E_SEMA_COMPARE_TYPE"},
        {"m14_pointer_compare_void_ok",
         "int main() { int x = 7; int* p = &x; const int* cp = p; void* raw = p;\n"
         "if (p != cp) { return 1; } if (p != raw) { return 2; }\n"
         "if (cp != raw) { return 3; } if (p == nullptr) { return 4; } return 9; }",
         true, 9},
        {"m14_pointer_compare_const_ok",
         "int main() { int x = 1; int* p = &x; const int* q = p; "
         "return p == q ? 1 : 0; }",
         true, 1},
        {"m14_pointer_compare_void_const_ok",
         "int main() { int x = 1; int* p = &x; const int* q = p; void* raw = p; "
         "if (q != raw) { return 0; } return 1; }",
         true, 1},
        {"m14_pointer_compare_same_function_ok",
         "int add(int a, int b) { return a + b; }\n"
         "int main() { int(int, int)* p = &add; int(int, int)* q = &add; "
         "return p == q ? 1 : 0; }",
         true, 1},

        // M15: pointer equality/inequality compares the denoted object
        // address, not the interpreter's storage form (cell address vs
        // array+index), so object-pointer casts and address formation must
        // not split equal addresses apart.
        {"m15_pointer_equality_array_cast",
         "int main() { int[3] a = {1,2,3}; int* p = (int*)&a; int* q = &a[0]; "
         "return p == q ? 1 : 0; }",
         true, 1},
        {"m15_pointer_equality_void_array_first_element",
         "int main() { int[3] a = {1,2,3}; void* p = (void*)&a; "
         "void* q = (void*)&a[0]; if (p != q) { return 1; } "
         "return p == q ? 2 : 0; }",
         true, 2},
        {"m15_pointer_equality_object_type_casts",
         "int main() { int[3] a = {1,2,3}; int* p = (int*)&a; "
         "char* c = (char*)p; long* l = (long*)c; void* v = (void*)l; "
         "if (v != (void*)&a[0]) { return 1; } if (v != (void*)&a) { return 2; } "
         "int* q = (int*)v; if (q != &a[0]) { return 3; } return 9; }",
         true, 9},
        {"m15_pointer_equality_pointer_to_array",
         "int main() { int[3] a = {1,2,3}; int[3]* p = &a; "
         "int[3]* q = (int[3]*)(void*)&a[0]; return p == q ? 1 : 0; }",
         true, 1},
        {"m15_pointer_equality_reference_element",
         "int main() { int[3] a = {1,2,3}; int& r = a[0]; int* q = &a[0]; "
         "return &r == q ? 1 : 0; }",
         true, 1},
        {"m15_pointer_equality_reference_second_element",
         "int main() { int[3] a = {1,2,3}; int& r = a[1]; int* q = &a[1]; "
         "return &r == q ? 1 : 0; }",
         true, 1},
        {"m15_pointer_equality_global_array",
         "int[3] ga = {1,2,3};\n"
         "int main() { int* p = (int*)&ga; return p == &ga[0] ? 1 : 0; }",
         true, 1},
        {"m15_pointer_equality_aggregate_first_subobject",
         "struct S { int x; int y; }\n"
         "struct T { int[3] a; int y; }\n"
         "int main() { S s = {1,2}; T t = {{3,4,5},6}; "
         "if ((void*)&s != (void*)&s.x) { return 1; } "
         "if ((void*)&s == (void*)&s.y) { return 2; } "
         "if ((void*)&t != (void*)&t.a[0]) { return 3; } "
         "if ((int*)&t != &t.a[0]) { return 4; } return 9; }",
         true, 9},
        {"m15_pointer_equality_struct_first_field_cast",
         "struct S { int x; int y; }\n"
         "int main() { S s = {1,2}; int* p = (int*)&s; int* q = &s.x; "
         "return p == q ? 1 : 0; }",
         true, 1},
        {"m15_pointer_equality_struct_array",
         "struct S { int x; int y; }\n"
         "int main() { S[3] a = {{1,2},{3,4},{5,6}}; S* p = (S*)&a; S* q = &a[0]; "
         "if (p != q) { return 1; } if ((void*)q != (void*)&a[0].x) { return 2; } "
         "if ((void*)&a[0] == (void*)&a[1]) { return 3; } return 9; }",
         true, 9},
        {"m15_pointer_inequality_distinct_elements",
         "int main() { int[3] a = {1,2,3}; int* p = (int*)&a; "
         "if (p == &a[1]) { return 1; } if (&a[0] == &a[1]) { return 2; } "
         "if ((void*)&a == (void*)&a[1]) { return 3; } return 9; }",
         true, 9},
        {"m15_pointer_equality_compatible_void_const",
         "int add(int a, int b) { return a + b; }\n"
         "int main() { int[3] a = {1,2,3}; int* p = (int*)&a; "
         "const int* cp = p; void* raw = p; "
         "if (p != cp) { return 1; } if (p != raw) { return 2; } "
         "if (cp != raw) { return 3; } if (p == nullptr) { return 4; } "
         "int* n = nullptr; if (n != nullptr || n == p) { return 5; } "
         "int(int, int)* f = &add; int(int, int)* g = &add; "
         "if (f != g) { return 6; } return 9; }",
         true, 9},

        // M5: enum comparisons are limited to the same enum type. Mixing an
        // enum with an integer or another enum requires an explicit cast.
        {"m5_enum_compare_integer",
         "enum Color { Red, Green }\n"
         "int main() { Color c = Color::Red; return c == 0 ? 1 : 2; }",
         false, 0, "E_SEMA_COMPARE_TYPE"},
        {"m5_enum_compare_other_enum",
         "enum A { X } enum B { Y }\n"
         "int main() { A a = A::X; B b = B::Y; return a != b ? 1 : 2; }",
         false, 0, "E_SEMA_COMPARE_TYPE"},
        {"m5_enum_relational_integer",
         "enum Color { Red, Green }\n"
         "int main() { Color c = Color::Red; return c < 1 ? 1 : 2; }",
         false, 0, "E_SEMA_RELATIONAL_TYPE"},
        {"m5_enum_relational_other_enum",
         "enum A { X } enum B { Y }\n"
         "int main() { A a = A::X; B b = B::Y; return a < b ? 1 : 2; }",
         false, 0, "E_SEMA_RELATIONAL_TYPE"},
        {"m5_enum_same_compare_ok",
         "enum E { A, B, C }\n"
         "int main() { E a = E::A; E c = E::C; "
         "if (a == c) { return 1; } if (!(a != c)) { return 2; } "
         "if (!(a < c)) { return 3; } if (!(a <= c)) { return 4; } "
         "if (c > a && c >= a) { return 9; } return 0; }",
         true, 9},
        {"m5_enum_cast_compare_ok",
         "enum Color { Red, Green }\n"
         "int main() { Color c = Color::Red; int n = c; "
         "if ((int)c == 0 && c == (Color)0 && n == 0) { return 7; } return 0; }",
         true, 7},

        // M6: enum values (including auto-incremented ones) must fit the
        // underlying int representation, and enum ++/-- or compound
        // assignment cannot bypass the explicit integer-to-enum conversion.
        {"m6_enum_value_too_large",
         "enum E { A = 2147483648 }\nint main() { return 0; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m6_enum_value_too_small",
         "enum E { A = -2147483649 }\nint main() { return 0; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m6_enum_auto_increment_overflow",
         "enum E { A = 2147483647, B }\nint main() { return 0; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m6_enum_auto_increment_int64_overflow",
         "enum E { A = 9223372036854775807, B }\nint main() { return 0; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m6_enum_value_range_boundary_ok",
         "enum E { A = -2147483648, B = 2147483646, C }\n"
         "int main() { return E::C == (E)2147483647 ? 3 : 0; }",
         true, 3},
        {"m6_enum_increment_requires_cast",
         "enum E { A, B }\n"
         "int main() { E e = E::A; e++; return (int)e; }",
         false, 0, "E_SEMA_INCDEC_TYPE"},
        {"m6_enum_prefix_increment_requires_cast",
         "enum E { A, B }\n"
         "int main() { E e = E::A; ++e; return (int)e; }",
         false, 0, "E_SEMA_INCDEC_TYPE"},
        {"m6_enum_compound_assign_requires_cast",
         "enum E { A, B }\n"
         "int main() { E e = E::A; e += E::B; return (int)e; }",
         false, 0, "E_SEMA_COMPOUND_TYPE"},
        {"m6_enum_compound_assign_integer",
         "enum E { A, B }\n"
         "int main() { E e = E::A; e += 1; return (int)e; }",
         false, 0, "E_SEMA_COMPOUND_TYPE"},
        {"m6_enum_explicit_update_ok",
         "enum E { A, B }\n"
         "int main() { E e = E::A; e = (E)((int)e + 1); "
         "if (e == E::B) { return 5; } return 0; }",
         true, 5},

        // M13: switch case constants are converted in the switch's contextual
        // type after explicit casts; duplicates are detected on converted
        // values and labels that do not fit that type are rejected.
        {"m13_switch_case_cast_truncation",
         "int main() { int x = 44; switch (x) { "
         "case (char)300: return 7; default: return 0; } }",
         true, 7},
        {"m13_switch_case_cast_expression",
         "int main() { int x = 45; switch (x) { "
         "case (char)300 + 1: return 6; default: return 0; } }",
         true, 6},
        {"m13_switch_case_cast_duplicate",
         "int main() { int x = 44; switch (x) { "
         "case (char)300: return 1; case 44: return 2; default: return 3; } }",
         false, 0, "E_SEMA_CASE_DUPLICATE"},
        {"m13_switch_case_range_invalid",
         "int main() { char c = 1; switch (c) { "
         "case 300: return 1; default: return 0; } }",
         false, 0, "E_SEMA_CASE_TYPE"},
        {"m13_switch_case_char_literal_ok",
         "int main() { char c = 100; switch (c) { "
         "case 100: return 9; default: return 0; } }",
         true, 9},
        {"m13_switch_case_enum_same_ok",
         "enum E { A, B }\n"
         "int main() { E e = E::B; switch (e) { "
         "case E::A: return 1; case E::B: return 2; default: return 3; } }",
         true, 2},
        {"m13_switch_case_enum_cast_duplicate",
         "enum E { A, B }\n"
         "int main() { E e = E::A; switch (e) { "
         "case E::A: return 1; case (E)0: return 2; default: return 3; } }",
         false, 0, "E_SEMA_CASE_DUPLICATE"},
        {"m13_switch_case_enum_integer_invalid",
         "enum E { A, B }\n"
         "int main() { E e = E::A; switch (e) { "
         "case 0: return 1; default: return 0; } }",
         false, 0, "E_SEMA_CASE_TYPE"},
        {"m13_switch_case_enum_cast_ok",
         "enum E { A, B }\n"
         "int main() { E e = E::B; switch (e) { "
         "case (E)1: return 8; default: return 0; } }",
         true, 8},
        {"m13_switch_case_other_enum_invalid",
         "enum E { A, B } enum F { X }\n"
         "int main() { E e = E::A; switch (e) { "
         "case F::X: return 1; default: return 0; } }",
         false, 0, "E_SEMA_CASE_TYPE"},
        {"m13_switch_case_fallthrough_default_ok",
         "int main() { int x = 1; int r = 0; switch (x) { "
         "case 1: r += 1; case 2: r += 2; break; default: r = 100; } return r; }",
         true, 3},

        // M17: only auto[] infer its bound. An explicit auto[N] is rejected,
        // including when the initializer count would have matched or differed.
        {"m17_auto_array_explicit_bound",
         "int main() { auto[3] a = {1, 2, 3}; return a[1]; }",
         false, 0, "E_SEMA_AUTO_DEDUCTION"},
        {"m17_auto_array_explicit_bound_mismatch",
         "int main() { auto[2] a = {1, 2, 3}; return a[1]; }",
         false, 0, "E_SEMA_AUTO_DEDUCTION"},
        {"m17_auto_array_explicit_bound_no_init",
         "int main() { auto[2] a; return 0; }",
         false, 0, "E_SEMA_AUTO_DEDUCTION"},
        {"m17_auto_array_explicit_bound_zero",
         "int main() { auto[0] a = {}; return 0; }",
         false, 0, "E_SEMA_AUTO_DEDUCTION"},
        {"m17_auto_array_inference_ok",
         "int main() { auto[] a = {2, 4, 6}; return a[0] + a[2]; }",
         true, 8},

        // M4: forward-declared struct/enum/type names may be pointer targets or
        // reference targets. Resolving a reference target must not require the
        // target layout; only by-value/array use does.
        {"m4_incomplete_pointer_targets_ok",
         "struct S; enum E; type T;\n"
         "S* get_s(S* p);\n"
         "E* get_e(E* e);\n"
         "T* get_t(T* t);\n"
         "struct Holder { S* s; E* e; T* t; }\n"
         "int main() { S* s = nullptr; E* e = nullptr; T* t = nullptr; return 0; }",
         true, 0},
        {"m4_incomplete_pointer_globals_ok",
         "struct S; enum E; type T;\n"
         "S* gs; E* ge; T* gt;\n"
         "int main() { return 0; }",
         true, 0},
        {"m4_incomplete_reference_targets_ok",
         "struct S; enum E; type T;\n"
         "void put_s(S& r); S& get_s(S& r);\n"
         "void put_e(E& r); E& get_e(E& r);\n"
         "void put_t(T& r); T& get_t(T& r);\n"
         "int main() { return 0; }",
         true, 0},
        {"m4_incomplete_ref_forward_completion_ok",
         "struct S;\n"
         "void touch(S& r);\n"
         "S* get(S& r);\n"
         "struct S { int v; }\n"
         "void touch(S& r) { r.v = r.v + 1; }\n"
         "S* get(S& r) { return &r; }\n"
         "int main() { S s = {4}; touch(s); S* p = get(s); return p->v; }",
         true, 5},
        {"m4_incomplete_pointer_array_ok",
         "struct S;\n"
         "S*[2] g;\n"
         "int main() { S*[2] local = { nullptr, nullptr }; return 0; }",
         true, 0},
        {"m4_incomplete_alias_pointer_ok",
         "struct S;\n"
         "type P S*\n"
         "type A S*[2]\n"
         "int main() { return (int)(sizeof(P) + sizeof(A)); }",
         true, 24},
        {"m4_incomplete_pointer_locals_ok",
         "struct S; enum E; type T; S* g; E* ge; T* gt;\n"
         "S* id(S* p) { return p; }\n"
         "int main() { S* p = nullptr; S* q; q = id(p); g = q; "
         "return g == nullptr ? 3 : 4; }",
         true, 3},
        {"m4_incomplete_reference_definitions_ok",
         "struct S;\n"
         "void touch(S& r) { }\n"
         "S& get(S& r) { return r; }\n"
         "int main() { return 0; }",
         true, 0},

        // M4: an array element must be complete, including when the array is
        // only used as a pointer target (S[2]*), and a type Base must be
        // complete when it names the incomplete type itself.
        {"m4_incomplete_array_global",
         "struct S; S[2] a; int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_array_local",
         "struct S; int main() { S[2] a; return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_array_field",
         "struct S; struct H { S[2] a; } int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_array_pointer",
         "struct S; S[2]* p; int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_array_alias",
         "struct S; type A S[2] int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_array_alias_pointer",
         "struct S; type A S[2]* int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_nominal_array",
         "type T; T[2] a; int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_enum_array",
         "enum E; E[2] a; int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},

        // M4: by-value objects need the layout, whether global, local, field,
        // parameter, or return value.
        {"m4_incomplete_by_value_global",
         "struct S; S g; int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_by_value_local",
         "struct S; int main() { S s; return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_by_value_field",
         "struct S; struct H { S s; } int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_by_value_param",
         "struct S; void f(S s); int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_by_value_return",
         "struct S; S f(); int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_enum_by_value",
         "enum E; E e; int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_nominal_by_value",
         "type T; T t; int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_alias_base",
         "struct S; type A S int main() { return 0; }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        {"m4_incomplete_sizeof",
         "struct S; int main() { return (int)sizeof(S); }",
         false, 0, "E_SEMA_INCOMPLETE_TYPE"},
        // M9: a unique float target rejects literal overflow and nonzero
        // underflow to zero, including through an explicit cast target.
        // Subnormal results remain valid and a no-target literal is double.
        {"m9_float_literal_overflow",
         "int main() { float f = 1e100; return (int)f; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"m9_float_literal_negative_overflow",
         "int main() { float f = -1e100; return (int)f; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"m9_float_literal_underflow",
         "int main() { float f = 1e-100; return (int)f; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"m9_float_literal_cast_overflow",
         "int main() { float f = (float)1e100; return (int)f; }",
         false, 0, "E_SEMA_CAST"},
        {"m9_float_literal_cast_underflow",
         "int main() { float f = (float)1e-100; return (int)f; }",
         false, 0, "E_SEMA_CAST"},
        {"m9_double_subnormal",
         "int main() { double d = 1e-320; auto x = 1e-320; "
         "return d > 0.0 && x > 0.0 && sizeof(d) == 8 && sizeof(x) == 8 ? 1 : 0; }",
         true, 1},
        {"m9_float_subnormal",
         "int main() { float f = 1e-40; return f > 0.0 ? 1 : 0; }",
         true, 1},
        {"m9_double_underflow_zero",
         "int main() { double d = 1e-400; return (int)d; }",
         false, 0, "E_LEX_BAD_NUMBER"},

        // M10: float-to-integer casts check the target integer type's own
        // range (signed, unsigned, unsigned long), rejecting NaN at runtime;
        // known constants are diagnosed at compile time. In-range values keep
        // truncating toward zero.
        {"m10_float_to_int_runtime_char",
         "int main() { double d = 300.9; char c = (char)d; return (int)c; }",
         true, 0, nullptr, "E_RUNTIME_FLOAT_TO_INT"},
        {"m10_float_to_int_runtime_int",
         "int main() { double d = 2147483648.0; int i = (int)d; return i; }",
         true, 0, nullptr, "E_RUNTIME_FLOAT_TO_INT"},
        {"m10_float_to_int_runtime_negative_unsigned",
         "int main() { double d = -1.5; unsigned int u = (unsigned int)d; "
         "return (int)u; }",
         true, 0, nullptr, "E_RUNTIME_FLOAT_TO_INT"},
        {"m10_float_to_int_runtime_unsigned_long",
         "int main() { double d = 18446744073709551616.0; "
         "unsigned long u = (unsigned long)d; return (int)u; }",
         true, 0, nullptr, "E_RUNTIME_FLOAT_TO_INT"},
        {"m10_float_to_int_runtime_nan",
         "int main() { double z = 0.0; double n = z / z; int i = (int)n; return i; }",
         true, 0, nullptr, "E_RUNTIME_FLOAT_TO_INT"},
        {"m10_float_to_int_constant_range",
         "int main() { int x = (int)1e100; return x; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m10_float_to_int_constant_char",
         "int main() { char c = (char)300.0; return (int)c; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m10_float_to_int_constant_unsigned_negative",
         "int main() { unsigned int u = (unsigned int)(-1.0); return (int)u; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m10_float_to_int_constant_unsigned_long_high",
         "int main() { unsigned long u = (unsigned long)18446744073709551616.0; "
         "return (int)u; }",
         false, 0, "E_SEMA_INTEGER_RANGE"},
        {"m10_float_to_int_constant_unsigned_long_ok",
         "int main() { unsigned long u = (unsigned long)9223372036854775808.0; "
         "return (u >> 63) == 1 ? 1 : 0; }",
         true, 1},
        {"m10_float_to_int_in_range_truncation",
         "int main() { double d = 2.9; int i = (int)d; double h = -2.9; "
         "long l = (long)h; return i == 2 && l == -2 ? 1 : 0; }",
         true, 1},
        {"m10_float_to_int_long_min_ok",
         "int main() { double d = -9223372036854775808.0; long l = (long)d; "
         "return l == -9223372036854775807 - 1 ? 1 : 0; }",
         true, 1},
        {"m10_float_to_int_unsigned_long_2p63_ok",
         "int main() { double d = 9223372036854775808.0; "
         "unsigned long u = (unsigned long)d; return (u >> 63) == 1 ? 1 : 0; }",
         true, 1},

        // M11: unsigned long to float/double uses the unsigned value, including
        // rounding at 2^64, instead of the signed bit pattern.
        {"m11_unsigned_long_to_double",
         "int main() { unsigned long u = 9223372036854775808; "
         "double d = (double)u; return d == 9223372036854775808.0 ? 1 : 0; }",
         true, 1},
        {"m11_unsigned_long_to_float",
         "int main() { unsigned long u = 9223372036854775808; "
         "float f = (float)u; return f > 0.0 ? 1 : 0; }",
         true, 1},
        {"m11_unsigned_long_rounding",
         "int main() { unsigned long u = 9223372036854775808; "
         "u = u + 9223372036854775807; double d = (double)u; "
         "float f = (float)u; "
         "return d == 18446744073709551616.0 && f == 18446744073709551616.0 ? 1 : 0; }",
         true, 1},
        {"m11_signed_long_to_double",
         "int main() { long l = -1234567890123; double d = (double)l; "
         "return d < -1234567890000.0 ? 1 : 0; }",
         true, 1},

        // M12: a compound assignment is checked like `a = a op b`. Narrowing
        // results are rejected; widening/same-width results stay valid and the
        // target lvalue is evaluated once.
        {"m12_compound_narrow_char",
         "int main() { char c = 1; c += 2; return (int)c; }",
         false, 0, "E_SEMA_COMPOUND_TYPE"},
        {"m12_compound_narrow_int",
         "int main() { int i = 1; long l = 2; i += l; return i; }",
         false, 0, "E_SEMA_COMPOUND_TYPE"},
        {"m12_compound_narrow_unsigned_int",
         "int main() { int i = 1; unsigned int u = 2; i += u; return i; }",
         false, 0, "E_SEMA_COMPOUND_TYPE"},
        {"m12_compound_narrow_float",
         "int main() { float f = 1.0; f += 0.5; return (int)f; }",
         false, 0, "E_SEMA_COMPOUND_TYPE"},
        {"m12_compound_widening_unsigned",
         "int main() { unsigned long ul = 9223372036854775808; long step = 1; "
         "ul += step; return (ul >> 63) == 1 ? 1 : 0; }",
         true, 1},
        {"m12_compound_unsigned_rhs",
         "int main() { unsigned int u = 5; u += -1; return (int)u; }",
         true, 4},
        {"m12_compound_common_type",
         "int main() { int i = 3; i += 2; long l = 4; l += i; "
         "double d = 1.5; d += 2; unsigned int u = 5; u += 2; "
         "return i + (int)l + (int)d + (int)u + 3; }",
         true, 27},
        {"m12_compound_eval_once",
         "int calls = 0; int value() { calls = calls + 1; return 2; } "
         "int main() { int x = 1; x += value(); "
         "return calls * 10 + x; }",
         true, 13},
    };

    for (const TestCase& test : cases) {
        run_case(test);
    }
    run_host_signature_checks();

    std::cout << "M0 tests: " << passed << " passed, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}
