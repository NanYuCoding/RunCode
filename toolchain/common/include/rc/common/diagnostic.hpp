#pragma once

#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace rc {

struct SourceLocation {
    int line = 1;
    int column = 1;
};

struct Diagnostic {
    std::string code;
    std::string message;
    SourceLocation location;
};

class Diagnostics {
public:
    bool error(const std::string& code, const SourceLocation& location, const std::string& message) {
        entries_.push_back(Diagnostic{code, message, location});
        return false;
    }

    bool has_errors() const {
        return !entries_.empty();
    }

    const std::vector<Diagnostic>& entries() const {
        return entries_;
    }

    std::string format(const std::string& filename) const {
        std::ostringstream out;
        for (const Diagnostic& entry : entries_) {
            out << filename << ':' << entry.location.line << ':'
                << entry.location.column << ": error[" << entry.code << "]: "
                << entry.message << '\n';
        }
        return out.str();
    }

private:
    std::vector<Diagnostic> entries_;
};

} // namespace rc
