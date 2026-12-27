#pragma once

#include "rc/common/diagnostic.hpp"
#include "rc/compiler/ast.hpp"

#include <string>
#include <string_view>

namespace rc {

class Compiler {
public:
    explicit Compiler(HostTable hosts = defaultHostTable());

    bool compile(std::string_view source, Program& program, Diagnostics& diagnostics,
                 bool require_main) const;

    const HostTable& hosts() const {
        return hosts_;
    }

private:
    HostTable hosts_;
};

} // namespace rc
