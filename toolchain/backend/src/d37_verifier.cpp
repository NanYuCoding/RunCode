#include "rc/backend/d37_verifier.hpp"

#include "rc/format/isa.hpp"
#include "rc/format/rcif.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rc::backend {
namespace {

namespace rcif = rc::format::rcif;
namespace fmt = rc::format;

constexpr const char* kErrVerify = "E_D37_VERIFY";
// Mirror the VM's defensive frame limit.  A larger max_locals makes the
// verifier's local-type table impractical and cannot be executed by the
// stage-1 VM anyway.
constexpr std::uint64_t kMaxLocalSlots = 1u << 20;

struct VerifyError : std::runtime_error {
    explicit VerifyError(const std::string& message) : std::runtime_error(message) {}
};

[[noreturn]] void fail(const std::string& message) { throw VerifyError(message); }

std::string u64(std::uint64_t value) { return std::to_string(value); }

// ---------------------------------------------------------------------------
// Abstract value types
// ---------------------------------------------------------------------------

enum class VKind : std::uint8_t {
    Unknown,
    Void,
    Bool,
    Int,
    Float,
    Double,
    Address,
    Function,
    Aggregate,
    // M4: a never-completed named type (D17 Nominal with base_type_id 0, the
    // canonical opaque record). It has no value representation and no layout;
    // it may only appear as a pointer/reference pointee. Value uses are
    // rejected by the operand/signature/aggregate checks.
    Opaque,
};

struct VType {
    VKind kind = VKind::Unknown;
    std::uint8_t width = 0;      // Int: 8/16/32/64; Bool 1; Float 32; Double 64
    bool is_unsigned = false;
    std::uint64_t size = 0;      // aggregate byte size
    std::uint64_t align = 1;

    // Handles.  An address produced by LOCAL_ADDR/GLOBAL_ADDR/FIELD_ADDR/
    // ELEM_ADDR or by converting a pointer/reference type names its pointee
    // through the module-local type id of the underlying address type.
    bool has_pointee = false;
    std::uint32_t pointee_module = 0;
    std::uint64_t pointee_type_id = 0;

    // Function values (and addresses of function types) carry the module-local
    // Function/Method signature type id.
    bool has_signature = false;
    std::uint32_t signature_module = 0;
    std::uint64_t signature_type_id = 0;

    // When this value's type came from a concrete TYPES record, keep its
    // identity so same-module merges can require the exact record (handles and
    // aggregates with the same runtime shape are still distinct source types).
    bool has_type_id = false;
    std::uint32_t type_id_module = 0;
    std::uint64_t type_id = 0;

    std::uint32_t module = 0; // module that owns pointee/signature/type ids
};

bool is_scalar(const VType& type) {
    return type.kind == VKind::Bool || type.kind == VKind::Int ||
           type.kind == VKind::Float || type.kind == VKind::Double;
}

bool is_numeric(const VType& type) {
    return type.kind == VKind::Int || type.kind == VKind::Float ||
           type.kind == VKind::Double;
}

bool is_int(const VType& type) { return type.kind == VKind::Int; }

bool is_handle(const VType& type) {
    return type.kind == VKind::Address || type.kind == VKind::Function;
}

bool is_aggregate(const VType& type) { return type.kind == VKind::Aggregate; }

std::string describe(const VType& type) {
    switch (type.kind) {
    case VKind::Int:
        return std::string(type.is_unsigned ? "unsigned " : "signed ") +
               std::to_string(type.width) + "-bit integer";
    case VKind::Aggregate:
        return "aggregate(" + u64(type.size) + " bytes)";
    case VKind::Function:
        return "function value";
    case VKind::Address:
        return "pointer/reference";
    case VKind::Float: return "float";
    case VKind::Double: return "double";
    case VKind::Bool: return "bool";
    case VKind::Void: return "void";
    case VKind::Opaque: return "opaque (never-completed) type";
    case VKind::Unknown: return "unknown";
    }
    return "unknown";
}

VType make_void(std::uint32_t module) {
    VType type;
    type.kind = VKind::Void;
    type.module = module;
    type.align = 1;
    return type;
}

VType make_bool(std::uint32_t module) {
    VType type;
    type.kind = VKind::Bool;
    type.width = 1;
    type.size = 1;
    type.align = 1;
    type.module = module;
    return type;
}

VType make_int(std::uint32_t module, std::uint8_t width, bool is_unsigned) {
    VType type;
    type.kind = VKind::Int;
    type.width = width;
    type.is_unsigned = is_unsigned;
    type.size = width == 0 ? 8 : (width / 8);
    type.align = type.size == 0 ? 1 : type.size;
    type.module = module;
    return type;
}

VType make_float(std::uint32_t module, bool is_double) {
    VType type;
    type.kind = is_double ? VKind::Double : VKind::Float;
    type.width = is_double ? 64 : 32;
    type.size = is_double ? 8 : 4;
    type.align = type.size;
    type.module = module;
    return type;
}

VType make_aggregate(std::uint32_t module, std::uint64_t size, std::uint64_t align) {
    VType type;
    type.kind = VKind::Aggregate;
    type.size = size;
    type.align = align == 0 ? 1 : align;
    type.module = module;
    return type;
}

VType make_address(std::uint32_t module) {
    VType type;
    type.kind = VKind::Address;
    type.width = 64;
    type.size = 8;
    type.align = 8;
    type.module = module;
    return type;
}

VType make_function(std::uint32_t module) {
    VType type;
    type.kind = VKind::Function;
    type.width = 64;
    type.size = 8;
    type.align = 8;
    type.module = module;
    return type;
}

// M4 canonical opaque type: no value, no layout. It is never a legal operand
// type; only pointer/reference pointees carry it (as identity).
VType make_opaque(std::uint32_t module) {
    VType type;
    type.kind = VKind::Opaque;
    type.size = 0;
    type.align = 1;
    type.module = module;
    return type;
}

std::uint64_t slot_count(const VType& type) {
    if (type.kind == VKind::Void) return 0;
    if (type.kind == VKind::Aggregate) return (type.size + 7) / 8;
    return 1;
}

// D37's D17-derived numeric promotion: 8/16-bit integers (including unsigned
// char/short) promote to signed int, matching the D17 lowering's
// promote_scalar()/common_scalar_type() (and the VM's promote_integral()).
VType promote_integral(const VType& type) {
    if (type.kind == VKind::Int && (type.width == 8 || type.width == 16)) {
        return make_int(type.module, 32, false);
    }
    return type;
}

VType common_numeric(const VType& left, const VType& right) {
    if (!is_numeric(left) || !is_numeric(right)) return VType{};
    if (left.kind == VKind::Double || right.kind == VKind::Double) {
        return make_float(left.module, true);
    }
    if (left.kind == VKind::Float || right.kind == VKind::Float) {
        return make_float(left.module, false);
    }
    const VType a = promote_integral(left);
    const VType b = promote_integral(right);
    if (a.is_unsigned == b.is_unsigned) {
        return a.width >= b.width ? a : b;
    }
    const VType unsigned_type = a.is_unsigned ? a : b;
    const VType signed_type = a.is_unsigned ? b : a;
    return unsigned_type.width >= signed_type.width ? unsigned_type : signed_type;
}

// ---------------------------------------------------------------------------
// Function signatures and resolved type records
// ---------------------------------------------------------------------------

struct Signature {
    bool valid = false;
    bool is_method = false;
    bool is_void = true;
    std::uint32_t module = 0;
    std::uint64_t type_id = 0;
    std::uint64_t declared_return_type_id = 0;
    VType return_type; // value type (rvalue-reference target unwrapped)
    std::vector<VType> params;
    std::vector<std::uint64_t> param_type_ids;
};

struct TypeInfo {
    VType type;
    bool is_struct = false; // struct/class or a nominal over one
    std::vector<std::uint64_t> field_type_ids;
    std::vector<std::uint64_t> field_offsets;
    bool is_array = false;
    std::uint64_t array_element_type_id = 0;
    bool is_signature = false;
    Signature signature;
};

struct FunctionInfo {
    bool hidden = false;
    bool is_void = true;
    VType return_type;
    Signature signature; // synthetic for the hidden init function
};

struct ModuleState {
    const LoadedModule* mod = nullptr;
    std::uint32_t index = 0;
    std::unordered_map<std::uint64_t, std::size_t> type_index;
    std::vector<TypeInfo> types;
    std::vector<std::uint8_t> type_state; // 0 unvisited, 1 visiting, 2 resolved
    std::vector<FunctionInfo> functions;
};

// ---------------------------------------------------------------------------
// Verifier
// ---------------------------------------------------------------------------

class Verifier {
public:
    Verifier(const LoadedProgram& program, rc::Diagnostics& diagnostics)
        : program_(program), diagnostics_(diagnostics) {}

    bool run();

private:
    // ---- module/type helpers ----
    ModuleState& state(std::uint32_t module_index) {
        if (module_index >= states_.size()) {
            fail("module index " + u64(module_index) +
                 " is outside the loaded program");
        }
        return states_[module_index];
    }
    const ModuleState& state(std::uint32_t module_index) const {
        if (module_index >= states_.size()) {
            fail("module index " + u64(module_index) +
                 " is outside the loaded program");
        }
        return states_[module_index];
    }
    const LoadedModule& module(std::uint32_t module_index) const {
        return *state(module_index).mod;
    }

    const rcif::TypeRecord* raw_record(ModuleState& st, std::uint64_t type_id,
                                       const std::string& what);
    const TypeInfo& resolve_type(ModuleState& st, std::uint64_t type_id,
                                 const std::string& what);
    TypeInfo& resolve_type_mut(ModuleState& st, std::uint64_t type_id,
                               const std::string& what);
    VType type_from_id(ModuleState& st, std::uint64_t type_id,
                       const std::string& what);
    const Signature& direct_signature(ModuleState& st, std::uint64_t type_id,
                                      const std::string& what);
    std::uint64_t direct_address_pointee(ModuleState& st,
                                         std::uint64_t pointer_type_id,
                                         const std::string& what);
    std::uint64_t nominal_root_id(ModuleState& st, std::uint64_t type_id,
                                  const std::string& what);
    std::uint64_t load_func_signature_id(ModuleState& st, std::uint64_t type_id,
                                         const std::string& what);
    // RC-EXP-04: the byte stride of an object pointer's pointee, resolved from
    // the address value's statically known pointee. Fails for void*, function
    // pointers, opaque/incomplete pointees and zero-sized pointees.
    std::uint64_t pointer_stride(const VType& address,
                                 const std::string& what);

    bool deep_agree(const VType& a, const VType& b, int depth);
    bool types_agree(const VType& a, const VType& b);
    bool types_compatible(const VType& a, const VType& b);
    bool assignable(const VType& target, const VType& source);
    bool signatures_equivalent(std::uint32_t module_a, const Signature& a,
                               std::uint32_t module_b, const Signature& b,
                               int depth);
    bool signature_ids_equivalent(std::uint32_t module_a, std::uint64_t a_id,
                                  std::uint32_t module_b, std::uint64_t b_id,
                                  int depth);

    // ---- module/function verification ----
    void verify_initialization_order();
    void verify_type_table(ModuleState& st);
    void verify_constants(ModuleState& st);
    void verify_function_metadata(ModuleState& st);
    void verify_globals(ModuleState& st);
    void verify_imports(ModuleState& st);
    void verify_entry_candidates();
    void verify_code(ModuleState& st, std::uint32_t function_index);

    struct LocalBinding {
        bool set = false;
        VType type;
    };
    struct StackValue {
        VType type;
        bool is_null = false;
    };
    struct StackState {
        std::vector<StackValue> values;
        std::uint64_t slots = 0;
    };
    struct SimResult {
        StackState output;
        std::vector<std::uint32_t> successors;
    };

    void push(StackState& stack, const VType& type, bool is_null,
              std::uint32_t max_stack, const std::string& context);
    StackValue pop(StackState& stack, const std::string& context);
    SimResult simulate(ModuleState& st, const LoadedFunction& fn,
                       const FunctionInfo& info, std::uint32_t function_index,
                       std::uint32_t pc, const StackState& input,
                       bool check_null);

    void verify_instruction_fields(const LoadedFunction& fn, std::uint32_t pc,
                                   const std::string& function_context);
    bool signed_flag_allowed(fmt::RCSOpcode opcode) const;

    // ---- state ----
    const LoadedProgram& program_;
    rc::Diagnostics& diagnostics_;
    std::vector<ModuleState> states_;
    std::vector<std::tuple<std::uint32_t, std::uint64_t, std::uint32_t,
                           std::uint64_t>> signature_active_;
};

// ---------------------------------------------------------------------------
// Type resolution
// ---------------------------------------------------------------------------

const rcif::TypeRecord* Verifier::raw_record(ModuleState& st,
                                             std::uint64_t type_id,
                                             const std::string& what) {
    auto found = st.type_index.find(type_id);
    if (found == st.type_index.end()) {
        fail("module " + u64(st.index) + " " + what + ": type id " +
             u64(type_id) + " is not in the TYPES table");
    }
    return &st.mod->types.types[found->second];
}

TypeInfo& Verifier::resolve_type_mut(ModuleState& st, std::uint64_t type_id,
                                     const std::string& what) {
    if (type_id == 0) {
        fail("module " + u64(st.index) + " " + what +
             ": type id 0 is the reserved no-type id");
    }
    auto found = st.type_index.find(type_id);
    if (found == st.type_index.end()) {
        fail("module " + u64(st.index) + " " + what + ": type id " +
             u64(type_id) + " is not in the TYPES table");
    }
    const std::size_t position = found->second;
    if (st.type_state[position] == 1) {
        fail("module " + u64(st.index) + " " + what + ": type id " +
             u64(type_id) + " is recursively defined by value");
    }
    if (st.type_state[position] == 2) return st.types[position];

    st.type_state[position] = 1;
    const rcif::TypeRecord& record = st.mod->types.types[position];
    TypeInfo info;
    info.type.module = st.index;

    const std::string context = "module " + u64(st.index) + " type " +
                                u64(type_id);

    // Type-level flags that denote non-M0 features.
    const std::uint16_t unsupported_flags =
        rcif::kTypeFlagVirtual | rcif::kTypeFlagOverride |
        rcif::kTypeFlagVtable | rcif::kTypeFlagThreadLocal;
    if ((record.flags & unsupported_flags) != 0) {
        fail(context + ": type flags use virtual/override/vtable/thread-local (" +
             u64(record.flags) + "), which are not part of M0");
    }
    if ((record.flags & ~rcif::kTypeFlagsMask) != 0) {
        fail(context + ": type flags use bits outside the D17 flag mask");
    }

    switch (record.kind) {
    case rcif::TypeKind::Void:
        info.type = make_void(st.index);
        break;
    case rcif::TypeKind::Bool:
        info.type = make_bool(st.index);
        break;
    case rcif::TypeKind::Char:
        info.type = make_int(st.index, 8,
                             (record.flags & rcif::kTypeFlagUnsigned) != 0);
        break;
    case rcif::TypeKind::Short:
        info.type = make_int(st.index, 16,
                             (record.flags & rcif::kTypeFlagUnsigned) != 0);
        break;
    case rcif::TypeKind::Int:
        info.type = make_int(st.index, 32,
                             (record.flags & rcif::kTypeFlagUnsigned) != 0);
        break;
    case rcif::TypeKind::Long:
        info.type = make_int(st.index, 64,
                             (record.flags & rcif::kTypeFlagUnsigned) != 0);
        break;
    case rcif::TypeKind::Float:
        info.type = make_float(st.index, false);
        break;
    case rcif::TypeKind::Double:
        info.type = make_float(st.index, true);
        break;
    case rcif::TypeKind::Enum: {
        if (record.base_type_id != 0) {
            const TypeInfo& base =
                resolve_type(st, record.base_type_id, "enum base");
            if (base.type.kind != VKind::Int) {
                fail(context + ": enum base type id " +
                     u64(record.base_type_id) + " is " +
                     describe(base.type) + ", not an integer type");
            }
            info.type = base.type;
        } else {
            info.type = make_int(st.index, 32, false);
        }
        info.type.module = st.index;
        break;
    }
    case rcif::TypeKind::Nominal: {
        if (record.base_type_id == 0) {
            // M4 canonical opaque record: a never-completed named type used as
            // a pointer/reference target. It has no layout and no value; the
            // pointer/reference itself is an 8-byte address whose pointee
            // identity is this record.
            info.type = make_opaque(st.index);
            break;
        }
        const TypeInfo& base =
            resolve_type(st, record.base_type_id, "nominal base");
        if (base.type.kind == VKind::Void) {
            fail(context + ": nominal type id " + u64(type_id) +
                 " aliases a void type");
        }
        info = base;
        info.type.module = st.index;
        break;
    }
    case rcif::TypeKind::Pointer:
    case rcif::TypeKind::Reference:
    case rcif::TypeKind::RvalueReference: {
        if (record.base_type_id == 0) {
            fail(context + ": pointer/reference type has no target type");
        }
        const rcif::TypeRecord* pointee =
            raw_record(st, record.base_type_id, "pointer target");
        if ((record.kind == rcif::TypeKind::Reference ||
             record.kind == rcif::TypeKind::RvalueReference) &&
            pointee->kind == rcif::TypeKind::Void) {
            fail(context + ": reference type id " + u64(type_id) +
                 " targets void");
        }
        VType type = make_address(st.index);
        type.has_pointee = true;
        type.pointee_module = st.index;
        type.pointee_type_id = record.base_type_id;
        // A function pointer/reference carries the Function/Method signature
        // reached through any nominal aliases of the target.
        const std::uint64_t root =
            nominal_root_id(st, record.base_type_id, "pointer target");
        const rcif::TypeRecord* root_record =
            raw_record(st, root, "pointer target");
        if (root_record->kind == rcif::TypeKind::Function ||
            root_record->kind == rcif::TypeKind::Method) {
            type.has_signature = true;
            type.signature_module = st.index;
            type.signature_type_id = root;
        }
        info.type = type;
        break;
    }
    case rcif::TypeKind::Function:
    case rcif::TypeKind::Method: {
        Signature signature;
        signature.valid = true;
        signature.is_method = record.kind == rcif::TypeKind::Method;
        signature.module = st.index;
        signature.type_id = type_id;
        signature.is_void = true;
        signature.return_type = make_void(st.index);
        std::size_t returns = 0;
        for (const rcif::TypeItem& item : record.items) {
            if (item.role == rcif::TypeItemRole::Return) {
                if (returns != 0) {
                    fail(context + ": function signature has more than one "
                                   "Return item");
                }
                ++returns;
                if (item.type_id == 0) {
                    fail(context + ": function signature Return item has "
                                   "type id 0");
                }
                signature.declared_return_type_id = item.type_id;
                const rcif::TypeRecord* return_record =
                    raw_record(st, item.type_id, "signature return");
                if (return_record->kind == rcif::TypeKind::Void) {
                    signature.is_void = true;
                    signature.return_type = make_void(st.index);
                } else if (return_record->kind ==
                           rcif::TypeKind::RvalueReference) {
                    if (return_record->base_type_id == 0) {
                        fail(context + ": rvalue-reference return has no "
                                       "target type");
                    }
                    const TypeInfo& target =
                        resolve_type(st, return_record->base_type_id,
                                     "rvalue-reference return target");
                    if (target.type.kind == VKind::Void) {
                        fail(context + ": rvalue-reference return targets "
                                       "void");
                    }
                    if (target.type.kind == VKind::Opaque) {
                        fail(context + ": rvalue-reference return targets an "
                                       "opaque never-completed type, which "
                                       "has no returnable value");
                    }
                    signature.is_void = false;
                    signature.return_type = target.type;
                } else {
                    const TypeInfo& returned =
                        resolve_type(st, item.type_id, "signature return");
                    if (returned.type.kind == VKind::Void) {
                        signature.is_void = true;
                        signature.return_type = make_void(st.index);
                    } else if (returned.type.kind == VKind::Opaque) {
                        fail(context + ": function signature return type id " +
                             u64(item.type_id) +
                             " is an opaque never-completed type; a return "
                             "must be a pointer/reference or a complete value");
                    } else {
                        signature.is_void = false;
                        signature.return_type = returned.type;
                    }
                }
            } else if (item.role == rcif::TypeItemRole::Parameter) {
                if (item.type_id == 0) {
                    fail(context + ": function signature Parameter item has "
                                   "type id 0");
                }
                const TypeInfo& parameter =
                    resolve_type(st, item.type_id, "signature parameter");
                if (parameter.type.kind == VKind::Void) {
                    fail(context + ": function signature parameter type id " +
                         u64(item.type_id) + " is void");
                }
                if (parameter.type.kind == VKind::Opaque) {
                    fail(context + ": function signature parameter type id " +
                         u64(item.type_id) +
                         " is an opaque never-completed type; a parameter "
                         "must be a pointer/reference or a complete value");
                }
                signature.params.push_back(parameter.type);
                signature.param_type_ids.push_back(item.type_id);
            } else {
                fail(context + ": function signature contains a non-"
                               "Return/Parameter item (role " +
                     u64(static_cast<unsigned>(item.role)) +
                     "); methods/generics/captures are not part of M0");
            }
        }
        if (returns != 1) {
            fail(context + ": function signature must carry exactly one "
                           "Return item");
        }
        info.type = make_function(st.index);
        info.type.has_signature = true;
        info.type.signature_module = st.index;
        info.type.signature_type_id = type_id;
        info.is_signature = true;
        info.signature = std::move(signature);
        break;
    }
    case rcif::TypeKind::Array: {
        if (record.base_type_id == 0) {
            fail(context + ": array type has no element type");
        }
        const TypeInfo& element =
            resolve_type(st, record.base_type_id, "array element");
        if (element.type.kind == VKind::Void) {
            fail(context + ": array element type id " +
                 u64(record.base_type_id) + " is void");
        }
        if (element.type.kind == VKind::Opaque) {
            fail(context + ": array element type id " +
                 u64(record.base_type_id) +
                 " is an opaque never-completed type; an element needs a "
                 "complete layout");
        }
        if (record.array_bounds.empty()) {
            fail(context + ": array type has no array bounds");
        }
        std::uint64_t count = 1;
        for (std::uint64_t bound : record.array_bounds) {
            if (bound == 0) {
                count = 0;
                break;
            }
            if (count > std::numeric_limits<std::uint64_t>::max() / bound) {
                fail(context + ": array element count overflows");
            }
            count *= bound;
        }
        if (count == 0) {
            fail(context + ": zero-length array types have zero-size "
                           "aggregate values and are not part of M0");
        }
        if (element.type.size == 0 ||
            element.type.size >
                std::numeric_limits<std::uint64_t>::max() / count) {
            fail(context + ": array byte size overflows");
        }
        const std::uint64_t size = element.type.size * count;
        if (size == 0) {
            fail(context + ": array type has zero byte size");
        }
        info.type = make_aggregate(st.index, size, element.type.align);
        info.is_array = true;
        info.array_element_type_id = record.base_type_id;
        break;
    }
    case rcif::TypeKind::Struct:
    case rcif::TypeKind::Class: {
        if (record.base_type_id != 0) {
            fail(context + ": struct/class inheritance is not part of M0");
        }
        std::uint64_t offset = 0;
        std::uint64_t max_align = 1;
        std::size_t fields = 0;
        for (const rcif::TypeItem& item : record.items) {
            if (item.role != rcif::TypeItemRole::Field) {
                fail(context + ": struct/class contains a non-field item "
                               "(role " +
                     u64(static_cast<unsigned>(item.role)) +
                     "); methods/nested types are not part of M0");
            }
            if (item.type_id == 0) {
                fail(context + ": struct field has type id 0");
            }
            const TypeInfo& field =
                resolve_type(st, item.type_id, "struct field");
            if (field.type.kind == VKind::Void) {
                fail(context + ": struct field type id " + u64(item.type_id) +
                     " is void");
            }
            if (field.type.kind == VKind::Opaque) {
                fail(context + ": struct field type id " + u64(item.type_id) +
                     " is an opaque never-completed type; a field needs a "
                     "complete layout");
            }
            const std::uint64_t alignment =
                field.type.align == 0 ? 1 : field.type.align;
            if (offset >
                std::numeric_limits<std::uint64_t>::max() - (alignment - 1)) {
                fail(context + ": struct layout overflows");
            }
            const std::uint64_t aligned =
                (offset + alignment - 1) / alignment * alignment;
            if (aligned >
                std::numeric_limits<std::uint64_t>::max() - field.type.size) {
                fail(context + ": struct layout overflows");
            }
            info.field_type_ids.push_back(item.type_id);
            info.field_offsets.push_back(aligned);
            offset = aligned + field.type.size;
            if (alignment > max_align) max_align = alignment;
            ++fields;
        }
        info.is_struct = true;
        if (fields == 0) {
            info.type = make_aggregate(st.index, 1, 1);
        } else {
            if (offset >
                std::numeric_limits<std::uint64_t>::max() - (max_align - 1)) {
                fail(context + ": struct layout overflows");
            }
            std::uint64_t size = (offset + max_align - 1) / max_align * max_align;
            if (size == 0) size = 1;
            info.type = make_aggregate(st.index, size, max_align);
        }
        break;
    }
    case rcif::TypeKind::TypeParam:
    case rcif::TypeKind::Group:
    case rcif::TypeKind::Pack:
    default:
        fail(context + ": type kind " +
             u64(static_cast<unsigned>(record.kind)) +
             " (type parameter/group/pack) is not part of M0");
    }

    st.types[position] = std::move(info);
    st.type_state[position] = 2;
    return st.types[position];
}

const TypeInfo& Verifier::resolve_type(ModuleState& st, std::uint64_t type_id,
                                       const std::string& what) {
    return resolve_type_mut(st, type_id, what);
}

VType Verifier::type_from_id(ModuleState& st, std::uint64_t type_id,
                             const std::string& what) {
    VType type = resolve_type(st, type_id, what).type;
    type.has_type_id = true;
    type.type_id_module = st.index;
    type.type_id = type_id;
    type.module = st.index;
    return type;
}

std::uint64_t Verifier::pointer_stride(const VType& address,
                                       const std::string& what) {
    if (address.kind != VKind::Address) {
        fail(what + ": pointer arithmetic requires a pointer/address operand, "
                   "got " + describe(address));
    }
    if (!address.has_pointee) {
        fail(what + ": pointer arithmetic operand has no statically known "
                   "pointee type");
    }
    VType pointee = type_from_id(state(address.pointee_module),
                                 address.pointee_type_id,
                                 what + " pointee");
    if (pointee.kind == VKind::Void || pointee.kind == VKind::Function ||
        pointee.kind == VKind::Opaque) {
        fail(what + ": pointer arithmetic requires a complete object pointee, "
                   "got " + describe(pointee));
    }
    if (pointee.size == 0) {
        fail(what + ": pointer arithmetic pointee has zero size");
    }
    return pointee.size;
}

std::uint64_t Verifier::nominal_root_id(ModuleState& st, std::uint64_t type_id,
                                        const std::string& what) {
    std::unordered_set<std::uint64_t> visited;
    std::uint64_t current = type_id;
    while (true) {
        if (current == 0) fail("module " + u64(st.index) + " " + what +
                               ": type id 0");
        if (!visited.insert(current).second) {
            fail("module " + u64(st.index) + " " + what + ": nominal type "
                 "cycle at type id " + u64(current));
        }
        const rcif::TypeRecord* record = raw_record(st, current, what);
        if (record->kind != rcif::TypeKind::Nominal) return current;
        // M4 opaque nominal (no underlying type) is its own root: there is no
        // further alias to follow and it cannot reach a Function record.
        if (record->base_type_id == 0) return current;
        current = record->base_type_id;
    }
}

const Signature& Verifier::direct_signature(ModuleState& st,
                                            std::uint64_t type_id,
                                            const std::string& what) {
    if (type_id == 0) {
        fail("module " + u64(st.index) + " " + what +
             ": signature type id 0 is not a Function/Method type");
    }
    const rcif::TypeRecord* record = raw_record(st, type_id, what);
    if (record->kind != rcif::TypeKind::Function &&
        record->kind != rcif::TypeKind::Method) {
        fail("module " + u64(st.index) + " " + what + ": type id " +
             u64(type_id) + " is not a Function/Method record");
    }
    const TypeInfo& info = resolve_type(st, type_id, what);
    if (!info.is_signature) {
        fail("module " + u64(st.index) + " " + what + ": type id " +
             u64(type_id) + " did not resolve to a signature");
    }
    return info.signature;
}

std::uint64_t Verifier::direct_address_pointee(ModuleState& st,
                                               std::uint64_t pointer_type_id,
                                               const std::string& what) {
    if (pointer_type_id == 0) {
        fail("module " + u64(st.index) + " " + what +
             ": pointer type id 0 is not a pointer/reference type");
    }
    const rcif::TypeRecord* record =
        raw_record(st, pointer_type_id, what);
    if (record->kind != rcif::TypeKind::Pointer &&
        record->kind != rcif::TypeKind::Reference &&
        record->kind != rcif::TypeKind::RvalueReference) {
        fail("module " + u64(st.index) + " " + what + ": type id " +
             u64(pointer_type_id) + " is not a pointer/reference type");
    }
    if (record->base_type_id == 0) {
        fail("module " + u64(st.index) + " " + what + ": pointer type id " +
             u64(pointer_type_id) + " has no pointee type");
    }
    raw_record(st, record->base_type_id, "pointer pointee");
    return record->base_type_id;
}

std::uint64_t Verifier::load_func_signature_id(ModuleState& st,
                                               std::uint64_t type_id,
                                               const std::string& what) {
    if (type_id == 0) {
        fail("module " + u64(st.index) + " " + what + ": type id 0");
    }
    const rcif::TypeRecord* record = raw_record(st, type_id, what);
    if (record->kind == rcif::TypeKind::Function ||
        record->kind == rcif::TypeKind::Method) {
        return type_id;
    }
    if (record->kind == rcif::TypeKind::Pointer) {
        if (record->base_type_id == 0) {
            fail("module " + u64(st.index) + " " + what +
                 ": function pointer type has no target");
        }
        const rcif::TypeRecord* target =
            raw_record(st, record->base_type_id, what);
        if (target->kind == rcif::TypeKind::Function ||
            target->kind == rcif::TypeKind::Method) {
            return record->base_type_id;
        }
    }
    fail("module " + u64(st.index) + " " + what + ": type id " +
         u64(type_id) + " is not a Function/Method or Pointer(Function) type");
}

// ---------------------------------------------------------------------------
// Type identity / assignability
// ---------------------------------------------------------------------------

bool Verifier::signature_ids_equivalent(std::uint32_t module_a,
                                        std::uint64_t a_id,
                                        std::uint32_t module_b,
                                        std::uint64_t b_id, int depth) {
    if (a_id == 0 || b_id == 0) return false;
    if (module_a == module_b && a_id == b_id) return true;
    ModuleState& sa = state(module_a);
    ModuleState& sb = state(module_b);
    const TypeInfo& ia = resolve_type(sa, a_id, "function value signature");
    const TypeInfo& ib = resolve_type(sb, b_id, "function value signature");
    if (!ia.is_signature || !ib.is_signature) return false;
    return signatures_equivalent(module_a, ia.signature, module_b,
                                 ib.signature, depth);
}

bool Verifier::signatures_equivalent(std::uint32_t module_a,
                                     const Signature& a,
                                     std::uint32_t module_b,
                                     const Signature& b, int depth) {
    if (depth > 32) {
        fail("function signature comparison exceeds the verifier depth limit");
    }
    if (!a.valid || !b.valid) return false;

    const auto pair = std::make_tuple(module_a, a.type_id, module_b, b.type_id);
    const bool track_pair = a.type_id != 0 && b.type_id != 0;
    if (track_pair) {
        if (std::find(signature_active_.begin(), signature_active_.end(),
                      pair) != signature_active_.end()) {
            return true; // coinductive recursive signature
        }
        signature_active_.push_back(pair);
    }

    bool equivalent = false;
    do {
        if (a.is_void != b.is_void) break;
        if (a.declared_return_type_id == 0 ||
            b.declared_return_type_id == 0) {
            break;
        }
        VType return_a =
            type_from_id(state(module_a), a.declared_return_type_id,
                         "signature return");
        VType return_b =
            type_from_id(state(module_b), b.declared_return_type_id,
                         "signature return");
        bool return_ok = false;
        if (module_a == module_b) {
            return_ok = types_compatible(return_a, return_b);
        } else {
            return_ok = deep_agree(return_a, return_b, depth + 1);
        }
        if (!return_ok) break;
        if (a.params.size() != b.params.size()) break;
        bool params_ok = true;
        for (std::size_t i = 0; i < a.params.size(); ++i) {
            bool ok = false;
            if (module_a == module_b) {
                ok = types_compatible(a.params[i], b.params[i]);
            } else {
                ok = deep_agree(a.params[i], b.params[i], depth + 1);
            }
            if (!ok) {
                params_ok = false;
                break;
            }
        }
        if (!params_ok) break;
        equivalent = true;
    } while (false);

    if (track_pair) signature_active_.pop_back();
    return equivalent;
}

bool Verifier::deep_agree(const VType& a, const VType& b, int depth) {
    if (depth > 64) return true;
    if (is_handle(a) || is_handle(b)) {
        if (!is_handle(a) || !is_handle(b)) return false;
        if (a.has_signature || b.has_signature) {
            if (!a.has_signature || !b.has_signature) return false;
            if (!signature_ids_equivalent(a.signature_module,
                                          a.signature_type_id,
                                          b.signature_module,
                                          b.signature_type_id, depth + 1)) {
                return false;
            }
        }
        if (a.has_pointee && b.has_pointee) {
            VType pa = type_from_id(state(a.pointee_module),
                                    a.pointee_type_id, "address pointee");
            VType pb = type_from_id(state(b.pointee_module),
                                    b.pointee_type_id, "address pointee");
            if (!deep_agree(pa, pb, depth + 1)) return false;
        } else if (a.has_pointee != b.has_pointee) {
            // A Function record and a Pointer(Function) with the same
            // signature denote the same 8-byte handle in D37.
            const bool a_function = a.kind == VKind::Function;
            const bool b_function = b.kind == VKind::Function;
            if (!(a_function || b_function)) return false;
        }
        return true;
    }
    if (a.kind != b.kind) return false;
    switch (a.kind) {
    case VKind::Unknown: return false;
    case VKind::Void: return true;
    case VKind::Opaque:
        // Opaque identity is the D17 record itself. Same-module pointers to the
        // same never-completed type agree; distinct opaque records (or one
        // from another module) do not merge.
        return a.has_type_id && b.has_type_id &&
               a.type_id_module == b.type_id_module &&
               a.type_id == b.type_id;
    case VKind::Bool: return true;
    case VKind::Float: return true;
    case VKind::Double: return true;
    case VKind::Int:
        return a.width == b.width && a.is_unsigned == b.is_unsigned;
    case VKind::Aggregate:
        if (a.has_type_id && b.has_type_id &&
            a.type_id_module == b.type_id_module &&
            a.type_id != b.type_id) {
            return false;
        }
        return a.size == b.size;
    case VKind::Address:
    case VKind::Function:
        break; // handled above
    }
    return false;
}

bool Verifier::types_agree(const VType& a, const VType& b) {
    if (a.has_type_id && b.has_type_id &&
        a.type_id_module == b.type_id_module) {
        if (a.type_id != b.type_id) return false;
    }
    return deep_agree(a, b, 0);
}

// Type agreement for stack values, locals, globals and pointees.  Scalar and
// aggregate types keep their exact source identity (so two distinct structs
// of the same size do not merge), while pointer/reference/function handles
// follow D37's value model: an address to T and a reference to T are the same
// 8-byte handle, and a Function value and a Pointer(Function) are the same
// handle when their signatures agree.  The pointee/signature identity is still
// checked, so int* and long* (or two different function signatures) do not
// agree.
bool Verifier::types_compatible(const VType& a, const VType& b) {
    if (is_handle(a) || is_handle(b)) {
        return is_handle(a) && is_handle(b) && deep_agree(a, b, 0);
    }
    return types_agree(a, b);
}

bool Verifier::assignable(const VType& target, const VType& source) {
    if (target.kind == VKind::Unknown || target.kind == VKind::Void ||
        source.kind == VKind::Unknown || source.kind == VKind::Void) {
        return false;
    }
    if (is_scalar(target)) return is_scalar(source);
    if (is_handle(target)) {
        if (!is_handle(source)) return false;
        if (target.has_signature) {
            if (!source.has_signature) return false;
            return signature_ids_equivalent(target.signature_module,
                                            target.signature_type_id,
                                            source.signature_module,
                                            source.signature_type_id, 0);
        }
        // A data pointer/reference target never accepts a function handle:
        // D37's handle class is uniform at run time, but the source type
        // system (and the D17 lowering) distinguishes function values from
        // data addresses.  An explicit CONVERT (for example Function to
        // void*) produces an Address target type carrying the target pointee.
        if (source.has_signature) return false;
        if (target.has_pointee && source.has_pointee) {
            const VType target_pointee =
                type_from_id(state(target.pointee_module),
                             target.pointee_type_id, "assignment target pointee");
            const VType source_pointee =
                type_from_id(state(source.pointee_module),
                             source.pointee_type_id, "assignment source pointee");
            return deep_agree(target_pointee, source_pointee, 0);
        }
        if (target.has_pointee != source.has_pointee) return false;
        return true;
    }
    if (is_aggregate(target)) {
        if (!is_aggregate(source) || target.size != source.size) return false;
        // The VM copies aggregate byte blocks of equal size, but the source
        // type system treats each struct/array type as nominal.  Within one
        // module require the same record; across modules the loader only
        // exposes layout-compatible sizes, so size is the available check.
        if (target.has_type_id && source.has_type_id &&
            target.type_id_module == source.type_id_module &&
            target.type_id != source.type_id) {
            return false;
        }
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Module-level verification
// ---------------------------------------------------------------------------

void Verifier::verify_initialization_order() {
    if (program_.init_order.size() != program_.modules.size()) {
        fail("loaded program init order lists " +
             u64(program_.init_order.size()) + " module(s), but " +
             u64(program_.modules.size()) + " module(s) were selected");
    }
    std::vector<bool> seen(program_.modules.size(), false);
    for (std::uint32_t index : program_.init_order) {
        if (index >= program_.modules.size()) {
            fail("loaded program init order contains module index " +
                 u64(index) + " outside the selected modules");
        }
        if (seen[index]) {
            fail("loaded program init order lists module " + u64(index) +
                 " more than once");
        }
        seen[index] = true;
    }
    for (std::size_t i = 0; i < seen.size(); ++i) {
        if (!seen[i]) {
            fail("loaded program init order omits selected module " +
                 u64(i));
        }
    }
}

void Verifier::verify_type_table(ModuleState& st) {
    const LoadedModule& mod = *st.mod;
    st.types.resize(mod.types.types.size());
    st.type_state.assign(mod.types.types.size(), 0);
    for (std::size_t i = 0; i < mod.types.types.size(); ++i) {
        const rcif::TypeRecord& record = mod.types.types[i];
        if (record.type_id == 0) {
            fail("module " + u64(st.index) + " type table entry " +
                 u64(i) + " uses the reserved type id 0");
        }
        if (static_cast<unsigned>(record.kind) >
            static_cast<unsigned>(rcif::kTypeKindMax)) {
            fail("module " + u64(st.index) + " type id " +
                 u64(record.type_id) + " uses unknown type kind " +
                 u64(static_cast<unsigned>(record.kind)));
        }
        if (!st.type_index.emplace(record.type_id, i).second) {
            fail("module " + u64(st.index) + " type table contains type id " +
                 u64(record.type_id) + " more than once");
        }
    }
    for (std::size_t i = 0; i < mod.types.types.size(); ++i) {
        const rcif::TypeRecord& record = mod.types.types[i];
        const std::string context = "module " + u64(st.index) + " type " +
                                    u64(record.type_id);
        const bool integer_kind =
            record.kind == rcif::TypeKind::Char ||
            record.kind == rcif::TypeKind::Short ||
            record.kind == rcif::TypeKind::Int ||
            record.kind == rcif::TypeKind::Long;
        if ((record.flags & rcif::kTypeFlagUnsigned) != 0 && !integer_kind) {
            fail(context + ": the unsigned flag is only valid on "
                 "Char/Short/Int/Long type records");
        }
        if (record.kind != rcif::TypeKind::Array &&
            !record.array_bounds.empty()) {
            fail(context + ": array bounds are present on a non-array type "
                 "record");
        }
        if (record.type_param_index != 0) {
            fail(context + ": type_param_index is nonzero on a non-TypeParam "
                 "type record");
        }
        switch (record.kind) {
        case rcif::TypeKind::Void:
        case rcif::TypeKind::Bool:
        case rcif::TypeKind::Char:
        case rcif::TypeKind::Short:
        case rcif::TypeKind::Int:
        case rcif::TypeKind::Long:
        case rcif::TypeKind::Float:
        case rcif::TypeKind::Double:
        case rcif::TypeKind::Pointer:
        case rcif::TypeKind::Reference:
        case rcif::TypeKind::RvalueReference:
        case rcif::TypeKind::Nominal:
            if (!record.items.empty()) {
                fail(context + ": non-aggregate/non-signature type record "
                     "carries type items");
            }
            break;
        case rcif::TypeKind::Enum:
            for (const rcif::TypeItem& item : record.items) {
                if (item.role != rcif::TypeItemRole::EnumValue) {
                    fail(context + ": enum type record carries a non-"
                         "EnumValue item (role " +
                         u64(static_cast<unsigned>(item.role)) + ")");
                }
            }
            break;
        case rcif::TypeKind::Function:
        case rcif::TypeKind::Method:
            if (record.base_type_id != 0) {
                fail(context + ": Function/Method type record has a base "
                     "type id");
            }
            break;
        case rcif::TypeKind::Array:
            if (record.base_type_id == 0) {
                fail(context + ": array type record has no element type");
            }
            break;
        case rcif::TypeKind::Struct:
        case rcif::TypeKind::Class:
            break;
        default:
            break;
        }
        if ((record.kind == rcif::TypeKind::Void ||
             record.kind == rcif::TypeKind::Bool ||
             record.kind == rcif::TypeKind::Char ||
             record.kind == rcif::TypeKind::Short ||
             record.kind == rcif::TypeKind::Int ||
             record.kind == rcif::TypeKind::Long ||
             record.kind == rcif::TypeKind::Float ||
             record.kind == rcif::TypeKind::Double) &&
            record.base_type_id != 0) {
            fail(context + ": scalar type record has a base type id");
        }
        resolve_type(st, record.type_id, "type table entry " + u64(i));
    }
}

void Verifier::verify_constants(ModuleState& st) {
    const LoadedModule& mod = *st.mod;
    for (std::size_t i = 0; i < mod.constants.constants.size(); ++i) {
        const rcif::Constant& constant = mod.constants.constants[i];
        const std::string context = "module " + u64(st.index) +
                                    " constant " + u64(i);
        switch (constant.kind) {
        case rcif::ConstKind::I64:
        case rcif::ConstKind::U64:
        case rcif::ConstKind::F64:
        case rcif::ConstKind::Null:
            break;
        case rcif::ConstKind::String:
        case rcif::ConstKind::Bytes:
        case rcif::ConstKind::TypeRef:
            fail(context + ": " +
                 (constant.kind == rcif::ConstKind::String
                      ? std::string("string")
                      : constant.kind == rcif::ConstKind::Bytes
                            ? std::string("bytes")
                            : std::string("type-reference")) +
                 " constants are not part of M0");
        default:
            fail(context + ": unknown constant kind " +
                 u64(static_cast<unsigned>(constant.kind)));
        }
        if (constant.type_ref != 0) {
            const TypeInfo& declared =
                resolve_type(st, constant.type_ref, "constant " + u64(i) +
                             " type");
            switch (constant.kind) {
            case rcif::ConstKind::I64:
            case rcif::ConstKind::U64:
                if (declared.type.kind != VKind::Bool &&
                    declared.type.kind != VKind::Int) {
                    fail(context + ": integer constant is declared with " +
                         describe(declared.type));
                }
                break;
            case rcif::ConstKind::F64:
                if (declared.type.kind != VKind::Float &&
                    declared.type.kind != VKind::Double) {
                    fail(context + ": floating-point constant is declared "
                         "with " + describe(declared.type));
                }
                break;
            case rcif::ConstKind::Null:
                if (declared.type.kind == VKind::Void) {
                    fail(context + ": null constant is declared with void "
                         "type");
                }
                break;
            default:
                break;
            }
        }
    }
}

void Verifier::verify_function_metadata(ModuleState& st) {
    const LoadedModule& mod = *st.mod;
    const std::size_t function_count = mod.functions.size();
    st.functions.resize(function_count);
    std::vector<const LoadedSymbol*> defining(function_count, nullptr);

    for (std::size_t i = 0; i < mod.symbols.size(); ++i) {
        const LoadedSymbol& symbol = mod.symbols[i];
        if (symbol.kind != fmt::RcsSymbolKind::Func) continue;
        const std::string context = "module " + u64(st.index) +
                                    " function symbol '" + symbol.name + "'";
        if (!symbol.has_definition) {
            fail(context + " has no definition");
        }
        if (symbol.definition_index >= function_count) {
            fail(context + " defines function " +
                 u64(symbol.definition_index) + " outside the function table");
        }
        const LoadedFunction& target =
            mod.functions[symbol.definition_index];
        if (target.hidden_init || target.hidden_teardown) {
            fail(context + " points at a hidden symbol-less init/teardown "
                 "function");
        }
        if (defining[symbol.definition_index] != nullptr) {
            fail(context + " and another D39 Func symbol both define function " +
                 u64(symbol.definition_index));
        }
        defining[symbol.definition_index] = &symbol;
    }

    std::size_t hidden_count = 0;
    std::size_t hidden_teardown_count = 0;
    for (std::size_t i = 0; i < function_count; ++i) {
        const LoadedFunction& function = mod.functions[i];
        const std::string context = "module " + u64(st.index) +
                                    " function " + u64(i);
        FunctionInfo info;

        if (function.symbol_id == 0 && !function.hidden_init &&
            !function.hidden_teardown) {
            fail(context + ": symbol_id 0 function is not marked hidden_init or "
                 "hidden_teardown");
        }
        if (function.hidden_init && function.hidden_teardown) {
            fail(context + ": function is marked as both hidden init and hidden "
                 "teardown");
        }
        if (function.hidden_init || function.hidden_teardown) {
            const char* kind = function.hidden_teardown ? "teardown" : "init";
            if (function.hidden_teardown) {
                ++hidden_teardown_count;
                if (hidden_teardown_count > 1) {
                    fail("module " + u64(st.index) + " contains more than one "
                         "hidden symbol-less teardown function");
                }
            } else {
                ++hidden_count;
                if (hidden_count > 1) {
                    fail("module " + u64(st.index) + " contains more than one "
                         "hidden symbol-less init function");
                }
            }
            if (function.symbol_id != 0) {
                fail(context + ": hidden " + kind +
                     " function has nonzero symbol_id " +
                     u64(function.symbol_id));
            }
            if (defining[i] != nullptr) {
                fail(context + ": the hidden " + kind +
                     " function must not have a D39 Func symbol");
            }
            if (function.parameter_count != 0) {
                fail(context + ": hidden " + kind + " function takes " +
                     u64(function.parameter_count) + " parameter(s)");
            }
            if (function.return_type_id != 0) {
                fail(context + ": hidden " + kind +
                     " function has return_type_id " +
                     u64(function.return_type_id) + " (must be 0)");
            }
            if (function.parameter_count > function.max_locals) {
                fail(context + ": parameter_count exceeds max_locals");
            }
            if (function.max_locals > kMaxLocalSlots) {
                fail(context + ": max_locals " +
                     u64(function.max_locals) + " exceeds the verifier limit");
            }
            info.hidden = true;
            info.is_void = true;
            info.return_type = make_void(st.index);
            info.signature.valid = true;
            info.signature.is_void = true;
            info.signature.module = st.index;
            info.signature.type_id = 0;
            info.signature.declared_return_type_id = 0;
            info.signature.return_type = make_void(st.index);
            st.functions[i] = std::move(info);
            continue;
        }

        if (function.symbol_id == 0) {
            fail(context + ": symbol-bearing function has symbol_id 0");
        }
        if (defining[i] == nullptr) {
            fail(context + ": no D39 Func symbol defines this function");
        }
        if (function.return_type_id == 0) {
            fail(context + ": symbol-bearing function has return_type_id 0");
        }
        if (function.parameter_count > function.max_locals) {
            fail(context + ": parameter_count " +
                 u64(function.parameter_count) + " exceeds max_locals " +
                 u64(function.max_locals));
        }
        if (function.max_locals > kMaxLocalSlots) {
            fail(context + ": max_locals " + u64(function.max_locals) +
                 " exceeds the verifier limit");
        }

        const LoadedSymbol& symbol = *defining[i];
        if (symbol.type_id == 0) {
            fail(context + ": D39 Func symbol has no signature type id");
        }
        const Signature& signature =
            direct_signature(st, symbol.type_id, "function " + u64(i) +
                             " signature");
        if (!signature.valid) {
            fail(context + ": D39 Func symbol signature is invalid");
        }
        if (signature.declared_return_type_id != function.return_type_id) {
            fail(context + ": signature return type id " +
                 u64(signature.declared_return_type_id) +
                 " differs from the function header return type id " +
                 u64(function.return_type_id));
        }
        if (signature.params.size() != function.parameter_count) {
            fail(context + ": signature has " +
                 u64(signature.params.size()) + " parameter(s), but the "
                 "function header declares " +
                 u64(function.parameter_count));
        }
        info.hidden = false;
        info.is_void = signature.is_void;
        info.return_type = signature.return_type;
        info.signature = signature;
        st.functions[i] = std::move(info);
    }
}

void Verifier::verify_globals(ModuleState& st) {
    const LoadedModule& mod = *st.mod;
    // The hidden init function, if any, is the only permitted Function
    // initializer.
    std::uint32_t hidden_init = kLoadedNoIndex;
    for (std::size_t i = 0; i < mod.functions.size(); ++i) {
        if (mod.functions[i].hidden_init) {
            hidden_init = static_cast<std::uint32_t>(i);
            break;
        }
    }

    std::vector<std::uint32_t> referenced_init_functions;
    for (std::size_t i = 0; i < mod.globals.size(); ++i) {
        const LoadedGlobal& global = mod.globals[i];
        const std::string context = "module " + u64(st.index) + " global " +
                                    u64(i);
        if (global.flags != 0) {
            fail(context + ": global flags " + u64(global.flags) +
                 " select static/thread-local/init-guard storage, which is "
                 "not part of M0");
        }
        if (global.type_id == 0) {
            fail(context + ": global has type id 0");
        }
        VType type = type_from_id(st, global.type_id, "global type");
        if (type.kind == VKind::Void) {
            fail(context + ": global has void type id " +
                 u64(global.type_id));
        }
        if (type.kind == VKind::Opaque) {
            fail(context + ": global has opaque type id " +
                 u64(global.type_id) +
                 " (a never-completed type has no storage layout)");
        }
        switch (global.init_kind) {
        case rcif::GlobalInitKind::Zero:
            if (global.init_ref != 0) {
                fail(context + ": Zero-initialized global has init_ref " +
                     u64(global.init_ref));
            }
            break;
        case rcif::GlobalInitKind::Const: {
            if (global.init_ref >= mod.constants.constants.size()) {
                fail(context + ": Const init_ref " + u64(global.init_ref) +
                     " is outside the constant table");
            }
            const rcif::Constant& constant =
                mod.constants.constants[static_cast<std::size_t>(
                    global.init_ref)];
            if (constant.kind == rcif::ConstKind::Null) break;
            if (!is_scalar(type)) {
                fail(context + ": non-null constant initializer for " +
                     describe(type) + " is not supported (only scalar "
                     "constants can initialise a non-scalar global)");
            }
            if (constant.kind != rcif::ConstKind::I64 &&
                constant.kind != rcif::ConstKind::U64 &&
                constant.kind != rcif::ConstKind::F64) {
                fail(context + ": unsupported constant kind in global "
                     "initializer");
            }
            break;
        }
        case rcif::GlobalInitKind::Function: {
            if (global.init_ref >= mod.functions.size()) {
                fail(context + ": Function init_ref " + u64(global.init_ref) +
                     " is outside the function table");
            }
            if (hidden_init == kLoadedNoIndex ||
                static_cast<std::uint32_t>(global.init_ref) != hidden_init) {
                fail(context + ": Function init_ref " + u64(global.init_ref) +
                     " does not name the hidden symbol-less init function");
            }
            const FunctionInfo& init = st.functions[global.init_ref];
            if (!init.signature.is_void) {
                fail(context + ": Function initializer " +
                     u64(global.init_ref) + " returns a value");
            }
            if (!init.signature.params.empty()) {
                fail(context + ": Function initializer " +
                     u64(global.init_ref) + " takes parameters");
            }
            referenced_init_functions.push_back(
                static_cast<std::uint32_t>(global.init_ref));
            break;
        }
        default:
            fail(context + ": unsupported global initializer kind " +
                 u64(static_cast<unsigned>(global.init_kind)));
        }
    }

    // The module init list must be exactly the deduplicated set of
    // Function-initialized globals, and each entry must be runnable as a
    // parameterless, void init function.
    std::vector<bool> listed(mod.functions.size(), false);
    for (std::uint32_t function_index : mod.init_functions) {
        if (function_index >= mod.functions.size()) {
            fail("module " + u64(st.index) + " init list references function " +
                 u64(function_index) + " outside the function table");
        }
        if (listed[function_index]) {
            fail("module " + u64(st.index) + " init list lists function " +
                 u64(function_index) + " more than once");
        }
        listed[function_index] = true;
        const LoadedFunction& function = mod.functions[function_index];
        if (!function.hidden_init) {
            fail("module " + u64(st.index) + " init list function " +
                 u64(function_index) + " is not the hidden init function");
        }
        const FunctionInfo& info = st.functions[function_index];
        if (!info.signature.is_void || !info.signature.params.empty()) {
            fail("module " + u64(st.index) + " init function " +
                 u64(function_index) + " must take no parameters and return "
                 "nothing");
        }
    }
    for (std::uint32_t function_index : referenced_init_functions) {
        if (!listed[function_index]) {
            fail("module " + u64(st.index) + " has a Function-initialized "
                 "global but init function " + u64(function_index) +
                 " is missing from the module init list");
        }
    }
    for (std::size_t i = 0; i < listed.size(); ++i) {
        if (!listed[i]) continue;
        bool referenced = false;
        for (std::uint32_t function_index : referenced_init_functions) {
            if (function_index == i) {
                referenced = true;
                break;
            }
        }
        if (!referenced) {
            fail("module " + u64(st.index) + " init list contains function " +
                 u64(i) + " that no global initializer references");
        }
    }
}

void Verifier::verify_imports(ModuleState& st) {
    const LoadedModule& mod = *st.mod;
    for (std::size_t i = 0; i < mod.imports.size(); ++i) {
        const LoadedImport& import = mod.imports[i];
        const std::string context = "module " + u64(st.index) + " import " +
                                    u64(i) + " '" + import.name + "'";
        if (import.kind != fmt::RcsImportKind::Func) {
            fail(context + ": non-function imports (type/const/global) are "
                 "not part of M0");
        }
        if (import.expected_type == 0) {
            fail(context + ": import has no signature type id");
        }
        const Signature& expected =
            direct_signature(st, import.expected_type, "import " + u64(i) +
                             " signature");
        switch (import.resolution) {
        case LoadedImportResolution::ResolvedSymbol: {
            if (import.provider_module_index == kLoadedNoIndex ||
                import.provider_module_index >= program_.modules.size()) {
                fail(context + ": resolved import has no valid provider "
                     "module");
            }
            ModuleState& provider_state = state(import.provider_module_index);
            if (import.provider_function == kLoadedNoIndex ||
                import.provider_function >=
                    provider_state.mod->functions.size()) {
                fail(context + ": resolved import has no valid provider "
                     "function");
            }
            const FunctionInfo& provider =
                provider_state.functions[import.provider_function];
            const bool provider_teardown =
                provider_state.mod->functions[import.provider_function]
                    .hidden_teardown;
            if (provider.hidden) {
                fail(context +
                     (provider_teardown
                          ? ": resolved import points at a hidden module-teardown "
                            "function"
                          : ": resolved import points at a hidden init "
                            "function"));
            }
            if (!signatures_equivalent(st.index, expected,
                                       provider_state.index,
                                       provider.signature, 0)) {
                fail(context + ": import signature does not match the "
                     "provider function " +
                     u64(import.provider_function) + " of module " +
                     u64(provider_state.index));
            }
            break;
        }
        case LoadedImportResolution::UnresolvedHost: {
            if (import.name != "host::print") {
                fail(context + ": host import is not bound; stage 1 binds "
                     "only host::print");
            }
            if (expected.params.size() != 1) {
                fail(context + ": host::print expects one argument, but the "
                     "import signature has " +
                     u64(expected.params.size()));
            }
            if (expected.is_void) {
                fail(context + ": host::print must return a value");
            }
            if (!is_scalar(expected.params[0]) ||
                !is_scalar(expected.return_type)) {
                fail(context + ": host::print accepts/returns only scalar "
                     "values");
            }
            break;
        }
        case LoadedImportResolution::Unresolved:
        default:
            fail(context + ": import was not resolved by the loader");
        }
    }
}

void Verifier::verify_entry_candidates() {
    struct Candidate {
        std::uint32_t module_index = 0;
        std::uint32_t function_index = 0;
    };
    // The VM resolves an entry name first against the link-time global symbol
    // table and only then falls back to local function symbols.  Validate the
    // same candidate set: any global Func symbol named "main" that has a
    // definition, otherwise every defined local/global Func symbol named
    // "main".
    std::vector<Candidate> candidates;
    bool from_global_table = false;
    for (const LoadedGlobalSymbol& symbol : program_.global_symbols) {
        if (symbol.kind != fmt::RcsSymbolKind::Func) continue;
        if (!symbol.has_definition) continue;
        if (symbol.name != "main") continue;
        if (symbol.module_index >= program_.modules.size()) {
            fail("global entry symbol 'main' refers to module " +
                 u64(symbol.module_index) + " outside the loaded program");
        }
        const LoadedModule& mod = program_.modules[symbol.module_index];
        if (symbol.definition_index >= mod.functions.size()) {
            fail("global entry symbol 'main' refers to function " +
                 u64(symbol.definition_index) + " outside module " +
                 u64(symbol.module_index));
        }
        from_global_table = true;
        candidates.push_back(
            Candidate{symbol.module_index, symbol.definition_index});
    }
    if (!from_global_table) {
        for (std::uint32_t m = 0; m < program_.modules.size(); ++m) {
            const LoadedModule& mod = program_.modules[m];
            for (const LoadedSymbol& symbol : mod.symbols) {
                if (symbol.kind != fmt::RcsSymbolKind::Func) continue;
                if (!symbol.has_definition) continue;
                if (symbol.name != "main") continue;
                bool duplicate = false;
                for (const Candidate& existing : candidates) {
                    if (existing.module_index == m &&
                        existing.function_index == symbol.definition_index) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    candidates.push_back(
                        Candidate{m, symbol.definition_index});
                }
            }
        }
    }
    if (candidates.empty()) return;
    if (candidates.size() > 1) {
        fail("entry candidate 'main' is defined by " +
             u64(candidates.size()) + " function symbols across the selected "
             "modules");
    }
    const Candidate& entry = candidates.front();
    const ModuleState& st = state(entry.module_index);
    if (entry.function_index >= st.mod->functions.size()) {
        fail("entry candidate 'main' refers to function " +
             u64(entry.function_index) + " outside module " +
             u64(entry.module_index));
    }
    const LoadedFunction& function = st.mod->functions[entry.function_index];
    const FunctionInfo& info = st.functions[entry.function_index];
    if (function.hidden_init || function.hidden_teardown) {
        fail("entry candidate 'main' refers to a hidden symbol-less "
             "init/teardown function");
    }
    if (function.parameter_count != 0) {
        fail("entry candidate 'main' takes " +
             u64(function.parameter_count) + " parameter(s); entries take none");
    }
    if (info.is_void || info.return_type.kind != VKind::Int) {
        fail("entry candidate 'main' must return an integer value, not " +
             describe(info.return_type));
    }
}

// ---------------------------------------------------------------------------
// Instruction field checks
// ---------------------------------------------------------------------------

bool Verifier::signed_flag_allowed(fmt::RCSOpcode opcode) const {
    switch (opcode) {
    case fmt::RCSOpcode::ADD:
    case fmt::RCSOpcode::SUB:
    case fmt::RCSOpcode::MUL:
    case fmt::RCSOpcode::DIV:
    case fmt::RCSOpcode::MOD:
    case fmt::RCSOpcode::NEG:
    case fmt::RCSOpcode::BAND:
    case fmt::RCSOpcode::BOR:
    case fmt::RCSOpcode::BXOR:
    case fmt::RCSOpcode::BNOT:
    case fmt::RCSOpcode::SHL:
    case fmt::RCSOpcode::SHR:
    case fmt::RCSOpcode::USHR:
    case fmt::RCSOpcode::EQ:
    case fmt::RCSOpcode::NE:
    case fmt::RCSOpcode::LT:
    case fmt::RCSOpcode::GT:
    case fmt::RCSOpcode::LE:
    case fmt::RCSOpcode::GE:
        return true;
    default:
        return false;
    }
}

void Verifier::verify_instruction_fields(const LoadedFunction& fn,
                                         std::uint32_t pc,
                                         const std::string& function_context) {
    const fmt::RCSInstr& ins = fn.code[pc];
    const std::uint8_t raw_opcode = fmt::rcs_opcode(ins);
    if (!fmt::rcs_opcode_known(raw_opcode)) {
        fail("instruction " + u64(pc) + ": unknown opcode " +
             u64(raw_opcode));
    }
    const fmt::RCSOpcode opcode = static_cast<fmt::RCSOpcode>(raw_opcode);
    const std::uint8_t flags = fmt::rcs_flags(ins);
    const std::uint16_t aux = fmt::rcs_aux(ins);
    const std::string name = fmt::rcs_opcode_name(raw_opcode);
    const std::string prefix = function_context + " instruction " + u64(pc) +
                               " (" + name + ")";

    if ((flags & static_cast<std::uint8_t>(~fmt::kRcsFlagV1Mask)) != 0) {
        fail(prefix + ": flags " + u64(flags) +
             " use reserved bits (v1 allows only 0x01 and 0x02)");
    }
    if ((flags & fmt::kRcsFlagChecked) != 0) {
        fail(prefix + ": checked arithmetic (flags bit 1) is not implemented "
             "in the M0 verifier/VM");
    }
    if (aux != 0) {
        fail(prefix + ": auxiliary operand " + u64(aux) +
             " is not defined in stage 1");
    }
    if ((flags & fmt::kRcsFlagSigned) != 0 && !signed_flag_allowed(opcode)) {
        fail(prefix + ": signed flag is not meaningful for this instruction");
    }

    switch (opcode) {
    case fmt::RCSOpcode::CALL_METHOD:
    case fmt::RCSOpcode::CALL_VIRTUAL:
        fail(prefix + ": method/virtual calls are not part of M0");
    case fmt::RCSOpcode::LOAD_FIELD:
    case fmt::RCSOpcode::STORE_FIELD:
    case fmt::RCSOpcode::LOAD_ELEM:
    case fmt::RCSOpcode::STORE_ELEM:
        fail(prefix + ": this field/element load/store form is not emitted "
             "or implemented by the stage-1 M0 toolchain");
    case fmt::RCSOpcode::TEMP_ADDR:
        fail(prefix + ": TEMP_ADDR is not part of M0");
    case fmt::RCSOpcode::LOAD_STATIC:
    case fmt::RCSOpcode::STORE_STATIC:
    case fmt::RCSOpcode::STATIC_ADDR:
    case fmt::RCSOpcode::STATIC_GUARD:
    case fmt::RCSOpcode::STATIC_DONE:
    case fmt::RCSOpcode::STATIC_FAIL:
        fail(prefix + ": static/thread-local/guard instructions are not part "
             "of M0");
    case fmt::RCSOpcode::COPY:
    case fmt::RCSOpcode::MOVE:
    case fmt::RCSOpcode::DESTROY:
    case fmt::RCSOpcode::CHECK_NULL:
    case fmt::RCSOpcode::SIZE_OF:
        fail(prefix + ": this lifetime/value instruction is not part of M0");
    default:
        break;
    }

    // Unused operand fields must be zero.  In particular a nonzero `b` on a
    // jump would mix the rejected D04 "b = target" convention with D37's
    // "a = target".
    switch (opcode) {
    case fmt::RCSOpcode::NOP:
    case fmt::RCSOpcode::DUP:
    case fmt::RCSOpcode::SWAP:
    case fmt::RCSOpcode::NEG:
    case fmt::RCSOpcode::BNOT:
    case fmt::RCSOpcode::NOT:
    case fmt::RCSOpcode::ADD:
    case fmt::RCSOpcode::SUB:
    case fmt::RCSOpcode::MUL:
    case fmt::RCSOpcode::DIV:
    case fmt::RCSOpcode::MOD:
    case fmt::RCSOpcode::BAND:
    case fmt::RCSOpcode::BOR:
    case fmt::RCSOpcode::BXOR:
    case fmt::RCSOpcode::SHL:
    case fmt::RCSOpcode::SHR:
    case fmt::RCSOpcode::USHR:
    case fmt::RCSOpcode::EQ:
    case fmt::RCSOpcode::NE:
    case fmt::RCSOpcode::LT:
    case fmt::RCSOpcode::GT:
    case fmt::RCSOpcode::LE:
    case fmt::RCSOpcode::GE:
    case fmt::RCSOpcode::RET_VOID:
    case fmt::RCSOpcode::EXIT:
    case fmt::RCSOpcode::UNREACHABLE:
        if (ins.a != 0 || ins.b != 0) {
            fail(prefix + ": operand a/b must be 0 (got a=" + u64(ins.a) +
                 " b=" + u64(ins.b) + ")");
        }
        break;
    case fmt::RCSOpcode::PUSH_NULL:
    case fmt::RCSOpcode::POP:
    case fmt::RCSOpcode::LOAD_IND:
    case fmt::RCSOpcode::STORE_IND:
        if (ins.a != 0) {
            fail(prefix + ": operand a must be 0 (got " + u64(ins.a) + ")");
        }
        break;
    case fmt::RCSOpcode::NEW_OBJECT:
        if (ins.b != 0) {
            fail(prefix + ": operand b must be 0 (got " + u64(ins.b) + ")");
        }
        break;
    case fmt::RCSOpcode::NEW_ARRAY:
        if (ins.b != 0) {
            fail(prefix + ": operand b must be 0 (got " + u64(ins.b) + ")");
        }
        break;
    case fmt::RCSOpcode::ARRAY_LENGTH:
        if (ins.a != 0 || ins.b != 0) {
            fail(prefix + ": operand a/b must be 0 (got a=" + u64(ins.a) +
                 " b=" + u64(ins.b) + ")");
        }
        break;
    case fmt::RCSOpcode::DELETE:
        if (ins.a != 0 || ins.b != 0) {
            fail(prefix + ": operand a/b must be 0 (got a=" + u64(ins.a) +
                 " b=" + u64(ins.b) + ")");
        }
        break;
    case fmt::RCSOpcode::JMP:
    case fmt::RCSOpcode::JZ:
    case fmt::RCSOpcode::JNZ:
    case fmt::RCSOpcode::RET:
        if (ins.b != 0) {
            fail(prefix + ": operand b must be 0 (got " + u64(ins.b) + ")");
        }
        break;
    default:
        break;
    }

    switch (opcode) {
    case fmt::RCSOpcode::JMP:
    case fmt::RCSOpcode::JZ:
    case fmt::RCSOpcode::JNZ:
        if (static_cast<std::size_t>(ins.a) >= fn.code.size()) {
            fail(prefix + ": jump target " + u64(ins.a) +
                 " is outside the " + u64(fn.code.size()) +
                 "-instruction function");
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Abstract interpretation
// ---------------------------------------------------------------------------

void Verifier::push(StackState& stack, const VType& type, bool is_null,
                    std::uint32_t max_stack, const std::string& context) {
    const std::uint64_t add = slot_count(type);
    if (stack.slots > std::numeric_limits<std::uint64_t>::max() - add) {
        fail(context + ": evaluation stack slot count overflows");
    }
    if (stack.slots + add > max_stack) {
        fail(context + ": evaluation stack overflow (needs " +
             u64(stack.slots + add) + " slot(s), max_stack is " +
             u64(max_stack) + ")");
    }
    stack.slots += add;
    stack.values.push_back(StackValue{type, is_null});
}

Verifier::StackValue Verifier::pop(StackState& stack,
                                   const std::string& context) {
    if (stack.values.empty()) {
        fail(context + ": evaluation stack underflow");
    }
    StackValue value = stack.values.back();
    stack.values.pop_back();
    stack.slots -= slot_count(value.type);
    return value;
}

Verifier::SimResult Verifier::simulate(ModuleState& st, const LoadedFunction& fn,
                                       const FunctionInfo& info,
                                       std::uint32_t function_index,
                                       std::uint32_t pc,
                                       const StackState& input,
                                       bool check_null) {
    const fmt::RCSInstr& ins = fn.code[pc];
    const fmt::RCSOpcode opcode =
        static_cast<fmt::RCSOpcode>(fmt::rcs_opcode(ins));
    const std::uint8_t flags = fmt::rcs_flags(ins);
    const std::string context = "module " + u64(st.index) + " function " +
                                u64(function_index) + " instruction " +
                                u64(pc) + " (" +
                                fmt::rcs_opcode_name(fmt::rcs_opcode(ins)) +
                                ")";
    SimResult result;
    result.output = input;
    StackState& stack = result.output;

    auto next = [&]() {
        if (pc + 1 >= fn.code.size()) {
            fail(context + ": control falls off the end of the function "
                 "without RET/RET_VOID/EXIT");
        }
        result.successors.push_back(pc + 1);
    };
    auto require_signed = [&](bool expected, const char* what) {
        const bool got = (flags & fmt::kRcsFlagSigned) != 0;
        if (got != expected) {
            fail(context + ": signed flag " + u64(got ? 1u : 0u) +
                 " does not match the " + what + " operand type");
        }
    };
    auto operand_type = [&](std::uint64_t type_id, const char* what) {
        VType type = type_from_id(st, type_id, what);
        if (type.kind == VKind::Opaque) {
            fail(context + ": " + what + " names opaque type id " +
                 u64(type_id) +
                 " (a never-completed type has no value representation; only "
                 "a pointer/reference to it is a value)");
        }
        return type;
    };

    switch (opcode) {
    case fmt::RCSOpcode::NOP:
        next();
        return result;

    case fmt::RCSOpcode::PUSH_NULL: {
        VType type = operand_type(ins.b, "PUSH_NULL type");
        if (type.kind == VKind::Void) {
            fail(context + ": PUSH_NULL has void type id " + u64(ins.b));
        }
        push(stack, type, true, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::NEW_OBJECT: {
        if (ins.a == 0) {
            fail(context + ": NEW_OBJECT has no object type id");
        }
        const TypeInfo& object = resolve_type(st, ins.a, "NEW_OBJECT type");
        if (object.type.kind == VKind::Void ||
            object.type.kind == VKind::Opaque ||
            object.type.kind == VKind::Function) {
            fail(context + ": NEW_OBJECT type id " + u64(ins.a) +
                 " is not an allocatable object type");
        }
        VType address = make_address(st.index);
        address.has_pointee = true;
        address.pointee_module = st.index;
        address.pointee_type_id = ins.a;
        push(stack, address, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::NEW_ARRAY: {
        if (ins.a == 0) {
            fail(context + ": NEW_ARRAY has no element type id");
        }
        const TypeInfo& element = resolve_type(st, ins.a, "NEW_ARRAY element");
        if (element.type.kind == VKind::Void ||
            element.type.kind == VKind::Opaque ||
            element.type.kind == VKind::Function) {
            fail(context + ": NEW_ARRAY element type id " + u64(ins.a) +
                 " is not an allocatable element type");
        }
        const StackValue count = pop(stack, context);
        if (count.type.kind != VKind::Int) {
            fail(context + ": NEW_ARRAY element count is " +
                 describe(count.type) + ", not an integer");
        }
        VType address = make_address(st.index);
        address.has_pointee = true;
        address.pointee_module = st.index;
        address.pointee_type_id = ins.a;
        push(stack, address, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::ARRAY_LENGTH: {
        const StackValue operand = pop(stack, context);
        if (operand.type.kind != VKind::Address) {
            fail(context + ": ARRAY_LENGTH operand is " +
                 describe(operand.type) + ", not a heap object pointer");
        }
        if (!operand.type.has_pointee) {
            fail(context + ": ARRAY_LENGTH operand has no statically known "
                 "pointee type");
        }
        ModuleState& pointee_module = state(operand.type.pointee_module);
        const TypeInfo& pointee = resolve_type(
            pointee_module, operand.type.pointee_type_id, "ARRAY_LENGTH pointee");
        if (pointee.type.kind == VKind::Void ||
            pointee.type.kind == VKind::Opaque ||
            pointee.type.kind == VKind::Function) {
            fail(context + ": ARRAY_LENGTH operand points at " +
                 describe(pointee.type) + ", not a heap allocation object");
        }
        push(stack, make_int(st.index, 64, false), false, fn.max_stack,
             context);
        next();
        return result;
    }

    case fmt::RCSOpcode::DELETE: {
        const StackValue operand = pop(stack, context);
        if (operand.type.kind != VKind::Address) {
            fail(context + ": DELETE operand is " + describe(operand.type) +
                 ", not a pointer to a heap object");
        }
        if (!operand.type.has_pointee) {
            fail(context + ": DELETE operand has no statically known pointee "
                 "type");
        }
        ModuleState& pointee_module = state(operand.type.pointee_module);
        const TypeInfo& pointee = resolve_type(
            pointee_module, operand.type.pointee_type_id, "DELETE pointee");
        if (pointee.type.kind == VKind::Void ||
            pointee.type.kind == VKind::Opaque ||
            pointee.type.kind == VKind::Function) {
            fail(context + ": DELETE operand points at " +
                 describe(pointee.type) + ", not a deletable object");
        }
        // A statically null DELETE is a valid no-op, so no null rejection.
        next();
        return result;
    }

    case fmt::RCSOpcode::PUSH_CONST: {
        if (ins.a >= st.mod->constants.constants.size()) {
            fail(context + ": PUSH_CONST refers to constant " + u64(ins.a) +
                 " outside the constant table");
        }
        const rcif::Constant& constant =
            st.mod->constants.constants[static_cast<std::size_t>(ins.a)];
        VType type = operand_type(ins.b, "PUSH_CONST type");
        if (type.kind == VKind::Void) {
            fail(context + ": PUSH_CONST has void type id " + u64(ins.b));
        }
        bool is_null = false;
        switch (constant.kind) {
        case rcif::ConstKind::Null:
            is_null = true;
            break;
        case rcif::ConstKind::I64:
        case rcif::ConstKind::U64:
            if (type.kind != VKind::Bool && type.kind != VKind::Int) {
                fail(context + ": integer constant " + u64(ins.a) +
                     " is pushed with " + describe(type) + " type id " +
                     u64(ins.b));
            }
            break;
        case rcif::ConstKind::F64:
            if (type.kind != VKind::Float && type.kind != VKind::Double) {
                fail(context + ": floating-point constant " + u64(ins.a) +
                     " is pushed with " + describe(type) + " type id " +
                     u64(ins.b));
            }
            break;
        default:
            fail(context + ": unsupported constant kind " +
                 u64(static_cast<unsigned>(constant.kind)));
        }
        if (constant.type_ref != 0) {
            VType declared = operand_type(constant.type_ref, "constant type");
            if (!types_compatible(declared, type)) {
                fail(context + ": constant " + u64(ins.a) +
                     " is declared with " + describe(declared) +
                     " but PUSH_CONST pushes " + describe(type));
            }
        }
        push(stack, type, is_null, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::LOAD_LOCAL: {
        if (ins.a >= fn.max_locals) {
            fail(context + ": LOAD_LOCAL refers to local slot " + u64(ins.a) +
                 " outside max_locals " + u64(fn.max_locals));
        }
        VType type = operand_type(ins.b, "LOAD_LOCAL type");
        if (type.kind == VKind::Void) {
            fail(context + ": LOAD_LOCAL has void type id " + u64(ins.b));
        }
        push(stack, type, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::STORE_LOCAL: {
        if (ins.a >= fn.max_locals) {
            fail(context + ": STORE_LOCAL refers to local slot " + u64(ins.a) +
                 " outside max_locals " + u64(fn.max_locals));
        }
        VType type = operand_type(ins.b, "STORE_LOCAL type");
        if (type.kind == VKind::Void) {
            fail(context + ": STORE_LOCAL has void type id " + u64(ins.b));
        }
        const StackValue value = pop(stack, context);
        if (!assignable(type, value.type)) {
            fail(context + ": STORE_LOCAL cannot store " +
                 describe(value.type) + " into " + describe(type));
        }
        next();
        return result;
    }

    case fmt::RCSOpcode::LOAD_GLOBAL: {
        if (ins.a >= st.mod->globals.size()) {
            fail(context + ": LOAD_GLOBAL refers to global " + u64(ins.a) +
                 " outside the global table");
        }
        VType global_type = type_from_id(st,
                                         st.mod->globals[ins.a].type_id,
                                         "global type");
        VType type = operand_type(ins.b, "LOAD_GLOBAL type");
        if (!types_compatible(global_type, type)) {
            fail(context + ": LOAD_GLOBAL type id " + u64(ins.b) +
                 " does not match global " + u64(ins.a) + " type " +
                 describe(global_type));
        }
        push(stack, type, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::STORE_GLOBAL: {
        if (ins.a >= st.mod->globals.size()) {
            fail(context + ": STORE_GLOBAL refers to global " + u64(ins.a) +
                 " outside the global table");
        }
        VType global_type = type_from_id(st,
                                         st.mod->globals[ins.a].type_id,
                                         "global type");
        VType type = operand_type(ins.b, "STORE_GLOBAL type");
        if (!types_compatible(global_type, type)) {
            fail(context + ": STORE_GLOBAL type id " + u64(ins.b) +
                 " does not match global " + u64(ins.a) + " type " +
                 describe(global_type));
        }
        const StackValue value = pop(stack, context);
        if (!assignable(type, value.type)) {
            fail(context + ": STORE_GLOBAL cannot store " +
                 describe(value.type) + " into " + describe(type));
        }
        next();
        return result;
    }

    case fmt::RCSOpcode::DUP: {
        if (stack.values.empty()) {
            fail(context + ": DUP needs a value on the evaluation stack");
        }
        const StackValue top = stack.values.back();
        push(stack, top.type, top.is_null, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::POP: {
        VType type = operand_type(ins.b, "POP type");
        if (type.kind == VKind::Void) {
            fail(context + ": POP has void type id " + u64(ins.b));
        }
        const StackValue value = pop(stack, context);
        if (!types_compatible(value.type, type)) {
            fail(context + ": POP type " + describe(type) +
                 " does not match the discarded " + describe(value.type) +
                 " value");
        }
        next();
        return result;
    }

    case fmt::RCSOpcode::SWAP: {
        if (stack.values.size() < 2) {
            fail(context + ": SWAP needs two values on the evaluation stack");
        }
        StackValue& a = stack.values[stack.values.size() - 1];
        StackValue& b = stack.values[stack.values.size() - 2];
        if (slot_count(a.type) != 1 || slot_count(b.type) != 1) {
            fail(context + ": SWAP of a multi-slot aggregate value is not "
                 "supported; aggregates are not swapped by D37");
        }
        std::swap(a, b);
        next();
        return result;
    }

    case fmt::RCSOpcode::LOAD_FUNC: {
        if (ins.a >= st.mod->functions.size()) {
            fail(context + ": LOAD_FUNC refers to function " + u64(ins.a) +
                 " outside the function table");
        }
        const FunctionInfo& callee = st.functions[ins.a];
        if (callee.hidden) {
            fail(context +
                 (st.mod->functions[ins.a].hidden_teardown
                      ? ": LOAD_FUNC refers to the hidden symbol-less module-"
                        "teardown function "
                      : ": LOAD_FUNC refers to the hidden symbol-less init "
                        "function ") +
                 u64(ins.a));
        }
        const std::uint64_t signature_id =
            load_func_signature_id(st, ins.b, "LOAD_FUNC result");
        const Signature& loaded_signature =
            direct_signature(st, signature_id, "LOAD_FUNC signature");
        if (callee.signature.type_id == 0 ||
            !signatures_equivalent(st.index, loaded_signature, st.index,
                                   callee.signature, 0)) {
            fail(context + ": LOAD_FUNC signature type id " +
                 u64(signature_id) + " does not match function " +
                 u64(ins.a) + "'s declared signature");
        }
        VType type = type_from_id(st, ins.b, "LOAD_FUNC result");
        push(stack, type, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::ADD:
    case fmt::RCSOpcode::SUB:
    case fmt::RCSOpcode::MUL:
    case fmt::RCSOpcode::DIV:
    case fmt::RCSOpcode::MOD: {
        const StackValue rhs = pop(stack, context);
        const StackValue lhs = pop(stack, context);
        // RC-EXP-04: built-in object pointer arithmetic reuses the D37
        // ADD/SUB opcodes. The pointer operand supplies the element stride;
        // p+n, n+p and p-n keep the pointer type, p-q produces a signed long
        // element difference. void*, function pointers and non-integral
        // offsets are rejected here and by the front end.
        if (opcode == fmt::RCSOpcode::ADD ||
            opcode == fmt::RCSOpcode::SUB) {
            const bool lhs_address = lhs.type.kind == VKind::Address;
            const bool rhs_address = rhs.type.kind == VKind::Address;
            if (lhs_address || rhs_address) {
                if (opcode == fmt::RCSOpcode::ADD) {
                    if (lhs_address && !rhs_address && is_int(rhs.type)) {
                        (void)pointer_stride(lhs.type,
                                             context + " pointer addition");
                        require_signed(false, "pointer addition");
                        push(stack, lhs.type, false, fn.max_stack, context);
                        next();
                        return result;
                    }
                    if (rhs_address && !lhs_address && is_int(lhs.type)) {
                        (void)pointer_stride(rhs.type,
                                             context + " pointer addition");
                        require_signed(false, "pointer addition");
                        push(stack, rhs.type, false, fn.max_stack, context);
                        next();
                        return result;
                    }
                    fail(context + ": pointer addition requires one object "
                                   "pointer and one integer operand, got " +
                         describe(lhs.type) + " and " + describe(rhs.type));
                }
                if (lhs_address && !rhs_address && is_int(rhs.type)) {
                    (void)pointer_stride(lhs.type,
                                         context + " pointer subtraction");
                    require_signed(false,
                                   "pointer minus integer subtraction");
                    push(stack, lhs.type, false, fn.max_stack, context);
                    next();
                    return result;
                }
                if (lhs_address && rhs_address) {
                    const std::uint64_t left_stride = pointer_stride(
                        lhs.type, context + " pointer difference");
                    const std::uint64_t right_stride = pointer_stride(
                        rhs.type, context + " pointer difference");
                    if (left_stride != right_stride) {
                        fail(context + ": pointer difference requires similar "
                                       "pointee types with the same element "
                                       "stride");
                    }
                    require_signed(true, "pointer difference");
                    push(stack, make_int(st.index, 64, false), false,
                         fn.max_stack, context);
                    next();
                    return result;
                }
                fail(context + ": pointer subtraction requires a pointer minus "
                               "an integer or two similar object pointers, got " +
                     describe(lhs.type) + " and " + describe(rhs.type));
            }
        }
        if (!is_numeric(lhs.type) || !is_numeric(rhs.type)) {
            fail(context + ": arithmetic requires numeric operands, got " +
                 describe(lhs.type) + " and " + describe(rhs.type));
        }
        const VType common = common_numeric(lhs.type, rhs.type);
        if (opcode == fmt::RCSOpcode::MOD && common.kind != VKind::Int) {
            fail(context + ": floating-point remainder (MOD) is not part of "
                 "M0");
        }
        require_signed(common.kind == VKind::Int && !common.is_unsigned,
                       "arithmetic result");
        push(stack, common, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::NEG: {
        const StackValue operand = pop(stack, context);
        if (!is_numeric(operand.type)) {
            fail(context + ": unary '-' requires a numeric operand, got " +
                 describe(operand.type));
        }
        require_signed(operand.type.kind == VKind::Int &&
                           !operand.type.is_unsigned,
                       "unary '-'");
        push(stack, operand.type, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::BAND:
    case fmt::RCSOpcode::BOR:
    case fmt::RCSOpcode::BXOR: {
        const StackValue rhs = pop(stack, context);
        const StackValue lhs = pop(stack, context);
        if (!is_int(lhs.type) || !is_int(rhs.type)) {
            fail(context + ": bitwise operators require integer operands, got " +
                 describe(lhs.type) + " and " + describe(rhs.type));
        }
        const VType common = common_numeric(lhs.type, rhs.type);
        require_signed(!common.is_unsigned, "bitwise result");
        push(stack, common, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::BNOT: {
        const StackValue operand = pop(stack, context);
        if (!is_int(operand.type)) {
            fail(context + ": unary '~' requires an integer operand, got " +
                 describe(operand.type));
        }
        require_signed(!operand.type.is_unsigned, "unary '~'");
        push(stack, operand.type, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::SHL:
    case fmt::RCSOpcode::SHR:
    case fmt::RCSOpcode::USHR: {
        const StackValue rhs = pop(stack, context);
        const StackValue lhs = pop(stack, context);
        if (!is_int(lhs.type) || !is_int(rhs.type)) {
            fail(context + ": shift operators require integer operands, got " +
                 describe(lhs.type) + " and " + describe(rhs.type));
        }
        const VType common = common_numeric(lhs.type, rhs.type);
        // SHR/SHL carry the signedness of the operand type; USHR is the
        // explicitly logical right shift, so its signed flag is always clear.
        require_signed(opcode == fmt::RCSOpcode::USHR ? false
                                                       : !common.is_unsigned,
                       opcode == fmt::RCSOpcode::USHR ? "unsigned shift"
                                                      : "shift result");
        push(stack, common, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::EQ:
    case fmt::RCSOpcode::NE: {
        const StackValue rhs = pop(stack, context);
        const StackValue lhs = pop(stack, context);
        if (lhs.type.kind == VKind::Bool && rhs.type.kind == VKind::Bool) {
            require_signed(false, "bool equality");
        } else if (is_numeric(lhs.type) && is_numeric(rhs.type)) {
            const VType common = common_numeric(lhs.type, rhs.type);
            require_signed(common.kind == VKind::Int && !common.is_unsigned,
                           "equality");
        } else if (is_handle(lhs.type) && is_handle(rhs.type)) {
            require_signed(false, "pointer/function equality");
        } else {
            fail(context + ": equality requires two bools, two numeric "
                 "operands or two pointer/reference/function operands, got " +
                 describe(lhs.type) + " and " + describe(rhs.type));
        }
        push(stack, make_bool(st.index), false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::LT:
    case fmt::RCSOpcode::GT:
    case fmt::RCSOpcode::LE:
    case fmt::RCSOpcode::GE: {
        const StackValue rhs = pop(stack, context);
        const StackValue lhs = pop(stack, context);
        // RC-EXP-04: relational ordering of two object pointers. Function
        // pointers only compare for equality; void*/incomplete pointees are
        // address values and may be ordered. The raw handle comparison is
        // defined only inside one array/object (front-end checked); the
        // verifier only proves both operands are object pointer values.
        const bool lhs_address = lhs.type.kind == VKind::Address;
        const bool rhs_address = rhs.type.kind == VKind::Address;
        if (lhs_address || rhs_address) {
            if (!lhs_address || !rhs_address) {
                fail(context + ": pointer relational comparison requires two "
                               "object pointer operands, got " +
                     describe(lhs.type) + " and " + describe(rhs.type));
            }
            auto reject_function_pointer = [&](const VType& pointer) {
                if (!pointer.has_pointee) return;
                VType pointee = type_from_id(
                    state(pointer.pointee_module), pointer.pointee_type_id,
                    context + " pointer relational pointee");
                if (pointee.kind == VKind::Function) {
                    fail(context + ": function pointers do not support "
                                   "relational ordering");
                }
            };
            reject_function_pointer(lhs.type);
            reject_function_pointer(rhs.type);
            require_signed(false, "pointer relational comparison");
            push(stack, make_bool(st.index), false, fn.max_stack, context);
            next();
            return result;
        }
        if (!is_numeric(lhs.type) || !is_numeric(rhs.type)) {
            fail(context + ": relational comparison requires numeric operands, "
                 "got " + describe(lhs.type) + " and " +
                 describe(rhs.type));
        }
        const VType common = common_numeric(lhs.type, rhs.type);
        require_signed(common.kind == VKind::Int && !common.is_unsigned,
                       "relational comparison");
        push(stack, make_bool(st.index), false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::NOT: {
        const StackValue operand = pop(stack, context);
        if (operand.type.kind != VKind::Bool) {
            fail(context + ": logical not requires a bool operand, got " +
                 describe(operand.type));
        }
        push(stack, make_bool(st.index), false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::CONVERT: {
        VType target = operand_type(ins.a, "CONVERT target");
        if (target.kind == VKind::Void) {
            fail(context + ": CONVERT target type id " + u64(ins.a) +
                 " is void");
        }
        if (ins.b == 0) {
            fail(context + ": CONVERT has no source type id (b=0)");
        }
        const VType declared_source = operand_type(ins.b, "CONVERT source");
        const StackValue source = pop(stack, context);
        if (!types_compatible(declared_source, source.type)) {
            fail(context + ": CONVERT declares source " +
                 describe(declared_source) + " but the stack value is " +
                 describe(source.type));
        }
        bool allowed = false;
        if (is_scalar(target)) {
            allowed = is_scalar(source.type);
        } else if (is_handle(target)) {
            allowed = is_handle(source.type);
        } else if (is_aggregate(target)) {
            allowed = is_aggregate(source.type) &&
                      target.size == source.type.size;
        }
        if (!allowed) {
            fail(context + ": CONVERT from " + describe(source.type) + " to " +
                 describe(target) + " is not supported by D37");
        }
        push(stack, target, is_handle(target) && source.is_null,
             fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::LOCAL_ADDR: {
        if (ins.a >= fn.max_locals) {
            fail(context + ": LOCAL_ADDR refers to local slot " + u64(ins.a) +
                 " outside max_locals " + u64(fn.max_locals));
        }
        const std::uint64_t pointee_id =
            direct_address_pointee(st, ins.b, "LOCAL_ADDR");
        VType pointee = operand_type(pointee_id, "LOCAL_ADDR pointee");
        if (pointee.kind == VKind::Void) {
            fail(context + ": LOCAL_ADDR cannot take the address of a void "
                 "local");
        }
        VType pointer = operand_type(ins.b, "LOCAL_ADDR type");
        push(stack, pointer, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::GLOBAL_ADDR: {
        if (ins.a >= st.mod->globals.size()) {
            fail(context + ": GLOBAL_ADDR refers to global " + u64(ins.a) +
                 " outside the global table");
        }
        const std::uint64_t pointee_id =
            direct_address_pointee(st, ins.b, "GLOBAL_ADDR");
        VType pointee = operand_type(pointee_id, "GLOBAL_ADDR pointee");
        if (pointee.kind == VKind::Void) {
            fail(context + ": GLOBAL_ADDR cannot take the address of a void "
                 "global");
        }
        VType global_type = type_from_id(st,
                                         st.mod->globals[ins.a].type_id,
                                         "global type");
        if (!types_compatible(global_type, pointee)) {
            fail(context + ": GLOBAL_ADDR pointee type id " +
                 u64(pointee_id) + " does not match global " + u64(ins.a) +
                 " type " + describe(global_type));
        }
        VType pointer = operand_type(ins.b, "GLOBAL_ADDR type");
        push(stack, pointer, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::LOAD_IND: {
        VType type = operand_type(ins.b, "LOAD_IND type");
        if (type.kind == VKind::Void) {
            fail(context + ": LOAD_IND has void type id " + u64(ins.b));
        }
        const StackValue address = pop(stack, context);
        if (address.type.kind != VKind::Address) {
            fail(context + ": LOAD_IND operand is " +
                 describe(address.type) + ", not a pointer/reference address");
        }
        if (!address.type.has_pointee) {
            fail(context + ": LOAD_IND address has no statically known "
                 "pointee type");
        }
        VType pointee = type_from_id(state(address.type.pointee_module),
                                     address.type.pointee_type_id,
                                     "LOAD_IND pointee");
        if (pointee.kind == VKind::Void) {
            fail(context + ": LOAD_IND dereferences a void pointer");
        }
        if (!types_compatible(pointee, type)) {
            fail(context + ": LOAD_IND type " + describe(type) +
                 " does not match the address's pointee type " +
                 describe(pointee));
        }
        if (check_null && address.is_null) {
            fail(context + ": LOAD_IND dereferences a statically null "
                 "address");
        }
        push(stack, type, false, fn.max_stack, context);
        next();
        return result;
    }

    case fmt::RCSOpcode::STORE_IND: {
        VType type = operand_type(ins.b, "STORE_IND type");
        if (type.kind == VKind::Void) {
            fail(context + ": STORE_IND has void type id " + u64(ins.b));
        }
        const StackValue address = pop(stack, context);
        const StackValue value = pop(stack, context);
        if (address.type.kind != VKind::Address) {
            fail(context + ": STORE_IND operand is " +
                 describe(address.type) + ", not a pointer/reference address");
        }
        if (!address.type.has_pointee) {
            fail(context + ": STORE_IND address has no statically known "
                 "pointee type");
        }
        VType pointee = type_from_id(state(address.type.pointee_module),
                                     address.type.pointee_type_id,
                                     "STORE_IND pointee");
        if (pointee.kind == VKind::Void) {
            fail(context + ": STORE_IND writes through a void pointer");
        }
        if (!types_compatible(pointee, type)) {
            fail(context + ": STORE_IND type " + describe(type) +
                 " does not match the address's pointee type " +
                 describe(pointee));
        }
        if (!assignable(type, value.type)) {
            fail(context + ": STORE_IND cannot store " +
                 describe(value.type) + " into " + describe(type));
        }
        if (check_null && address.is_null) {
            fail(context + ": STORE_IND writes through a statically null "
                 "address");
        }
        next();
        return result;
    }

    case fmt::RCSOpcode::JMP:
        result.successors.push_back(ins.a);
        return result;

    case fmt::RCSOpcode::JZ:
    case fmt::RCSOpcode::JNZ: {
        const StackValue condition = pop(stack, context);
        if (condition.type.kind != VKind::Bool) {
            fail(context + ": branch condition must be a bool, got " +
                 describe(condition.type));
        }
        result.successors.push_back(ins.a);
        if (pc + 1 >= fn.code.size()) {
            fail(context + ": conditional branch falls off the end of the "
                 "function");
        }
        result.successors.push_back(pc + 1);
        return result;
    }

    case fmt::RCSOpcode::RET: {
        if (info.is_void) {
            fail(context + ": RET executed in a function that returns no "
                 "value");
        }
        const bool exact = ins.a == fn.return_type_id;
        bool rvalue_target = false;
        if (!exact && fn.return_type_id != 0) {
            const rcif::TypeRecord* declared =
                raw_record(st, fn.return_type_id, "function return type");
            rvalue_target =
                declared->kind == rcif::TypeKind::RvalueReference &&
                declared->base_type_id == ins.a;
        }
        if (!exact && !rvalue_target) {
            fail(context + ": RET type id " + u64(ins.a) +
                 " does not match the function return type id " +
                 u64(fn.return_type_id));
        }
        if (stack.values.size() != 1) {
            fail(context + ": RET expects exactly one value on the function's "
                 "evaluation stack (found " +
                 u64(stack.values.size()) + ")");
        }
        const StackValue value = pop(stack, context);
        // The RET operand names the type of the value being returned: the
        // declared return type, or the target value type of an rvalue-
        // reference return.  This mirrors the VM's require_value(ins.a) and
        // also covers a reference return's address value.
        const VType target = type_from_id(st, ins.a, "RET type");
        if (target.kind == VKind::Opaque) {
            fail(context + ": RET names opaque type id " + u64(ins.a) +
                 " (a never-completed type has no returnable value)");
        }
        if (!assignable(target, value.type)) {
            fail(context + ": RET cannot return " + describe(value.type) +
                 " from a function declared to return " +
                 describe(target));
        }
        return result;
    }

    case fmt::RCSOpcode::RET_VOID: {
        if (!info.is_void) {
            fail(context + ": RET_VOID executed in a function whose declared "
                 "return type is not void");
        }
        if (!stack.values.empty()) {
            fail(context + ": RET_VOID expects an empty evaluation stack");
        }
        return result;
    }

    case fmt::RCSOpcode::EXIT: {
        const StackValue code = pop(stack, context);
        if (!is_int(code.type)) {
            fail(context + ": EXIT code must be an integer, got " +
                 describe(code.type));
        }
        return result;
    }

    case fmt::RCSOpcode::UNREACHABLE: {
        // M0 F1 additive trap: no operands, no successors, no stack effect.
        // It is only emitted at a non-void function's implicit end, where the
        // evaluation stack is empty (the same rule AOT applies to D17
        // terminators).
        if (!stack.values.empty()) {
            fail(context + ": UNREACHABLE expects an empty evaluation stack");
        }
        return result;
    }

    case fmt::RCSOpcode::CALL: {
        if (ins.a >= st.mod->functions.size()) {
            fail(context + ": CALL refers to function " + u64(ins.a) +
                 " outside the function table");
        }
        const LoadedFunction& callee = st.mod->functions[ins.a];
        const FunctionInfo& callee_info = st.functions[ins.a];
        if (ins.b != callee.parameter_count) {
            fail(context + ": CALL passes " + u64(ins.b) +
                 " argument(s) but function " + u64(ins.a) + " expects " +
                 u64(callee.parameter_count));
        }
        if (stack.values.size() < ins.b) {
            fail(context + ": CALL needs " + u64(ins.b) +
                 " argument(s) on the evaluation stack");
        }
        std::vector<VType> arguments(ins.b);
        for (std::uint32_t arg = ins.b; arg > 0; --arg) {
            arguments[arg - 1] = pop(stack, context).type;
        }
        for (std::uint32_t arg = 0; arg < ins.b; ++arg) {
            const VType& target = callee_info.signature.params[arg];
            if (!assignable(target, arguments[arg])) {
                fail(context + ": CALL argument " + u64(arg) + " is " +
                     describe(arguments[arg]) + " but function " +
                     u64(ins.a) + " expects " + describe(target));
            }
        }
        if (!callee_info.is_void) {
            push(stack, callee_info.return_type, false, fn.max_stack, context);
        }
        next();
        return result;
    }

    case fmt::RCSOpcode::CALL_EXT: {
        if (ins.a >= st.mod->imports.size()) {
            fail(context + ": CALL_EXT refers to import " + u64(ins.a) +
                 " outside the import table");
        }
        const LoadedImport& import = st.mod->imports[ins.a];
        const Signature& signature =
            direct_signature(st, import.expected_type, "CALL_EXT import " +
                             u64(ins.a) + " signature");
        if (ins.b != signature.params.size()) {
            fail(context + ": CALL_EXT passes " + u64(ins.b) +
                 " argument(s) but import '" + import.name +
                 "' expects " + u64(signature.params.size()));
        }
        if (stack.values.size() < ins.b) {
            fail(context + ": CALL_EXT needs " + u64(ins.b) +
                 " argument(s) on the evaluation stack");
        }
        std::vector<VType> arguments(ins.b);
        for (std::uint32_t arg = ins.b; arg > 0; --arg) {
            arguments[arg - 1] = pop(stack, context).type;
        }
        for (std::uint32_t arg = 0; arg < ins.b; ++arg) {
            if (!assignable(signature.params[arg], arguments[arg])) {
                fail(context + ": CALL_EXT argument " + u64(arg) + " is " +
                     describe(arguments[arg]) + " but import '" +
                     import.name + "' expects " +
                     describe(signature.params[arg]));
            }
        }
        if (!signature.is_void) {
            push(stack, signature.return_type, false, fn.max_stack, context);
        }
        next();
        return result;
    }

    case fmt::RCSOpcode::CALL_INDIRECT: {
        // `a` is the 0-based 8-byte-slot index of the function value counted
        // from the function's stack base; `b` is the number of argument
        // values above it.
        std::uint64_t offset = 0;
        std::size_t function_slot = stack.values.size();
        for (std::size_t i = 0; i < stack.values.size(); ++i) {
            if (offset == ins.a) {
                function_slot = i;
                break;
            }
            const std::uint64_t slots = slot_count(stack.values[i].type);
            if (slots >
                std::numeric_limits<std::uint64_t>::max() - offset) {
                fail(context + ": evaluation stack slot count overflows");
            }
            offset += slots;
            if (offset > ins.a) break;
        }
        if (function_slot == stack.values.size()) {
            fail(context + ": CALL_INDIRECT function value slot " +
                 u64(ins.a) + " is not an evaluation-stack slot of the "
                 "current function");
        }
        const StackValue function_value = stack.values[function_slot];
        if (slot_count(function_value.type) != 1) {
            fail(context + ": CALL_INDIRECT function value occupies " +
                 u64(slot_count(function_value.type)) +
                 " slots; expected 1");
        }
        if (stack.values.size() - function_slot - 1 != ins.b) {
            fail(context + ": CALL_INDIRECT passes " + u64(ins.b) +
                 " argument value(s) but the stack holds " +
                 u64(stack.values.size() - function_slot - 1) +
                 " value(s) above the function value");
        }
        if (!is_handle(function_value.type)) {
            fail(context + ": CALL_INDIRECT found " +
                 describe(function_value.type) +
                 " where a function value was expected");
        }
        if (!function_value.type.has_signature) {
            fail(context + ": CALL_INDIRECT function value has no statically "
                 "known Function/Method signature");
        }
        if (check_null && function_value.is_null) {
            fail(context + ": CALL_INDIRECT calls a statically null function "
                 "value");
        }
        const Signature& signature =
            direct_signature(state(function_value.type.signature_module),
                             function_value.type.signature_type_id,
                             "CALL_INDIRECT function signature");
        if (ins.b != signature.params.size()) {
            fail(context + ": CALL_INDIRECT passes " + u64(ins.b) +
                 " argument(s) but the function signature expects " +
                 u64(signature.params.size()));
        }
        for (std::uint32_t arg = 0; arg < ins.b; ++arg) {
            const std::size_t value_index = function_slot + 1 + arg;
            if (!assignable(signature.params[arg],
                            stack.values[value_index].type)) {
                fail(context + ": CALL_INDIRECT argument " + u64(arg) +
                     " is " + describe(stack.values[value_index].type) +
                     " but the function signature expects " +
                     describe(signature.params[arg]));
            }
        }
        stack.values.resize(function_slot);
        stack.slots = 0;
        for (const StackValue& value : stack.values) {
            stack.slots += slot_count(value.type);
        }
        if (!signature.is_void) {
            push(stack, signature.return_type, false, fn.max_stack, context);
        }
        next();
        return result;
    }

    case fmt::RCSOpcode::FIELD_ADDR: {
        const StackValue base = pop(stack, context);
        if (base.type.kind != VKind::Address) {
            fail(context + ": FIELD_ADDR base is " + describe(base.type) +
                 ", not an address");
        }
        if (!base.type.has_pointee) {
            fail(context + ": FIELD_ADDR base has no statically known "
                 "pointee type");
        }
        ModuleState& base_module = state(base.type.pointee_module);
        const TypeInfo& owner =
            resolve_type(st, ins.b, "FIELD_ADDR owner");
        if (!owner.is_struct) {
            fail(context + ": FIELD_ADDR owner type id " + u64(ins.b) +
                 " is not a struct/class type");
        }
        VType base_pointee =
            type_from_id(base_module, base.type.pointee_type_id,
                         "FIELD_ADDR base pointee");
        VType owner_type = type_from_id(st, ins.b, "FIELD_ADDR owner");
        if (!types_compatible(base_pointee, owner_type)) {
            fail(context + ": FIELD_ADDR base points at " +
                 describe(base_pointee) + " but the owner type is " +
                 describe(owner_type));
        }
        if (ins.a >= owner.field_type_ids.size()) {
            fail(context + ": FIELD_ADDR field " + u64(ins.a) +
                 " is outside type id " + u64(ins.b) + "'s " +
                 u64(owner.field_type_ids.size()) + " fields");
        }
        const std::uint64_t field_type_id = owner.field_type_ids[ins.a];
        const std::uint64_t field_offset = owner.field_offsets[ins.a];
        VType field_type =
            type_from_id(st, field_type_id, "FIELD_ADDR field type");
        if (field_type.kind == VKind::Void) {
            fail(context + ": FIELD_ADDR field type is void");
        }
        if (field_offset > owner.type.size ||
            field_type.size > owner.type.size - field_offset) {
            fail(context + ": FIELD_ADDR field " + u64(ins.a) +
                 " span lies outside its owner aggregate");
        }
        VType address = make_address(st.index);
        address.has_pointee = true;
        address.pointee_module = st.index;
        address.pointee_type_id = field_type_id;
        push(stack, address, false, fn.max_stack, context);
        if (check_null && base.is_null) {
            fail(context + ": FIELD_ADDR computes a field address from a "
                 "statically null base");
        }
        next();
        return result;
    }

    case fmt::RCSOpcode::ELEM_ADDR: {
        const StackValue index = pop(stack, context);
        const StackValue base = pop(stack, context);
        if (base.type.kind != VKind::Address) {
            fail(context + ": ELEM_ADDR base is " + describe(base.type) +
                 ", not an address");
        }
        if (!base.type.has_pointee) {
            fail(context + ": ELEM_ADDR base has no statically known pointee "
                 "type");
        }
        if (!is_int(index.type)) {
            fail(context + ": ELEM_ADDR index is " + describe(index.type) +
                 ", not an integer");
        }
        VType element = operand_type(ins.b, "ELEM_ADDR element type");
        if (element.kind == VKind::Void) {
            fail(context + ": ELEM_ADDR element type is void");
        }
        if (element.size == 0 || ins.a == 0) {
            fail(context + ": ELEM_ADDR stride is zero");
        }
        if (static_cast<std::uint64_t>(ins.a) != element.size) {
            fail(context + ": ELEM_ADDR stride " + u64(ins.a) +
                 " does not match the element type size " +
                 u64(element.size));
        }
        if (element.size > 0xFFFFFFFFull) {
            fail(context + ": ELEM_ADDR element type is larger than the "
                 "address encoding allows");
        }
        ModuleState& base_module = state(base.type.pointee_module);
        VType base_pointee =
            type_from_id(base_module, base.type.pointee_type_id,
                         "ELEM_ADDR base pointee");
        bool element_ok = types_compatible(base_pointee, element);
        if (!element_ok) {
            const std::uint64_t root_id = nominal_root_id(
                base_module, base.type.pointee_type_id, "ELEM_ADDR base");
            const TypeInfo& root_info = resolve_type(
                base_module, root_id, "ELEM_ADDR base pointee");
            if (root_info.is_array) {
                VType array_element =
                    type_from_id(base_module, root_info.array_element_type_id,
                                 "ELEM_ADDR array element");
                element_ok = types_compatible(array_element, element);
            }
        }
        if (!element_ok) {
            fail(context + ": ELEM_ADDR base points at " +
                 describe(base_pointee) + ", which is neither " +
                 describe(element) + " nor an array of it");
        }
        VType address = make_address(st.index);
        address.has_pointee = true;
        address.pointee_module = st.index;
        address.pointee_type_id = ins.b;
        push(stack, address, false, fn.max_stack, context);
        if (check_null && base.is_null) {
            fail(context + ": ELEM_ADDR computes an element address from a "
                 "statically null base");
        }
        next();
        return result;
    }

    default:
        fail(context + ": unsupported D37 instruction");
    }
}

// ---------------------------------------------------------------------------
// Per-function code verification
// ---------------------------------------------------------------------------

void Verifier::verify_code(ModuleState& st, std::uint32_t function_index) {
    const LoadedModule& mod = *st.mod;
    if (function_index >= mod.functions.size()) {
        fail("module " + u64(st.index) + " function " + u64(function_index) +
             " is outside the function table");
    }
    const LoadedFunction& fn = mod.functions[function_index];
    const FunctionInfo& info = st.functions[function_index];
    const std::string function_context = "module " + u64(st.index) +
                                         " function " + u64(function_index);
    if (fn.code.empty()) {
        fail(function_context + ": function has no instructions and cannot "
             "terminate");
    }

    // Structural pass: every instruction must be a known, well-formed D37
    // instruction with in-range jumps.  This covers the whole stream; the
    // reachability pass below then requires every instruction to be reachable.
    for (std::size_t pc = 0; pc < fn.code.size(); ++pc) {
        verify_instruction_fields(fn, static_cast<std::uint32_t>(pc),
                                  function_context);
    }

    // Recover one type per local slot.  Parameters come from the function
    // signature; the other slots from the instructions that access them
    // (LOAD_LOCAL/STORE_LOCAL carry the value type, LOCAL_ADDR the pointee).
    std::vector<LocalBinding> locals(fn.max_locals);
    for (std::uint32_t i = 0; i < fn.parameter_count; ++i) {
        locals[i].set = true;
        locals[i].type = type_from_id(st, info.signature.param_type_ids[i],
                                      "parameter type");
    }
    for (std::size_t pc = 0; pc < fn.code.size(); ++pc) {
        const fmt::RCSInstr& ins = fn.code[pc];
        const fmt::RCSOpcode opcode =
            static_cast<fmt::RCSOpcode>(fmt::rcs_opcode(ins));
        const std::string context = function_context + " instruction " +
                                    u64(pc);
        switch (opcode) {
        case fmt::RCSOpcode::LOAD_LOCAL:
        case fmt::RCSOpcode::STORE_LOCAL: {
            if (ins.a >= fn.max_locals) {
                fail(context + ": local slot " + u64(ins.a) +
                     " is outside max_locals " + u64(fn.max_locals));
            }
            VType type = type_from_id(st, ins.b, "local value type");
            if (type.kind == VKind::Void) {
                fail(context + ": local value type is void");
            }
            LocalBinding& binding = locals[ins.a];
            if (!binding.set) {
                binding.set = true;
                binding.type = type;
            } else if (!types_compatible(binding.type, type)) {
                fail(context + ": local slot " + u64(ins.a) +
                     " is accessed as " + describe(binding.type) + " and " +
                     describe(type));
            }
            break;
        }
        case fmt::RCSOpcode::LOCAL_ADDR: {
            if (ins.a >= fn.max_locals) {
                fail(context + ": local slot " + u64(ins.a) +
                     " is outside max_locals " + u64(fn.max_locals));
            }
            const std::uint64_t pointee_id =
                direct_address_pointee(st, ins.b, "LOCAL_ADDR");
            VType type = type_from_id(st, pointee_id,
                                      "LOCAL_ADDR pointee");
            if (type.kind == VKind::Void) {
                fail(context + ": LOCAL_ADDR has a void pointee");
            }
            if (type.kind == VKind::Opaque) {
                fail(context + ": LOCAL_ADDR names an opaque "
                               "never-completed pointee type, which has no "
                               "storage layout");
            }
            LocalBinding& binding = locals[ins.a];
            if (!binding.set) {
                binding.set = true;
                binding.type = type;
            } else if (!types_compatible(binding.type, type)) {
                fail(context + ": local slot " + u64(ins.a) +
                     " is accessed as " + describe(binding.type) +
                     " and as the pointee " + describe(type) +
                     " of LOCAL_ADDR");
            }
            break;
        }
        default:
            break;
        }
    }

    // Worklist dataflow over the CFG.  Each reachable instruction gets the
    // stack state on entry; joins must agree in depth and type.  Nullness is
    // tracked as "definitely null" and merged with AND; a state change that
    // turns a definitely-null value into a maybe-null one re-queues the
    // successor.  Null dereference/call checks are deferred to a final pass
    // once the states have converged.
    const std::size_t n = fn.code.size();
    std::vector<StackState> states(n);
    std::vector<bool> has_state(n, false);
    std::vector<std::uint32_t> worklist;
    has_state[0] = true;
    worklist.push_back(0);
    std::size_t head = 0;
    auto merge = [&](std::uint32_t successor, const StackState& output) {
        if (successor >= n) {
            fail(function_context + " instruction " + u64(successor) +
                 ": successor lies outside the function");
        }
        if (!has_state[successor]) {
            has_state[successor] = true;
            states[successor] = output;
            worklist.push_back(successor);
            return;
        }
        StackState& existing = states[successor];
        if (existing.values.size() != output.values.size()) {
            fail(function_context + " instruction " + u64(successor) +
                 ": branch merge stack depth differs (" +
                 u64(existing.values.size()) + " vs " +
                 u64(output.values.size()) + ")");
        }
        bool null_changed = false;
        for (std::size_t i = 0; i < existing.values.size(); ++i) {
            if (!types_compatible(existing.values[i].type,
                                  output.values[i].type)) {
                fail(function_context + " instruction " + u64(successor) +
                     ": branch merge type differs at stack value " +
                     u64(i) + " (" +
                     describe(existing.values[i].type) + " vs " +
                     describe(output.values[i].type) + ")");
            }
            const bool merged = existing.values[i].is_null &&
                                output.values[i].is_null;
            if (merged != existing.values[i].is_null) {
                existing.values[i].is_null = merged;
                null_changed = true;
            }
        }
        if (null_changed) worklist.push_back(successor);
    };

    while (head < worklist.size()) {
        const std::uint32_t pc = worklist[head++];
        if (!has_state[pc]) continue;
        const SimResult result =
            simulate(st, fn, info, function_index, pc, states[pc], false);
        for (std::uint32_t successor : result.successors) {
            merge(successor, result.output);
        }
    }

    for (std::size_t pc = 0; pc < n; ++pc) {
        if (!has_state[pc]) {
            fail(function_context + " instruction " + u64(pc) +
                 ": unreachable instruction (the M0 D37 stream must contain "
                 "only reachable instructions)");
        }
    }

    // Final pass with null checks using the converged states.  Successors are
    // not propagated here; the states were already validated and converged.
    for (std::size_t pc = 0; pc < n; ++pc) {
        (void)simulate(st, fn, info, function_index,
                       static_cast<std::uint32_t>(pc), states[pc], true);
    }
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

bool Verifier::run() {
    try {
        if (program_.modules.empty()) {
            fail("loaded program contains no selected modules");
        }
        states_.resize(program_.modules.size());
        for (std::size_t i = 0; i < program_.modules.size(); ++i) {
            states_[i].mod = &program_.modules[i];
            states_[i].index = static_cast<std::uint32_t>(i);
        }
        verify_initialization_order();

        for (ModuleState& st : states_) {
            verify_type_table(st);
        }
        for (ModuleState& st : states_) {
            verify_function_metadata(st);
        }
        for (ModuleState& st : states_) {
            verify_constants(st);
            verify_globals(st);
        }
        for (ModuleState& st : states_) {
            verify_imports(st);
        }
        verify_entry_candidates();
        for (ModuleState& st : states_) {
            for (std::uint32_t i = 0;
                 i < static_cast<std::uint32_t>(st.mod->functions.size());
                 ++i) {
                verify_code(st, i);
            }
        }
        return true;
    } catch (const VerifyError& error) {
        diagnostics_.error(kErrVerify, rc::SourceLocation{}, error.what());
        return false;
    } catch (const std::exception& error) {
        diagnostics_.error(kErrVerify, rc::SourceLocation{},
                           std::string("internal verifier error: ") +
                               error.what());
        return false;
    }
}

} // namespace

bool verify_loaded_program(const LoadedProgram& program,
                           rc::Diagnostics& diagnostics) {
    Verifier verifier(program, diagnostics);
    return verifier.run();
}

} // namespace rc::backend
