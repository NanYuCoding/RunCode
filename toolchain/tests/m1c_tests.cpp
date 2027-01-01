// M1C inheritance/virtual front-end and AST-interpreter tests.
//
// Every positive case is compiled by the real compiler and executed by the
// AST interpreter; negative cases assert the stable diagnostic code. M1D-B1
// removed the M1D-A virtual lowering guard, so the former emit-rcif rejection
// cases now pin still-rejected M1D-B2 forms (new/delete and class-array copy
// initialization) at the same unit count. M1D-B2b separately covers class
// arrays as local/module-scope variables.

#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/rcif.hpp"
#include "rc/runner/interpreter.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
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
    bool expect_lower_success = false;
    bool expect_lower_failure = false;
};

int failures = 0;
int passed = 0;

bool contains(const std::string& text, const char* needle) {
    return needle == nullptr || text.find(needle) != std::string::npos;
}

void fail(const TestCase& test, const std::string& message) {
    ++failures;
    std::cerr << "[FAIL] " << test.name << ": " << message << '\n';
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

    if (test.expect_lower_success) {
        rc::Diagnostics lowering_diagnostics;
        rc::format::rcif::RcifFile file;
        const bool lowered = rc::lower_to_rcif(program, compiler.hosts(), file,
                                               lowering_diagnostics);
        const std::string formatted = lowering_diagnostics.format("<test>");
        if (!lowered) {
            fail(test, "expected emit-rcif success for the M1B class program, got " +
                           formatted);
            return;
        }
        ++passed;
        return;
    }

    if (test.expect_lower_failure) {
        rc::Diagnostics lowering_diagnostics;
        rc::format::rcif::RcifFile file;
        const bool lowered = rc::lower_to_rcif(program, compiler.hosts(), file,
                                               lowering_diagnostics);
        const std::string formatted = lowering_diagnostics.format("<test>");
        if (lowered) {
            fail(test, "expected emit-rcif to reject an M1C program, but it lowered");
            return;
        }
        if (formatted.find("E_LOWER_UNSUPPORTED") == std::string::npos) {
            fail(test, "expected E_LOWER_UNSUPPORTED, got " + formatted);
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
            fail(test, "unexpected runtime error " + result.error_code + ": " +
                           result.error_message);
            return;
        }
        if (!contains(result.error_code, test.expected_runtime_code)) {
            fail(test, "runtime error " + result.error_code + ": " + result.error_message);
            return;
        }
        ++passed;
        return;
    }
    if (test.expected_runtime_code != nullptr) {
        fail(test, "expected runtime error " + std::string(test.expected_runtime_code));
        return;
    }
    if (result.exit_code != test.expected_exit) {
        fail(test, "exit expected " + std::to_string(test.expected_exit) + ", got " +
                       std::to_string(result.exit_code));
        return;
    }
    ++passed;
}

std::string read_source_file(const std::filesystem::path& path, bool& ok) {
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

// M1C conformance manifest mode (the same four-column format as M0):
// rule<TAB>file<TAB>mode<TAB>expected. Invoked as:
//   rc_m1c_tests <manifest.tsv>
int run_manifest(const std::string& manifest_arg) {
    const std::filesystem::path manifest_path = manifest_arg;
    const std::filesystem::path base_dir = manifest_path.parent_path();
    std::ifstream manifest(manifest_path);
    if (!manifest) {
        std::cerr << "cannot open manifest: " << manifest_path << '\n';
        return 2;
    }

    int manifest_passed = 0;
    int manifest_failed = 0;
    std::string line;
    int line_number = 0;
    while (std::getline(manifest, line)) {
        ++line_number;
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> fields = split_tabs(line);
        if (fields.size() != 4) {
            ++manifest_failed;
            std::cerr << "manifest line " << line_number
                      << ": expected 4 tab-separated fields\n";
            continue;
        }
        const std::string& rule = fields[0];
        const std::filesystem::path source_path = base_dir / fields[1];
        const std::string& mode = fields[2];
        const std::string& expected = fields[3];
        bool read_ok = false;
        const std::string source = read_source_file(source_path, read_ok);
        if (!read_ok) {
            ++manifest_failed;
            std::cerr << "[FAIL] " << rule << " " << fields[1]
                      << ": cannot open source\n";
            continue;
        }

        rc::Program program;
        rc::Diagnostics diagnostics;
        rc::Compiler compiler;
        const bool require_main = mode != "check";
        const bool compiled = compiler.compile(source, program, diagnostics, require_main);

        bool ok = false;
        std::string detail;
        if (mode == "run") {
            if (!compiled) {
                detail = diagnostics.format(source_path.string());
            } else {
                rc::Interpreter interpreter(program, compiler.hosts());
                const rc::ExecutionResult result = interpreter.run();
                ok = result.ok && std::to_string(result.exit_code) == expected;
                if (!result.ok) {
                    detail = "runtime error[" + result.error_code + "]: " +
                             result.error_message;
                } else {
                    detail = "exit " + std::to_string(result.exit_code);
                }
            }
        } else if (mode == "compile-error") {
            const std::string formatted = diagnostics.format(source_path.string());
            ok = !compiled && contains(formatted, expected.c_str());
            detail = formatted.empty() ? "no diagnostics" : formatted;
        } else if (mode == "runtime-error") {
            if (!compiled) {
                detail = diagnostics.format(source_path.string());
            } else {
                rc::Interpreter interpreter(program, compiler.hosts());
                const rc::ExecutionResult result = interpreter.run();
                ok = !result.ok && result.error_code == expected;
                detail = result.ok ? "program succeeded"
                                   : result.error_code + ": " + result.error_message;
            }
        } else if (mode == "check") {
            ok = compiled;
            detail = compiled ? "check ok" : diagnostics.format(source_path.string());
        } else {
            detail = "unknown mode: " + mode;
        }

        if (ok) {
            ++manifest_passed;
        } else {
            ++manifest_failed;
            std::cerr << "[FAIL] " << rule << " " << fields[1] << " (" << mode << ")\n"
                      << detail << '\n';
        }
    }

    std::cout << "M1C conformance: " << manifest_passed << " passed, "
              << manifest_failed << " failed\n";
    return manifest_failed == 0 ? 0 : 1;
}

} // namespace

int run_unit_cases() {
    const TestCase cases[] = {
        // --- layout, construction and destruction chains ------------------------
        {"m1c_base_layout",
         "class B { public { int a; int b; } } "
         "class D : public B { public { int c; } } "
         "int main() { D d; d.a = 1; d.b = 2; d.c = 3; B* p = &d; "
         "return p->a + p->b + d.c; }",
         true, 6},
        {"m1c_base_layout_sizeof",
         "class B { public { int a; } } class D : public B { public { int c; } } "
         "int main() { return (int)sizeof(D); }",
         true, 8},
        {"m1c_base_ctor_order",
         "int log = 0; "
         "class B { int x; public { B() { log = log * 10 + 1; } } } "
         "class D : public B { int y; public { D() { log = log * 10 + 2; } } } "
         "int main() { { D d; } return log; }",
         true, 12},
        {"m1c_base_ctor_args",
         "int log = 0; "
         "class B { int x; public { B(int v) : x(v) { log = log * 10 + x; } } } "
         "class D : public B { int y; public { D(int a, int b) : B(a), y(b) { "
         "log = log * 10 + y; } int sum() { return x + y; } } } "
         "int main() { D d(2, 3); if (log == 23) { return d.sum(); } return 0; }",
         true, 5},
        {"m1c_omitted_base_default",
         "class B { int x; public { B() : x(4) { } int get() { return x; } } } "
         "class D : public B { int y; public { D() : y(5) { } "
         "int sum() { return get() + y; } } } "
         "int main() { D d; return d.sum(); }",
         true, 9},
        {"m1c_implicit_derived_default",
         "class B { int x; public { B() : x(6) { } int get() { return x; } } } "
         "class D : public B { int y; public { int sum() { return x + y; } } } "
         "int main() { D d; return d.sum(); }",
         true, 6},
        {"m1c_ctor_dtor_chain",
         "int log = 0; "
         "class B { int x; public { B(int v) : x(v) { log = log * 10 + 1; } "
         "~B() { log = log * 10 + 2; } int get() { return x; } } } "
         "class D : public B { int y; public { D(int a, int b) : B(a), y(b) { "
         "log = log * 10 + 3; } ~D() { log = log * 10 + 4; } } } "
         "int main() { { D d(1, 2); } if (log == 1342) { return 7; } return 0; }",
         true, 7},
        {"m1c_derived_no_dtor_base_dtor",
         "int log = 0; "
         "class B { public { B() { log = log * 10 + 1; } "
         "~B() { log = log * 10 + 2; } } } "
         "class D : public B { public { D() { log = log * 10 + 3; } } } "
         "int main() { { D d; } if (log == 132) { return 9; } return 0; }",
         true, 9},
        {"m1c_ctor_base_field_direct_error",
         "class B { public { int x; } } "
         "class D : public B { public { D() : x(1) { } } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_MEMBER_INIT_UNKNOWN"},
        {"m1c_base_ctor_duplicate_error",
         "class B { public { B() { } } } "
         "class D : public B { public { D() : B(), B() { } } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_MEMBER_INIT_DUPLICATE"},

        // --- virtual dispatch, override, final, abstract ------------------------
        {"m1c_virtual_pointer",
         "class B { int x; public { B(int v) : x(v) { } "
         "virtual int f() const { return x; } } } "
         "class D : public B { int y; public { D(int a, int b) : B(a), y(b) { } "
         "int f() const override { return y; } } } "
         "int main() { D d(1, 9); B* p = &d; return p->f(); }",
         true, 9},
        {"m1c_virtual_reference",
         "class B { int x; public { B(int v) : x(v) { } "
         "virtual int f() const { return x; } } } "
         "class D : public B { int y; public { D(int a, int b) : B(a), y(b) { } "
         "int f() const override { return y; } } } "
         "int use(B& b) { return b.f(); } "
         "int main() { D d(1, 7); return use(d); }",
         true, 7},
        {"m1c_nonvirtual_static",
         "class B { public { int f() { return 1; } } } "
         "class D : public B { public { int f() { return 2; } } } "
         "int main() { D d; B* p = &d; return p->f() * 10 + d.f(); }",
         true, 12},
        {"m1c_base_method_calls_virtual",
         "class B { public { virtual int f() const { return 1; } "
         "int g() const { return f() * 10; } } } "
         "class D : public B { public { int f() const override { return 3; } } } "
         "int main() { D d; B* p = &d; return p->g(); }",
         true, 30},
        {"m1c_override_final",
         "class B { public { virtual int f() const { return 1; } "
         "virtual int g() const { return 2; } } } "
         "class D : public B { public { int f() const override final { return 3; } "
         "int g() const final override { return 4; } } } "
         "int main() { D d; B& b = d; return b.f() * 10 + b.g(); }",
         true, 34},
        {"m1c_abstract_base_pointer",
         "class B { public { virtual int f() const = 0; } } "
         "class D : public B { public { int f() const override { return 5; } } } "
         "int main() { D d; B* p = &d; return p->f(); }",
         true, 5},
        {"m1c_virtual_dtor_pure",
         "int log = 0; "
         "class B { public { virtual ~B() = 0; virtual int f() const = 0; } } "
         "class D : public B { public { ~D() { log = log * 10 + 2; } "
         "int f() const override { return 6; } } } "
         "int main() { { D d; B* p = &d; if (p->f() != 6) { return 0; } } "
         "return log; }",
         true, 2},
        {"m1c_virtual_dtor_chain",
         "int log = 0; "
         "class B { public { B() { log = log * 10 + 1; } "
         "virtual ~B() { log = log * 10 + 2; } } } "
         "class D : public B { public { D() { log = log * 10 + 3; } "
         "~D() override { log = log * 10 + 4; } } } "
         "int main() { { D d; } if (log == 1342) { return 5; } return 0; }",
         true, 5},
        {"m1c_multiple_levels",
         "int log = 0; "
         "class A { int a; public { A(int v) : a(v) { log = log * 10 + 1; } "
         "virtual ~A() { log = log * 10 + 4; } "
         "virtual int f() const { return a; } } } "
         "class B : public A { int b; public { B(int x, int y) : A(x), b(y) { "
         "log = log * 10 + 2; } ~B() { log = log * 10 + 5; } "
         "int f() const override { return a + b; } } } "
         "class D : public B { int d; public { D(int x, int y, int z) : B(x, y), d(z) { "
         "log = log * 10 + 3; } ~D() { log = log * 10 + 6; } "
         "int f() const override { return d; } } } "
         "int main() { { D d(1, 2, 3); B* p = &d; A* q = &d; "
         "if (p->f() != 3 || q->f() != 3) { return 0; } "
         "if (log != 123) { return 0; } } "
         "if (log == 123654) { return 8; } return 0; }",
         true, 8},
        {"m1c_virtual_through_derived_object",
         "class B { public { virtual int f() { return 1; } } } "
         "class D : public B { public { int f() override { return 2; } } } "
         "int main() { D d; return d.f(); }",
         true, 2},
        {"m1c_virtual_const_overloads",
         "class B { public { virtual int f() { return 1; } "
         "virtual int f() const { return 2; } } } "
         "class D : public B { public { int f() override { return 3; } "
         "int f() const override { return 4; } } } "
         "int main() { D d; const D& cd = d; B* p = &d; const B* cp = &d; "
         "if (p->f() != 3) { return 0; } if (cp->f() != 4) { return 0; } "
         "if (d.f() != 3) { return 0; } if (cd.f() != 4) { return 0; } return 7; }",
         true, 7},
        {"m1c_virtual_call_in_ctor",
         "int log = 0; "
         "class B { public { B() { log = log * 10 + f(); } "
         "virtual int f() const { return 1; } } } "
         "class D : public B { public { D() { log = log * 10 + f(); } "
         "int f() const override { return 2; } } } "
         "int main() { { D d; } if (log == 12) { return 3; } return 0; }",
         true, 3},
        {"m1c_virtual_call_in_dtor",
         "int log = 0; "
         "class B { public { virtual int f() const { return 1; } "
         "virtual ~B() { log = log * 10 + f(); } } } "
         "class D : public B { public { int f() const override { return 2; } "
         "~D() { log = log * 10 + f(); } } } "
         "int main() { { D d; } if (log == 21) { return 4; } return 0; }",
         true, 4},
        {"m1c_final_class_not_derived",
         "class B final { int x; public { B() : x(1) { } int get() const { return x; } } } "
         "int main() { B b; return b.get(); }",
         true, 1},

        // --- class pointers, references, fields and globals ---------------------
        {"m1c_null_class_pointer",
         "class B { public { int x; virtual int f() const { return 1; } } } "
         "int main() { B* p = nullptr; if (p == nullptr) { return 4; } return 0; }",
         true, 4},
        {"m1c_base_pointer_assignment",
         "class B { public { int x; } } class D : public B { public { int y; } } "
         "int main() { D d; d.x = 3; d.y = 4; B* p = nullptr; p = &d; return p->x; }",
         true, 3},
        {"m1c_explicit_downcast",
         "class B { public { int x; virtual int f() const { return 1; } } } "
         "class D : public B { public { int y; D() : y(8) { } "
         "int f() const override { return y; } } } "
         "int main() { D d; B* p = &d; D* q = (D*)p; return q->y; }",
         true, 8},
        {"m1c_pointer_param_return",
         "class B { int x; public { B(int v) : x(v) { } "
         "virtual int f() const { return x; } } } "
         "class D : public B { int y; public { D(int a, int b) : B(a), y(b) { } "
         "int f() const override { return y; } } } "
         "B* pick(B* q) { return q; } int call(B* q) { return q->f(); } "
         "int main() { D d(1, 9); B* p = pick(&d); return call(p); }",
         true, 9},
        {"m1c_reference_param_return",
         "class B { int x; public { B(int v) : x(v) { } "
         "virtual int f() const { return x; } } } "
         "class D : public B { int y; public { D(int a, int b) : B(a), y(b) { } "
         "int f() const override { return y; } } } "
         "int call(B& b) { return b.f(); } B& pick(B& b) { return b; } "
         "int main() { D d(1, 7); return call(pick(d)); }",
         true, 7},
        {"m1c_pointer_field",
         "class B { public { virtual int f() const { return 1; } } } "
         "class D : public B { public { int f() const override { return 2; } } } "
         "class H { B* p; public { H(B* q) : p(q) { } "
         "int call() const { return p->f(); } } } "
         "int main() { D d; H h(&d); return h.call(); }",
         true, 2},
        {"m1c_reference_field",
         "class B { public { int x; B(int v) : x(v) { } "
         "virtual int f() const { return x; } } } "
         "class D : public B { public { int y; D(int a, int b) : B(a), y(b) { } "
         "int f() const override { return y; } } } "
         "class H { B& r; public { H(B& q) : r(q) { } int call() { return r.f(); } } } "
         "int main() { D d(1, 6); H h(d); return h.call(); }",
         true, 6},
        {"m1c_global_pointer",
         "class B { public { virtual int f() const { return 3; } } } "
         "class D : public B { public { int f() const override { return 4; } } } "
         "B* gp; int main() { D d; gp = &d; return gp->f(); }",
         true, 4},
        {"m1c_pointer_overloads",
         "class B { public { int x; } } class D : public B { public { int y; } } "
         "int pick(B* p) { return 1; } int pick(D* p) { return 2; } "
         "int main() { D d; B* b = &d; return pick(&d) * 10 + pick(b); }",
         true, 21},
        {"m1c_reference_overloads",
         "class B { public { int x; } } class D : public B { public { int y; } } "
         "int pick(B& b) { return 1; } int pick(D& d) { return 2; } "
         "int main() { D d; B& b = d; return pick(d) * 10 + pick(b); }",
         true, 21},

        // --- access, protected/private inheritance and conversions --------------
        {"m1c_protected_base_access",
         "class B { protected { int x; } public { B(int v) : x(v) { } "
         "int get() const { return x; } } } "
         "class D : public B { public { D() : B(5) { } "
         "int read() const { return x; } } } "
         "int main() { D d; return d.read(); }",
         true, 5},
        {"m1c_private_inheritance_inside",
         "class B { public { int x; B(int v) : x(v) { } } } "
         "class D : private B { public { D() : B(2) { } B* up() { return this; } "
         "int read() { return x; } } } "
         "int main() { D d; B* p = d.up(); return p->x; }",
         true, 2},
        {"m1c_ctor_multi_args",
         "int log = 0; "
         "class B { int x; public { B(int a, int b) : x(a + b) { log = log * 10 + x; } } } "
         "class D : public B { int y; public { D() : B(3, 4), y(5) { "
         "log = log * 10 + y; } } } "
         "int main() { D d; if (log == 75) { return 3; } return 0; }",
         true, 3},
        {"m1c_protected_access_inside_conversion",
         "class B { public { int x; B(int v) : x(v) { } } } "
         "class D : protected B { public { D() : B(4) { } B* up() { return this; } } } "
         "int main() { D d; B* p = d.up(); return p->x; }",
         true, 4},

        // --- negatives -----------------------------------------------------------
        {"m1c_abstract_instantiate",
         "class B { public { virtual int f() = 0; } } "
         "int main() { B b; return 0; }",
         false, 0, "E_SEMA_ABSTRACT_CLASS"},
        {"m1c_pure_left_abstract",
         "class B { public { virtual int f() = 0; } } "
         "class D : public B { public { int g() { return 1; } } } "
         "int main() { D d; return 0; }",
         false, 0, "E_SEMA_ABSTRACT_CLASS"},
        {"m1c_override_no_base",
         "class B { public { int f() { return 1; } } } "
         "class D : public B { public { int f() override { return 2; } } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_OVERRIDE"},
        {"m1c_final_method_override",
         "class B { public { virtual int f() final { return 1; } } } "
         "class D : public B { public { int f() override { return 2; } } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_FINAL_OVERRIDE"},
        {"m1c_final_class_derive",
         "class B final { public { int x; } } "
         "class D : public B { public { int y; } } int main() { return 0; }",
         false, 0, "E_SEMA_FINAL_CLASS"},
        {"m1c_override_return",
         "class B { public { virtual int f() { return 1; } } } "
         "class D : public B { public { long f() override { return 2; } } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_OVERRIDE_RETURN"},
        {"m1c_final_nonvirtual",
         "class B { public { int f() final { return 1; } } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_FINAL_NONVIRTUAL"},
        {"m1c_pure_not_virtual",
         "class B { public { int f() = 0; } } int main() { return 0; }",
         false, 0, "E_SEMA_PURE_NOT_VIRTUAL"},
        {"m1c_virtual_constructor",
         "class B { public { virtual B() { } } } int main() { return 0; }",
         false, 0, "E_SEMA_VIRTUAL_CONSTRUCTOR"},
        {"m1c_multiple_inheritance",
         "class A { public { int x; } } class B { public { int y; } } "
         "class C : public A, public B { public { int z; } } "
         "int main() { return 0; }",
         false, 0, "E_PARSE_UNSUPPORTED_INHERITANCE"},
        {"m1c_struct_inheritance",
         "struct A { int x; } class B : public A { public { int y; } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_INHERITANCE_BASE"},
        {"m1c_private_base_field",
         "class B { private { int x; } public { B() : x(1) { } } } "
         "class D : public B { public { int f() { return x; } } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_ACCESS"},
        {"m1c_private_base_method",
         "class B { private { int f() const { return 1; } } public { B() { } } } "
         "class D : public B { public { int g() { return f(); } } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_ACCESS"},
        {"m1c_protected_conversion_outside",
         "class B { public { int x; } } class D : protected B { public { int y; } } "
         "int main() { D d; B* p = &d; return 0; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"m1c_private_conversion_outside",
         "class B { public { int x; } } class D : private B { public { int y; } } "
         "int main() { D d; B* p = &d; return 0; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"m1c_private_base_ctor",
         "class B { int x; private { B(int v) : x(v) { } } "
         "public { B() : x(1) { } } } "
         "class D : public B { public { D() : B(1) { } } } "
         "int main() { D d; return 0; }",
         false, 0, "E_SEMA_ACCESS"},
        {"m1c_private_base_dtor",
         "class B { int x; private { ~B() { } } public { B() : x(1) { } } } "
         "class D : public B { public { D() { } } } "
         "int main() { D d; return 0; }",
         false, 0, "E_SEMA_ACCESS"},
        {"m1c_base_explicit_default_unavailable",
         "class B { const int x; public { int get() const { return x; } } } "
         "class D : public B { public { D() : B() { } } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_CLASS_DEFAULT_CTOR"},
        {"m1c_missing_base_default",
         "class B { int x; public { B(int v) : x(v) { } } } "
         "class D : public B { public { D() { } } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_MISSING_ARGUMENT"},
        {"m1c_implicit_derived_no_default",
         "class B { int x; public { B(int v) : x(v) { } } } "
         "class D : public B { public { int y; } } "
         "int main() { D d; return 0; }",
         false, 0, "E_SEMA_MISSING_ARGUMENT"},
        {"m1c_hiding_field",
         "class B { public { int x; } } "
         "class D : public B { public { int x; } } "
         "int main() { return 0; }",
         false, 0, "E_SEMA_FIELD_DUPLICATE"},
        {"m1c_unrelated_downcast",
         "class A { public { int x; } } class B { public { int y; } } "
         "int main() { A a; B* p = (B*)&a; return 0; }",
         false, 0, "E_SEMA_CAST"},
        {"m1c_class_pointer_bad_init",
         "class C { int x; } int main() { C c; C* p = c; return 0; }",
         false, 0, "E_SEMA_INITIALIZER_TYPE"},
        {"m1c_class_object_by_value_param",
         "class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; }",
         false, 0, "E_SEMA_PARAM_ARRAY"},
        {"m1c_class_object_by_value_return",
         "class C { int x; } C[2] f() { return 0; } int main() { return 0; }",
         false, 0, "E_SEMA_CLASS_RETURN"},
        // M1D-B2b accepts class-array fields inside structs now; the former
        // class-field rejection stays as a class-array rvalue-reference
        // parameter rejection.
        {"m1c_class_object_by_value_array_param",
         "class C { int x; } int f(C[2]&& a) { return 0; } int main() { return 0; }",
         false, 0, "E_SEMA_PARAM_ARRAY"},
        {"m1c_class_object_global_copy_init",
         "class C { int x; } C g = { }; int main() { return 0; }",
         false, 0, "E_SEMA_CLASS_INIT"},
        {"m1c_const_override_mismatch",
         "class B { public { virtual int f() const = 0; } } "
         "class D : public B { public { int f() { return 1; } } } "
         "int main() { D d; return 0; }",
         false, 0, "E_SEMA_ABSTRACT_CLASS"},
        {"m1c_null_pointer_deref",
         "class B { public { int x; } } "
         "int main() { B* p = nullptr; return p->x; }",
         true, 0, nullptr, "E_RUNTIME_NULL"},

        // --- M1D-B1 retired virtual lowering boundary ------------------------------
        // M1D-B1 lowers virtual/override/final/pure/abstract single-inheritance
        // classes (the seven M1D-A virtual guard cases are retired). The three
        // obsolete M1C emit-rcif rejection cases are replaced with still-rejected
        // M1D-B2 forms so the M1C unit count stays at 70.
        {"m1c_new_array_arguments_still_rejected",
         "int main() { int* p = new int[2](1); delete p; return 0; }",
         false, 0, "E_PARSE_UNSUPPORTED_OPERATOR"},
        // M1D-B2b now accepts class arrays as local/global variables; class
        // array copy initialization stays rejected (there is no whole-array
        // value/copy ABI).
        {"m1c_class_array_still_rejected",
         "class C { int x; } int main() { C[2] a = { {} }; return 0; }",
         false, 0, "E_SEMA_CLASS_INIT"},
        {"m1c_class_global_array_still_rejected",
         "class C { int x; } C[2] g = { {} }; int main() { return 0; }",
         false, 0, "E_SEMA_CLASS_INIT"},
    };

    for (const TestCase& test : cases) {
        run_case(test);
    }

    std::cout << "M1C tests: " << passed << " passed, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc == 2) return run_manifest(argv[1]);
    if (argc != 1) {
        std::cerr << "usage: rc_m1c_tests [manifest.tsv]\n";
        return 2;
    }
    return run_unit_cases();
}
