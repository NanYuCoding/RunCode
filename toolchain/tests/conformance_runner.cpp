#include "rc/compiler/compiler.hpp"
#include "rc/runner/interpreter.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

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

bool contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: rc_m0_conformance <manifest.tsv>\n";
        return 2;
    }

    const std::filesystem::path manifest_path = argv[1];
    const std::filesystem::path base_dir = manifest_path.parent_path();

    std::ifstream manifest(manifest_path);
    if (!manifest) {
        std::cerr << "cannot open manifest: " << manifest_path << '\n';
        return 2;
    }

    int passed = 0;
    int failed = 0;
    std::string line;
    int line_number = 0;
    while (std::getline(manifest, line)) {
        ++line_number;
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> fields = split_tabs(line);
        if (fields.size() != 4) {
            ++failed;
            std::cerr << "manifest line " << line_number << ": expected 4 tab-separated fields\n";
            continue;
        }

        const std::string& rule = fields[0];
        const std::filesystem::path source_path = base_dir / fields[1];
        const std::string& mode = fields[2];
        const std::string& expected = fields[3];

        bool read_ok = false;
        const std::string source = read_file(source_path, read_ok);
        if (!read_ok) {
            ++failed;
            std::cerr << "[FAIL] " << rule << " " << fields[1] << ": cannot open source\n";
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
                    detail = "runtime error[" + result.error_code + "]: " + result.error_message;
                } else {
                    detail = "exit " + std::to_string(result.exit_code);
                }
            }
        } else if (mode == "compile-error") {
            const std::string formatted = diagnostics.format(source_path.string());
            ok = !compiled && contains(formatted, expected);
            detail = formatted.empty() ? "no diagnostics" : formatted;
        } else if (mode == "runtime-error") {
            if (!compiled) {
                detail = diagnostics.format(source_path.string());
            } else {
                rc::Interpreter interpreter(program, compiler.hosts());
                const rc::ExecutionResult result = interpreter.run();
                ok = !result.ok && result.error_code == expected;
                detail = result.ok ? "program succeeded" : result.error_code + ": " + result.error_message;
            }
        } else if (mode == "check") {
            ok = compiled;
            detail = compiled ? "check ok" : diagnostics.format(source_path.string());
        } else {
            detail = "unknown mode: " + mode;
        }

        if (ok) {
            ++passed;
        } else {
            ++failed;
            std::cerr << "[FAIL] " << rule << " " << fields[1] << " (" << mode << ")\n"
                      << detail << '\n';
        }
    }

    std::cout << "M0 conformance: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
