#pragma once

#include "rc/compiler/ast.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace rc {

struct ExecutionResult {
    bool ok = false;
    int exit_code = 0;
    std::string error_code;
    std::string error_message;
};

using PrintCallback = std::function<void(int64_t)>;

class Interpreter {
public:
    Interpreter(const Program& program, HostTable hosts, PrintCallback print = nullptr);
    ~Interpreter();

    Interpreter(const Interpreter&) = delete;
    Interpreter& operator=(const Interpreter&) = delete;

    ExecutionResult run();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rc
