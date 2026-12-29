// M0 positive conformance execution through the D37 VM.
//
// For every M0 manifest row whose mode is `run`, this test compiles the
// fixture through the real chain
//
//   Compiler -> D17 RCIF1 lowering -> D37 backend -> RCS1 emitter ->
//   RCS1 loader/linker -> rc::D37VM
//
// and compares the D37 VM exit code and captured host print output with the
// M0 AST interpreter.  A fixture is skipped only when the M0 runner itself
// does not execute it: `check` rows are compile-only in the M0 runner, and
// they are still pushed through the whole chain and loader here without
// being executed.  Every other non-positive row (compile-error, runtime-error)
// is outside this test.  A pipeline or VM failure on a `run` row is a test
// failure, never a skip.

#include "rc/backend/d37_backend.hpp"
#include "rc/backend/rcs_emitter.hpp"
#include "rc/backend/rcs_loader.hpp"
#include "rc/compiler/compiler.hpp"
#include "rc/compiler/rcif_lowering.hpp"
#include "rc/format/rcif.hpp"
#include "rc/runner/d37_vm.hpp"
#include "rc/runner/interpreter.hpp"

#include <cstdint>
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

std::string prints_text(const std::vector<std::int64_t>& prints) {
    std::string text = "[";
    for (std::size_t i = 0; i < prints.size(); ++i) {
        if (i != 0) text += ",";
        text += std::to_string(prints[i]);
    }
    text += "]";
    return text;
}

struct Pipeline {
    rc::HostTable hosts;
    rc::Program program;
    rc::format::rcif::RcifFile file;
    rc::backend::D37Module module;
    rc::format::Bytes container;
    rc::backend::LoadedProgram loaded;
    rc::Diagnostics diagnostics;
    bool compile_ok = false;
    bool lower_ok = false;
    bool d37_ok = false;
    bool emit_ok = false;
    bool load_ok = false;
};

Pipeline build_pipeline(const std::string& source, bool require_main) {
    Pipeline result;
    rc::Compiler compiler;
    result.hosts = compiler.hosts();
    result.compile_ok = compiler.compile(source, result.program,
                                         result.diagnostics, require_main);
    if (!result.compile_ok) return result;
    result.lower_ok = rc::lower_to_rcif(result.program, result.hosts,
                                        result.file, result.diagnostics);
    if (!result.lower_ok) return result;
    result.d37_ok = rc::backend::lower_to_d37(result.file, result.module,
                                              result.diagnostics);
    if (!result.d37_ok) return result;
    result.emit_ok = rc::backend::emit_rcs_container(result.module,
                                                     result.container,
                                                     result.diagnostics);
    if (!result.emit_ok) return result;
    result.load_ok = rc::backend::load_and_link_rcs(result.container,
                                                    result.loaded,
                                                    result.diagnostics);
    return result;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: rc_d37_vm_conformance <manifest.tsv>\n";
        return 2;
    }

    const std::filesystem::path manifest_path = argv[1];
    const std::filesystem::path base_dir = manifest_path.parent_path();

    std::ifstream manifest(manifest_path);
    if (!manifest) {
        std::cerr << "cannot open manifest: " << manifest_path << '\n';
        return 2;
    }

    int run_passed = 0;
    int run_failed = 0;
    int run_skipped = 0;
    int check_passed = 0;
    int check_failed = 0;
    int other_rows = 0;
    std::string line;
    int line_number = 0;
    while (std::getline(manifest, line)) {
        ++line_number;
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> fields = split_tabs(line);
        if (fields.size() != 4) {
            std::cerr << "manifest line " << line_number
                      << ": expected 4 tab-separated fields\n";
            ++run_failed;
            continue;
        }

        const std::string& rule = fields[0];
        const std::string& file_name = fields[1];
        const std::string& mode = fields[2];
        if (mode != "run" && mode != "check") {
            ++other_rows;
            continue;
        }

        const std::filesystem::path source_path = base_dir / file_name;
        bool read_ok = false;
        const std::string source = read_file(source_path, read_ok);
        if (!read_ok) {
            std::cerr << "[FAIL] " << rule << " " << file_name
                      << ": cannot open source\n";
            if (mode == "run") {
                ++run_failed;
            } else {
                ++check_failed;
            }
            continue;
        }

        const bool require_main = mode == "run";
        Pipeline pipeline = build_pipeline(source, require_main);
        if (!pipeline.compile_ok) {
            std::cerr << "[FAIL] " << rule << " " << file_name
                      << " (compile):\n"
                      << pipeline.diagnostics.format(source_path.string()) << '\n';
            if (mode == "run") {
                ++run_failed;
            } else {
                ++check_failed;
            }
            continue;
        }
        if (!pipeline.lower_ok) {
            std::cerr << "[FAIL] " << rule << " " << file_name
                      << " (D17 lowering):\n"
                      << pipeline.diagnostics.format(source_path.string()) << '\n';
            if (mode == "run") {
                ++run_failed;
            } else {
                ++check_failed;
            }
            continue;
        }
        if (!pipeline.d37_ok) {
            std::cerr << "[FAIL] " << rule << " " << file_name
                      << " (D37 backend):\n"
                      << pipeline.diagnostics.format(source_path.string()) << '\n';
            if (mode == "run") {
                ++run_failed;
            } else {
                ++check_failed;
            }
            continue;
        }
        if (!pipeline.emit_ok) {
            std::cerr << "[FAIL] " << rule << " " << file_name
                      << " (RCS1 emit):\n"
                      << pipeline.diagnostics.format(source_path.string()) << '\n';
            if (mode == "run") {
                ++run_failed;
            } else {
                ++check_failed;
            }
            continue;
        }
        if (!pipeline.load_ok) {
            std::cerr << "[FAIL] " << rule << " " << file_name
                      << " (RCS1 loader):\n"
                      << pipeline.diagnostics.format(source_path.string()) << '\n';
            if (mode == "run") {
                ++run_failed;
            } else {
                ++check_failed;
            }
            continue;
        }

        if (mode == "check") {
            // The M0 runner does not execute `check` rows; the full build and
            // load pipeline above is the extent of what can be verified.
            ++check_passed;
            continue;
        }

        std::vector<std::int64_t> m0_prints;
        std::vector<std::int64_t> vm_prints;
        rc::Interpreter interpreter(pipeline.program, pipeline.hosts,
                                    [&m0_prints](std::int64_t value) {
                                        m0_prints.push_back(value);
                                    });
        const rc::ExecutionResult m0_result = interpreter.run();
        if (!m0_result.ok) {
            // A manifest `run` row is a positive execution row; if the M0
            // interpreter itself cannot execute it, the row is not part of the
            // positive execution set and the mismatch must not be hidden.
            std::cerr << "[FAIL] " << rule << " " << file_name
                      << ": M0 interpreter failed a positive run row ("
                      << m0_result.error_code << ": " << m0_result.error_message
                      << ")\n";
            ++run_failed;
            continue;
        }

        rc::D37VM vm(pipeline.loaded, [&vm_prints](std::int64_t value) {
            vm_prints.push_back(value);
        });
        const rc::ExecutionResult vm_result = vm.run("main");
        if (!vm_result.ok) {
            std::cerr << "[FAIL] " << rule << " " << file_name
                      << ": D37 VM error[" << vm_result.error_code << "]: "
                      << vm_result.error_message
                      << "\nM0 exit=" << m0_result.exit_code
                      << " prints=" << prints_text(m0_prints) << '\n';
            ++run_failed;
            continue;
        }
        if (vm_result.exit_code != m0_result.exit_code) {
            std::cerr << "[FAIL] " << rule << " " << file_name
                      << ": exit code mismatch: M0=" << m0_result.exit_code
                      << " D37VM=" << vm_result.exit_code
                      << " (M0 prints=" << prints_text(m0_prints)
                      << ", D37VM prints=" << prints_text(vm_prints) << ")\n";
            ++run_failed;
            continue;
        }
        if (vm_prints != m0_prints) {
            std::cerr << "[FAIL] " << rule << " " << file_name
                      << ": print output mismatch: M0="
                      << prints_text(m0_prints) << " D37VM="
                      << prints_text(vm_prints) << '\n';
            ++run_failed;
            continue;
        }
        ++run_passed;
    }

    std::cout << "D37 VM conformance: " << run_passed
              << " run rows passed, " << run_failed << " failed, "
              << run_skipped << " skipped (M0 did not execute); "
              << check_passed << " check rows pipeline-verified, "
              << check_failed << " failed; " << other_rows
              << " non-positive rows not executed\n";
    return run_failed == 0 && check_failed == 0 ? 0 : 1;
}
