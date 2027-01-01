#include "rc/format/isa.hpp"

#include <iomanip>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace rc::format {

namespace {

// Index == numeric opcode.  The order mirrors RCSOpcode and D37 §5.
const char* const kRcsOpcodeNames[] = {
    // D37 §5.1
    "NOP", "PUSH_NULL", "PUSH_CONST", "LOAD_LOCAL", "STORE_LOCAL",
    "LOAD_GLOBAL", "STORE_GLOBAL", "DUP", "POP", "SWAP", "LOAD_FUNC",
    // D37 §5.2
    "ADD", "SUB", "MUL", "DIV", "MOD", "NEG",
    "BAND", "BOR", "BXOR", "BNOT", "SHL", "SHR", "USHR",
    "EQ", "NE", "LT", "GT", "LE", "GE", "NOT",
    // D37 §5.3
    "JMP", "JZ", "JNZ", "RET", "RET_VOID", "EXIT",
    // D37 §5.4
    "CALL", "CALL_METHOD", "CALL_VIRTUAL", "CALL_EXT", "CALL_INDIRECT",
    // D37 §5.5
    "NEW_OBJECT", "NEW_ARRAY", "LOAD_FIELD", "STORE_FIELD", "LOAD_ELEM",
    "STORE_ELEM", "LOCAL_ADDR", "GLOBAL_ADDR", "TEMP_ADDR", "FIELD_ADDR",
    "ELEM_ADDR",
    // D37 §5.6
    "LOAD_STATIC", "STORE_STATIC", "STATIC_ADDR", "STATIC_GUARD",
    "STATIC_DONE", "STATIC_FAIL",
    // D37 §5.7
    "COPY", "MOVE", "DESTROY", "CONVERT", "CHECK_NULL", "LOAD_IND",
    "STORE_IND", "DELETE", "SIZE_OF",
    // M0 F1 additive trap (outside the D37 §5 v1.1 set)
    "UNREACHABLE",
    // M1D-B2b additive heap-length query (after UNREACHABLE)
    "ARRAY_LENGTH",
};

static_assert(sizeof(kRcsOpcodeNames) / sizeof(kRcsOpcodeNames[0]) == kRcsOpcodeCount,
              "opcode name table must contain exactly the frozen D37 registry");

constexpr std::uint8_t kRcsReservedFlagMask =
    static_cast<std::uint8_t>(~kRcsFlagV1Mask);

std::string hex_u32(std::uint32_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << std::uppercase << value;
    return out.str();
}

RCSVerifyResult verify_fail(std::size_t pc, RCSVerifyError error,
                            std::string detail) {
    RCSVerifyResult result;
    result.ok = false;
    result.error = error;
    result.pc = pc;
    result.detail = std::move(detail);
    return result;
}

std::string index_error(const char* opcode_name, const char* role,
                        std::uint32_t value, std::uint32_t limit) {
    return std::string(opcode_name) + " " + role + " " + std::to_string(value) +
           " is outside [0, " + std::to_string(limit) + ")";
}

} // namespace

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------

const char* rcs_opcode_name(std::uint8_t opcode) noexcept {
    if (opcode >= kRcsOpcodeCount) return nullptr;
    return kRcsOpcodeNames[opcode];
}

// ---------------------------------------------------------------------------
// Stream codec
// ---------------------------------------------------------------------------

void rcs_append_instr(Bytes& out, const RCSInstr& instr) {
    append_u32(out, instr.op);
    append_u32(out, instr.a);
    append_u32(out, instr.b);
}

Bytes rcs_encode_instr(const RCSInstr& instr) {
    Bytes out;
    out.reserve(kRcsInstrSize);
    rcs_append_instr(out, instr);
    return out;
}

Bytes rcs_encode_stream(const RCSInstr* code, std::size_t count) {
    Bytes out;
    if (count == 0) return out;
    out.reserve(count * kRcsInstrSize);
    for (std::size_t index = 0; index < count; ++index) {
        rcs_append_instr(out, code[index]);
    }
    return out;
}

Bytes rcs_encode_stream(const std::vector<RCSInstr>& code) {
    return rcs_encode_stream(code.data(), code.size());
}

bool rcs_decode_instr(Reader& reader, RCSInstr& out) {
    if (reader.failed() || reader.remaining() < kRcsInstrSize) {
        reader.fail();
        return false;
    }
    RCSInstr instr;
    instr.op = reader.u32();
    instr.a = reader.u32();
    instr.b = reader.u32();
    if (reader.failed()) return false;
    out = instr;
    return true;
}

bool rcs_decode_stream(const std::uint8_t* data, std::size_t size,
                       std::vector<RCSInstr>& out, std::string* detail) {
    if (detail != nullptr) detail->clear();
    if (data == nullptr && size != 0) {
        if (detail != nullptr) *detail = "instruction stream data is null";
        return false;
    }
    if (size % kRcsInstrSize != 0) {
        if (detail != nullptr) {
            *detail = "instruction stream size " + std::to_string(size) +
                      " is not a multiple of 12";
        }
        return false;
    }

    Reader reader(data, size);
    std::vector<RCSInstr> decoded;
    decoded.reserve(size / kRcsInstrSize);
    while (reader.remaining() != 0) {
        RCSInstr instr;
        if (!rcs_decode_instr(reader, instr)) {
            if (detail != nullptr) {
                *detail = "truncated instruction at byte offset " +
                          std::to_string(reader.position());
            }
            return false;
        }
        decoded.push_back(instr);
    }
    if (!reader.ok()) {
        if (detail != nullptr) *detail = "failed to read instruction stream";
        return false;
    }
    out = std::move(decoded);
    return true;
}

bool rcs_decode_stream(const Bytes& data, std::vector<RCSInstr>& out,
                       std::string* detail) {
    return rcs_decode_stream(data.data(), data.size(), out, detail);
}

// ---------------------------------------------------------------------------
// Structural verifier
// ---------------------------------------------------------------------------

RCSVerifyResult rcs_verify_stream(const RCSInstr* code, std::size_t count,
                                  const RCSVerifyLimits& limits) {
    for (std::size_t pc = 0; pc < count; ++pc) {
        const RCSInstr& instr = code[pc];
        const std::uint8_t opcode_value = rcs_opcode(instr);

        if (!rcs_opcode_known(opcode_value)) {
            return verify_fail(pc, RCSVerifyError::UnknownOpcode,
                               "unknown opcode " + hex_u32(opcode_value));
        }
        const RCSOpcode opcode = static_cast<RCSOpcode>(opcode_value);

        const std::uint8_t flags = rcs_flags(instr);
        if ((flags & kRcsReservedFlagMask) != 0) {
            return verify_fail(
                pc, RCSVerifyError::ReservedFlags,
                "flags " + hex_u32(flags) +
                    " use reserved bits (v1 allows only 0x01 and 0x02)");
        }

        switch (opcode) {
        // D37 §6: jump target is an absolute instruction index.  Targets
        // must address an existing instruction; one-past-the-end is rejected.
        case RCSOpcode::JMP:
        case RCSOpcode::JZ:
        case RCSOpcode::JNZ:
            if (static_cast<std::size_t>(instr.a) >= count) {
                return verify_fail(
                    pc, RCSVerifyError::JumpTargetOutOfRange,
                    "jump target " + std::to_string(instr.a) +
                        " is outside [0, " + std::to_string(count) + ")");
            }
            break;

        // D37 §6: PUSH_CONST a = constant index.
        case RCSOpcode::PUSH_CONST:
            if (limits.constant_count.has_value() &&
                instr.a >= *limits.constant_count) {
                return verify_fail(
                    pc, RCSVerifyError::ConstantIndexOutOfRange,
                    index_error(rcs_opcode_name(opcode_value), "constant index",
                                instr.a, *limits.constant_count));
            }
            break;

        // D37 §6: LOAD_LOCAL / STORE_LOCAL a = local slot.
        case RCSOpcode::LOAD_LOCAL:
        case RCSOpcode::STORE_LOCAL:
            if (limits.local_count.has_value() &&
                instr.a >= *limits.local_count) {
                return verify_fail(
                    pc, RCSVerifyError::LocalIndexOutOfRange,
                    index_error(rcs_opcode_name(opcode_value), "local slot",
                                instr.a, *limits.local_count));
            }
            break;

        // D37 §6: LOAD_GLOBAL / STORE_GLOBAL a = global index.
        case RCSOpcode::LOAD_GLOBAL:
        case RCSOpcode::STORE_GLOBAL:
            if (limits.global_count.has_value() &&
                instr.a >= *limits.global_count) {
                return verify_fail(
                    pc, RCSVerifyError::GlobalIndexOutOfRange,
                    index_error(rcs_opcode_name(opcode_value), "global index",
                                instr.a, *limits.global_count));
            }
            break;

        // D37 §6: CALL a = function id.
        case RCSOpcode::CALL:
            if (limits.function_count.has_value() &&
                instr.a >= *limits.function_count) {
                return verify_fail(
                    pc, RCSVerifyError::FunctionIndexOutOfRange,
                    index_error(rcs_opcode_name(opcode_value), "function id",
                                instr.a, *limits.function_count));
            }
            break;

        // D37 §6: CALL_EXT a = import id.
        case RCSOpcode::CALL_EXT:
            if (limits.import_count.has_value() &&
                instr.a >= *limits.import_count) {
                return verify_fail(
                    pc, RCSVerifyError::ImportIndexOutOfRange,
                    index_error(rcs_opcode_name(opcode_value), "import id",
                                instr.a, *limits.import_count));
            }
            break;

        // D37 §6: CALL_METHOD / CALL_VIRTUAL a = method id.  D37 does not
        // define the method table, so this is checked only if the caller
        // supplies a method count.
        case RCSOpcode::CALL_METHOD:
        case RCSOpcode::CALL_VIRTUAL:
            if (limits.method_count.has_value() &&
                instr.a >= *limits.method_count) {
                return verify_fail(
                    pc, RCSVerifyError::MethodIndexOutOfRange,
                    index_error(rcs_opcode_name(opcode_value), "method id",
                                instr.a, *limits.method_count));
            }
            break;

        // CALL_INDIRECT a is a "function value slot" (D37 §6); D37 does not
        // define the slot index space, so it is intentionally not checked.
        default:
            break;
        }
    }
    return RCSVerifyResult{};
}

RCSVerifyResult rcs_verify_stream(const std::vector<RCSInstr>& code,
                                  const RCSVerifyLimits& limits) {
    return rcs_verify_stream(code.data(), code.size(), limits);
}

const char* rcs_verify_error_name(RCSVerifyError error) noexcept {
    switch (error) {
    case RCSVerifyError::None:
        return "none";
    case RCSVerifyError::UnknownOpcode:
        return "unknown_opcode";
    case RCSVerifyError::ReservedFlags:
        return "reserved_flags";
    case RCSVerifyError::JumpTargetOutOfRange:
        return "jump_target_out_of_range";
    case RCSVerifyError::ConstantIndexOutOfRange:
        return "constant_index_out_of_range";
    case RCSVerifyError::LocalIndexOutOfRange:
        return "local_index_out_of_range";
    case RCSVerifyError::GlobalIndexOutOfRange:
        return "global_index_out_of_range";
    case RCSVerifyError::FunctionIndexOutOfRange:
        return "function_index_out_of_range";
    case RCSVerifyError::ImportIndexOutOfRange:
        return "import_index_out_of_range";
    case RCSVerifyError::MethodIndexOutOfRange:
        return "method_index_out_of_range";
    }
    return "unknown";
}

} // namespace rc::format
