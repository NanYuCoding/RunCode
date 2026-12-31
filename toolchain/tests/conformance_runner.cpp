#include "rc/compiler/compiler.hpp"
#include "rc/runner/interpreter.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_map>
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

// Decodes the escaped expected host print stream used by manifest comment
// directives: \n, \r, \t and \\ are recognized.
bool decode_expected_output(const std::string& raw, std::string& decoded,
                            std::string& error) {
    decoded.clear();
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const char ch = raw[i];
        if (ch != '\\') {
            decoded.push_back(ch);
            continue;
        }
        if (i + 1 >= raw.size()) {
            error = "trailing backslash";
            return false;
        }
        const char next = raw[++i];
        switch (next) {
        case 'n': decoded.push_back('\n'); break;
        case 'r': decoded.push_back('\r'); break;
        case 't': decoded.push_back('\t'); break;
        case '\\': decoded.push_back('\\'); break;
        default:
            error = std::string("unknown escape \\") + next;
            return false;
        }
    }
    return true;
}

std::string printed_text(const std::vector<std::int64_t>& printed) {
    std::string text;
    for (const std::int64_t value : printed) {
        text += std::to_string(value);
        text.push_back('\n');
    }
    return text;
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

    // Read the manifest once. The four-column row format is shared with the
    // D37/AOT conformance readers, so optional expected host output is carried
    // by comment directives instead of a fifth column:
    //
    //   # stdout<TAB>file<TAB>escaped-expected-print-stream
    //
    // A directive applies to every `run` row that names the file. Run rows
    // without a directive expect empty host print output.
    std::vector<std::string> lines;
    {
        std::string line;
        while (std::getline(manifest, line)) lines.push_back(line);
    }

    std::unordered_map<std::string, std::string> expected_stdout;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        const std::string prefix = "# stdout\t";
        if (line.compare(0, prefix.size(), prefix) != 0) continue;
        const std::size_t file_end = line.find('\t', prefix.size());
        if (file_end == std::string::npos || file_end == prefix.size()) {
            ++failed;
            std::cerr << "manifest line " << (i + 1)
                      << ": expected # stdout<TAB>file<TAB>escaped-output\n";
            continue;
        }
        const std::string file =
            line.substr(prefix.size(), file_end - prefix.size());
        std::string decoded;
        std::string decode_error;
        if (!decode_expected_output(line.substr(file_end + 1), decoded,
                                    decode_error)) {
            ++failed;
            std::cerr << "manifest line " << (i + 1)
                      << ": bad stdout expectation: " << decode_error << '\n';
            continue;
        }
        if (!expected_stdout.emplace(file, decoded).second) {
            ++failed;
            std::cerr << "manifest line " << (i + 1)
                      << ": duplicate stdout expectation for " << file << '\n';
        }
    }

    std::unordered_map<std::string, bool> run_files;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        const int line_number = static_cast<int>(i + 1);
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
        if (mode == "run") run_files[fields[1]] = true;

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
                std::vector<std::int64_t> printed;
                rc::Interpreter interpreter(
                    program, compiler.hosts(),
                    [&printed](std::int64_t value) { printed.push_back(value); });
                const rc::ExecutionResult result = interpreter.run();
                const std::string actual_stdout = printed_text(printed);
                const auto expectation = expected_stdout.find(fields[1]);
                const std::string expected_output =
                    expectation == expected_stdout.end() ? std::string()
                                                         : expectation->second;
                const bool exit_ok = std::to_string(result.exit_code) == expected;
                const bool stdout_ok = actual_stdout == expected_output;
                ok = result.ok && exit_ok && stdout_ok;
                if (!result.ok) {
                    detail = "runtime error[" + result.error_code + "]: " + result.error_message;
                } else {
                    detail = "exit " + std::to_string(result.exit_code) +
                             ", stdout \"" + escape_for_message(actual_stdout) + "\"";
                    if (!exit_ok || !stdout_ok) {
                        detail += " (expected exit " + expected + ", stdout \"" +
                                  escape_for_message(expected_output) + "\")";
                    }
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

    // A directive for a file that has no run row is a manifest mistake; do not
    // let a renamed fixture silently drop its output assertion.
    for (const auto& expectation : expected_stdout) {
        if (run_files.find(expectation.first) == run_files.end()) {
            ++failed;
            std::cerr << "manifest: stdout expectation for " << expectation.first
                      << " does not match any run row\n";
        }
    }

    std::cout << "M0 conformance: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
