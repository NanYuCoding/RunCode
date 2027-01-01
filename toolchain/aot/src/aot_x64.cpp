#include "rc/aot/aot_x64.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rc::aot {
namespace {

namespace rcif = rc::format::rcif;

using U64 = std::uint64_t;

// Upper bound for a function's frame (local slots plus evaluation stack
// slots).  Stage 1 has no aggregate values, so legitimate programs stay far
// below this; the bound only keeps frame arithmetic and code generation sane
// on hand-built IR.
constexpr U64 kMaxSlots = U64{1} << 20;
constexpr U64 kMaxFrameBytes = U64{1} << 30;
// M1D-B2a: fixed-capacity live-heap-object registry (16-byte nodes). It only
// bounds simultaneously live NEW_OBJECT allocations; deleted slots are reused.
constexpr U64 kHeapRegistryCapacity = 65536;

enum class Cat {
    Void,
    Bool,
    Int,
    Float,
    Pointer,
    Reference,
    RvalueReference,
    Function,
    Aggregate,
    // M4: a never-completed named type (D17 Nominal with base_type_id 0, the
    // canonical opaque record). It has no layout and is never a value; only
    // pointer/reference pointees carry it (as identity).
    Opaque,
    Other
};

// Resolved D17 type information: value category plus the memory layout the
// D37 VM / M0 interpreter use (struct/class field offsets, array element and
// count, scalar sizes).  This is the layout table AOT stage 2B emits for
// locals, globals, fields, array indexing and aggregate copies.
struct TypeInfo {
    Cat cat = Cat::Other;
    unsigned bits = 0;
    bool is_unsigned = false;
    bool method = false;
    U64 pointee = 0;
    // M4: identity of an opaque (never-completed) named type, so pointer
    // argument/local compatibility can compare two S* handles without a layout.
    U64 opaque_id = 0;
    std::string text;

    // D17 memory layout, in bytes.  Scalars use their natural width (float is
    // a 4-byte IEEE-754 single, double 8 bytes, bool/char 1, ...); pointers and
    // references are 8 bytes; aggregates carry their computed layout.
    U64 size = 0;
    U64 align = 1;

    // Aggregate details.  Struct/class records expose field offsets and field
    // type ids; arrays expose their element type and byte count.  A nominal
    // over an aggregate copies these fields from its underlying record.
    bool is_struct = false;
    bool is_array = false;
    U64 element_type = 0;
    U64 array_count = 0;
    std::vector<U64> field_types;
    std::vector<U64> field_offsets;

    // Function-value metadata (AOT stage 2C).  A Function/Method record is an
    // 8-byte native function-code address; pointers/references and nominal
    // aliases that reach one carry the same static signature.  function_record
    // names the reached Function/Method type id (0 when the type carries no
    // function value) and function_is_method marks method and
    // pointer-to-method types, which stay rejected (CALL_METHOD and virtual /
    // inheritance dispatch are outside the M0 AOT surface).
    bool has_function = false;
    U64 function_record = 0;
    bool function_is_method = false;
};

struct LocalSlotInfo {
    TypeInfo type;
    U64 size = 8;
    U64 align = 8;
    U64 disp = 0; // stack slot address = rbp - disp
    bool known = false;

    // Addressable-lifetime storage (M0.1).  A local whose address is taken
    // (ADDR_LOCAL) and every aggregate local lives in a per-activation heap
    // block owned by the function frame, so a pointer/reference to it stays
    // valid after the frame returns.  For those locals the stack slot at
    // rbp-disp holds only the 8-byte address of the object; the address is
    // heap_base + heap_offset.  Other locals stay inline on the stack and
    // disp addresses the object itself.  The heap block is never freed (the
    // program-lifetime storage of the M0 interpreter has the same rule).
    bool heap = false;
    U64 heap_offset = 0;
};

struct FunctionSig {
    U64 return_type = 0;       // declared D17 return type
    U64 effective_return = 0;  // rvalue-reference returns its target value
    std::vector<U64> params;
};

struct FunctionPlan {
    U64 func_id = 0;
    U64 symbol_id = 0;
    bool hidden_init = false;
    // M1D-B2b: hidden module-teardown function (D17 flags bit 2,
    // kFunctionFlagModuleTeardown). Called once by the generated C main
    // wrapper after the user main returns normally.
    bool hidden_teardown = false;
    bool is_main = false;
    FunctionSig sig;
    U64 local_count = 0;
    U64 max_stack = 0;
    std::string name;

    // Frame / internal-ABI layout, computed by prepare_frames().
    U64 effective_return_type = 0;
    TypeInfo return_info;        // effective return value type (or void)
    bool returns_aggregate = false;
    std::vector<U64> param_offsets; // incoming argument offset from rbp
    std::vector<U64> param_sizes;   // argument slot bytes
    std::vector<LocalSlotInfo> locals;
    U64 local_bytes = 0; // inline stack bytes (heap locals keep only a pointer)
    U64 heap_bytes = 0;  // per-activation heap block for addressable locals
};

struct GlobalPlan {
    const rcif::Global* record = nullptr;
    const rcif::Symbol* symbol = nullptr;
    TypeInfo type;
    U64 init_bits = 0; // canonical scalar bits for GlobalInitKind::Const
    U64 size = 0;
    U64 align = 1;
    std::string name;
};

struct ImportInfo {
    U64 id = 0;
    U64 param_count = 0;
    U64 return_type = 0;
    U64 param_type = 0;
};

struct StackValue {
    U64 type_id = 0;
    TypeInfo info;
    U64 disp = 0;      // address = rbp - disp
    U64 bytes = 0;     // logical byte width (8 for scalars/addresses)
    U64 slot = 0;      // allocated frame bytes (roundUp(bytes, 8))
    U64 base_off = 0;  // evaluation-area offset before this allocation
};

const char* opcode_name(std::uint16_t opcode) {
    switch (opcode) {
    case 0x00: return "NOP";
    case 0x01: return "CONST";
    case 0x02: return "ARG";
    case 0x03: return "LOCAL";
    case 0x04: return "GLOBAL";
    case 0x05: return "LOAD";
    case 0x06: return "STORE";
    case 0x07: return "ADDR_LOCAL";
    case 0x08: return "ADDR_GLOBAL";
    case 0x09: return "ADDR_FIELD";
    case 0x0A: return "ADDR_ELEM";
    case 0x0B: return "FIELD";
    case 0x0C: return "ELEM";
    case 0x0D: return "ADD";
    case 0x0E: return "SUB";
    case 0x0F: return "MUL";
    case 0x10: return "DIV";
    case 0x11: return "MOD";
    case 0x12: return "NEG";
    case 0x13: return "AND";
    case 0x14: return "OR";
    case 0x15: return "XOR";
    case 0x16: return "NOT";
    case 0x17: return "SHL";
    case 0x18: return "SHR";
    case 0x19: return "EQ";
    case 0x1A: return "NE";
    case 0x1B: return "LT";
    case 0x1C: return "LE";
    case 0x1D: return "GT";
    case 0x1E: return "GE";
    case 0x1F: return "LAND";
    case 0x20: return "LOR";
    case 0x21: return "LNOT";
    case 0x22: return "CAST";
    case 0x23: return "BITCAST";
    case 0x24: return "CALL";
    case 0x25: return "CALL_INDIRECT";
    case 0x26: return "CALL_METHOD";
    case 0x27: return "CALL_NATIVE";
    case 0x28: return "RET";
    case 0x29: return "BR";
    case 0x2A: return "COND_BR";
    case 0x2B: return "SWITCH";
    case 0x2C: return "UNREACHABLE";
    case 0x2D: return "NEW";
    case 0x2E: return "DELETE";
    case 0x2F: return "CONSTRUCT";
    case 0x30: return "DESTRUCT";
    case 0x31: return "COPY";
    case 0x32: return "MOVE";
    case 0x33: return "MAKE_RECORD";
    case 0x34: return "EXTRACT";
    case 0x35: return "MAKE_ARRAY";
    case 0x36: return "THROW";
    case 0x37: return "TRY_BEGIN";
    case 0x38: return "TRY_END";
    case 0x39: return "CATCH";
    case 0x3A: return "CLEANUP";
    case 0x3B: return "TYPEID";
    case 0x3C: return "POP";
    case 0x3D: return "EXIT";
    case 0x3E: return "LOAD_FUNC";
    case 0x3F: return "NEW_ARRAY";
    case 0x40: return "ARRAY_LENGTH";
    default: break;
    }
    return "UNKNOWN_D17_OPCODE";
}

std::string hex64(U64 value) {
    std::ostringstream text;
    text << std::hex << std::setfill('0') << std::setw(16) << value;
    return text.str();
}

bool is_address_cat(Cat cat) {
    return cat == Cat::Pointer || cat == Cat::Reference ||
           cat == Cat::RvalueReference;
}

// Pointer/reference values and function values are all 8-byte handles: they
// share equality, casts (including the void* round trip) and the scalar/address
// argument path of the internal ABI.
bool is_handle_cat(Cat cat) {
    return is_address_cat(cat) || cat == Cat::Function;
}

bool is_scalar_cat(Cat cat) {
    return cat == Cat::Bool || cat == Cat::Int || cat == Cat::Float;
}

U64 align_up(U64 value, U64 alignment) {
    if (alignment == 0) alignment = 1;
    const U64 mask = alignment - 1;
    if (value > std::numeric_limits<U64>::max() - mask) {
        return std::numeric_limits<U64>::max();
    }
    return (value + mask) & ~mask;
}

// Structured runtime-error surface (M0.1).  Every generated runtime failure
// writes one canonical diagnostic line to stderr and exits with status 1
// instead of calling abort().  The code names follow the M0 interpreter; the
// two codes marked AOT-only have no M0 twin because the M0 interpreter's
// storage never fails to allocate and its function values cannot point at
// data.  The diagnostic format is the one the M0 CLI prints:
//   runtime error[<CODE>]: <message>\n
struct RuntimeErrorDef {
    const char* suffix; // labels are .Lrc_rt_<suffix> / .Lrc_err_<suffix>
    const char* code;
    const char* message;
};

const RuntimeErrorDef kRuntimeErrors[] = {
    {"div_zero", "E_RUNTIME_DIV_ZERO", "division by zero"},
    {"overflow", "E_RUNTIME_OVERFLOW", "integer division overflow"},
    {"shift", "E_RUNTIME_SHIFT", "shift count out of range"},
    {"float_to_int", "E_RUNTIME_FLOAT_TO_INT",
     "float-to-integer conversion is out of range"},
    {"null", "E_RUNTIME_NULL", "null pointer dereference"},
    {"bounds_array", "E_RUNTIME_BOUNDS", "array index out of bounds"},
    {"bounds_pointer", "E_RUNTIME_BOUNDS", "pointer index out of bounds"},
    {"null_function", "E_RUNTIME_NULL_FUNCTION",
     "call through an empty function value"},
    // AOT-only: the generated admission helper rejects a non-entry target
    // (a data or interior address forged through an explicit cast).
    {"bad_function", "E_RUNTIME_BAD_FUNCTION",
     "call through an invalid function value"},
    // M0 F1: reaching D17 UNREACHABLE at the implicit end of a non-void
    // function.  The AST interpreter, D37 VM and D37 JIT use the same code.
    {"no_return", "E_RUNTIME_NO_RETURN",
     "function ended without returning a value"},
    // Retained for compatibility with older hand-built IR that still uses an
    // UNREACHABLE as a generic "dead path" marker.  The M0 D17 lowering no
    // longer sends fallthrough here; it uses E_RUNTIME_NO_RETURN.
    {"internal", "E_RUNTIME_INTERNAL",
     "reached an unreachable program point"},
    // AOT-only: the addressable-local heap block could not be allocated.
    {"out_of_memory", "E_RUNTIME_OUT_OF_MEMORY",
     "cannot allocate local storage"},
    // M1D-B2a: delete of a pointer that is not a live NEW_OBJECT allocation
    // (local/global object, stale/double delete, interior pointer).
    {"bad_delete", "E_RUNTIME_BAD_DELETE",
     "delete operand is not a live heap object pointer"},
};

std::string runtime_stub_label(const char* suffix) {
    return std::string(".Lrc_rt_") + suffix;
}

std::string runtime_message_label(const char* suffix) {
    return std::string(".Lrc_err_") + suffix;
}

std::string runtime_diagnostic(const RuntimeErrorDef& def) {
    return std::string("runtime error[") + def.code + "]: " + def.message +
           "\n";
}

// GNU as string literal for a diagnostic line (only the escapes the canonical
// messages can contain are produced).
std::string asm_string_literal(const std::string& text) {
    std::string out = "\"";
    for (char ch : text) {
        switch (ch) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out.push_back(ch); break;
        }
    }
    out.push_back('"');
    return out;
}

// Memory width of a resolved D17 value type (the D37 VM's scalar_byte_size /
// aggregate size).  This is the storage layout used for locals, globals,
// struct fields and array elements; the evaluation stack keeps its own
// canonical 8-byte slot form for scalars and handles.
U64 memory_size_of(const TypeInfo& info) {
    switch (info.cat) {
    case Cat::Void: return 0;
    case Cat::Bool: return 1;
    case Cat::Int: return info.bits == 0 ? 8 : (info.bits / 8);
    case Cat::Float: return info.bits == 32 ? 4 : 8;
    case Cat::Pointer:
    case Cat::Reference:
    case Cat::RvalueReference:
    case Cat::Function: return 8;
    case Cat::Aggregate: return info.size;
    case Cat::Opaque: return 0;
    default: return 8;
    }
}

U64 memory_align_of(const TypeInfo& info) {
    if (info.align == 0) return 1;
    return info.align;
}

// ---------------------------------------------------------------------------
// Compile-time float helpers (shared with the D37 VM/JIT slot convention)
// ---------------------------------------------------------------------------

double double_from_bits(U64 bits) {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

U64 bits_from_double(double value) {
    U64 bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// Canonical 8-byte slot bits of an F32 value: round to single precision and
// widen the rounded value back to double, exactly like the D37 VM's
// make_float_value() / the M0 interpreter's make_float().
U64 canonical_f32_bits(double value) {
    return bits_from_double(static_cast<double>(static_cast<float>(value)));
}

// Normalize integer bits to a width/signedness (mirrors D37 make_int_value).
U64 normalize_int_bits(const TypeInfo& type, U64 bits) {
    if (type.cat != Cat::Int) return bits;
    if (type.bits == 0 || type.bits >= 64) return bits;
    const U64 mask = (U64{1} << type.bits) - 1;
    U64 masked = bits & mask;
    if (!type.is_unsigned) {
        const U64 sign = U64{1} << (type.bits - 1);
        if ((masked & sign) != 0) masked |= ~mask;
    }
    return masked;
}

bool same_value_type(const TypeInfo& a, const TypeInfo& b) {
    if (a.cat != b.cat) return false;
    switch (a.cat) {
    case Cat::Void:
    case Cat::Bool:
        return true;
    case Cat::Int:
        return a.bits == b.bits && a.is_unsigned == b.is_unsigned;
    case Cat::Float:
        return a.bits == b.bits;
    case Cat::Pointer:
    case Cat::Reference:
    case Cat::RvalueReference:
        return a.pointee == b.pointee;
    case Cat::Function:
    case Cat::Aggregate:
        return true;
    case Cat::Opaque:
        return a.opaque_id == b.opaque_id;
    default:
        return false;
    }
}

// Signed minimum of an integer width in its sign-extended 64-bit form.
U64 signed_width_minimum(unsigned bits) {
    if (bits >= 64) return U64{1} << 63;
    const U64 sign = U64{1} << (bits - 1);
    return sign | (~U64{0} << bits);
}

class Generator {
public:
    Generator(const rcif::RcifFile& file, Diagnostics& diagnostics)
        : file_(file), diagnostics_(diagnostics) {}

    bool run(std::string& out);

private:
    bool unsupported(const std::string& message) {
        return diagnostics_.error(kAotUnsupportedCode, SourceLocation{}, message);
    }

    bool malformed(const std::string& message) {
        return diagnostics_.error(kAotMalformedCode, SourceLocation{}, message);
    }

    // ---- decoded input and indexes ----
    bool decode_and_validate();
    bool build_indexes();
    bool prepare_imports();
    bool prepare_functions();
    bool prepare_globals();
    bool prepare_symbols();
    bool prepare_entry();
    bool prepare_frames();
    bool compute_all_stacks();
    bool compute_stack(const rcif::Function& function, FunctionPlan& plan);
    bool emit_program(std::string& out);
    bool emit_function(const rcif::Function& function, const FunctionPlan& plan,
                       std::string& out);

    bool type_info(U64 type_id, TypeInfo& out);
    // RC-EXP-04: the physical byte stride of an object pointer's pointee.
    // void*, function pointers and incomplete pointees are rejected (a class
    // pointee uses the physical class record including the hidden class id).
    bool pointer_element_stride(const TypeInfo& pointer, U64& stride,
                                std::string& why);
    bool string_at(U64 index, std::string& out) const;
    const rcif::Constant* find_constant(U64 id) const;
    bool parse_function_type(U64 type_id, FunctionSig& out,
                             const std::string& context);
    // Resolves a value type for use in a signature, local, global or
    // instruction and rejects stage-2C function values.  type_id 0 denotes
    // void when allow_void is set.
    bool value_type(U64 type_id, TypeInfo& out, const std::string& context,
                    const char* role, bool allow_void);
    bool equivalent_type_ids(U64 a, U64 b);
    bool equivalent_value_types(const TypeInfo& a, const TypeInfo& b);
    bool equivalent_type_ids_depth(U64 a, U64 b, unsigned depth);
    bool equivalent_value_types_depth(const TypeInfo& a, const TypeInfo& b,
                                      unsigned depth);
    bool equivalent_function_records(U64 left_record, U64 right_record,
                                     unsigned depth);
    bool raw_function_signature(U64 record_id, U64& return_type,
                                std::vector<U64>& params) const;
    bool function_signatures_match(const FunctionSig& left,
                                   const FunctionSig& right);
    bool constant_bits_for_scalar(const rcif::Constant& constant,
                                  const TypeInfo& target,
                                  const std::string& context,
                                  const std::string& subject, U64& out_bits);
    bool global_for_symbol(U64 symbol_id, U64& global_id,
                           std::string& context) const;
    std::string function_context(const FunctionPlan& plan, U64 block_id,
                                 std::size_t instruction_index,
                                 std::uint16_t opcode) const;
    std::string global_label(U64 global_id) const;
    std::string function_label(U64 func_id) const;

    const rcif::RcifFile& file_;
    Diagnostics& diagnostics_;

    rcif::StringTable strings_;
    rcif::IrModule ir_;
    rcif::ConstPool consts_;
    rcif::TypeTable types_;
    rcif::SymbolTable symbols_;
    rcif::ImportTable imports_;
    rcif::DependTable depends_;
    rcif::GlobalTable globals_;

    std::unordered_map<U64, const rcif::TypeRecord*> type_by_id_;
    std::unordered_map<U64, const rcif::Constant*> const_by_id_;
    std::unordered_map<U64, const rcif::Symbol*> symbol_by_id_;
    std::unordered_map<U64, const rcif::Global*> global_by_id_;
    std::unordered_map<U64, const rcif::Import*> import_by_id_;
    std::unordered_map<U64, const rcif::Function*> function_by_id_;
    std::unordered_map<U64, U64> global_of_symbol_;
    std::unordered_map<U64, U64> function_of_symbol_;
    std::unordered_map<U64, ImportInfo> import_infos_;
    std::unordered_map<U64, FunctionPlan> plans_;
    std::unordered_map<U64, GlobalPlan> global_plans_;
    std::unordered_map<U64, TypeInfo> type_cache_;
    std::unordered_set<U64> type_visiting_;

    U64 init_func_id_ = 0;
    // Hidden module-teardown function id, or 0 when the module has none.
    U64 teardown_func_id_ = 0;
    U64 main_func_id_ = 0;
    // M1D-B2a: at least one NEW_OBJECT/DELETE instruction was emitted. The
    // heap-object registry helpers and their .bss storage are emitted only for
    // such programs; programs without heap objects keep the exact old text.
    bool heap_used_ = false;
};

// ---------------------------------------------------------------------------
// Decoding and structural preparation
// ---------------------------------------------------------------------------

bool Generator::decode_and_validate() {
    strings_ = file_.strings();
    ir_ = file_.ir();
    consts_ = file_.constants();
    types_ = file_.types();
    symbols_ = file_.symbols();
    imports_ = file_.imports();
    depends_ = file_.depends();
    globals_ = file_.globals();

    if ((file_.header.required_features & ~rcif::kFeatureCore) != 0) {
        return unsupported(
            "RCIF1 requires feature bits 0x" + hex64(file_.header.required_features &
                                                   ~rcif::kFeatureCore) +
            " that AOT stage 2A does not implement");
    }
    if (file_.header.target_id !=
            static_cast<std::uint16_t>(rcif::TargetId::Portable) &&
        file_.header.target_id !=
            static_cast<std::uint16_t>(rcif::TargetId::WindowsX64)) {
        return unsupported("RCIF1 target id " +
                           std::to_string(file_.header.target_id) +
                           " is not Portable/WindowsX64; AOT stage 2A emits "
                           "Windows x64 only");
    }
    for (const rcif::Segment& segment : file_.segments) {
        if (segment.payload.empty()) continue;
        if (segment.id == rcif::SegmentId::Templates ||
            segment.id == rcif::SegmentId::Targets ||
            segment.id == rcif::SegmentId::Aliases) {
            return unsupported(std::string("RCIF1 segment ") +
                               rcif::segment_name(segment.id) +
                               " is not supported by AOT stage 2A");
        }
    }
    if (!depends_.depends.empty()) {
        return unsupported("RCIF1 DEPENDS tables are not supported by AOT stage 2A "
                           "(no cross-module linking)");
    }

    for (const rcif::TypeRecord& record : types_.types) {
        if ((record.flags &
             (rcif::kTypeFlagVirtual | rcif::kTypeFlagOverride |
              rcif::kTypeFlagFinal | rcif::kTypeFlagThreadLocal |
              rcif::kTypeFlagVtable)) != 0) {
            return unsupported("type id " + std::to_string(record.type_id) +
                               " carries virtual/override/final/thread-local/"
                               "vtable flags, which AOT stage 2A does not "
                               "support");
        }
    }

    rcif::validate_types(types_);
    rcif::validate_ir(ir_);
    rcif::validate_symbols(symbols_);
    rcif::validate_imports(imports_);
    rcif::validate_depends(depends_);
    rcif::validate_globals(globals_);
    return true;
}

bool Generator::build_indexes() {
    for (const rcif::TypeRecord& record : types_.types) {
        if (!type_by_id_.emplace(record.type_id, &record).second) {
            return malformed("duplicate D17 type id " +
                             std::to_string(record.type_id));
        }
    }
    for (const rcif::Constant& constant : consts_.constants) {
        if (!const_by_id_.emplace(constant.id, &constant).second) {
            return malformed("duplicate D17 constant id " +
                             std::to_string(constant.id));
        }
    }
    for (const rcif::Symbol& symbol : symbols_.symbols) {
        if (!symbol_by_id_.emplace(symbol.symbol_id, &symbol).second) {
            return malformed("duplicate D17 symbol id " +
                             std::to_string(symbol.symbol_id));
        }
    }
    for (const rcif::Import& import : imports_.imports) {
        if (!import_by_id_.emplace(import.import_id, &import).second) {
            return malformed("duplicate D17 import id " +
                             std::to_string(import.import_id));
        }
    }
    for (const rcif::Global& global : globals_.globals) {
        if (!global_by_id_.emplace(global.global_id, &global).second) {
            return malformed("duplicate D17 global id " +
                             std::to_string(global.global_id));
        }
    }
    for (const rcif::Function& function : ir_.functions) {
        if (!function_by_id_.emplace(function.func_id, &function).second) {
            return malformed("duplicate D17 function id " +
                             std::to_string(function.func_id));
        }
    }
    return true;
}

bool Generator::string_at(U64 index, std::string& out) const {
    if (index >= strings_.entries.size()) return false;
    out = strings_.entries[static_cast<std::size_t>(index)];
    return true;
}

const rcif::Constant* Generator::find_constant(U64 id) const {
    auto found = const_by_id_.find(id);
    return found == const_by_id_.end() ? nullptr : found->second;
}

bool Generator::prepare_imports() {
    for (const rcif::Import& import : imports_.imports) {
        if (import.kind != 0 || import.flags != 0) {
            return unsupported("RCIF1 import " +
                               std::to_string(import.import_id) +
                               " has kind " + std::to_string(import.kind) +
                               "/flags " + std::to_string(import.flags) +
                               "; only plain host::print imports are supported");
        }
        std::string name;
        std::string provider;
        if (!string_at(import.name_ref, name)) {
            return malformed("import " + std::to_string(import.import_id) +
                             " name_ref " + std::to_string(import.name_ref) +
                             " is outside STRINGS");
        }
        if (!string_at(import.provider_ref, provider)) {
            return malformed("import " + std::to_string(import.import_id) +
                             " provider_ref " +
                             std::to_string(import.provider_ref) +
                             " is outside STRINGS");
        }
        if (name != "print" || provider != "host") {
            return unsupported("host import '" + name + "' (provider '" +
                               provider +
                               "') is not supported by AOT stage 2A; the only "
                               "supported host import is host::print");
        }
        FunctionSig sig;
        if (!parse_function_type(
                import.signature_ref, sig,
                "host import 'host::print' (import " +
                    std::to_string(import.import_id) + ")")) {
            return false;
        }
        if (sig.params.size() != 1) {
            return unsupported("host::print must take exactly one parameter");
        }
        TypeInfo ret;
        TypeInfo param;
        if (!type_info(sig.return_type, ret) ||
            !type_info(sig.params[0], param)) {
            return false;
        }
        if (!(ret.cat == Cat::Int && ret.bits == 32 && !ret.is_unsigned) ||
            !(param.cat == Cat::Int && param.bits == 32 &&
              !param.is_unsigned)) {
            return unsupported("host::print must have the signature "
                               "int print(int); host print remains integer/"
                               "bool-only and floating-point print signatures "
                               "are rejected by AOT stage 2A");
        }
        ImportInfo info;
        info.id = import.import_id;
        info.param_count = 1;
        info.return_type = sig.return_type;
        info.param_type = sig.params[0];
        import_infos_.emplace(import.import_id, info);
    }
    return true;
}

bool Generator::value_type(U64 type_id, TypeInfo& out,
                           const std::string& context, const char* role,
                           bool allow_void) {
    if (type_id == 0) {
        if (allow_void) {
            out = TypeInfo{};
            out.cat = Cat::Void;
            out.text = "void";
            return true;
        }
        return malformed(context + ": " + role + " has no type id");
    }
    if (!type_info(type_id, out)) return false;
    if (out.cat == Cat::Void) {
        if (allow_void) return true;
        return unsupported(context + ": void is not a value " + std::string(role) +
                           " type");
    }
    // Function values (Function/Method records, pointers/references to them
    // and nominal aliases over them) are stage-2C 8-byte native code
    // addresses.  Method types and pointers to Method records stay rejected:
    // methods, virtual dispatch and inheritance are outside the M0 AOT
    // surface.
    if (out.function_is_method) {
        return unsupported(context + ": method/function-pointer-to-method " +
                           std::string(role) +
                           " types are not supported by AOT stage 2C (methods, "
                           "CALL_METHOD and virtual/inheritance dispatch are "
                           "rejected)");
    }
    if (out.cat == Cat::Opaque) {
        return unsupported(context + ": " + std::string(role) + " type id " +
                           std::to_string(type_id) +
                           " is an opaque never-completed type with no "
                           "layout/value representation");
    }
    if (out.cat == Cat::Other) {
        return unsupported(context + ": " + std::string(role) + " type id " +
                           std::to_string(type_id) + " (" + out.text +
                           ") is not supported by AOT stage 2C");
    }
    return true;
}

// Structural D17 value-type equivalence (the D37 VM erases aggregate type
// identity to a byte size and reference/pointer identity to an 8-byte
// address; const qualification is carried by separate TypeTable records but
// must not break assignment/argument compatibility).  Function values compare
// by signature: the same Function record is always equivalent, separate records
// are equivalent when their return and parameter types are equivalent.  The
// depth bound stops a recursive function type from looping.
bool Generator::equivalent_value_types(const TypeInfo& a, const TypeInfo& b) {
    return equivalent_value_types_depth(a, b, 0);
}

bool Generator::equivalent_value_types_depth(const TypeInfo& a,
                                             const TypeInfo& b,
                                             unsigned depth) {
    if (depth > 48) return false;
    if (a.cat == Cat::Opaque || b.cat == Cat::Opaque) {
        // Same D17 opaque record (same never-completed type) agrees; the
        // pointer/reference handles are still 8-byte addresses.
        return a.cat == Cat::Opaque && b.cat == Cat::Opaque &&
               a.opaque_id == b.opaque_id;
    }
    if (a.cat == Cat::Function || b.cat == Cat::Function) {
        if (a.cat != Cat::Function || b.cat != Cat::Function) return false;
        if (a.function_record == 0 || b.function_record == 0) return false;
        if (a.function_record == b.function_record) return true;
        return equivalent_function_records(a.function_record,
                                           b.function_record, depth + 1);
    }
    if (a.cat == Cat::Aggregate || b.cat == Cat::Aggregate) {
        return a.cat == Cat::Aggregate && b.cat == Cat::Aggregate &&
               a.size == b.size;
    }
    if (is_address_cat(a.cat) || is_address_cat(b.cat)) {
        if (!is_address_cat(a.cat) || !is_address_cat(b.cat)) return false;
        TypeInfo first;
        TypeInfo second;
        if (!type_info(a.pointee, first) || !type_info(b.pointee, second)) {
            return false;
        }
        return equivalent_value_types_depth(first, second, depth + 1);
    }
    return same_value_type(a, b);
}

bool Generator::equivalent_type_ids(U64 a, U64 b) {
    return equivalent_type_ids_depth(a, b, 0);
}

bool Generator::equivalent_type_ids_depth(U64 a, U64 b, unsigned depth) {
    if (a == b) return true;
    if (depth > 48) return false;
    TypeInfo first;
    TypeInfo second;
    if (!type_info(a, first) || !type_info(b, second)) return false;
    return equivalent_value_types_depth(first, second, depth + 1);
}

bool Generator::raw_function_signature(U64 record_id, U64& return_type,
                                       std::vector<U64>& params) const {
    auto found = type_by_id_.find(record_id);
    if (found == type_by_id_.end()) return false;
    const rcif::TypeRecord& record = *found->second;
    if (record.kind != rcif::TypeKind::Function) return false;
    bool have_return = false;
    for (const rcif::TypeItem& item : record.items) {
        if (item.role == rcif::TypeItemRole::Return) {
            if (have_return) return false;
            have_return = true;
            return_type = item.type_id;
        } else if (item.role == rcif::TypeItemRole::Parameter) {
            if (item.type_id == 0) return false;
            params.push_back(item.type_id);
        } else {
            return false;
        }
    }
    return have_return;
}

bool Generator::equivalent_function_records(U64 left_record,
                                            U64 right_record,
                                            unsigned depth) {
    if (left_record == right_record) return true;
    if (depth > 48) return false;
    U64 left_return = 0;
    U64 right_return = 0;
    std::vector<U64> left_params;
    std::vector<U64> right_params;
    if (!raw_function_signature(left_record, left_return, left_params) ||
        !raw_function_signature(right_record, right_return, right_params)) {
        return false;
    }
    if (left_params.size() != right_params.size()) return false;
    auto return_is_void = [&](U64 type_id, bool& resolved) -> bool {
        resolved = true;
        if (type_id == 0) return true;
        TypeInfo info;
        if (!type_info(type_id, info)) {
            resolved = false;
            return false;
        }
        return info.cat == Cat::Void;
    };
    bool left_resolved = false;
    bool right_resolved = false;
    const bool left_void = return_is_void(left_return, left_resolved);
    const bool right_void = return_is_void(right_return, right_resolved);
    if (!left_resolved || !right_resolved) return false;
    if (left_void != right_void) return false;
    if (!left_void &&
        !equivalent_type_ids_depth(left_return, right_return, depth)) {
        return false;
    }
    for (std::size_t i = 0; i < left_params.size(); ++i) {
        if (!equivalent_type_ids_depth(left_params[i], right_params[i],
                                       depth)) {
            return false;
        }
    }
    return true;
}

// Canonical AOT slot bits for a scalar constant under a stage-2A target type.
// The conversions mirror the D37 VM's PUSH_CONST/initial_global_value rules:
// F64 constants use the target float/double representation (F32 is rounded
// through single precision), an integer constant for a floating target is
// interpreted through the constant's declared bool/integer type (or as a
// signed 64-bit integer), and an F64 constant for a non-floating target is
// rounded to F32 first and then converted with the D37 scalar rules.
bool Generator::constant_bits_for_scalar(const rcif::Constant& constant,
                                         const TypeInfo& target,
                                         const std::string& context,
                                         const std::string& subject,
                                         U64& out_bits) {
    switch (constant.kind) {
    case rcif::ConstKind::Null:
        out_bits = 0;
        return true;
    case rcif::ConstKind::I64:
    case rcif::ConstKind::U64: {
        const U64 raw = constant.kind == rcif::ConstKind::I64
                            ? static_cast<U64>(constant.i64_value)
                            : constant.u64_value;
        if (target.cat == Cat::Bool) {
            out_bits = raw != 0 ? 1 : 0;
            return true;
        }
        if (target.cat == Cat::Int) {
            out_bits = normalize_int_bits(target, raw);
            return true;
        }
        if (target.cat == Cat::Float) {
            TypeInfo source;
            bool have_source = false;
            if (constant.type_ref != 0) {
                if (!type_info(constant.type_ref, source)) return false;
                have_source = source.cat == Cat::Bool || source.cat == Cat::Int;
            }
            double value = 0.0;
            if (have_source && source.cat == Cat::Bool) {
                value = raw != 0 ? 1.0 : 0.0;
            } else {
                const U64 normalized =
                    have_source ? normalize_int_bits(source, raw) : raw;
                if (have_source && source.is_unsigned) {
                    // M11: unsigned long values above INT64_MAX stay positive.
                    value = static_cast<double>(normalized);
                } else {
                    value = static_cast<double>(
                        static_cast<std::int64_t>(normalized));
                }
            }
            out_bits = target.bits == 32 ? canonical_f32_bits(value)
                                         : bits_from_double(value);
            return true;
        }
        return unsupported(context + ": " + subject +
                           " integer CONST cannot target " + target.text +
                           " (only a null/zero constant is representable for "
                           "pointer or aggregate targets)");
    }
    case rcif::ConstKind::F64: {
        const double value = constant.f64_value;
        if (target.cat == Cat::Float) {
            out_bits = target.bits == 32 ? canonical_f32_bits(value)
                                         : bits_from_double(value);
            return true;
        }
        // The D37 VM rounds an F64 constant to F32 before converting it to a
        // non-floating target.
        const U64 rounded = canonical_f32_bits(value);
        if (target.cat == Cat::Bool) {
            out_bits = double_from_bits(rounded) != 0.0 ? 1 : 0;
            return true;
        }
        if (target.cat == Cat::Int) {
            const double number = double_from_bits(rounded);
            // M10: honor the target integer type's own range, including
            // unsigned targets and unsigned long.
            const unsigned width = target.bits == 0 ? 64u : target.bits;
            bool in_range = std::isfinite(number);
            if (in_range && target.is_unsigned) {
                in_range = number >= 0.0 &&
                           number < std::ldexp(1.0, static_cast<int>(width));
            } else if (in_range) {
                const double bound =
                    std::ldexp(1.0, static_cast<int>(width - 1));
                in_range = number >= -bound && number < bound;
            }
            if (!in_range) {
                return unsupported(context + ": " + subject +
                                   " floating-point CONST cannot be converted "
                                   "to " +
                                   target.text + " (out of range)");
            }
            const U64 bits = target.is_unsigned
                                 ? static_cast<U64>(number)
                                 : static_cast<U64>(
                                       static_cast<std::int64_t>(number));
            out_bits = normalize_int_bits(target, bits);
            return true;
        }
        return unsupported(context + ": " + subject + " F64 CONST cannot target " +
                           target.text);
    }
    case rcif::ConstKind::String:
    case rcif::ConstKind::Bytes:
    case rcif::ConstKind::TypeRef:
        return unsupported(context + ": " + subject +
                           " uses a string/bytes/type-ref CONST, which AOT "
                           "stage 2B does not support");
    default:
        return malformed(context + ": " + subject +
                         " uses an unknown CONST kind " +
                         std::to_string(static_cast<unsigned>(constant.kind)));
    }
}

bool Generator::parse_function_type(U64 type_id, FunctionSig& out,
                                    const std::string& context) {
    if (type_id == 0) {
        return malformed(context + ": function type id is 0");
    }
    auto found = type_by_id_.find(type_id);
    if (found == type_by_id_.end()) {
        return malformed(context + ": function signature type id " +
                         std::to_string(type_id) + " is not in TYPES");
    }
    const rcif::TypeRecord& record = *found->second;
    if (record.kind == rcif::TypeKind::Method) {
        return unsupported(context +
                           ": method signatures are not supported by AOT "
                           "stage 2B (methods are stage 2C)");
    }
    if (record.kind != rcif::TypeKind::Function) {
        return malformed(context + ": type id " + std::to_string(type_id) +
                         " is not a Function type record");
    }
    bool have_return = false;
    for (const rcif::TypeItem& item : record.items) {
        if (item.role == rcif::TypeItemRole::Return) {
            if (have_return) {
                return malformed(context + ": Function type has multiple "
                                            "Return items");
            }
            have_return = true;
            if (item.type_id == 0) {
                out.return_type = 0;
                out.effective_return = 0;
                continue;
            }
            TypeInfo info;
            if (!value_type(item.type_id, info, context, "return", true)) {
                return false;
            }
            out.return_type = item.type_id;
            if (info.cat == Cat::Void) {
                out.effective_return = item.type_id;
            } else if (info.cat == Cat::RvalueReference) {
                // Rvalue-reference returns are value returns of the target
                // type in M0 (the RET instruction carries the target type).
                TypeInfo target;
                if (!value_type(info.pointee, target,
                                context + ": rvalue-reference return target",
                                "return target", false)) {
                    return false;
                }
                out.effective_return = info.pointee;
            } else {
                out.effective_return = item.type_id;
            }
            continue;
        }
        if (item.role == rcif::TypeItemRole::Parameter) {
            if (item.type_id == 0) {
                return malformed(context + ": Parameter item has no type");
            }
            TypeInfo info;
            if (!value_type(item.type_id, info, context, "parameter", false)) {
                return false;
            }
            out.params.push_back(item.type_id);
            continue;
        }
        return unsupported(context +
                           ": Function type contains a type item (role " +
                           std::to_string(
                               static_cast<unsigned>(item.role)) +
                           ") which AOT stage 2B does not support");
    }
    if (!have_return) {
        return malformed(context + ": Function type has no Return item");
    }
    return true;
}

// Compares two parsed function signatures on the effective return value (an
// rvalue-reference return is its target value, a lvalue-reference return is
// the Reference record) and the declared parameters.  Used by LOAD_FUNC to
// make sure the address loaded as a function value has the signature its
// static Function/Pointer(Function) type claims, so CALL_INDIRECT can rely on
// the type-derived static signature.
bool Generator::function_signatures_match(const FunctionSig& left,
                                          const FunctionSig& right) {
    if (left.params.size() != right.params.size()) return false;
    auto return_void = [&](U64 type_id, bool& resolved) -> bool {
        resolved = true;
        if (type_id == 0) return true;
        TypeInfo info;
        if (!type_info(type_id, info)) {
            resolved = false;
            return false;
        }
        return info.cat == Cat::Void;
    };
    bool left_resolved = false;
    bool right_resolved = false;
    const bool left_void =
        return_void(left.effective_return, left_resolved);
    const bool right_void =
        return_void(right.effective_return, right_resolved);
    if (!left_resolved || !right_resolved) return false;
    if (left_void != right_void) return false;
    if (!left_void &&
        !equivalent_type_ids(left.effective_return, right.effective_return)) {
        return false;
    }
    for (std::size_t i = 0; i < left.params.size(); ++i) {
        if (!equivalent_type_ids(left.params[i], right.params[i])) return false;
    }
    return true;
}

bool Generator::prepare_functions() {
    std::unordered_set<U64> init_refs;
    for (const rcif::Global& global : globals_.globals) {
        if (global.init_kind == rcif::GlobalInitKind::Function) {
            init_refs.insert(global.init_ref);
        }
    }
    if (init_refs.size() > 1) {
        return unsupported("the program has " +
                           std::to_string(init_refs.size()) +
                           " distinct hidden global-init functions; AOT stage 2A "
                           "supports at most one");
    }
    if (!init_refs.empty()) init_func_id_ = *init_refs.begin();

    for (const rcif::Function& function : ir_.functions) {
        // M1D-B2b: accept only the additive module-teardown flag; template
        // bodies/specialization and every other bit stay unsupported.
        const bool teardown_flag =
            (function.flags & rcif::kFunctionFlagModuleTeardown) != 0;
        if ((function.flags &
             static_cast<std::uint16_t>(
                 ~rcif::kFunctionFlagModuleTeardown)) != 0) {
            return unsupported("function " +
                               std::to_string(function.func_id) +
                               " uses D17 function flags/template bodies, which "
                               "AOT stage 2A does not support");
        }
        if (teardown_flag && function.symbol_id != 0) {
            return malformed("function " +
                             std::to_string(function.func_id) +
                             " carries the module-teardown flag but has "
                             "symbol_id " +
                             std::to_string(function.symbol_id));
        }
        if (!function.exceptions.empty()) {
            return unsupported("function " +
                               std::to_string(function.func_id) +
                               " has exception regions, which AOT stage 2A does "
                               "not support");
        }
        if (function.target_id !=
                static_cast<std::uint16_t>(rcif::TargetId::Portable) &&
            function.target_id !=
                static_cast<std::uint16_t>(rcif::TargetId::WindowsX64)) {
            return unsupported("function " +
                               std::to_string(function.func_id) +
                               " targets id " +
                               std::to_string(function.target_id) +
                               "; AOT stage 2A emits Windows x64 and supports "
                               "Portable/WindowsX64 functions only");
        }
        if (function.local_count > kMaxSlots) {
            return malformed("function " + std::to_string(function.func_id) +
                             " declares " +
                             std::to_string(function.local_count) +
                             " locals, beyond the AOT stage-2A limit");
        }

        FunctionPlan plan;
        plan.func_id = function.func_id;
        plan.symbol_id = function.symbol_id;
        plan.local_count = function.local_count;
        if (teardown_flag) {
            if (teardown_func_id_ != 0) {
                return malformed("more than one hidden module-teardown "
                                 "function (function ids " +
                                 std::to_string(teardown_func_id_) + " and " +
                                 std::to_string(function.func_id) + ")");
            }
            teardown_func_id_ = function.func_id;
            plan.hidden_teardown = true;
            plan.name = "<hidden module-teardown>";
            plan.sig.return_type = 0;
        } else if (function.symbol_id == 0) {
            if (function.func_id != init_func_id_) {
                return unsupported(
                    "function " + std::to_string(function.func_id) +
                    " has symbol_id 0 but is not the hidden global-init "
                    "function referenced by GLOBALS");
            }
            plan.hidden_init = true;
            plan.name = "<hidden global-init>";
            plan.sig.return_type = 0;
        } else {
            auto symbol_found = symbol_by_id_.find(function.symbol_id);
            if (symbol_found == symbol_by_id_.end()) {
                return malformed("function " +
                                 std::to_string(function.func_id) +
                                 " names symbol id " +
                                 std::to_string(function.symbol_id) +
                                 " which is not in SYMBOLS");
            }
            const rcif::Symbol& symbol = *symbol_found->second;
            if (symbol.kind != rcif::SymbolKind::Function) {
                return malformed("function " +
                                 std::to_string(function.func_id) +
                                 " names symbol " +
                                 std::to_string(function.symbol_id) +
                                 " which is not a Function symbol");
            }
            if (symbol.definition_ref != function.func_id) {
                return malformed("function " +
                                 std::to_string(function.func_id) +
                                 " does not match symbol " +
                                 std::to_string(function.symbol_id) +
                                 " definition_ref " +
                                 std::to_string(symbol.definition_ref));
            }
            if ((symbol.flags &
                 (rcif::kSymbolFlagTemplateMember |
                  rcif::kSymbolFlagStaticLocal | rcif::kSymbolFlagOperator |
                  rcif::kSymbolFlagMethodConst)) != 0) {
                return unsupported("function symbol " +
                                   std::to_string(function.symbol_id) +
                                   " carries template/static/method flags that "
                                   "AOT stage 2A does not support");
            }
            if (!string_at(symbol.name_ref, plan.name)) {
                return malformed("function symbol " +
                                 std::to_string(function.symbol_id) +
                                 " name_ref " +
                                 std::to_string(symbol.name_ref) +
                                 " is outside STRINGS");
            }
            if (!parse_function_type(
                    symbol.signature_ref, plan.sig,
                    "function '" + plan.name + "' (func_id " +
                        std::to_string(function.func_id) + ")")) {
                return false;
            }
        }
        if (!plans_.emplace(function.func_id, plan).second) {
            return malformed("duplicate function id " +
                             std::to_string(function.func_id));
        }
    }

    if (init_func_id_ != 0) {
        auto found = plans_.find(init_func_id_);
        if (found == plans_.end()) {
            return malformed("GLOBALS references hidden global-init function id " +
                             std::to_string(init_func_id_) +
                             " which is not in IR");
        }
        if (!found->second.hidden_init) {
            return unsupported("the global-init function referenced by GLOBALS "
                               "(function id " +
                               std::to_string(init_func_id_) +
                               ") is not the hidden symbol-less init function");
        }
    }
    return true;
}

bool Generator::prepare_globals() {
    for (const rcif::Global& global : globals_.globals) {
        if (global.flags != 0) {
            return unsupported("global " + std::to_string(global.global_id) +
                               " has static-local/thread-local/init-guard flags "
                               "(0x" + hex64(global.flags) +
                               "), which AOT stage 2B does not support");
        }
        auto symbol_found = symbol_by_id_.find(global.symbol_id);
        if (symbol_found == symbol_by_id_.end()) {
            return malformed("global " + std::to_string(global.global_id) +
                             " names symbol id " +
                             std::to_string(global.symbol_id) +
                             " which is not in SYMBOLS");
        }
        const rcif::Symbol& symbol = *symbol_found->second;
        if (symbol.kind != rcif::SymbolKind::Global) {
            return malformed("global " + std::to_string(global.global_id) +
                             " names symbol " +
                             std::to_string(global.symbol_id) +
                             " which is not a Global symbol");
        }
        if (symbol.definition_ref != global.global_id) {
            return malformed("global " + std::to_string(global.global_id) +
                             " does not match symbol " +
                             std::to_string(global.symbol_id) +
                             " definition_ref " +
                             std::to_string(symbol.definition_ref));
        }
        if ((symbol.flags &
             (rcif::kSymbolFlagThreadLocal | rcif::kSymbolFlagStaticLocal |
              rcif::kSymbolFlagTemplateMember | rcif::kSymbolFlagOperator |
              rcif::kSymbolFlagMethodConst)) != 0) {
            return unsupported("global symbol " +
                               std::to_string(global.symbol_id) +
                               " carries thread-local/static/template/method "
                               "flags that AOT stage 2A does not support");
        }
        std::string name;
        if (!string_at(symbol.name_ref, name)) {
            return malformed("global symbol " +
                             std::to_string(global.symbol_id) + " name_ref " +
                             std::to_string(symbol.name_ref) +
                             " is outside STRINGS");
        }
        GlobalPlan plan;
        plan.record = &global;
        plan.symbol = &symbol;
        plan.name = name;
        if (!value_type(global.type_id, plan.type,
                        "global '" + name + "' (global_id " +
                            std::to_string(global.global_id) + ")",
                        "global", false)) {
            return false;
        }
        plan.size = memory_size_of(plan.type);
        plan.align = memory_align_of(plan.type);
        if (plan.size == 0) {
            return unsupported("global '" + name +
                               "' has a zero-byte value type");
        }
        switch (global.init_kind) {
        case rcif::GlobalInitKind::Zero:
            break;
        case rcif::GlobalInitKind::Const: {
            const rcif::Constant* constant = find_constant(global.init_ref);
            if (constant == nullptr) {
                return malformed("global '" + name + "' init_ref " +
                                 std::to_string(global.init_ref) +
                                 " is not in CONST");
            }
            U64 bits = 0;
            if (!constant_bits_for_scalar(
                    *constant, plan.type,
                    "global '" + name + "' (global_id " +
                        std::to_string(global.global_id) + ")",
                    "initializer", bits)) {
                return false;
            }
            if (constant->type_ref != 0) {
                TypeInfo const_type;
                if (!type_info(constant->type_ref, const_type)) return false;
                if (!equivalent_value_types(const_type, plan.type)) {
                    return malformed("global '" + name +
                                     "' CONST type does not match the global's "
                                     "type");
                }
            }
            plan.init_bits = bits;
            break;
        }
        case rcif::GlobalInitKind::Function:
            if (init_func_id_ == 0 || global.init_ref != init_func_id_) {
                return malformed("global '" + name + "' init_kind Function "
                                 "init_ref " +
                                 std::to_string(global.init_ref) +
                                 " does not match the hidden global-init "
                                 "function");
            }
            {
                auto init_plan = plans_.find(init_func_id_);
                if (init_plan == plans_.end() || !init_plan->second.hidden_init) {
                    return unsupported("global '" + name +
                                       "' is initialized by a function that is "
                                       "not the hidden symbol-less init "
                                       "function");
                }
            }
            break;
        default:
            return malformed("global '" + name + "' has unknown init_kind " +
                             std::to_string(static_cast<unsigned>(
                                 global.init_kind)));
        }
        if (!global_of_symbol_.emplace(global.symbol_id, global.global_id)
                 .second) {
            return malformed("two Global records share symbol id " +
                             std::to_string(global.symbol_id));
        }
        if (!global_plans_.emplace(global.global_id, plan).second) {
            return malformed("duplicate global id " +
                             std::to_string(global.global_id));
        }
    }

    // Every Global symbol must resolve to its Global record.
    for (const rcif::Symbol& symbol : symbols_.symbols) {
        if (symbol.kind != rcif::SymbolKind::Global) continue;
        auto found = global_by_id_.find(symbol.definition_ref);
        if (found == global_by_id_.end()) {
            return malformed("Global symbol " +
                             std::to_string(symbol.symbol_id) +
                             " definition_ref " +
                             std::to_string(symbol.definition_ref) +
                             " is not in GLOBALS");
        }
        if (found->second->symbol_id != symbol.symbol_id) {
            return malformed("Global symbol " +
                             std::to_string(symbol.symbol_id) +
                             " does not match its GLOBALS record");
        }
    }
    return true;
}

bool Generator::prepare_symbols() {
    for (const rcif::Symbol& symbol : symbols_.symbols) {
        if (symbol.kind == rcif::SymbolKind::Global) continue;
        if (symbol.kind != rcif::SymbolKind::Function) {
            return unsupported("symbol " + std::to_string(symbol.symbol_id) +
                               " has kind " +
                               std::to_string(static_cast<unsigned>(symbol.kind)) +
                               ", which AOT stage 2A does not support");
        }
        if ((symbol.flags &
             (rcif::kSymbolFlagTemplateMember | rcif::kSymbolFlagStaticLocal |
              rcif::kSymbolFlagOperator | rcif::kSymbolFlagMethodConst)) != 0) {
            return unsupported("function symbol " +
                               std::to_string(symbol.symbol_id) +
                               " carries template/static/method flags that AOT "
                               "stage 2A does not support");
        }
        auto function = function_by_id_.find(symbol.definition_ref);
        if (function == function_by_id_.end()) {
            return malformed("Function symbol " +
                             std::to_string(symbol.symbol_id) +
                             " definition_ref " +
                             std::to_string(symbol.definition_ref) +
                             " is not an IR function id");
        }
        if (function->second->symbol_id != symbol.symbol_id) {
            return malformed("Function symbol " +
                             std::to_string(symbol.symbol_id) +
                             " does not match its IR function record");
        }
        if (plans_.at(function->first).hidden_init ||
            plans_.at(function->first).hidden_teardown) {
            return malformed("Function symbol " +
                             std::to_string(symbol.symbol_id) +
                             " names a hidden init/teardown function");
        }
        std::string name;
        if (!string_at(symbol.name_ref, name)) {
            return malformed("function symbol " +
                             std::to_string(symbol.symbol_id) + " name_ref " +
                             std::to_string(symbol.name_ref) +
                             " is outside STRINGS");
        }
        if (!function_of_symbol_.emplace(symbol.symbol_id, function->first)
                 .second) {
            return unsupported("multiple target variants for function symbol " +
                               std::to_string(symbol.symbol_id) +
                               " are not supported by AOT stage 2A");
        }
    }
    return true;
}

bool Generator::prepare_entry() {
    std::vector<U64> candidates;
    for (const rcif::Symbol& symbol : symbols_.symbols) {
        if (symbol.kind != rcif::SymbolKind::Function) continue;
        std::string name;
        if (!string_at(symbol.name_ref, name)) continue;
        if (name != "main") continue;
        auto found = function_of_symbol_.find(symbol.symbol_id);
        if (found == function_of_symbol_.end()) continue;
        if (std::find(candidates.begin(), candidates.end(), found->second) ==
            candidates.end()) {
            candidates.push_back(found->second);
        }
    }
    if (candidates.empty()) {
        return unsupported("entry function 'main' is not defined; AOT stage 2A "
                           "requires a user main function");
    }
    if (candidates.size() > 1) {
        return unsupported("entry function 'main' is ambiguous (" +
                           std::to_string(candidates.size()) +
                           " definitions); AOT stage 2A needs exactly one");
    }
    main_func_id_ = candidates.front();
    FunctionPlan& plan = plans_.at(main_func_id_);
    plan.is_main = true;
    if (!plan.sig.params.empty()) {
        return unsupported("stage-2A AOT entry main() must take no parameters");
    }
    TypeInfo result;
    if (!type_info(plan.sig.return_type, result)) return false;
    if (result.cat != Cat::Int) {
        return unsupported("stage-2A AOT entry main() must return an integer "
                           "scalar type (got " +
                           result.text + ")");
    }
    return true;
}

bool Generator::prepare_frames() {
    for (const rcif::Function& function : ir_.functions) {
        auto found = plans_.find(function.func_id);
        if (found == plans_.end()) {
            return malformed("function " + std::to_string(function.func_id) +
                             " has no prepared plan");
        }
        FunctionPlan& plan = found->second;
        const std::string function_text =
            "function '" + plan.name + "' (func_id " +
            std::to_string(plan.func_id) + ")";

        plan.return_info = TypeInfo{};
        plan.return_info.cat = Cat::Void;
        plan.return_info.text = "void";
        plan.return_info.size = 0;
        plan.return_info.align = 1;
        plan.effective_return_type = plan.sig.effective_return;
        if (plan.effective_return_type != 0) {
            if (!value_type(plan.effective_return_type, plan.return_info,
                            function_text, "return", true)) {
                return false;
            }
        }
        if (plan.return_info.cat == Cat::Void) {
            plan.effective_return_type = 0;
        }
        plan.returns_aggregate = plan.return_info.cat == Cat::Aggregate;

        // Incoming argument area: [rbp+16] is the hidden aggregate-return
        // destination (when present), followed by the parameters, each
        // occupying 8 bytes or roundUp(aggregate size, 8).
        U64 cursor = 16 + (plan.returns_aggregate ? 8 : 0);
        plan.param_offsets.clear();
        plan.param_sizes.clear();
        const U64 param_count = plan.sig.params.size();
        if (param_count > plan.local_count) {
            return malformed(function_text + ": " +
                             std::to_string(param_count) +
                             " parameters exceed local_count " +
                             std::to_string(plan.local_count));
        }
        for (U64 i = 0; i < param_count; ++i) {
            TypeInfo param;
            if (!value_type(plan.sig.params[i], param, function_text,
                            "parameter", false)) {
                return false;
            }
            U64 slot = 8;
            if (param.cat == Cat::Aggregate) {
                slot = align_up(param.size, 8);
                if (slot == 0 || slot == std::numeric_limits<U64>::max()) {
                    return malformed(function_text + ": aggregate parameter " +
                                     std::to_string(i + 1) +
                                     " has an invalid size");
                }
            }
            plan.param_offsets.push_back(cursor);
            plan.param_sizes.push_back(slot);
            if (cursor > std::numeric_limits<U64>::max() - slot) {
                return malformed(function_text +
                                 ": parameter area size overflow");
            }
            cursor += slot;
        }

        plan.locals.assign(static_cast<std::size_t>(plan.local_count),
                           LocalSlotInfo{});
        auto assign_local = [&](U64 slot, const TypeInfo& type,
                                const std::string& why) -> bool {
            if (slot >= plan.locals.size()) {
                return malformed(function_text + ": " + why +
                                 " refers to local slot " +
                                 std::to_string(slot) + " outside local_count " +
                                 std::to_string(plan.local_count));
            }
            LocalSlotInfo& target = plan.locals[static_cast<std::size_t>(slot)];
            if (!target.known) {
                target.type = type;
                target.known = true;
                return true;
            }
            if (!equivalent_value_types(target.type, type)) {
                return malformed(function_text + ": " + why +
                                 " accesses local slot " +
                                 std::to_string(slot) + " as " + type.text +
                                 " but it is " + target.type.text +
                                 " (incompatible local slot type)");
            }
            return true;
        };

        // Parameters are stored into local slots 0..param_count-1 at entry.
        // A reference parameter's slot holds the target address (a
        // Pointer(target) value), not the target object.
        for (U64 i = 0; i < param_count; ++i) {
            TypeInfo param;
            if (!value_type(plan.sig.params[i], param, function_text,
                            "parameter", false)) {
                return false;
            }
            TypeInfo storage = param;
            if (param.cat == Cat::Reference ||
                param.cat == Cat::RvalueReference) {
                storage = TypeInfo{};
                storage.cat = Cat::Pointer;
                storage.pointee = param.pointee;
                storage.size = 8;
                storage.align = 8;
                storage.text = "pointer";
            }
            if (!assign_local(i, storage, "parameter binding")) return false;
        }

        // Recover every local slot's declared type from its address/load
        // instructions (RCIF1 has no local declaration table).  ADDR_LOCAL
        // also marks the slot as addressable: only those locals (plus all
        // aggregate locals) need lifetime storage beyond the native frame.
        std::vector<bool> address_taken(plan.locals.size(), false);
        for (const rcif::Block& block : function.blocks) {
            for (std::size_t index = 0; index < block.instructions.size();
                 ++index) {
                const rcif::Instruction& instruction = block.instructions[index];
                const std::string context = function_context(
                    plan, block.block_id, index, instruction.opcode);
                switch (static_cast<rcif::Opcode>(instruction.opcode)) {
                case rcif::Opcode::AddrLocal: {
                    if (instruction.operands.size() != 1 ||
                        instruction.operands[0].kind !=
                            rcif::OperandKind::Immediate) {
                        return malformed(context +
                                         ": ADDR_LOCAL expects one Immediate "
                                         "operand");
                    }
                    TypeInfo pointer;
                    if (!value_type(instruction.type_ref, pointer, context,
                                    "ADDR_LOCAL result", false)) {
                        return false;
                    }
                    if (!is_address_cat(pointer.cat)) {
                        return malformed(context + ": ADDR_LOCAL type " +
                                         pointer.text +
                                         " is not a pointer type");
                    }
                    TypeInfo pointee;
                    if (!type_info(pointer.pointee, pointee)) return false;
                    if (!assign_local(instruction.operands[0].value, pointee,
                                      "ADDR_LOCAL")) {
                        return false;
                    }
                    address_taken[static_cast<std::size_t>(
                        instruction.operands[0].value)] = true;
                    break;
                }
                case rcif::Opcode::Local: {
                    if (instruction.operands.size() != 1 ||
                        instruction.operands[0].kind !=
                            rcif::OperandKind::Immediate) {
                        return malformed(context +
                                         ": LOCAL expects one Immediate "
                                         "operand");
                    }
                    TypeInfo value;
                    if (!value_type(instruction.type_ref, value, context,
                                    "LOCAL value", false)) {
                        return false;
                    }
                    if (!assign_local(instruction.operands[0].value, value,
                                      "LOCAL")) {
                        return false;
                    }
                    break;
                }
                default:
                    break;
                }
            }
        }

        // Lay out local storage.  Non-addressable scalar locals stay inline
        // on the native stack (address = rbp - disp).  Addressable locals
        // (ADDR_LOCAL) and every aggregate local instead get an object in a
        // per-activation heap block; their stack slot is an 8-byte pointer to
        // that object.  The heap block is allocated and zeroed at entry and is
        // retained for the life of the program, so a pointer/reference
        // returned to a caller never dangles (M0 shared-cell lifetime).
        U64 local_cursor = 0;
        U64 heap_cursor = 0;
        for (std::size_t i = 0; i < plan.locals.size(); ++i) {
            LocalSlotInfo& local = plan.locals[i];
            if (!local.known) {
                local.type = TypeInfo{};
                local.type.cat = Cat::Int;
                local.type.bits = 64;
                local.type.size = 8;
                local.type.align = 8;
                local.type.text = "untyped local";
            }
            const U64 size = memory_size_of(local.type);
            if (size == 0) {
                return unsupported(function_text +
                                   ": a local has a zero-size value type");
            }
            U64 alignment = memory_align_of(local.type);
            if (alignment == 0) alignment = 1;
            if (alignment > 16) alignment = 16;
            local.size = size;
            local.align = alignment;
            local.heap = address_taken[i] || local.type.cat == Cat::Aggregate;
            if (local.heap) {
                heap_cursor = align_up(heap_cursor, alignment);
                if (heap_cursor == std::numeric_limits<U64>::max() ||
                    size > std::numeric_limits<U64>::max() - heap_cursor) {
                    return malformed(function_text +
                                     ": local heap storage layout overflow");
                }
                local.heap_offset = heap_cursor;
                heap_cursor += size;
            }
            const U64 stack_size = local.heap ? 8 : size;
            const U64 stack_align = local.heap ? 8 : alignment;
            local_cursor = align_up(local_cursor, stack_align);
            if (local_cursor == std::numeric_limits<U64>::max() ||
                stack_size > std::numeric_limits<U64>::max() - local_cursor) {
                return malformed(function_text +
                                 ": local storage layout overflow");
            }
            local_cursor += stack_size;
            local.disp = local_cursor;
        }
        plan.local_bytes = local_cursor;
        plan.heap_bytes = heap_cursor;
        if (plan.local_bytes > kMaxFrameBytes ||
            plan.heap_bytes > kMaxFrameBytes) {
            return malformed(function_text +
                             ": local storage exceeds the AOT frame limit");
        }
    }
    return true;
}

bool Generator::type_info(U64 type_id, TypeInfo& out) {
    if (type_id == 0) {
        out = TypeInfo{};
        out.cat = Cat::Void;
        out.text = "void";
        return true;
    }
    auto cached = type_cache_.find(type_id);
    if (cached != type_cache_.end()) {
        out = cached->second;
        return true;
    }
    auto found = type_by_id_.find(type_id);
    if (found == type_by_id_.end()) {
        return malformed("type id " + std::to_string(type_id) +
                         " is not in the D17 TYPES table");
    }
    if (!type_visiting_.insert(type_id).second) {
        return malformed("type id " + std::to_string(type_id) +
                         " participates in a by-value type cycle");
    }
    const rcif::TypeRecord& record = *found->second;
    auto cleanup = [&]() { type_visiting_.erase(type_id); };
    auto bad = [&](const std::string& message) -> bool {
        cleanup();
        return malformed(message);
    };
    auto uns = [&](const std::string& message) -> bool {
        cleanup();
        return unsupported(message);
    };
    auto nested = [&](U64 child_id, TypeInfo& child) -> bool {
        if (!type_info(child_id, child)) {
            cleanup();
            return false;
        }
        return true;
    };
    // A pointer/reference (or nominal alias) is a function value when the
    // pointee chain reaches a Function/Method record.  Walked without laying
    // the pointee out, so a struct containing a pointer to itself does not
    // look like a cycle.  The reached Function/Method record supplies the
    // static signature CALL_INDIRECT uses.
    auto find_function_record = [&](U64 target, U64& record_id,
                                    bool& is_method) -> bool {
        for (int depth = 0; depth < 64 && target != 0; ++depth) {
            auto record_it = type_by_id_.find(target);
            if (record_it == type_by_id_.end()) return false;
            const rcif::TypeRecord& child = *record_it->second;
            switch (child.kind) {
            case rcif::TypeKind::Function:
            case rcif::TypeKind::Method:
                record_id = target;
                is_method = child.kind == rcif::TypeKind::Method;
                return true;
            case rcif::TypeKind::Nominal:
            case rcif::TypeKind::Pointer:
            case rcif::TypeKind::Reference:
            case rcif::TypeKind::RvalueReference:
                target = child.base_type_id;
                break;
            default:
                return false;
            }
        }
        return false;
    };

    TypeInfo info;
    switch (record.kind) {
    case rcif::TypeKind::Void:
        info.cat = Cat::Void;
        info.text = "void";
        info.size = 0;
        info.align = 1;
        break;
    case rcif::TypeKind::Bool:
        info.cat = Cat::Bool;
        info.bits = 1;
        info.text = "bool";
        info.size = 1;
        info.align = 1;
        break;
    case rcif::TypeKind::Char:
        info.cat = Cat::Int;
        info.bits = 8;
        info.is_unsigned = (record.flags & rcif::kTypeFlagUnsigned) != 0;
        info.text = info.is_unsigned ? "unsigned char" : "signed char";
        info.size = 1;
        info.align = 1;
        break;
    case rcif::TypeKind::Short:
        info.cat = Cat::Int;
        info.bits = 16;
        info.is_unsigned = (record.flags & rcif::kTypeFlagUnsigned) != 0;
        info.text = info.is_unsigned ? "unsigned short" : "short";
        info.size = 2;
        info.align = 2;
        break;
    case rcif::TypeKind::Int:
        info.cat = Cat::Int;
        info.bits = 32;
        info.is_unsigned = (record.flags & rcif::kTypeFlagUnsigned) != 0;
        info.text = info.is_unsigned ? "unsigned int" : "int";
        info.size = 4;
        info.align = 4;
        break;
    case rcif::TypeKind::Long:
        info.cat = Cat::Int;
        info.bits = 64;
        info.is_unsigned = (record.flags & rcif::kTypeFlagUnsigned) != 0;
        info.text = info.is_unsigned ? "unsigned long" : "long";
        info.size = 8;
        info.align = 8;
        break;
    case rcif::TypeKind::Float:
        info.cat = Cat::Float;
        info.bits = 32;
        info.text = "float";
        info.size = 4;
        info.align = 4;
        break;
    case rcif::TypeKind::Double:
        info.cat = Cat::Float;
        info.bits = 64;
        info.text = "double";
        info.size = 8;
        info.align = 8;
        break;
    case rcif::TypeKind::Enum: {
        if (record.base_type_id == 0) {
            info.cat = Cat::Int;
            info.bits = 32;
            info.is_unsigned = false;
            info.text = "enum";
            info.size = 4;
            info.align = 4;
            break;
        }
        TypeInfo base;
        if (!nested(record.base_type_id, base)) return false;
        if (base.cat != Cat::Int) {
            return bad("enum type id " + std::to_string(type_id) +
                       " has a non-integer base type (" + base.text + ")");
        }
        info.cat = Cat::Int;
        info.bits = base.bits;
        info.is_unsigned = base.is_unsigned;
        info.text = "enum";
        info.size = base.size;
        info.align = base.align;
        break;
    }
    case rcif::TypeKind::Nominal: {
        if (record.base_type_id == 0) {
            // M4 canonical opaque record: a never-completed named type used as
            // a pointer/reference target. No layout is invented; the opaque id
            // keeps the type identity for pointer compatibility checks.
            info.cat = Cat::Opaque;
            info.opaque_id = type_id;
            info.text = "opaque";
            info.size = 0;
            info.align = 1;
            break;
        }
        TypeInfo base;
        if (!nested(record.base_type_id, base)) return false;
        if (base.cat == Cat::Other) {
            return uns("nominal type id " + std::to_string(type_id) +
                       " has an underlying type (" + base.text +
                       ") that AOT stage 2B does not support");
        }
        info = base;
        info.text = "nominal(" + base.text + ")";
        break;
    }
    case rcif::TypeKind::Pointer:
    case rcif::TypeKind::Reference:
    case rcif::TypeKind::RvalueReference: {
        if (record.base_type_id == 0) {
            return bad("pointer/reference type id " + std::to_string(type_id) +
                       " has no pointee type");
        }
        auto base = type_by_id_.find(record.base_type_id);
        if (base == type_by_id_.end()) {
            return bad("pointer/reference type id " + std::to_string(type_id) +
                       " names pointee type id " +
                       std::to_string(record.base_type_id) +
                       " which is not in TYPES");
        }
        if (record.kind == rcif::TypeKind::Pointer) {
            info.cat = Cat::Pointer;
            info.text = "pointer";
        } else if (record.kind == rcif::TypeKind::Reference) {
            info.cat = Cat::Reference;
            info.text = "reference";
        } else {
            info.cat = Cat::RvalueReference;
            info.text = "rvalue reference";
        }
        info.pointee = record.base_type_id;
        info.size = 8;
        info.align = 8;
        U64 function_record = 0;
        bool function_is_method = false;
        info.has_function =
            find_function_record(record.base_type_id, function_record,
                                 function_is_method);
        if (info.has_function) {
            info.function_record = function_record;
            info.function_is_method = function_is_method;
        }
        if (record.kind != rcif::TypeKind::Pointer &&
            base->second->kind == rcif::TypeKind::Void) {
            return bad("reference type id " + std::to_string(type_id) +
                       " refers to void");
        }
        break;
    }
    case rcif::TypeKind::Function:
        info.cat = Cat::Function;
        info.text = "function";
        info.size = 8;
        info.align = 8;
        info.has_function = true;
        info.function_record = type_id;
        break;
    case rcif::TypeKind::Method:
        info.cat = Cat::Function;
        info.method = true;
        info.text = "method";
        info.size = 8;
        info.align = 8;
        info.has_function = true;
        info.function_record = type_id;
        info.function_is_method = true;
        break;
    case rcif::TypeKind::Struct:
    case rcif::TypeKind::Class: {
        if (record.base_type_id != 0) {
            return uns("struct/class type id " + std::to_string(type_id) +
                       " has a base type/inheritance, which AOT stage 2B does "
                       "not support");
        }
        U64 offset = 0;
        U64 max_align = 1;
        bool any_field = false;
        for (const rcif::TypeItem& item : record.items) {
            if (item.role != rcif::TypeItemRole::Field) {
                return uns("struct/class type id " + std::to_string(type_id) +
                           " carries a non-field item (role " +
                           std::to_string(static_cast<unsigned>(item.role)) +
                           "); methods/nested types are AOT stage 2C");
            }
            TypeInfo field;
            if (!nested(item.type_id, field)) return false;
            if (field.function_is_method) {
                return uns("struct/class type id " + std::to_string(type_id) +
                           " has a method-typed field; methods and virtual "
                           "dispatch are rejected by AOT stage 2C");
            }
            if (field.cat == Cat::Void) {
                return bad("struct/class type id " + std::to_string(type_id) +
                           " has a void field");
            }
            if (field.cat == Cat::Other) {
                return uns("struct/class type id " + std::to_string(type_id) +
                           " has an unsupported field type (" + field.text +
                           ")");
            }
            if (field.align == 0) {
                return bad("type id " + std::to_string(item.type_id) +
                           " has zero alignment");
            }
            const U64 aligned = align_up(offset, field.align);
            if (aligned == std::numeric_limits<U64>::max() ||
                field.size > std::numeric_limits<U64>::max() - aligned) {
                return bad("struct/class layout overflow for type id " +
                           std::to_string(type_id));
            }
            info.field_types.push_back(item.type_id);
            info.field_offsets.push_back(aligned);
            offset = aligned + field.size;
            if (field.align > max_align) max_align = field.align;
            any_field = true;
        }
        info.cat = Cat::Aggregate;
        info.is_struct = true;
        if (!any_field) {
            info.size = 1;
            info.align = 1;
        } else {
            const U64 size = align_up(offset, max_align);
            if (size == std::numeric_limits<U64>::max()) {
                return bad("struct/class layout overflow for type id " +
                           std::to_string(type_id));
            }
            info.size = size == 0 ? 1 : size;
            info.align = max_align;
        }
        info.text = record.kind == rcif::TypeKind::Struct ? "struct" : "class";
        break;
    }
    case rcif::TypeKind::Array: {
        if (record.base_type_id == 0) {
            return bad("array type id " + std::to_string(type_id) +
                       " has no element type");
        }
        if (record.array_bounds.size() != 1) {
            return uns("array type id " + std::to_string(type_id) + " has " +
                       std::to_string(record.array_bounds.size()) +
                       " dimensions; AOT stage 2B supports fixed 1D arrays only");
        }
        if (record.array_bounds[0] == 0) {
            return uns("array type id " + std::to_string(type_id) +
                       " has zero length, which AOT stage 2B does not support");
        }
        TypeInfo element;
        if (!nested(record.base_type_id, element)) return false;
        if (element.cat == Cat::Void) {
            return bad("array type id " + std::to_string(type_id) +
                       " has a void element type");
        }
        if (element.function_is_method) {
            return uns("array type id " + std::to_string(type_id) +
                       " has a method-typed element; methods and virtual "
                       "dispatch are rejected by AOT stage 2C");
        }
        if (element.cat == Cat::Reference ||
            element.cat == Cat::RvalueReference) {
            return uns("array type id " + std::to_string(type_id) +
                       " has a reference element type, which AOT stage 2B "
                       "does not support");
        }
        if (element.is_array) {
            return uns("array type id " + std::to_string(type_id) +
                       " is an array of arrays; AOT stage 2B supports fixed 1D "
                       "arrays only");
        }
        if (element.cat == Cat::Other) {
            return uns("array type id " + std::to_string(type_id) +
                       " has an unsupported element type (" + element.text +
                       ")");
        }
        const U64 count = record.array_bounds[0];
        if (element.size != 0 &&
            count > std::numeric_limits<U64>::max() / element.size) {
            return bad("array layout overflow for type id " +
                       std::to_string(type_id));
        }
        info.cat = Cat::Aggregate;
        info.is_array = true;
        info.element_type = record.base_type_id;
        info.array_count = count;
        info.size = element.size * count;
        info.align = element.align;
        info.text = "array";
        break;
    }
    case rcif::TypeKind::TypeParam:
        info.cat = Cat::Other;
        info.text = "type parameter";
        break;
    case rcif::TypeKind::Group:
        info.cat = Cat::Other;
        info.text = "type group";
        break;
    case rcif::TypeKind::Pack:
        info.cat = Cat::Other;
        info.text = "type pack";
        break;
    default:
        return uns("type id " + std::to_string(type_id) +
                   " has an unsupported type kind " +
                   std::to_string(static_cast<unsigned>(record.kind)));
    }
    cleanup();
    type_cache_.emplace(type_id, info);
    out = info;
    return true;
}

bool Generator::pointer_element_stride(const TypeInfo& pointer, U64& stride,
                                       std::string& why) {
    if (!is_address_cat(pointer.cat)) {
        why = "pointer arithmetic requires a pointer operand";
        return false;
    }
    if (pointer.pointee == 0) {
        why = "pointer operand has no pointee type";
        return false;
    }
    TypeInfo pointee;
    if (!type_info(pointer.pointee, pointee)) {
        why = "pointer arithmetic pointee cannot be laid out";
        return false;
    }
    if (pointee.cat == Cat::Void || pointee.cat == Cat::Function ||
        pointee.cat == Cat::Opaque) {
        why = "pointer arithmetic requires a complete object pointee";
        return false;
    }
    if (pointee.size == 0) {
        why = "pointer arithmetic pointee has zero size";
        return false;
    }
    stride = pointee.size;
    return true;
}

// ---------------------------------------------------------------------------
// Stack-effect validation and frame analysis
// ---------------------------------------------------------------------------

std::string Generator::function_context(const FunctionPlan& plan, U64 block_id,
                                        std::size_t instruction_index,
                                        std::uint16_t opcode) const {
    std::ostringstream text;
    text << "function '" << plan.name << "' (func_id " << plan.func_id
         << ") block " << block_id << " instruction " << instruction_index
         << " (" << opcode_name(opcode) << ")";
    return text.str();
}

bool Generator::compute_stack(const rcif::Function& function,
                              FunctionPlan& plan) {
    if (function.blocks.empty()) {
        return malformed("function '" + plan.name + "' (func_id " +
                         std::to_string(plan.func_id) + ") has no blocks");
    }
    U64 max_depth = 0;
    std::unordered_set<U64> block_ids;
    for (const rcif::Block& block : function.blocks) {
        if (!block_ids.insert(block.block_id).second) {
            return malformed("function '" + plan.name + "' has duplicate block "
                             "id " + std::to_string(block.block_id));
        }
        if (block.instructions.empty()) {
            return malformed("function '" + plan.name + "' block " +
                             std::to_string(block.block_id) + " is empty");
        }
        U64 depth = 0;
        for (std::size_t index = 0; index < block.instructions.size();
             ++index) {
            const rcif::Instruction& instruction = block.instructions[index];
            const std::string context = function_context(
                plan, block.block_id, index, instruction.opcode);
            const bool is_terminator =
                rcif::is_terminator_opcode(instruction.opcode);
            if (instruction.flags != 0) {
                return unsupported(context +
                                   ": D17 instruction flags (0x" +
                                   hex64(instruction.flags) +
                                   ") indicate checked/other semantics that "
                                   "AOT stage 2A does not implement");
            }
            if (is_terminator && index + 1 != block.instructions.size()) {
                return malformed(context +
                                 ": block terminator is not the last "
                                 "instruction");
            }
            auto need = [&](U64 count) -> bool {
                if (depth < count) {
                    return malformed(context +
                                     ": evaluation stack underflow");
                }
                return true;
            };
            switch (static_cast<rcif::Opcode>(instruction.opcode)) {
            case rcif::Opcode::Nop:
                break;
            case rcif::Opcode::Const:
            case rcif::Opcode::Arg:
            case rcif::Opcode::Local:
            case rcif::Opcode::Global:
            case rcif::Opcode::AddrLocal:
            case rcif::Opcode::AddrGlobal:
                ++depth;
                break;
            case rcif::Opcode::Load:
                if (!need(1)) return false;
                break;
            case rcif::Opcode::Store:
                if (!need(2)) return false;
                depth -= 2;
                break;
            case rcif::Opcode::AddrField:
                if (!need(1)) return false;
                break;
            case rcif::Opcode::AddrElem:
                if (!need(2)) return false;
                --depth;
                break;
            case rcif::Opcode::Add:
            case rcif::Opcode::Sub:
            case rcif::Opcode::Mul:
            case rcif::Opcode::Div:
            case rcif::Opcode::Mod:
            case rcif::Opcode::And:
            case rcif::Opcode::Or:
            case rcif::Opcode::Xor:
            case rcif::Opcode::Shl:
            case rcif::Opcode::Shr:
            case rcif::Opcode::Eq:
            case rcif::Opcode::Ne:
            case rcif::Opcode::Lt:
            case rcif::Opcode::Le:
            case rcif::Opcode::Gt:
            case rcif::Opcode::Ge:
                if (!need(2)) return false;
                --depth;
                break;
            case rcif::Opcode::Neg:
            case rcif::Opcode::Not:
            case rcif::Opcode::Lnot:
            case rcif::Opcode::Cast:
                if (!need(1)) return false;
                break;
            case rcif::Opcode::Call: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::SymbolId) {
                    return malformed(context +
                                     ": CALL expects one SymbolId operand");
                }
                auto callee =
                    function_of_symbol_.find(instruction.operands[0].value);
                if (callee == function_of_symbol_.end()) {
                    return malformed(context + ": CALL symbol " +
                                     std::to_string(
                                         instruction.operands[0].value) +
                                     " does not name a defined function");
                }
                const U64 argc =
                    plans_.at(callee->second).sig.params.size();
                if (!need(argc)) return false;
                depth -= argc;
                if (instruction.type_ref != 0) ++depth;
                break;
            }
            case rcif::Opcode::CallNative: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::ImportId) {
                    return malformed(context +
                                     ": CALL_NATIVE expects one ImportId "
                                     "operand");
                }
                auto import =
                    import_infos_.find(instruction.operands[0].value);
                if (import == import_infos_.end()) {
                    return malformed(context + ": CALL_NATIVE import " +
                                     std::to_string(
                                         instruction.operands[0].value) +
                                     " is not a supported import");
                }
                const U64 argc = import->second.param_count;
                if (!need(argc)) return false;
                depth -= argc;
                if (instruction.type_ref != 0) ++depth;
                break;
            }
            case rcif::Opcode::CallIndirect: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::Immediate) {
                    return malformed(context + ": CALL_INDIRECT expects one "
                                              "Immediate argc operand");
                }
                const U64 argc = instruction.operands[0].value;
                if (argc > kMaxSlots) {
                    return malformed(context +
                                     ": CALL_INDIRECT argc " +
                                     std::to_string(argc) +
                                     " exceeds the AOT stage-2C limit");
                }
                if (!need(argc + 1)) return false;
                depth -= argc + 1;
                if (instruction.type_ref != 0) ++depth;
                break;
            }
            case rcif::Opcode::LoadFunc: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::SymbolId) {
                    return malformed(context +
                                     ": LOAD_FUNC expects one SymbolId operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context +
                                     ": LOAD_FUNC has no result type");
                }
                ++depth;
                break;
            }
            case rcif::Opcode::Ret:
                if (instruction.type_ref != 0) {
                    if (!need(1)) return false;
                    --depth;
                }
                break;
            case rcif::Opcode::Br:
                break;
            case rcif::Opcode::CondBr:
                if (!need(1)) return false;
                --depth;
                break;
            case rcif::Opcode::Pop:
            case rcif::Opcode::Exit:
                if (!need(1)) return false;
                --depth;
                break;
            case rcif::Opcode::New:
                if (!instruction.operands.empty()) {
                    return malformed(context + ": NEW has operands");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context +
                                     ": NEW has no result pointer type");
                }
                heap_used_ = true;
                ++depth;
                break;
            case rcif::Opcode::NewArray:
                if (!instruction.operands.empty()) {
                    return malformed(context + ": NEW_ARRAY has operands");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context +
                                     ": NEW_ARRAY has no result pointer type");
                }
                if (!need(1)) return false;
                heap_used_ = true;
                // count -> first-element pointer: the depth is unchanged.
                break;
            case rcif::Opcode::Delete:
                if (!instruction.operands.empty()) {
                    return malformed(context + ": DELETE has operands");
                }
                if (!need(1)) return false;
                heap_used_ = true;
                --depth;
                break;
            case rcif::Opcode::ArrayLength:
                // M1D-B2b: pointer -> 64-bit element count; the depth is
                // unchanged and the heap registry is required.
                if (!instruction.operands.empty()) {
                    return malformed(context +
                                     ": ARRAY_LENGTH has operands");
                }
                if (instruction.type_ref == 0) {
                    return malformed(
                        context + ": ARRAY_LENGTH has no result type");
                }
                if (!need(1)) return false;
                heap_used_ = true;
                break;
            case rcif::Opcode::Unreachable:
                break;
            default:
                return unsupported(context + ": D17 opcode " +
                                   opcode_name(instruction.opcode) +
                                   " is not supported by AOT stage 2A");
            }
            if (depth > max_depth) max_depth = depth;
            if (depth > kMaxSlots) {
                return malformed(context +
                                 ": evaluation stack depth exceeds the AOT "
                                 "stage-2A limit");
            }
            if (is_terminator && depth != 0) {
                return malformed(context +
                                 ": block terminator leaves " +
                                 std::to_string(depth) +
                                 " value(s) on the evaluation stack");
            }
        }
        if (!rcif::is_terminator_opcode(block.instructions.back().opcode)) {
            return malformed("function '" + plan.name + "' block " +
                             std::to_string(block.block_id) +
                             " does not end with a terminator");
        }
    }
    plan.max_stack = max_depth;
    if (plan.local_count > kMaxSlots ||
        plan.max_stack > kMaxSlots - plan.local_count) {
        return malformed("function '" + plan.name +
                         "' frame exceeds the AOT stage-2A slot limit");
    }
    return true;
}

bool Generator::compute_all_stacks() {
    for (const rcif::Function& function : ir_.functions) {
        auto plan = plans_.find(function.func_id);
        if (plan == plans_.end()) {
            return malformed("function " + std::to_string(function.func_id) +
                             " has no prepared plan");
        }
        if (!compute_stack(function, plan->second)) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Assembly emission
// ---------------------------------------------------------------------------

std::string Generator::global_label(U64 global_id) const {
    return ".Lrc_g_" + std::to_string(global_id);
}

std::string Generator::function_label(U64 func_id) const {
    return ".Lrc_fn_" + std::to_string(func_id);
}

bool Generator::global_for_symbol(U64 symbol_id, U64& global_id,
                                  std::string& context) const {
    auto found = global_of_symbol_.find(symbol_id);
    if (found == global_of_symbol_.end()) {
        context = "symbol id " + std::to_string(symbol_id) +
                  " is not a Global symbol";
        return false;
    }
    global_id = found->second;
    return true;
}

bool Generator::emit_function(const rcif::Function& function,
                              const FunctionPlan& plan, std::string& out) {
    const U64 locals_total = plan.local_bytes;
    const U64 eval_base = align_up(locals_total, 8);

    std::ostringstream body;
    auto line = [&](const std::string& text) {
        body << "    " << text << "\n";
    };
    auto label = [&](const std::string& text) { body << text << ":\n"; };
    auto mem_of_disp = [](U64 disp) {
        return "[rbp - " + std::to_string(disp) + "]";
    };

    // Scalar values live on the evaluation stack in their canonical 8-byte
    // slot form (sign/zero-extended integers, canonical double bits for
    // float/double, raw address for pointers and references).  Memory holds
    // the D17 native layout: bool/char 1, short 2, int 4, long 8, float is a
    // 4-byte IEEE single, double 8, pointers/references 8, aggregates their
    // computed byte layout.
    auto emit_normalize = [&](const TypeInfo& info) {
        if (info.cat == Cat::Bool) {
            line("test rax, rax");
            line("setne al");
            line("movzx eax, al");
        } else if (info.cat == Cat::Int) {
            if (info.bits == 8) {
                line(info.is_unsigned ? "movzx eax, al" : "movsx rax, al");
            } else if (info.bits == 16) {
                line(info.is_unsigned ? "movzx eax, ax" : "movsx rax, ax");
            } else if (info.bits == 32) {
                line(info.is_unsigned ? "mov eax, eax" : "movsxd rax, eax");
            }
        }
    };
    auto emit_load_mem = [&](const std::string& mem, const TypeInfo& info) {
        if (info.cat == Cat::Bool) {
            line("movzx eax, byte ptr " + mem);
            line("test rax, rax");
            line("setne al");
            line("movzx eax, al");
        } else if (info.cat == Cat::Int) {
            switch (info.bits) {
            case 8:
                line(info.is_unsigned ? "movzx eax, byte ptr " + mem
                                      : "movsx rax, byte ptr " + mem);
                break;
            case 16:
                line(info.is_unsigned ? "movzx eax, word ptr " + mem
                                      : "movsx rax, word ptr " + mem);
                break;
            case 32:
                line(info.is_unsigned ? "mov eax, dword ptr " + mem
                                      : "movsxd rax, dword ptr " + mem);
                break;
            case 64:
                line("mov rax, qword ptr " + mem);
                break;
            default:
                break;
            }
        } else if (info.cat == Cat::Float) {
            if (info.bits == 32) {
                // 4-byte IEEE single in memory, canonical double slot form on
                // the evaluation stack.
                line("movss xmm0, dword ptr " + mem);
                line("cvtss2sd xmm0, xmm0");
                line("movq rax, xmm0");
            } else {
                line("movq rax, qword ptr " + mem);
            }
        } else {
            line("mov rax, qword ptr " + mem);
        }
    };
    auto emit_store_mem = [&](const std::string& mem, const TypeInfo& info) {
        if (info.cat == Cat::Bool) {
            line("mov byte ptr " + mem + ", al");
        } else if (info.cat == Cat::Int) {
            switch (info.bits) {
            case 8:
                line("mov byte ptr " + mem + ", al");
                break;
            case 16:
                line("mov word ptr " + mem + ", ax");
                break;
            case 32:
                line("mov dword ptr " + mem + ", eax");
                break;
            default:
                line("mov qword ptr " + mem + ", rax");
                break;
            }
        } else if (info.cat == Cat::Float) {
            if (info.bits == 32) {
                line("movq xmm0, rax");
                line("cvtsd2ss xmm0, xmm0");
                line("movss dword ptr " + mem + ", xmm0");
            } else {
                line("mov qword ptr " + mem + ", rax");
            }
        } else {
            line("mov qword ptr " + mem + ", rax");
        }
    };
    auto emit_null_check = [&](const std::string& reg,
                               const std::string& target) {
        line("test " + reg + ", " + reg);
        line("jz " + target);
    };

    std::vector<StackValue> stack;
    U64 eval_top = 0;
    U64 max_eval = 0;
    U64 trap_counter = 0;
    const U64 fn_number = plan.func_id;

    // Allocation in the evaluation-stack area of the frame.  The area is
    // managed as a bump stack: every pushed value owns [rbp-disp,
    // rbp-disp+slot).  Blocks always start with an empty evaluation stack, so
    // restoring eval_top on pop is sufficient.
    auto allocate = [&](U64 bytes, const TypeInfo& info) {
        StackValue v;
        v.info = info;
        v.bytes = bytes;
        const U64 base = align_up(eval_top, 8);
        U64 slot = align_up(bytes, 8);
        if (slot == 0) slot = 8;
        v.base_off = base;
        v.slot = slot;
        v.disp = eval_base + base + slot;
        eval_top = base + slot;
        if (eval_top > max_eval) max_eval = eval_top;
        return v;
    };
    auto push_rax = [&](U64 type_id, const TypeInfo& info) {
        StackValue v = allocate(8, info);
        v.type_id = type_id;
        v.bytes = 8;
        line("mov qword ptr " + mem_of_disp(v.disp) + ", rax");
        stack.push_back(v);
    };

    for (const rcif::Block& block : function.blocks) {
        label(function_label(plan.func_id) + "_b" +
              std::to_string(block.block_id));
        if (!stack.empty()) {
            return malformed("function '" + plan.name +
                             "' evaluation stack crosses a block boundary");
        }
        eval_top = 0;
        for (std::size_t index = 0; index < block.instructions.size();
             ++index) {
            const rcif::Instruction& instruction = block.instructions[index];
            const std::string context = function_context(
                plan, block.block_id, index, instruction.opcode);
            auto pop_value = [&](StackValue& result) -> bool {
                if (stack.empty()) {
                    return malformed(context +
                                     ": evaluation stack underflow");
                }
                result = stack.back();
                stack.pop_back();
                eval_top = result.base_off;
                return true;
            };
            switch (static_cast<rcif::Opcode>(instruction.opcode)) {
            case rcif::Opcode::Nop: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": NOP has operands");
                }
                if (instruction.type_ref != 0) {
                    return malformed(context + ": NOP has a type");
                }
                break;
            }
            case rcif::Opcode::Const: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::ConstId) {
                    return malformed(context +
                                     ": CONST expects one ConstId operand");
                }
                const rcif::Constant* constant =
                    find_constant(instruction.operands[0].value);
                if (constant == nullptr) {
                    return malformed(context + ": constant id " +
                                     std::to_string(
                                         instruction.operands[0].value) +
                                     " is not in CONST");
                }
                if (instruction.type_ref != 0 && constant->type_ref != 0 &&
                    !equivalent_type_ids(instruction.type_ref,
                                         constant->type_ref)) {
                    return malformed(context + ": CONST type_ref " +
                                     std::to_string(instruction.type_ref) +
                                     " disagrees with the constant's type_ref " +
                                     std::to_string(constant->type_ref));
                }
                const U64 type_id = instruction.type_ref != 0
                                        ? instruction.type_ref
                                        : constant->type_ref;
                if (type_id == 0) {
                    return malformed(context + ": CONST has no value type");
                }
                TypeInfo info;
                if (!value_type(type_id, info, context, "CONST value", false)) {
                    return false;
                }
                if (info.cat == Cat::Aggregate) {
                    if (constant->kind != rcif::ConstKind::Null) {
                        return unsupported(
                            context +
                            ": aggregate CONST values other than the null/zero "
                            "aggregate are not supported by AOT stage 2B");
                    }
                    StackValue v = allocate(info.size, info);
                    v.type_id = type_id;
                    line("lea rdi, " + mem_of_disp(v.disp));
                    line("xor eax, eax");
                    line("mov ecx, " + std::to_string(info.size));
                    line("rep stosb");
                    stack.push_back(v);
                    break;
                }
                if (is_address_cat(info.cat)) {
                    if (constant->kind != rcif::ConstKind::Null) {
                        return unsupported(
                            context +
                            ": pointer/reference CONST values other than null "
                            "are not supported by AOT stage 2B");
                    }
                    line("xor eax, eax");
                    push_rax(type_id, info);
                    break;
                }
                if (info.cat == Cat::Function) {
                    // A function value's only constant form is the empty
                    // (null) function value; every real function value comes
                    // from LOAD_FUNC or a computed function-typed call result.
                    if (constant->kind != rcif::ConstKind::Null) {
                        return unsupported(
                            context +
                            ": function-value CONST values other than the "
                            "empty/null function value are not supported by "
                            "AOT stage 2C");
                    }
                    line("xor eax, eax");
                    push_rax(type_id, info);
                    break;
                }
                if (!is_scalar_cat(info.cat)) {
                    return unsupported(context + ": CONST type " + info.text +
                                       " is not supported by AOT stage 2B");
                }
                U64 bits = 0;
                if (!constant_bits_for_scalar(
                        *constant, info, context,
                        "constant id " +
                            std::to_string(instruction.operands[0].value),
                        bits)) {
                    return false;
                }
                line("movabs rax, 0x" + hex64(bits));
                emit_normalize(info);
                push_rax(type_id, info);
                break;
            }
            case rcif::Opcode::Arg: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::Immediate) {
                    return malformed(context +
                                     ": ARG expects one Immediate operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": ARG has no type");
                }
                const U64 arg_index = instruction.operands[0].value;
                if (arg_index >= plan.sig.params.size()) {
                    return malformed(context + ": ARG index " +
                                     std::to_string(arg_index) +
                                     " is outside the " +
                                     std::to_string(plan.sig.params.size()) +
                                     " parameter slots of the function");
                }
                TypeInfo info;
                if (!value_type(instruction.type_ref, info, context,
                                "argument", false)) {
                    return false;
                }
                TypeInfo param;
                if (!type_info(plan.sig.params[arg_index], param)) {
                    return false;
                }
                if (!equivalent_value_types(info, param)) {
                    return malformed(context +
                                     ": ARG type does not match the declared "
                                     "parameter type");
                }
                const U64 offset = plan.param_offsets[arg_index];
                if (info.cat == Cat::Aggregate) {
                    StackValue v = allocate(info.size, info);
                    v.type_id = instruction.type_ref;
                    line("lea rdi, " + mem_of_disp(v.disp));
                    line("lea rsi, [rbp + " + std::to_string(offset) + "]");
                    line("mov ecx, " + std::to_string(info.size));
                    line("rep movsb");
                    stack.push_back(v);
                } else {
                    line("mov rax, qword ptr [rbp + " +
                         std::to_string(offset) + "]");
                    emit_normalize(info);
                    push_rax(instruction.type_ref, info);
                }
                break;
            }
            case rcif::Opcode::Local: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::Immediate) {
                    return malformed(context +
                                     ": LOCAL expects one Immediate operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": LOCAL has no type");
                }
                const U64 slot = instruction.operands[0].value;
                if (slot >= plan.local_count || slot >= plan.locals.size()) {
                    return malformed(context + ": local slot " +
                                     std::to_string(slot) +
                                     " is outside local_count " +
                                     std::to_string(plan.local_count));
                }
                const LocalSlotInfo& local =
                    plan.locals[static_cast<std::size_t>(slot)];
                TypeInfo info;
                if (!value_type(instruction.type_ref, info, context, "local",
                                false)) {
                    return false;
                }
                if (!equivalent_value_types(info, local.type)) {
                    return malformed(context +
                                     ": LOCAL type does not match the local "
                                     "slot's recovered type");
                }
                if (info.cat == Cat::Aggregate) {
                    StackValue v = allocate(info.size, info);
                    v.type_id = instruction.type_ref;
                    line("lea rdi, " + mem_of_disp(v.disp));
                    if (local.heap) {
                        line("mov rsi, qword ptr " +
                             mem_of_disp(local.disp));
                    } else {
                        line("lea rsi, " + mem_of_disp(local.disp));
                    }
                    line("mov ecx, " + std::to_string(info.size));
                    line("rep movsb");
                    stack.push_back(v);
                } else {
                    if (local.heap) {
                        // The stack slot holds the object's stable address.
                        line("mov r10, qword ptr " +
                             mem_of_disp(local.disp));
                        emit_load_mem("[r10]", info);
                    } else {
                        emit_load_mem(mem_of_disp(local.disp), info);
                    }
                    push_rax(instruction.type_ref, info);
                }
                break;
            }
            case rcif::Opcode::Global: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::SymbolId) {
                    return malformed(context +
                                     ": GLOBAL expects one SymbolId operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": GLOBAL has no type");
                }
                U64 global_id = 0;
                std::string why;
                if (!global_for_symbol(instruction.operands[0].value,
                                       global_id, why)) {
                    return malformed(context + ": " + why);
                }
                const GlobalPlan& global = global_plans_.at(global_id);
                TypeInfo info;
                if (!value_type(instruction.type_ref, info, context, "global",
                                false)) {
                    return false;
                }
                if (!equivalent_value_types(info, global.type)) {
                    return malformed(context +
                                     ": GLOBAL type does not match the "
                                     "declared global type");
                }
                if (info.cat == Cat::Aggregate) {
                    StackValue v = allocate(info.size, info);
                    v.type_id = instruction.type_ref;
                    line("lea rdi, " + mem_of_disp(v.disp));
                    line("lea rsi, [rip + " + global_label(global_id) + "]");
                    line("mov ecx, " + std::to_string(info.size));
                    line("rep movsb");
                    stack.push_back(v);
                } else {
                    line("lea r10, [rip + " + global_label(global_id) + "]");
                    emit_load_mem("[r10]", info);
                    push_rax(instruction.type_ref, info);
                }
                break;
            }
            case rcif::Opcode::Load: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": LOAD has operands");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": LOAD has no result type");
                }
                StackValue address;
                if (!pop_value(address)) return false;
                if (!is_address_cat(address.info.cat)) {
                    return unsupported(context + ": LOAD of a " +
                                       address.info.text +
                                       " value is not a pointer/reference "
                                       "dereference");
                }
                TypeInfo pointee;
                if (!type_info(address.info.pointee, pointee)) return false;
                TypeInfo result;
                if (!value_type(instruction.type_ref, result, context,
                                "load result", false)) {
                    return false;
                }
                if (!equivalent_value_types(pointee, result)) {
                    return malformed(context +
                                     ": LOAD result type does not match the "
                                     "address's pointee type");
                }
                line("mov r10, qword ptr " + mem_of_disp(address.disp));
                emit_null_check("r10", ".Lrc_rt_null");
                if (result.cat == Cat::Aggregate) {
                    StackValue v = allocate(result.size, result);
                    v.type_id = instruction.type_ref;
                    line("lea rdi, " + mem_of_disp(v.disp));
                    line("mov rsi, r10");
                    line("mov ecx, " + std::to_string(result.size));
                    line("rep movsb");
                    stack.push_back(v);
                } else {
                    emit_load_mem("[r10]", result);
                    push_rax(instruction.type_ref, result);
                }
                break;
            }
            case rcif::Opcode::Store: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": STORE has operands");
                }
                StackValue address;
                if (!pop_value(address)) return false;
                if (!is_address_cat(address.info.cat)) {
                    return unsupported(context + ": STORE through a " +
                                       address.info.text +
                                       " value is not a pointer/reference "
                                       "store");
                }
                TypeInfo pointee;
                if (!type_info(address.info.pointee, pointee)) return false;
                StackValue value;
                if (!pop_value(value)) return false;
                if (!equivalent_value_types(pointee, value.info)) {
                    return malformed(context +
                                     ": STORE value type does not match the "
                                     "address's pointee type");
                }
                line("mov r10, qword ptr " + mem_of_disp(address.disp));
                emit_null_check("r10", ".Lrc_rt_null");
                if (pointee.cat == Cat::Aggregate) {
                    line("lea rsi, " + mem_of_disp(value.disp));
                    line("mov rdi, r10");
                    line("mov ecx, " + std::to_string(pointee.size));
                    line("rep movsb");
                } else {
                    line("mov rax, qword ptr " + mem_of_disp(value.disp));
                    emit_store_mem("[r10]", pointee);
                }
                break;
            }
            case rcif::Opcode::AddrLocal: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::Immediate) {
                    return malformed(context + ": ADDR_LOCAL expects one "
                                              "Immediate operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": ADDR_LOCAL has no pointer "
                                              "type");
                }
                const U64 slot = instruction.operands[0].value;
                if (slot >= plan.local_count || slot >= plan.locals.size()) {
                    return malformed(context + ": local slot " +
                                     std::to_string(slot) +
                                     " is outside local_count " +
                                     std::to_string(plan.local_count));
                }
                TypeInfo pointer;
                if (!value_type(instruction.type_ref, pointer, context,
                                "ADDR_LOCAL result", false)) {
                    return false;
                }
                if (!is_address_cat(pointer.cat)) {
                    return malformed(context + ": ADDR_LOCAL type " +
                                     pointer.text + " is not a pointer type");
                }
                TypeInfo pointee;
                if (!type_info(pointer.pointee, pointee)) return false;
                const LocalSlotInfo& local =
                    plan.locals[static_cast<std::size_t>(slot)];
                if (!equivalent_value_types(pointee, local.type)) {
                    return malformed(context +
                                     ": ADDR_LOCAL pointee type does not "
                                     "match the local slot's recovered type");
                }
                if (local.heap) {
                    // Stable heap object: the slot already holds its address.
                    line("mov rax, qword ptr " +
                         mem_of_disp(local.disp));
                } else {
                    line("lea rax, [rbp - " + std::to_string(local.disp) +
                         "]");
                }
                push_rax(instruction.type_ref, pointer);
                break;
            }
            case rcif::Opcode::AddrGlobal: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::SymbolId) {
                    return malformed(context + ": ADDR_GLOBAL expects one "
                                              "SymbolId operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context + ": ADDR_GLOBAL has no pointer "
                                              "type");
                }
                U64 global_id = 0;
                std::string why;
                if (!global_for_symbol(instruction.operands[0].value,
                                       global_id, why)) {
                    return malformed(context + ": " + why);
                }
                TypeInfo pointer;
                if (!value_type(instruction.type_ref, pointer, context,
                                "ADDR_GLOBAL result", false)) {
                    return false;
                }
                if (!is_address_cat(pointer.cat)) {
                    return malformed(context + ": ADDR_GLOBAL type " +
                                     pointer.text + " is not a pointer type");
                }
                TypeInfo pointee;
                if (!type_info(pointer.pointee, pointee)) return false;
                const GlobalPlan& global = global_plans_.at(global_id);
                if (!equivalent_value_types(pointee, global.type)) {
                    return malformed(context +
                                     ": ADDR_GLOBAL pointee type does not "
                                     "match the declared global type");
                }
                line("lea rax, [rip + " + global_label(global_id) + "]");
                push_rax(instruction.type_ref, pointer);
                break;
            }
            case rcif::Opcode::AddrField: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::Immediate) {
                    return malformed(context + ": ADDR_FIELD expects one "
                                              "Immediate field index");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context +
                                     ": ADDR_FIELD has no result pointer type");
                }
                const U64 field = instruction.operands[0].value;
                StackValue base;
                if (!pop_value(base)) return false;
                if (!is_address_cat(base.info.cat)) {
                    return malformed(context +
                                     ": ADDR_FIELD base is not a struct address");
                }
                TypeInfo owner;
                if (!type_info(base.info.pointee, owner)) return false;
                if (!owner.is_struct) {
                    return unsupported(context + ": ADDR_FIELD base type " +
                                       owner.text +
                                       " is not a struct/class type");
                }
                if (field >= owner.field_offsets.size()) {
                    return malformed(context + ": ADDR_FIELD field " +
                                     std::to_string(field) +
                                     " is outside the " +
                                     std::to_string(owner.field_offsets.size()) +
                                     " fields of the base type");
                }
                TypeInfo field_type;
                if (!type_info(owner.field_types[static_cast<std::size_t>(field)],
                               field_type)) {
                    return false;
                }
                TypeInfo pointer;
                if (!value_type(instruction.type_ref, pointer, context,
                                "ADDR_FIELD result", false)) {
                    return false;
                }
                if (!is_address_cat(pointer.cat)) {
                    return malformed(context + ": ADDR_FIELD result type " +
                                     pointer.text + " is not a pointer type");
                }
                TypeInfo pointer_pointee;
                if (!type_info(pointer.pointee, pointer_pointee)) return false;
                if (!equivalent_value_types(pointer_pointee, field_type)) {
                    return malformed(context +
                                     ": ADDR_FIELD result type does not match "
                                     "the field type");
                }
                line("mov r10, qword ptr " + mem_of_disp(base.disp));
                emit_null_check("r10", ".Lrc_rt_null");
                line("mov rax, r10");
                if (owner.field_offsets[static_cast<std::size_t>(field)] != 0) {
                    line("add rax, " +
                         std::to_string(owner.field_offsets[
                             static_cast<std::size_t>(field)]));
                }
                push_rax(instruction.type_ref, pointer);
                break;
            }
            case rcif::Opcode::AddrElem: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": ADDR_ELEM has operands");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context +
                                     ": ADDR_ELEM has no result pointer type");
                }
                StackValue index;
                if (!pop_value(index)) return false;
                StackValue base;
                if (!pop_value(base)) return false;
                if (index.info.cat != Cat::Int) {
                    return malformed(context +
                                     ": ADDR_ELEM index is not an integer");
                }
                if (!is_address_cat(base.info.cat)) {
                    return malformed(context +
                                     ": ADDR_ELEM base is not an address");
                }
                TypeInfo pointee;
                if (!type_info(base.info.pointee, pointee)) return false;
                TypeInfo pointer;
                if (!value_type(instruction.type_ref, pointer, context,
                                "ADDR_ELEM result", false)) {
                    return false;
                }
                if (!is_address_cat(pointer.cat)) {
                    return malformed(context + ": ADDR_ELEM result type " +
                                     pointer.text + " is not a pointer type");
                }
                TypeInfo element;
                bool bounded = false;
                U64 bound_count = 0;
                // A pointer to a plain Array is a pointer-to-array: `p[i]`
                // steps over whole array objects (the result pointer still
                // names the array type), while indexing INTO the array names
                // its element and gets the static bound. A pointer to a Nominal
                // over an array is a pointer to a nominal value: `p[i]` yields
                // that nominal (stride = the nominal layout), while an address
                // chain that indexes INTO the nominal array's backing storage
                // names the underlying array element. The result pointer's
                // pointee type decides which shape this ADDR_ELEM is.
                const auto pointee_record_it = type_by_id_.find(base.info.pointee);
                const bool pointee_is_plain_array =
                    pointee_record_it != type_by_id_.end() &&
                    pointee_record_it->second != nullptr &&
                    pointee_record_it->second->kind == rcif::TypeKind::Array;
                const bool pointee_is_nominal_array =
                    pointee_record_it != type_by_id_.end() &&
                    pointee_record_it->second != nullptr &&
                    pointee_record_it->second->kind == rcif::TypeKind::Nominal &&
                    pointee.is_array;
                const bool decompose_array =
                    pointee.cat == Cat::Aggregate && pointee.is_array &&
                    ((pointee_is_plain_array &&
                      pointer.pointee != base.info.pointee) ||
                     (pointee_is_nominal_array &&
                      pointer.pointee == pointee.element_type));
                if (decompose_array) {
                    bounded = true;
                    bound_count = pointee.array_count;
                    if (!type_info(pointee.element_type, element)) {
                        return false;
                    }
                } else {
                    if (pointee.cat == Cat::Void) {
                        return unsupported(context +
                                           ": ADDR_ELEM on a void pointer is "
                                           "not supported by AOT stage 2B");
                    }
                    if (pointee.cat == Cat::Other) {
                        return unsupported(context +
                                           ": ADDR_ELEM on " + pointee.text +
                                           " is not supported by AOT stage 2B");
                    }
                    element = pointee;
                }
                TypeInfo pointer_pointee;
                if (!type_info(pointer.pointee, pointer_pointee)) return false;
                if (!equivalent_value_types(pointer_pointee, element)) {
                    return malformed(context +
                                     ": ADDR_ELEM result type does not match "
                                     "the element type");
                }
                const U64 stride = memory_size_of(element);
                if (stride == 0) {
                    return unsupported(context +
                                       ": ADDR_ELEM element type has zero size");
                }
                line("mov r10, qword ptr " + mem_of_disp(base.disp));
                line("mov rcx, qword ptr " + mem_of_disp(index.disp));
                emit_null_check("r10", ".Lrc_rt_null");
                if (!index.info.is_unsigned) {
                    // The D37 VM rejects negative signed element indices even
                    // for a raw pointer base; mirror that with E_RUNTIME_BOUNDS.
                    line("test rcx, rcx");
                    line(bounded ? "js .Lrc_rt_bounds_array"
                                 : "js .Lrc_rt_bounds_pointer");
                }
                if (bounded) {
                    line("movabs r11, 0x" + hex64(bound_count));
                    line("cmp rcx, r11");
                    line("jae .Lrc_rt_bounds_array");
                }
                line("mov rax, rcx");
                line("movabs r11, 0x" + hex64(stride));
                line("imul rax, r11");
                line("add rax, r10");
                push_rax(instruction.type_ref, pointer);
                break;
            }
            case rcif::Opcode::Add:
            case rcif::Opcode::Sub:
            case rcif::Opcode::Mul:
            case rcif::Opcode::Div:
            case rcif::Opcode::Mod:
            case rcif::Opcode::And:
            case rcif::Opcode::Or:
            case rcif::Opcode::Xor:
            case rcif::Opcode::Shl:
            case rcif::Opcode::Shr:
            case rcif::Opcode::Eq:
            case rcif::Opcode::Ne:
            case rcif::Opcode::Lt:
            case rcif::Opcode::Le:
            case rcif::Opcode::Gt:
            case rcif::Opcode::Ge: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": binary instruction has "
                                              "operands");
                }
                StackValue rhs;
                if (!pop_value(rhs)) return false;
                StackValue lhs;
                if (!pop_value(lhs)) return false;
                const TypeInfo lhs_info = lhs.info;
                const TypeInfo rhs_info = rhs.info;
                const rcif::Opcode op =
                    static_cast<rcif::Opcode>(instruction.opcode);
                const bool comparison =
                    op == rcif::Opcode::Eq || op == rcif::Opcode::Ne ||
                    op == rcif::Opcode::Lt || op == rcif::Opcode::Le ||
                    op == rcif::Opcode::Gt || op == rcif::Opcode::Ge;
                U64 result_type_id = instruction.type_ref;
                TypeInfo result_info;
                bool signed_operation = false;
                bool address_compare = false;
                // RC-EXP-04: pointer arithmetic reuses D17 ADD/SUB. The
                // pointer operand supplies the element stride; p+n / n+p /
                // p-n keep the pointer type, p-q yields signed long.
                const bool pointer_arithmetic =
                    !comparison &&
                    (op == rcif::Opcode::Add || op == rcif::Opcode::Sub) &&
                    (is_address_cat(lhs_info.cat) ||
                     is_address_cat(rhs_info.cat));
                U64 lhs_stride = 0;
                U64 rhs_stride = 0;
                if (comparison) {
                    if (result_type_id == 0) {
                        return malformed(context +
                                         ": comparison has no result type");
                    }
                    if (!value_type(result_type_id, result_info, context,
                                    "comparison result", false)) {
                        return false;
                    }
                    if (result_info.cat != Cat::Bool) {
                        return malformed(context +
                                         ": comparison result type is not "
                                         "bool");
                    }
                    // Pointer/reference and function values are all 8-byte
                    // handles. RC-EXP-04 adds relational ordering for two
                    // object pointers; function values and pointers to
                    // functions remain equality-only (the handle comparison
                    // uses unsigned conditions, matching the VM handle order).
                    const bool lhs_address = is_handle_cat(lhs_info.cat);
                    const bool rhs_address = is_handle_cat(rhs_info.cat);
                    if (lhs_address || rhs_address) {
                        if (!lhs_address || !rhs_address) {
                            return unsupported(context + ": comparison of " +
                                               lhs_info.text + " and " +
                                               rhs_info.text +
                                               " is not supported by AOT "
                                               "stage 2C");
                        }
                        if (op != rcif::Opcode::Eq &&
                            op != rcif::Opcode::Ne) {
                            const bool lhs_object_pointer =
                                is_address_cat(lhs_info.cat);
                            const bool rhs_object_pointer =
                                is_address_cat(rhs_info.cat);
                            auto targets_function = [&](const TypeInfo& info) {
                                if (info.pointee == 0) return false;
                                TypeInfo pointee;
                                if (!type_info(info.pointee, pointee)) {
                                    return true;
                                }
                                return pointee.cat == Cat::Function;
                            };
                            if (!lhs_object_pointer || !rhs_object_pointer ||
                                targets_function(lhs_info) ||
                                targets_function(rhs_info)) {
                                return unsupported(
                                    context +
                                    ": function values and function pointers "
                                    "can only be compared for equality in AOT "
                                    "stage 2C");
                            }
                        }
                        address_compare = true;
                    } else if (lhs_info.cat == Cat::Aggregate ||
                               rhs_info.cat == Cat::Aggregate) {
                        return unsupported(context +
                                           ": aggregate values are not "
                                           "comparable");
                    } else if (!is_scalar_cat(lhs_info.cat) ||
                               !is_scalar_cat(rhs_info.cat)) {
                        return unsupported(context + ": comparison of " +
                                           lhs_info.text + " and " +
                                           rhs_info.text +
                                           " is not supported by AOT stage 2B");
                    } else if (!same_value_type(lhs_info, rhs_info)) {
                        return malformed(context +
                                         ": comparison operands have different "
                                         "types");
                    } else {
                        signed_operation =
                            lhs_info.cat == Cat::Int && !lhs_info.is_unsigned;
                    }
                } else if (pointer_arithmetic) {
                    if (result_type_id == 0 ||
                        !value_type(result_type_id, result_info, context,
                                    "pointer arithmetic result", false)) {
                        return false;
                    }
                    std::string why;
                    if (is_address_cat(lhs_info.cat) &&
                        !pointer_element_stride(lhs_info, lhs_stride, why)) {
                        return unsupported(context + ": " + why);
                    }
                    if (is_address_cat(rhs_info.cat) &&
                        !pointer_element_stride(rhs_info, rhs_stride, why)) {
                        return unsupported(context + ": " + why);
                    }
                    const bool lhs_pointer = is_address_cat(lhs_info.cat);
                    const bool rhs_pointer = is_address_cat(rhs_info.cat);
                    if (op == rcif::Opcode::Add) {
                        if (!((lhs_pointer && rhs_info.cat == Cat::Int) ||
                              (rhs_pointer && lhs_info.cat == Cat::Int))) {
                            return unsupported(
                                context +
                                ": pointer addition requires one object pointer "
                                "and one integer operand");
                        }
                        const TypeInfo& pointer_info =
                            lhs_pointer ? lhs_info : rhs_info;
                        if (!is_address_cat(result_info.cat) ||
                            !same_value_type(pointer_info, result_info)) {
                            return malformed(
                                context +
                                ": pointer addition result type does not match "
                                "the pointer operand");
                        }
                    } else if (lhs_pointer && !rhs_pointer &&
                               rhs_info.cat == Cat::Int) {
                        if (!is_address_cat(result_info.cat) ||
                            !same_value_type(lhs_info, result_info)) {
                            return malformed(
                                context +
                                ": pointer subtraction result type does not "
                                "match the pointer operand");
                        }
                    } else if (lhs_pointer && rhs_pointer) {
                        if (result_info.cat != Cat::Int ||
                            result_info.bits != 64 ||
                            result_info.is_unsigned) {
                            return malformed(
                                context +
                                ": pointer difference result must be signed "
                                "long");
                        }
                        if (lhs_stride != rhs_stride) {
                            return unsupported(
                                context +
                                ": pointer difference requires similar pointee "
                                "types with the same element stride");
                        }
                    } else {
                        return unsupported(
                            context +
                            ": pointer subtraction requires a pointer minus an "
                            "integer or two similar object pointers");
                    }
                } else {
                    const bool integer_operands =
                        lhs_info.cat == Cat::Int && rhs_info.cat == Cat::Int;
                    const bool float_operands =
                        lhs_info.cat == Cat::Float &&
                        rhs_info.cat == Cat::Float;
                    if (!integer_operands && !float_operands) {
                        return unsupported(context + ": non-integer " +
                                           lhs_info.text +
                                           " operand in arithmetic/bitwise "
                                           "instruction is not supported by "
                                           "AOT stage 2B");
                    }
                    if (!same_value_type(lhs_info, rhs_info)) {
                        return malformed(context +
                                         ": binary operands have different "
                                         "types");
                    }
                    if (float_operands &&
                        op != rcif::Opcode::Add && op != rcif::Opcode::Sub &&
                        op != rcif::Opcode::Mul && op != rcif::Opcode::Div) {
                        return unsupported(context + ": floating-point " +
                                           lhs_info.text + " operand is not "
                                           "supported by the " +
                                           opcode_name(instruction.opcode) +
                                           " instruction");
                    }
                    if (result_type_id == 0 ||
                        !value_type(result_type_id, result_info, context,
                                    "binary result", false)) {
                        return false;
                    }
                    if (!same_value_type(lhs_info, result_info)) {
                        return malformed(context +
                                         ": binary result type does not match "
                                         "its operand type");
                    }
                    signed_operation = !lhs_info.is_unsigned;
                }

                line("mov rax, qword ptr " + mem_of_disp(lhs.disp));
                line("mov rcx, qword ptr " + mem_of_disp(rhs.disp));
                if (pointer_arithmetic) {
                    const bool lhs_pointer_operand =
                        is_address_cat(lhs_info.cat);
                    if (op == rcif::Opcode::Add) {
                        if (lhs_pointer_operand) {
                            line("movabs rdx, 0x" + hex64(lhs_stride));
                            line("imul rcx, rdx");
                            line("add rax, rcx");
                        } else {
                            line("movabs rdx, 0x" + hex64(rhs_stride));
                            line("imul rax, rdx");
                            line("add rax, rcx");
                        }
                        push_rax(result_type_id, result_info);
                        break;
                    }
                    if (lhs_pointer_operand && rhs_info.cat == Cat::Int) {
                        line("movabs rdx, 0x" + hex64(lhs_stride));
                        line("imul rcx, rdx");
                        line("sub rax, rcx");
                        push_rax(result_type_id, result_info);
                        break;
                    }
                    if (lhs_pointer_operand &&
                        is_address_cat(rhs_info.cat)) {
                        line("sub rax, rcx");
                        line("cqo");
                        line("movabs rcx, 0x" + hex64(lhs_stride));
                        line("idiv rcx");
                        push_rax(result_type_id, result_info);
                        break;
                    }
                    return malformed(context +
                                     ": internal pointer arithmetic shape");
                }
                if (comparison) {
                    if (lhs_info.cat == Cat::Float && !address_compare) {
                        line("movq xmm0, rax");
                        line("movq xmm1, rcx");
                        if (op == rcif::Opcode::Eq) {
                            line("ucomisd xmm0, xmm1");
                            line("sete al");
                            line("setnp dl");
                            line("and al, dl");
                        } else if (op == rcif::Opcode::Ne) {
                            line("ucomisd xmm0, xmm1");
                            line("setne al");
                            line("setp dl");
                            line("or al, dl");
                        } else if (op == rcif::Opcode::Lt) {
                            line("ucomisd xmm1, xmm0");
                            line("seta al");
                        } else if (op == rcif::Opcode::Le) {
                            line("ucomisd xmm1, xmm0");
                            line("setae al");
                        } else if (op == rcif::Opcode::Gt) {
                            line("ucomisd xmm0, xmm1");
                            line("seta al");
                        } else {
                            line("ucomisd xmm0, xmm1");
                            line("setae al");
                        }
                        line("movzx eax, al");
                        push_rax(result_type_id, result_info);
                        break;
                    }
                    const char* condition = "e";
                    if (op == rcif::Opcode::Ne) condition = "ne";
                    else if (op == rcif::Opcode::Lt) {
                        condition = signed_operation ? "l" : "b";
                    } else if (op == rcif::Opcode::Le) {
                        condition = signed_operation ? "le" : "be";
                    } else if (op == rcif::Opcode::Gt) {
                        condition = signed_operation ? "g" : "a";
                    } else if (op == rcif::Opcode::Ge) {
                        condition = signed_operation ? "ge" : "ae";
                    }
                    line("cmp rax, rcx");
                    line(std::string("set") + condition + " al");
                    line("movzx eax, al");
                    push_rax(result_type_id, result_info);
                    break;
                }

                if (lhs_info.cat == Cat::Float) {
                    line("movq xmm0, rax");
                    line("movq xmm1, rcx");
                    if (op == rcif::Opcode::Add) {
                        line("addsd xmm0, xmm1");
                    } else if (op == rcif::Opcode::Sub) {
                        line("subsd xmm0, xmm1");
                    } else if (op == rcif::Opcode::Mul) {
                        line("mulsd xmm0, xmm1");
                    } else {
                        line("divsd xmm0, xmm1");
                    }
                    if (result_info.bits == 32) {
                        line("cvtsd2ss xmm0, xmm0");
                        line("cvtss2sd xmm0, xmm0");
                    }
                    line("movq rax, xmm0");
                    push_rax(result_type_id, result_info);
                    break;
                }

                if (op == rcif::Opcode::Add) {
                    line("add rax, rcx");
                } else if (op == rcif::Opcode::Sub) {
                    line("sub rax, rcx");
                } else if (op == rcif::Opcode::Mul) {
                    line("imul rax, rcx");
                } else if (op == rcif::Opcode::And) {
                    line("and rax, rcx");
                } else if (op == rcif::Opcode::Or) {
                    line("or rax, rcx");
                } else if (op == rcif::Opcode::Xor) {
                    line("xor rax, rcx");
                } else if (op == rcif::Opcode::Shl ||
                           op == rcif::Opcode::Shr) {
                    line("cmp rcx, " + std::to_string(lhs_info.bits));
                    line("jae .Lrc_rt_shift");
                    if (op == rcif::Opcode::Shl) {
                        line("shl rax, cl");
                    } else {
                        line(signed_operation ? "sar rax, cl" : "shr rax, cl");
                    }
                } else if (op == rcif::Opcode::Div ||
                           op == rcif::Opcode::Mod) {
                    line("test rcx, rcx");
                    line("jz .Lrc_rt_div_zero");
                    if (signed_operation) {
                        const std::string ok_label =
                            ".Lrc_div_ok_" + std::to_string(fn_number) + "_" +
                            std::to_string(trap_counter++);
                        line("cmp rcx, -1");
                        line("jne " + ok_label);
                        line("movabs r11, 0x" +
                             hex64(signed_width_minimum(lhs_info.bits)));
                        line("cmp rax, r11");
                        line("je .Lrc_rt_overflow");
                        label(ok_label);
                        line("cqo");
                        line("idiv rcx");
                    } else {
                        line("xor edx, edx");
                        line("div rcx");
                    }
                    if (op == rcif::Opcode::Mod) {
                        line("mov rax, rdx");
                    }
                } else {
                    return malformed(context + ": internal binary opcode "
                                              "mismatch");
                }
                emit_normalize(result_info);
                push_rax(result_type_id, result_info);
                break;
            }
            case rcif::Opcode::Neg:
            case rcif::Opcode::Not:
            case rcif::Opcode::Lnot: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": unary instruction has "
                                              "operands");
                }
                StackValue operand;
                if (!pop_value(operand)) return false;
                const TypeInfo operand_info = operand.info;
                if (instruction.type_ref == 0) {
                    return malformed(context + ": unary instruction has no "
                                              "result type");
                }
                TypeInfo result_info;
                if (!value_type(instruction.type_ref, result_info, context,
                                "unary result", false)) {
                    return false;
                }
                const rcif::Opcode op =
                    static_cast<rcif::Opcode>(instruction.opcode);
                if (op == rcif::Opcode::Lnot) {
                    if (operand_info.cat != Cat::Bool ||
                        result_info.cat != Cat::Bool) {
                        return malformed(context +
                                         ": LNOT requires bool operand and "
                                         "result types");
                    }
                } else if (op == rcif::Opcode::Neg) {
                    const bool integer_operands =
                        operand_info.cat == Cat::Int &&
                        result_info.cat == Cat::Int;
                    const bool float_operands =
                        operand_info.cat == Cat::Float &&
                        result_info.cat == Cat::Float;
                    if ((!integer_operands && !float_operands) ||
                        !same_value_type(operand_info, result_info)) {
                        return unsupported(context + ": NEG on " +
                                           operand_info.text +
                                           " is not supported by AOT stage "
                                           "2B");
                    }
                } else {
                    if (operand_info.cat != Cat::Int ||
                        result_info.cat != Cat::Int ||
                        !same_value_type(operand_info, result_info)) {
                        return unsupported(context + ": " +
                                           std::string(opcode_name(
                                               instruction.opcode)) +
                                           " on " + operand_info.text +
                                           " is not supported by AOT stage 2B");
                    }
                }
                line("mov rax, qword ptr " + mem_of_disp(operand.disp));
                if (op == rcif::Opcode::Neg) {
                    if (operand_info.cat == Cat::Float) {
                        line("movabs rdx, 0x8000000000000000");
                        line("xor rax, rdx");
                        if (result_info.bits == 32) {
                            line("movq xmm0, rax");
                            line("cvtsd2ss xmm0, xmm0");
                            line("cvtss2sd xmm0, xmm0");
                            line("movq rax, xmm0");
                        }
                    } else {
                        line("neg rax");
                    }
                } else if (op == rcif::Opcode::Not) {
                    line("not rax");
                } else {
                    line("xor eax, 1");
                }
                emit_normalize(result_info);
                push_rax(instruction.type_ref, result_info);
                break;
            }
            case rcif::Opcode::Cast: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": CAST has operands");
                }
                StackValue source;
                if (!pop_value(source)) return false;
                if (instruction.type_ref == 0) {
                    return malformed(context + ": CAST has no target type");
                }
                const TypeInfo source_info = source.info;
                TypeInfo target;
                if (!value_type(instruction.type_ref, target, context,
                                "CAST target", false)) {
                    return false;
                }
                // Function values and pointer/reference values are the same
                // 8-byte handle: function<->function-pointer casts, the
                // pointer-to-function <-> void* round trip and nominal
                // function-pointer aliases all move the address unchanged.
                if (is_handle_cat(source_info.cat) ||
                    is_handle_cat(target.cat)) {
                    if (!is_handle_cat(source_info.cat) ||
                        !is_handle_cat(target.cat)) {
                        return unsupported(context +
                                           ": CAST between " +
                                           source_info.text + " and " +
                                           target.text +
                                           " is not supported by AOT stage "
                                           "2C (only handle to handle casts "
                                           "of pointers, references and "
                                           "function values)");
                    }
                    line("mov rax, qword ptr " + mem_of_disp(source.disp));
                    push_rax(instruction.type_ref, target);
                    break;
                }
                if (source_info.cat == Cat::Aggregate ||
                    target.cat == Cat::Aggregate) {
                    if (source_info.cat != Cat::Aggregate ||
                        target.cat != Cat::Aggregate ||
                        source_info.size != target.size) {
                        return unsupported(context +
                                           ": aggregate CAST requires "
                                           "same-size aggregates");
                    }
                    StackValue v = allocate(target.size, target);
                    v.type_id = instruction.type_ref;
                    line("lea rdi, " + mem_of_disp(v.disp));
                    line("lea rsi, " + mem_of_disp(source.disp));
                    line("mov ecx, " + std::to_string(target.size));
                    line("rep movsb");
                    stack.push_back(v);
                    break;
                }
                if (!is_scalar_cat(source_info.cat) ||
                    !is_scalar_cat(target.cat)) {
                    return unsupported(context + ": CAST from " +
                                       source_info.text + " to " +
                                       target.text +
                                       " is not supported by AOT stage 2B");
                }
                line("mov rax, qword ptr " + mem_of_disp(source.disp));
                const bool source_float = source_info.cat == Cat::Float;
                const bool target_float = target.cat == Cat::Float;
                if (target.cat == Cat::Bool) {
                    if (source_float) {
                        line("movabs rdx, 0x7fffffffffffffff");
                        line("and rax, rdx");
                    }
                    line("test rax, rax");
                    line("setne al");
                    line("movzx eax, al");
                } else if (target.cat == Cat::Int) {
                    if (source_float) {
                        // M10: check the target integer type's own range, not
                        // just int64. NaN, infinity, signed overflow, unsigned
                        // negatives and unsigned values >= 2^width trap.
                        const unsigned width =
                            target.bits == 0 ? 64u : target.bits;
                        double lower = 0.0;
                        double upper = 0.0;
                        if (target.is_unsigned) {
                            lower = 0.0;
                            upper = std::ldexp(1.0, static_cast<int>(width));
                        } else {
                            upper = std::ldexp(1.0, static_cast<int>(width - 1));
                            lower = -upper;
                        }
                        line("movq xmm0, rax");
                        line("ucomisd xmm0, xmm0");
                        line("jp .Lrc_rt_float_to_int"); // NaN
                        line("movabs rdx, 0x" + hex64(bits_from_double(upper)));
                        line("movq xmm1, rdx");
                        line("ucomisd xmm0, xmm1");
                        line("jae .Lrc_rt_float_to_int"); // value >= upper
                        line("movabs rdx, 0x" + hex64(bits_from_double(lower)));
                        line("movq xmm1, rdx");
                        line("ucomisd xmm0, xmm1");
                        line("jb .Lrc_rt_float_to_int"); // value < lower
                        if (target.is_unsigned && width >= 64) {
                            const std::string high_label =
                                ".Lrc_f2i_" + std::to_string(fn_number) + "_" +
                                std::to_string(trap_counter++);
                            const std::string done_label =
                                ".Lrc_f2i_" + std::to_string(fn_number) + "_" +
                                std::to_string(trap_counter++);
                            line("movabs rdx, 0x43e0000000000000"); // 2^63
                            line("movq xmm1, rdx");
                            line("ucomisd xmm0, xmm1");
                            line("jae " + high_label);
                            line("cvttsd2si rax, xmm0");
                            line("jmp " + done_label);
                            label(high_label);
                            line("subsd xmm0, xmm1");
                            line("cvttsd2si rax, xmm0");
                            line("movabs rdx, 0x8000000000000000");
                            line("add rax, rdx");
                            label(done_label);
                        } else {
                            line("cvttsd2si rax, xmm0");
                        }
                    }
                    emit_normalize(target);
                } else if (target_float) {
                    if (source_float) {
                        if (target.bits == 32) {
                            line("movq xmm0, rax");
                            line("cvtsd2ss xmm0, xmm0");
                            line("cvtss2sd xmm0, xmm0");
                            line("movq rax, xmm0");
                        }
                    } else {
                        if (source_info.cat == Cat::Int &&
                            source_info.is_unsigned &&
                            (source_info.bits == 0 || source_info.bits >= 64)) {
                            // M11: unsigned long above INT64_MAX must convert
                            // as a positive value. (x >> 1 | x & 1) * 2 keeps
                            // round-to-nearest semantics within int64.
                            const std::string high_label =
                                ".Lrc_u2f_" + std::to_string(fn_number) + "_" +
                                std::to_string(trap_counter++);
                            const std::string done_label =
                                ".Lrc_u2f_" + std::to_string(fn_number) + "_" +
                                std::to_string(trap_counter++);
                            line("test rax, rax");
                            line("js " + high_label);
                            line("cvtsi2sd xmm0, rax");
                            line("jmp " + done_label);
                            label(high_label);
                            line("mov rdx, rax");
                            line("shr rdx, 1");
                            line("and rax, 1");
                            line("or rdx, rax");
                            line("cvtsi2sd xmm0, rdx");
                            line("addsd xmm0, xmm0");
                            label(done_label);
                        } else {
                            line("cvtsi2sd xmm0, rax");
                        }
                        if (target.bits == 32) {
                            line("cvtsd2ss xmm0, xmm0");
                            line("cvtss2sd xmm0, xmm0");
                        }
                        line("movq rax, xmm0");
                    }
                }
                push_rax(instruction.type_ref, target);
                break;
            }
            case rcif::Opcode::Call: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::SymbolId) {
                    return malformed(context +
                                     ": CALL expects one SymbolId operand");
                }
                const U64 symbol_id = instruction.operands[0].value;
                auto function = function_of_symbol_.find(symbol_id);
                if (function == function_of_symbol_.end()) {
                    return malformed(context + ": CALL symbol " +
                                     std::to_string(symbol_id) +
                                     " does not name a defined function");
                }
                const FunctionPlan& callee = plans_.at(function->second);
                const U64 argc = callee.sig.params.size();
                if (stack.size() < argc) {
                    return malformed(context + ": CALL needs " +
                                     std::to_string(argc) +
                                     " argument(s), stack has " +
                                     std::to_string(stack.size()));
                }
                const U64 base = stack.size() - argc;
                for (U64 i = 0; i < argc; ++i) {
                    TypeInfo param;
                    if (!value_type(callee.sig.params[i], param,
                                    "call to function '" + callee.name + "'",
                                    "parameter", false)) {
                        return false;
                    }
                    const TypeInfo& argument = stack[base + i].info;
                    // Aggregates compare by byte size; pointer/reference
                    // parameters accept the corresponding address (including
                    // const-qualified and reference-vs-pointer spellings);
                    // scalars require the same width/signedness.
                    if (!equivalent_value_types(argument, param)) {
                        return malformed(context + ": argument " +
                                         std::to_string(i + 1) +
                                         " type does not match the callee's "
                                         "parameter type");
                    }
                }
                const bool has_result = instruction.type_ref != 0;
                TypeInfo result;
                if (has_result) {
                    if (!value_type(instruction.type_ref, result, context,
                                    "CALL result", false)) {
                        return false;
                    }
                    if (callee.return_info.cat == Cat::Void ||
                        !equivalent_value_types(result, callee.return_info)) {
                        return malformed(context +
                                         ": CALL result type does not match "
                                         "the callee's return type");
                    }
                } else if (callee.return_info.cat != Cat::Void) {
                    return malformed(context +
                                     ": CALL to a non-void function has no "
                                     "result type");
                }

                const U64 after = argc > 0 ? stack[base].base_off : eval_top;
                const U64 result_base = align_up(after, 8);
                U64 result_slot = 0;
                U64 result_disp = 0;
                if (has_result) {
                    const U64 bytes =
                        result.cat == Cat::Aggregate ? result.size : 8;
                    result_slot = align_up(bytes, 8);
                    if (result_slot == 0) result_slot = 8;
                    result_disp = eval_base + result_base + result_slot;
                }

                U64 arg_bytes = 0;
                for (U64 i = 0; i < argc; ++i) {
                    arg_bytes += callee.param_sizes[i];
                }
                const U64 hidden = callee.returns_aggregate ? 8 : 0;
                const U64 total = arg_bytes + hidden;
                const U64 pad = (total % 16 != 0) ? 8 : 0;
                if (pad != 0) line("sub rsp, 8");
                for (U64 i = argc; i-- > 0;) {
                    const StackValue& argument = stack[base + i];
                    TypeInfo param;
                    if (!value_type(callee.sig.params[i], param,
                                    "call to function '" + callee.name + "'",
                                    "parameter", false)) {
                        return false;
                    }
                    if (param.cat == Cat::Aggregate) {
                        line("sub rsp, " +
                             std::to_string(callee.param_sizes[i]));
                        line("lea rdi, [rsp]");
                        line("lea rsi, " + mem_of_disp(argument.disp));
                        line("mov ecx, " +
                             std::to_string(argument.bytes));
                        line("rep movsb");
                    } else {
                        line("mov rax, qword ptr " +
                             mem_of_disp(argument.disp));
                        line("push rax");
                    }
                }
                if (callee.returns_aggregate) {
                    line("lea rax, " + mem_of_disp(result_disp));
                    line("push rax");
                }
                line("call " + function_label(callee.func_id));
                const U64 cleanup = total + pad;
                if (cleanup != 0) {
                    line("add rsp, " + std::to_string(cleanup));
                }
                stack.resize(static_cast<std::size_t>(base));
                eval_top = after;
                if (has_result) {
                    StackValue v;
                    v.type_id = instruction.type_ref;
                    v.info = result;
                    v.bytes = result.cat == Cat::Aggregate ? result.size : 8;
                    v.slot = result_slot;
                    v.base_off = after;
                    v.disp = result_disp;
                    eval_top = result_base + result_slot;
                    if (eval_top > max_eval) max_eval = eval_top;
                    if (result.cat != Cat::Aggregate) {
                        emit_normalize(result);
                        line("mov qword ptr " + mem_of_disp(v.disp) + ", rax");
                    }
                    stack.push_back(v);
                }
                break;
            }
            case rcif::Opcode::CallNative: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::ImportId) {
                    return malformed(context + ": CALL_NATIVE expects one "
                                              "ImportId operand");
                }
                auto import =
                    import_infos_.find(instruction.operands[0].value);
                if (import == import_infos_.end()) {
                    return malformed(context + ": CALL_NATIVE import " +
                                     std::to_string(
                                         instruction.operands[0].value) +
                                     " is not a supported import");
                }
                const ImportInfo& info = import->second;
                const U64 argc = info.param_count;
                if (stack.size() < argc) {
                    return malformed(context + ": CALL_NATIVE needs " +
                                     std::to_string(argc) +
                                     " argument(s), stack has " +
                                     std::to_string(stack.size()));
                }
                const U64 base = stack.size() - argc;
                for (U64 i = 0; i < argc; ++i) {
                    TypeInfo param_info;
                    if (!type_info(info.param_type, param_info)) return false;
                    if (!same_value_type(stack[base + i].info, param_info)) {
                        return malformed(context +
                                         ": host::print argument type does "
                                         "not match int");
                    }
                }
                TypeInfo return_info;
                if (!type_info(info.return_type, return_info)) return false;
                if (instruction.type_ref == 0) {
                    return malformed(context +
                                     ": CALL_NATIVE print has no result type");
                }
                TypeInfo result_info;
                if (!value_type(instruction.type_ref, result_info, context,
                                "CALL_NATIVE result", false) ||
                    !same_value_type(result_info, return_info)) {
                    return malformed(context +
                                     ": CALL_NATIVE result type does not "
                                     "match int");
                }
                line("mov rax, qword ptr " +
                     mem_of_disp(stack[base].disp));
                line("mov edx, eax");
                line("lea rcx, [rip + .Lrc_print_fmt]");
                line("xor eax, eax");
                line("call printf");
                const U64 after = stack[base].base_off;
                stack.resize(static_cast<std::size_t>(base));
                eval_top = after;
                line("xor eax, eax");
                push_rax(instruction.type_ref, result_info);
                break;
            }
            case rcif::Opcode::LoadFunc: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::SymbolId) {
                    return malformed(context +
                                     ": LOAD_FUNC expects one SymbolId "
                                     "operand");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context +
                                     ": LOAD_FUNC has no result type");
                }
                TypeInfo info;
                if (!value_type(instruction.type_ref, info, context,
                                "LOAD_FUNC result", false)) {
                    return false;
                }
                // The D37 VM/JIT accept only a Function record or a
                // Pointer(Function) record as the loaded value's type.  Mirror
                // that shape check before resolving the static signature.
                U64 function_record = 0;
                if (info.cat == Cat::Function) {
                    function_record = info.function_record;
                } else if (info.cat == Cat::Pointer) {
                    auto pointee = type_by_id_.find(info.pointee);
                    if (pointee != type_by_id_.end() &&
                        pointee->second->kind == rcif::TypeKind::Function) {
                        function_record = info.pointee;
                    }
                }
                if (function_record == 0) {
                    return malformed(context + ": LOAD_FUNC result type " +
                                     info.text +
                                     " is not a Function or "
                                     "Pointer(Function) type");
                }
                const U64 symbol_id = instruction.operands[0].value;
                auto function = function_of_symbol_.find(symbol_id);
                if (function == function_of_symbol_.end()) {
                    return malformed(context + ": LOAD_FUNC symbol " +
                                     std::to_string(symbol_id) +
                                     " does not name a defined function");
                }
                const FunctionPlan& target = plans_.at(function->second);
                FunctionSig loaded;
                if (!parse_function_type(
                        function_record, loaded,
                        context + " LOAD_FUNC target type")) {
                    return false;
                }
                if (!function_signatures_match(loaded, target.sig)) {
                    return malformed(context + ": LOAD_FUNC type does not "
                                              "match the signature of "
                                              "function '" +
                                     target.name + "'");
                }
                // The label may be forwarded (mutual recursion / functions
                // defined later); GNU as resolves local labels across the
                // file.  The value is a raw native function-code address.
                line("lea rax, [rip + " + function_label(target.func_id) +
                     "]");
                push_rax(instruction.type_ref, info);
                break;
            }
            case rcif::Opcode::CallIndirect: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::Immediate) {
                    return malformed(context +
                                     ": CALL_INDIRECT expects one Immediate "
                                     "argc operand");
                }
                const U64 argc = instruction.operands[0].value;
                if (argc > kMaxSlots) {
                    return malformed(context + ": CALL_INDIRECT argc " +
                                     std::to_string(argc) +
                                     " exceeds the AOT stage-2C limit");
                }
                if (stack.size() < argc + 1) {
                    return malformed(context + ": CALL_INDIRECT needs " +
                                     std::to_string(argc + 1) +
                                     " values (function value plus "
                                     "arguments), stack has " +
                                     std::to_string(stack.size()));
                }
                const U64 base = stack.size() - argc - 1;
                const StackValue& function_value = stack[base];
                // The function value is a Function record or a pointer /
                // reference (possibly through a nominal alias) to one; a
                // Method/pointer-to-Method or a non-function handle has no
                // static signature and is rejected before any call is emitted.
                if (function_value.info.function_record == 0 ||
                    function_value.info.function_is_method ||
                    (function_value.info.cat != Cat::Function &&
                     !is_address_cat(function_value.info.cat))) {
                    return malformed(context +
                                     ": CALL_INDIRECT target type " +
                                     function_value.info.text +
                                     " is not a function value or function "
                                     "pointer");
                }
                FunctionSig sig;
                if (!parse_function_type(
                        function_value.info.function_record, sig,
                        context + " CALL_INDIRECT target")) {
                    return false;
                }
                if (argc != sig.params.size()) {
                    return malformed(context + ": CALL_INDIRECT passes " +
                                     std::to_string(argc) +
                                     " argument(s) but the function value's "
                                     "type expects " +
                                     std::to_string(sig.params.size()));
                }
                std::vector<TypeInfo> param_infos(argc);
                std::vector<U64> param_sizes(argc);
                for (U64 i = 0; i < argc; ++i) {
                    if (!value_type(sig.params[i], param_infos[i],
                                    context + " CALL_INDIRECT parameter",
                                    "parameter", false)) {
                        return false;
                    }
                    if (!equivalent_value_types(
                            stack[base + 1 + i].info, param_infos[i])) {
                        return malformed(context + ": argument " +
                                         std::to_string(i + 1) +
                                         " type does not match the function "
                                         "value's parameter type");
                    }
                    param_sizes[i] =
                        param_infos[i].cat == Cat::Aggregate
                            ? align_up(param_infos[i].size, 8)
                            : 8;
                    if (param_sizes[i] == 0) {
                        return malformed(context +
                                         ": CALL_INDIRECT aggregate parameter " +
                                         std::to_string(i + 1) +
                                         " has an invalid size");
                    }
                }
                // The return type is the function type's effective return:
                // void, the Reference record for an lvalue reference, the
                // target value for an rvalue reference, or the declared type.
                TypeInfo return_info;
                return_info.cat = Cat::Void;
                return_info.text = "void";
                return_info.size = 0;
                return_info.align = 1;
                if (sig.effective_return != 0) {
                    if (!value_type(sig.effective_return, return_info, context,
                                    "CALL_INDIRECT return", true)) {
                        return false;
                    }
                }
                const bool has_result = instruction.type_ref != 0;
                TypeInfo result;
                if (has_result) {
                    if (return_info.cat == Cat::Void) {
                        return malformed(context +
                                         ": CALL_INDIRECT has a result type "
                                         "but the function value's type "
                                         "returns void");
                    }
                    if (!value_type(instruction.type_ref, result, context,
                                    "CALL_INDIRECT result", false)) {
                        return false;
                    }
                    if (!equivalent_value_types(result, return_info)) {
                        return malformed(context +
                                         ": CALL_INDIRECT result type does "
                                         "not match the function value's "
                                         "return type");
                    }
                } else if (return_info.cat != Cat::Void) {
                    return malformed(context +
                                     ": CALL_INDIRECT to a non-void function "
                                     "has no result type");
                }

                const bool returns_aggregate =
                    return_info.cat == Cat::Aggregate;
                const U64 after = stack[base].base_off;
                const U64 result_base = align_up(after, 8);
                U64 result_slot = 0;
                U64 result_disp = 0;
                if (has_result) {
                    const U64 bytes = result.cat == Cat::Aggregate
                                          ? result.size
                                          : 8;
                    result_slot = align_up(bytes, 8);
                    if (result_slot == 0) result_slot = 8;
                    result_disp = eval_base + result_base + result_slot;
                }

                U64 arg_bytes = 0;
                for (U64 i = 0; i < argc; ++i) {
                    arg_bytes += param_sizes[i];
                }
                const U64 hidden = returns_aggregate ? 8 : 0;
                const U64 total = arg_bytes + hidden;
                const U64 pad = (total % 16 != 0) ? 8 : 0;
                // Runtime target validation before the argument area is built:
                // a null/empty function value traps, and the generated
                // .Lrc_validate_fn helper rejects any other address that is
                // not a generated function entry (for example a data address
                // smuggled through an explicit pointer cast, or an interior
                // address).  This mirrors the D37 VM/JIT function-handle
                // provenance checks.  R11 keeps the target across the
                // argument pushes: they use only RAX/RDI/RSI/RCX.
                line("mov r11, qword ptr " +
                     mem_of_disp(function_value.disp));
                emit_null_check("r11", ".Lrc_rt_null_function");
                line("call .Lrc_validate_fn");
                line("test rax, rax");
                line("jz .Lrc_rt_bad_function");
                if (pad != 0) line("sub rsp, 8");
                // Same internal ABI as a direct CALL: arguments right to
                // left, an aggregate argument inline roundUp(size, 8), and the
                // hidden aggregate-return destination below the arguments.
                for (U64 i = argc; i-- > 0;) {
                    const StackValue& argument = stack[base + 1 + i];
                    if (param_infos[i].cat == Cat::Aggregate) {
                        line("sub rsp, " + std::to_string(param_sizes[i]));
                        line("lea rdi, [rsp]");
                        line("lea rsi, " + mem_of_disp(argument.disp));
                        line("mov ecx, " +
                             std::to_string(argument.bytes));
                        line("rep movsb");
                    } else {
                        line("mov rax, qword ptr " +
                             mem_of_disp(argument.disp));
                        line("push rax");
                    }
                }
                if (returns_aggregate) {
                    line("lea rax, " + mem_of_disp(result_disp));
                    line("push rax");
                }
                line("call r11");
                const U64 cleanup = total + pad;
                if (cleanup != 0) {
                    line("add rsp, " + std::to_string(cleanup));
                }
                stack.resize(static_cast<std::size_t>(base));
                eval_top = after;
                if (has_result) {
                    StackValue v;
                    v.type_id = instruction.type_ref;
                    v.info = result;
                    v.bytes = result.cat == Cat::Aggregate ? result.size : 8;
                    v.slot = result_slot;
                    v.base_off = after;
                    v.disp = result_disp;
                    eval_top = result_base + result_slot;
                    if (eval_top > max_eval) max_eval = eval_top;
                    if (result.cat != Cat::Aggregate) {
                        emit_normalize(result);
                        line("mov qword ptr " + mem_of_disp(v.disp) + ", rax");
                    }
                    stack.push_back(v);
                }
                break;
            }
            case rcif::Opcode::Ret: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": RET has operands");
                }
                if (instruction.type_ref != 0) {
                    if (plan.hidden_init || plan.hidden_teardown) {
                        return malformed(context +
                                         ": a hidden module init/teardown "
                                         "function must return void");
                    }
                    if (plan.return_info.cat == Cat::Void) {
                        return malformed(context +
                                         ": value RET in a void function");
                    }
                    TypeInfo result;
                    if (!value_type(instruction.type_ref, result, context,
                                    "return", false)) {
                        return false;
                    }
                    if (!equivalent_value_types(result, plan.return_info)) {
                        return malformed(context +
                                         ": RET type does not match the "
                                         "function's declared return type");
                    }
                    StackValue value;
                    if (!pop_value(value)) return false;
                    if (plan.return_info.cat == Cat::Aggregate) {
                        line("mov r10, qword ptr [rbp + 16]");
                        emit_null_check("r10", ".Lrc_rt_null");
                        line("lea rsi, " + mem_of_disp(value.disp));
                        line("mov rdi, r10");
                        line("mov ecx, " +
                             std::to_string(plan.return_info.size));
                        line("rep movsb");
                        line("mov rax, r10");
                    } else {
                        line("mov rax, qword ptr " +
                             mem_of_disp(value.disp));
                        emit_normalize(result);
                    }
                } else if (plan.return_info.cat != Cat::Void) {
                    return malformed(context +
                                     ": void RET in a non-void function");
                }
                line("leave");
                line("ret");
                break;
            }
            case rcif::Opcode::Br: {
                if (instruction.operands.size() != 1 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::BlockId) {
                    return malformed(context +
                                     ": BR expects one BlockId operand");
                }
                if (instruction.type_ref != 0) {
                    return malformed(context + ": BR has a type");
                }
                bool found_block = false;
                for (const rcif::Block& target : function.blocks) {
                    if (target.block_id == instruction.operands[0].value) {
                        found_block = true;
                        break;
                    }
                }
                if (!found_block) {
                    return malformed(context + ": branch target block " +
                                     std::to_string(
                                         instruction.operands[0].value) +
                                     " does not exist");
                }
                line("jmp " + function_label(plan.func_id) + "_b" +
                     std::to_string(instruction.operands[0].value));
                break;
            }
            case rcif::Opcode::CondBr: {
                if (instruction.operands.size() != 2 ||
                    instruction.operands[0].kind !=
                        rcif::OperandKind::BlockId ||
                    instruction.operands[1].kind !=
                        rcif::OperandKind::BlockId) {
                    return malformed(context + ": COND_BR expects two BlockId "
                                              "operands");
                }
                if (instruction.type_ref != 0) {
                    return malformed(context + ": COND_BR has a type");
                }
                for (const rcif::Operand& operand : instruction.operands) {
                    bool found_block = false;
                    for (const rcif::Block& target : function.blocks) {
                        if (target.block_id == operand.value) {
                            found_block = true;
                            break;
                        }
                    }
                    if (!found_block) {
                        return malformed(context + ": branch target block " +
                                         std::to_string(operand.value) +
                                         " does not exist");
                    }
                }
                StackValue condition;
                if (!pop_value(condition)) return false;
                if (condition.info.cat != Cat::Bool) {
                    return malformed(context +
                                     ": COND_BR condition is not bool");
                }
                line("mov rax, qword ptr " + mem_of_disp(condition.disp));
                line("test rax, rax");
                line("jnz " + function_label(plan.func_id) + "_b" +
                     std::to_string(instruction.operands[0].value));
                line("jmp " + function_label(plan.func_id) + "_b" +
                     std::to_string(instruction.operands[1].value));
                break;
            }
            case rcif::Opcode::Pop: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": POP has operands");
                }
                StackValue value;
                if (!pop_value(value)) return false;
                break;
            }
            case rcif::Opcode::Exit: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": EXIT has operands");
                }
                StackValue code;
                if (!pop_value(code)) return false;
                if (code.info.cat != Cat::Int) {
                    return malformed(context +
                                     ": EXIT requires an integer code");
                }
                line("mov rax, qword ptr " + mem_of_disp(code.disp));
                line("mov ecx, eax");
                line("and ecx, 0xff");
                line("call exit");
                break;
            }
            case rcif::Opcode::Unreachable: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": UNREACHABLE has operands");
                }
                if (instruction.type_ref != 0) {
                    return malformed(context + ": UNREACHABLE has a type");
                }
                // M0 F1: a reachable D17 UNREACHABLE is the runtime trap for a
                // non-void function that reaches its implicit end.  The
                // structural forms (immediately after EXIT, or in a dead join)
                // never reach this jump; if they somehow do, the same runtime
                // error is the defined conservative result (exit(1), no
                // abort).
                line("jmp .Lrc_rt_no_return");
                break;
            }
            case rcif::Opcode::New: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": NEW has operands");
                }
                if (instruction.type_ref == 0) {
                    return malformed(context +
                                     ": NEW has no result pointer type");
                }
                TypeInfo pointer;
                if (!value_type(instruction.type_ref, pointer, context,
                                "NEW result", false)) {
                    return false;
                }
                if (pointer.cat != Cat::Pointer) {
                    return malformed(context +
                                     ": NEW result type is not a pointer");
                }
                TypeInfo object;
                if (!value_type(pointer.pointee, object, context, "NEW object",
                                false)) {
                    return false;
                }
                if (object.cat == Cat::Void || object.cat == Cat::Opaque ||
                    object.cat == Cat::Function || object.cat == Cat::Other) {
                    return unsupported(
                        context + ": NEW object type is not an allocatable "
                                  "object");
                }
                StackValue v = allocate(8, pointer);
                v.type_id = instruction.type_ref;
                v.bytes = 8;
                // One zeroed heap object (class/struct/scalar/pointer); libc
                // calloc is the only AOT import used for heap allocation. The
                // runtime registry makes DELETE reject non-heap/stale pointers.
                // The pending-length slot stores the ARRAY_LENGTH value that
                // .Lrc_heap_register copies into the per-node length table;
                // NEW_OBJECT is one element.
                line("mov qword ptr [rip + .Lrc_heap_pending_length], 1");
                line("mov ecx, 1");
                line("mov edx, " + std::to_string(object.size));
                line("call calloc");
                line("test rax, rax");
                line("jz .Lrc_rt_out_of_memory");
                line("mov rcx, rax");
                line("call .Lrc_heap_register");
                line("test rax, rax");
                line("jz .Lrc_rt_out_of_memory");
                line("mov qword ptr " + mem_of_disp(v.disp) + ", rax");
                stack.push_back(v);
                heap_used_ = true;
                break;
            }
            case rcif::Opcode::NewArray: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": NEW_ARRAY has operands");
                }
                if (instruction.type_ref == 0) {
                    return malformed(
                        context + ": NEW_ARRAY has no result pointer type");
                }
                TypeInfo pointer;
                if (!value_type(instruction.type_ref, pointer, context,
                                "NEW_ARRAY result", false)) {
                    return false;
                }
                if (pointer.cat != Cat::Pointer) {
                    return malformed(context +
                                     ": NEW_ARRAY result type is not a pointer");
                }
                TypeInfo element;
                if (!value_type(pointer.pointee, element, context,
                                "NEW_ARRAY element", false)) {
                    return false;
                }
                if (element.cat == Cat::Void || element.cat == Cat::Opaque ||
                    element.cat == Cat::Function || element.cat == Cat::Other) {
                    return unsupported(
                        context + ": NEW_ARRAY element type is not an "
                                  "allocatable element");
                }
                StackValue count;
                if (!pop_value(count)) return false;
                if (count.info.cat != Cat::Int) {
                    return malformed(
                        context + ": NEW_ARRAY element count is not an integer");
                }
                StackValue v = allocate(8, pointer);
                v.type_id = instruction.type_ref;
                v.bytes = 8;
                // M1D-B2b: one calloc(count, element_size) allocation, exactly
                // count elements with no header/cookie. A zero count allocates
                // one element so the returned pointer is a real registered
                // block (all ELEM_ADDR accesses still bounds-check against the
                // allocated byte size). The heap registry makes DELETE reject
                // non-heap/stale/interior pointers.
                const std::string zero_label =
                    function_label(plan.func_id) + "_na_zero_" +
                    std::to_string(block.block_id) + "_" +
                    std::to_string(index);
                const std::uint64_t max_elements =
                    element.size == 0 ? 0 : 0xFFFFFFu / element.size;
                // Save the runtime element count for ARRAY_LENGTH (including a
                // valid zero count) before the zero-count calloc adjustment
                // below replaces rcx with 1.
                line("mov rax, qword ptr " + mem_of_disp(count.disp));
                line("mov qword ptr [rip + .Lrc_heap_pending_length], rax");
                line("mov rcx, qword ptr " + mem_of_disp(count.disp));
                line("test rcx, rcx");
                line("jnz " + zero_label);
                line("mov ecx, 1");
                label(zero_label);
                line("cmp rcx, " + std::to_string(max_elements));
                line("ja .Lrc_rt_out_of_memory");
                line("mov edx, " + std::to_string(element.size));
                line("call calloc");
                line("test rax, rax");
                line("jz .Lrc_rt_out_of_memory");
                line("mov rcx, rax");
                line("call .Lrc_heap_register");
                line("test rax, rax");
                line("jz .Lrc_rt_out_of_memory");
                line("mov qword ptr " + mem_of_disp(v.disp) + ", rax");
                stack.push_back(v);
                heap_used_ = true;
                break;
            }
            case rcif::Opcode::Delete: {
                if (!instruction.operands.empty()) {
                    return malformed(context + ": DELETE has operands");
                }
                StackValue pointer;
                if (!pop_value(pointer)) return false;
                if (pointer.info.cat != Cat::Pointer) {
                    return malformed(
                        context + ": DELETE operand is not a class pointer");
                }
                line("mov rcx, qword ptr " + mem_of_disp(pointer.disp));
                line("call .Lrc_heap_delete");
                line("test eax, eax");
                line("jz .Lrc_rt_bad_delete");
                heap_used_ = true;
                break;
            }
            case rcif::Opcode::ArrayLength: {
                if (!instruction.operands.empty()) {
                    return malformed(context +
                                     ": ARRAY_LENGTH has operands");
                }
                if (instruction.type_ref == 0) {
                    return malformed(
                        context + ": ARRAY_LENGTH has no result type");
                }
                TypeInfo result;
                if (!value_type(instruction.type_ref, result, context,
                                "ARRAY_LENGTH result", false)) {
                    return false;
                }
                if (result.cat != Cat::Int || result.bits != 64) {
                    return malformed(
                        context +
                        ": ARRAY_LENGTH result type is not a 64-bit integer");
                }
                StackValue pointer;
                if (!pop_value(pointer)) return false;
                if (pointer.info.cat != Cat::Pointer) {
                    return malformed(
                        context + ": ARRAY_LENGTH operand is not a pointer");
                }
                StackValue v = allocate(8, result);
                v.type_id = instruction.type_ref;
                v.bytes = 8;
                // .Lrc_heap_length returns length+1 for a live allocation start
                // and 0 for a null/local/stale/interior/foreign pointer (the
                // latter reports E_RUNTIME_BAD_DELETE). A zero-length array is
                // still a success, hence the encoded +1.
                line("mov rcx, qword ptr " + mem_of_disp(pointer.disp));
                line("call .Lrc_heap_length");
                line("test rax, rax");
                line("jz .Lrc_rt_bad_delete");
                line("sub rax, 1");
                line("mov qword ptr " + mem_of_disp(v.disp) + ", rax");
                stack.push_back(v);
                heap_used_ = true;
                break;
            }
            case rcif::Opcode::Field:
            case rcif::Opcode::Elem:
            case rcif::Opcode::Bitcast:
            case rcif::Opcode::CallMethod:
            case rcif::Opcode::Land:
            case rcif::Opcode::Lor:
            case rcif::Opcode::Switch:
            case rcif::Opcode::Throw:
            case rcif::Opcode::TryBegin:
            case rcif::Opcode::TryEnd:
            case rcif::Opcode::Catch:
            case rcif::Opcode::Cleanup:
            case rcif::Opcode::TypeId:
            case rcif::Opcode::Construct:
            case rcif::Opcode::Destruct:
            case rcif::Opcode::Copy:
            case rcif::Opcode::Move:
            case rcif::Opcode::MakeRecord:
            case rcif::Opcode::Extract:
            case rcif::Opcode::MakeArray:
                return unsupported(context + ": D17 opcode " +
                                   opcode_name(instruction.opcode) +
                                   " is not supported by AOT stage 2C");
            default:
                return unsupported(context + ": unknown D17 opcode 0x" +
                                   hex64(instruction.opcode) +
                                   " is not supported by AOT stage 2C");
            }
        }
        if (!stack.empty()) {
            return malformed("function '" + plan.name + "' block " +
                             std::to_string(block.block_id) +
                             " leaves values on the evaluation stack");
        }
    }

    const U64 eval_bytes = align_up(eval_base + max_eval, 16);
    if (eval_bytes > kMaxFrameBytes || eval_bytes + 32 > kMaxFrameBytes) {
        return malformed("function '" + plan.name +
                         "' frame is too large for AOT stage 2B");
    }
    const U64 frame_bytes = eval_bytes + 32; // Windows x64 shadow space

    std::ostringstream header;
    header << function_label(plan.func_id) << ":\n";
    header << "    push rbp\n";
    header << "    mov rbp, rsp\n";
    header << "    sub rsp, " << frame_bytes << "\n";
    if (locals_total > 0) {
        // Local storage starts zeroed, like the D37 VM's fresh cells; this
        // also makes aggregate padding deterministic after partial field
        // initialization.
        header << "    lea rdi, [rbp - " << locals_total << "]\n";
        header << "    xor eax, eax\n";
        header << "    mov ecx, " << locals_total << "\n";
        header << "    rep stosb\n";
    }
    if (plan.heap_bytes > 0) {
        // One program-lifetime heap block per activation for addressable and
        // aggregate locals.  calloc zeroes it, so heap objects start like the
        // D37 VM's fresh cells; every heap local's stack slot is then pointed
        // at its object.  The block is deliberately never freed: a pointer or
        // reference to a callee local that escapes to the caller must stay
        // valid after the callee returns (M0 shared-cell lifetime), so no
        // frame-exit free is allowed.
        header << "    mov ecx, 1\n";
        header << "    mov edx, " << plan.heap_bytes << "\n";
        header << "    call calloc\n";
        header << "    test rax, rax\n";
        header << "    jz .Lrc_rt_out_of_memory\n";
        for (const LocalSlotInfo& local : plan.locals) {
            if (!local.heap) continue;
            header << "    lea rdx, [rax + " << local.heap_offset << "]\n";
            header << "    mov qword ptr [rbp - " << local.disp
                   << "], rdx\n";
        }
    }
    out += header.str();
    out += body.str();
    return true;
}

bool Generator::emit_program(std::string& out) {
    std::ostringstream text;
    text << ".intel_syntax noprefix\n";
    text << ".section .rodata\n";
    text << ".Lrc_print_fmt:\n";
    text << "    .asciz \"%d\\n\"\n";
    // One canonical diagnostic line per runtime-error code.  The stubs in
    // .text pass the address and exact byte length to libc write(), so the
    // strings need no terminator.
    for (const RuntimeErrorDef& def : kRuntimeErrors) {
        text << runtime_message_label(def.suffix) << ":\n";
        text << "    .ascii " << asm_string_literal(runtime_diagnostic(def))
             << "\n";
    }

    bool have_bss = false;
    bool have_data = false;
    for (const rcif::Global& global : globals_.globals) {
        if (global.init_kind == rcif::GlobalInitKind::Const) {
            have_data = true;
        } else {
            have_bss = true;
        }
    }
    auto small_hex = [](U64 value, unsigned digits) {
        std::ostringstream digits_text;
        digits_text << std::hex << std::setfill('0')
                    << std::setw(static_cast<int>(digits)) << value;
        return digits_text.str();
    };
    if (have_bss || heap_used_) {
        text << ".section .bss\n";
        for (const rcif::Global& global : globals_.globals) {
            if (global.init_kind == rcif::GlobalInitKind::Const) continue;
            const GlobalPlan& plan = global_plans_.at(global.global_id);
            text << ".balign " << plan.align << "\n";
            text << global_label(global.global_id) << ":\n";
            text << "    .zero " << plan.size << "\n";
        }
        if (heap_used_) {
            // M1D-B2a live-heap registry (only emitted for programs that use
            // NEW_OBJECT/DELETE).
            text << ".balign 8\n";
            text << ".Lrc_heap_head:\n    .zero 8\n";
            text << ".Lrc_heap_free:\n    .zero 8\n";
            text << ".Lrc_heap_used:\n    .zero 8\n";
            text << ".Lrc_heap_nodes:\n    .zero "
                 << (kHeapRegistryCapacity * 16) << "\n";
            // M1D-B2b new-class-array metadata: one 8-byte element count per
            // registry node index (lengths[i] belongs to node id i+1) and the
            // single pending length copied into that table when a node is
            // registered. The node structure stays 16 bytes, so DELETE's
            // traversal is unchanged.
            text << ".Lrc_heap_lengths:\n    .zero "
                 << (kHeapRegistryCapacity * 8) << "\n";
            text << ".Lrc_heap_pending_length:\n    .zero 8\n";
        }
    }
    if (have_data) {
        text << ".section .data\n";
        for (const rcif::Global& global : globals_.globals) {
            if (global.init_kind != rcif::GlobalInitKind::Const) continue;
            const GlobalPlan& plan = global_plans_.at(global.global_id);
            const TypeInfo& type = plan.type;
            text << ".balign " << plan.align << "\n";
            text << global_label(global.global_id) << ":\n";
            if (type.cat == Cat::Aggregate) {
                // Only the null/zero aggregate initializer is representable.
                text << "    .zero " << plan.size << "\n";
            } else if (type.cat == Cat::Bool) {
                text << "    .byte " << (plan.init_bits & 1) << "\n";
            } else if (type.cat == Cat::Int) {
                const unsigned bytes = type.bits == 0 ? 8 : type.bits / 8;
                const U64 mask = bytes >= 8
                                     ? ~U64{0}
                                     : ((U64{1} << (bytes * 8)) - 1);
                const U64 value = plan.init_bits & mask;
                if (bytes == 1) {
                    text << "    .byte 0x" << small_hex(value, 2) << "\n";
                } else if (bytes == 2) {
                    text << "    .word 0x" << small_hex(value, 4) << "\n";
                } else if (bytes == 4) {
                    text << "    .long 0x" << small_hex(value, 8) << "\n";
                } else {
                    text << "    .quad 0x" << hex64(value) << "\n";
                }
            } else if (type.cat == Cat::Float) {
                if (type.bits == 32) {
                    const float value = static_cast<float>(
                        double_from_bits(plan.init_bits));
                    std::uint32_t bits = 0;
                    std::memcpy(&bits, &value, sizeof(bits));
                    text << "    .long 0x" << small_hex(bits, 8) << "\n";
                } else {
                    text << "    .quad 0x" << hex64(plan.init_bits) << "\n";
                }
            } else {
                // Pointers and references are initialized to null (the only
                // constant address initializer).
                text << "    .quad 0x" << hex64(plan.init_bits) << "\n";
            }
        }
    }

    text << ".text\n";
    text << ".globl main\n";
    text << "main:\n";
    text << "    push rbp\n";
    text << "    mov rbp, rsp\n";
    // Generated functions use RDI/RSI for aggregate copies (rep movsb).
    // Those are callee-saved under the Windows x64 ABI, so the CRT-visible
    // main wrapper preserves them across the internal calls.  All other
    // registers touched by generated code are volatile; XMM6-XMM15 are unused.
    text << "    push rdi\n";
    text << "    push rsi\n";
    // M1D-B2b: when a module teardown function exists, the wrapper needs one
    // extra 16-byte stack slot to hold main's return value across the
    // teardown call (the teardown call's 32-byte shadow space starts at RSP,
    // so the saved value lives at [rsp+32]). Programs without teardown keep
    // the exact pre-teardown wrapper and 32-byte frame.
    const bool has_teardown = teardown_func_id_ != 0;
    text << (has_teardown ? "    sub rsp, 48\n" : "    sub rsp, 32\n");
    if (init_func_id_ != 0) {
        text << "    call " << function_label(init_func_id_) << "\n";
    }
    text << "    call " << function_label(main_func_id_) << "\n";
    if (has_teardown) {
        // The user entry returned normally: run the hidden module teardown
        // (global class-object destructors) exactly once, then restore the
        // entry's return code. An EXIT in the entry or in a destructor calls
        // libc exit directly and never returns here, so teardown is never
        // reached on that path.
        text << "    mov dword ptr [rsp + 32], eax\n";
        text << "    call " << function_label(teardown_func_id_) << "\n";
        text << "    mov eax, dword ptr [rsp + 32]\n";
    }
    text << "    and eax, 0xff\n";
    text << (has_teardown ? "    add rsp, 48\n" : "    add rsp, 32\n");
    text << "    pop rsi\n";
    text << "    pop rdi\n";
    text << "    leave\n";
    text << "    ret\n";

    std::string function_text;
    for (const rcif::Function& function : ir_.functions) {
        auto plan = plans_.find(function.func_id);
        if (plan == plans_.end()) {
            return malformed("function " + std::to_string(function.func_id) +
                             " has no prepared plan");
        }
        function_text += ".p2align 4\n";
        if (!emit_function(function, plan->second, function_text)) {
            return false;
        }
    }
    text << function_text;
    // Runtime-error surface (M0.1).  A trap site jumps to a per-code stub with
    // RSP still 16-byte aligned (inside a generated function the frame is
    // 16-byte aligned and no argument area is live at any trap point); the
    // stub loads the canonical diagnostic's address/length and the stderr file
    // descriptor, then the shared handler calls libc write(2, ...) and
    // exit(1).  A runtime error therefore never reaches abort(), and the
    // process ends with the documented nonzero status 1.
    text << ".Lrc_rt_fail:\n";
    text << "    call write\n";
    text << "    mov ecx, 1\n";
    text << "    call exit\n";
    text << "    ud2\n";
    for (const RuntimeErrorDef& def : kRuntimeErrors) {
        const std::string diagnostic = runtime_diagnostic(def);
        text << runtime_stub_label(def.suffix) << ":\n";
        text << "    lea rdx, [rip + " << runtime_message_label(def.suffix)
             << "]\n";
        text << "    mov r8d, " << diagnostic.size() << "\n";
        text << "    mov ecx, 2\n";
        text << "    jmp .Lrc_rt_fail\n";
    }
    // Indirect-call target validation: a function value must equal the entry
    // address of one of the generated functions.  The admission chain uses
    // RIP-relative LEAs, so no absolute-address relocation is needed in the
    // image.  The helper returns RAX=1 for a valid entry address and RAX=0
    // otherwise (addresses inside a function or data addresses forged through
    // an explicit cast); the caller jumps to .Lrc_rt_bad_function at its
    // normal 16-byte-aligned stack position.
    text << ".Lrc_validate_fn:\n";
    for (const rcif::Function& function : ir_.functions) {
        text << "    lea rax, [rip + " << function_label(function.func_id)
             << "]\n";
        text << "    cmp r11, rax\n";
        text << "    je .Lrc_validate_fn_ok\n";
    }
    text << "    xor eax, eax\n";
    text << "    ret\n";
    text << ".Lrc_validate_fn_ok:\n";
    text << "    mov eax, 1\n";
    text << "    ret\n";

    if (heap_used_) {
        // M1D-B2a live-heap-object registry. A singly linked list of 16-byte
        // nodes (.Lrc_heap_nodes) with a free list; ids are index+1 and 0 is
        // null. .Lrc_heap_register(rcx=ptr) returns ptr (rax) or 0 when the
        // registry is full. .Lrc_heap_delete(rcx=ptr) returns 1 for a null
        // pointer or a live registered object (and calls libc free), 0 for a
        // pointer that is not a live heap object. The registry is only emitted
        // for programs that use NEW_OBJECT/DELETE.
        text << ".Lrc_heap_register:\n";
        text << "    mov r8, rcx\n";
        text << "    mov rax, qword ptr [rip + .Lrc_heap_free]\n";
        text << "    test rax, rax\n";
        text << "    jnz .Lrc_heap_register_free\n";
        text << "    mov rax, qword ptr [rip + .Lrc_heap_used]\n";
        text << "    cmp rax, " << kHeapRegistryCapacity << "\n";
        text << "    jae .Lrc_heap_register_fail\n";
        text << "    lea r9, [rax + 1]\n";
        text << "    mov qword ptr [rip + .Lrc_heap_used], r9\n";
        text << "    jmp .Lrc_heap_register_store\n";
        text << ".Lrc_heap_register_free:\n";
        text << "    mov r9, rax\n";
        text << "    lea r10, [rax - 1]\n";
        text << "    shl r10, 4\n";
        text << "    lea r11, [rip + .Lrc_heap_nodes]\n";
        text << "    mov rdx, qword ptr [r11 + r10 + 8]\n";
        text << "    mov qword ptr [rip + .Lrc_heap_free], rdx\n";
        text << "    mov rax, r9\n";
        text << "    dec rax\n";
        text << ".Lrc_heap_register_store:\n";
        text << "    mov r10, rax\n";
        text << "    shl r10, 4\n";
        text << "    lea r11, [rip + .Lrc_heap_nodes]\n";
        text << "    mov qword ptr [r11 + r10], r8\n";
        // ARRAY_LENGTH metadata: copy the caller's pending length into this
        // node's parallel length slot (node id = index+1).
        text << "    lea r11, [rip + .Lrc_heap_lengths]\n";
        text << "    mov rdx, qword ptr [rip + .Lrc_heap_pending_length]\n";
        text << "    mov qword ptr [r11 + rax*8], rdx\n";
        text << "    lea r11, [rip + .Lrc_heap_nodes]\n";
        text << "    mov rdx, qword ptr [rip + .Lrc_heap_head]\n";
        text << "    mov qword ptr [r11 + r10 + 8], rdx\n";
        text << "    mov qword ptr [rip + .Lrc_heap_head], r9\n";
        text << "    mov rax, r8\n";
        text << "    ret\n";
        text << ".Lrc_heap_register_fail:\n";
        text << "    xor eax, eax\n";
        text << "    ret\n";
        // M1D-B2b new-class-array ARRAY_LENGTH helper. rcx is the pointer to
        // inspect; returns length+1 (rax) when it names a live registered
        // allocation at offset 0, and 0 otherwise (the caller reports
        // E_RUNTIME_BAD_DELETE). A zero-length array therefore still succeeds.
        text << ".Lrc_heap_length:\n";
        text << "    mov r8, rcx\n";
        text << "    test rcx, rcx\n";
        text << "    jz .Lrc_heap_length_fail\n";
        text << "    mov rax, qword ptr [rip + .Lrc_heap_head]\n";
        text << ".Lrc_heap_length_loop:\n";
        text << "    test rax, rax\n";
        text << "    jz .Lrc_heap_length_fail\n";
        text << "    lea r9, [rax - 1]\n";
        text << "    shl r9, 4\n";
        text << "    lea r11, [rip + .Lrc_heap_nodes]\n";
        text << "    cmp qword ptr [r11 + r9], r8\n";
        text << "    je .Lrc_heap_length_found\n";
        text << "    mov rax, qword ptr [r11 + r9 + 8]\n";
        text << "    jmp .Lrc_heap_length_loop\n";
        text << ".Lrc_heap_length_found:\n";
        text << "    lea r9, [rax - 1]\n";
        text << "    lea r11, [rip + .Lrc_heap_lengths]\n";
        text << "    mov rax, qword ptr [r11 + r9*8]\n";
        text << "    add rax, 1\n";
        text << "    ret\n";
        text << ".Lrc_heap_length_fail:\n";
        text << "    xor eax, eax\n";
        text << "    ret\n";
        text << ".Lrc_heap_delete:\n";
        text << "    mov r8, rcx\n";
        text << "    test rcx, rcx\n";
        text << "    jz .Lrc_heap_delete_ok\n";
        text << "    xor r10d, r10d\n";
        text << "    mov rax, qword ptr [rip + .Lrc_heap_head]\n";
        text << ".Lrc_heap_delete_loop:\n";
        text << "    test rax, rax\n";
        text << "    jz .Lrc_heap_delete_fail\n";
        text << "    lea r9, [rax - 1]\n";
        text << "    shl r9, 4\n";
        text << "    lea r11, [rip + .Lrc_heap_nodes]\n";
        text << "    cmp qword ptr [r11 + r9], r8\n";
        text << "    je .Lrc_heap_delete_found\n";
        text << "    mov r10, rax\n";
        text << "    mov rax, qword ptr [r11 + r9 + 8]\n";
        text << "    jmp .Lrc_heap_delete_loop\n";
        text << ".Lrc_heap_delete_found:\n";
        text << "    mov rdx, qword ptr [r11 + r9 + 8]\n";
        text << "    test r10, r10\n";
        text << "    jnz .Lrc_heap_delete_prev\n";
        text << "    mov qword ptr [rip + .Lrc_heap_head], rdx\n";
        text << "    jmp .Lrc_heap_delete_removed\n";
        text << ".Lrc_heap_delete_prev:\n";
        text << "    lea rcx, [r10 - 1]\n";
        text << "    shl rcx, 4\n";
        text << "    mov qword ptr [r11 + rcx + 8], rdx\n";
        text << ".Lrc_heap_delete_removed:\n";
        text << "    mov rdx, qword ptr [rip + .Lrc_heap_free]\n";
        text << "    mov qword ptr [r11 + r9 + 8], rdx\n";
        text << "    mov qword ptr [rip + .Lrc_heap_free], rax\n";
        text << "    sub rsp, 40\n";
        text << "    mov rcx, r8\n";
        text << "    call free\n";
        text << "    add rsp, 40\n";
        text << "    mov eax, 1\n";
        text << "    ret\n";
        text << ".Lrc_heap_delete_fail:\n";
        text << "    xor eax, eax\n";
        text << "    ret\n";
        text << ".Lrc_heap_delete_ok:\n";
        text << "    mov eax, 1\n";
        text << "    ret\n";
    }

    out = text.str();
    return true;
}

bool Generator::run(std::string& out) {
    out.clear();
    try {
        if (!decode_and_validate()) return false;
        if (!build_indexes()) return false;
        if (!prepare_imports()) return false;
        if (!prepare_functions()) return false;
        if (!prepare_globals()) return false;
        if (!prepare_symbols()) return false;
        if (!prepare_entry()) return false;
        if (!prepare_frames()) return false;
        if (!compute_all_stacks()) return false;
        std::string assembly;
        if (!emit_program(assembly)) return false;
        out = std::move(assembly);
        return true;
    } catch (const rcif::Error& error) {
        return malformed(std::string("malformed RCIF1 input: ") + error.what());
    } catch (const std::exception& error) {
        return malformed(std::string("RCIF1 processing failed: ") +
                         error.what());
    }
}

} // namespace

bool emit_aot_x64_assembly(const format::rcif::RcifFile& file,
                           std::string& out_assembly,
                           Diagnostics& diagnostics) {
    out_assembly.clear();
    Generator generator(file, diagnostics);
    std::string assembly;
    if (!generator.run(assembly)) {
        out_assembly.clear();
        return false;
    }
    out_assembly = std::move(assembly);
    return true;
}

} // namespace rc::aot
