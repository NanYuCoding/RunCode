#include "rc/compiler/rcif_lowering.hpp"

#include "rc/format/typeinfo.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rc {

namespace {

namespace rcif = format::rcif;

// ---------------------------------------------------------------------------
// Small type helpers
// ---------------------------------------------------------------------------

bool is_unsigned_capable(TypeKind kind) {
    return kind == TypeKind::Char || kind == TypeKind::Short ||
           kind == TypeKind::Int || kind == TypeKind::Long;
}

bool is_supported_scalar_type(const TypePtr& type) {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Bool:
    case TypeKind::Float:
    case TypeKind::Double:
        return !type->is_unsigned;
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
        return true;
    default:
        return false;
    }
}

// M1D-B2b: a fixed one-dimensional array of class objects. Supported as a
// local/module-scope object and as a class-array field of a class or struct;
// the class-element D17 record carries the physical (virtual vptr
// included) layout used as the array stride.
bool is_class_object_array_type(const TypePtr& type) {
    return type && type->kind == TypeKind::Array && type->element &&
           type->element->kind == TypeKind::Class;
}

// Class-array storage uses the non-const class record, exactly like a single
// class object (see collect_globals/lower_class_local). Constructors and
// destructors always receive C*; declared constness is enforced by the checker
// on every element/field/method use and never changes the physical storage.
TypePtr class_object_array_storage_type(const TypePtr& type) {
    if (!is_class_object_array_type(type)) return type;
    TypePtr element = makeClassType(type->element->name);
    return makeArray(std::move(element), type->array_size);
}

// RC-TYP-02: the pointer type produced by decaying a plain fixed array
// (`T[N]` -> `T*`). A const array decays to a pointer to const T. Nominal
// arrays are aggregate value types and keep their own type.
TypePtr decayed_array_pointer_type(const TypePtr& type) {
    if (!type || type->kind != TypeKind::Array || !type->element) return type;
    TypePtr element = type->element;
    if (type->is_const && !element->is_const) {
        element = std::make_shared<Type>(*element);
        element->is_const = true;
    }
    return makePointer(element);
}

bool is_numeric_scalar(const TypePtr& type) {
    if (!is_supported_scalar_type(type)) return false;
    return type->kind != TypeKind::Bool;
}

bool is_integral_scalar(const TypePtr& type) {
    if (!is_supported_scalar_type(type)) return false;
    switch (type->kind) {
    case TypeKind::Bool:
    case TypeKind::Float:
    case TypeKind::Double:
        return false;
    default:
        return true;
    }
}

// Enum values are scalar-like integer operands: the checker promotes them to
// int in arithmetic/comparison contexts, and switch accepts them.
bool is_numeric_operand_type(const TypePtr& type) {
    return is_numeric_scalar(type) ||
           (type && type->kind == TypeKind::Enum);
}

bool is_integral_value_type(const TypePtr& type) {
    return is_integral_scalar(type) ||
           (type && type->kind == TypeKind::Enum);
}

std::string describe_type(const TypePtr& type) {
    if (!type) return "<missing type>";
    std::string text;
    if (type->is_const) text += "const ";
    if (type->is_unsigned) text += "unsigned ";
    switch (type->kind) {
    case TypeKind::Void: text += "void"; break;
    case TypeKind::Bool: text += "bool"; break;
    case TypeKind::Char: text += "char"; break;
    case TypeKind::Short: text += "short"; break;
    case TypeKind::Int: text += "int"; break;
    case TypeKind::Long: text += "long"; break;
    case TypeKind::Float: text += "float"; break;
    case TypeKind::Double: text += "double"; break;
    case TypeKind::Pointer:
        text += "pointer to " + describe_type(type->element);
        break;
    case TypeKind::Reference:
        text += type->is_rvalue ? "rvalue reference to " : "reference to ";
        text += describe_type(type->element);
        break;
    case TypeKind::Array:
        text += "array of " + describe_type(type->element);
        break;
    case TypeKind::Struct:
        text += "struct " + type->name;
        break;
    case TypeKind::Class:
        text += "class " + type->name;
        break;
    case TypeKind::Enum:
        text += "enum " + type->name;
        break;
    case TypeKind::Nominal:
        text += "nominal type " + type->name;
        break;
    case TypeKind::Named:
        text += "named type " + type->name;
        break;
    case TypeKind::Function:
        text += "function type";
        break;
    case TypeKind::Auto:
        text += "auto";
        break;
    case TypeKind::Null:
        text += "null";
        break;
    }
    return text;
}

// A deterministic signature key matching the checker's same_signature_type for
// the supported scalar block: scalar const qualification is not part of the
// signature, while pointer/reference const qualification is.
std::string signature_type_key(const TypePtr& type) {
    if (!type) return "<null>";
    switch (type->kind) {
    case TypeKind::Void: return "V";
    case TypeKind::Bool: return "B";
    case TypeKind::Char: return type->is_unsigned ? "Uc" : "Sc";
    case TypeKind::Short: return type->is_unsigned ? "Us" : "Ss";
    case TypeKind::Int: return type->is_unsigned ? "Ui" : "Si";
    case TypeKind::Long: return type->is_unsigned ? "Ul" : "Sl";
    case TypeKind::Float: return "F";
    case TypeKind::Double: return "D";
    case TypeKind::Pointer:
        return std::string("P") +
               ((type->element && type->element->is_const) ? "c" : "n") + "(" +
               signature_type_key(type->element) + ")";
    case TypeKind::Reference:
        return std::string("R") + (type->is_rvalue ? "r" : "l") +
               ((type->element && type->element->is_const) ? "c" : "n") + "(" +
               signature_type_key(type->element) + ")";
    case TypeKind::Array:
        return "A" + std::to_string(type->array_size) + "(" +
               signature_type_key(type->element) + ")";
    case TypeKind::Struct: return "Nstruct:" + type->name;
    case TypeKind::Class: return "Nclass:" + type->name;
    case TypeKind::Enum: return "Nenum:" + type->name;
    case TypeKind::Nominal: return "Nnominal:" + type->name;
    case TypeKind::Named: return "Nnamed:" + type->name;
    case TypeKind::Function: {
        std::string key = "Fn(" + signature_type_key(type->element) + ";";
        for (const TypePtr& param : type->params) {
            key += signature_type_key(param);
            key.push_back(',');
        }
        key += ")";
        return key;
    }
    case TypeKind::Auto: return "Auto";
    case TypeKind::Null: return "Null";
    }
    return "?";
}

std::string function_key(const FunctionDecl& decl) {
    std::string key = decl.name;
    key.push_back('\x1f');
    for (const Param& param : decl.params) {
        key += signature_type_key(param.type);
        key.push_back('\x1e');
    }
    // RC-EXP-06 phase 2b: the target type of a conversion function is part of
    // its identity, so two free conversions with the same source and different
    // targets (which the checker accepts) must not share one lowering entry.
    if (decl.is_conversion && decl.return_type) {
        key.push_back('\x1d');
        key += signature_type_key(decl.return_type);
    }
    return key;
}

// Mirrors Checker::same_signature_type for function-value identity: scalar
// const qualification is not part of a signature, while pointer/reference
// target constness is. Function TypeRecords are compared by this signature
// relation, never by local type id.
bool same_signature_type(const TypePtr& a, const TypePtr& b) {
    if (!a || !b || a->kind != b->kind) return false;
    switch (a->kind) {
    case TypeKind::Function:
        if (!same_signature_type(a->element, b->element)) return false;
        if (a->params.size() != b->params.size()) return false;
        for (std::size_t i = 0; i < a->params.size(); ++i) {
            if (!same_signature_type(a->params[i], b->params[i])) return false;
        }
        return true;
    case TypeKind::Reference:
        return a->is_rvalue == b->is_rvalue && a->element && b->element &&
               a->element->is_const == b->element->is_const &&
               same_signature_type(a->element, b->element);
    case TypeKind::Pointer:
        return a->element && b->element &&
               a->element->is_const == b->element->is_const &&
               same_signature_type(a->element, b->element);
    case TypeKind::Array:
        return a->array_size == b->array_size &&
               same_signature_type(a->element, b->element);
    case TypeKind::Struct:
    case TypeKind::Class:
    case TypeKind::Enum:
    case TypeKind::Named:
    case TypeKind::Nominal:
        return a->name == b->name;
    case TypeKind::Bool:
    case TypeKind::Void:
    case TypeKind::Null:
        return true;
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
    case TypeKind::Float:
    case TypeKind::Double:
        return a->is_unsigned == b->is_unsigned;
    default:
        return false;
    }
}

// M1D-B3: the field/element index selected by initializer element i. The
// checker fills InitDesignator::target_index for positional and designated
// elements alike; hand-built Programs without designator metadata keep the
// historical positional interpretation.
int64_t initializer_target_index(const ExprPtr& init, std::size_t i) {
    if (init && init->kind == ExprKind::InitList &&
        i < init->designators.size() &&
        init->designators[i].target_index >= 0) {
        return init->designators[i].target_index;
    }
    return static_cast<int64_t>(i);
}

// Syntactic zero initializer check used for global arrays, which are stored as
// GlobalInitKind::Zero and never evaluated at runtime. Only literal zeros
// (and nested lists of them) are recognized; any other initializer is rejected
// with E_LOWER_UNSUPPORTED. Both `null` (the aggregate zero value) and
// `nullptr` (the null pointer constant) are zero for this purpose; a null
// pointer element in an array of pointers is therefore accepted in a global
// zero initializer list.
bool is_zero_initializer(const ExprPtr& expression) {
    if (!expression) return true;
    switch (expression->kind) {
    case ExprKind::NullLiteral:
        return true;
    case ExprKind::IntLiteral:
    case ExprKind::CharLiteral:
        return expression->int_value == 0;
    case ExprKind::BoolLiteral:
        return !expression->bool_value;
    case ExprKind::FloatLiteral:
        return expression->float_value == 0.0;
    case ExprKind::InitList:
        for (const ExprPtr& element : expression->args) {
            if (!is_zero_initializer(element)) return false;
        }
        return true;
    default:
        return false;
    }
}

// `nullptr` is the pointer-only null literal (null_value false). `null`
// (null_value true) is the ordinary zero/aggregate-zero value and is never a
// pointer.
bool is_nullptr_literal(const ExprPtr& expression) {
    return expression && expression->kind == ExprKind::NullLiteral &&
           !expression->null_value;
}

// A scalar literal whose value is zero. Pointer initialization treats such a
// literal as a null pointer constant; the checker normally rejects integer
// zero for a pointer, so this is only a defensive path for hand-built
// Programs. `null` is deliberately not covered (is_nullptr_literal covers
// nullptr; `null` is never a pointer).
bool is_zero_scalar_literal(const ExprPtr& expression) {
    if (!expression) return false;
    switch (expression->kind) {
    case ExprKind::IntLiteral:
    case ExprKind::CharLiteral:
        return expression->int_value == 0;
    case ExprKind::BoolLiteral:
        return !expression->bool_value;
    case ExprKind::FloatLiteral:
        return expression->float_value == 0.0;
    default:
        return false;
    }
}

// Syntactic null pointer initializer for a global pointer: nullptr, a zero
// scalar literal, or one of those wrapped in pointer casts. `null` is never
// accepted as a pointer. These initializers need no runtime code; the global
// is GlobalInitKind::Zero. Any other pointer initializer (for example &global)
// is rejected because it would require a runtime global initializer.
bool is_null_pointer_initializer(const ExprPtr& expression) {
    if (!expression) return false;
    if (is_nullptr_literal(expression)) return true;
    if (is_zero_scalar_literal(expression)) return true;
    if (expression->kind == ExprKind::Cast && expression->type &&
        expression->type->kind == TypeKind::Pointer) {
        return is_null_pointer_initializer(expression->lhs);
    }
    return false;
}

bool is_function_pointer_type(const TypePtr& type) {
    return type && type->kind == TypeKind::Pointer && type->element &&
           type->element->kind == TypeKind::Function;
}

bool to_rcif_scalar_kind(TypeKind kind, rcif::TypeKind& out) {
    switch (kind) {
    case TypeKind::Bool: out = rcif::TypeKind::Bool; return true;
    case TypeKind::Char: out = rcif::TypeKind::Char; return true;
    case TypeKind::Short: out = rcif::TypeKind::Short; return true;
    case TypeKind::Int: out = rcif::TypeKind::Int; return true;
    case TypeKind::Long: out = rcif::TypeKind::Long; return true;
    case TypeKind::Float: out = rcif::TypeKind::Float; return true;
    case TypeKind::Double: out = rcif::TypeKind::Double; return true;
    default: return false;
    }
}

int64_t integer_rank(TypeKind kind) {
    switch (kind) {
    case TypeKind::Char:
    case TypeKind::Short: return 1;
    case TypeKind::Int: return 2;
    case TypeKind::Long: return 3;
    default: return 0;
    }
}

TypePtr promote_scalar(const TypePtr& type) {
    if (type && (type->kind == TypeKind::Char || type->kind == TypeKind::Short ||
                 type->kind == TypeKind::Enum)) {
        return makeScalar(TypeKind::Int);
    }
    return type;
}

// Mirrors Checker::common_type for the supported scalar block. Returns nullptr
// for non-numeric inputs.
TypePtr common_scalar_type(const TypePtr& a, const TypePtr& b) {
    if (!is_numeric_operand_type(a) || !is_numeric_operand_type(b)) return nullptr;
    if (a->kind == TypeKind::Double || b->kind == TypeKind::Double) {
        return makeScalar(TypeKind::Double);
    }
    if (a->kind == TypeKind::Float || b->kind == TypeKind::Float) {
        return makeScalar(TypeKind::Float);
    }
    TypePtr left = promote_scalar(a);
    TypePtr right = promote_scalar(b);
    if (!left || !right) return nullptr;
    if (left->is_unsigned == right->is_unsigned) {
        return integer_rank(left->kind) >= integer_rank(right->kind) ? left : right;
    }
    TypePtr unsigned_type = left->is_unsigned ? left : right;
    TypePtr signed_type = left->is_unsigned ? right : left;
    if (integer_rank(unsigned_type->kind) >= integer_rank(signed_type->kind)) {
        return unsigned_type;
    }
    return signed_type;
}

// A scalar constant folded from a global initializer. `type` is the resolved
// type of the constant expression; integer-ish values keep their two's
// complement bit pattern normalized to that type's width (sign-extended for
// signed types, zero-extended for unsigned ones), while float/double values
// use `value`.
struct FoldedConstant {
    TypePtr type;
    bool is_float = false;
    std::uint64_t bits = 0;
    double value = 0.0;
};

int integer_width(const TypePtr& type) {
    if (!type) return 0;
    switch (type->kind) {
    case TypeKind::Bool: return 1;
    case TypeKind::Char: return 8;
    case TypeKind::Short: return 16;
    case TypeKind::Int: return 32;
    case TypeKind::Long: return 64;
    default: return 0;
    }
}

// Mirrors the runner's truncate_integer: keep the low `width` bits and sign
// extend for signed types. Bool keeps the canonical 0/1 representation.
std::uint64_t normalize_integer_bits(std::uint64_t bits, const TypePtr& type) {
    if (!type) return bits;
    if (type->kind == TypeKind::Bool) return bits != 0 ? 1 : 0;
    const int width = integer_width(type);
    if (width <= 0 || width >= 64) return bits;
    const std::uint64_t mask = (std::uint64_t{1} << width) - 1;
    std::uint64_t masked = bits & mask;
    if (!type->is_unsigned) {
        const std::uint64_t sign = std::uint64_t{1} << (width - 1);
        if ((masked & sign) != 0) masked |= ~mask;
    }
    return masked;
}

double integer_constant_as_double(const FoldedConstant& constant) {
    if (constant.type && constant.type->kind == TypeKind::Bool) {
        return constant.bits != 0 ? 1.0 : 0.0;
    }
    if (constant.type && constant.type->is_unsigned) {
        return static_cast<double>(constant.bits);
    }
    return static_cast<double>(static_cast<std::int64_t>(constant.bits));
}

// ---------------------------------------------------------------------------
// Lowerer
// ---------------------------------------------------------------------------

class Lowerer {
public:
    Lowerer(const Program& program, const HostTable& hosts, Diagnostics& diagnostics)
        : program_(program), hosts_(hosts), diagnostics_(diagnostics) {}

    bool run();

    const rcif::RcifFile& file() const {
        return file_;
    }

private:
    struct FunctionEntry {
        FunctionDeclPtr decl;
        std::string key;
        std::uint64_t func_id = 0;
        std::uint64_t symbol_id = 0;
        std::uint64_t name_ref = 0;
        TypePtr return_type;
        std::vector<TypePtr> param_types;
        std::uint64_t return_type_id = 0;
        std::vector<std::uint64_t> param_type_ids;
        std::uint64_t function_type_id = 0;
        // Materialized vtable support: a synthesized function that fills one
        // vtable slot (or traps a pure-virtual slot). Its body is neither an
        // AST function nor a hidden implementation: lower_vtable_thunk() casts
        // this, forwards the arguments and calls the final overrider's hidden
        // implementation (or runs the complete destruction chain for a virtual
        // destructor slot).
        enum class VtableThunkKind { None, Method, Pure, Destructor };
        VtableThunkKind vtable_thunk = VtableThunkKind::None;
        // Slot whose signature this thunk implements (index into virtual_slots_).
        std::size_t vtable_slot = 0;
        // Final overrider for a Method thunk (the hidden implementation entry
        // is resolved through member_entry_by_decl_ when lowering).
        const FunctionDecl* vtable_target = nullptr;
        // Class whose complete destruction chain a Destructor thunk runs.
        std::string vtable_class;
    };

    struct GlobalEntry {
        VariableDeclPtr decl;
        std::string name;
        std::uint64_t global_id = 0;
        std::uint64_t symbol_id = 0;
        std::uint64_t name_ref = 0;
        TypePtr type;
        std::uint64_t type_id = 0;
        rcif::GlobalInitKind init_kind = rcif::GlobalInitKind::Zero;
        std::uint64_t init_ref = 0;
        // M1D-A: a class reference global is stored as an 8-byte pointer to
        // the referred class. `type` above is that pointer (the D17 global
        // storage type); `reference_target` is the referred class.
        bool reference = false;
        TypePtr reference_target;
        // Materialized vtable/typeinfo globals synthesized by the lowerer.
        // They have no source declaration (`decl` is null), are always
        // runtime-initialized by the hidden module init function, and are
        // never destroyed by the hidden teardown function.
        enum class SyntheticKind { None, Vtable, Typeinfo, String };
        SyntheticKind synthetic = SyntheticKind::None;
        std::string synthetic_class;
        // M1E: decoded bytes of a hidden string-literal global. The global
        // type is const char[bytes + 1]; the hidden module init function
        // stores the bytes and leaves the terminating NUL (and any padding)
        // zero.
        std::string string_value;
    };

    // One vtable slot identity. Slots are created once by the class that first
    // declares the virtual function; every derived class layout references the
    // same slot and maps it to its own final overrider thunk.
    struct VirtualSlotInfo {
        std::string owner_class;
        const FunctionDecl* decl = nullptr; // declaration that introduced the slot
        std::string name;
        std::string signature_key;
        bool is_destructor = false;
        bool is_const_method = false;
        // Signature of the slot (declaring class this + declared parameters).
        std::uint64_t return_type_id = 0;
        std::uint64_t function_type_id = 0;
        std::uint64_t function_pointer_type_id = 0;
        // Position of this slot in the introducing class's vtable; base layout
        // prefix means every derived class uses the same index.
        std::size_t vtable_index = 0;
        // Shared pure-virtual trap thunk entry, if any class needs one.
        std::size_t trap_entry_index = static_cast<std::size_t>(-1);
    };

    // Per-class materialized vtable/typeinfo description.
    struct VirtualClassInfo {
        std::string name;
        std::vector<std::size_t> slot_ids;
        std::vector<std::size_t> entry_indices; // per slot -> entries_ index
        std::size_t dtor_slot = static_cast<std::size_t>(-1); // index into slot_ids
        std::uint64_t class_id = 0;
        bool abstract = false;
        bool final_class = false;
        bool virtual_destructor = false;
        std::string base_class;
        // Indexes into globals_ of the hidden globals, filled by
        // collect_virtual_globals().
        std::size_t vtable_global = static_cast<std::size_t>(-1);
        std::size_t typeinfo_global = static_cast<std::size_t>(-1);
    };

    // One deterministic IMPORTS record for a directly called host function.
    // import ids start at 1 and follow first direct-call order during function
    // lowering; only host functions actually called contribute a record.
    struct HostImportEntry {
        std::string name;
        std::uint64_t import_id = 0;
        std::uint64_t name_ref = 0;
        std::uint64_t provider_ref = 0;
        std::uint64_t signature_ref = 0;
    };

    struct LocalSlot {
        // For an ordinary local this is the declared type. For a reference
        // binding `type` is the checker-resolved target type and `reference`
        // is true: the slot itself stores the 8-byte address of the target
        // (internally a Pointer(target) slot).
        TypePtr type;
        std::uint64_t slot = 0;
        bool reference = false;
    };

    // A breakable control-flow context. Loop contexts carry a continue target;
    // switch contexts do not, so continue skips them.
    enum class ControlKind { Loop, Switch };

    struct ControlContext {
        ControlKind kind = ControlKind::Loop;
        std::uint64_t break_target = 0;
        std::uint64_t continue_target = 0;
        // M1B: scope depths to destroy when a jump leaves the construct.
        // break destroys the scope of the loop/switch itself and every inner
        // scope; continue keeps the for-loop's own scope (the for-init locals
        // live across iterations) and destroys only inner scopes.
        std::size_t break_scope = 0;
        std::size_t continue_scope = 0;
    };

    // Composite-type classification. Scalar/Enum/NominalScalar/Pointer are
    // value types that follow the scalar instruction paths (a pointer value is
    // an 8-byte scalar-like value); Struct/NominalStruct/NominalArray are
    // aggregate values that support zero/copy/assignment/aggregate function
    // ABI (field access exists for Struct; plain Array stays storage-only).
    enum class TypeClass {
        Unsupported,
        Scalar,
        Enum,
        NominalScalar,
        Pointer,
        Struct,
        NominalStruct,
        Array,
        // 8-byte function value (a code/function address). It is a value type
        // but never an array element type.
        Function,
        // A nominal whose underlying type is a pointer (the M0
        // `type Callback R(...)*` style and nominal pointer types over any
        // representable pointee). An 8-byte scalar-like pointer value.
        NominalPointer,
        // A nominal whose underlying type is a fixed array (`type Buffer
        // char[16]`). It has array storage and a first-class aggregate value
        // ABI (aggregate LOAD/STORE/ARG/CALL/RET like a struct). Plain
        // TypeClass::Array stays storage-only with no value ABI.
        NominalArray,
        // M4: a named type that was forward-declared but never completed
        // (struct/class/enum/type). It has no layout and is not a value: the only
        // representable uses are as a pointer target or a reference target,
        // where it becomes the canonical opaque D17 record described at
        // intern_named_type(). It is deliberately excluded from every
        // by-value/array classification so `S s;`, `S f()`, `sizeof(S)` and
        // arrays of S stay rejected (the checker already rejects them; the
        // lowering keeps the same guard for hand-built Programs).
        Opaque
    };

    struct NamedTypeEntry {
        enum class Kind { Struct, Enum, Nominal, Class };
        Kind kind = Kind::Struct;
        std::string name;
        StructDeclPtr struct_decl;
        EnumDeclPtr enum_decl;
        TypeDeclPtr type_decl;
        // M1B: a class is interned as a D17 TypeKind::Class aggregate whose
        // Field items are the declared fields. Methods/constructors/
        // destructors are lowered as hidden free functions, not TypeItems.
        ClassDeclPtr class_decl;
        bool complete = false;
        int class_state = 0; // 0 unknown, 1 computing, 2 done
        TypeClass cached_class = TypeClass::Unsupported;
        std::uint64_t type_id = 0;
        // D17 named pointee const: a const-qualified use of a named type
        // (Struct/Enum/Nominal) interns a *separate* TypeRecord whose flags
        // carry kTypeFlagConst. The non-const record keeps its historical id
        // (and is still interned eagerly for every named type), so programs
        // that never mention a const named target produce byte-identical
        // TYPES tables. The const record is created lazily on first use.
        std::uint64_t const_type_id = 0;
        // True while intern_named_type is building this record. A recursive
        // pointer reference may insert a placeholder record and return its id
        // before the outer call fills it in (the format allows local forward
        // references). Only cycles broken by a pointer can reach this path.
        bool intern_in_progress = false;
        // The same in-progress marker for the const variant. The two variants
        // have independent records and independent placeholders.
        bool const_intern_in_progress = false;
    };

    // The base object for an address chain: a local slot or a global symbol.
    struct AddressRoot {
        bool is_global = false;
        std::uint64_t slot = 0;
        std::uint64_t symbol_id = 0;
        TypePtr type;
    };

    // One step in a compile-time address path used by zeroing and initializer
    // lowering. Struct steps are field indices; array steps are constant element
    // indices (ADDR_ELEM). Dynamic indices are handled by emit_lvalue_address.
    struct AddressStep {
        enum class Kind { Field, Element };
        Kind kind = Kind::Field;
        std::uint64_t index = 0;
    };

    // ---- diagnostics -----------------------------------------------------
    bool fail(const SourceLocation& location, const std::string& message) {
        diagnostics_.error(kLowerUnsupportedCode, location, message);
        failed_ = true;
        return false;
    }

    // ---- top-level collection -------------------------------------------
    bool collect_named_types();
    // M1D-A: the D17 flattened field layout for every class. It is the
    // checker's all_fields with synthetic char-array padding fields inserted
    // where needed so the flattened D17 offsets/size match the checker layout
    // (empty bases and base trailing padding).
    bool build_class_layouts();
    // RC-CLS-01/RC-CLS-05: the D17 flattened field layout for every struct.
    // Derived fields keep the checker's base-first offsets; a non-empty base
    // contributes its full size (padding fields preserve the base's trailing
    // padding), while an empty base contributes nothing (EBO).
    bool build_struct_layouts();
    bool collect_functions();
    bool collect_globals();
    // Host function values: scan the checked Program for checker-resolved
    // host names used as values and append one hidden wrapper function per
    // distinct host (in first-use order) to entries_. Must run after
    // collect_functions() and before collect_globals(): wrapper ids follow all
    // user function ids, and global symbol ids (computed by collect_globals)
    // follow every function symbol including the wrappers. Wrappers still
    // precede the hidden global-init function id assigned in build_tables().
    bool collect_host_value_wrappers();
    const HostFunction* find_host_exact(const std::string& name) const;
    bool make_host_value_wrapper(const HostFunction& host, FunctionDeclPtr& decl);
    void scan_expr_for_host_values(const ExprPtr& expression,
                                   std::vector<std::string>& order) const;
    void scan_stmt_for_host_values(const StmtPtr& statement,
                                   std::vector<std::string>& order) const;
    void note_host_value(const ExprPtr& expression,
                         std::vector<std::string>& order) const;
    bool validate_signature(const FunctionDecl& decl);
    const GlobalEntry* find_global(const std::string& name) const;

    // ---- composite type classification / interning ----------------------
    // `through_pointer` is true only when the type is reached as the pointee of
    // a pointer. It lets a complete struct/enum in the middle of classification
    // be used provisionally as a pointer target (a pointer never needs the
    // pointee's layout), while a by-value dependency on a type in progress is
    // still an unrepresentable cycle. A final fixed-point sweep in
    // finalize_named_type_classes() removes any type that later turns out to be
    // unrepresentable, so a provisional pointer target can never stay accepted.
    TypeClass named_type_class(const std::string& name,
                               bool through_pointer = false);
    TypeClass classify_type(const TypePtr& type, bool through_pointer = false);
    TypeClass classify_pointer_type(const TypePtr& type);
    bool finalize_named_type_classes();
    // Named types involved in a by-value containment cycle (a struct/nominal
    // whose size would depend on itself without a pointer to break the cycle).
    // Such named types stay unsupported; pointer edges are deliberately not
    // followed.
    std::unordered_set<std::string> by_value_cycle_names() const;
    void collect_by_value_named_edges(
        const TypePtr& type, std::unordered_set<std::string>& out) const;
    bool is_scalar_value_type(const TypePtr& type) {
        const TypeClass cls = classify_type(type);
        return cls == TypeClass::Scalar || cls == TypeClass::Enum ||
               cls == TypeClass::NominalScalar || cls == TypeClass::Pointer ||
               cls == TypeClass::Function ||
               cls == TypeClass::NominalPointer;
    }
    bool is_pointer_value_type(const TypePtr& type) {
        return classify_type(type) == TypeClass::Pointer;
    }
    bool is_aggregate_value_type(const TypePtr& type) {
        const TypeClass cls = classify_type(type);
        return cls == TypeClass::Struct || cls == TypeClass::NominalStruct ||
               cls == TypeClass::NominalArray;
    }
    bool is_value_type(const TypePtr& type) {
        return is_scalar_value_type(type) || is_aggregate_value_type(type) ||
               is_array_value_type(type);
    }
    // True for both a plain fixed array and a nominal whose underlying type is a
    // fixed array. Neither has a whole-value ABI in this pass; the nominal form
    // only adds zero-initialization and addressing for local/global storage.
    bool is_array_value_type(const TypePtr& type) {
        const TypeClass cls = classify_type(type);
        return cls == TypeClass::Array || cls == TypeClass::NominalArray;
    }
    // Returns the fixed-array type that backs `type`: the type itself for an
    // array, the ultimate underlying array for a nominal-array type, or nullptr
    // for anything else.
    TypePtr backing_array_type(const TypePtr& type) const;
    bool is_supported_array_type(const TypePtr& type,
                                 bool through_pointer = false);
    // D17 named pointee const: is_const selects the const variant record
    // (same name/items, kTypeFlagConst set). The default keeps the historical
    // non-const record and its id.
    std::uint64_t intern_named_type(const std::string& name,
                                    bool is_const = false);
    std::uint64_t intern_array_type(const TypePtr& type);
    std::uint64_t value_type_id(const TypePtr& type);
    std::uint64_t constant_type_id(const TypePtr& type) {
        return value_type_id(type);
    }
    TypePtr storage_scalar_type(const TypePtr& type);
    // Follows a nominal base chain to its ultimate underlying type. Returns
    // nullptr for an incomplete/unknown nominal or a malformed chain.
    TypePtr nominal_underlying_type(const TypePtr& type) const;
    bool prepare_named_type_strings();
    bool intern_all_named_types();
    const StructDecl* direct_struct_decl(const TypePtr& type) const;
    // Struct declaration behind a struct or nominal-over-struct type.
    const StructDecl* struct_decl_for_type(const TypePtr& type) const;
    // Checker source-field index -> D17 layout item index for a struct.
    std::uint64_t struct_source_to_layout_index(
        const TypePtr& type, std::uint64_t source_index) const;
    const ClassDecl* direct_class_decl(const TypePtr& type) const;
    const ClassDecl* class_decl_by_name(const std::string& name) const;
    // Field vector of a struct, a class or a nominal over either. M1B uses
    // the same field/index lowering for classes as for structs. M1D-A: a
    // class field vector is the checker's flattened base-first all_fields,
    // and a class reference field is stored as a pointer to its target.
    const std::vector<Field>* fields_for_type(const TypePtr& type) const;
    TypePtr field_storage_type(const TypePtr& owner_type,
                               const TypePtr& field_type) const;
    bool find_struct_field(const TypePtr& struct_type, const std::string& name,
                           std::uint64_t& index, TypePtr& field_type,
                           bool* is_reference_field = nullptr) const;
    bool class_derives_from(const std::string& derived,
                            const std::string& base) const;
    bool struct_derives_from(const std::string& derived,
                             const std::string& base) const;

    // ---- M1D-B2b class-typed struct fields / implicit struct lifetime ----
    // True when the type stores a class object by value at any nesting depth.
    // Pointers, references and function values do not store their target.
    bool type_contains_class_value(const TypePtr& type) const;
    // True when destroying the value must run at least one class destructor.
    bool type_needs_destruction(const TypePtr& type) const;
    const StructDecl* struct_decl_by_name(const std::string& name) const;
    // Emit the default construction of every class subobject in an aggregate
    // whose storage is already zeroed. Classes run their default-constructor
    // chain and receive their materialized vptr; structs/arrays recurse in
    // declaration/index order.
    bool emit_default_construct_aggregate(
        const TypePtr& type,
        const std::function<bool(const TypePtr&, const SourceLocation&)>&
            emit_pointer,
        const SourceLocation& location);
    // Emit the destruction of every class subobject in a struct/array (classes
    // dispatch to the existing class destruction chain) in reverse order.
    bool emit_value_destruction(
        const TypePtr& type,
        const std::function<bool(const TypePtr&, const SourceLocation&)>&
            emit_pointer,
        const SourceLocation& location);
    // Recursive struct/array copy construction/assignment. Source and target
    // pointer slots name the non-const aggregate records.
    bool emit_struct_copy_object(const TypePtr& type,
                                 std::uint64_t source_pointer_slot,
                                 std::uint64_t target_pointer_slot,
                                 bool constructing, bool source_const,
                                 bool moving, const SourceLocation& location);
    // Materialize an lvalue or rvalue struct source to an address held in a
    // pointer slot. A struct-returning call reuses its caller temporary.
    bool emit_struct_source_address(const ExprPtr& source,
                                    const TypePtr& struct_type,
                                    std::uint64_t* source_pointer_slot,
                                    const SourceLocation& location);
    bool emit_struct_copy_construct_into_slot(
        std::uint64_t target_slot, const TypePtr& struct_type,
        const ExprPtr& source, bool source_const, bool source_rvalue,
        const SourceLocation& location);
    bool emit_struct_copy_construct_at_pointer(
        std::uint64_t target_pointer_slot, const TypePtr& struct_type,
        const ExprPtr& source, bool source_const, bool source_rvalue,
        const SourceLocation& location);
    bool materialize_struct_call_result(const ExprPtr& expression);
    bool lower_struct_argument(const ExprPtr& argument,
                               const TypePtr& param_type,
                               const SourceLocation& location);
    // Source classification: the checker-recorded value_copy_source_* flags,
    // with a syntactic fallback for expressions outside an annotated copy site.
    void classify_struct_source(const ExprPtr& source, bool* source_const,
                                bool* source_rvalue) const;
    // Select the class field's user copy/move constructor for the source
    // classification; null means implicit construction.
    FunctionDeclPtr select_struct_field_constructor(const Field& field,
                                                    bool source_const,
                                                    bool source_rvalue,
                                                    bool* error = nullptr) const;
    // M1D-B2b: element-wise copy/move construction or assignment of a
    // class-array field. Shared by class objects and structs: the source and
    // target pointer slots address the containing object and `field_index` is
    // the field's index in that object's D17 layout.
    bool emit_class_array_field_copy(
        const Field& field, const TypePtr& field_storage_type,
        std::uint64_t field_index, const TypePtr& owner_pointer_type,
        std::uint64_t source_pointer_slot,
        std::uint64_t target_pointer_slot, bool constructing,
        bool source_const, bool moving, const SourceLocation& location,
        const std::string& owner_label);
    // M1D-B2b: aggregate-initialize a class-array struct field. A nested
    // initializer list copy/move-constructs its supplied elements and
    // default-constructs the omitted ones; an omitted/null field default
    // constructs every element exactly once.
    bool emit_class_array_field_initializer(
        const AddressRoot& root, const Field& field, const TypePtr& field_type,
        const ExprPtr& value, const std::vector<AddressStep>& path,
        const SourceLocation& location);

    // ---- M1B class lowering ----------------------------------------------
    // One local class object whose destructor must run when its lexical scope
    // is left. Slots are compile-time local slot numbers; the entry is added
    // after the constructor call is emitted and removed with the scope.
    struct DestructionEntry {
        std::uint64_t slot = 0;
        std::string class_name;
        // M1D-B2b: a class array registers one entry for the whole array.
        // array_count == 0 is a single class object; a positive value is the
        // number of elements, destroyed from array_count-1 down to 0. The
        // element address is slot + element * physical class record size,
        // emitted as ADDR_LOCAL/ADDR_GLOBAL + constant index + ADDR_ELEM.
        std::uint64_t array_count = 0;
        // M1D-B2b module teardown: a class-object global is addressed through
        // its D17 global symbol instead of a local slot. The static
        // destruction chain is otherwise identical to a class local.
        bool is_global = false;
        std::uint64_t global_symbol_id = 0;
        // M1D-B2b: a const-qualified by-value class parameter keeps its const
        // class record as the local slot type (it must match the function
        // signature). The destructor chain addresses it through a const C*
        // and then casts to C* for the hidden destructor calls.
        bool const_qualified = false;
        // M1D-B2b: struct/array-of-struct whose class fields are destroyed
        // recursively by emit_value_destruction instead of a single class
        // chain.
        TypePtr value_type;
    };
    bool collect_class_members();
    // Materialized vtable/typeinfo metadata. Every class in a single-inheritance
    // hierarchy that contains a virtual surface gets a vptr field at offset 0,
    // a hidden vtable global and a hidden typeinfo descriptor global. The
    // vtable layout is the base layout (base slots first) followed by each newly
    // introduced virtual function in declaration order; overrides reuse the
    // base slot. Every slot is filled with a generated thunk whose signature is
    // the declaring class's virtual signature.
    bool assign_virtual_layout_classes();
    bool class_has_virtual_layout(const std::string& name) const;
    bool class_has_virtual_surface(const ClassDecl& cls) const;
    std::uint64_t class_id_of(const std::string& name) const;
    const FunctionDecl* final_overrider(const std::string& class_name,
                                        const FunctionDecl& method) const;
    // Build the per-class vtable slot layouts and the thunk entries that fill
    // them, and register the synthetic `$typeinfo` type. Called after
    // collect_class_members() and before the hidden globals are created.
    bool collect_virtual_tables();
    // Create the hidden `$vtable$<Class>` / `$typeinfo$<Class>` globals after
    // collect_globals() has assigned ids/symbols to the source globals.
    bool collect_virtual_globals();
    // M1E: every string literal that remains an expression (array-initializer
    // uses were rewritten to ordinary aggregate initializers by the checker)
    // gets a hidden static read-only char[N] global. The scan runs before the
    // global table is finalized and before any function is lowered, so the
    // literal's address is an ordinary ADDR_GLOBAL chain and all engines see
    // the same object. sizeof operands are not evaluated and create no global.
    bool collect_string_globals();
    void scan_string_expr(const ExprPtr& expression);
    void scan_string_stmt(const StmtPtr& statement);
    void scan_string_variable(const VariableDeclPtr& variable);
    void scan_string_function(const FunctionDeclPtr& function);
    // Emit the hidden init function's stores for one string global: each
    // decoded byte as a signed char element, followed by the zero terminator
    // and zero padding already present from the initial zero pass.
    bool emit_string_global_initializer(const GlobalEntry& global);
    bool lower_vtable_thunk(const FunctionEntry& entry);
    // Store the address of the class's vtable address point (slot 0) into the
    // object's vptr field (field 0). No-op for classes without a virtual layout.
    bool emit_vptr_store_this(const std::string& class_name,
                              const SourceLocation& location);
    bool emit_vptr_store_slot(const std::string& class_name,
                              std::uint64_t slot,
                              const SourceLocation& location);
    // M1D-B2b: a class-object global stores its vptr through the global symbol
    // address (the global analogue of the local slot store).
    bool emit_vptr_store_global(const std::string& class_name,
                                std::uint64_t symbol_id,
                                const SourceLocation& location);
    // Push the address of the class's vtable address point (vtable[0], i.e.
    // &$vtable$Class[1]) as a `void**` value. The object's vptr field holds
    // this address.
    bool emit_vptr_value(const std::string& class_name,
                         const SourceLocation& location);
    // The vptr field type of a virtual-layout class: `void**` (a pointer to
    // the vtable's `void*` slot element).
    TypePtr vptr_value_type() const;
    // M1D-B2a heap new/delete helpers.
    bool class_has_virtual_destructor(const std::string& class_name) const;
    bool emit_vptr_store_pointer(const std::string& class_name,
                                 std::uint64_t slot,
                                 const TypePtr& pointer_type,
                                 const SourceLocation& location);
    // M1D-B2b: copy only the declared class fields (base fields first, then
    // derived fields) from a class-value temporary into a target object
    // addressed through a pointer temporary. The hidden vptr field and the
    // synthetic layout padding are deliberately not copied: copy construction
    // sets the static class's vptr afterwards, while copy assignment must
    // preserve the target object's vptr and any derived fields that share a
    // base subobject's tail padding. M1D-B2b class fields are copied through
    // their own copy semantics: copy construction calls the field class's user
    // copy constructor when one is viable (or recursively copies its fields
    // otherwise); copy assignment is always memberwise.
    bool emit_class_copy_fields(const TypePtr& class_type,
                                std::uint64_t source_slot,
                                std::uint64_t target_address_slot,
                                bool constructing, bool source_const,
                                bool moving,
                                const SourceLocation& location);
    // Recursive core of emit_class_copy_fields. Both slots hold a pointer to
    // the non-const class record of the source/target object. `moving`
    // selects the implicit memberwise move for rvalue sources: a class field
    // uses its user move constructor (or, for assignment, its user move
    // assignment operator) when viable and otherwise recurses, while
    // scalar/pointer fields are copied. Assignment (constructing=false) with
    // moving=false is the default copy assignment.
    bool emit_class_copy_object(const std::string& class_name,
                                std::uint64_t source_pointer_slot,
                                std::uint64_t target_pointer_slot,
                                bool constructing, bool source_const,
                                bool moving,
                                const SourceLocation& location);
    // M1D-B2b: call a selected user assignment operator for the object at
    // target_pointer_slot from the object at source_pointer_slot. Both are
    // temporaries holding a pointer to the (non-const) class record; the
    // target is passed as `this`, the source as the single reference
    // parameter, and the C& result is discarded.
    bool emit_class_assignment_call(const FunctionDeclPtr& selected,
                                    std::uint64_t target_pointer_slot,
                                    const TypePtr& target_pointer_type,
                                    std::uint64_t source_pointer_slot,
                                    const TypePtr& source_pointer_type,
                                    const SourceLocation& location);
    // M1D-B2b: copy-construct a class object into `target_slot` from a class
    // source expression (an lvalue or class rvalue) using the checker-selected
    // user copy constructor, or the implicit memberwise copy when `selected`
    // is null. No default constructor runs. The target's static vptr is
    // written afterwards. The target object is not registered for destruction;
    // the caller decides whether it is a parameter carrier, a return object or
    // a real local.
    bool emit_class_copy_construct_into(std::uint64_t target_slot,
                                        const TypePtr& class_type,
                                        const ExprPtr& source,
                                        const FunctionDeclPtr& selected,
                                        bool source_const,
                                        bool source_rvalue,
                                        const SourceLocation& location);
    // M1D-B2b: evaluate a class source expression to the address of the
    // source object in a pointer temporary. A class lvalue is addressed in
    // place; a class-by-value call result is the materialized caller temporary
    // (its destructor stays registered); other rvalue forms are materialized
    // in an unregistered carrier temporary. Returns the temporary's slot.
    bool emit_class_source_address(const ExprPtr& source,
                                   const TypePtr& storage_type,
                                   std::uint64_t* source_pointer_slot,
                                   const SourceLocation& location);
    // M1D-B2b: construct a class object at an existing target pointer (local
    // or heap storage that is already zeroed) from a source expression using
    // the checker-selected copy/move constructor, the implicit memberwise
    // move for a non-const rvalue with no user move constructor, or the
    // implicit memberwise copy. Does not write the target vptr; callers
    // do so after this helper returns.
    bool emit_class_construct_into_pointer(std::uint64_t target_pointer_slot,
                                           const TypePtr& class_type,
                                           const ExprPtr& source,
                                           const FunctionDeclPtr& selected,
                                           bool source_const,
                                           bool source_rvalue,
                                           const SourceLocation& location);
    // M1D-B2b: by-value class argument. Constructs the callee parameter's copy
    // in a hidden caller temporary (using the checker-selected copy
    // constructor or the implicit memberwise copy), then pushes that temporary
    // as the aggregate argument value. The temporary is a carrier only: the
    // callee parameter is the owning object and is destroyed at function exit.
    bool lower_class_argument(const ExprPtr& argument,
                              const TypePtr& param_type,
                              const SourceLocation& location);
    // M1D-B2b: materialize a class-by-value call result into a hidden caller
    // temporary, register its destructor in the current scope, and leave the
    // aggregate value on the stack. This is the temporary the caller owns.
    bool materialize_class_call_result(const ExprPtr& expression);
    // RC-EXP-06 phase 2b: construct a synthesized converting-constructor
    // temporary in a hidden local, register its destructor, and leave its
    // aggregate value on the stack (the same shape as a class-by-value call
    // result). The temporary slot is recorded for class_call_temp_slots_ so a
    // copy/move construction can bind its constructor reference to it.
    bool lower_ctor_call(const ExprPtr& expression);
    // M1D-B2b: record a materialized class call result's temporary slot so a
    // move/copy construction can bind its constructor reference directly to
    // the temporary's actual object instead of making a second copy.
    bool register_class_temp_slot(const std::string& class_name,
                                  std::uint64_t slot,
                                  const SourceLocation& location);
    // Construct one class-typed field of owner_class. `emit_owner` emits a
    // pointer to the owner object in the requested pointer type (the object
    // may be `this`, a local/global/array element or a heap object). When
    // `init` selects a constructor the call uses its argument list; otherwise
    // the field is default-constructed. The field's hidden vptr is written
    // after construction when its class has a virtual layout.
    bool emit_class_field_construct(
        const std::string& owner_class, const Field& field,
        std::uint64_t field_index, const MemberInit* init,
        const std::function<bool(const TypePtr&, const SourceLocation&)>&
            emit_owner,
        const SourceLocation& location);
    // M1D-B2b: full destruction chain for a class object: the most-derived
    // destructor body, its class-typed fields in reverse declaration order,
    // then each base destructor body and its class-typed fields.
    bool emit_class_destruction_chain(
        const std::string& class_name,
        const std::function<bool(const TypePtr&, const SourceLocation&)>&
            emit_object_pointer,
        const SourceLocation& location);
    bool emit_destructor_chain_via_address(
        const std::string& class_name,
        const std::function<bool(const TypePtr&, const SourceLocation&)>&
            emit_pointer,
        const SourceLocation& location);
    bool lower_new_expression(const ExprPtr& expression);
    bool lower_delete_expression(const ExprPtr& expression);
    bool emit_pure_virtual_trap(const SourceLocation& location);
    bool lower_class_local(const VariableDeclPtr& var);
    // M1D-B2b fixed-size local arrays of class objects.
    bool lower_class_array_local(const VariableDeclPtr& var);
    // Emit the default construction of one class-array element whose address
    // is root + constant element index. Uses the declaration's checker-selected
    // constructor when one was chosen, otherwise the implicit default/base
    // constructor chain, mirroring lower_class_local for a single object.
    bool emit_class_array_element_constructor(
        const VariableDeclPtr& var, const std::string& class_name,
        const AddressRoot& root, std::uint64_t element_index,
        const SourceLocation& location);
    // Store the vptr into one class-array element.
    bool emit_vptr_store_array_element(const std::string& class_name,
                                       const AddressRoot& root,
                                       std::uint64_t element_index,
                                       const SourceLocation& location);
    bool lower_this_expression(const ExprPtr& expression);
    bool lower_method_call(const ExprPtr& expression);
    bool emit_bound_argument(const ExprPtr& argument, bool present,
                             const Param& param, const std::string& label,
                             std::size_t index);
    // M1D-B2b: bind an rvalue-reference argument. A class rvalue is bound to
    // the actual source object (the caller temporary for a by-value call, the
    // returned target value for an rvalue-reference-returning call, or a
    // carrier for other rvalue forms) so a move constructor can steal from it;
    // scalar/struct rvalues keep the M0 materialized-copy binding.
    bool emit_rvalue_reference_argument(const ExprPtr& argument,
                                        const TypePtr& target,
                                        const SourceLocation& location);
    bool emit_this_pointer(const TypePtr& target_type,
                           const SourceLocation& location);
    bool emit_scope_destructors(std::size_t target_depth,
                                const SourceLocation& location);
    bool emit_destructor_call(const DestructionEntry& entry,
                              const SourceLocation& location);
    bool class_has_destructor_chain(const std::string& class_name) const;
    bool emit_constructor_member_initializers(const FunctionDecl& decl);
    // M1D-A: default-construct `class_name` on an object whose address is
    // emitted by `emit_receiver` (a local slot address or the current `this`
    // converted to the constructor's this parameter type). Mirrors the
    // interpreter's call_default_constructor: a user-declared zero-argument
    // constructor wins, otherwise a base is default-constructed recursively
    // and a class without constructors/base emits nothing (fields are already
    // zero-initialized by the caller).
    bool emit_default_constructor_call(
        const std::string& class_name,
        const std::function<bool(const TypePtr&, const SourceLocation&)>&
            emit_receiver,
        const SourceLocation& location);
    // Emits a class-reference address: an lvalue address, then (for a class
    // target) a CAST that records the target pointer type. Base subobjects
    // are at offset 0, so the conversion is a no-op value cast.
    bool emit_reference_address(const ExprPtr& expression,
                                const TypePtr& target,
                                const SourceLocation& location);
    TypePtr class_this_type(const std::string& class_name, bool is_const) const;
    // Mirrors Checker::is_lvalue for the expression forms this pass accepts. A
    // non-addressable struct value used as a member/index base (a struct
    // returned by value from a call) is materialized into a hidden local temp.
    bool is_lvalue_expression(const ExprPtr& expression) const;
    bool emit_lvalue_address(const ExprPtr& expression);
    bool emit_root_address(const AddressRoot& root);
    bool emit_path_address(const AddressRoot& root,
                           const std::vector<AddressStep>& path);
    bool emit_zero_aggregate(const AddressRoot& root, const TypePtr& type,
                             const std::vector<AddressStep>& path,
                             const SourceLocation& location);
    bool emit_struct_initializer_list(const AddressRoot& root,
                                      const TypePtr& type, const ExprPtr& init,
                                      const std::vector<AddressStep>& path);
    bool emit_array_initializer_list(const AddressRoot& root,
                                     const TypePtr& type, const ExprPtr& init,
                                     const std::vector<AddressStep>& path);
    // True when the lvalue's address chain contains an index expression, a
    // pointer dereference or a pointer member access. Such an assignment may be
    // lowered only as a statement: the address chain is evaluated exactly once
    // and no result value is produced. Using one as an expression would have to
    // evaluate the chain twice.
    bool lvalue_requires_single_evaluation(const ExprPtr& expression) const;

    // ---- global constants -------------------------------------------------
    bool fold_global_initializer(const ExprPtr& expression,
                                 const std::string& global_name,
                                 FoldedConstant& out);
    // True when fold_global_initializer() can handle the expression without
    // diagnostics. Mirrors its literal/enum/unary subset syntactically; any
    // other global initializer is lowered at run time by the hidden init
    // function instead of being rejected.
    bool is_foldable_global_initializer(const ExprPtr& expression);
    bool emit_global_initializer_constant(const FoldedConstant& value,
                                          const TypePtr& target,
                                          const SourceLocation& location,
                                          std::uint64_t& constant_id);

    // ---- types -----------------------------------------------------------
    std::uint64_t add_type(const std::string& key, rcif::TypeRecord record);
    std::uint64_t intern_void_type();
    std::uint64_t intern_scalar_type(const TypePtr& type);
    std::uint64_t intern_signature_type(const TypePtr& type);
    // Address-chain pointer (no pointer const flag). base_type_id may name any
    // value type including an array.
    std::uint64_t intern_pointer_type(std::uint64_t base_type_id);
    // Declared pointer type: validates the pointee, interns the pointee type
    // first and preserves the pointer node's own const flag.
    std::uint64_t intern_pointer_type(const TypePtr& pointer_type);
    std::uint64_t intern_pointer_type(std::uint64_t base_type_id, bool is_const);
    // Validates an lvalue-reference type (T&) for this pass. `target` receives
    // the checker-resolved target type. Rvalue references, references to
    // void/function/reference, nominal-composite targets and targets that the
    // pass cannot represent are rejected. `context` prefixes the diagnostic.
    bool validate_reference_type(const TypePtr& type,
                                 const SourceLocation& location,
                                 const std::string& context, TypePtr& target);
    // Interns a TypeKind::Reference record (base_type_id = target). Rvalue
    // references are rejected before any record is created.
    std::uint64_t intern_reference_type(const TypePtr& type);
    // True when a Call expression invokes a function whose declared return
    // type is a (non-rvalue) reference. Such a CALL produces an address.
    bool is_reference_returning_call(const ExprPtr& expression) const;
    std::uint64_t intern_function_type(std::uint64_t return_type_id,
                                       const std::vector<std::uint64_t>& param_type_ids);
    std::uint64_t string_id(const std::string& value);

    // ---- constants -------------------------------------------------------
    std::uint64_t intern_i64_constant(const TypePtr& type, std::int64_t value);
    std::uint64_t intern_u64_constant(const TypePtr& type, std::uint64_t value);
    std::uint64_t intern_f64_constant(const TypePtr& type, double value);
    std::uint64_t intern_null_constant(const TypePtr& type);
    bool emit_zero_constant(const TypePtr& type, const SourceLocation& location);
    // Emits a null pointer constant (Constant::Null) typed as `pointer_type`.
    bool emit_null_pointer_constant(const TypePtr& pointer_type,
                                    const SourceLocation& location);

    // ---- symbol/type tables ---------------------------------------------
    bool build_tables();
    bool populate_file();

    // ---- function lowering ----------------------------------------------
    bool lower_function(const FunctionEntry& entry);
    // Lowers the hidden module global-init function (no Symbol, symbol_id 0,
    // function id after all user functions) when build_tables marked at least
    // one global as GlobalInitKind::Function. It zero-initializes every
    // runtime-initialized global in source order and then evaluates the
    // initializers in source order.
    bool lower_global_init_function();
    // M1D-B2b: hidden module-teardown function. Emitted only when at least one
    // class-object global has a non-trivial destructor chain; destroys those
    // globals in reverse declaration (construction) order. Its D17 function
    // flags carry kFunctionFlagModuleTeardown and it has symbol_id 0.
    bool lower_global_teardown_function();
    bool emit_runtime_global_initializer(const GlobalEntry& global);
    // M1D-B2b: construct one class-object global in the hidden module init
    // function (selected constructor or the implicit default chain), then
    // write its vptr. Destructor-at-exit is not represented
    // by the current init-only module lifecycle.
    bool emit_runtime_class_global_initializer(const GlobalEntry& global);
    // M1D-B2b: default-construct every element of a module-scope class array
    // in the hidden init function, in source (index) order. There is no
    // destructor-at-exit pass in the current module lifecycle.
    bool emit_runtime_class_array_global_initializer(const GlobalEntry& global);
    bool lower_statement(const StmtPtr& statement);
    // M1D-B2b: lower a conditionally or repeatedly executed statement body in
    // its own destruction scope. Class return temporaries created inside the
    // body are destroyed at the end of that body (or by the existing return/
    // break/continue scope cleanup), never at the enclosing scope. Class local
    // declarations in the body stay rejected (unsafe context) as before.
    bool lower_scoped_statement(const StmtPtr& statement, bool& falls_through);
    // M1D-B2b: lower a loop condition in its own temporary destruction scope so
    // class return temporaries are destroyed once per condition evaluation
    // (and only when the condition actually ran). The bool result stays on the
    // evaluation stack while the destructor calls run.
    bool lower_condition_in_temp_scope(const ExprPtr& expression,
                                       const char* context,
                                       const SourceLocation& location);
    // M1D-B2b: lower a discarded full-expression (for-loop step) in a
    // temporary destruction scope.
    bool lower_discarded_in_temp_scope(const ExprPtr& expression,
                                       const SourceLocation& location);
    bool lower_local(const VariableDeclPtr& var);
    bool lower_expression(const ExprPtr& expression);
    // Lowers `expression` as a value of `target` type. A nullptr operand
    // becomes a null pointer constant of the target pointer type before
    // falling back to lower_expression + convert_to.
    bool lower_value_as(const ExprPtr& expression, const TypePtr& target,
                        const SourceLocation& location);
    // RC-TYP-02: emits the decayed pointer value for an array expression
    // (`T[N]` -> `T*`, the address of element 0). The array may be an lvalue or
    // a temporary materialized in a hidden local; the result is converted to
    // `target` (which may add const, become void* or name a base class).
    bool emit_array_decay(const ExprPtr& expression, const TypePtr& target,
                          const SourceLocation& location);
    bool lower_unary(const ExprPtr& expression);
    bool lower_binary(const ExprPtr& expression);
    bool lower_pointer_comparison(const ExprPtr& expression,
                                  bool is_equal);
    // RC-EXP-04: built-in object pointer arithmetic (p+n / n+p / p-n / p-q)
    // and relational ordering (p<q, ...). Pointer operands may be plain
    // arrays, which decay to element pointers here. The value's checker type
    // selects the result kind: a pointer for p +/- n, a signed long for p-q,
    // and bool for relational ordering.
    bool lower_pointer_arithmetic(const ExprPtr& expression);
    bool lower_pointer_relational(const ExprPtr& expression);
    // Validates an object pointer pointee for pointer arithmetic. The returned
    // checker-visible size is only a completeness guard; every engine derives
    // the physical stride from the D17 type record (a class record includes
    // the hidden vptr field). void*, function pointers and references are
    // rejected for hand-built Programs.
    bool pointer_arithmetic_stride(const TypePtr& pointer_type,
                                   const SourceLocation& location,
                                   std::int64_t& stride);
    bool lower_assignment(const ExprPtr& expression, bool value_used = true,
                          bool lvalue_result = false);
    bool lower_call(const ExprPtr& expression);
    bool lower_indirect_call(const ExprPtr& expression);
    bool lower_discarded_expression(const ExprPtr& expression);
    // Emits LoadFunc for a function name used as a value (result_type is the
    // Function record) or as an address (result_type is Pointer(Function)).
    // Host functions and declarations without a body are rejected: only
    // user-defined Program functions have code addresses here.
    bool emit_function_value(const ExprPtr& name, const TypePtr& result_type);

    // ---- M0 expression/statement extensions -----------------------------
    bool lower_bool_value(const ExprPtr& expression, const char* context);
    bool lower_ternary(const ExprPtr& expression);
    bool lower_logical(const ExprPtr& expression);
    bool lower_compound_assignment(const ExprPtr& expression, bool value_used);
    bool lower_incdec(const ExprPtr& expression, bool value_used);
    bool lower_sizeof(const ExprPtr& expression);
    bool lower_countof(const ExprPtr& expression);
    bool lower_alignof(const ExprPtr& expression);
    // Emits a compile-time unsigned-long query result (sizeof/countof/alignof)
    // as the same constant representation, so every downstream path agrees.
    bool emit_query_result_constant(const ExprPtr& expression,
                                    std::int64_t value, const char* query);
    bool lower_exit(const StmtPtr& statement);
    bool lower_host_call(const ExprPtr& expression, const HostFunction& host);
    // Compile-time M0 layout size. Returns false with E_LOWER_UNSUPPORTED for
    // types that have no computable/valid M0 layout (void, function values,
    // incomplete structs/arrays, unresolved types).
    bool compute_sizeof_type(const TypePtr& type, const SourceLocation& location,
                             std::int64_t& size);
    bool compute_sizeof_type_impl(const TypePtr& type,
                                  const SourceLocation& location,
                                  std::int64_t& size, std::int64_t& align,
                                  std::vector<std::string>& stack);
    // RC-TYP-10 compile-time queries. countof validates the complete operand
    // layout, then answers the outermost fixed array count (nominal arrays
    // unwrap to their underlying array) or 1. alignof reuses the sizeof layout
    // walk and returns the source-visible alignment.
    bool compute_countof_type(const TypePtr& type, const SourceLocation& location,
                              std::int64_t& count);
    bool compute_alignof_type(const TypePtr& type, const SourceLocation& location,
                              std::int64_t& alignment);
    // D17 physical layout size (every nested polymorphic class contributes its
    // vptr). Used for the materialized typeinfo descriptor's `size` field; the
    // checker-visible sizeof of a virtual class stays the logical size.
    bool compute_d17_type_size_impl(const TypePtr& type,
                                    const SourceLocation& location,
                                    std::int64_t& size, std::int64_t& align,
                                    std::vector<std::string>& stack);
    // Initializers for the hidden typeinfo/vtable globals, emitted into the
    // hidden module init function before any source global is constructed.
    bool emit_typeinfo_initializer(const VirtualClassInfo& info);
    bool emit_vtable_initializer(const VirtualClassInfo& info);
    // Hidden local temporaries (no user-visible name; they count in
    // local_count). Values are moved through the normal local slot paths.
    bool emit_temp_store(std::uint64_t slot, const TypePtr& type);
    bool emit_temp_load(std::uint64_t slot, const TypePtr& type);
    bool emit_numeric_one(const TypePtr& type, const SourceLocation& location);
    // Converts a numeric operation result back into an assignment/++/-- target
    // type. Enum targets need an explicit CAST from the promoted integer type;
    // all other numeric targets use the existing implicit conversion path.
    bool convert_numeric_to_target(const TypePtr& from, const TypePtr& to,
                                   const SourceLocation& location);
    // Materializes a zero aggregate value (`null` in a struct/nominal-struct
    // value context) through a hidden local temporary.
    bool emit_null_aggregate_value(const TypePtr& type,
                                   const SourceLocation& location);
    const HostFunction* find_host(const std::string& name) const;
    // Resolves a direct call name the same way the checker's find_functions
    // does: the current function's namespace prefixes from innermost to
    // outermost, then the unqualified name.
    const HostFunction* find_host_call(const std::string& name) const;
    // Creates (or finds) the Function TypeTable record and the IMPORTS record
    // for a direct host call.
    bool ensure_host_import(const HostFunction& host, std::uint64_t& import_id);

    // ---- control-flow lowering ------------------------------------------
    bool lower_condition(const ExprPtr& expression, const char* context);
    bool lower_if(const StmtPtr& statement);
    bool lower_while(const StmtPtr& statement);
    bool lower_do_while(const StmtPtr& statement);
    bool lower_for(const StmtPtr& statement);
    bool lower_switch(const StmtPtr& statement);
    bool lower_break(const StmtPtr& statement);
    bool lower_continue(const StmtPtr& statement);
    bool emit_switch_case_test(const TypePtr& switch_type, std::uint64_t temp_slot,
                               const SwitchCase& entry);
    bool emit_bool_constant(bool value, const SourceLocation& location);

    bool convert_to(const TypePtr& from, const TypePtr& to,
                    const SourceLocation& location);
    bool same_value_type(const TypePtr& a, const TypePtr& b) const;
    // Mirrors Checker::can_implicit for pointer-to-pointer conversions:
    // T* -> const T* and T* -> void* only.
    bool pointer_implicitly_convertible(const TypePtr& from,
                                        const TypePtr& to) const;

    // ---- IR helpers ------------------------------------------------------
    void emit(rcif::Opcode opcode, std::uint64_t type_ref,
              std::vector<rcif::Operand> operands = {}) {
        builder_->emit(opcode, type_ref, std::move(operands));
    }

    std::uint64_t allocate_block() {
        return next_block_id_++;
    }

    void begin_block(std::uint64_t block_id) {
        builder_->begin_block(block_id);
        current_block_id_ = block_id;
        terminated_ = false;
    }

    void emit_br(std::uint64_t target) {
        emit(rcif::Opcode::Br, 0, {rcif::Operand::block_id(target)});
        terminated_ = true;
    }

    void emit_cond_br(std::uint64_t true_target, std::uint64_t false_target) {
        emit(rcif::Opcode::CondBr, 0,
             {rcif::Operand::block_id(true_target),
              rcif::Operand::block_id(false_target)});
        terminated_ = true;
    }

    void emit_unreachable() {
        emit(rcif::Opcode::Unreachable, 0);
        terminated_ = true;
    }

    void push_scope() {
        scopes_.emplace_back();
        destruction_scopes_.emplace_back();
    }

    void pop_scope() {
        scopes_.pop_back();
        destruction_scopes_.pop_back();
    }

    void declare_local(const std::string& name, LocalSlot slot) {
        if (scopes_.empty()) scopes_.emplace_back();
        scopes_.back()[name] = slot;
    }

    bool lookup_local(const std::string& name, LocalSlot& out) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto found = it->find(name);
            if (found != it->end()) {
                out = found->second;
                return true;
            }
        }
        return false;
    }

    const Program& program_;
    HostTable hosts_;
    Diagnostics& diagnostics_;
    bool failed_ = false;

    std::vector<HostImportEntry> host_imports_;
    std::unordered_map<std::string, std::size_t> host_import_by_name_;
    rcif::ImportTable imports_;

    std::vector<FunctionEntry> entries_;
    std::unordered_map<std::string, std::size_t> entry_index_by_key_;
    // Host function values (M0 surface): a host function referenced as a
    // value/`&host` is represented by a synthesized hidden wrapper function
    // with the host's signature whose body is a direct CALL_NATIVE. The map
    // holds the wrapper's index in entries_, keyed by the host symbol name
    // recorded in the checker-resolved Name expression.
    std::unordered_map<std::string, std::size_t> host_value_wrapper_by_name_;
    std::vector<GlobalEntry> globals_;
    std::unordered_map<std::string, std::size_t> global_index_by_name_;
    rcif::GlobalTable global_table_;
    // Hidden module global-init function, emitted only when at least one
    // global needs runtime initialization. Its function id is after every
    // user function and it has no Symbol (symbol_id 0).
    bool global_init_needed_ = false;
    std::uint64_t global_init_func_id_ = 0;
    // Hidden module teardown function (M1D-B2b). Emitted only when at least
    // one class-object global has a destructor chain; its D17 function id
    // follows the hidden init function (teardown implies runtime
    // initialization for every class-object global).
    bool global_teardown_needed_ = false;
    std::uint64_t global_teardown_func_id_ = 0;

    // Named type declarations in complete-definition order (fully qualified
    // names, as the parser/checker store them).
    std::vector<std::string> named_order_;
    std::unordered_map<std::string, NamedTypeEntry> named_types_;
    // Flattened D17 field layout per class (see build_class_layouts).
    std::unordered_map<std::string, std::vector<Field>> class_layouts_;
    // RC-CLS-05 struct D17 layouts and the source-field-index to layout-item
    // map (synthetic padding items shift the D17 field indices).
    std::unordered_map<std::string, std::vector<Field>> struct_layouts_;
    std::unordered_map<std::string, std::vector<std::int64_t>>
        struct_source_to_layout_;
    // M1D-B1 virtual layout: classes whose hierarchy contains a virtual
    // surface carry the hidden vptr field at offset 0; class_ids_ maps
    // those classes to the nonzero ids carried by their typeinfo descriptors.
    std::unordered_set<std::string> virtual_layout_classes_;
    std::unordered_map<std::string, std::uint64_t> class_ids_;
    std::unordered_map<std::string, std::int64_t> enum_constant_values_;
    // Recursion guard for classification through nominal pointer/array bases.
    int named_type_class_depth_ = 0;

    rcif::StringTable strings_;
    rcif::TypeTable types_;
    rcif::ConstPool constants_;
    rcif::SymbolTable symbols_;
    rcif::IrModule module_;
    std::unordered_map<std::string, std::uint64_t> type_ids_;
    std::unordered_map<std::string, std::uint64_t> constant_ids_;

    // Class members are lowered as hidden free functions. The checker-selected
    // member declaration in the AST points to the original FunctionDecl; this
    // map resolves it to the hidden entry (the hidden decl carries the extra
    // leading `this` parameter and a unique internal name).
    std::unordered_map<const FunctionDecl*, std::size_t> member_entry_by_decl_;
    // Materialized vtable/typeinfo metadata. Slots are in creation order;
    // virtual_slot_by_decl_ maps every virtual method/destructor declaration
    // (including pure and overriding declarations) to the slot it implements.
    std::vector<VirtualSlotInfo> virtual_slots_;
    std::unordered_map<std::string, VirtualClassInfo> virtual_classes_;
    std::unordered_map<const FunctionDecl*, std::size_t> virtual_slot_by_decl_;
    // Materialized class-by-value call result expression -> caller temporary
    // slot. Used to move/copy-construct directly from the call temporary.
    std::unordered_map<const Expr*, std::uint64_t> class_call_temp_slots_;
    // M1D-B2b: materialized struct-by-value call result expression -> caller
    // temporary slot (only for structs that store class objects by value).
    std::unordered_map<const Expr*, std::uint64_t> struct_call_temp_slots_;
    // M1E: string literal expression -> index into globals_ of its hidden
    // static read-only char[N] object.
    std::unordered_map<const Expr*, std::size_t> string_globals_;

    // Function-local lowering state.
    const FunctionEntry* current_entry_ = nullptr;
    rcif::FunctionBuilder* builder_ = nullptr;
    std::vector<std::unordered_map<std::string, LocalSlot>> scopes_;
    // Parallel to scopes_: class locals declared in each lexical scope, in
    // declaration order. Cleanup runs in reverse order when the scope exits.
    std::vector<std::vector<DestructionEntry>> destruction_scopes_;
    // True while lowering a statement that is not a direct block/function/
    // for-init statement (an unbraced if/loop body or a switch case statement).
    // A class local there could be skipped or repeated at run time, so its
    // compile-time destructor list would be wrong; such declarations are
    // rejected with E_LOWER_UNSUPPORTED instead of miscompiled.
    bool class_local_unsafe_context_ = false;
    std::uint64_t local_count_ = 0;
    std::uint64_t next_block_id_ = 0;
    std::uint64_t current_block_id_ = 0;
    bool terminated_ = false;
    std::vector<ControlContext> controls_;

    rcif::RcifFile file_;
};

bool Lowerer::run() {
    class_call_temp_slots_.clear();
    struct_call_temp_slots_.clear();
    if (!collect_named_types()) return false;
    if (!finalize_named_type_classes()) return false;
    if (!collect_functions()) return false;
    if (!collect_class_members()) return false;
    // Materialized vtables: slot layouts and the hidden thunk functions are
    // collected before the host-value wrappers so every synthesized function
    // still precedes the globals and keeps the global symbol ids unique.
    if (!collect_virtual_tables()) return false;
    // Host-value wrappers are appended to entries_ before collect_globals so
    // the global symbol ids computed there stay unique (globals follow every
    // function symbol, including the synthesized wrappers).
    if (!collect_host_value_wrappers()) return false;
    if (!collect_globals()) return false;
    // Hidden string-literal globals follow the source globals (and precede
    // the vtable/typeinfo globals) so their ids/symbols are deterministic.
    if (!collect_string_globals()) return false;
    // Hidden `$vtable$<Class>` / `$typeinfo$<Class>` globals follow the source
    // globals so their ids/symbols are deterministic.
    if (!collect_virtual_globals()) return false;
    if (!build_tables()) return false;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (!lower_function(entries_[i])) return false;
    }
    if (global_init_needed_) {
        if (!lower_global_init_function()) return false;
    }
    if (global_teardown_needed_) {
        if (!lower_global_teardown_function()) return false;
    }
    return populate_file();
}

bool Lowerer::collect_named_types() {
    named_order_.clear();
    named_types_.clear();
    class_layouts_.clear();
    struct_layouts_.clear();
    struct_source_to_layout_.clear();
    enum_constant_values_.clear();

    std::unordered_set<std::string> ordered;
    for (const TopDecl& top : program_.declarations) {
        NamedTypeEntry::Kind kind;
        std::string name;
        bool complete = false;
        StructDeclPtr struct_decl;
        EnumDeclPtr enum_decl;
        TypeDeclPtr type_decl;
        ClassDeclPtr class_decl;
        if (top.kind == TopKind::Struct && top.struct_decl) {
            kind = NamedTypeEntry::Kind::Struct;
            name = top.struct_decl->name;
            complete = top.struct_decl->complete;
            struct_decl = top.struct_decl;
        } else if (top.kind == TopKind::Enum && top.enum_decl) {
            kind = NamedTypeEntry::Kind::Enum;
            name = top.enum_decl->name;
            complete = top.enum_decl->complete;
            enum_decl = top.enum_decl;
        } else if (top.kind == TopKind::Type && top.type_decl) {
            kind = NamedTypeEntry::Kind::Nominal;
            name = top.type_decl->name;
            complete = top.type_decl->complete;
            type_decl = top.type_decl;
        } else if (top.kind == TopKind::Class && top.class_decl) {
            kind = NamedTypeEntry::Kind::Class;
            name = top.class_decl->name;
            complete = top.class_decl->complete;
            class_decl = top.class_decl;
        } else {
            continue;
        }

        auto found = named_types_.find(name);
        if (found == named_types_.end()) {
            NamedTypeEntry entry;
            entry.kind = kind;
            entry.name = name;
            found = named_types_.emplace(name, std::move(entry)).first;
        }
        NamedTypeEntry& entry = found->second;
        // The checker has already rejected conflicting/redefined names; keep
        // the first complete definition and remember incomplete declarations
        // only so that uses can be rejected with a useful diagnostic.
        if (complete) {
            entry.complete = true;
            if (kind == NamedTypeEntry::Kind::Struct) {
                entry.struct_decl = struct_decl;
            } else if (kind == NamedTypeEntry::Kind::Enum) {
                entry.enum_decl = enum_decl;
            } else if (kind == NamedTypeEntry::Kind::Class) {
                entry.class_decl = class_decl;
            } else {
                entry.type_decl = type_decl;
            }
            if (ordered.insert(name).second) named_order_.push_back(name);
        }
    }

    for (const std::string& name : named_order_) {
        const NamedTypeEntry& entry = named_types_.at(name);
        if (entry.kind != NamedTypeEntry::Kind::Enum || !entry.enum_decl) continue;
        for (const EnumMember& member : entry.enum_decl->members) {
            enum_constant_values_[entry.name + "::" + member.name] = member.value;
        }
    }
    if (!assign_virtual_layout_classes()) return false;
    if (!build_class_layouts()) return false;
    return build_struct_layouts();
}

bool Lowerer::class_has_virtual_surface(const ClassDecl& cls) const {
    if (cls.is_abstract) return true;
    for (const FunctionDeclPtr& method : cls.methods) {
        if (!method) continue;
        if (method->is_virtual || method->is_override || method->is_final ||
            method->is_pure) {
            return true;
        }
    }
    for (const FunctionDeclPtr& ctor : cls.ctors) {
        if (!ctor) continue;
        if (ctor->is_virtual || ctor->is_override || ctor->is_final ||
            ctor->is_pure) {
            return true;
        }
    }
    return cls.dtor && (cls.dtor->is_virtual || cls.dtor->is_override ||
                        cls.dtor->is_final || cls.dtor->is_pure);
}

// Materialized vtables: a single-inheritance hierarchy that contains any
// virtual surface gets one hidden vptr field at offset 0. Every class in that hierarchy
// (all ancestors and descendants, including otherwise non-virtual classes
// used as bases of a virtual class) carries the field, so the base subobject
// stays at offset 0 and class pointer/reference conversions remain no-op
// pointer CASTs. Hierarchies without virtual members keep the exact M1D-A
// flattened layout.
bool Lowerer::assign_virtual_layout_classes() {
    virtual_layout_classes_.clear();
    class_ids_.clear();
    std::unordered_set<std::string> virtual_roots;
    for (const std::string& name : named_order_) {
        const NamedTypeEntry& entry = named_types_.at(name);
        if (entry.kind != NamedTypeEntry::Kind::Class || !entry.class_decl ||
            !entry.complete) {
            continue;
        }
        std::vector<std::string> chain;
        std::string current = name;
        bool virtual_surface = false;
        for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
            const ClassDecl* cls = class_decl_by_name(current);
            if (!cls) break;
            chain.push_back(current);
            if (class_has_virtual_surface(*cls)) virtual_surface = true;
            if (!cls->has_base) break;
            current = cls->base_name;
        }
        if (virtual_surface && !chain.empty()) {
            virtual_roots.insert(chain.back());
        }
    }
    std::uint64_t next_id = 1;
    for (const std::string& name : named_order_) {
        const NamedTypeEntry& entry = named_types_.at(name);
        if (entry.kind != NamedTypeEntry::Kind::Class || !entry.class_decl ||
            !entry.complete) {
            continue;
        }
        std::string current = name;
        std::string root = name;
        for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
            const ClassDecl* cls = class_decl_by_name(current);
            if (!cls) break;
            root = current;
            if (!cls->has_base) break;
            current = cls->base_name;
        }
        if (virtual_roots.find(root) == virtual_roots.end()) continue;
        virtual_layout_classes_.insert(name);
        class_ids_[name] = next_id++;
    }
    return true;
}

bool Lowerer::class_has_virtual_layout(const std::string& name) const {
    return virtual_layout_classes_.find(name) != virtual_layout_classes_.end();
}

bool Lowerer::class_has_virtual_destructor(const std::string& name) const {
    std::string current = name;
    for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
        const ClassDecl* cls = class_decl_by_name(current);
        if (!cls) break;
        // The checker sets is_virtual on a destructor that overrides a virtual
        // base destructor or declares itself virtual. A class without its own
        // destructor inherits the property through the base chain, so walk it.
        if (cls->dtor && cls->dtor->is_virtual) return true;
        if (!cls->has_base) break;
        current = cls->base_name;
    }
    return false;
}

std::uint64_t Lowerer::class_id_of(const std::string& name) const {
    auto found = class_ids_.find(name);
    return found == class_ids_.end() ? 0 : found->second;
}

bool Lowerer::build_class_layouts() {
    class_layouts_.clear();
    for (const std::string& name : named_order_) {
        const NamedTypeEntry& entry = named_types_.at(name);
        if (entry.kind != NamedTypeEntry::Kind::Class || !entry.class_decl ||
            !entry.complete) {
            continue;
        }
        const ClassDecl& cls = *entry.class_decl;
        std::vector<Field> layout;
        const std::vector<Field>& source_fields =
            cls.all_fields.empty() ? cls.fields : cls.all_fields;
        // Materialized vtables: polymorphic-hierarchy classes carry a hidden
        // 8-byte vptr field at offset 0 (pointing at the vtable address point).
        // All declared fields (checker offsets + 8) stay naturally aligned
        // because every M0/M1 field alignment divides 8.
        const bool has_class_id = class_has_virtual_layout(cls.name);
        std::int64_t cursor = 0;
        if (has_class_id) {
            Field hidden;
            hidden.name = "$vptr$";
            hidden.type = vptr_value_type();
            hidden.offset = 0;
            hidden.owner_class = cls.name;
            hidden.location = cls.location;
            layout.push_back(hidden);
            cursor = 8;
        }
        std::size_t pad_index = 0;
        for (const Field& field : source_fields) {
            std::int64_t field_size = 0;
            std::int64_t field_align = 1;
            if (field.type && (field.type->kind == TypeKind::Reference ||
                               field.type->kind == TypeKind::Function)) {
                // Reference fields store an 8-byte address; function values
                // are 8-byte code addresses. sizeof/align are both 8 in the
                // existing D17 layout rules.
                field_size = 8;
                field_align = 8;
            } else {
                std::vector<std::string> stack;
                if (!compute_sizeof_type_impl(field.type, field.location,
                                              field_size, field_align,
                                              stack)) {
                    return false;
                }
            }
            const std::int64_t aligned =
                field_align <= 1
                    ? cursor
                    : ((cursor % field_align) == 0
                           ? cursor
                           : cursor + (field_align - (cursor % field_align)));
            const std::int64_t target_offset =
                field.offset + (has_class_id ? 8 : 0);
            if (aligned > target_offset) {
                return fail(field.location,
                            "class '" + cls.name + "' field '" + field.name +
                                "' offset " +
                                std::to_string(field.offset) +
                                " cannot be represented by the flattened D17 "
                                "class layout (next free offset " +
                                std::to_string(aligned) + ")");
            }
            const std::int64_t gap = target_offset - aligned;
            if (gap > 0) {
                // The checker's base subobject contribution includes empty-base
                // size and trailing padding. The D17 class record has no base
                // marker, so preserve those offsets with an explicit synthetic
                // padding field (a char array). '$' cannot occur in a source
                // identifier, so the name can never collide with a user field.
                Field pad;
                pad.name = "$layout_pad$" + std::to_string(pad_index++);
                pad.type = makeArray(makeScalar(TypeKind::Char), gap);
                pad.owner_class = cls.name;
                pad.location = field.location;
                layout.push_back(pad);
                cursor += gap;
            }
            layout.push_back(field);
            cursor = target_offset + field_size;
        }
        class_layouts_.emplace(name, std::move(layout));
    }
    return true;
}

bool Lowerer::build_struct_layouts() {
    struct_layouts_.clear();
    struct_source_to_layout_.clear();
    for (const std::string& name : named_order_) {
        const NamedTypeEntry& entry = named_types_.at(name);
        if (entry.kind != NamedTypeEntry::Kind::Struct ||
            !entry.struct_decl || !entry.complete) {
            continue;
        }
        const StructDecl& decl = *entry.struct_decl;
        std::vector<Field> layout;
        std::vector<std::int64_t> source_to_layout(decl.fields.size(), -1);
        std::vector<std::string> size_stack;
        std::int64_t cursor = 0;
        std::size_t pad_index = 0;
        for (std::size_t i = 0; i < decl.fields.size(); ++i) {
            const Field& field = decl.fields[i];
            std::int64_t field_size = 0;
            std::int64_t field_align = 1;
            if (field.type && (field.type->kind == TypeKind::Reference ||
                               field.type->kind == TypeKind::Function)) {
                field_size = 8;
                field_align = 8;
            } else if (!compute_sizeof_type_impl(field.type, field.location,
                                                 field_size, field_align,
                                                 size_stack)) {
                return false;
            }
            const std::int64_t aligned =
                field_align <= 1
                    ? cursor
                    : ((cursor % field_align) == 0
                           ? cursor
                           : cursor + (field_align - (cursor % field_align)));
            std::int64_t target_offset = field.offset;
            if (target_offset < aligned) {
                // A class-typed field whose D17 record is physically larger
                // than its checker-visible size (materialized vptr) has
                // already advanced the physical cursor past the checker
                // offset. Keep the natural physical position, exactly like a
                // base-less struct record.
                target_offset = aligned;
            }
            const std::int64_t gap = target_offset - aligned;
            if (gap > 0) {
                Field pad;
                pad.name = "$layout_pad$" + std::to_string(pad_index++);
                pad.type = makeArray(makeScalar(TypeKind::Char), gap);
                pad.owner_class = decl.name;
                pad.location = field.location;
                layout.push_back(pad);
                cursor = target_offset;
            } else {
                cursor = aligned;
            }
            source_to_layout[i] = static_cast<std::int64_t>(layout.size());
            layout.push_back(field);
            cursor += field_size;
        }
        struct_layouts_.emplace(name, std::move(layout));
        struct_source_to_layout_.emplace(name, std::move(source_to_layout));
    }
    return true;
}

Lowerer::TypeClass Lowerer::named_type_class(const std::string& name,
                                             bool through_pointer) {
    auto found = named_types_.find(name);
    if (found == named_types_.end()) return TypeClass::Unsupported;
    // Guard recursive classification through nominal pointer/array bases. A
    // self-referential nominal pointer (only a hand-built Program can supply
    // one; the checker resolves each base before installing the name) must not
    // recurse without bound.
    if (named_type_class_depth_ > 64) return TypeClass::Unsupported;
    struct DepthGuard {
        int& depth;
        explicit DepthGuard(int& value) : depth(value) { ++depth; }
        ~DepthGuard() { --depth; }
    } depth_guard(named_type_class_depth_);
    NamedTypeEntry& entry = found->second;
    // M4: a named type that was declared but never completed has no layout and
    // no value class. It is representable only as a pointer/reference target,
    // where the pointee layout is never needed. The result depends on the
    // `through_pointer` path and must not be cached in cached_class (the
    // fixed-point sweep caches by-value Unsupported for the same entry).
    // RC-DEC-01: a forward-declared class is opaque exactly like a
    // forward-declared struct/enum/type until the complete definition is
    // checked; the complete definition later in the Program supplies the real
    // record.
    if (!entry.complete) {
        if (entry.kind == NamedTypeEntry::Kind::Struct ||
            entry.kind == NamedTypeEntry::Kind::Enum ||
            entry.kind == NamedTypeEntry::Kind::Class ||
            entry.kind == NamedTypeEntry::Kind::Nominal) {
            return through_pointer ? TypeClass::Opaque
                                   : TypeClass::Unsupported;
        }
        return TypeClass::Unsupported;
    }
    if (entry.class_state == 2) return entry.cached_class;
    if (entry.class_state == 1) {
        // A complete named type that is still being classified can be used
        // provisionally. Pointer cycles are representable (a pointer never needs
        // the pointee's layout) and a by-value reference is safe unless it is
        // part of an actual by-value containment cycle; by_value_cycle_names()
        // seeds those cycles as unsupported before classification starts, so a
        // cycle member always takes the class_state == 2 path above. The final
        // fixed-point sweep in finalize_named_type_classes() removes any type
        // that later turns out to be unrepresentable.
        switch (entry.kind) {
        case NamedTypeEntry::Kind::Enum:
            return (entry.complete && entry.enum_decl) ? TypeClass::Enum
                                                       : TypeClass::Unsupported;
        case NamedTypeEntry::Kind::Struct:
            return (entry.complete && entry.struct_decl) ? TypeClass::Struct
                                                         : TypeClass::Unsupported;
        case NamedTypeEntry::Kind::Class:
            return (entry.complete && entry.class_decl) ? TypeClass::Struct
                                                        : TypeClass::Unsupported;
        case NamedTypeEntry::Kind::Nominal: {
            if (!entry.complete || !entry.type_decl ||
                !entry.type_decl->underlying) {
                return TypeClass::Unsupported;
            }
            // Follow the nominal base chain directly so an in-progress nominal
            // cannot re-enter named_type_class. A scalar/enum base chain gives
            // NominalScalar (which a pointer may target); a struct base is a
            // nominal composite, representable as a value but not as a pointer
            // target; pointer and fixed-array bases give the corresponding
            // nominal value classes.
            TypePtr base = entry.type_decl->underlying;
            int guard = 0;
            while (base && base->kind == TypeKind::Nominal) {
                if (++guard > 64) return TypeClass::Unsupported;
                auto it = named_types_.find(base->name);
                if (it == named_types_.end() || !it->second.type_decl ||
                    !it->second.type_decl->complete) {
                    return TypeClass::Unsupported;
                }
                base = it->second.type_decl->underlying;
            }
            if (!base) return TypeClass::Unsupported;
            if (is_supported_scalar_type(base)) return TypeClass::NominalScalar;
            if (base->kind == TypeKind::Enum &&
                named_type_class(base->name) == TypeClass::Enum) {
                return TypeClass::NominalScalar;
            }
            if (base->kind == TypeKind::Pointer &&
                classify_pointer_type(base) == TypeClass::Pointer) {
                // A nominal over a representable pointer (function or object
                // pointer) is an 8-byte pointer value.
                return TypeClass::NominalPointer;
            }
            if (base->kind == TypeKind::Array &&
                is_supported_array_type(base, through_pointer)) {
                return TypeClass::NominalArray;
            }
            if (base->kind == TypeKind::Struct) {
                auto it = named_types_.find(base->name);
                if (it == named_types_.end() || !it->second.complete ||
                    !it->second.struct_decl) {
                    return TypeClass::Unsupported;
                }
                return through_pointer ? TypeClass::Unsupported
                                       : TypeClass::NominalStruct;
            }
            return TypeClass::Unsupported;
        }
        }
        return TypeClass::Unsupported;
    }
    entry.class_state = 1;
    TypeClass result = TypeClass::Unsupported;
    switch (entry.kind) {
    case NamedTypeEntry::Kind::Enum:
        if (entry.complete && entry.enum_decl) result = TypeClass::Enum;
        break;
    case NamedTypeEntry::Kind::Class: {
        if (!entry.complete || !entry.class_decl) break;
        result = TypeClass::Struct;
        const std::vector<Field>* class_fields_ptr =
            &(entry.class_decl->all_fields.empty()
                  ? entry.class_decl->fields
                  : entry.class_decl->all_fields);
        auto layout = class_layouts_.find(entry.name);
        if (layout != class_layouts_.end()) class_fields_ptr = &layout->second;
        const TypePtr owner_type = makeClassType(entry.name);
        for (const Field& field : *class_fields_ptr) {
            const TypePtr storage =
                field_storage_type(owner_type, field.type);
            const TypeClass field_class = classify_type(storage);
            if (field_class != TypeClass::Scalar &&
                field_class != TypeClass::Enum &&
                field_class != TypeClass::NominalScalar &&
                field_class != TypeClass::Pointer &&
                field_class != TypeClass::Struct &&
                field_class != TypeClass::Array &&
                field_class != TypeClass::NominalArray &&
                field_class != TypeClass::Function &&
                field_class != TypeClass::NominalPointer) {
                result = TypeClass::Unsupported;
                break;
            }
        }
        break;
    }
    case NamedTypeEntry::Kind::Struct: {
        if (!entry.complete || !entry.struct_decl) break;
        result = TypeClass::Struct;
        for (const Field& field : entry.struct_decl->fields) {
            const TypeClass field_class = classify_type(field.type);
            if (field_class != TypeClass::Scalar &&
                field_class != TypeClass::Enum &&
                field_class != TypeClass::NominalScalar &&
                field_class != TypeClass::Pointer &&
                field_class != TypeClass::Struct &&
                field_class != TypeClass::Array &&
                field_class != TypeClass::NominalArray &&
                field_class != TypeClass::Function &&
                field_class != TypeClass::NominalPointer) {
                result = TypeClass::Unsupported;
                break;
            }
        }
        break;
    }
    case NamedTypeEntry::Kind::Nominal: {
        if (!entry.complete || !entry.type_decl || !entry.type_decl->underlying) {
            break;
        }
        const TypeClass base_class =
            classify_type(entry.type_decl->underlying, through_pointer);
        if (base_class == TypeClass::Scalar || base_class == TypeClass::Enum ||
            base_class == TypeClass::NominalScalar) {
            result = TypeClass::NominalScalar;
        } else if (base_class == TypeClass::Struct) {
            result = TypeClass::NominalStruct;
        } else if (base_class == TypeClass::NominalArray ||
                   base_class == TypeClass::Array) {
            result = TypeClass::NominalArray;
        } else if (base_class == TypeClass::NominalPointer ||
                   base_class == TypeClass::Pointer) {
            result = TypeClass::NominalPointer;
        }
        // Reference/function bases and nominal-composite bases (a nominal
        // whose base is itself a nominal struct) stay unsupported.
        break;
    }
    }
    entry.cached_class = result;
    entry.class_state = 2;
    return result;
}

bool Lowerer::is_supported_array_type(const TypePtr& type,
                                      bool through_pointer) {
    if (!type || type->kind != TypeKind::Array) return false;
    if (type->array_size < 0) return false;
    if (!type->element) return false;
    // M0 permits exactly one array dimension. Arrays of arrays are not
    // representable. Pointer elements are representable (an 8-byte value).
    // Arrays of function values are rejected (the checker rejects them too;
    // arrays of function pointers are pointer elements and are allowed).
    // A nominal over a fixed array is deliberately excluded here even though
    // nominal arrays now have a value ABI: an array of nominal arrays would be
    // a second array dimension, and the checker rejects it (E_SEMA_ARRAY_ELEMENT)
    // with the same M0 rule. Arrays of nominal composites (a nominal whose
    // base is a struct) are storage-only element values that fit the existing
    // aggregate field/element machinery.
    if (type->element->kind == TypeKind::Array) return false;
    if (type->element->kind == TypeKind::Function) return false;
    const TypeClass element_class =
        classify_type(type->element, through_pointer);
    return element_class == TypeClass::Scalar ||
           element_class == TypeClass::Enum ||
           element_class == TypeClass::NominalScalar ||
           element_class == TypeClass::Pointer ||
           element_class == TypeClass::Struct ||
           element_class == TypeClass::NominalStruct ||
           element_class == TypeClass::NominalPointer;
}

TypePtr Lowerer::backing_array_type(const TypePtr& type) const {
    if (!type) return nullptr;
    if (type->kind == TypeKind::Array) return type;
    if (type->kind != TypeKind::Nominal) return nullptr;
    auto found = named_types_.find(type->name);
    if (found == named_types_.end() || !found->second.complete ||
        !found->second.type_decl) {
        return nullptr;
    }
    TypePtr underlying = type->element ? type->element
                                       : found->second.type_decl->underlying;
    int guard = 0;
    while (underlying && underlying->kind == TypeKind::Nominal) {
        if (++guard > 64) return nullptr;
        auto next = named_types_.find(underlying->name);
        if (next == named_types_.end() || !next->second.complete ||
            !next->second.type_decl) {
            return nullptr;
        }
        underlying = next->second.type_decl->underlying;
    }
    if (underlying && underlying->kind == TypeKind::Array) return underlying;
    return nullptr;
}

Lowerer::TypeClass Lowerer::classify_pointer_type(const TypePtr& type) {
    if (!type || type->kind != TypeKind::Pointer || !type->element) {
        return TypeClass::Unsupported;
    }
    const TypePtr& element = type->element;
    switch (element->kind) {
    case TypeKind::Void:
        // const void is not a valid pointee (the checker rejects it as well).
        return element->is_const ? TypeClass::Unsupported : TypeClass::Pointer;
    case TypeKind::Bool:
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
    case TypeKind::Float:
    case TypeKind::Double:
        return is_supported_scalar_type(element) ? TypeClass::Pointer
                                                 : TypeClass::Unsupported;
    case TypeKind::Enum: {
        // A never-completed enum is an opaque pointer target (M4).
        const TypeClass named = named_type_class(element->name, true);
        return (named == TypeClass::Enum || named == TypeClass::Opaque)
                   ? TypeClass::Pointer
                   : TypeClass::Unsupported;
    }
    case TypeKind::Struct: {
        // A never-completed struct is an opaque pointer target (M4).
        const TypeClass named = named_type_class(element->name, true);
        return (named == TypeClass::Struct || named == TypeClass::Opaque)
                   ? TypeClass::Pointer
                   : TypeClass::Unsupported;
    }
    case TypeKind::Class: {
        // A complete class pointer is an ordinary object pointer; a
        // forward-declared (never-completed) class is an opaque pointer target
        // exactly like a forward-declared struct.
        const TypeClass named = named_type_class(element->name, true);
        return (named == TypeClass::Struct || named == TypeClass::Opaque)
                   ? TypeClass::Pointer
                   : TypeClass::Unsupported;
    }
    case TypeKind::Nominal: {
        const TypeClass named = named_type_class(element->name, true);
        return (named == TypeClass::NominalScalar ||
                named == TypeClass::NominalPointer ||
                named == TypeClass::NominalArray ||
                named == TypeClass::Opaque)
                   ? TypeClass::Pointer
                   : TypeClass::Unsupported;
    }
    case TypeKind::Function:
        // Pointer to function: an 8-byte function pointer.
        return TypeClass::Pointer;
    case TypeKind::Pointer:
        return classify_pointer_type(element) == TypeClass::Pointer
                   ? TypeClass::Pointer
                   : TypeClass::Unsupported;
    case TypeKind::Array:
        return is_supported_array_type(element, true) ? TypeClass::Pointer
                                                      : TypeClass::Unsupported;
    default:
        // Reference types and unrepresentable named/auto/null types are never
        // pointer targets.
        return TypeClass::Unsupported;
    }
}

Lowerer::TypeClass Lowerer::classify_type(const TypePtr& type,
                                          bool through_pointer) {
    if (!type) return TypeClass::Unsupported;
    if (is_supported_scalar_type(type)) return TypeClass::Scalar;
    switch (type->kind) {
    case TypeKind::Array:
        return is_supported_array_type(type, through_pointer)
                   ? TypeClass::Array
                   : TypeClass::Unsupported;
    case TypeKind::Enum:
        return named_type_class(type->name, through_pointer) ==
                       TypeClass::Enum
                   ? TypeClass::Enum
                   : TypeClass::Unsupported;
    case TypeKind::Struct:
        return named_type_class(type->name, through_pointer) ==
                       TypeClass::Struct
                   ? TypeClass::Struct
                   : TypeClass::Unsupported;
    case TypeKind::Class:
        return named_type_class(type->name, through_pointer) ==
                       TypeClass::Struct
                   ? TypeClass::Struct
                   : TypeClass::Unsupported;
    case TypeKind::Nominal: {
        const TypeClass named =
            named_type_class(type->name, through_pointer);
        if (named == TypeClass::NominalScalar ||
            named == TypeClass::NominalStruct ||
            named == TypeClass::NominalPointer ||
            named == TypeClass::NominalArray) {
            return named;
        }
        return TypeClass::Unsupported;
    }
    case TypeKind::Pointer:
        return classify_pointer_type(type);
    case TypeKind::Function:
        return TypeClass::Function;
    default:
        return TypeClass::Unsupported;
    }
}

void Lowerer::collect_by_value_named_edges(
    const TypePtr& type, std::unordered_set<std::string>& out) const {
    if (!type) return;
    switch (type->kind) {
    case TypeKind::Struct:
    case TypeKind::Class:
    case TypeKind::Nominal: {
        auto found = named_types_.find(type->name);
        if (found != named_types_.end() && found->second.complete) {
            out.insert(type->name);
        }
        break;
    }
    case TypeKind::Array:
        collect_by_value_named_edges(type->element, out);
        break;
    default:
        // Pointers never contain their pointee by value; references, function
        // types and scalars contribute no containment edge.
        break;
    }
}

std::unordered_set<std::string> Lowerer::by_value_cycle_names() const {
    std::unordered_map<std::string, std::unordered_set<std::string>> edges;
    for (const std::string& name : named_order_) {
        const NamedTypeEntry& entry = named_types_.at(name);
        std::unordered_set<std::string> out;
        if (entry.kind == NamedTypeEntry::Kind::Struct && entry.struct_decl) {
            for (const Field& field : entry.struct_decl->fields) {
                collect_by_value_named_edges(field.type, out);
            }
        } else if (entry.kind == NamedTypeEntry::Kind::Class && entry.class_decl) {
            auto layout = class_layouts_.find(entry.name);
            if (layout != class_layouts_.end()) {
                for (const Field& field : layout->second) {
                    collect_by_value_named_edges(field.type, out);
                }
            }
        } else if (entry.kind == NamedTypeEntry::Kind::Nominal &&
                   entry.type_decl && entry.type_decl->underlying) {
            collect_by_value_named_edges(entry.type_decl->underlying, out);
        }
        edges.emplace(name, std::move(out));
    }

    std::unordered_set<std::string> cycles;
    std::unordered_map<std::string, int> color;
    std::vector<std::string> stack;
    std::function<void(const std::string&)> visit =
        [&](const std::string& node) {
            color[node] = 1;
            stack.push_back(node);
            auto found = edges.find(node);
            if (found != edges.end()) {
                for (const std::string& next : found->second) {
                    if (edges.find(next) == edges.end()) continue;
                    const int state = color[next];
                    if (state == 0) {
                        visit(next);
                    } else if (state == 1) {
                        auto start = std::find(stack.begin(), stack.end(), next);
                        for (auto it = start; it != stack.end(); ++it) {
                            cycles.insert(*it);
                        }
                    }
                }
            }
            stack.pop_back();
            color[node] = 2;
        };
    for (const std::string& name : named_order_) {
        if (color[name] == 0) visit(name);
    }
    return cycles;
}

bool Lowerer::finalize_named_type_classes() {
    // Greatest-fixed-point sweep: classification may provisionally accept a
    // pointer to a named type that is still being classified, and a by-value
    // reference to an in-progress type that is not part of a containment cycle.
    // Named types on a by-value containment cycle are seeded as unsupported;
    // any named type that ends up unrepresentable then invalidates pointer
    // targets that were provisionally accepted. Support is monotone (a type is
    // only ever removed), so this converges.
    std::unordered_set<std::string> unsupported = by_value_cycle_names();
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& kv : named_types_) {
            NamedTypeEntry& entry = kv.second;
            if (unsupported.count(entry.name) != 0) {
                entry.class_state = 2;
                entry.cached_class = TypeClass::Unsupported;
            } else {
                entry.class_state = 0;
                entry.cached_class = TypeClass::Unsupported;
            }
        }
        for (const std::string& name : named_order_) {
            if (unsupported.count(name) != 0) continue;
            if (named_type_class(name) == TypeClass::Unsupported) {
                unsupported.insert(name);
                changed = true;
            }
        }
    }
    return true;
}

bool Lowerer::prepare_named_type_strings() {
    for (const std::string& name : named_order_) {
        if (named_type_class(name) == TypeClass::Unsupported) continue;
        const NamedTypeEntry& entry = named_types_.at(name);
        string_id(entry.name);
        if (entry.kind == NamedTypeEntry::Kind::Struct && entry.struct_decl) {
            auto layout = struct_layouts_.find(entry.name);
            const std::vector<Field>& fields =
                layout != struct_layouts_.end() ? layout->second
                                                : entry.struct_decl->fields;
            for (const Field& field : fields) {
                string_id(field.name);
            }
        } else if (entry.kind == NamedTypeEntry::Kind::Class &&
                   entry.class_decl) {
            auto layout = class_layouts_.find(entry.name);
            if (layout != class_layouts_.end()) {
                for (const Field& field : layout->second) {
                    string_id(field.name);
                }
            }
        } else if (entry.kind == NamedTypeEntry::Kind::Enum && entry.enum_decl) {
            for (const EnumMember& member : entry.enum_decl->members) {
                string_id(member.name);
            }
        }
        if (failed_) return false;
    }
    return true;
}

bool Lowerer::intern_all_named_types() {
    for (const std::string& name : named_order_) {
        if (named_type_class(name) == TypeClass::Unsupported) continue;
        if (intern_named_type(name) == 0) return false;
    }
    return true;
}

std::uint64_t Lowerer::intern_named_type(const std::string& name, bool is_const) {
    auto found = named_types_.find(name);
    if (found == named_types_.end()) return 0;
    NamedTypeEntry& entry = found->second;
    std::uint64_t& type_id = is_const ? entry.const_type_id : entry.type_id;
    bool& in_progress =
        is_const ? entry.const_intern_in_progress : entry.intern_in_progress;
    if (type_id != 0) return type_id;
    const TypeClass type_class = named_type_class(name);
    if (type_class == TypeClass::Unsupported) {
        // M4 canonical opaque record: a named type that was forward-declared
        // but never completed (struct/class/enum/type) is interned as a
        // TypeKind::Nominal record with base_type_id = 0 and the declared name
        // in name_ref (+ kTypeFlagConst for a const-qualified use). It has no
        // layout and no value ABI; D17/D37 consumers resolve it to a non-value
        // "opaque" marker and may only use it as a pointer or reference target
        // (the pointer/reference itself stays an 8-byte handle). The declared
        // kind (struct/class/enum/type) is intentionally not preserved: only
        // the name identity matters and all four are equally opaque until
        // completion. `type T;` has no underlying type, so this is also the
        // only representation that can be shared by all four.
        if (named_type_class(name, true) != TypeClass::Opaque) return 0;
        rcif::TypeRecord record;
        record.kind = rcif::TypeKind::Nominal;
        record.name_ref = string_id(entry.name);
        record.base_type_id = 0;
        record.flags = is_const ? rcif::kTypeFlagConst : 0;
        if (failed_) return 0;
        const std::string key =
            "O:" + entry.name + (is_const ? ":c" : "");
        const std::uint64_t id = add_type(key, std::move(record));
        type_id = id;
        return id;
    }

    auto record_kind_for_class = [&entry](TypeClass cls) {
        switch (cls) {
        case TypeClass::Enum: return rcif::TypeKind::Enum;
        case TypeClass::Struct:
            return entry.kind == NamedTypeEntry::Kind::Class
                       ? rcif::TypeKind::Class
                       : rcif::TypeKind::Struct;
        default: return rcif::TypeKind::Nominal;
        }
    };

    if (in_progress) {
        // A recursive reference through a pointer reached this named type while
        // its record was still being built. Insert a placeholder record now so
        // the pointer has a stable local type id to refer to; the outer call
        // fills the record in place when its fields/base are complete. This is
        // only possible for complete struct pointers (by-value cycles are
        // rejected by classification), and the local TYPES format allows
        // forward references. The const variant has its own marker and its
        // own placeholder (carrying kTypeFlagConst), so `struct Node { const
        // Node* next; }` can resolve the self-reference without aliasing the
        // non-const Node record.
        rcif::TypeRecord placeholder;
        placeholder.kind = record_kind_for_class(type_class);
        placeholder.name_ref = string_id(entry.name);
        placeholder.flags = is_const ? rcif::kTypeFlagConst : 0;
        const std::string placeholder_key =
            "N:" + std::to_string(static_cast<int>(placeholder.kind)) + ":" +
            entry.name + (is_const ? ":c" : "");
        const std::uint64_t id = add_type(placeholder_key, std::move(placeholder));
        type_id = id;
        return id;
    }
    in_progress = true;

    rcif::TypeRecord record;
    const std::uint16_t named_flags = is_const ? rcif::kTypeFlagConst : 0;
    TypePtr underlying;
    switch (type_class) {
    case TypeClass::Enum: {
        record.kind = rcif::TypeKind::Enum;
        record.name_ref = string_id(entry.name);
        // The enum representation is the signed int base type.
        record.base_type_id = intern_scalar_type(makeScalar(TypeKind::Int));
        record.flags = named_flags;
        if (entry.enum_decl) {
            for (const EnumMember& member : entry.enum_decl->members) {
                rcif::TypeItem item;
                item.role = rcif::TypeItemRole::EnumValue;
                item.name_ref = string_id(member.name);
                item.value_bits = static_cast<std::uint64_t>(member.value);
                record.items.push_back(item);
            }
        }
        break;
    }
    case TypeClass::Struct: {
        const bool is_class = entry.kind == NamedTypeEntry::Kind::Class;
        record.kind = is_class ? rcif::TypeKind::Class : rcif::TypeKind::Struct;
        record.name_ref = string_id(entry.name);
        record.base_type_id = 0;
        record.flags = named_flags;
        if (is_class && entry.class_decl) {
            auto layout = class_layouts_.find(entry.name);
            if (layout == class_layouts_.end()) {
                return 0;
            }
            const TypePtr owner_type = makeClassType(entry.name);
            for (const Field& field : layout->second) {
                rcif::TypeItem item;
                item.role = rcif::TypeItemRole::Field;
                item.name_ref = string_id(field.name);
                const TypePtr storage =
                    field_storage_type(owner_type, field.type);
                item.type_id = value_type_id(storage);
                if (failed_) return 0;
                record.items.push_back(item);
            }
        } else if (!is_class && entry.struct_decl) {
            const TypePtr owner_type = makeStructType(entry.name);
            auto layout = struct_layouts_.find(entry.name);
            const std::vector<Field>& struct_fields =
                layout != struct_layouts_.end()
                    ? layout->second
                    : entry.struct_decl->fields;
            for (const Field& field : struct_fields) {
                rcif::TypeItem item;
                item.role = rcif::TypeItemRole::Field;
                item.name_ref = string_id(field.name);
                // M1D-B2b: class-array fields use their non-const class
                // storage record here exactly like class fields; declared
                // element constness is enforced by the checker, not by the
                // D17 field type.
                item.type_id = value_type_id(
                    field_storage_type(owner_type, field.type));
                if (failed_) return 0;
                record.items.push_back(item);
            }
        }
        break;
    }
    case TypeClass::NominalScalar:
    case TypeClass::NominalStruct:
    case TypeClass::NominalPointer:
    case TypeClass::NominalArray: {
        record.kind = rcif::TypeKind::Nominal;
        record.name_ref = string_id(entry.name);
        record.flags = named_flags;
        if (!entry.type_decl || !entry.type_decl->underlying) return 0;
        record.base_type_id = value_type_id(entry.type_decl->underlying);
        if (failed_) return 0;
        break;
    }
    default:
        return 0;
    }
    if (failed_) {
        in_progress = false;
        return 0;
    }

    // The non-const key stays "N:<kind>:<name>" so existing programs keep
    // identical TYPES ids; the const variant uses a ":c" suffix.
    std::string key = "N:" + std::to_string(static_cast<int>(record.kind)) + ":" +
                      entry.name + (is_const ? ":c" : "");
    if (type_id != 0) {
        // A recursive pointer reference inserted a placeholder. Fill that
        // record in place; its type id (and any forward references to it) stay
        // valid. No second record is added for this named type.
        if (type_id > types_.size()) {
            in_progress = false;
            diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                               "internal lowering error: invalid placeholder type id");
            failed_ = true;
            return 0;
        }
        record.type_id = type_id;
        types_.types[type_id - 1] = std::move(record);
        in_progress = false;
        return type_id;
    }
    const std::uint64_t id = add_type(key, std::move(record));
    type_id = id;
    in_progress = false;
    return id;
}

std::uint64_t Lowerer::intern_array_type(const TypePtr& type) {
    if (!is_supported_array_type(type)) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           "internal lowering error: type " + describe_type(type) +
                               " is not a supported fixed array type");
        failed_ = true;
        return 0;
    }
    const std::uint64_t element_type_id = value_type_id(type->element);
    if (failed_) return 0;
    const std::string key =
        "A:" + std::to_string(type->array_size) + ":" +
        std::to_string(element_type_id) + (type->is_const ? ":c" : ":n");
    auto found = type_ids_.find(key);
    if (found != type_ids_.end()) return found->second;

    rcif::TypeRecord record;
    record.kind = rcif::TypeKind::Array;
    record.base_type_id = element_type_id;
    record.array_bounds.push_back(static_cast<std::uint64_t>(type->array_size));
    if (type->is_const) record.flags |= rcif::kTypeFlagConst;
    return add_type(key, std::move(record));
}

std::uint64_t Lowerer::value_type_id(const TypePtr& type) {
    if (!type) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           "internal lowering error: missing value type");
        failed_ = true;
        return 0;
    }
    if (is_supported_scalar_type(type)) return intern_scalar_type(type);
    if (type->kind == TypeKind::Void) return intern_void_type();
    if (type->kind == TypeKind::Function) {
        // Function values are 8-byte code addresses, but their TypeTable
        // record is a complete Function record (Return item followed by
        // Parameter items) shared with function signatures. Intern the
        // return/parameter types first.
        if (!type->element) {
            diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                               "internal lowering error: function type has no "
                               "return type");
            failed_ = true;
            return 0;
        }
        const std::uint64_t return_type_id = value_type_id(type->element);
        if (failed_) return 0;
        std::vector<std::uint64_t> param_type_ids;
        param_type_ids.reserve(type->params.size());
        for (const TypePtr& param : type->params) {
            const std::uint64_t param_type_id = value_type_id(param);
            if (failed_) return 0;
            param_type_ids.push_back(param_type_id);
        }
        return intern_function_type(return_type_id, param_type_ids);
    }
    if (type->kind == TypeKind::Reference) {
        // Only function signatures (and any future reference metadata) need a
        // Reference record. A local reference binds through a Pointer(target)
        // slot and never interns its Reference type for the slot; this branch
        // makes the signature return/parameter resolution in build_tables work.
        const std::uint64_t id = intern_reference_type(type);
        if (id != 0) return id;
        // intern_reference_type already reported the reason.
        failed_ = true;
        return 0;
    }
    if (type->kind == TypeKind::Pointer) {
        if (classify_pointer_type(type) == TypeClass::Pointer) {
            const std::uint64_t id = intern_pointer_type(type);
            if (id != 0) return id;
        }
    }
    if (type->kind == TypeKind::Array) {
        if (is_supported_array_type(type)) return intern_array_type(type);
    }
    if (type->kind == TypeKind::Enum || type->kind == TypeKind::Struct ||
        type->kind == TypeKind::Class || type->kind == TypeKind::Nominal) {
        const TypeClass cls = classify_type(type);
        if (cls != TypeClass::Unsupported) {
            // Named pointee const: const Struct/Enum/Nominal uses a distinct
            // record carrying kTypeFlagConst (see intern_named_type).
            const std::uint64_t id =
                intern_named_type(type->name, type->is_const);
            if (id != 0) return id;
        } else if (named_type_class(type->name, true) == TypeClass::Opaque) {
            // M4: a never-completed named type reached as a pointer/reference
            // target (value_type_id is never called for a by-value use, which
            // classifies as Unsupported). Intern the canonical opaque record.
            const std::uint64_t id =
                intern_named_type(type->name, type->is_const);
            if (id != 0) return id;
        }
    }
    diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                       "internal lowering error: type " + describe_type(type) +
                           " cannot be represented in TYPES");
    failed_ = true;
    return 0;
}

TypePtr Lowerer::storage_scalar_type(const TypePtr& type) {
    TypePtr current = type;
    int guard = 0;
    while (current && current->kind == TypeKind::Nominal) {
        if (++guard > 64) return nullptr;
        auto found = named_types_.find(current->name);
        if (found == named_types_.end() || !found->second.type_decl ||
            !found->second.type_decl->complete) {
            return nullptr;
        }
        current = found->second.type_decl->underlying;
    }
    if (current && current->kind == TypeKind::Enum) {
        return makeScalar(TypeKind::Int);
    }
    if (is_supported_scalar_type(current)) return current;
    return nullptr;
}

TypePtr Lowerer::nominal_underlying_type(const TypePtr& type) const {
    TypePtr current = type;
    int guard = 0;
    while (current && current->kind == TypeKind::Nominal) {
        if (++guard > 64) return nullptr;
        auto found = named_types_.find(current->name);
        if (found == named_types_.end() || !found->second.type_decl ||
            !found->second.type_decl->complete) {
            return nullptr;
        }
        current = found->second.type_decl->underlying;
    }
    return current;
}

const StructDecl* Lowerer::direct_struct_decl(const TypePtr& type) const {
    if (!type || type->kind != TypeKind::Struct) return nullptr;
    auto found = named_types_.find(type->name);
    if (found == named_types_.end() || !found->second.struct_decl ||
        !found->second.complete) {
        return nullptr;
    }
    return found->second.struct_decl.get();
}

const StructDecl* Lowerer::struct_decl_for_type(const TypePtr& type) const {
    TypePtr underlying = nominal_underlying_type(type);
    return direct_struct_decl(underlying);
}

std::uint64_t Lowerer::struct_source_to_layout_index(
    const TypePtr& type, std::uint64_t source_index) const {
    const StructDecl* decl = struct_decl_for_type(type);
    if (!decl) return source_index;
    auto found = struct_source_to_layout_.find(decl->name);
    if (found == struct_source_to_layout_.end() ||
        source_index >= found->second.size() ||
        found->second[source_index] < 0) {
        return source_index;
    }
    return static_cast<std::uint64_t>(found->second[source_index]);
}

const ClassDecl* Lowerer::direct_class_decl(const TypePtr& type) const {
    if (!type || type->kind != TypeKind::Class) return nullptr;
    auto found = named_types_.find(type->name);
    if (found == named_types_.end() ||
        found->second.kind != NamedTypeEntry::Kind::Class ||
        !found->second.class_decl || !found->second.complete) {
        return nullptr;
    }
    return found->second.class_decl.get();
}

const ClassDecl* Lowerer::class_decl_by_name(const std::string& name) const {
    auto found = named_types_.find(name);
    if (found == named_types_.end() ||
        found->second.kind != NamedTypeEntry::Kind::Class ||
        !found->second.class_decl || !found->second.complete) {
        return nullptr;
    }
    return found->second.class_decl.get();
}

const std::vector<Field>* Lowerer::fields_for_type(const TypePtr& type) const {
    TypePtr current = type;
    int guard = 0;
    while (current && current->kind == TypeKind::Nominal) {
        if (++guard > 64) return nullptr;
        auto found = named_types_.find(current->name);
        if (found == named_types_.end() || !found->second.type_decl) {
            return nullptr;
        }
        current = found->second.type_decl->underlying;
    }
    if (!current) return nullptr;
    if (current->kind == TypeKind::Struct) {
        const StructDecl* decl = direct_struct_decl(current);
        if (!decl) return nullptr;
        auto layout = struct_layouts_.find(decl->name);
        if (layout != struct_layouts_.end()) return &layout->second;
        return &decl->fields;
    }
    if (current->kind == TypeKind::Class) {
        const ClassDecl* decl = direct_class_decl(current);
        if (!decl) return nullptr;
        // M1D-A: the D17 class aggregate is the flattened base-first layout
        // (with synthetic layout padding fields when needed).
        auto layout = class_layouts_.find(decl->name);
        if (layout != class_layouts_.end()) return &layout->second;
        return decl->all_fields.empty() ? &decl->fields : &decl->all_fields;
    }
    return nullptr;
}

TypePtr Lowerer::field_storage_type(const TypePtr& owner_type,
                                    const TypePtr& field_type) const {
    if (!field_type) return field_type;
    if (field_type->kind == TypeKind::Reference) {
        TypePtr owner = nominal_underlying_type(owner_type);
        if (!owner || owner->kind != TypeKind::Class) return field_type;
        const TypePtr& target = field_type->element;
        if (!target) return field_type;
        // A class reference field is an 8-byte pointer to the referred object.
        // Keeping the field's D17 type as Pointer(target) (rather than
        // Reference) lets the existing aggregate field/LOAD/STORE paths carry
        // the address without adding a reference-specific storage operation.
        return makePointer(target);
    }
    // M1D-B2b class-array fields store the non-const class record for every
    // element, exactly like class-array locals/globals. Constructors and
    // destructors always receive C*, and the checker enforces declared
    // constness on every element/field use. The D17 array record then carries
    // the physical nested class record (virtual hidden vptr and padding
    // included) as its element type and stride.
    if (is_class_object_array_type(field_type)) {
        return class_object_array_storage_type(field_type);
    }
    return field_type;
}

bool Lowerer::find_struct_field(const TypePtr& struct_type,
                                const std::string& name, std::uint64_t& index,
                                TypePtr& field_type,
                                bool* is_reference_field) const {
    if (is_reference_field) *is_reference_field = false;
    const std::vector<Field>* fields = fields_for_type(struct_type);
    if (!fields) return false;
    for (std::size_t i = 0; i < fields->size(); ++i) {
        if ((*fields)[i].name == name) {
            index = static_cast<std::uint64_t>(i);
            const Field& field = (*fields)[i];
            field_type = field.type;
            if (field.type && field.type->kind == TypeKind::Reference) {
                TypePtr owner = nominal_underlying_type(struct_type);
                if (owner && owner->kind == TypeKind::Class) {
                    field_type = field_storage_type(struct_type, field.type);
                    if (is_reference_field) *is_reference_field = true;
                }
            }
            return true;
        }
    }
    return false;
}

bool Lowerer::class_derives_from(const std::string& derived,
                                 const std::string& base) const {
    if (derived == base) return true;
    std::string current = derived;
    for (int guard = 0; guard < 64; ++guard) {
        const ClassDecl* decl = class_decl_by_name(current);
        if (!decl || !decl->has_base) return false;
        current = decl->base_name;
        if (current == base) return true;
    }
    return false;
}

bool Lowerer::struct_derives_from(const std::string& derived,
                                  const std::string& base) const {
    if (derived == base) return true;
    std::string current = derived;
    for (int guard = 0; guard < 64; ++guard) {
        const StructDecl* decl = struct_decl_by_name(current);
        if (!decl || !decl->has_base) return false;
        current = decl->base_name;
        if (current == base) return true;
    }
    return false;
}

bool Lowerer::emit_root_address(const AddressRoot& root) {
    const std::uint64_t type_id = value_type_id(root.type);
    if (failed_) return false;
    const std::uint64_t pointer_type_id = intern_pointer_type(type_id);
    if (failed_) return false;
    if (root.is_global) {
        emit(rcif::Opcode::AddrGlobal, pointer_type_id,
             {rcif::Operand::symbol_id(root.symbol_id)});
    } else {
        emit(rcif::Opcode::AddrLocal, pointer_type_id,
             {rcif::Operand::immediate(root.slot)});
    }
    return !failed_;
}

bool Lowerer::emit_path_address(const AddressRoot& root,
                                const std::vector<AddressStep>& path) {
    if (!emit_root_address(root)) return false;
    TypePtr current = root.type;
    for (const AddressStep& step : path) {
        if (!current) {
            return fail(SourceLocation{},
                        "internal lowering error: missing address path base type");
        }
        if (step.kind == AddressStep::Kind::Element) {
            // A nominal-array root/field is addressed through its ultimate
            // underlying fixed array.
            const TypePtr array_type = backing_array_type(current);
            if (!array_type) {
                return fail(SourceLocation{},
                            "internal lowering error: element step on a non-array "
                            "address path");
            }
            if (!is_supported_array_type(array_type) ||
                array_type->array_size < 0 ||
                step.index >=
                    static_cast<std::uint64_t>(array_type->array_size)) {
                return fail(SourceLocation{},
                            "internal lowering error: invalid array element path");
            }
            const TypePtr element_type = array_type->element;
            const std::uint64_t element_type_id = value_type_id(element_type);
            if (failed_) return false;
            const std::uint64_t pointer_type_id =
                intern_pointer_type(element_type_id);
            if (failed_) return false;
            const TypePtr index_type = makeScalar(TypeKind::Int);
            const std::uint64_t index_type_id = intern_scalar_type(index_type);
            const std::uint64_t index_constant = intern_i64_constant(
                index_type, static_cast<std::int64_t>(step.index));
            if (failed_) return false;
            // [base_address, index]; ADDR_ELEM pops index then base.
            emit(rcif::Opcode::Const, index_type_id,
                 {rcif::Operand::const_id(index_constant)});
            emit(rcif::Opcode::AddrElem, pointer_type_id);
            current = element_type;
            continue;
        }
        const std::vector<Field>* fields = fields_for_type(current);
        if (!fields || step.index >= fields->size()) {
            return fail(SourceLocation{},
                        "internal lowering error: invalid struct field path");
        }
        const TypePtr field_type = field_storage_type(
            current, (*fields)[static_cast<std::size_t>(step.index)].type);
        const std::uint64_t field_type_id = value_type_id(field_type);
        if (failed_) return false;
        const std::uint64_t pointer_type_id = intern_pointer_type(field_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::AddrField, pointer_type_id,
             {rcif::Operand::immediate(step.index)});
        current = field_type;
    }
    return !failed_;
}

bool Lowerer::emit_zero_aggregate(const AddressRoot& root, const TypePtr& type,
                                  const std::vector<AddressStep>& path,
                                  const SourceLocation& location) {
    if (is_array_value_type(type)) {
        const TypePtr array_type = backing_array_type(type);
        if (!array_type || !is_supported_array_type(array_type) ||
            array_type->array_size < 0) {
            return fail(location,
                        "zero initialization of type " + describe_type(type) +
                            " is not supported by the M0 RCIF lowering subset");
        }
        for (std::uint64_t i = 0;
             i < static_cast<std::uint64_t>(array_type->array_size); ++i) {
            std::vector<AddressStep> element_path = path;
            AddressStep step;
            step.kind = AddressStep::Kind::Element;
            step.index = i;
            element_path.push_back(step);
            if (!emit_zero_aggregate(root, array_type->element, element_path,
                                      location)) {
                return false;
            }
        }
        return true;
    }
    if (is_scalar_value_type(type)) {
        if (!emit_zero_constant(type, location)) return false;
        if (!emit_path_address(root, path)) return false;
        emit(rcif::Opcode::Store, 0);
        return !failed_;
    }
    const std::vector<Field>* fields = fields_for_type(type);
    if (!fields) {
        return fail(location,
                    "zero initialization of type " + describe_type(type) +
                        " is not supported by the M0 RCIF lowering subset");
    }
    for (std::size_t i = 0; i < fields->size(); ++i) {
        const TypePtr field_type = field_storage_type(type, (*fields)[i].type);
        std::vector<AddressStep> field_path = path;
        AddressStep step;
        step.kind = AddressStep::Kind::Field;
        step.index = static_cast<std::uint64_t>(i);
        field_path.push_back(step);
        const TypeClass field_class = classify_type(field_type);
        if (field_class == TypeClass::Struct ||
            field_class == TypeClass::NominalStruct ||
            field_class == TypeClass::Array ||
            field_class == TypeClass::NominalArray) {
            if (!emit_zero_aggregate(root, field_type, field_path, location)) {
                return false;
            }
            continue;
        }
        if (!is_scalar_value_type(field_type) ||
            !emit_zero_constant(field_type, location)) {
            return false;
        }
        if (!emit_path_address(root, field_path)) return false;
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
    }
    return true;
}

bool Lowerer::emit_class_array_field_initializer(
    const AddressRoot& root, const Field& field, const TypePtr& field_type,
    const ExprPtr& value, const std::vector<AddressStep>& path,
    const SourceLocation& location) {
    if (!field_type || !is_class_object_array_type(field_type)) {
        return fail(location,
                    "internal lowering error: class array field '" +
                        field.name + "' has no class array type");
    }
    if (field_type->array_size <= 0) {
        return fail(location,
                    "class array field '" + field.name +
                        "' has no fixed positive element count");
    }
    const TypePtr storage_type = class_object_array_storage_type(field_type);
    if (!emit_zero_aggregate(root, storage_type, path, location)) {
        return false;
    }
    auto emit_array_pointer =
        [&](const TypePtr& target,
            const SourceLocation& field_location) -> bool {
        if (!emit_path_address(root, path)) return false;
        if (!same_value_type(makePointer(storage_type), target)) {
            const std::uint64_t target_id = value_type_id(target);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, target_id);
            if (failed_) return false;
        }
        return !failed_;
    };
    const bool zero_value =
        !value || (value->kind == ExprKind::NullLiteral && value->null_value);
    if (zero_value) {
        return emit_default_construct_aggregate(storage_type,
                                                emit_array_pointer,
                                                location);
    }
    if (value->kind != ExprKind::InitList) {
        return fail(value->location,
                    "class array field '" + field.name +
                        "' must be initialized with an initializer list or "
                        "null");
    }
    const TypePtr element_type = storage_type->element;
    if (!element_type || element_type->kind != TypeKind::Class) {
        return fail(location,
                    "class array field '" + field.name +
                        "' has no class element type");
    }
    const TypePtr element_pointer_type = makePointer(element_type);
    if (failed_) return false;
    const std::uint64_t count =
        static_cast<std::uint64_t>(field_type->array_size);
    std::vector<bool> supplied(static_cast<std::size_t>(count), false);
    std::vector<std::size_t> arg_targets(value->args.size(), 0);
    for (std::size_t i = 0; i < value->args.size(); ++i) {
        const int64_t target = initializer_target_index(value, i);
        if (target < 0 || target >= field_type->array_size) {
            return fail(value->args[i] ? value->args[i]->location
                                       : location,
                        "initializer target is out of range for class array "
                        "field '" + field.name + "'");
        }
        arg_targets[i] = static_cast<std::size_t>(target);
        supplied[arg_targets[i]] = true;
    }
    // Supplied elements evaluate in source order; omitted elements are
    // default-constructed in index order. Positional lists keep index order.
    std::vector<std::pair<std::size_t, ExprPtr>> element_order;
    element_order.reserve(static_cast<std::size_t>(count));
    for (std::size_t i = 0; i < value->args.size(); ++i) {
        element_order.emplace_back(arg_targets[i], value->args[i]);
    }
    for (std::size_t i = 0; i < static_cast<std::size_t>(count); ++i) {
        if (!supplied[i]) element_order.emplace_back(i, nullptr);
    }
    for (const auto& order_item : element_order) {
        const std::size_t i = order_item.first;
        const ExprPtr& arg = order_item.second;
        AddressStep step;
        step.kind = AddressStep::Kind::Element;
        step.index = i;
        std::vector<AddressStep> element_path = path;
        element_path.push_back(step);
        if (!arg ||
            (arg->kind == ExprKind::NullLiteral && arg->null_value)) {
            auto emit_element_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& element_location) -> bool {
                if (!emit_path_address(root, element_path)) return false;
                if (!same_value_type(element_pointer_type, target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (!emit_default_construct_aggregate(element_type,
                                                  emit_element_pointer,
                                                  location)) {
                return false;
            }
            continue;
        }
        const std::uint64_t target_slot = local_count_;
        ++local_count_;
        if (!emit_path_address(root, element_path)) return false;
        if (!emit_temp_store(target_slot, element_pointer_type)) {
            return false;
        }
        bool source_const = false;
        bool source_rvalue = false;
        classify_struct_source(arg, &source_const, &source_rvalue);
        bool select_error = false;
        const FunctionDeclPtr selected = select_struct_field_constructor(
            field, source_const, source_rvalue, &select_error);
        const bool field_source_const =
            source_const || field.type->is_const || field.is_const ||
            (field.type->element && field.type->element->is_const);
        const bool moving = source_rvalue && !field_source_const;
        if (!selected && select_error && !moving) {
            return fail(arg->location,
                        "class array field '" + field.name +
                            "' has no usable copy constructor for this "
                            "initializer");
        }
        if (!emit_class_construct_into_pointer(
                target_slot, makeClassType(element_type->name), arg, selected,
                source_const, source_rvalue, arg->location)) {
            return false;
        }
        if (class_has_virtual_layout(element_type->name)) {
            if (!emit_vptr_store_pointer(element_type->name, target_slot,
                                             element_pointer_type,
                                             arg->location)) {
                return false;
            }
        }
    }
    return !failed_;
}

bool Lowerer::emit_struct_initializer_list(const AddressRoot& root,
                                           const TypePtr& type,
                                           const ExprPtr& init,
                                           const std::vector<AddressStep>& path) {
    // A nominal struct follows its base struct for field-by-field layout and
    // initialization (used for arrays of nominal composites / struct fields).
    const std::vector<Field>* fields = fields_for_type(type);
    const StructDecl* struct_decl = struct_decl_for_type(type);
    const std::vector<Field>* source_fields =
        struct_decl ? &struct_decl->fields : fields;
    if (!fields || !source_fields || !init ||
        init->kind != ExprKind::InitList) {
        return fail(init ? init->location : SourceLocation{},
                    "struct initializer list has no complete struct type");
    }
    if (init->args.size() > source_fields->size()) {
        return fail(init->location,
                    "initializer list has more fields than struct '" + type->name + "'");
    }
    // Checker designator targets are source-field indices. The D17 layout may
    // contain synthetic padding items, so map every target to the layout item.
    std::vector<bool> supplied(fields->size(), false);
    std::vector<std::size_t> arg_targets(init->args.size(), 0);
    for (std::size_t i = 0; i < init->args.size(); ++i) {
        const int64_t target = initializer_target_index(init, i);
        if (target < 0 ||
            target >= static_cast<int64_t>(source_fields->size())) {
            return fail(init->args[i] ? init->args[i]->location
                                      : init->location,
                        "initializer target is out of range for struct '" +
                            type->name + "'");
        }
        const std::uint64_t layout_index = struct_source_to_layout_index(
            type, static_cast<std::uint64_t>(target));
        if (layout_index >= fields->size()) {
            return fail(init->args[i] ? init->args[i]->location
                                      : init->location,
                        "initializer target has no layout item for struct '" +
                            type->name + "'");
        }
        arg_targets[i] = static_cast<std::size_t>(layout_index);
        supplied[arg_targets[i]] = true;
    }
    // Supplied field expressions are evaluated in source order (designated
    // fields may appear in any order); omitted fields are then default/zero
    // initialized in declaration order. Positional-only lists reduce exactly
    // to the historical declaration-order walk.
    std::vector<std::pair<std::size_t, ExprPtr>> field_order;
    field_order.reserve(fields->size());
    for (std::size_t i = 0; i < init->args.size(); ++i) {
        field_order.emplace_back(arg_targets[i], init->args[i]);
    }
    for (std::size_t i = 0; i < fields->size(); ++i) {
        if (!supplied[i]) field_order.emplace_back(i, nullptr);
    }
    // M1D-B2b: a struct that stores class objects by value zeroes only its
    // scalar storage first; each class field is then constructed exactly once
    // (copy/move from a supplied value or default construction when omitted).
    if (type_contains_class_value(type)) {
        if (!emit_zero_aggregate(root, type, path, init->location)) {
            return false;
        }
    }
    for (const auto& item : field_order) {
        const std::size_t i = item.first;
        const TypePtr& field_type = (*fields)[i].type;
        const ExprPtr& value = item.second;
        std::vector<AddressStep> field_path = path;
        AddressStep step;
        step.kind = AddressStep::Kind::Field;
        step.index = static_cast<std::uint64_t>(i);
        field_path.push_back(step);
        if (field_type && field_type->kind == TypeKind::Class) {
            const std::string& class_name = field_type->name;
            const TypePtr storage_class_type = makeClassType(class_name);
            const TypePtr field_pointer_type =
                makePointer(storage_class_type);
            const std::uint64_t field_pointer_type_id =
                value_type_id(field_pointer_type);
            if (failed_) return false;
            const std::uint64_t target_slot = local_count_;
            ++local_count_;
            if (!emit_path_address(root, field_path)) return false;
            if (field_type->is_const) {
                // emit_path_address pushes pointer(const C); cast to C*.
                emit(rcif::Opcode::Cast, field_pointer_type_id);
                if (failed_) return false;
            }
            if (!emit_temp_store(target_slot, field_pointer_type)) return false;
            auto emit_field_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& field_location) -> bool {
                if (!emit_temp_load(target_slot, field_pointer_type)) {
                    return false;
                }
                if (failed_) return false;
                if (!same_value_type(field_pointer_type, target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (value &&
                !(value->kind == ExprKind::NullLiteral && value->null_value)) {
                bool source_const = false;
                bool source_rvalue = false;
                classify_struct_source(value, &source_const, &source_rvalue);
                bool select_error = false;
                const FunctionDeclPtr selected =
                    select_struct_field_constructor(
                        (*fields)[i], source_const, source_rvalue,
                        &select_error);
                const bool moving =
                    source_rvalue &&
                    !(source_const || field_type->is_const ||
                      (*fields)[i].is_const);
                if (!selected && select_error && !moving) {
                    return fail(value->location,
                                "class field '" + (*fields)[i].name +
                                    "' has no usable copy constructor for this "
                                    "initializer");
                }
                if (!emit_class_construct_into_pointer(
                        target_slot, storage_class_type, value, selected,
                        source_const, source_rvalue, value->location)) {
                    return false;
                }
                if (class_has_virtual_layout(class_name)) {
                    if (!emit_vptr_store_pointer(
                            class_name, target_slot, field_pointer_type,
                            value->location)) {
                        return false;
                    }
                }
            } else {
                if (!emit_default_construct_aggregate(
                        field_type, emit_field_pointer, init->location)) {
                    return false;
                }
            }
            continue;
        }
        const TypeClass field_class = classify_type(field_type);
        if (field_type && is_class_object_array_type(field_type)) {
            if (!emit_class_array_field_initializer(
                    root, (*fields)[i], field_type, value, field_path,
                    init->location)) {
                return false;
            }
            continue;
        }
        if (field_class == TypeClass::Array) {
            const bool zero_value =
                !value || (value->kind == ExprKind::NullLiteral && value->null_value);
            const bool class_element =
                field_type->element &&
                field_type->element->kind != TypeKind::Class &&
                type_contains_class_value(field_type->element);
            auto emit_array_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& element_location) -> bool {
                if (!emit_path_address(root, field_path)) return false;
                if (!same_value_type(makePointer(field_type), target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (value && value->kind == ExprKind::InitList) {
                if (!emit_array_initializer_list(root, field_type, value,
                                                 field_path)) {
                    return false;
                }
            } else if (zero_value) {
                if (!emit_zero_aggregate(root, field_type, field_path,
                                         init->location)) {
                    return false;
                }
                if (class_element &&
                    !emit_default_construct_aggregate(
                        field_type, emit_array_pointer, init->location)) {
                    return false;
                }
            } else {
                return fail(value->location,
                            "array field '" + (*fields)[i].name +
                                "' of struct '" + type->name +
                                "' must be initialized with an initializer list or "
                                "null; whole-array copies are not supported in this "
                                "pass");
            }
            continue;
        }
        if (field_class == TypeClass::NominalArray) {
            // Nominal arrays have a whole-value aggregate ABI: a nested
            // initializer list is validated against the backing fixed array,
            // `null`/an omitted field is the zero aggregate, and any other
            // value is a whole-value copy (no plain-array ABI involved).
            const bool zero_value =
                !value || (value->kind == ExprKind::NullLiteral && value->null_value);
            if (value && value->kind == ExprKind::InitList) {
                const TypePtr array_type = backing_array_type(field_type);
                if (!array_type ||
                    !emit_array_initializer_list(root, array_type, value,
                                                 field_path)) {
                    return false;
                }
            } else if (zero_value) {
                if (!emit_zero_aggregate(root, field_type, field_path,
                                         init->location)) {
                    return false;
                }
            } else {
                if (!lower_value_as(value, field_type, value->location)) {
                    return false;
                }
                if (!emit_path_address(root, field_path)) return false;
                emit(rcif::Opcode::Store, 0);
                if (failed_) return false;
            }
            continue;
        }
        if (field_class == TypeClass::Struct ||
            field_class == TypeClass::NominalStruct) {
            const bool zero_value =
                !value || (value->kind == ExprKind::NullLiteral &&
                           value->null_value);
            const bool class_containing =
                field_type->kind == TypeKind::Struct &&
                type_contains_class_value(field_type);
            if (value && value->kind == ExprKind::InitList) {
                if (!emit_struct_initializer_list(root, field_type, value,
                                                  field_path)) {
                    return false;
                }
            } else if (class_containing) {
                auto emit_struct_pointer =
                    [&](const TypePtr& target,
                        const SourceLocation& field_location) -> bool {
                    if (!emit_path_address(root, field_path)) return false;
                    if (!same_value_type(makePointer(field_type), target)) {
                        const std::uint64_t target_id = value_type_id(target);
                        if (failed_) return false;
                        emit(rcif::Opcode::Cast, target_id);
                        if (failed_) return false;
                    }
                    return !failed_;
                };
                if (zero_value) {
                    // The whole struct was zeroed above; construct every class
                    // field (and nested struct class fields) in place.
                    if (!emit_default_construct_aggregate(
                            field_type, emit_struct_pointer, init->location)) {
                        return false;
                    }
                } else {
                    const TypePtr normalized = makeStructType(field_type->name);
                    const TypePtr normalized_pointer = makePointer(normalized);
                    const std::uint64_t normalized_pointer_id =
                        value_type_id(normalized_pointer);
                    if (failed_) return false;
                    const std::uint64_t target_slot = local_count_;
                    ++local_count_;
                    if (!emit_path_address(root, field_path)) return false;
                    if (!same_value_type(makePointer(field_type),
                                         normalized_pointer)) {
                        emit(rcif::Opcode::Cast, normalized_pointer_id);
                        if (failed_) return false;
                    }
                    if (!emit_temp_store(target_slot, normalized_pointer)) {
                        return false;
                    }
                    bool source_const = false;
                    bool source_rvalue = false;
                    classify_struct_source(value, &source_const,
                                           &source_rvalue);
                    if (!emit_struct_copy_construct_at_pointer(
                            target_slot, normalized, value, source_const,
                            source_rvalue, value->location)) {
                        return false;
                    }
                }
            } else if (value) {
                if (!lower_value_as(value, field_type, value->location)) {
                    return false;
                }
                if (!emit_path_address(root, field_path)) return false;
                emit(rcif::Opcode::Store, 0);
                if (failed_) return false;
            } else {
                if (!emit_zero_aggregate(root, field_type, field_path,
                                         init->location)) {
                    return false;
                }
            }
            continue;
        }
        if (field_class == TypeClass::Scalar || field_class == TypeClass::Enum ||
            field_class == TypeClass::NominalScalar ||
            field_class == TypeClass::Pointer ||
            field_class == TypeClass::Function ||
            field_class == TypeClass::NominalPointer) {
            if (value) {
                if (!lower_value_as(value, field_type, value->location)) {
                    return false;
                }
            } else {
                if (!emit_zero_constant(field_type, init->location)) return false;
            }
            if (!emit_path_address(root, field_path)) return false;
            emit(rcif::Opcode::Store, 0);
            if (failed_) return false;
            continue;
        }
        return fail(init->location,
                    "field '" + (*fields)[i].name + "' of struct '" + type->name +
                        "' has type " + describe_type(field_type) +
                        ", which cannot be initialized in this pass");
    }
    return true;
}

bool Lowerer::emit_array_initializer_list(const AddressRoot& root,
                                          const TypePtr& type,
                                          const ExprPtr& init,
                                          const std::vector<AddressStep>& path) {
    if (!type || type->kind != TypeKind::Array || !init ||
        init->kind != ExprKind::InitList) {
        return fail(init ? init->location : SourceLocation{},
                    "array initializer list has no fixed array type");
    }
    if (!is_supported_array_type(type) || type->array_size < 0) {
        return fail(init->location,
                    "array initializer list for " + describe_type(type) +
                        " is not supported by the M0 RCIF lowering subset");
    }
    if (init->args.size() > static_cast<std::size_t>(type->array_size)) {
        return fail(init->location,
                    "initializer list has more elements than array type " +
                        describe_type(type));
    }
    std::vector<bool> supplied(static_cast<std::size_t>(type->array_size),
                               false);
    std::vector<std::size_t> arg_targets(init->args.size(), 0);
    for (std::size_t i = 0; i < init->args.size(); ++i) {
        const int64_t target = initializer_target_index(init, i);
        if (target < 0 || target >= type->array_size) {
            return fail(init->args[i] ? init->args[i]->location
                                      : init->location,
                        "initializer target is out of range for " +
                            describe_type(type));
        }
        arg_targets[i] = static_cast<std::size_t>(target);
        supplied[arg_targets[i]] = true;
    }

    // M0 initializer semantics: zero every element first, then store the
    // provided elements in source order. Missing elements stay zero.
    if (!emit_zero_aggregate(root, type, path, init->location)) return false;

    // Supplied elements are evaluated in source order (designated array
    // elements may appear in any order); omitted elements follow in index
    // order. Positional-only lists reduce to the historical index walk.
    std::vector<std::pair<std::size_t, ExprPtr>> element_order;
    element_order.reserve(static_cast<std::size_t>(type->array_size));
    for (std::size_t i = 0; i < init->args.size(); ++i) {
        element_order.emplace_back(arg_targets[i], init->args[i]);
    }
    for (int64_t k = 0; k < type->array_size; ++k) {
        if (!supplied[static_cast<std::size_t>(k)]) {
            element_order.emplace_back(static_cast<std::size_t>(k), nullptr);
        }
    }

    // M1D-B2b: an array of structs that store class objects constructs each
    // element exactly once: a supplied element initializer copy/move-constructs
    // its class fields (or recurses into a nested initializer list) and an
    // omitted/null element default-constructs them. Scalar storage was zeroed
    // above; no default constructor is followed by an overwrite.
    const TypePtr& class_element_type = type->element;
    if (class_element_type &&
        class_element_type->kind == TypeKind::Struct &&
        type_contains_class_value(class_element_type)) {
        for (const auto& order_item : element_order) {
            const std::size_t i = order_item.first;
            const ExprPtr& value = order_item.second;
            std::vector<AddressStep> element_path = path;
            AddressStep step;
            step.kind = AddressStep::Kind::Element;
            step.index = static_cast<std::uint64_t>(i);
            element_path.push_back(step);
            if (value && value->kind == ExprKind::InitList) {
                if (!emit_struct_initializer_list(
                        root, class_element_type, value, element_path)) {
                    return false;
                }
                continue;
            }
            if (value && !(value->kind == ExprKind::NullLiteral &&
                           value->null_value)) {
                const TypePtr normalized =
                    makeStructType(class_element_type->name);
                const TypePtr normalized_pointer = makePointer(normalized);
                const std::uint64_t normalized_pointer_id =
                    value_type_id(normalized_pointer);
                if (failed_) return false;
                const std::uint64_t target_slot = local_count_;
                ++local_count_;
                if (!emit_path_address(root, element_path)) return false;
                if (!same_value_type(makePointer(class_element_type),
                                     normalized_pointer)) {
                    emit(rcif::Opcode::Cast, normalized_pointer_id);
                    if (failed_) return false;
                }
                if (!emit_temp_store(target_slot, normalized_pointer)) {
                    return false;
                }
                bool source_const = false;
                bool source_rvalue = false;
                classify_struct_source(value, &source_const, &source_rvalue);
                if (!emit_struct_copy_construct_at_pointer(
                        target_slot, normalized, value, source_const,
                        source_rvalue, value->location)) {
                    return false;
                }
                continue;
            }
            auto emit_element_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& element_location) -> bool {
                if (!emit_path_address(root, element_path)) return false;
                if (!same_value_type(makePointer(class_element_type), target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (!emit_default_construct_aggregate(
                    class_element_type, emit_element_pointer,
                    init->location)) {
                return false;
            }
        }
        return true;
    }

    const TypePtr& element_type = type->element;
    if (element_type && element_type->kind == TypeKind::Class) {
        const TypePtr storage_class_type = makeClassType(element_type->name);
        const TypePtr element_pointer_type =
            makePointer(storage_class_type);
        const std::uint64_t element_pointer_type_id =
            value_type_id(element_pointer_type);
        if (failed_) return false;
        for (const auto& order_item : element_order) {
            const std::size_t i = order_item.first;
            const ExprPtr& value = order_item.second;
            std::vector<AddressStep> element_path = path;
            AddressStep step;
            step.kind = AddressStep::Kind::Element;
            step.index = static_cast<std::uint64_t>(i);
            element_path.push_back(step);
            const std::uint64_t target_slot = local_count_;
            ++local_count_;
            if (!emit_path_address(root, element_path)) return false;
            if (element_type->is_const) {
                emit(rcif::Opcode::Cast, element_pointer_type_id);
                if (failed_) return false;
            }
            if (!emit_temp_store(target_slot, element_pointer_type)) {
                return false;
            }
            auto emit_element_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& element_location) -> bool {
                if (!emit_temp_load(target_slot, element_pointer_type)) {
                    return false;
                }
                if (failed_) return false;
                if (!same_value_type(element_pointer_type, target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (value &&
                !(value->kind == ExprKind::NullLiteral && value->null_value)) {
                bool source_const = false;
                bool source_rvalue = false;
                classify_struct_source(value, &source_const, &source_rvalue);
                if (!emit_class_construct_into_pointer(
                        target_slot, storage_class_type, value,
                        value->class_copy_ctor, source_const, source_rvalue,
                        value->location)) {
                    return false;
                }
                if (class_has_virtual_layout(element_type->name)) {
                    if (!emit_vptr_store_pointer(
                            element_type->name, target_slot,
                            element_pointer_type, value->location)) {
                        return false;
                    }
                }
            } else if (!emit_default_construct_aggregate(
                           element_type, emit_element_pointer,
                           init->location)) {
                return false;
            }
        }
        return true;
    }

    for (std::size_t i = 0; i < init->args.size(); ++i) {
        const ExprPtr& value = init->args[i];
        if (!value) continue;
        const TypeClass element_class = classify_type(element_type);
        if (value->kind == ExprKind::NullLiteral && value->null_value &&
            element_class != TypeClass::Pointer) {
            // null is the zero value for a scalar/aggregate element; the
            // element was already zeroed. It is never a pointer value, so a
            // pointer element falls through and is rejected below.
            continue;
        }
        std::vector<AddressStep> element_path = path;
        AddressStep step;
        step.kind = AddressStep::Kind::Element;
        step.index = static_cast<std::uint64_t>(arg_targets[i]);
        element_path.push_back(step);
        if (element_class == TypeClass::Struct ||
            element_class == TypeClass::NominalStruct) {
            if (value->kind == ExprKind::InitList) {
                if (!emit_struct_initializer_list(root, element_type, value,
                                                  element_path)) {
                    return false;
                }
            } else {
                if (!lower_value_as(value, element_type, value->location)) {
                    return false;
                }
                if (!emit_path_address(root, element_path)) return false;
                emit(rcif::Opcode::Store, 0);
                if (failed_) return false;
            }
            continue;
        }
        if (element_class == TypeClass::Scalar ||
            element_class == TypeClass::Enum ||
            element_class == TypeClass::NominalScalar ||
            element_class == TypeClass::Pointer ||
            element_class == TypeClass::NominalPointer) {
            if (value->kind == ExprKind::InitList) {
                return fail(value->location,
                            "scalar array element cannot be initialized by a nested "
                            "initializer list");
            }
            if (!lower_value_as(value, element_type, value->location)) {
                return false;
            }
            if (!emit_path_address(root, element_path)) return false;
            emit(rcif::Opcode::Store, 0);
            if (failed_) return false;
            continue;
        }
        return fail(value->location,
                    "array element of type " + describe_type(element_type) +
                        " cannot be initialized in this pass");
    }
    return true;
}

bool Lowerer::is_lvalue_expression(const ExprPtr& expression) const {
    if (!expression) return false;
    switch (expression->kind) {
    case ExprKind::Name:
        return true;
    case ExprKind::StringLiteral:
        // M1E: the literal is backed by a static read-only global object.
        return true;
    case ExprKind::Index:
        return true;
    case ExprKind::Member:
        return expression->arrow || is_lvalue_expression(expression->lhs);
    case ExprKind::Call:
        return is_reference_returning_call(expression);
    case ExprKind::Unary:
        return expression->op == "*";
    case ExprKind::Assign:
        // A class assignment evaluates to the receiver lvalue.
        return expression->lhs && expression->lhs->type &&
               expression->lhs->type->kind == TypeKind::Class;
    default:
        return false;
    }
}

bool Lowerer::emit_lvalue_address(const ExprPtr& expression) {
    if (!expression) {
        return fail(SourceLocation{}, "missing lvalue expression");
    }
    if (expression->kind == ExprKind::Assign) {
        if (!expression->lhs || !expression->lhs->type ||
            expression->lhs->type->kind != TypeKind::Class) {
            return fail(expression->location,
                        "only a class assignment produces an lvalue address in "
                        "this lowering subset");
        }
        if (!lower_assignment(expression, false, true)) return false;
        return !failed_;
    }
    if (expression->kind == ExprKind::StringLiteral) {
        auto found = string_globals_.find(expression.get());
        if (found == string_globals_.end()) {
            return fail(expression->location,
                        "string literal has no materialized static storage in "
                        "the RCIF lowering pass");
        }
        const GlobalEntry& global = globals_[found->second];
        AddressRoot root;
        root.is_global = true;
        root.symbol_id = global.symbol_id;
        root.type = global.type;
        return emit_root_address(root);
    }
    if (expression->kind == ExprKind::Name) {
        LocalSlot slot;
        if (lookup_local(expression->name, slot)) {
            if (slot.reference) {
                // The lvalue address of a reference name is the stored target
                // address (the binding itself is not addressable in this pass).
                const std::uint64_t target_type_id =
                    value_type_id(slot.type);
                if (failed_) return false;
                const std::uint64_t pointer_type_id =
                    intern_pointer_type(target_type_id);
                if (failed_) return false;
                emit(rcif::Opcode::Local, pointer_type_id,
                     {rcif::Operand::immediate(slot.slot)});
                return !failed_;
            }
            AddressRoot root;
            root.is_global = false;
            root.slot = slot.slot;
            root.type = slot.type;
            return emit_root_address(root);
        }
        if (expression->function_ref) {
            return fail(expression->location,
                        "function value '" + expression->name +
                            "' cannot be addressed in the M0 RCIF lowering pass");
        }
        if (const GlobalEntry* global = find_global(expression->resolved_name)) {
            if (global->reference) {
                // M1D-A: a class reference global stores the target address.
                // Its lvalue address is that stored address (load the pointer
                // global, never the address of the pointer slot).
                const std::uint64_t type_id = value_type_id(global->type);
                if (failed_) return false;
                emit(rcif::Opcode::Global, type_id,
                     {rcif::Operand::symbol_id(global->symbol_id)});
                return !failed_;
            }
            AddressRoot root;
            root.is_global = true;
            root.symbol_id = global->symbol_id;
            root.type = global->type;
            return emit_root_address(root);
        }
        return fail(expression->location,
                    "name '" + expression->name +
                        "' is not an addressable local or global variable");
    }
    if (expression->kind == ExprKind::Call) {
        // A call to a function returning an lvalue reference produces the
        // target address directly. It is used as an lvalue address (assignment
        // target, &, indexing, member access, reference argument/return)
        // without LOAD. Value contexts go through lower_expression, which
        // emits this CALL and then LOADs the target.
        if (!is_reference_returning_call(expression)) {
            return fail(expression->location,
                        "call expression is not addressable; only a call to a "
                        "function returning an lvalue reference (T&) can be used "
                        "as an lvalue in the M0 RCIF lowering subset");
        }
        if (!lower_call(expression)) return false;
        return !failed_;
    }
    if (expression->kind == ExprKind::Unary && expression->op == "*") {
        // Dereference lvalue: the pointer value itself is the address of the
        // pointee. The dereference of a void pointer is rejected; a pointer to
        // an array yields an array lvalue address (used by (*p)[i] and &*p),
        // never a whole-array value.
        if (!expression->lhs || !expression->lhs->type) {
            return fail(expression->location,
                        "dereference has no pointer operand type");
        }
        if (classify_type(expression->lhs->type) != TypeClass::Pointer) {
            return fail(expression->location,
                        "dereference requires a representable pointer operand in "
                        "this pass");
        }
        if (expression->lhs->type->element &&
            expression->lhs->type->element->kind == TypeKind::Function) {
            return fail(expression->location,
                        "a function pointer dereference is a function value "
                        "address, not an assignable memory object in the M0 RCIF "
                        "lowering subset");
        }
        if (expression->type && expression->type->kind == TypeKind::Void) {
            return fail(expression->location,
                        "dereference of a void pointer is not supported by the M0 "
                        "RCIF lowering subset");
        }
        if (!lower_expression(expression->lhs)) return false;
        return !failed_;
    }
    if (expression->kind == ExprKind::Index) {
        if (!expression->lhs || !expression->lhs->type) {
            return fail(expression->location,
                        "element access has no base expression type");
        }
        const TypePtr& base_type = expression->lhs->type;
        if (base_type->kind == TypeKind::Pointer) {
            if (base_type->element && base_type->element->kind == TypeKind::Function) {
                return fail(expression->location,
                            "function pointers do not support indexing in the M0 "
                            "RCIF lowering subset");
            }
            if (classify_pointer_type(base_type) != TypeClass::Pointer) {
                return fail(expression->location,
                            "pointer indexing on " + describe_type(base_type) +
                                " is not supported by the M0 RCIF lowering "
                                "subset");
            }
            const TypePtr& element_type = base_type->element;
            if (!element_type || element_type->kind == TypeKind::Void) {
                return fail(expression->location,
                            "pointer indexing on a void pointer is not supported "
                            "by the M0 RCIF lowering subset");
            }
            if (element_type->kind == TypeKind::Array) {
                if (!is_supported_array_type(element_type)) {
                    return fail(expression->location,
                                "pointer indexing with element type " +
                                    describe_type(element_type) +
                                    " is not supported by the M0 RCIF lowering "
                                    "subset");
                }
            } else if (classify_type(element_type) == TypeClass::Unsupported) {
                return fail(expression->location,
                            "pointer indexing with element type " +
                                describe_type(element_type) +
                                " is not supported by the M0 RCIF lowering "
                                "subset");
            }
            // The pointer value is the base address. Stack order is
            // [base_address, index]; ADDR_ELEM pops index then base. A pointer
            // base and an array address share the same instruction shape and no
            // bounds check is inserted (runtime/JIT responsibility).
            if (!lower_expression(expression->lhs)) return false;
            if (!expression->rhs) {
                return fail(expression->location,
                            "pointer index expression is missing");
            }
            if (!lower_expression(expression->rhs)) return false;
            if (!is_integral_value_type(expression->rhs->type)) {
                return fail(expression->rhs->location,
                            "pointer index has type " +
                                describe_type(expression->rhs->type) +
                                ", which is not an integer type in this pass");
            }
            const std::uint64_t element_type_id =
                value_type_id(element_type);
            if (failed_) return false;
            const std::uint64_t pointer_type_id =
                intern_pointer_type(element_type_id);
            if (failed_) return false;
            emit(rcif::Opcode::AddrElem, pointer_type_id);
            return !failed_;
        }
        if (base_type->kind != TypeKind::Array) {
            return fail(expression->location,
                        "indexing requires a fixed array value or a pointer in "
                        "this pass");
        }
        if (!is_supported_array_type(base_type)) {
            return fail(expression->location,
                        "array element access on " + describe_type(base_type) +
                            " is not supported by the M0 RCIF lowering subset");
        }
        if (expression->lhs->kind == ExprKind::Cast) {
            // An array value produced by a cast (for example `(int[2])v` for a
            // nominal-array v) has no address. Materialize it once in a hidden
            // local temp so the element address can be taken; this makes the
            // checker-permitted nominal-array/base-array cast observable
            // through ordinary indexing. Other non-lvalue array bases (a
            // struct member reached through a value-returning call, ...) keep
            // their existing emit_lvalue_address materialization path.
            const std::uint64_t temp_slot = local_count_;
            ++local_count_;
            if (!lower_value_as(expression->lhs, base_type,
                                expression->lhs->location)) {
                return false;
            }
            AddressRoot temp_root;
            temp_root.is_global = false;
            temp_root.slot = temp_slot;
            temp_root.type = base_type;
            if (!emit_root_address(temp_root)) return false;
            emit(rcif::Opcode::Store, 0);
            if (failed_) return false;
            if (!emit_root_address(temp_root)) return false;
        } else if (!emit_lvalue_address(expression->lhs)) {
            return false;
        }
        if (!expression->rhs) {
            return fail(expression->location, "array index expression is missing");
        }
        // Stack order is [base_address, index]; ADDR_ELEM pops index then base.
        // The index is the checker-resolved integer expression. No bounds
        // check is inserted in this pass (runtime/JIT responsibility).
        if (!lower_expression(expression->rhs)) return false;
        if (!is_integral_value_type(expression->rhs->type)) {
            return fail(expression->rhs->location,
                        "array index has type " +
                            describe_type(expression->rhs->type) +
                            ", which is not an integer type in this pass");
        }
        // M1D-B2b: class-array local/global storage uses the non-const class
        // record (constructors receive C*), while the checker-visible element
        // type may be const-qualified. ADDR_ELEM must name the storage element
        // type so the verifier sees base pointer(Array(non-const C)) and
        // element type non-const C agree. Const enforcement stays with the
        // checker; a const element address is cast back to the visible
        // pointer(const C) type below so downstream D17 ids stay consistent.
        TypePtr address_element_type = base_type->element;
        if (is_class_object_array_type(base_type)) {
            address_element_type = makeClassType(base_type->element->name);
        }
        const std::uint64_t element_type_id =
            value_type_id(address_element_type);
        if (failed_) return false;
        const std::uint64_t pointer_type_id =
            intern_pointer_type(element_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::AddrElem, pointer_type_id);
        if (is_class_object_array_type(base_type) &&
            base_type->element && base_type->element->is_const) {
            // Storage is the non-const class record. Give the checker-visible
            // const element pointer back to every consumer (member/method/
            // address-of/load) with a no-op pointer cast so all downstream
            // D17 type ids stay consistent with the expression type.
            const std::uint64_t visible_element_id =
                value_type_id(base_type->element);
            if (failed_) return false;
            const std::uint64_t visible_pointer_id =
                intern_pointer_type(visible_element_id);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, visible_pointer_id);
        }
        return !failed_;
    }
    if (expression->kind == ExprKind::Member) {
        if (!expression->lhs) {
            return fail(expression->location,
                        "member access has no base expression");
        }
        const TypePtr& base_type = expression->lhs->type;
        TypePtr struct_type;
        if (expression->arrow) {
            // ADDR_FIELD accepts a struct/class address or a pointer value; for
            // '->' the pointer value is the address of the struct/class. M1B
            // class pointers come from `this` and this->member chains.
            if (!base_type || base_type->kind != TypeKind::Pointer ||
                !base_type->element ||
                (base_type->element->kind != TypeKind::Struct &&
                 base_type->element->kind != TypeKind::Class)) {
                return fail(expression->location,
                            "pointer member access ('->') requires a pointer to "
                            "struct or class in this pass");
            }
            struct_type = base_type->element;
            if (!lower_expression(expression->lhs)) return false;
        } else {
            if (!base_type ||
                (base_type->kind != TypeKind::Struct &&
                 base_type->kind != TypeKind::Class)) {
                return fail(expression->location,
                            "member access requires a struct or class value in this pass");
            }
            struct_type = base_type;
            if (is_lvalue_expression(expression->lhs)) {
                if (!emit_lvalue_address(expression->lhs)) return false;
            } else {
                // Reading a member of a struct value that has no address (a
                // function returning a struct by value, a ternary of structs,
                // ...). Evaluate the value exactly once and materialize it in a
                // hidden local temp whose lifetime covers this expression; its
                // address is used only for the field access, never returned or
                // stored elsewhere.
                const std::uint64_t temp_slot = local_count_;
                ++local_count_;
                if (!lower_value_as(expression->lhs, base_type,
                                    expression->lhs->location)) {
                    return false;
                }
                AddressRoot temp_root;
                temp_root.is_global = false;
                temp_root.slot = temp_slot;
                temp_root.type = base_type;
                if (!emit_root_address(temp_root)) return false;
                emit(rcif::Opcode::Store, 0);
                if (failed_) return false;
                if (!emit_root_address(temp_root)) return false;
            }
        }
        std::uint64_t field_index = 0;
        TypePtr field_type;
        bool reference_field = false;
        if (!find_struct_field(struct_type, expression->name, field_index,
                               field_type, &reference_field)) {
            return fail(expression->location,
                        "struct '" + struct_type->name + "' has no field '" +
                            expression->name + "' in the M0 RCIF lowering pass");
        }
        if (reference_field) {
            // M1D-A class reference field: the aggregate slot stores a pointer
            // to the referred object. The lvalue address of the reference is
            // the stored target address (typing the field address as
            // Pointer(Pointer(target)), then LOADing the pointer value).
            const std::uint64_t storage_type_id = value_type_id(field_type);
            if (failed_) return false;
            const std::uint64_t pointer_to_storage_id =
                intern_pointer_type(storage_type_id);
            if (failed_) return false;
            emit(rcif::Opcode::AddrField, pointer_to_storage_id,
                 {rcif::Operand::immediate(field_index)});
            emit(rcif::Opcode::Load, storage_type_id);
            return !failed_;
        }
        // M1D-B2b: class-array fields are stored as arrays of the non-const
        // class record (see field_storage_type); the checker-visible member
        // type may carry a const element. The field address must name the
        // storage type so D17/D37 FIELD_ADDR result and owner field types agree;
        // the element-index lowering casts back to the visible const type.
        TypePtr address_type =
            expression->type ? expression->type : field_type;
        if (is_class_object_array_type(address_type)) {
            address_type = class_object_array_storage_type(address_type);
        }
        const std::uint64_t field_type_id = value_type_id(address_type);
        if (failed_) return false;
        const std::uint64_t pointer_type_id =
            intern_pointer_type(field_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::AddrField, pointer_type_id,
             {rcif::Operand::immediate(field_index)});
        return !failed_;
    }
    return fail(expression->location,
                "only local/global names, struct fields, array elements, pointer "
                "dereferences and pointer member access can be addressed in the "
                "M0 RCIF lowering pass");
}

bool Lowerer::lvalue_requires_single_evaluation(
    const ExprPtr& expression) const {
    if (!expression) return false;
    switch (expression->kind) {
    case ExprKind::Index:
        return true;
    case ExprKind::Unary:
        return expression->op == "*";
    case ExprKind::Member:
        return expression->arrow ||
               lvalue_requires_single_evaluation(expression->lhs);
    case ExprKind::Call:
        // A reference-returning call is a side-effecting address producer: if
        // it appears anywhere in an lvalue chain, the chain must be evaluated
        // exactly once (statement-form assignment only). A call in the chain
        // therefore makes the lvalue a single-evaluation lvalue.
        return is_reference_returning_call(expression);
    default:
        return false;
    }
}

bool Lowerer::collect_functions() {
    for (const TopDecl& top : program_.declarations) {
        if (top.kind == TopKind::Function) {
            if (!top.function) {
                return fail(top.location,
                            "top-level function declaration is incomplete and cannot be lowered");
            }
            // An out-of-line member definition is attached to its in-class
            // declaration by the checker; the class walk lowers it, never the
            // free-function path.
            if (top.function->is_out_of_line || top.function->is_method) continue;
            // A build-time declaration without a body is not emitted. Calls
            // that only see such a declaration fail in lower_call().
            if (!top.function->has_body) continue;

            const std::string key = function_key(*top.function);
            if (entry_index_by_key_.find(key) != entry_index_by_key_.end()) {
                // Forward-declaration/definition duplicates: the first
                // body-bearing declaration wins.
                continue;
            }
            if (!validate_signature(*top.function)) return false;

            FunctionEntry entry;
            entry.decl = top.function;
            entry.key = key;
            entry.func_id = static_cast<std::uint64_t>(entries_.size()) + 1;
            entry.symbol_id = entry.func_id;
            entry_index_by_key_[key] = entries_.size();
            entries_.push_back(std::move(entry));
            continue;
        }
        // Struct/enum/type declarations are handled by collect_named_types();
        // variables are handled by collect_globals().
    }
    return true;
}

bool Lowerer::collect_globals() {
    globals_.clear();
    global_index_by_name_.clear();
    for (const TopDecl& top : program_.declarations) {
        if (top.kind != TopKind::Variable) continue;
        if (!top.variable) {
            return fail(top.location,
                        "top-level variable declaration is incomplete and cannot be "
                        "lowered");
        }
        const VariableDecl& decl = *top.variable;
        bool reference_global = false;
        TypePtr reference_target;
        TypePtr storage_type = decl.type;

        if (decl.type && decl.type->kind == TypeKind::Reference) {
            if (decl.type->is_rvalue) {
                return fail(decl.location,
                            "global variable '" + decl.name + "' has type " +
                                describe_type(decl.type) +
                                " (an rvalue reference); rvalue reference "
                                "globals are not supported by the M0 RCIF "
                                "lowering subset (rvalue references are limited "
                                "to function parameters and returns)");
            }
            const TypePtr& target = decl.type->element;
            if (!target || target->kind != TypeKind::Class) {
                return fail(decl.location,
                            "global variable '" + decl.name + "' has type " +
                                describe_type(decl.type) +
                                ", but references are not supported by the M0 "
                                "RCIF lowering subset");
            }
            storage_type = makePointer(target);
            if (classify_pointer_type(storage_type) != TypeClass::Pointer) {
                return fail(decl.location,
                            "global variable '" + decl.name + "' has type " +
                                describe_type(decl.type) +
                                ", whose class target is not representable in "
                                "this pass");
            }
            reference_global = true;
            reference_target = target;
        }
        if (!reference_global && decl.type &&
            decl.type->kind == TypeKind::Class) {
            // M1D-B2b: class-object globals keep non-const storage, exactly
            // like class locals. The checker enforces the declared constness
            // on every use, while constructors/destructors always receive a
            // non-const C*.
            storage_type = makeClassType(decl.type->name);
        }
        if (!reference_global && is_class_object_array_type(decl.type)) {
            // M1D-B2b: class arrays use the non-const class element record for
            // the same reason as a single class object; the checker enforces
            // element constness on every use.
            storage_type = class_object_array_storage_type(decl.type);
        }
        if (!is_value_type(storage_type)) {
            return fail(decl.location,
                        "global variable '" + decl.name + "' has type " +
                            describe_type(decl.type) +
                            ", which is not a supported scalar, pointer, struct, "
                            "function or fixed array global type in the M0 RCIF "
                            "lowering pass");
        }
        if (global_index_by_name_.find(decl.name) != global_index_by_name_.end()) {
            // The checker rejects conflicting names; keep the lowerer safe and
            // deterministic if it is ever handed such a Program.
            return fail(decl.location,
                        "duplicate global variable '" + decl.name +
                            "' in the M0 RCIF lowering pass");
        }

        GlobalEntry entry;
        entry.decl = top.variable;
        entry.name = decl.name;
        entry.type = storage_type;
        entry.reference = reference_global;
        entry.reference_target = reference_target;
        entry.global_id = static_cast<std::uint64_t>(globals_.size()) + 1;
        // Function symbols keep ids 1..Nf (equal to function ids); globals
        // follow in declaration order, so the ids stay unique.
        entry.symbol_id = static_cast<std::uint64_t>(entries_.size()) + entry.global_id;
        global_index_by_name_[entry.name] = globals_.size();
        globals_.push_back(std::move(entry));
    }
    return true;
}

auto Lowerer::find_global(const std::string& name) const -> const GlobalEntry* {
    if (name.empty()) return nullptr;
    auto found = global_index_by_name_.find(name);
    if (found == global_index_by_name_.end()) return nullptr;
    return &globals_[found->second];
}

const HostFunction* Lowerer::find_host_exact(const std::string& name) const {
    for (const HostFunction& host : hosts_) {
        if (host.name == name) return &host;
    }
    return nullptr;
}

void Lowerer::note_host_value(const ExprPtr& expression,
                              std::vector<std::string>& order) const {
    if (!expression || expression->kind != ExprKind::Name) return;
    if (!expression->function_ref) return;
    if (expression->callee && !expression->callee->is_host) return;
    const std::string host_name =
        expression->resolved_name.empty() ? expression->name
                                          : expression->resolved_name;
    if (!find_host_exact(host_name)) return;
    for (const std::string& existing : order) {
        if (existing == host_name) return;
    }
    order.push_back(host_name);
}

void Lowerer::scan_expr_for_host_values(const ExprPtr& expression,
                                        std::vector<std::string>& order) const {
    if (!expression) return;
    note_host_value(expression, order);
    scan_expr_for_host_values(expression->lhs, order);
    scan_expr_for_host_values(expression->rhs, order);
    scan_expr_for_host_values(expression->third, order);
    for (const ExprPtr& argument : expression->args) {
        scan_expr_for_host_values(argument, order);
    }
}

void Lowerer::scan_stmt_for_host_values(const StmtPtr& statement,
                                        std::vector<std::string>& order) const {
    if (!statement) return;
    switch (statement->kind) {
    case StmtKind::Block:
        for (const StmtPtr& child : statement->statements) {
            scan_stmt_for_host_values(child, order);
        }
        break;
    case StmtKind::VarDecl:
        if (statement->var) scan_expr_for_host_values(statement->var->init, order);
        break;
    case StmtKind::Expr:
        scan_expr_for_host_values(statement->expr, order);
        break;
    case StmtKind::If:
        scan_expr_for_host_values(statement->cond, order);
        scan_stmt_for_host_values(statement->then_branch, order);
        scan_stmt_for_host_values(statement->else_branch, order);
        break;
    case StmtKind::While:
    case StmtKind::DoWhile:
        scan_expr_for_host_values(statement->cond, order);
        scan_stmt_for_host_values(statement->body, order);
        break;
    case StmtKind::For:
        scan_stmt_for_host_values(statement->init, order);
        scan_expr_for_host_values(statement->cond, order);
        scan_expr_for_host_values(statement->step, order);
        scan_stmt_for_host_values(statement->body, order);
        break;
    case StmtKind::Switch:
        scan_expr_for_host_values(statement->expr, order);
        for (const SwitchCase& entry : statement->cases) {
            scan_expr_for_host_values(entry.label, order);
            for (const StmtPtr& child : entry.statements) {
                scan_stmt_for_host_values(child, order);
            }
        }
        break;
    case StmtKind::Return:
    case StmtKind::Exit:
        scan_expr_for_host_values(statement->expr, order);
        break;
    case StmtKind::Break:
    case StmtKind::Continue:
    case StmtKind::Empty:
    case StmtKind::Using:
    case StmtKind::Alias:
        break;
    }
}

bool Lowerer::make_host_value_wrapper(const HostFunction& host,
                                      FunctionDeclPtr& decl) {
    auto function = std::make_shared<FunctionDecl>();
    // '$' cannot appear in a source identifier, so the wrapper name can never
    // collide with a user function or be named by source code.
    function->name = "$host$value$" + host.name;
    function->return_type = host.return_type;
    function->has_body = true;
    function->is_host = false;
    for (std::size_t i = 0; i < host.param_types.size(); ++i) {
        Param param;
        param.type = host.param_types[i];
        param.name = "$arg" + std::to_string(i);
        function->params.push_back(param);
    }

    // The wrapper body is always "call the host with the forwarded
    // parameters"; a void host call is an expression statement, a non-void
    // call is the return expression. Both paths reach lower_host_call and
    // therefore the ordinary CALL_NATIVE import.
    auto call = std::make_shared<Expr>();
    call->kind = ExprKind::Call;
    call->location = SourceLocation{};
    call->type = host.return_type;
    auto callee = std::make_shared<Expr>();
    callee->kind = ExprKind::Name;
    callee->location = SourceLocation{};
    callee->name = host.name;
    callee->resolved_name = host.name;
    call->lhs = callee;
    for (std::size_t i = 0; i < host.param_types.size(); ++i) {
        auto argument = std::make_shared<Expr>();
        argument->kind = ExprKind::Name;
        argument->location = SourceLocation{};
        argument->name = function->params[i].name;
        const TypePtr& param_type = host.param_types[i];
        argument->type =
            (param_type && param_type->kind == TypeKind::Reference)
                ? param_type->element
                : param_type;
        call->args.push_back(argument);
        call->arg_present.push_back(1);
    }

    if (host.return_type && host.return_type->kind == TypeKind::Void) {
        auto invoke = std::make_shared<Stmt>();
        invoke->kind = StmtKind::Expr;
        invoke->location = SourceLocation{};
        invoke->expr = call;
        function->body.push_back(invoke);
    }
    auto ret = std::make_shared<Stmt>();
    ret->kind = StmtKind::Return;
    ret->location = SourceLocation{};
    if (host.return_type && host.return_type->kind != TypeKind::Void) {
        ret->expr = call;
    }
    function->body.push_back(ret);
    decl = function;
    return true;
}

bool Lowerer::collect_host_value_wrappers() {
    host_value_wrapper_by_name_.clear();

    std::vector<std::string> order;
    for (const TopDecl& top : program_.declarations) {
        switch (top.kind) {
        case TopKind::Function:
            if (!top.function) break;
            if (top.function->is_out_of_line || top.function->is_method) break;
            for (const Param& param : top.function->params) {
                scan_expr_for_host_values(param.default_value, order);
            }
            for (const StmtPtr& statement : top.function->body) {
                scan_stmt_for_host_values(statement, order);
            }
            break;
        case TopKind::Variable:
            if (top.variable) {
                scan_expr_for_host_values(top.variable->init, order);
            }
            break;
        case TopKind::Class:
            if (top.class_decl) {
                for (const FunctionDeclPtr& method : top.class_decl->methods) {
                    if (method) {
                        for (const StmtPtr& statement : method->body) {
                            scan_stmt_for_host_values(statement, order);
                        }
                    }
                }
                for (const FunctionDeclPtr& ctor : top.class_decl->ctors) {
                    if (ctor) {
                        for (const StmtPtr& statement : ctor->body) {
                            scan_stmt_for_host_values(statement, order);
                        }
                        for (const MemberInit& init : ctor->member_inits) {
                            scan_expr_for_host_values(init.value, order);
                        }
                    }
                }
                if (top.class_decl->dtor) {
                    for (const StmtPtr& statement : top.class_decl->dtor->body) {
                        scan_stmt_for_host_values(statement, order);
                    }
                }
            }
            break;
        default:
            break;
        }
    }

    for (const std::string& host_name : order) {
        const HostFunction* host = find_host_exact(host_name);
        if (!host) continue;
        FunctionDeclPtr decl;
        if (!make_host_value_wrapper(*host, decl)) return false;
        if (!validate_signature(*decl)) return false;
        const std::string key = function_key(*decl);
        if (entry_index_by_key_.find(key) != entry_index_by_key_.end()) {
            host_value_wrapper_by_name_[host_name] =
                entry_index_by_key_[key];
            continue;
        }
        FunctionEntry entry;
        entry.decl = decl;
        entry.key = key;
        entry.func_id = static_cast<std::uint64_t>(entries_.size()) + 1;
        entry.symbol_id = entry.func_id;
        host_value_wrapper_by_name_[host_name] = entries_.size();
        entry_index_by_key_[key] = entries_.size();
        entries_.push_back(std::move(entry));
    }
    return true;
}

bool Lowerer::validate_signature(const FunctionDecl& decl) {
    if (decl.return_type && decl.return_type->kind == TypeKind::Void) {
        if (decl.return_type->is_unsigned || decl.return_type->is_const) {
            return fail(decl.location,
                        "return type " + describe_type(decl.return_type) +
                            " of function '" + decl.name + "' is not supported by the "
                            "M0 RCIF lowering subset");
        }
    } else if (decl.return_type && decl.return_type->kind == TypeKind::Reference) {
        TypePtr target;
        if (!validate_reference_type(
                decl.return_type, decl.location,
                "return type " + describe_type(decl.return_type) +
                    " of function '" + decl.name + "'",
                target)) {
            return false;
        }
        // M4: an lvalue reference return to a never-completed named type is
        // an 8-byte address and lowers (the target layout is never touched).
        // An rvalue-reference return, however, is represented as a value
        // return of the target in the M0 backend ABI; a never-completed target
        // has no layout, so reject it here instead of emitting a module that
        // D37 verification/JIT/AOT would reject. (Rvalue-reference
        // parameters are fine: they are plain addresses.)
        if (decl.return_type->is_rvalue && target &&
            named_type_class(target->name, true) == TypeClass::Opaque) {
            return fail(decl.location,
                        "return type " + describe_type(decl.return_type) +
                            " of function '" + decl.name +
                            "' is an rvalue reference to a never-completed "
                            "type, which has no value layout and cannot be "
                            "returned by value in the M0 RCIF lowering subset");
        }
    } else {
        const TypeClass return_class = classify_type(decl.return_type);
        // Structs and nominal arrays have the by-value aggregate ABI. Plain
        // arrays remain storage-only, and nominal structs still have no ABI.
        const bool aggregate_value = return_class == TypeClass::Struct ||
                                     return_class == TypeClass::NominalArray;
        if (!is_scalar_value_type(decl.return_type) && !aggregate_value) {
            return fail(decl.location,
                        "return type " + describe_type(decl.return_type) +
                            " of function '" + decl.name +
                            "' is not a supported scalar, enum, nominal-scalar, "
                            "pointer, function, struct or nominal-array type in "
                            "the M0 RCIF lowering subset (plain array returns "
                            "have no ABI)");
        }
    }
    for (std::size_t i = 0; i < decl.params.size(); ++i) {
        const Param& param = decl.params[i];
        if (param.type && param.type->kind == TypeKind::Reference) {
            TypePtr target;
            if (!validate_reference_type(
                    param.type, param.location,
                    "parameter " + std::to_string(i + 1) + " ('" + param.name +
                        "') of function '" + decl.name + "'",
                    target)) {
                return false;
            }
            // The checker rejects reference-parameter defaults; keep the
            // lowerer's own guard so a hand-built Program cannot slip a
            // default into a reference binding.
            if (param.default_value) {
                return fail(param.location,
                            "parameter " + std::to_string(i + 1) + " ('" +
                                param.name + "') of function '" + decl.name +
                                "' is a reference parameter and cannot have a "
                                "default argument in the M0 RCIF lowering subset");
            }
        } else if (!is_scalar_value_type(param.type)) {
            const TypeClass param_class = classify_type(param.type);
            const bool aggregate_value = param_class == TypeClass::Struct ||
                                         param_class == TypeClass::NominalArray;
            if (!aggregate_value) {
                return fail(param.location,
                            "parameter " + std::to_string(i + 1) + " ('" +
                                param.name + "') of function '" + decl.name +
                                "' has type " + describe_type(param.type) +
                                ", which is not a supported scalar, enum, "
                                "nominal-scalar, pointer, function, struct or "
                                "nominal-array type in the M0 RCIF lowering "
                                "pass (plain array parameters have no ABI)");
            }
        }
    }
    return true;
}

std::uint64_t Lowerer::add_type(const std::string& key, rcif::TypeRecord record) {
    record.type_id = static_cast<std::uint64_t>(types_.size()) + 1;
    const std::uint64_t id = record.type_id;
    types_.add(std::move(record));
    type_ids_.emplace(key, id);
    return id;
}

std::uint64_t Lowerer::intern_void_type() {
    const std::string key = "V";
    auto found = type_ids_.find(key);
    if (found != type_ids_.end()) return found->second;

    rcif::TypeRecord record;
    record.kind = rcif::TypeKind::Void;
    return add_type(key, std::move(record));
}

std::uint64_t Lowerer::intern_scalar_type(const TypePtr& type) {
    if (!type || !is_supported_scalar_type(type)) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           "internal lowering error: type " + describe_type(type) +
                               " is not a supported scalar");
        failed_ = true;
        return 0;
    }

    const std::string key = "S:" + std::to_string(static_cast<int>(type->kind)) +
                            (type->is_unsigned ? ":u" : ":s") +
                            (type->is_const ? ":c" : ":n");
    auto found = type_ids_.find(key);
    if (found != type_ids_.end()) return found->second;

    rcif::TypeRecord record;
    rcif::TypeKind kind = rcif::TypeKind::Void;
    if (!to_rcif_scalar_kind(type->kind, kind)) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           "internal lowering error: unsupported scalar kind");
        failed_ = true;
        return 0;
    }
    record.kind = kind;
    if (type->is_const) record.flags |= rcif::kTypeFlagConst;
    if (type->is_unsigned && is_unsigned_capable(type->kind)) {
        record.flags |= rcif::kTypeFlagUnsigned;
    }
    return add_type(key, std::move(record));
}

std::uint64_t Lowerer::intern_signature_type(const TypePtr& type) {
    if (type && type->kind == TypeKind::Void) return intern_void_type();
    return intern_scalar_type(type);
}

std::uint64_t Lowerer::intern_pointer_type(std::uint64_t base_type_id) {
    return intern_pointer_type(base_type_id, false);
}

std::uint64_t Lowerer::intern_pointer_type(std::uint64_t base_type_id,
                                           bool is_const) {
    if (base_type_id == 0) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           "internal lowering error: pointer type has no base type");
        failed_ = true;
        return 0;
    }
    // The non-const key stays "P:<base>" so address-chain pointers keep their
    // existing deterministic ids. The pointer node's own const flag is part of
    // the type record and of the interning key.
    std::string key = "P:" + std::to_string(base_type_id);
    if (is_const) key += ":c";
    auto found = type_ids_.find(key);
    if (found != type_ids_.end()) return found->second;

    rcif::TypeRecord record;
    record.kind = rcif::TypeKind::Pointer;
    record.base_type_id = base_type_id;
    if (is_const) record.flags |= rcif::kTypeFlagConst;
    return add_type(key, std::move(record));
}

std::uint64_t Lowerer::intern_pointer_type(const TypePtr& pointer_type) {
    if (!pointer_type || pointer_type->kind != TypeKind::Pointer) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           "internal lowering error: missing pointer type");
        failed_ = true;
        return 0;
    }
    if (classify_pointer_type(pointer_type) != TypeClass::Pointer) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           "internal lowering error: pointer type " +
                               describe_type(pointer_type) +
                               " cannot be represented in TYPES");
        failed_ = true;
        return 0;
    }
    const std::uint64_t base_type_id = value_type_id(pointer_type->element);
    if (failed_) return 0;
    return intern_pointer_type(base_type_id, pointer_type->is_const);
}

bool Lowerer::validate_reference_type(const TypePtr& type,
                                      const SourceLocation& location,
                                      const std::string& context,
                                      TypePtr& target) {
    target.reset();
    if (!type || type->kind != TypeKind::Reference) {
        return fail(location, context + " is not a reference type");
    }
    const bool is_rvalue = type->is_rvalue;
    target = type->element;
    if (!target) {
        return fail(location,
                    context + " has no target type in the M0 RCIF lowering pass");
    }
    if (target->kind == TypeKind::Reference) {
        return fail(location,
                    context + " is a reference to a reference (" +
                        describe_type(type) +
                        "); reference folding must be resolved by the checker "
                        "before lowering");
    }
    if (target->kind == TypeKind::Void) {
        return fail(location,
                    context + " is a reference to void, which is not supported by "
                        "the M0 RCIF lowering subset");
    }
    if (target->kind == TypeKind::Function) {
        return fail(location,
                    context + " is a reference to a function type, which is not "
                        "supported by the M0 RCIF lowering subset (use a function "
                        "pointer)");
    }
    if (target->kind == TypeKind::Auto || target->kind == TypeKind::Null ||
        target->kind == TypeKind::Named) {
        return fail(location,
                    context + " has unresolved target type " +
                        describe_type(target) +
                        ", which is not supported by the M0 RCIF lowering subset");
    }
    TypeClass target_class = classify_type(target);
    // M4: a reference to a never-completed named type needs no target layout.
    // The checker permits it (function parameters/returns); the reference
    // itself is still an 8-byte address and the opaque target is interned as a
    // pointer target would be. No by-value use is introduced.
    if (target_class == TypeClass::Unsupported &&
        (target->kind == TypeKind::Struct || target->kind == TypeKind::Enum ||
         target->kind == TypeKind::Class || target->kind == TypeKind::Nominal) &&
        named_type_class(target->name, true) == TypeClass::Opaque) {
        target_class = TypeClass::Opaque;
    }
    if (target_class == TypeClass::NominalStruct) {
        return fail(location,
                    context + " is a reference to nominal-composite type " +
                        describe_type(target) +
                        ", which is not supported by the M0 RCIF lowering subset");
    }
    if (is_rvalue) {
        // M0 represents an rvalue reference by materializing the caller's
        // argument into a plain local slot and by returning the target value
        // directly. Scalar-like targets (including pointers), true Struct
        // targets and nominal arrays are copied this way: their aggregate
        // value can be stored into the hidden temporary and returned by value
        // through the existing aggregate STORE/ARG/CALL/RET paths. Plain
        // arrays and nominal-composite targets still have no value ABI.
        if (target_class != TypeClass::Scalar &&
            target_class != TypeClass::Enum &&
            target_class != TypeClass::NominalScalar &&
            target_class != TypeClass::Pointer &&
            target_class != TypeClass::Struct &&
            target_class != TypeClass::NominalArray &&
            target_class != TypeClass::Opaque) {
            return fail(location,
                        context + " has target type " + describe_type(target) +
                            ", which is not a representable rvalue-reference "
                            "target in the M0 RCIF lowering subset (rvalue "
                            "references are limited to scalar, enum, "
                            "nominal-scalar, pointer, struct, nominal-array "
                            "and opaque never-completed targets; plain arrays "
                            "and nominal-composite targets are rejected)");
        }
        return true;
    }
    if (target_class != TypeClass::Scalar &&
        target_class != TypeClass::Enum &&
        target_class != TypeClass::NominalScalar &&
        target_class != TypeClass::Pointer &&
        target_class != TypeClass::Struct &&
        target_class != TypeClass::Array &&
        target_class != TypeClass::NominalArray &&
        target_class != TypeClass::Opaque) {
        return fail(location,
                    context + " has target type " + describe_type(target) +
                        ", which is not a representable scalar, enum, "
                        "nominal-scalar, struct, fixed-array or pointer type in "
                        "the M0 RCIF lowering subset");
    }
    return true;
}

std::uint64_t Lowerer::intern_reference_type(const TypePtr& type) {
    TypePtr target;
    if (!validate_reference_type(type, SourceLocation{}, "reference type",
                                 target)) {
        return 0;
    }
    const std::uint64_t target_type_id = value_type_id(target);
    if (failed_) return 0;
    // Match the D17/format convention: const applies to the node it directly
    // prefixes, so `const int&` is Reference(base = const Int) with the
    // Reference record's own flags clear. The reference node's own const flag
    // (normally absent for checker-resolved T&) is preserved in the record and
    // in the interning key; the target's constness is carried by the target
    // record. Named targets now have a real const variant (D17 named pointee
    // const), so `const S&` and `S&` get distinct base records and therefore
    // distinct Reference/RvalueReference records and signatures.
    const bool reference_is_const = type->is_const;
    const bool reference_is_rvalue = type->is_rvalue;
    // RvalueReference records use a separate key namespace so a `T&` and a
    // `T&&` signature type never alias the same TYPES entry. The lvalue key
    // stays "R:<target>" to preserve existing type ids and ordering.
    std::string key =
        (reference_is_rvalue ? "Rr:" : "R:") + std::to_string(target_type_id);
    if (reference_is_const) key += ":c";
    auto found = type_ids_.find(key);
    if (found != type_ids_.end()) return found->second;

    rcif::TypeRecord record;
    record.kind = reference_is_rvalue ? rcif::TypeKind::RvalueReference
                                      : rcif::TypeKind::Reference;
    record.base_type_id = target_type_id;
    if (reference_is_const) record.flags |= rcif::kTypeFlagConst;
    return add_type(key, std::move(record));
}

bool Lowerer::is_reference_returning_call(const ExprPtr& expression) const {
    if (!expression || expression->kind != ExprKind::Call) return false;
    if (expression->indirect_call) {
        TypePtr function_type =
            expression->lhs ? expression->lhs->type : nullptr;
        if (function_type && function_type->kind == TypeKind::Pointer &&
            function_type->element &&
            function_type->element->kind == TypeKind::Function) {
            function_type = function_type->element;
        }
        return function_type && function_type->kind == TypeKind::Function &&
               function_type->element &&
               function_type->element->kind == TypeKind::Reference &&
               !function_type->element->is_rvalue;
    }
    return expression->callee && expression->callee->return_type &&
           expression->callee->return_type->kind == TypeKind::Reference &&
           !expression->callee->return_type->is_rvalue;
}

std::uint64_t Lowerer::intern_function_type(
    std::uint64_t return_type_id, const std::vector<std::uint64_t>& param_type_ids) {
    std::string key = "F:" + std::to_string(return_type_id) + ":";
    for (std::uint64_t param_id : param_type_ids) {
        key += std::to_string(param_id);
        key.push_back(',');
    }
    auto found = type_ids_.find(key);
    if (found != type_ids_.end()) return found->second;

    rcif::TypeRecord record;
    record.kind = rcif::TypeKind::Function;

    rcif::TypeItem return_item;
    return_item.role = rcif::TypeItemRole::Return;
    return_item.type_id = return_type_id;
    record.items.push_back(return_item);

    for (std::uint64_t param_id : param_type_ids) {
        rcif::TypeItem param_item;
        param_item.role = rcif::TypeItemRole::Parameter;
        param_item.type_id = param_id;
        // D17 TypeItem flags and default metadata stay zero. Parameter names
        // are deliberately left empty (name_ref 0) in this pass.
        record.items.push_back(param_item);
    }

    return add_type(key, std::move(record));
}

std::uint64_t Lowerer::string_id(const std::string& value) {
    std::uint32_t index = 0;
    if (strings_.find(value, index)) return index;
    return strings_.add(value);
}

std::uint64_t Lowerer::intern_i64_constant(const TypePtr& type, std::int64_t value) {
    const std::uint64_t type_id = constant_type_id(type);
    const std::string key = "I:" + std::to_string(type_id) + ":" + std::to_string(value);
    auto found = constant_ids_.find(key);
    if (found != constant_ids_.end()) return found->second;

    const std::uint64_t id = static_cast<std::uint64_t>(constants_.size());
    constants_.add(rcif::Constant::make_i64(id, type_id, value));
    constant_ids_.emplace(key, id);
    return id;
}

std::uint64_t Lowerer::intern_u64_constant(const TypePtr& type, std::uint64_t value) {
    const std::uint64_t type_id = constant_type_id(type);
    const std::string key = "U:" + std::to_string(type_id) + ":" + std::to_string(value);
    auto found = constant_ids_.find(key);
    if (found != constant_ids_.end()) return found->second;

    const std::uint64_t id = static_cast<std::uint64_t>(constants_.size());
    constants_.add(rcif::Constant::make_u64(id, type_id, value));
    constant_ids_.emplace(key, id);
    return id;
}

std::uint64_t Lowerer::intern_f64_constant(const TypePtr& type, double value) {
    const std::uint64_t type_id = constant_type_id(type);
    std::uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "double is not 64-bit");
    std::memcpy(&bits, &value, sizeof(bits));
    const std::string key = "D:" + std::to_string(type_id) + ":" + std::to_string(bits);
    auto found = constant_ids_.find(key);
    if (found != constant_ids_.end()) return found->second;

    const std::uint64_t id = static_cast<std::uint64_t>(constants_.size());
    constants_.add(rcif::Constant::make_f64(id, type_id, value));
    constant_ids_.emplace(key, id);
    return id;
}

std::uint64_t Lowerer::intern_null_constant(const TypePtr& type) {
    const std::uint64_t type_id = constant_type_id(type);
    if (failed_) return 0;
    const std::string key = "N:" + std::to_string(type_id);
    auto found = constant_ids_.find(key);
    if (found != constant_ids_.end()) return found->second;

    const std::uint64_t id = static_cast<std::uint64_t>(constants_.size());
    constants_.add(rcif::Constant::make_null(id, type_id));
    constant_ids_.emplace(key, id);
    return id;
}

bool Lowerer::emit_null_pointer_constant(const TypePtr& pointer_type,
                                         const SourceLocation& location) {
    if (!pointer_type || pointer_type->kind != TypeKind::Pointer ||
        classify_pointer_type(pointer_type) != TypeClass::Pointer) {
        return fail(location,
                    "a null pointer constant requires a representable pointer "
                    "type in the M0 RCIF lowering subset");
    }
    const std::uint64_t type_id = value_type_id(pointer_type);
    if (failed_) return false;
    const std::uint64_t constant_id = intern_null_constant(pointer_type);
    if (failed_) return false;
    emit(rcif::Opcode::Const, type_id,
         {rcif::Operand::const_id(constant_id)});
    return !failed_;
}

bool Lowerer::emit_zero_constant(const TypePtr& type, const SourceLocation& location) {
    if (!is_scalar_value_type(type)) {
        return fail(location,
                    "zero initialization of type " + describe_type(type) +
                        " is not supported by the M0 RCIF lowering subset");
    }
    if (type && type->kind == TypeKind::Pointer) {
        // Pointer values are 8-byte scalar-like values; zero is the null
        // pointer constant emitted with the pointer type (D17 Const of a
        // Constant::Null).
        return emit_null_pointer_constant(type, location);
    }
    if (type && type->kind == TypeKind::Function) {
        // The empty function value (no selected callee). M0's interpreter
        // default for a function-valued object has no callee; D17 has no
        // dedicated function-null constant, so the empty function value is a
        // Constant::Null typed as the Function record.
        const std::uint64_t type_id = value_type_id(type);
        if (failed_) return false;
        const std::uint64_t constant_id = intern_null_constant(type);
        if (failed_) return false;
        emit(rcif::Opcode::Const, type_id,
             {rcif::Operand::const_id(constant_id)});
        return !failed_;
    }
    if (classify_type(type) == TypeClass::NominalPointer) {
        // A nominal over pointer-to-function is an 8-byte pointer value; its
        // zero is a null constant typed as the nominal record.
        const std::uint64_t type_id = value_type_id(type);
        if (failed_) return false;
        const std::uint64_t constant_id = intern_null_constant(type);
        if (failed_) return false;
        emit(rcif::Opcode::Const, type_id,
             {rcif::Operand::const_id(constant_id)});
        return !failed_;
    }
    const TypePtr storage = storage_scalar_type(type);
    if (!storage) {
        return fail(location,
                    "zero initialization of type " + describe_type(type) +
                        " has no supported scalar representation");
    }
    std::uint64_t constant_id = 0;
    if (storage->kind == TypeKind::Float || storage->kind == TypeKind::Double) {
        constant_id = intern_f64_constant(type, 0.0);
    } else if (is_unsigned_capable(storage->kind) && storage->is_unsigned) {
        constant_id = intern_u64_constant(type, 0);
    } else {
        constant_id = intern_i64_constant(type, 0);
    }
    if (failed_) return false;
    emit(rcif::Opcode::Const, value_type_id(type),
         {rcif::Operand::const_id(constant_id)});
    return !failed_;
}

bool Lowerer::emit_temp_store(std::uint64_t slot, const TypePtr& type) {
    const std::uint64_t type_id = value_type_id(type);
    if (failed_) return false;
    const std::uint64_t pointer_type_id = intern_pointer_type(type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, pointer_type_id,
         {rcif::Operand::immediate(slot)});
    emit(rcif::Opcode::Store, 0);
    return !failed_;
}

bool Lowerer::emit_temp_load(std::uint64_t slot, const TypePtr& type) {
    const std::uint64_t type_id = value_type_id(type);
    if (failed_) return false;
    if (is_scalar_value_type(type)) {
        emit(rcif::Opcode::Local, type_id,
             {rcif::Operand::immediate(slot)});
        return !failed_;
    }
    const std::uint64_t pointer_type_id = intern_pointer_type(type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, pointer_type_id,
         {rcif::Operand::immediate(slot)});
    emit(rcif::Opcode::Load, type_id);
    return !failed_;
}

bool Lowerer::emit_numeric_one(const TypePtr& type,
                               const SourceLocation& location) {
    if (!is_supported_scalar_type(type) ||
        (type->kind == TypeKind::Bool)) {
        return fail(location,
                    "numeric update requires a supported numeric scalar type, "
                    "got " + describe_type(type));
    }
    std::uint64_t constant_id = 0;
    if (type->kind == TypeKind::Float || type->kind == TypeKind::Double) {
        constant_id = intern_f64_constant(type, 1.0);
    } else if (is_unsigned_capable(type->kind) && type->is_unsigned) {
        constant_id = intern_u64_constant(type, 1);
    } else {
        constant_id = intern_i64_constant(type, 1);
    }
    if (failed_) return false;
    emit(rcif::Opcode::Const, intern_scalar_type(type),
         {rcif::Operand::const_id(constant_id)});
    return !failed_;
}

bool Lowerer::convert_numeric_to_target(const TypePtr& from, const TypePtr& to,
                                        const SourceLocation& location) {
    if (!from || !to) {
        return fail(location,
                    "cannot convert a numeric update result without both types");
    }
    if (to->kind == TypeKind::Enum) {
        if (!is_integral_scalar(from) || from->kind == TypeKind::Bool) {
            return fail(location,
                        "cannot convert numeric update result " +
                            describe_type(from) + " to " + describe_type(to));
        }
        // The checker's common type for an enum is int, and an enum object is
        // written back through an explicit target-typed CAST (there is no
        // implicit int -> enum conversion in the type system).
        const std::uint64_t target_type_id = value_type_id(to);
        if (failed_) return false;
        emit(rcif::Opcode::Cast, target_type_id);
        return !failed_;
    }
    return convert_to(from, to, location);
}

bool Lowerer::emit_null_aggregate_value(const TypePtr& type,
                                        const SourceLocation& location) {
    if (!is_aggregate_value_type(type)) {
        return fail(location,
                    "null aggregate zeroing is only representable for a struct, "
                    "nominal-struct or nominal-array value, got " +
                        describe_type(type));
    }
    const std::uint64_t slot = local_count_;
    ++local_count_;
    AddressRoot root;
    root.is_global = false;
    root.slot = slot;
    root.type = type;
    if (!emit_zero_aggregate(root, type, {}, location)) return false;
    return emit_temp_load(slot, type);
}

const HostFunction* Lowerer::find_host(const std::string& name) const {
    for (const HostFunction& host : hosts_) {
        if (host.name == name) return &host;
    }
    return nullptr;
}

const HostFunction* Lowerer::find_host_call(const std::string& name) const {
    std::string prefix;
    if (current_entry_ && current_entry_->decl) {
        prefix = current_entry_->decl->namespace_prefix;
    }
    // Match Checker::namespace_prefixes(): the full namespace, then each
    // enclosing prefix, then the empty prefix.
    while (true) {
        const std::string candidate =
            prefix.empty() ? name : prefix + "::" + name;
        if (const HostFunction* host = find_host(candidate)) return host;
        if (prefix.empty()) break;
        const std::size_t cut = prefix.rfind("::");
        prefix = cut == std::string::npos ? std::string()
                                          : prefix.substr(0, cut);
    }
    return nullptr;
}

bool Lowerer::ensure_host_import(const HostFunction& host,
                                 std::uint64_t& import_id) {
    auto found = host_import_by_name_.find(host.name);
    if (found != host_import_by_name_.end()) {
        import_id = host_imports_[found->second].import_id;
        return true;
    }

    TypePtr return_type = host.return_type;
    std::uint64_t return_type_id = 0;
    if (!return_type) {
        return fail(SourceLocation{},
                    "host function '" + host.name +
                        "' has no return type in the M0 RCIF lowering pass");
    }
    if (return_type->kind == TypeKind::Void) {
        return_type_id = intern_void_type();
    } else {
        const TypeClass return_class = classify_type(return_type);
        if (return_class != TypeClass::Scalar &&
            return_class != TypeClass::Enum &&
            return_class != TypeClass::NominalScalar &&
            return_class != TypeClass::Pointer) {
            return fail(SourceLocation{},
                        "host function '" + host.name +
                            "' has unsupported return type " +
                            describe_type(return_type) +
                            " in the M0 RCIF lowering pass");
        }
        return_type_id = value_type_id(return_type);
        if (failed_) return false;
    }

    std::vector<std::uint64_t> param_type_ids;
    param_type_ids.reserve(host.param_types.size());
    for (std::size_t i = 0; i < host.param_types.size(); ++i) {
        const TypePtr& param = host.param_types[i];
        if (!param) {
            return fail(SourceLocation{},
                        "host function '" + host.name + "' parameter " +
                            std::to_string(i + 1) +
                            " has no type in the M0 RCIF lowering pass");
        }
        if (param->kind == TypeKind::Reference) {
            TypePtr target;
            if (!validate_reference_type(
                    param, SourceLocation{},
                    "parameter " + std::to_string(i + 1) + " of host function '" +
                        host.name + "'",
                    target)) {
                return false;
            }
            const std::uint64_t param_type_id = value_type_id(param);
            if (failed_) return false;
            param_type_ids.push_back(param_type_id);
            continue;
        }
        const TypeClass param_class = classify_type(param);
        if (param_class != TypeClass::Scalar &&
            param_class != TypeClass::Enum &&
            param_class != TypeClass::NominalScalar &&
            param_class != TypeClass::Pointer) {
            return fail(SourceLocation{},
                        "host function '" + host.name + "' parameter " +
                            std::to_string(i + 1) + " has unsupported type " +
                            describe_type(param) +
                            " in the M0 RCIF lowering pass");
        }
        const std::uint64_t param_type_id = value_type_id(param);
        if (failed_) return false;
        param_type_ids.push_back(param_type_id);
    }

    const std::uint64_t signature_ref =
        intern_function_type(return_type_id, param_type_ids);
    if (failed_) return false;
    const std::uint64_t name_ref = string_id(host.name);
    const std::uint64_t provider_ref = string_id("host");
    if (failed_) return false;

    HostImportEntry entry;
    entry.name = host.name;
    entry.import_id = static_cast<std::uint64_t>(host_imports_.size()) + 1;
    entry.name_ref = name_ref;
    entry.provider_ref = provider_ref;
    entry.signature_ref = signature_ref;
    host_import_by_name_[host.name] = host_imports_.size();
    host_imports_.push_back(entry);

    rcif::Import record;
    record.import_id = entry.import_id;
    record.name_ref = entry.name_ref;
    record.provider_ref = entry.provider_ref;
    // D17 leaves Import.kind and Import.flags unspecified. This pass uses
    // kind=0 (an ordinary host/native function import) and flags=0 for every
    // host import; the provider string "host" identifies the boundary.
    record.kind = 0;
    record.signature_ref = entry.signature_ref;
    record.flags = 0;
    imports_.add(record);

    import_id = entry.import_id;
    return true;
}

bool Lowerer::compute_sizeof_type(const TypePtr& type,
                                  const SourceLocation& location,
                                  std::int64_t& size) {
    std::vector<std::string> stack;
    std::int64_t align = 1;
    return compute_sizeof_type_impl(type, location, size, align, stack);
}

bool Lowerer::compute_sizeof_type_impl(const TypePtr& type,
                                       const SourceLocation& location,
                                       std::int64_t& size, std::int64_t& align,
                                       std::vector<std::string>& stack) {
    if (!type) {
        return fail(location, "sizeof operand has no resolved type");
    }
    const auto align_up = [](std::int64_t value, std::int64_t alignment) {
        if (alignment <= 1) return value;
        const std::int64_t remainder = value % alignment;
        return remainder == 0 ? value : value + (alignment - remainder);
    };
    switch (type->kind) {
    case TypeKind::Void:
        return fail(location, "sizeof(void) is not valid in the M0 RCIF lowering pass");
    case TypeKind::Bool:
    case TypeKind::Char:
        size = 1;
        align = 1;
        return true;
    case TypeKind::Short:
        size = 2;
        align = 2;
        return true;
    case TypeKind::Int:
    case TypeKind::Float:
        size = 4;
        align = 4;
        return true;
    case TypeKind::Long:
    case TypeKind::Double:
        size = 8;
        align = 8;
        return true;
    case TypeKind::Enum: {
        auto found = named_types_.find(type->name);
        if (found == named_types_.end() || !found->second.complete ||
            !type->is_complete) {
            return fail(location,
                        "sizeof of incomplete or unknown enum type " +
                            describe_type(type) +
                            " is not supported by the M0 RCIF lowering pass");
        }
        size = 4;
        align = 4;
        return true;
    }
    case TypeKind::Pointer:
        // Pointer size is independent of the pointee. This deliberately
        // includes pointers to function types, which the checker accepts for
        // sizeof even though function values themselves stay unsupported.
        if (!type->element) {
            return fail(location,
                        "sizeof of a pointer with no pointee type in the M0 "
                        "RCIF lowering pass");
        }
        if (type->element->kind == TypeKind::Reference) {
            return fail(location,
                        "sizeof of a pointer to a reference type is not "
                        "supported by the M0 RCIF lowering pass");
        }
        size = 8;
        align = 8;
        return true;
    case TypeKind::Reference: {
        if (type->is_rvalue) {
            return fail(location,
                        "sizeof of an rvalue reference type " +
                            describe_type(type) +
                            " is not supported by the M0 RCIF lowering pass");
        }
        TypePtr target;
        if (!validate_reference_type(type, location,
                                     "sizeof reference operand", target)) {
            return false;
        }
        size = 8;
        align = 8;
        return true;
    }
    case TypeKind::Array: {
        if (type->array_size < 0) {
            return fail(location,
                        "sizeof of an array with unknown length (" +
                            describe_type(type) +
                            ") is not supported by the M0 RCIF lowering pass");
        }
        if (!type->element) {
            return fail(location,
                        "sizeof of an array with no element type in the M0 RCIF "
                        "lowering pass");
        }
        if (type->element->kind == TypeKind::Reference) {
            return fail(location,
                        "sizeof of an array of references is not supported by "
                        "the M0 RCIF lowering pass");
        }
        if (type->element->kind == TypeKind::Array) {
            return fail(location,
                        "sizeof of a multi-dimensional array type " +
                            describe_type(type) +
                            " is not supported by the M0 RCIF lowering pass");
        }
        std::int64_t element_size = 0;
        std::int64_t element_align = 1;
        if (!compute_sizeof_type_impl(type->element, location, element_size,
                                      element_align, stack)) {
            return false;
        }
        if (element_size > 0 &&
            type->array_size >
                std::numeric_limits<std::int64_t>::max() / element_size) {
            return fail(location,
                        "sizeof of array type " + describe_type(type) +
                            " overflows in the M0 RCIF lowering pass");
        }
        size = type->array_size * element_size;
        align = element_align;
        return true;
    }
    case TypeKind::Class: {
        const ClassDecl* class_decl = class_decl_by_name(type->name);
        if (!class_decl) {
            return fail(location,
                        "sizeof of incomplete or unknown class type " +
                            describe_type(type) +
                            " is not supported by the M0 RCIF lowering pass");
        }
        // Materialized vtables: a virtual-layout class has a hidden vptr field in
        // its D17 record, but checker-visible sizeof stays the checker class size
        // (the AST interpreter's sizeof) so virtual programs keep cross-path
        // parity. M1D-B2b class arrays are laid out by the D17 array record
        // using the physical class record (hidden vptr included) as their
        // ADDR_ELEM stride; sizeof(C[N]) remains the checker-visible logical
        // size * count and is not used as the element stride.
        if (class_has_virtual_layout(type->name)) {
            size = class_decl->size;
            align = class_decl->align;
            return true;
        }
        const std::string key = "C:" + type->name;
        if (std::find(stack.begin(), stack.end(), key) != stack.end()) {
            return fail(location,
                        "sizeof of class type " + describe_type(type) +
                            " requires a recursive by-value layout, which is not "
                            "supported by the M0 RCIF lowering pass");
        }
        stack.push_back(key);
        const std::vector<Field>* class_fields_ptr = fields_for_type(type);
        if (!class_fields_ptr) {
            stack.pop_back();
            return fail(location,
                        "sizeof of class type " + describe_type(type) +
                            " has no flattened M1D-A field layout");
        }
        if (class_fields_ptr->empty()) {
            size = 1;
            align = 1;
            stack.pop_back();
            return true;
        }
        std::int64_t offset = 0;
        std::int64_t max_align = 1;
        for (const Field& field : *class_fields_ptr) {
            const TypePtr storage = field_storage_type(type, field.type);
            std::int64_t field_size = 0;
            std::int64_t field_align = 1;
            if (!compute_sizeof_type_impl(storage, location, field_size,
                                          field_align, stack)) {
                stack.pop_back();
                return false;
            }
            offset = align_up(offset, field_align);
            offset += field_size;
            if (field_align > max_align) max_align = field_align;
        }
        size = align_up(offset, max_align);
        align = max_align;
        stack.pop_back();
        return true;
    }
    case TypeKind::Struct: {
        auto found = named_types_.find(type->name);
        if (found == named_types_.end() || !found->second.complete ||
            !found->second.struct_decl) {
            return fail(location,
                        "sizeof of incomplete or unknown struct type " +
                            describe_type(type) +
                            " is not supported by the M0 RCIF lowering pass");
        }
        const StructDecl* decl = found->second.struct_decl.get();
        if (decl->size > 0) {
            // The checker owns the source layout, including the base size and
            // the empty-base EBO rule for struct inheritance. The D17 record
            // for the same type carries synthetic padding items whose size is
            // chosen to match this value (build_struct_layouts).
            size = decl->size;
            align = decl->align > 0 ? decl->align : 1;
            return true;
        }
        // Synthetic lowerer-owned struct types (for example `$typeinfo`) have
        // no checker layout; lay those out from their field list.
        const std::string key = "S:" + type->name;
        if (std::find(stack.begin(), stack.end(), key) != stack.end()) {
            return fail(location,
                        "sizeof of struct type " + describe_type(type) +
                            " requires a recursive by-value layout, which is not "
                            "supported by the M0 RCIF lowering pass");
        }
        stack.push_back(key);
        if (decl->fields.empty()) {
            // M0 empty-record layout: size 1, alignment 1.
            size = 1;
            align = 1;
            stack.pop_back();
            return true;
        }
        std::int64_t offset = 0;
        std::int64_t max_align = 1;
        for (const Field& field : decl->fields) {
            std::int64_t field_size = 0;
            std::int64_t field_align = 1;
            if (!compute_sizeof_type_impl(field.type, location, field_size,
                                          field_align, stack)) {
                stack.pop_back();
                return false;
            }
            offset = align_up(offset, field_align);
            offset += field_size;
            if (field_align > max_align) max_align = field_align;
        }
        size = align_up(offset, max_align);
        align = max_align;
        stack.pop_back();
        return true;
    }
    case TypeKind::Nominal: {
        TypePtr underlying;
        auto found = named_types_.find(type->name);
        if (found != named_types_.end()) {
            if (!found->second.complete || !found->second.type_decl) {
                return fail(location,
                            "sizeof of incomplete nominal type " +
                                describe_type(type) +
                                " is not supported by the M0 RCIF lowering "
                                "pass");
            }
            underlying = found->second.type_decl->underlying;
        } else if (type->is_complete) {
            underlying = type->element;
        }
        if (!underlying) {
            return fail(location,
                        "sizeof of nominal type " + describe_type(type) +
                            " has no resolvable underlying type in the M0 RCIF "
                            "lowering pass");
        }
        if (underlying->kind == TypeKind::Reference) {
            return fail(location,
                        "sizeof of nominal type " + describe_type(type) +
                            " with a reference underlying type is not supported "
                            "by the M0 RCIF lowering pass");
        }
        const std::string key = "N:" + type->name;
        if (std::find(stack.begin(), stack.end(), key) != stack.end()) {
            return fail(location,
                        "sizeof of nominal type " + describe_type(type) +
                            " contains a recursive by-value definition, which "
                            "is not supported by the M0 RCIF lowering pass");
        }
        stack.push_back(key);
        const bool ok = compute_sizeof_type_impl(underlying, location, size,
                                                 align, stack);
        stack.pop_back();
        return ok;
    }
    case TypeKind::Function:
        return fail(location,
                    "sizeof of a function value type is not valid; use a "
                    "function pointer in the M0 RCIF lowering pass");
    case TypeKind::Null:
    case TypeKind::Named:
    case TypeKind::Auto:
        return fail(location,
                    "sizeof of type " + describe_type(type) +
                        " is not supported by the M0 RCIF lowering pass");
    }
    return fail(location,
                "sizeof of type " + describe_type(type) +
                    " is not supported by the M0 RCIF lowering pass");
}

bool Lowerer::compute_countof_type(const TypePtr& type,
                                   const SourceLocation& location,
                                   std::int64_t& count) {
    if (!type) {
        return fail(location, "countof operand has no resolved type");
    }
    // A reference type is an 8-byte address scalar for count purposes; the
    // shared sizeof walk rejects rvalue references, so answer that staged-by-
    // sizeof form directly (rvalue references are ordinary reference types in
    // the checker and alignof/countof follow the reference rule).
    if (type->kind == TypeKind::Reference && type->is_rvalue) {
        if (!type->element) {
            return fail(location,
                        "countof of an rvalue reference with no target type in "
                        "the M0 RCIF lowering pass");
        }
        count = 1;
        return true;
    }
    // A nominal over a fixed array is the aggregate array value type; count
    // its underlying array's outermost dimension.
    TypePtr array = type;
    int guard = 0;
    while (array && array->kind == TypeKind::Nominal && array->element &&
           ++guard < 64) {
        array = array->element;
    }
    if (array && array->kind == TypeKind::Array) {
        if (array->array_size < 0) {
            return fail(location,
                        "countof of an array with unknown length (" +
                            describe_type(type) +
                            ") is not supported by the M0 RCIF lowering pass");
        }
    } else {
        array.reset();
    }
    // Validate the operand exactly like sizeof (void/function values,
    // incomplete or unsupported types have no object layout).
    std::int64_t size = 0;
    if (!compute_sizeof_type(type, location, size)) return false;
    count = array ? array->array_size : 1;
    return true;
}

bool Lowerer::compute_alignof_type(const TypePtr& type,
                                   const SourceLocation& location,
                                   std::int64_t& alignment) {
    if (!type) {
        return fail(location, "alignof operand has no resolved type");
    }
    // Reference types (including the rvalue-reference spelling the shared
    // sizeof walk rejects) align like a pointer. The checker has already
    // rejected reference-to-void/function forms.
    if (type->kind == TypeKind::Reference && type->is_rvalue) {
        if (!type->element) {
            return fail(location,
                        "alignof of an rvalue reference with no target type in "
                        "the M0 RCIF lowering pass");
        }
        alignment = 8;
        return true;
    }
    std::vector<std::string> stack;
    std::int64_t size = 0;
    alignment = 1;
    if (!compute_sizeof_type_impl(type, location, size, alignment, stack)) {
        return false;
    }
    if (alignment < 1) alignment = 1;
    return true;
}

bool Lowerer::is_foldable_global_initializer(const ExprPtr& expression) {
    if (!expression) return false;
    switch (expression->kind) {
    case ExprKind::IntLiteral:
        return is_supported_scalar_type(expression->type) &&
               expression->type->kind != TypeKind::Bool &&
               expression->type->kind != TypeKind::Float &&
               expression->type->kind != TypeKind::Double;
    case ExprKind::CharLiteral:
        return is_supported_scalar_type(expression->type) &&
               expression->type->kind == TypeKind::Char;
    case ExprKind::BoolLiteral:
        return is_supported_scalar_type(expression->type) &&
               expression->type->kind == TypeKind::Bool;
    case ExprKind::FloatLiteral:
        return is_supported_scalar_type(expression->type) &&
               (expression->type->kind == TypeKind::Float ||
                expression->type->kind == TypeKind::Double);
    case ExprKind::Sizeof:
        // fold_global_initializer() recomputes the M0 layout size and reports
        // a genuinely unsupported sizeof operand.
        return expression->target_type != nullptr ||
               (expression->lhs && expression->lhs->type != nullptr);
    case ExprKind::Countof:
    case ExprKind::Alignof:
        // Compile-time queries: the operand is never lowered or evaluated.
        return expression->target_type != nullptr ||
               (expression->lhs && expression->lhs->type != nullptr);
    case ExprKind::Name: {
        const std::string& key = expression->resolved_name.empty()
                                     ? expression->name
                                     : expression->resolved_name;
        return enum_constant_values_.count(key) != 0 &&
               classify_type(expression->type) == TypeClass::Enum;
    }
    case ExprKind::Unary: {
        if (expression->op != "+" && expression->op != "-" &&
            expression->op != "!" && expression->op != "~") {
            return false;
        }
        return is_foldable_global_initializer(expression->lhs);
    }
    default:
        return false;
    }
}

bool Lowerer::fold_global_initializer(const ExprPtr& expression,
                                      const std::string& global_name,
                                      FoldedConstant& out) {
    if (!expression) {
        return fail(SourceLocation{},
                    "global variable '" + global_name +
                        "' has a missing initializer expression");
    }

    switch (expression->kind) {
    case ExprKind::IntLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind == TypeKind::Bool ||
            expression->type->kind == TypeKind::Float ||
            expression->type->kind == TypeKind::Double) {
            return fail(expression->location,
                        "integer literal initializer of global '" + global_name +
                            "' has unsupported type " +
                            describe_type(expression->type));
        }
        out = FoldedConstant{};
        out.type = expression->type;
        out.bits = normalize_integer_bits(
            static_cast<std::uint64_t>(expression->int_value), expression->type);
        return true;
    }
    case ExprKind::CharLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind != TypeKind::Char) {
            return fail(expression->location,
                        "character literal initializer of global '" + global_name +
                            "' has unsupported type " +
                            describe_type(expression->type));
        }
        out = FoldedConstant{};
        out.type = expression->type;
        out.bits = normalize_integer_bits(
            static_cast<std::uint64_t>(expression->int_value), expression->type);
        return true;
    }
    case ExprKind::BoolLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind != TypeKind::Bool) {
            return fail(expression->location,
                        "boolean literal initializer of global '" + global_name +
                            "' has unsupported type " +
                            describe_type(expression->type));
        }
        out = FoldedConstant{};
        out.type = expression->type;
        out.bits = expression->bool_value ? 1 : 0;
        return true;
    }
    case ExprKind::FloatLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            (expression->type->kind != TypeKind::Float &&
             expression->type->kind != TypeKind::Double)) {
            return fail(expression->location,
                        "floating literal initializer of global '" + global_name +
                            "' has unsupported type " +
                            describe_type(expression->type));
        }
        out = FoldedConstant{};
        out.type = expression->type;
        out.is_float = true;
        out.value = expression->float_value;
        return true;
    }
    case ExprKind::Sizeof: {
        TypePtr operand_type =
            expression->target_type
                ? expression->target_type
                : (expression->lhs ? expression->lhs->type : nullptr);
        if (!operand_type) {
            return fail(expression->location,
                        "sizeof initializer of global '" + global_name +
                            "' has no resolved operand type");
        }
        std::int64_t size = 0;
        if (!compute_sizeof_type(operand_type, expression->location, size)) {
            return false;
        }
        if (!is_supported_scalar_type(expression->type)) {
            return fail(expression->location,
                        "sizeof initializer of global '" + global_name +
                            "' has unsupported result type " +
                            describe_type(expression->type));
        }
        out = FoldedConstant{};
        out.type = expression->type;
        if (expression->type->kind == TypeKind::Float ||
            expression->type->kind == TypeKind::Double) {
            out.is_float = true;
            out.value = static_cast<double>(size);
        } else {
            out.bits = static_cast<std::uint64_t>(size);
        }
        return true;
    }
    case ExprKind::Countof:
    case ExprKind::Alignof: {
        TypePtr operand_type =
            expression->target_type
                ? expression->target_type
                : (expression->lhs ? expression->lhs->type : nullptr);
        if (!operand_type) {
            return fail(expression->location,
                        std::string(expression->kind == ExprKind::Countof
                                        ? "countof"
                                        : "alignof") +
                            " initializer of global '" + global_name +
                            "' has no resolved operand type");
        }
        std::int64_t value = 0;
        const bool ok =
            expression->kind == ExprKind::Countof
                ? compute_countof_type(operand_type, expression->location, value)
                : compute_alignof_type(operand_type, expression->location, value);
        if (!ok) return false;
        if (!is_supported_scalar_type(expression->type)) {
            return fail(expression->location,
                        std::string(expression->kind == ExprKind::Countof
                                        ? "countof"
                                        : "alignof") +
                            " initializer of global '" + global_name +
                            "' has unsupported result type " +
                            describe_type(expression->type));
        }
        out = FoldedConstant{};
        out.type = expression->type;
        if (expression->type->kind == TypeKind::Float ||
            expression->type->kind == TypeKind::Double) {
            out.is_float = true;
            out.value = static_cast<double>(value);
        } else {
            out.bits = static_cast<std::uint64_t>(value);
        }
        return true;
    }
    case ExprKind::Name: {
        const std::string& key = expression->resolved_name.empty()
                                     ? expression->name
                                     : expression->resolved_name;
        auto found = enum_constant_values_.find(key);
        if (found == enum_constant_values_.end() ||
            classify_type(expression->type) != TypeClass::Enum) {
            return fail(expression->location,
                        "initializer of global '" + global_name + "' is not in the "
                        "supported compile-time constant subset of the M0 RCIF "
                        "lowering pass (scalar literals, enum constants and unary "
                        "+, -, !, ~)");
        }
        out = FoldedConstant{};
        out.type = expression->type;
        out.bits = normalize_integer_bits(
            static_cast<std::uint64_t>(found->second), makeScalar(TypeKind::Int));
        return true;
    }
    case ExprKind::Unary: {
        const std::string& op = expression->op;
        if (op != "+" && op != "-" && op != "!" && op != "~") {
            return fail(expression->location,
                        "unary operator '" + op + "' in the initializer of global '" +
                            global_name +
                            "' is not supported by the M0 RCIF lowering subset");
        }
        FoldedConstant operand;
        if (!fold_global_initializer(expression->lhs, global_name, operand)) {
            return false;
        }
        if (!is_scalar_value_type(expression->type) ||
            !is_scalar_value_type(operand.type)) {
            return fail(expression->location,
                        "unary operator '" + op + "' in the initializer of global '" +
                            global_name + "' has an unsupported type");
        }

        if (op == "!") {
            if (operand.type->kind != TypeKind::Bool ||
                operand.is_float || expression->type->kind != TypeKind::Bool) {
                return fail(expression->location,
                            "logical not in the initializer of global '" +
                                global_name + "' requires a bool operand");
            }
            out = FoldedConstant{};
            out.type = expression->type;
            out.bits = operand.bits == 0 ? 1 : 0;
            return true;
        }

        if (expression->type->kind == TypeKind::Float ||
            expression->type->kind == TypeKind::Double) {
            if (!operand.is_float) {
                return fail(expression->location,
                            "floating unary operator '" + op +
                                "' in the initializer of global '" + global_name +
                                "' has a non-floating operand");
            }
            out = FoldedConstant{};
            out.type = expression->type;
            out.is_float = true;
            out.value = op == "-" ? -operand.value : operand.value;
            return true;
        }

        if (operand.is_float) {
            return fail(expression->location,
                        "integer unary operator '" + op +
                            "' in the initializer of global '" + global_name +
                            "' has a floating operand");
        }
        out = FoldedConstant{};
        out.type = expression->type;
        std::uint64_t bits = normalize_integer_bits(operand.bits, expression->type);
        if (op == "-") {
            bits = normalize_integer_bits(0 - bits, expression->type);
        } else if (op == "~") {
            bits = normalize_integer_bits(~bits, expression->type);
        }
        out.bits = bits;
        return true;
    }
    default:
        return fail(expression->location,
                    "initializer of global '" + global_name +
                        "' is not in the supported compile-time constant subset of the "
                        "M0 RCIF lowering pass (scalar literals and unary +, -, !, ~)");
    }
}

bool Lowerer::emit_global_initializer_constant(const FoldedConstant& value,
                                               const TypePtr& target,
                                               const SourceLocation& location,
                                               std::uint64_t& constant_id) {
    const TypeClass value_class = classify_type(value.type);
    const TypeClass target_class = classify_type(target);
    if ((value_class != TypeClass::Scalar && value_class != TypeClass::Enum) ||
        (target_class != TypeClass::Scalar && target_class != TypeClass::Enum &&
         target_class != TypeClass::NominalScalar)) {
        return fail(location,
                    "global initializer conversion from " +
                        describe_type(value.type) + " to " + describe_type(target) +
                        " is not supported by the M0 RCIF lowering subset");
    }
    if (target_class == TypeClass::NominalScalar) {
        return fail(location,
                    "global initializer of nominal type " +
                        describe_type(target) +
                        " is not supported (a nominal global initializer would "
                        "require a cast expression)");
    }
    if (target_class == TypeClass::Enum) {
        if (value.is_float || value_class != TypeClass::Enum ||
            !same_value_type(value.type, target)) {
            return fail(location,
                        "global initializer of enum type " + describe_type(target) +
                            " requires an enum constant of the same enum in the M0 "
                            "RCIF lowering subset");
        }
        const std::uint64_t bits =
            normalize_integer_bits(value.bits, makeScalar(TypeKind::Int));
        constant_id =
            intern_i64_constant(target, static_cast<std::int64_t>(bits));
        return !failed_;
    }

    if (target->kind == TypeKind::Bool) {
        if (value.is_float || value.type->kind != TypeKind::Bool) {
            return fail(location,
                        "global initializer of type bool requires a bool constant in "
                        "the M0 RCIF lowering subset");
        }
        constant_id = intern_i64_constant(target, value.bits != 0 ? 1 : 0);
        return !failed_;
    }

    if (target->kind == TypeKind::Float || target->kind == TypeKind::Double) {
        const double converted = value.is_float
                                     ? value.value
                                     : integer_constant_as_double(value);
        constant_id = intern_f64_constant(target, converted);
        return !failed_;
    }

    // Integer target: the checker only allows implicit scalar conversions, so
    // a floating constant cannot reach this point.
    if (value.is_float) {
        return fail(location,
                    "floating constant cannot initialize integer global of type " +
                        describe_type(target) + " in the M0 RCIF lowering subset");
    }
    const std::uint64_t converted = normalize_integer_bits(value.bits, target);
    if (target->is_unsigned && is_unsigned_capable(target->kind)) {
        constant_id = intern_u64_constant(target, converted);
    } else {
        constant_id = intern_i64_constant(target,
                                          static_cast<std::int64_t>(converted));
    }
    return !failed_;
}

bool Lowerer::build_tables() {
    // Phase 1: scalar/void types used by signatures, in function order.
    // Enum/nominal-scalar signature types are filled in after Phase 2 because
    // they require named type records.
    for (FunctionEntry& entry : entries_) {
        entry.return_type = entry.decl->return_type;
        entry.return_type_id =
            (entry.return_type && entry.return_type->kind == TypeKind::Void)
                ? intern_void_type()
                : (is_supported_scalar_type(entry.return_type)
                       ? intern_scalar_type(entry.return_type)
                       : 0);
        entry.param_types.clear();
        entry.param_type_ids.clear();
        for (const Param& param : entry.decl->params) {
            entry.param_types.push_back(param.type);
            entry.param_type_ids.push_back(
                is_supported_scalar_type(param.type) ? intern_scalar_type(param.type)
                                                     : 0);
        }
        if (failed_) return false;
    }

    // Function symbol names, then global symbol names, keep their existing
    // positions at the front of STRINGS. Named type/member strings follow.
    for (FunctionEntry& entry : entries_) {
        entry.name_ref = string_id(entry.decl->name);
        if (failed_) return false;
    }
    for (GlobalEntry& global : globals_) {
        global.name_ref = string_id(global.name);
        if (failed_) return false;
    }

    // Phase 2: named type strings and records. Records are interned in
    // Program order of complete definitions, after any dependency records
    // already interned (field/base types first).
    if (!prepare_named_type_strings()) return false;
    if (!intern_all_named_types()) return false;

    // Now that named records exist, resolve deferred signature type ids.
    for (FunctionEntry& entry : entries_) {
        if (entry.return_type_id == 0) {
            entry.return_type_id = value_type_id(entry.return_type);
        }
        for (std::size_t i = 0; i < entry.param_types.size(); ++i) {
            if (entry.param_type_ids[i] == 0) {
                entry.param_type_ids[i] = value_type_id(entry.param_types[i]);
            }
        }
        if (failed_) return false;
    }

    // Phase 3: one Function type per defined function.
    for (FunctionEntry& entry : entries_) {
        entry.function_type_id =
            intern_function_type(entry.return_type_id, entry.param_type_ids);
    }
    if (failed_) return false;

    // Materialized vtable slots: the slot signature is the declaring class's
    // this pointer followed by the declared parameters, with the declared
    // return type. It is interned through the same function-type key as the
    // thunk entries, so the vtable entry, LOAD_FUNC and CALL_INDIRECT all use
    // one type id.
    for (VirtualSlotInfo& slot : virtual_slots_) {
        if (!slot.decl) continue;
        const TypePtr this_type =
            class_this_type(slot.owner_class, slot.is_const_method);
        std::vector<std::uint64_t> param_type_ids;
        param_type_ids.push_back(value_type_id(this_type));
        if (failed_) return false;
        for (const Param& param : slot.decl->params) {
            param_type_ids.push_back(value_type_id(param.type));
            if (failed_) return false;
        }
        const TypePtr& return_type = slot.decl->return_type;
        const std::uint64_t return_type_id =
            (return_type && return_type->kind == TypeKind::Void)
                ? intern_void_type()
                : value_type_id(return_type);
        if (failed_) return false;
        slot.return_type_id = return_type_id;
        slot.function_type_id =
            intern_function_type(return_type_id, param_type_ids);
        if (failed_) return false;
        slot.function_pointer_type_id =
            intern_pointer_type(slot.function_type_id);
        if (failed_) return false;
    }

    // Phase 4: global types and initializer classification, in global
    // declaration order. Zero/constant scalar globals keep the existing
    // Zero/Const representation and intern their constants before any
    // function-body constant. Any other initializer (nonzero function values
    // and pointers, struct/array initializer lists, address-of globals,
    // nonconstant scalar expressions, ...) becomes GlobalInitKind::Function and
    // points at the hidden module global-init function, whose id is after all
    // user functions. No hidden function is created when no global needs it.
    global_table_ = rcif::GlobalTable{};
    global_init_func_id_ = static_cast<std::uint64_t>(entries_.size()) + 1;
    for (GlobalEntry& global : globals_) {
        // Materialized vtable/typeinfo globals have no source declaration and
        // no source initializer: they are zeroed and then filled by the hidden
        // module init function, which must therefore always exist.
        if (global.synthetic != GlobalEntry::SyntheticKind::None) {
            global.type_id = value_type_id(global.type);
            if (failed_) return false;
            global.init_kind = rcif::GlobalInitKind::Function;
            global.init_ref = global_init_func_id_;
            global_init_needed_ = true;
            continue;
        }
        // A class reference global keeps its pointer storage type from
        // collect_globals(); class objects keep the non-const class storage
        // type selected there; all other globals use their declared type.
        if (!global.reference) {
            if (global.decl->type &&
                global.decl->type->kind == TypeKind::Class) {
                global.type = makeClassType(global.decl->type->name);
            } else if (is_class_object_array_type(global.decl->type)) {
                global.type =
                    class_object_array_storage_type(global.decl->type);
            } else {
                global.type = global.decl->type;
            }
        }
        global.type_id = value_type_id(global.type);
        if (failed_) return false;
        const TypeClass cls = classify_type(global.type);
        const auto mark_runtime = [&]() {
            global.init_kind = rcif::GlobalInitKind::Function;
            global.init_ref = global_init_func_id_;
            global_init_needed_ = true;
        };
        if (!global.reference && global.decl->type &&
            global.decl->type->kind == TypeKind::Class) {
            // M1D-B2b: a class-object global is always zero-initialized and
            // then constructed by the hidden module init function, in source
            // order, exactly once. Copy initialization (`C g = a;`) keeps its
            // source expression but no longer builds an ordinary initializer
            // value; the runtime initializer selects the copy construction
            // path from copy_init/copy_source.
            if (global.decl->init && !global.decl->copy_init) {
                return fail(global.decl->location,
                            "class-object global '" + global.name +
                                "' has an initializer expression; class globals "
                                "must use direct construction or same-type copy "
                                "initialization");
            }
            mark_runtime();
            continue;
        }
        if (!global.reference &&
            is_class_object_array_type(global.decl->type)) {
            // M1D-B2b/M1D-B3: every element of a module-scope class array is
            // default-constructed by the hidden init function in source
            // (index) order, or copy/move-constructed from a supplied
            // aggregate element. The array is always runtime-initialized even
            // with no initializer expression.
            if (global.decl->init &&
                global.decl->init->kind != ExprKind::InitList) {
                return fail(global.decl->location,
                            "class array global '" + global.name +
                                "' must be initialized with an aggregate "
                                "initializer list or default-constructed "
                                "without an initializer");
            }
            if (global.decl->has_ctor_init) {
                return fail(global.decl->location,
                            "class array global '" + global.name +
                                "' has constructor arguments; class arrays do "
                                "not take constructor arguments");
            }
            mark_runtime();
            continue;
        }
        // M1D-B2b: struct / struct-array globals that store class objects by
        // value always default-construct (or copy/move-construct) their class
        // fields in the hidden init function, even without an initializer.
        if (!global.reference && type_contains_class_value(global.type)) {
            mark_runtime();
            continue;
        }
        const ExprPtr& init = global.decl->init;
        if (!init) {
            global.init_kind = rcif::GlobalInitKind::Zero;
            global.init_ref = 0;
            continue;
        }
        if (cls == TypeClass::Array || cls == TypeClass::NominalArray ||
            cls == TypeClass::Struct || cls == TypeClass::NominalStruct) {
            // An all-zero/null initializer list (or null) is the zero
            // aggregate and stays Zero. Any other initializer list, and struct
            // copies, run in the hidden init function.
            if (is_zero_initializer(init)) {
                global.init_kind = rcif::GlobalInitKind::Zero;
                global.init_ref = 0;
            } else {
                mark_runtime();
            }
            continue;
        }
        if (cls == TypeClass::Pointer) {
            // A pointer global with absent/nullptr/zero (including pointer casts
            // of those) stays Zero. Any nonzero pointer initializer (for
            // example &global or &global.arr[i]) is initialized at run time.
            if (is_null_pointer_initializer(init)) {
                global.init_kind = rcif::GlobalInitKind::Zero;
                global.init_ref = 0;
            } else {
                mark_runtime();
            }
            continue;
        }
        if (cls == TypeClass::Function || cls == TypeClass::NominalPointer) {
            // The empty function value / null function pointer is the zero
            // representation. Function names, function-value copies and
            // pointer-to-function expressions run in the hidden init function.
            if (is_zero_initializer(init)) {
                global.init_kind = rcif::GlobalInitKind::Zero;
                global.init_ref = 0;
            } else {
                mark_runtime();
            }
            continue;
        }
        if (init->kind == ExprKind::NullLiteral && init->null_value) {
            // null is the ordinary zero value of the checker-resolved scalar,
            // enum or nominal-scalar target type; it is never a pointer (the
            // pointer branch above already rejected it).
            const TypePtr storage = storage_scalar_type(global.type);
            if (!storage) {
                return fail(init->location,
                            "global '" + global.name +
                                "' cannot be null-initialized because its type " +
                                describe_type(global.type) +
                                " has no supported scalar representation");
            }
            std::uint64_t zero_id = 0;
            if (storage->kind == TypeKind::Float ||
                storage->kind == TypeKind::Double) {
                zero_id = intern_f64_constant(global.type, 0.0);
            } else if (is_unsigned_capable(storage->kind) &&
                       storage->is_unsigned) {
                zero_id = intern_u64_constant(global.type, 0);
            } else {
                zero_id = intern_i64_constant(global.type, 0);
            }
            if (failed_) return false;
            global.init_kind = rcif::GlobalInitKind::Const;
            global.init_ref = zero_id;
            continue;
        }
        if (is_foldable_global_initializer(init)) {
            FoldedConstant folded;
            if (!fold_global_initializer(init, global.name, folded)) {
                return false;
            }
            std::uint64_t initializer = 0;
            if (!emit_global_initializer_constant(folded, global.type,
                                                  init->location, initializer)) {
                return false;
            }
            global.init_kind = rcif::GlobalInitKind::Const;
            global.init_ref = initializer;
            continue;
        }
        // Scalar/enum/nominal-scalar expressions outside the constant subset
        // (binary operators, variable names, calls, casts, ...) run in the
        // hidden init function.
        mark_runtime();
    }

    // M1D-B2b module teardown: emit the hidden teardown function only when at
    // least one class-object global has a destructor chain. Classes with no
    // destructor chain (including trivial classes) and every non-class global
    // add nothing (existing programs keep their exact IR function set and
    // output). The hidden function id follows every user function and, when
    // present, the hidden init function.
    global_teardown_needed_ = false;
    global_teardown_func_id_ = 0;
    for (const GlobalEntry& global : globals_) {
        if (global.reference) continue;
        if (global.synthetic != GlobalEntry::SyntheticKind::None) continue;
        if (!global.decl || !global.decl->type) continue;
        if (!type_needs_destruction(global.decl->type)) continue;
        global_teardown_needed_ = true;
        global_teardown_func_id_ =
            static_cast<std::uint64_t>(entries_.size()) + 1 +
            (global_init_needed_ ? 1u : 0u);
        break;
    }

    for (const FunctionEntry& entry : entries_) {
        rcif::Symbol symbol;
        symbol.symbol_id = entry.symbol_id;
        symbol.name_ref = entry.name_ref;
        symbol.kind = rcif::SymbolKind::Function;
        symbol.flags = 0;
        symbol.signature_ref = entry.function_type_id;
        symbol.definition_ref = entry.func_id;
        symbols_.add(symbol);
    }
    for (const GlobalEntry& global : globals_) {
        rcif::Symbol symbol;
        symbol.symbol_id = global.symbol_id;
        symbol.name_ref = global.name_ref;
        symbol.kind = rcif::SymbolKind::Global;
        symbol.flags = (global.type && global.type->is_const)
                           ? rcif::kSymbolFlagConst
                           : 0;
        symbol.signature_ref = global.type_id;
        symbol.definition_ref = global.global_id;
        symbols_.add(symbol);
    }

    for (const GlobalEntry& global : globals_) {
        rcif::Global record;
        record.global_id = global.global_id;
        record.symbol_id = global.symbol_id;
        record.type_id = global.type_id;
        record.init_kind = global.init_kind;
        record.init_ref = global.init_ref;
        record.flags = 0;
        global_table_.add(record);
    }
    return true;
}

bool Lowerer::populate_file() {
    try {
        file_ = rcif::RcifFile{};
        file_.header.flags = 0;
        file_.header.required_features = rcif::kFeatureCore;
        file_.header.optional_features = 0;
        file_.header.target_id = static_cast<std::uint16_t>(rcif::TargetId::Portable);
        file_.set_ir(module_);
        file_.set_strings(strings_);
        file_.set_constants(constants_);
        file_.set_types(types_);
        file_.set_symbols(symbols_);
        file_.set_imports(imports_);
        file_.set_depends(rcif::DependTable{});
        file_.set_globals(global_table_);
    } catch (const rcif::Error& error) {
        diagnostics_.error(kLowerUnsupportedCode, SourceLocation{},
                           std::string("RCIF1 construction failed: ") + error.what());
        failed_ = true;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Function lowering
// ---------------------------------------------------------------------------

bool Lowerer::lower_function(const FunctionEntry& entry) {
    if (entry.vtable_thunk != FunctionEntry::VtableThunkKind::None) {
        return lower_vtable_thunk(entry);
    }
    current_entry_ = &entry;
    scopes_.clear();
    scopes_.emplace_back();
    destruction_scopes_.clear();
    destruction_scopes_.emplace_back();
    class_local_unsafe_context_ = false;
    local_count_ = 0;
    controls_.clear();
    next_block_id_ = 0;
    current_block_id_ = 0;
    terminated_ = false;

    rcif::FunctionBuilder builder(entry.func_id, entry.symbol_id);
    builder.target(static_cast<std::uint16_t>(rcif::TargetId::Portable))
        .unit(0)
        .flags(0);
    builder.begin_block(current_block_id_);
    next_block_id_ = 1;
    builder_ = &builder;

    // Parameters become assignable local slots at entry.
    for (std::size_t i = 0; i < entry.decl->params.size(); ++i) {
        const Param& param = entry.decl->params[i];
        LocalSlot slot;
        const bool reference_param =
            param.type && param.type->kind == TypeKind::Reference;
        // M1D-B2b: a by-value class parameter is stored under its declared
        // class record (including const) so the verifier's signature-derived
        // local type agrees. The destructor chain below casts a const C* to
        // C* only for the hidden destructor calls.
        const bool class_param =
            !reference_param && param.type &&
            param.type->kind == TypeKind::Class;
        const bool struct_param =
            !reference_param && param.type &&
            param.type->kind == TypeKind::Struct &&
            type_contains_class_value(param.type);
        TypePtr storage_type =
            reference_param ? param.type->element : entry.param_types[i];
        slot.type = storage_type;
        slot.slot = static_cast<std::uint64_t>(i);
        slot.reference = reference_param;
        declare_local(param.name, slot);
        ++local_count_;

        emit(rcif::Opcode::Arg, entry.param_type_ids[i],
             {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
        if (reference_param) {
            // The incoming reference argument is the target address (the
            // ARG/CALL convention for a 'T&' parameter). The local binding
            // stores that address in a Pointer(target) slot, so the slot's own
            // address has type Pointer(Pointer(target)).
            const std::uint64_t target_type_id =
                value_type_id(slot.type);
            if (failed_) {
                builder_ = nullptr;
                return false;
            }
            const std::uint64_t target_pointer_id =
                intern_pointer_type(target_type_id);
            if (failed_) {
                builder_ = nullptr;
                return false;
            }
            const std::uint64_t slot_pointer_id =
                intern_pointer_type(target_pointer_id);
            if (failed_) {
                builder_ = nullptr;
                return false;
            }
            emit(rcif::Opcode::AddrLocal, slot_pointer_id,
                 {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
            emit(rcif::Opcode::Store, 0);
            continue;
        }
        const std::uint64_t pointer_type_id =
            intern_pointer_type(value_type_id(storage_type));
        if (failed_) {
            builder_ = nullptr;
            return false;
        }
        emit(rcif::Opcode::AddrLocal, pointer_type_id,
             {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
        emit(rcif::Opcode::Store, 0);
        if ((class_param && class_has_destructor_chain(storage_type->name)) ||
            (struct_param && type_needs_destruction(storage_type))) {
            if (destruction_scopes_.empty()) {
                return fail(param.location,
                            "internal lowering error: no active scope for "
                            "class/struct parameter '" + param.name + "'");
            }
            // The parameter object is the callee's owning copy; the caller's
            // argument carrier is not destroyed. It is registered before any
            // body local, so normal reverse destruction runs locals first and
            // parameters last (reverse parameter order).
            DestructionEntry entry;
            entry.slot = static_cast<std::uint64_t>(i);
            if (struct_param) {
                entry.value_type = storage_type;
            } else {
                entry.class_name = storage_type->name;
                entry.const_qualified = storage_type->is_const;
            }
            destruction_scopes_.back().push_back(std::move(entry));
        }
    }

    // M1B constructor prologue: apply the member initializer list in field
    // declaration order (the checker has already validated it) before the
    // constructor body runs.
    if (entry.decl->is_constructor) {
        if (!emit_constructor_member_initializers(*entry.decl)) {
            builder_ = nullptr;
            return false;
        }
    } else if (entry.decl->is_destructor) {
        // M1D-B1: virtual calls during a destructor body dispatch as the class
        // whose destructor is running. The derived destructor is called first
        // by the local destruction chain, then each base destructor sets its
        // own id in turn.
        if (!emit_vptr_store_this(entry.decl->owner_class,
                                      entry.decl->location)) {
            builder_ = nullptr;
            return false;
        }
    }

    for (const StmtPtr& statement : entry.decl->body) {
        if (terminated_) break;
        lower_statement(statement);
        if (failed_) {
            builder_ = nullptr;
            return false;
        }
    }

    const TypePtr& return_type = entry.decl->return_type;
    if (!terminated_) {
        if (return_type && return_type->kind == TypeKind::Void) {
            if (!emit_scope_destructors(0, entry.decl->location)) {
                builder_ = nullptr;
                return false;
            }
            emit(rcif::Opcode::Ret, 0);
            terminated_ = true;
        } else if (entry.decl->name == "main") {
            // M0 keeps main's implicit return 0 (MVP §2/§6).
            if (!emit_zero_constant(return_type, entry.decl->location)) {
                builder_ = nullptr;
                return false;
            }
            if (!emit_scope_destructors(0, entry.decl->location)) {
                builder_ = nullptr;
                return false;
            }
            emit(rcif::Opcode::Ret, entry.return_type_id);
            terminated_ = true;
        } else {
            // M0 F1: a non-void (including reference-returning) function that
            // can fall off its body compiles.  Reaching the implicit end is a
            // runtime error (E_RUNTIME_NO_RETURN), not a compile-time
            // rejection: run the scope destructors like the interpreter's
            // final pop_scope(true), then close the block with a reachable
            // D17 UNREACHABLE.  The D37/AOT consumers distinguish this trap
            // from the structural UNREACHABLE emitted after EXIT.
            if (!emit_scope_destructors(0, entry.decl->location)) {
                builder_ = nullptr;
                return false;
            }
            emit(rcif::Opcode::Unreachable, 0);
            terminated_ = true;
        }
    }

    builder.locals(local_count_);
    builder_ = nullptr;
    module_.functions.push_back(builder.function());
    current_entry_ = nullptr;
    scopes_.clear();
    controls_.clear();
    return true;
}

/// ---------------------------------------------------------------------------
// Materialized vtables / typeinfo and their thunks
// ---------------------------------------------------------------------------

TypePtr Lowerer::vptr_value_type() const {
    // vptr points at vtable slot 0: a pointer to the `void*` slot element.
    return makePointer(makePointer(makeScalar(TypeKind::Void)));
}

// M1D vtable materialization: build the slot layout of every class in a
// virtual hierarchy and synthesize the thunk functions that fill each slot.
// Slots are ordered base layout first; an override reuses the base slot and a
// newly introduced virtual function (or the first virtual destructor) is
// appended. The code is data-driven at run time through the materialized
// vtable globals, so no virtual call is dispatched by a class-id test.
bool Lowerer::collect_virtual_tables() {
    virtual_slots_.clear();
    virtual_classes_.clear();
    virtual_slot_by_decl_.clear();

    std::vector<std::string> class_names;
    for (const std::string& name : named_order_) {
        auto found = named_types_.find(name);
        if (found == named_types_.end()) continue;
        if (found->second.kind != NamedTypeEntry::Kind::Class) continue;
        if (!found->second.class_decl || !found->second.complete) continue;
        if (!class_has_virtual_layout(name)) continue;
        class_names.push_back(name);
    }
    if (class_names.empty()) return true;

    auto depth_of = [&](const std::string& name) {
        int depth = 0;
        std::string current = name;
        for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
            const ClassDecl* cls = class_decl_by_name(current);
            if (!cls) break;
            if (!cls->has_base) break;
            ++depth;
            current = cls->base_name;
        }
        return depth;
    };
    // Bases first so a derived layout copies a completed base slot vector.
    std::stable_sort(class_names.begin(), class_names.end(),
                     [&](const std::string& a, const std::string& b) {
                         return depth_of(a) < depth_of(b);
                     });

    for (const std::string& name : class_names) {
        const ClassDecl* cls = class_decl_by_name(name);
        if (!cls) {
            return fail(SourceLocation{},
                        "internal lowering error: virtual class '" + name +
                            "' has no declaration");
        }
        VirtualClassInfo info;
        info.name = name;
        info.class_id = class_id_of(name);
        info.abstract = cls->is_abstract;
        info.final_class = cls->is_final;
        info.base_class = cls->has_base ? cls->base_name : std::string();

        if (cls->has_base) {
            auto base = virtual_classes_.find(cls->base_name);
            if (base == virtual_classes_.end()) {
                return fail(cls->location,
                            "virtual class '" + name +
                                "' has no materialized base vtable for '" +
                                cls->base_name + "'");
            }
            info.slot_ids = base->second.slot_ids;
            info.dtor_slot = base->second.dtor_slot;
        }

        for (const FunctionDeclPtr& method : cls->methods) {
            if (!method) continue;
            if (!(method->is_virtual || method->is_override ||
                  method->is_pure || method->is_final)) {
                continue;
            }
            bool reused = false;
            for (std::size_t i = 0; i < info.slot_ids.size(); ++i) {
                const VirtualSlotInfo& existing =
                    virtual_slots_[info.slot_ids[i]];
                if (existing.is_destructor) continue;
                if (existing.name == method->name &&
                    existing.signature_key == method->signature_key) {
                    virtual_slot_by_decl_[method.get()] = info.slot_ids[i];
                    reused = true;
                    break;
                }
            }
            if (reused) continue;
            VirtualSlotInfo slot;
            slot.owner_class = name;
            slot.decl = method.get();
            slot.name = method->name;
            slot.signature_key = method->signature_key;
            slot.is_destructor = false;
            slot.is_const_method = method->is_const_method;
            slot.vtable_index = info.slot_ids.size();
            virtual_slots_.push_back(slot);
            const std::size_t slot_id = virtual_slots_.size() - 1;
            info.slot_ids.push_back(slot_id);
            virtual_slot_by_decl_[method.get()] = slot_id;
        }

        // Virtual destructor: the first class in the hierarchy that declares a
        // virtual destructor introduces its slot; a derived virtual destructor
        // overrides the inherited slot.
        const FunctionDecl* dtor_decl = cls->dtor.get();
        const bool own_virtual_dtor =
            dtor_decl && (dtor_decl->is_virtual || dtor_decl->is_override ||
                          dtor_decl->is_pure);
        if (info.dtor_slot == static_cast<std::size_t>(-1)) {
            if (own_virtual_dtor) {
                VirtualSlotInfo slot;
                slot.owner_class = name;
                slot.decl = dtor_decl;
                slot.name = "~" + cls->short_name;
                slot.signature_key = "~dtor";
                slot.is_destructor = true;
                slot.is_const_method = false;
                slot.vtable_index = info.slot_ids.size();
                virtual_slots_.push_back(slot);
                const std::size_t slot_id = virtual_slots_.size() - 1;
                info.slot_ids.push_back(slot_id);
                info.dtor_slot = info.slot_ids.size() - 1;
                virtual_slot_by_decl_[dtor_decl] = slot_id;
            }
        } else if (own_virtual_dtor) {
            virtual_slot_by_decl_[dtor_decl] = info.slot_ids[info.dtor_slot];
        }
        info.virtual_destructor =
            info.dtor_slot != static_cast<std::size_t>(-1);
        virtual_classes_.emplace(name, std::move(info));
    }

    // Synthesize one thunk per (class, slot) plus one shared pure trap per pure
    // slot. Thunk signatures are the slot signatures, so every vtable entry has
    // the same static type at the call site as at the table initializer.
    auto add_entry = [&](FunctionEntry entry) -> std::size_t {
        entry.func_id = static_cast<std::uint64_t>(entries_.size()) + 1;
        entry.symbol_id = entry.func_id;
        const std::string key = function_key(*entry.decl);
        if (entry_index_by_key_.find(key) != entry_index_by_key_.end()) {
            fail(entry.decl->location,
                 "duplicate synthesized vtable thunk entry for '" +
                     entry.decl->name + "'");
            return static_cast<std::size_t>(-1);
        }
        entry_index_by_key_[key] = entries_.size();
        entries_.push_back(std::move(entry));
        return entries_.size() - 1;
    };

    auto make_slot_thunk_decl =
        [&](const VirtualSlotInfo& slot) -> FunctionDeclPtr {
        auto hidden = std::make_shared<FunctionDecl>(*slot.decl);
        hidden->name = "$vthunk$" + slot.owner_class + "$" + slot.name + "$" +
                       std::to_string(entries_.size());
        hidden->has_body = true;
        hidden->is_pure = false;
        hidden->is_deleted = false;
        hidden->is_virtual = false;
        hidden->is_override = false;
        hidden->is_final = false;
        Param this_param;
        this_param.name = "this";
        this_param.type =
            class_this_type(slot.owner_class, slot.is_const_method);
        this_param.location = slot.decl->location;
        hidden->params.insert(hidden->params.begin(), this_param);
        return hidden;
    };

    for (const std::string& name : class_names) {
        VirtualClassInfo& info = virtual_classes_.at(name);
        info.entry_indices.reserve(info.slot_ids.size());
        for (const std::size_t slot_id : info.slot_ids) {
            VirtualSlotInfo& slot = virtual_slots_[slot_id];
            if (slot.is_destructor) {
                // Every class with a destructor slot needs its own
                // complete-destruction thunk: the slot dispatches the dynamic
                // class's derived body first, then the base chain.
                FunctionDeclPtr hidden = make_slot_thunk_decl(slot);
                hidden->name = "$vdtor$" + name + "$" +
                               std::to_string(entries_.size());
                FunctionEntry entry;
                entry.decl = hidden;
                entry.key = function_key(*hidden);
                entry.vtable_thunk =
                    FunctionEntry::VtableThunkKind::Destructor;
                entry.vtable_slot = slot_id;
                entry.vtable_class = name;
                if (!validate_signature(*hidden)) return false;
                const std::size_t index = add_entry(std::move(entry));
                if (failed_) return false;
                info.entry_indices.push_back(index);
                continue;
            }
            const FunctionDecl* over = final_overrider(name, *slot.decl);
            if (over && !over->is_pure && over->has_body) {
                FunctionDeclPtr hidden = make_slot_thunk_decl(slot);
                FunctionEntry entry;
                entry.decl = hidden;
                entry.key = function_key(*hidden);
                entry.vtable_thunk = FunctionEntry::VtableThunkKind::Method;
                entry.vtable_slot = slot_id;
                entry.vtable_target = over;
                if (!validate_signature(*hidden)) return false;
                const std::size_t index = add_entry(std::move(entry));
                if (failed_) return false;
                info.entry_indices.push_back(index);
            } else {
                if (slot.trap_entry_index == static_cast<std::size_t>(-1)) {
                    FunctionDeclPtr hidden = make_slot_thunk_decl(slot);
                    hidden->name = "$vpure$" + slot.owner_class + "$" +
                                   slot.name + "$" +
                                   std::to_string(entries_.size());
                    FunctionEntry entry;
                    entry.decl = hidden;
                    entry.key = function_key(*hidden);
                    entry.vtable_thunk =
                        FunctionEntry::VtableThunkKind::Pure;
                    entry.vtable_slot = slot_id;
                    if (!validate_signature(*hidden)) return false;
                    const std::size_t index = add_entry(std::move(entry));
                    if (failed_) return false;
                    slot.trap_entry_index = index;
                }
                info.entry_indices.push_back(slot.trap_entry_index);
            }
        }
    }

    // Register the shared `$typeinfo` descriptor struct type. The field names,
    // order and sizes are the frozen ABI documented in
    // rc/format/typeinfo.hpp: kind, class_id, base_id, size, flags, base, name.
    const std::string typeinfo_name = "$typeinfo";
    if (named_types_.find(typeinfo_name) == named_types_.end()) {
        auto decl = std::make_shared<StructDecl>();
        decl->name = typeinfo_name;
        decl->complete = true;
        auto add_field = [&](const std::string& field_name,
                             TypePtr field_type) {
            Field field;
            field.name = field_name;
            field.type = std::move(field_type);
            decl->fields.push_back(std::move(field));
        };
        add_field("kind", makeScalar(TypeKind::Long));
        add_field("class_id", makeScalar(TypeKind::Long));
        add_field("base_id", makeScalar(TypeKind::Long));
        add_field("size", makeScalar(TypeKind::Long));
        add_field("flags", makeScalar(TypeKind::Long));
        add_field("base", makePointer(makeScalar(TypeKind::Void)));
        add_field("name",
                  makeArray(makeScalar(TypeKind::Char),
                            static_cast<std::int64_t>(
                                format::typeinfo::kNameSize)));
        NamedTypeEntry entry;
        entry.kind = NamedTypeEntry::Kind::Struct;
        entry.name = typeinfo_name;
        entry.complete = true;
        entry.struct_decl = decl;
        named_types_.emplace(typeinfo_name, std::move(entry));
        // Interned after every source named type, so programs without virtual
        // classes keep their exact source type-id order.
        named_order_.push_back(typeinfo_name);
    }
    return true;
}

// Create the hidden globals after source globals are known: one `$vtable$C`
// (void* array: descriptor first, then the virtual slots) and one
// `$typeinfo$C` descriptor per class. Both are runtime-initialized by the hidden
// module init function (there is no constant initializer for function
// addresses or global addresses).
bool Lowerer::collect_virtual_globals() {
    if (virtual_classes_.empty()) return true;
    const std::uint64_t entry_count =
        static_cast<std::uint64_t>(entries_.size());
    for (const std::string& name : named_order_) {
        auto found = virtual_classes_.find(name);
        if (found == virtual_classes_.end()) continue;
        VirtualClassInfo& info = found->second;

        GlobalEntry typeinfo_global;
        typeinfo_global.name = "$typeinfo$" + name;
        typeinfo_global.type = makeStructType("$typeinfo");
        typeinfo_global.synthetic = GlobalEntry::SyntheticKind::Typeinfo;
        typeinfo_global.synthetic_class = name;
        typeinfo_global.global_id =
            static_cast<std::uint64_t>(globals_.size()) + 1;
        typeinfo_global.symbol_id =
            entry_count + typeinfo_global.global_id;
        info.typeinfo_global = globals_.size();
        globals_.push_back(std::move(typeinfo_global));

        // Slot 0 of the array is vtable[-1] (the descriptor pointer); slot 1 is
        // the address point. A class with no virtual function slots still keeps
        // one reserved zero element after the descriptor so the address point
        // `&$vtable$C[1]` stays inside the array object.
        const std::size_t array_length =
            1 + std::max<std::size_t>(1, info.slot_ids.size());
        GlobalEntry vtable_global;
        vtable_global.name = "$vtable$" + name;
        vtable_global.type =
            makeArray(makePointer(makeScalar(TypeKind::Void)),
                      static_cast<std::int64_t>(array_length));
        vtable_global.synthetic = GlobalEntry::SyntheticKind::Vtable;
        vtable_global.synthetic_class = name;
        vtable_global.global_id =
            static_cast<std::uint64_t>(globals_.size()) + 1;
        vtable_global.symbol_id = entry_count + vtable_global.global_id;
        info.vtable_global = globals_.size();
        globals_.push_back(std::move(vtable_global));
    }
    return true;
}

// M1E: materialize every string literal expression as a hidden static
// read-only char[N] global. `sizeof("...")` is compile-time and the operand is
// never lowered, so it creates no global. The scan is purely syntactic and
// runs over the checked program in source order.
bool Lowerer::collect_string_globals() {
    string_globals_.clear();
    for (const TopDecl& top : program_.declarations) {
        switch (top.kind) {
        case TopKind::Variable:
            scan_string_variable(top.variable);
            break;
        case TopKind::Function:
            if (top.function && !top.function->is_out_of_line &&
                !top.function->is_method) {
                scan_string_function(top.function);
            }
            break;
        case TopKind::Class:
            if (top.class_decl) {
                for (const FunctionDeclPtr& method : top.class_decl->methods) {
                    scan_string_function(method);
                }
                for (const FunctionDeclPtr& ctor : top.class_decl->ctors) {
                    scan_string_function(ctor);
                }
                scan_string_function(top.class_decl->dtor);
            }
            break;
        default:
            break;
        }
    }
    return true;
}

void Lowerer::scan_string_variable(const VariableDeclPtr& variable) {
    if (!variable) return;
    scan_string_expr(variable->init);
    scan_string_expr(variable->copy_source);
    for (const ExprPtr& arg : variable->ctor_args) {
        scan_string_expr(arg);
    }
}

void Lowerer::scan_string_function(const FunctionDeclPtr& function) {
    if (!function) return;
    for (const Param& param : function->params) {
        scan_string_expr(param.default_value);
    }
    for (const MemberInit& init : function->member_inits) {
        scan_string_expr(init.value);
        for (const ExprPtr& arg : init.args) {
            scan_string_expr(arg);
        }
    }
    for (const StmtPtr& stmt : function->body) {
        scan_string_stmt(stmt);
    }
}

void Lowerer::scan_string_stmt(const StmtPtr& statement) {
    if (!statement) return;
    scan_string_variable(statement->var);
    scan_string_expr(statement->expr);
    scan_string_expr(statement->cond);
    scan_string_expr(statement->step);
    scan_string_stmt(statement->init);
    scan_string_stmt(statement->then_branch);
    scan_string_stmt(statement->else_branch);
    scan_string_stmt(statement->body);
    for (const StmtPtr& child : statement->statements) {
        scan_string_stmt(child);
    }
    for (const SwitchCase& case_item : statement->cases) {
        scan_string_expr(case_item.label);
        for (const StmtPtr& child : case_item.statements) {
            scan_string_stmt(child);
        }
    }
}

void Lowerer::scan_string_expr(const ExprPtr& expression) {
    if (!expression) return;
    if (expression->kind == ExprKind::Sizeof ||
        expression->kind == ExprKind::Countof ||
        expression->kind == ExprKind::Alignof) {
        // sizeof/countof/alignof are compile-time; the operand is never
        // evaluated, so a string literal inside it creates no hidden global.
        return;
    }
    if (expression->kind == ExprKind::StringLiteral) {
        if (string_globals_.count(expression.get()) != 0) return;
        GlobalEntry global;
        global.name = "$string$" +
                      std::to_string(string_globals_.size() + 1);
        if (expression->type && expression->type->kind == TypeKind::Array) {
            global.type = expression->type;
        } else {
            TypePtr element = makeScalar(TypeKind::Char);
            element->is_const = true;
            global.type = makeArray(
                std::move(element),
                static_cast<std::int64_t>(expression->string_value.size()) + 1);
        }
        global.synthetic = GlobalEntry::SyntheticKind::String;
        global.string_value = expression->string_value;
        global.global_id = static_cast<std::uint64_t>(globals_.size()) + 1;
        global.symbol_id =
            static_cast<std::uint64_t>(entries_.size()) + global.global_id;
        const std::size_t index = globals_.size();
        globals_.push_back(std::move(global));
        string_globals_.emplace(expression.get(), index);
        return;
    }
    scan_string_expr(expression->lhs);
    scan_string_expr(expression->rhs);
    scan_string_expr(expression->third);
    for (const ExprPtr& arg : expression->args) {
        scan_string_expr(arg);
    }
    scan_string_expr(expression->array_count);
    for (const InitDesignator& designator : expression->designators) {
        scan_string_expr(designator.index);
    }
}

// M1E: initialize one hidden string global. The first pass of the hidden
// module init function already zeroed it, so only the decoded bytes need
// stores; the terminating NUL and any padding remain zero. Each byte is a
// signed char element, exactly like the checker's rewritten array initializer.
bool Lowerer::emit_string_global_initializer(const GlobalEntry& global) {
    if (!global.type || global.type->kind != TypeKind::Array ||
        !global.type->element ||
        global.type->element->kind != TypeKind::Char) {
        return fail(SourceLocation{},
                    "internal lowering error: string global '" + global.name +
                        "' has no char array type");
    }
    auto list = std::make_shared<Expr>();
    list->kind = ExprKind::InitList;
    list->location = SourceLocation{};
    const std::size_t capacity =
        global.type->array_size > 0
            ? static_cast<std::size_t>(global.type->array_size)
            : 0;
    const std::size_t count =
        global.string_value.size() < capacity ? global.string_value.size()
                                             : capacity;
    for (std::size_t i = 0; i < count; ++i) {
        auto item = std::make_shared<Expr>();
        item->kind = ExprKind::IntLiteral;
        item->location = SourceLocation{};
        item->type = makeScalar(TypeKind::Char);
        const unsigned char byte =
            static_cast<unsigned char>(global.string_value[i]);
        item->int_value = byte >= 0x80u
                              ? static_cast<std::int64_t>(byte) - 256
                              : static_cast<std::int64_t>(byte);
        list->args.push_back(std::move(item));
    }
    AddressRoot root;
    root.is_global = true;
    root.symbol_id = global.symbol_id;
    root.type = global.type;
    return emit_array_initializer_list(root, global.type, list, {});
}

// Push the address of the class's vtable address point: &$vtable$C[1], typed
// `void**`. Storing that address is the object's vptr; vtable[-1] (the array's
// element 0) is the typeinfo descriptor and vtable[0] is the first slot.
bool Lowerer::emit_vptr_value(const std::string& class_name,
                              const SourceLocation& location) {
    if (!class_has_virtual_layout(class_name)) return true;
    auto found = virtual_classes_.find(class_name);
    if (found == virtual_classes_.end() ||
        found->second.vtable_global == static_cast<std::size_t>(-1)) {
        return fail(location,
                    "internal lowering error: class '" + class_name +
                        "' has no materialized vtable global");
    }
    const GlobalEntry& table = globals_[found->second.vtable_global];
    const TypePtr array_type = table.type;
    const std::uint64_t array_type_id = value_type_id(array_type);
    if (failed_) return false;
    const std::uint64_t array_pointer_id =
        intern_pointer_type(array_type_id);
    if (failed_) return false;
    const TypePtr long_type = makeScalar(TypeKind::Long);
    const std::uint64_t long_type_id = intern_scalar_type(long_type);
    if (failed_) return false;
    const std::uint64_t one = intern_i64_constant(long_type, 1);
    if (failed_) return false;
    emit(rcif::Opcode::AddrGlobal, array_pointer_id,
         {rcif::Operand::symbol_id(table.symbol_id)});
    emit(rcif::Opcode::Const, long_type_id,
         {rcif::Operand::const_id(one)});
    const std::uint64_t vptr_type_id = value_type_id(vptr_value_type());
    if (failed_) return false;
    emit(rcif::Opcode::AddrElem, vptr_type_id);
    return !failed_;
}

bool Lowerer::emit_vptr_store_this(const std::string& class_name,
                                   const SourceLocation& location) {
    if (!class_has_virtual_layout(class_name)) return true;
    if (!emit_vptr_value(class_name, location)) return false;
    if (!emit_this_pointer(class_this_type(class_name, false), location)) {
        return false;
    }
    const std::uint64_t vptr_type_id = value_type_id(vptr_value_type());
    if (failed_) return false;
    const std::uint64_t field_pointer_type_id =
        intern_pointer_type(vptr_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrField, field_pointer_type_id,
         {rcif::Operand::immediate(0)});
    emit(rcif::Opcode::Store, 0);
    return !failed_;
}

bool Lowerer::emit_vptr_store_slot(const std::string& class_name,
                                   std::uint64_t slot,
                                   const SourceLocation& location) {
    if (!class_has_virtual_layout(class_name)) return true;
    if (!emit_vptr_value(class_name, location)) return false;
    const TypePtr object_type = makeClassType(class_name);
    const std::uint64_t object_type_id = value_type_id(object_type);
    if (failed_) return false;
    const std::uint64_t object_pointer_id =
        intern_pointer_type(object_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, object_pointer_id,
         {rcif::Operand::immediate(slot)});
    const std::uint64_t vptr_type_id = value_type_id(vptr_value_type());
    if (failed_) return false;
    const std::uint64_t field_pointer_type_id =
        intern_pointer_type(vptr_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrField, field_pointer_type_id,
         {rcif::Operand::immediate(0)});
    emit(rcif::Opcode::Store, 0);
    return !failed_;
}

bool Lowerer::emit_vptr_store_global(const std::string& class_name,
                                     std::uint64_t symbol_id,
                                     const SourceLocation& location) {
    if (!class_has_virtual_layout(class_name)) return true;
    if (!emit_vptr_value(class_name, location)) return false;
    const TypePtr object_type = makeClassType(class_name);
    const std::uint64_t object_type_id = value_type_id(object_type);
    if (failed_) return false;
    const std::uint64_t object_pointer_id =
        intern_pointer_type(object_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrGlobal, object_pointer_id,
         {rcif::Operand::symbol_id(symbol_id)});
    const std::uint64_t vptr_type_id = value_type_id(vptr_value_type());
    if (failed_) return false;
    const std::uint64_t field_pointer_type_id =
        intern_pointer_type(vptr_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrField, field_pointer_type_id,
         {rcif::Operand::immediate(0)});
    emit(rcif::Opcode::Store, 0);
    return !failed_;
}

bool Lowerer::emit_vptr_store_pointer(const std::string& class_name,
                                      std::uint64_t slot,
                                      const TypePtr& pointer_type,
                                      const SourceLocation& location) {
    if (!class_has_virtual_layout(class_name)) return true;
    if (!emit_vptr_value(class_name, location)) return false;
    if (!emit_temp_load(slot, pointer_type)) return false;
    const std::uint64_t vptr_type_id = value_type_id(vptr_value_type());
    if (failed_) return false;
    const std::uint64_t field_pointer_type_id =
        intern_pointer_type(vptr_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrField, field_pointer_type_id,
         {rcif::Operand::immediate(0)});
    emit(rcif::Opcode::Store, 0);
    return !failed_;
}

bool Lowerer::emit_vptr_store_array_element(const std::string& class_name,
                                            const AddressRoot& root,
                                            std::uint64_t element_index,
                                            const SourceLocation& location) {
    if (!class_has_virtual_layout(class_name)) return true;
    if (!emit_vptr_value(class_name, location)) return false;
    AddressStep step;
    step.kind = AddressStep::Kind::Element;
    step.index = element_index;
    if (!emit_path_address(root, {step})) return false;
    const std::uint64_t vptr_type_id = value_type_id(vptr_value_type());
    if (failed_) return false;
    const std::uint64_t field_pointer_type_id =
        intern_pointer_type(vptr_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrField, field_pointer_type_id,
         {rcif::Operand::immediate(0)});
    emit(rcif::Opcode::Store, 0);
    return !failed_;
}

// Lower one synthesized vtable thunk. The body is the declaring class's virtual
// signature and forwards to the final overrider's hidden implementation (with
// the this cast to the overrider's class), runs the complete destruction chain
// for a virtual destructor slot, or traps a pure-virtual slot.
// Deterministic runtime trap for a pure-virtual vtable slot or an unreachable
// vtable dispatch case: integer division by zero, the same observable failure
// the previous class-id dispatchers used.
bool Lowerer::emit_pure_virtual_trap(const SourceLocation& location) {
    (void)location;
    const TypePtr int_type = makeScalar(TypeKind::Int);
    const std::uint64_t int_type_id = intern_scalar_type(int_type);
    if (failed_) return false;
    const std::uint64_t one = intern_i64_constant(int_type, 1);
    const std::uint64_t zero = intern_i64_constant(int_type, 0);
    const std::uint64_t code = intern_i64_constant(int_type, 70);
    if (failed_) return false;
    emit(rcif::Opcode::Const, int_type_id,
         {rcif::Operand::const_id(one)});
    emit(rcif::Opcode::Const, int_type_id,
         {rcif::Operand::const_id(zero)});
    emit(rcif::Opcode::Div, int_type_id);
    emit(rcif::Opcode::Pop, 0);
    emit(rcif::Opcode::Const, int_type_id,
         {rcif::Operand::const_id(code)});
    emit(rcif::Opcode::Exit, 0);
    emit(rcif::Opcode::Unreachable, 0);
    terminated_ = true;
    return !failed_;
}

bool Lowerer::lower_vtable_thunk(const FunctionEntry& entry) {
    current_entry_ = &entry;
    scopes_.clear();
    scopes_.emplace_back();
    destruction_scopes_.clear();
    destruction_scopes_.emplace_back();
    class_local_unsafe_context_ = false;
    local_count_ = 0;
    controls_.clear();
    next_block_id_ = 0;
    current_block_id_ = 0;
    terminated_ = false;

    rcif::FunctionBuilder builder(entry.func_id, entry.symbol_id);
    builder.target(static_cast<std::uint16_t>(rcif::TargetId::Portable))
        .unit(0)
        .flags(0);
    builder.begin_block(current_block_id_);
    next_block_id_ = 1;
    builder_ = &builder;

    // Ordinary parameter prologue: every parameter becomes a local slot. A
    // reference parameter's local slot stores its target address.
    for (std::size_t i = 0; i < entry.decl->params.size(); ++i) {
        const Param& param = entry.decl->params[i];
        LocalSlot local;
        const bool reference_param =
            param.type && param.type->kind == TypeKind::Reference;
        local.type =
            reference_param ? param.type->element : entry.param_types[i];
        local.slot = static_cast<std::uint64_t>(i);
        local.reference = reference_param;
        declare_local(param.name, local);
        ++local_count_;
        emit(rcif::Opcode::Arg, entry.param_type_ids[i],
             {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
        if (reference_param) {
            const std::uint64_t target_type_id =
                value_type_id(local.type);
            if (failed_) {
                builder_ = nullptr;
                return false;
            }
            const std::uint64_t target_pointer_id =
                intern_pointer_type(target_type_id);
            if (failed_) {
                builder_ = nullptr;
                return false;
            }
            const std::uint64_t slot_pointer_id =
                intern_pointer_type(target_pointer_id);
            if (failed_) {
                builder_ = nullptr;
                return false;
            }
            emit(rcif::Opcode::AddrLocal, slot_pointer_id,
                 {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
            emit(rcif::Opcode::Store, 0);
            continue;
        }
        const std::uint64_t pointer_type_id =
            intern_pointer_type(value_type_id(entry.param_types[i]));
        if (failed_) {
            builder_ = nullptr;
            return false;
        }
        emit(rcif::Opcode::AddrLocal, pointer_type_id,
             {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
        emit(rcif::Opcode::Store, 0);
    }

    const TypePtr& return_type = entry.return_type;
    const TypePtr& this_type = entry.decl->params[0].type;

    auto emit_this_call_argument =
        [&](const TypePtr& target, const SourceLocation& location) -> bool {
        emit(rcif::Opcode::Local, entry.param_type_ids[0],
             {rcif::Operand::immediate(0)});
        if (!same_value_type(entry.param_types[0], target)) {
            const std::uint64_t target_type_id = value_type_id(target);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, target_type_id);
            if (failed_) return false;
        }
        (void)location;
        return !failed_;
    };

    if (entry.vtable_thunk == FunctionEntry::VtableThunkKind::Pure) {
        if (!emit_pure_virtual_trap(entry.decl->location)) {
            builder_ = nullptr;
            return false;
        }
    } else if (entry.vtable_thunk ==
               FunctionEntry::VtableThunkKind::Destructor) {
        // A virtual destructor that is declared but never defined leaves the
        // vtable entry undefined (a class that is actually constructed or
        // destroyed fails when its destruction chain is lowered). Keep the
        // unused class's vtable table well-formed with the same trap as a pure
        // virtual slot instead of fabricating an empty destructor body.
        bool undefined_destructor = false;
        std::string current_class = entry.vtable_class;
        for (int guard = 0; guard < 64 && !current_class.empty(); ++guard) {
            const ClassDecl* cls = class_decl_by_name(current_class);
            if (!cls) break;
            if (cls->dtor && !cls->dtor->is_pure && !cls->dtor->has_body) {
                undefined_destructor = true;
                break;
            }
            if (!cls->has_base) break;
            current_class = cls->base_name;
        }
        if (undefined_destructor) {
            if (!emit_pure_virtual_trap(entry.decl->location)) {
                builder_ = nullptr;
                return false;
            }
        } else if (!emit_class_destruction_chain(entry.vtable_class,
                                                 emit_this_call_argument,
                                                 entry.decl->location)) {
            builder_ = nullptr;
            return false;
        } else {
            emit(rcif::Opcode::Ret, 0);
            terminated_ = true;
        }
    } else {
        auto found = member_entry_by_decl_.find(entry.vtable_target);
        if (found == member_entry_by_decl_.end()) {
            builder_ = nullptr;
            return fail(entry.vtable_target
                            ? entry.vtable_target->location
                            : entry.decl->location,
                        "internal lowering error: vtable final overrider has "
                        "no hidden implementation entry");
        }
        const FunctionEntry& impl = entries_[found->second];
        if (impl.decl->params.empty()) {
            builder_ = nullptr;
            return fail(entry.decl->location,
                        "internal lowering error: hidden member function has "
                        "no this parameter");
        }
        // this: the slot's declaring-class pointer cast to the overrider's.
        emit(rcif::Opcode::Local, entry.param_type_ids[0],
             {rcif::Operand::immediate(0)});
        if (!same_value_type(this_type, impl.decl->params[0].type)) {
            const std::uint64_t target_type_id =
                value_type_id(impl.decl->params[0].type);
            if (failed_) {
                builder_ = nullptr;
                return false;
            }
            emit(rcif::Opcode::Cast, target_type_id);
            if (failed_) {
                builder_ = nullptr;
                return false;
            }
        }
        for (std::size_t j = 0; j + 1 < entry.decl->params.size(); ++j) {
            const Param& param = entry.decl->params[j + 1];
            if (param.type && param.type->kind == TypeKind::Reference) {
                const std::uint64_t target_type_id =
                    value_type_id(param.type->element);
                if (failed_) {
                    builder_ = nullptr;
                    return false;
                }
                const std::uint64_t pointer_type_id =
                    intern_pointer_type(target_type_id);
                if (failed_) {
                    builder_ = nullptr;
                    return false;
                }
                emit(rcif::Opcode::Local, pointer_type_id,
                     {rcif::Operand::immediate(j + 1)});
            } else {
                emit(rcif::Opcode::Local, entry.param_type_ids[j + 1],
                     {rcif::Operand::immediate(j + 1)});
            }
        }
        std::uint64_t call_type_id = 0;
        const bool rvalue_return =
            return_type && return_type->kind == TypeKind::Reference &&
            return_type->is_rvalue;
        if (rvalue_return) {
            call_type_id = value_type_id(return_type->element);
            if (failed_) {
                builder_ = nullptr;
                return false;
            }
        } else if (!return_type || return_type->kind == TypeKind::Void) {
            call_type_id = 0;
        } else {
            call_type_id = entry.return_type_id;
        }
        emit(rcif::Opcode::Call, call_type_id,
             {rcif::Operand::symbol_id(impl.symbol_id)});
        if (failed_) {
            builder_ = nullptr;
            return false;
        }
        if (rvalue_return) {
            emit(rcif::Opcode::Ret, value_type_id(return_type->element));
        } else if (!return_type || return_type->kind == TypeKind::Void) {
            emit(rcif::Opcode::Ret, 0);
        } else {
            emit(rcif::Opcode::Ret, entry.return_type_id);
        }
        terminated_ = true;
    }

    builder.locals(local_count_);
    builder_ = nullptr;
    module_.functions.push_back(builder.function());
    current_entry_ = nullptr;
    scopes_.clear();
    controls_.clear();
    return true;
}

bool Lowerer::emit_runtime_global_initializer(const GlobalEntry& global) {
    if (!global.reference && global.decl->type &&
        is_class_object_array_type(global.decl->type)) {
        return emit_runtime_class_array_global_initializer(global);
    }
    if (!global.reference && global.type &&
        global.type->kind == TypeKind::Class) {
        return emit_runtime_class_global_initializer(global);
    }
    // M1D-B2b: struct / struct-array globals that store class objects by value
    // default-construct their class fields when the initializer is absent or
    // null, and copy/move-construct them from a struct expression. An
    // initializer list uses the existing materialized-temporary path below;
    // the temporary is not an owning destructible object, so its class field
    // bytes are transferred to the global exactly once.
    if (!global.reference && global.type &&
        global.type->kind != TypeKind::Class &&
        !is_class_object_array_type(global.type) &&
        type_contains_class_value(global.type)) {
        AddressRoot root;
        root.is_global = true;
        root.symbol_id = global.symbol_id;
        root.type = global.type;
        auto emit_root_pointer =
            [&](const TypePtr& target,
                const SourceLocation& location) -> bool {
            if (!emit_root_address(root)) return false;
            if (!same_value_type(makePointer(global.type), target)) {
                const std::uint64_t target_id = value_type_id(target);
                if (failed_) return false;
                emit(rcif::Opcode::Cast, target_id);
                if (failed_) return false;
            }
            return !failed_;
        };
        const ExprPtr& init = global.decl->init;
        if (!init || (init->kind == ExprKind::NullLiteral &&
                      init->null_value)) {
            return emit_default_construct_aggregate(
                global.type, emit_root_pointer, global.decl->location);
        }
        if (init->kind != ExprKind::InitList) {
            if (global.type->kind != TypeKind::Struct) {
                return fail(init->location,
                            "array global '" + global.name +
                                "' must be initialized by an initializer list "
                                "or null; whole-array copies are not supported "
                                "in this pass");
            }
            const TypePtr normalized = makeStructType(global.type->name);
            const TypePtr normalized_pointer = makePointer(normalized);
            const std::uint64_t normalized_pointer_id =
                value_type_id(normalized_pointer);
            if (failed_) return false;
            const std::uint64_t target_slot = local_count_;
            ++local_count_;
            if (!emit_root_pointer(normalized_pointer, global.decl->location)) {
                return false;
            }
            if (!emit_temp_store(target_slot, normalized_pointer)) {
                return false;
            }
            bool source_const = false;
            bool source_rvalue = false;
            classify_struct_source(init, &source_const, &source_rvalue);
            return emit_struct_copy_construct_at_pointer(
                target_slot, normalized, init, source_const, source_rvalue,
                init->location);
        }
    }
    const ExprPtr& init = global.decl->init;
    if (!init) {
        return fail(global.decl->location,
                    "internal lowering error: runtime global initializer is "
                    "missing for '" + global.name + "'");
    }
    AddressRoot global_root;
    global_root.is_global = true;
    global_root.symbol_id = global.symbol_id;
    global_root.type = global.type;
    if (global.reference) {
        // M1D-A class reference global: bind the 8-byte pointer global to the
        // address of the initializer lvalue (base subobjects are at offset 0,
        // so a derived lvalue converts to the base target with a no-op CAST).
        if (!emit_lvalue_address(init)) return false;
        const TypePtr& target = global.reference_target;
        if (!target) {
            return fail(init->location,
                        "class reference global '" + global.name +
                            "' has no reference target type");
        }
        const std::uint64_t target_type_id = value_type_id(target);
        if (failed_) return false;
        const std::uint64_t pointer_type_id =
            intern_pointer_type(target_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::Cast, pointer_type_id);
        if (!emit_root_address(global_root)) return false;
        emit(rcif::Opcode::Store, 0);
        return !failed_;
    }
    const TypeClass cls = classify_type(global.type);
    if (cls == TypeClass::Array || cls == TypeClass::NominalArray ||
        cls == TypeClass::Struct || cls == TypeClass::NominalStruct) {
        // Materialize the initializer in a hidden local temporary and then
        // store the complete aggregate into the global. This matches the M0
        // interpreter's init_value (a fresh default aggregate value is built
        // and written once) rather than writing fields directly into the
        // global while initializer expressions run.
        const std::uint64_t temp_slot = local_count_;
        ++local_count_;
        AddressRoot temp_root;
        temp_root.is_global = false;
        temp_root.slot = temp_slot;
        temp_root.type = global.type;
        if (init->kind == ExprKind::InitList) {
            if (cls == TypeClass::Array) {
                if (!emit_array_initializer_list(temp_root, global.type, init,
                                                 {})) {
                    return false;
                }
            } else if (cls == TypeClass::NominalArray) {
                const TypePtr backing = backing_array_type(global.type);
                if (!backing ||
                    !emit_array_initializer_list(temp_root, backing, init,
                                                 {})) {
                    return false;
                }
            } else if (cls == TypeClass::Struct) {
                if (!emit_struct_initializer_list(temp_root, global.type, init,
                                                  {})) {
                    return false;
                }
            } else {
                return fail(init->location,
                            "initializer list for nominal type " +
                                describe_type(global.type) +
                                " is not supported by the M0 RCIF lowering "
                                "subset");
            }
        } else {
            if (cls == TypeClass::Array) {
                return fail(init->location,
                            "array global '" + global.name +
                                "' must be initialized by an initializer list or "
                                "null; whole-array copies are not supported in "
                                "this pass");
            }
            if (!lower_value_as(init, global.type, init->location)) return false;
            if (!emit_temp_store(temp_slot, global.type)) return false;
        }
        if (!emit_temp_load(temp_slot, global.type)) return false;
        if (!emit_root_address(global_root)) return false;
        emit(rcif::Opcode::Store, 0);
        return !failed_;
    }
    if (!lower_value_as(init, global.type, init->location)) return false;
    if (!emit_root_address(global_root)) return false;
    emit(rcif::Opcode::Store, 0);
    return !failed_;
}

bool Lowerer::emit_runtime_class_global_initializer(const GlobalEntry& global) {
    const ClassDecl* cls = direct_class_decl(global.type);
    if (!cls) {
        return fail(global.decl->location,
                    "class-object global '" + global.name +
                        "' has unknown class type " +
                        describe_type(global.type));
    }
    if (global.decl->init && !global.decl->copy_init) {
        return fail(global.decl->location,
                    "class-object global '" + global.name +
                        "' has an initializer expression; direct construction "
                        "or same-type copy initialization is required");
    }
    if (global.decl->has_ctor_init && !global.decl->constructor) {
        return fail(global.decl->location,
                    "class-object global '" + global.name +
                        "' has constructor arguments but no selected "
                        "constructor");
    }
    const TypePtr class_type = makeClassType(cls->name);
    AddressRoot root;
    root.is_global = true;
    root.symbol_id = global.symbol_id;
    root.type = class_type;
    const TypePtr object_pointer = makePointer(class_type);
    auto emit_address =
        [&](const TypePtr& target, const SourceLocation& location) -> bool {
        if (!emit_root_address(root)) return false;
        if (!same_value_type(object_pointer, target)) {
            if (!convert_to(object_pointer, target, location)) return false;
        }
        return !failed_;
    };
    if (global.decl->copy_init) {
        // M1D-B2b module-scope class copy initialization. This shares the
        // local copy-construction helper: a checker-selected user move/copy
        // constructor is called through the ordinary hidden-constructor ABI;
        // otherwise the implicit memberwise move/copy copies the declared
        // fields. An rvalue source (a function/method call temporary or a
        // method chain returning a class object) is materialized through the
        // same class-source path as a local rvalue source, so its owning
        // caller temporary is registered exactly once in the module-init scope
        // and destroyed before module teardown. `C g = make();` and
        // `C g(make());` therefore select a user move constructor or the
        // implicit memberwise move (const rvalues fall back to copy) without
        // running a default constructor; the object was zeroed by the init
        // function's first pass. The static vptr is written afterwards
        // like every other class global.
        if (!global.decl->copy_source) {
            return fail(global.decl->location,
                        "class-object global '" + global.name +
                            "' is a copy initialization with no source "
                            "expression");
        }
        const std::uint64_t target_pointer_slot = local_count_;
        ++local_count_;
        if (!emit_root_address(root)) return false;
        if (!emit_temp_store(target_pointer_slot, object_pointer)) {
            return false;
        }
        if (!emit_class_construct_into_pointer(
                target_pointer_slot, class_type, global.decl->copy_source,
                global.decl->constructor, global.decl->copy_source_const,
                global.decl->copy_rvalue, global.decl->location)) {
            return false;
        }
        if (!emit_vptr_store_global(cls->name, global.symbol_id,
                                        global.decl->location)) {
            return false;
        }
        return !failed_;
    }
    if (global.decl->constructor) {
        auto entry_found =
            member_entry_by_decl_.find(global.decl->constructor.get());
        if (entry_found == member_entry_by_decl_.end()) {
            return fail(global.decl->location,
                        "constructor of class '" + cls->name +
                            "' has no M1D lowering entry");
        }
        const FunctionEntry& entry = entries_[entry_found->second];
        const FunctionDecl& ctor = *global.decl->constructor;
        if (global.decl->ctor_args.size() > ctor.params.size()) {
            return fail(global.decl->location,
                        "too many constructor arguments for class '" +
                            cls->name + "'");
        }
        if (!emit_root_address(root)) return false;
        const std::string label = cls->name + "::" + cls->short_name;
        for (std::size_t i = 0; i < ctor.params.size(); ++i) {
            const bool present =
                i < global.decl->ctor_args.size() &&
                global.decl->ctor_args[i] != nullptr &&
                !(i < global.decl->ctor_arg_present.size() &&
                  global.decl->ctor_arg_present[i] == 0);
            if (!emit_bound_argument(
                    present ? global.decl->ctor_args[i] : nullptr, present,
                    ctor.params[i], label, i)) {
                return false;
            }
        }
        emit(rcif::Opcode::Call, 0,
             {rcif::Operand::symbol_id(entry.symbol_id)});
        if (failed_) return false;
    } else {
        // No user-declared constructor was selected. The implicit default
        // chain still runs a user-declared zero-argument base constructor when
        // one is reachable; a class with no constructors/bases needs no call
        // because the hidden init function zeroed the aggregate first.
        if (!emit_default_constructor_call(cls->name, emit_address,
                                           global.decl->location)) {
            return false;
        }
    }
    if (!emit_vptr_store_global(cls->name, global.symbol_id,
                                    global.decl->location)) {
        return false;
    }
    return !failed_;
}

bool Lowerer::emit_runtime_class_array_global_initializer(
    const GlobalEntry& global) {
    if (!is_class_object_array_type(global.decl->type)) {
        return fail(global.decl->location,
                    "internal lowering error: global '" + global.name +
                        "' is not a class array");
    }
    const ClassDecl* cls = direct_class_decl(global.decl->type->element);
    if (!cls) {
        return fail(global.decl->location,
                    "class array global '" + global.name +
                        "' has unknown class type " +
                        describe_type(global.decl->type->element));
    }
    if (global.decl->init &&
        global.decl->init->kind != ExprKind::InitList) {
        return fail(global.decl->location,
                    "class array global '" + global.name +
                        "' must be initialized with an aggregate initializer "
                        "list or default-constructed without an initializer");
    }
    if (global.decl->has_ctor_init) {
        return fail(global.decl->location,
                    "class array global '" + global.name +
                        "' has constructor arguments; class arrays do not take "
                        "constructor arguments");
    }
    if (global.decl->type->array_size <= 0) {
        return fail(global.decl->location,
                    "class array global '" + global.name +
                        "' has no fixed positive element count");
    }
    AddressRoot root;
    root.is_global = true;
    root.symbol_id = global.symbol_id;
    root.type = class_object_array_storage_type(global.decl->type);
    const std::uint64_t count =
        static_cast<std::uint64_t>(global.decl->type->array_size);
    if (global.decl->init) {
        std::vector<bool> supplied(static_cast<std::size_t>(count), false);
        std::vector<std::size_t> arg_targets(
            global.decl->init->args.size(), 0);
        for (std::size_t i = 0; i < global.decl->init->args.size(); ++i) {
            const int64_t target =
                initializer_target_index(global.decl->init, i);
            if (target < 0 || target >= global.decl->type->array_size) {
                return fail(global.decl->location,
                            "initializer target is out of range for class "
                            "array global '" + global.name + "'");
            }
            arg_targets[i] = static_cast<std::size_t>(target);
            supplied[arg_targets[i]] = true;
        }
        const TypePtr element_pointer_type =
            makePointer(makeClassType(cls->name));
        // The hidden module init function zeroes the whole global in its first
        // pass; supplied elements are then copy/move-constructed directly in
        // source order, and omitted elements default-construct in index order.
        for (std::size_t i = 0; i < global.decl->init->args.size(); ++i) {
            const ExprPtr& arg = global.decl->init->args[i];
            const std::size_t target = arg_targets[i];
            AddressStep step;
            step.kind = AddressStep::Kind::Element;
            step.index = static_cast<std::uint64_t>(target);
            std::vector<AddressStep> element_path{step};
            if (!arg ||
                (arg->kind == ExprKind::NullLiteral &&
                 arg->null_value)) {
                if (!emit_class_array_element_constructor(
                        global.decl, cls->name, root,
                        static_cast<std::uint64_t>(target),
                        global.decl->location)) {
                    return false;
                }
                if (!emit_vptr_store_array_element(
                        cls->name, root,
                        static_cast<std::uint64_t>(target),
                        global.decl->location)) {
                    return false;
                }
                continue;
            }
            const std::uint64_t target_slot = local_count_;
            ++local_count_;
            if (!emit_path_address(root, element_path)) return false;
            if (!emit_temp_store(target_slot, element_pointer_type)) {
                return false;
            }
            bool source_const = false;
            bool source_rvalue = false;
            classify_struct_source(arg, &source_const, &source_rvalue);
            if (!emit_class_construct_into_pointer(
                    target_slot, makeClassType(cls->name), arg,
                    arg->class_copy_ctor, source_const, source_rvalue,
                    arg->location)) {
                return false;
            }
            if (class_has_virtual_layout(cls->name)) {
                if (!emit_vptr_store_pointer(cls->name, target_slot,
                                                 element_pointer_type,
                                                 arg->location)) {
                    return false;
                }
            }
        }
        for (std::uint64_t i = 0; i < count; ++i) {
            if (supplied[static_cast<std::size_t>(i)]) continue;
            if (!emit_class_array_element_constructor(global.decl, cls->name,
                                                      root, i,
                                                      global.decl->location)) {
                return false;
            }
            if (!emit_vptr_store_array_element(cls->name, root, i,
                                                   global.decl->location)) {
                return false;
            }
        }
    } else {
        for (std::uint64_t i = 0; i < count; ++i) {
            if (!emit_class_array_element_constructor(global.decl, cls->name,
                                                      root, i,
                                                      global.decl->location)) {
                return false;
            }
            if (!emit_vptr_store_array_element(cls->name, root, i,
                                                   global.decl->location)) {
                return false;
            }
        }
    }
    return !failed_;
}

// D17 physical layout size (the same walk the D37/AOT layout performs over the
// materialized type records). Unlike compute_sizeof_type_impl, a polymorphic
// class always contributes its physical record (vptr + fields + padding), so a
// nested polymorphic class field is sized correctly. The checker-visible
// `sizeof` of a virtual class stays the logical class size.
bool Lowerer::compute_d17_type_size_impl(const TypePtr& type,
                                         const SourceLocation& location,
                                         std::int64_t& size,
                                         std::int64_t& align,
                                         std::vector<std::string>& stack) {
    if (!type) {
        return fail(location, "typeinfo size operand has no resolved type");
    }
    const auto align_up = [](std::int64_t value, std::int64_t alignment) {
        if (alignment <= 1) return value;
        const std::int64_t remainder = value % alignment;
        return remainder == 0 ? value : value + (alignment - remainder);
    };
    switch (type->kind) {
    case TypeKind::Void:
        size = 0;
        align = 1;
        return true;
    case TypeKind::Bool:
    case TypeKind::Char:
        size = 1;
        align = 1;
        return true;
    case TypeKind::Short:
        size = 2;
        align = 2;
        return true;
    case TypeKind::Int:
    case TypeKind::Float:
    case TypeKind::Enum:
        size = 4;
        align = 4;
        return true;
    case TypeKind::Long:
    case TypeKind::Double:
    case TypeKind::Pointer:
    case TypeKind::Reference:
    case TypeKind::Function:
        size = 8;
        align = 8;
        return true;
    case TypeKind::Array: {
        if (!type->element) {
            return fail(location,
                        "typeinfo size of an array with no element type");
        }
        std::int64_t element_size = 0;
        std::int64_t element_align = 1;
        if (!compute_d17_type_size_impl(type->element, location,
                                        element_size, element_align, stack)) {
            return false;
        }
        if (type->array_size < 0) {
            return fail(location,
                        "typeinfo size of an array with unknown length");
        }
        size = type->array_size * element_size;
        align = element_align;
        return true;
    }
    case TypeKind::Class: {
        const ClassDecl* decl = class_decl_by_name(type->name);
        if (!decl) {
            return fail(location,
                        "typeinfo size of unknown class type " +
                            describe_type(type));
        }
        const std::string key = "C:" + type->name;
        if (std::find(stack.begin(), stack.end(), key) != stack.end()) {
            return fail(location,
                        "typeinfo size of class type " + describe_type(type) +
                            " requires a recursive by-value layout");
        }
        stack.push_back(key);
        const std::vector<Field>* layout = fields_for_type(type);
        if (!layout) {
            stack.pop_back();
            return fail(location,
                        "class type " + describe_type(type) +
                            " has no materialized field layout");
        }
        if (layout->empty()) {
            size = 1;
            align = 1;
            stack.pop_back();
            return true;
        }
        std::int64_t offset = 0;
        std::int64_t max_align = 1;
        for (const Field& field : *layout) {
            const TypePtr storage = field_storage_type(type, field.type);
            std::int64_t field_size = 0;
            std::int64_t field_align = 1;
            if (!compute_d17_type_size_impl(storage, location, field_size,
                                            field_align, stack)) {
                stack.pop_back();
                return false;
            }
            offset = align_up(offset, field_align);
            offset += field_size;
            if (field_align > max_align) max_align = field_align;
        }
        size = align_up(offset, max_align);
        align = max_align;
        stack.pop_back();
        return true;
    }
    case TypeKind::Struct: {
        auto found = named_types_.find(type->name);
        if (found == named_types_.end() || !found->second.complete ||
            !found->second.struct_decl) {
            return fail(location,
                        "typeinfo size of unknown struct type " +
                            describe_type(type));
        }
        const StructDecl* decl = found->second.struct_decl.get();
        (void)decl;
        const std::vector<Field>* layout = fields_for_type(type);
        if (!layout) {
            return fail(location,
                        "typeinfo size of struct type " +
                            describe_type(type) + " has no field layout");
        }
        if (layout->empty()) {
            size = 1;
            align = 1;
            return true;
        }
        std::int64_t offset = 0;
        std::int64_t max_align = 1;
        for (const Field& field : *layout) {
            const TypePtr storage = field_storage_type(type, field.type);
            std::int64_t field_size = 0;
            std::int64_t field_align = 1;
            if (!compute_d17_type_size_impl(storage, location, field_size,
                                            field_align, stack)) {
                return false;
            }
            offset = align_up(offset, field_align);
            offset += field_size;
            if (field_align > max_align) max_align = field_align;
        }
        size = align_up(offset, max_align);
        align = max_align;
        return true;
    }
    case TypeKind::Nominal: {
        TypePtr underlying;
        auto found = named_types_.find(type->name);
        if (found != named_types_.end()) {
            if (!found->second.complete || !found->second.type_decl) {
                return fail(location,
                            "typeinfo size of incomplete nominal type " +
                                describe_type(type));
            }
            underlying = found->second.type_decl->underlying;
        } else if (type->is_complete) {
            underlying = type->element;
        }
        if (!underlying) {
            return fail(location,
                        "typeinfo size of nominal type " +
                            describe_type(type) + " has no underlying type");
        }
        return compute_d17_type_size_impl(underlying, location, size, align,
                                          stack);
    }
    default:
        break;
    }
    return fail(location,
                "typeinfo size of type " + describe_type(type) +
                    " is not supported");
}

// Fill one hidden typeinfo descriptor: kind, class_id, base_id, physical size,
// flags, base descriptor address and the NUL-terminated fully qualified name.
bool Lowerer::emit_typeinfo_initializer(const VirtualClassInfo& info) {
    if (info.typeinfo_global == static_cast<std::size_t>(-1)) return true;
    const ClassDecl* cls = class_decl_by_name(info.name);
    if (!cls) {
        return fail(SourceLocation{},
                    "internal lowering error: typeinfo class '" + info.name +
                        "' has no declaration");
    }
    if (info.name.size() >= format::typeinfo::kNameSize) {
        return fail(cls->location,
                    "class name '" + info.name +
                        "' is too long for the materialized typeinfo descriptor "
                        "(limit " +
                        std::to_string(format::typeinfo::kNameSize - 1) +
                        " characters)");
    }
    const GlobalEntry& global = globals_[info.typeinfo_global];
    const TypePtr typeinfo_type = makeStructType("$typeinfo");
    const std::uint64_t typeinfo_type_id = value_type_id(typeinfo_type);
    if (failed_) return false;
    const TypePtr typeinfo_pointer_type = makePointer(typeinfo_type);
    const std::uint64_t typeinfo_pointer_id =
        intern_pointer_type(typeinfo_type_id);
    if (failed_) return false;
    const std::uint64_t void_pointer_id =
        intern_pointer_type(intern_void_type());
    if (failed_) return false;
    const TypePtr long_type = makeScalar(TypeKind::Long);
    const std::uint64_t long_type_id = intern_scalar_type(long_type);
    if (failed_) return false;

    // Local temporary holding the descriptor address.
    const std::uint64_t target_slot = local_count_;
    ++local_count_;
    emit(rcif::Opcode::AddrGlobal, typeinfo_pointer_id,
         {rcif::Operand::symbol_id(global.symbol_id)});
    if (!emit_temp_store(target_slot, typeinfo_pointer_type)) return false;

    auto emit_field_value = [&](std::size_t field_index,
                                const TypePtr& field_type,
                                const std::function<bool()>& emit_value) -> bool {
        if (!emit_value()) return false;
        if (!emit_temp_load(target_slot, typeinfo_pointer_type)) return false;
        const std::uint64_t field_type_id = value_type_id(field_type);
        if (failed_) return false;
        const std::uint64_t field_pointer_id =
            intern_pointer_type(field_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::AddrField, field_pointer_id,
             {rcif::Operand::immediate(field_index)});
        emit(rcif::Opcode::Store, 0);
        return !failed_;
    };

    auto emit_long_field = [&](std::size_t field_index,
                               std::int64_t value) -> bool {
        if (!emit_field_value(
                field_index, long_type, [&]() -> bool {
                    const std::uint64_t constant_id =
                        intern_i64_constant(long_type, value);
                    if (failed_) return false;
                    emit(rcif::Opcode::Const, long_type_id,
                         {rcif::Operand::const_id(constant_id)});
                    return !failed_;
                })) {
            return false;
        }
        return true;
    };

    // kind / class_id / base_id / size / flags.
    if (!emit_long_field(format::typeinfo::kFieldKind,
                         cls->is_abstract
                             ? static_cast<std::int64_t>(
                                   format::typeinfo::kKindAbstractClass)
                             : static_cast<std::int64_t>(
                                   format::typeinfo::kKindClass))) {
        return false;
    }
    if (!emit_long_field(format::typeinfo::kFieldClassId,
                         static_cast<std::int64_t>(info.class_id))) {
        return false;
    }
    std::int64_t base_id = 0;
    const VirtualClassInfo* base_info = nullptr;
    if (cls->has_base) {
        auto base = virtual_classes_.find(cls->base_name);
        if (base != virtual_classes_.end()) {
            base_info = &base->second;
            base_id = static_cast<std::int64_t>(base->second.class_id);
        }
    }
    if (!emit_long_field(format::typeinfo::kFieldBaseId, base_id)) {
        return false;
    }
    std::int64_t physical_size = 0;
    std::int64_t physical_align = 1;
    std::vector<std::string> stack;
    if (!compute_d17_type_size_impl(makeClassType(info.name), cls->location,
                                    physical_size, physical_align, stack)) {
        return false;
    }
    if (!emit_long_field(format::typeinfo::kFieldSize, physical_size)) {
        return false;
    }
    std::uint64_t flags = format::typeinfo::kFlagPolymorphic;
    if (cls->is_final) flags |= format::typeinfo::kFlagFinal;
    if (info.virtual_destructor) {
        flags |= format::typeinfo::kFlagVirtualDestructor;
    }
    if (!emit_long_field(format::typeinfo::kFieldFlags,
                         static_cast<std::int64_t>(flags))) {
        return false;
    }

    // Base descriptor pointer (null stays zero from the initial zero pass).
    if (base_info &&
        base_info->typeinfo_global != static_cast<std::size_t>(-1)) {
        const GlobalEntry& base_global = globals_[base_info->typeinfo_global];
        if (!emit_field_value(
                format::typeinfo::kFieldBase,
                makePointer(makeScalar(TypeKind::Void)),
                [&]() -> bool {
                    emit(rcif::Opcode::AddrGlobal, typeinfo_pointer_id,
                         {rcif::Operand::symbol_id(base_global.symbol_id)});
                    emit(rcif::Opcode::Cast, void_pointer_id);
                    if (failed_) return false;
                    return !failed_;
                })) {
            return false;
        }
    }

    // Name bytes, including the terminating NUL.
    const TypePtr char_type = makeScalar(TypeKind::Char);
    const std::uint64_t char_type_id = intern_scalar_type(char_type);
    if (failed_) return false;
    const std::uint64_t char_pointer_id = intern_pointer_type(char_type_id);
    if (failed_) return false;
    const TypePtr name_array_type = makeArray(
        char_type, static_cast<std::int64_t>(format::typeinfo::kNameSize));
    const std::uint64_t name_array_type_id = value_type_id(name_array_type);
    if (failed_) return false;
    const std::uint64_t name_array_pointer_id =
        intern_pointer_type(name_array_type_id);
    if (failed_) return false;
    for (std::size_t i = 0; i <= info.name.size(); ++i) {
        const std::int64_t code =
            i < info.name.size()
                ? static_cast<std::int64_t>(
                      static_cast<unsigned char>(info.name[i]))
                : 0;
        const std::uint64_t char_constant =
            intern_i64_constant(char_type, code);
        if (failed_) return false;
        emit(rcif::Opcode::Const, char_type_id,
             {rcif::Operand::const_id(char_constant)});
        const std::uint64_t index_constant =
            intern_i64_constant(long_type, static_cast<std::int64_t>(i));
        if (failed_) return false;
        if (!emit_temp_load(target_slot, typeinfo_pointer_type)) return false;
        emit(rcif::Opcode::AddrField, name_array_pointer_id,
             {rcif::Operand::immediate(format::typeinfo::kFieldName)});
        emit(rcif::Opcode::Const, long_type_id,
             {rcif::Operand::const_id(index_constant)});
        emit(rcif::Opcode::AddrElem, char_pointer_id);
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
    }
    return !failed_;
}

// Fill one hidden vtable: element 0 is the typeinfo descriptor pointer (the
// slot at vtable[-1]); elements 1..N hold the pointer to each slot thunk. The
// object's vptr stores &element[1].
bool Lowerer::emit_vtable_initializer(const VirtualClassInfo& info) {
    if (info.vtable_global == static_cast<std::size_t>(-1)) return true;
    const GlobalEntry& global = globals_[info.vtable_global];
    if (info.typeinfo_global == static_cast<std::size_t>(-1)) return true;
    const GlobalEntry& typeinfo_global = globals_[info.typeinfo_global];
    const TypePtr table_type = global.type;
    const std::uint64_t table_type_id = value_type_id(table_type);
    if (failed_) return false;
    const TypePtr table_pointer_type = makePointer(table_type);
    const std::uint64_t table_pointer_id =
        intern_pointer_type(table_type_id);
    if (failed_) return false;
    const std::uint64_t vptr_type_id = value_type_id(vptr_value_type());
    if (failed_) return false;
    const std::uint64_t void_pointer_id =
        intern_pointer_type(intern_void_type());
    if (failed_) return false;
    const TypePtr long_type = makeScalar(TypeKind::Long);
    const std::uint64_t long_type_id = intern_scalar_type(long_type);
    if (failed_) return false;
    const TypePtr typeinfo_type = makeStructType("$typeinfo");
    const std::uint64_t typeinfo_pointer_id =
        intern_pointer_type(value_type_id(typeinfo_type));
    if (failed_) return false;

    const std::uint64_t table_slot = local_count_;
    ++local_count_;
    emit(rcif::Opcode::AddrGlobal, table_pointer_id,
         {rcif::Operand::symbol_id(global.symbol_id)});
    if (!emit_temp_store(table_slot, table_pointer_type)) return false;

    auto emit_table_slot_address = [&](std::uint64_t index) -> bool {
        const std::uint64_t index_constant =
            intern_i64_constant(long_type, static_cast<std::int64_t>(index));
        if (failed_) return false;
        if (!emit_temp_load(table_slot, table_pointer_type)) return false;
        emit(rcif::Opcode::Const, long_type_id,
             {rcif::Operand::const_id(index_constant)});
        emit(rcif::Opcode::AddrElem, vptr_type_id);
        return !failed_;
    };

    // vtable[0] = &$typeinfo$Class, stored as a void pointer.
    emit(rcif::Opcode::AddrGlobal, typeinfo_pointer_id,
         {rcif::Operand::symbol_id(typeinfo_global.symbol_id)});
    emit(rcif::Opcode::Cast, void_pointer_id);
    if (!emit_table_slot_address(0)) return false;
    emit(rcif::Opcode::Store, 0);
    if (failed_) return false;

    // vtable[1 + slot] = pointer to the slot's thunk.
    for (std::size_t index = 0; index < info.slot_ids.size(); ++index) {
        const VirtualSlotInfo& slot = virtual_slots_[info.slot_ids[index]];
        const FunctionEntry& thunk = entries_[info.entry_indices[index]];
        if (slot.function_pointer_type_id == 0) {
            return fail(SourceLocation{},
                        "internal lowering error: vtable slot '" + slot.name +
                            "' has no signature type");
        }
        emit(rcif::Opcode::LoadFunc, slot.function_pointer_type_id,
             {rcif::Operand::symbol_id(thunk.symbol_id)});
        emit(rcif::Opcode::Cast, void_pointer_id);
        if (failed_) return false;
        if (!emit_table_slot_address(1 + index)) return false;
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
    }
    return !failed_;
}

bool Lowerer::lower_global_init_function() {
    current_entry_ = nullptr;
    scopes_.clear();
    scopes_.emplace_back();
    destruction_scopes_.clear();
    destruction_scopes_.emplace_back();
    class_local_unsafe_context_ = false;
    local_count_ = 0;
    controls_.clear();
    next_block_id_ = 0;
    current_block_id_ = 0;
    terminated_ = false;

    rcif::FunctionBuilder builder(global_init_func_id_, 0);
    builder.target(static_cast<std::uint16_t>(rcif::TargetId::Portable))
        .unit(0)
        .flags(0);
    builder.begin_block(current_block_id_);
    next_block_id_ = 1;
    builder_ = &builder;

    // First pass: zero every runtime-initialized global in source order. This
    // mirrors the interpreter's default-initialization pass, so a later
    // global's initializer that reads an earlier/later runtime global sees
    // zero until that global's own initializer runs.
    for (const GlobalEntry& global : globals_) {
        if (global.init_kind != rcif::GlobalInitKind::Function) continue;
        AddressRoot root;
        root.is_global = true;
        root.symbol_id = global.symbol_id;
        root.type = global.type;
        if (!emit_zero_aggregate(root, global.type, {},
                                 global.decl
                                     ? global.decl->location
                                     : SourceLocation{})) {
            builder_ = nullptr;
            return false;
        }
    }
    // Materialized typeinfo/vtable globals are filled before any source global
    // is constructed: a user class global's constructor may make virtual calls,
    // and those must see the finalized tables.
    for (const GlobalEntry& global : globals_) {
        if (global.synthetic != GlobalEntry::SyntheticKind::Typeinfo) continue;
        auto info = virtual_classes_.find(global.synthetic_class);
        if (info == virtual_classes_.end()) continue;
        if (!emit_typeinfo_initializer(info->second)) {
            builder_ = nullptr;
            return false;
        }
    }
    for (const GlobalEntry& global : globals_) {
        if (global.synthetic != GlobalEntry::SyntheticKind::Vtable) continue;
        auto info = virtual_classes_.find(global.synthetic_class);
        if (info == virtual_classes_.end()) continue;
        if (!emit_vtable_initializer(info->second)) {
            builder_ = nullptr;
            return false;
        }
    }
    // M1E: string literal storage is filled before any source global's
    // initializer can decay it to a pointer or read its characters.
    for (const GlobalEntry& global : globals_) {
        if (global.synthetic != GlobalEntry::SyntheticKind::String) continue;
        if (!emit_string_global_initializer(global)) {
            builder_ = nullptr;
            return false;
        }
    }
    // Second pass: evaluate source initializers in source order.
    for (const GlobalEntry& global : globals_) {
        if (global.init_kind != rcif::GlobalInitKind::Function) continue;
        if (global.synthetic != GlobalEntry::SyntheticKind::None) continue;
        if (!emit_runtime_global_initializer(global)) {
            builder_ = nullptr;
            return false;
        }
    }
    if (!terminated_) {
        // M1D-B2b: temporaries materialized while evaluating global
        // initializers (for example class-returning call results passed to
        // constructors) are destroyed at the end of the hidden module init
        // function, before the module teardown list runs.
        if (!emit_scope_destructors(0, SourceLocation{})) {
            builder_ = nullptr;
            return false;
        }
        emit(rcif::Opcode::Ret, 0);
        terminated_ = true;
    }
    builder.locals(local_count_);
    builder_ = nullptr;
    module_.functions.push_back(builder.function());
    scopes_.clear();
    controls_.clear();
    return true;
}

// M1D-B2b module teardown: destroy every class-object global that has a
// destructor chain, in reverse declaration order (the order is the reverse of
// the hidden init function's construction order). The per-object chain is the
// same static chain class locals use, so a derived destructor runs before its
// base destructors and a virtual destructor behaves exactly as it does for a
// local of the same static class. Globals without a destructor chain emit no
// call. The function has symbol_id 0, takes no arguments, returns void and is
// marked only by kFunctionFlagModuleTeardown.
bool Lowerer::lower_global_teardown_function() {
    current_entry_ = nullptr;
    scopes_.clear();
    scopes_.emplace_back();
    destruction_scopes_.clear();
    destruction_scopes_.emplace_back();
    class_local_unsafe_context_ = false;
    local_count_ = 0;
    controls_.clear();
    next_block_id_ = 0;
    current_block_id_ = 0;
    terminated_ = false;

    rcif::FunctionBuilder builder(global_teardown_func_id_, 0);
    builder.target(static_cast<std::uint16_t>(rcif::TargetId::Portable))
        .unit(0)
        .flags(rcif::kFunctionFlagModuleTeardown);
    builder.begin_block(current_block_id_);
    next_block_id_ = 1;
    builder_ = &builder;

    for (auto it = globals_.rbegin(); it != globals_.rend(); ++it) {
        const GlobalEntry& global = *it;
        if (global.reference) continue;
        if (global.synthetic != GlobalEntry::SyntheticKind::None) continue;
        if (!global.decl || !global.decl->type) continue;
        DestructionEntry entry;
        entry.is_global = true;
        entry.global_symbol_id = global.symbol_id;
        if (global.decl->type->kind == TypeKind::Class) {
            entry.class_name = global.decl->type->name;
        } else if (global.decl->type->kind == TypeKind::Array &&
                   global.decl->type->element &&
                   global.decl->type->element->kind == TypeKind::Class) {
            entry.class_name = global.decl->type->element->name;
            entry.array_count =
                static_cast<std::uint64_t>(global.decl->type->array_size);
        } else if (type_contains_class_value(global.decl->type)) {
            entry.value_type = global.decl->type;
        } else {
            continue;
        }
        if (entry.value_type) {
            if (!type_needs_destruction(entry.value_type)) continue;
        } else if (!class_has_destructor_chain(entry.class_name)) {
            continue;
        }
        if (!emit_destructor_call(entry, global.decl->location)) {
            builder_ = nullptr;
            return false;
        }
    }
    if (!terminated_) {
        emit(rcif::Opcode::Ret, 0);
        terminated_ = true;
    }
    builder.locals(local_count_);
    builder_ = nullptr;
    module_.functions.push_back(builder.function());
    scopes_.clear();
    controls_.clear();
    return true;
}

bool Lowerer::lower_discarded_expression(const ExprPtr& expression) {
    if (!expression) return true;
    if (expression->kind == ExprKind::Assign) {
        if (expression->op != "=") {
            // Compound assignments always evaluate their lvalue address once
            // through a hidden temp, so the value form is never needed just
            // because the address chain contains a side effect.
            return lower_assignment(expression, false);
        }
        if (lvalue_requires_single_evaluation(expression->lhs)) {
            // Simple assignments through an index, pointer dereference or
            // pointer member are only representable as statements: the address
            // chain (including any index/pointer expressions) is emitted once
            // and no result value is materialized.
            return lower_assignment(expression, false);
        }
    }
    if (expression->kind == ExprKind::IncDec) {
        return lower_incdec(expression, false);
    }
    if (is_reference_returning_call(expression)) {
        // A discarded reference-returning call still produces its address;
        // discard the address without LOADing the target (this also permits
        // discarding a reference to an array, which has no whole-array value).
        if (!lower_call(expression)) return false;
        emit(rcif::Opcode::Pop, 0);
        return true;
    }
    if (!lower_expression(expression)) return false;
    if (!expression->type) {
        return fail(expression->location,
                    "expression statement has no resolved type");
    }
    if (expression->type->kind != TypeKind::Void) {
        emit(rcif::Opcode::Pop, 0);
    }
    return true;
}

bool Lowerer::lower_scoped_statement(const StmtPtr& statement,
                                       bool& falls_through) {
    push_scope();
    const bool saved_unsafe = class_local_unsafe_context_;
    class_local_unsafe_context_ = true;
    lower_statement(statement);
    class_local_unsafe_context_ = saved_unsafe;
    if (failed_) {
        pop_scope();
        return false;
    }
    falls_through = !terminated_;
    if (!terminated_) {
        if (!emit_scope_destructors(
                scopes_.size() - 1,
                statement ? statement->location : SourceLocation{})) {
            pop_scope();
            return false;
        }
    }
    pop_scope();
    return true;
}

bool Lowerer::lower_condition_in_temp_scope(const ExprPtr& expression,
                                            const char* context,
                                            const SourceLocation& location) {
    push_scope();
    if (!lower_condition(expression, context)) {
        pop_scope();
        return false;
    }
    if (!emit_scope_destructors(scopes_.size() - 1, location)) {
        pop_scope();
        return false;
    }
    pop_scope();
    return true;
}

bool Lowerer::lower_discarded_in_temp_scope(const ExprPtr& expression,
                                            const SourceLocation& location) {
    push_scope();
    if (!lower_discarded_expression(expression)) {
        pop_scope();
        return false;
    }
    if (!emit_scope_destructors(scopes_.size() - 1, location)) {
        pop_scope();
        return false;
    }
    pop_scope();
    return true;
}

bool Lowerer::lower_statement(const StmtPtr& statement) {
    if (!statement) return terminated_;

    switch (statement->kind) {
    case StmtKind::Block: {
        push_scope();
        const bool saved_unsafe = class_local_unsafe_context_;
        // Direct statements of a block are executed in order whenever the
        // block is entered, so class locals declared there have a well-defined
        // destructor scope.
        class_local_unsafe_context_ = false;
        for (const StmtPtr& child : statement->statements) {
            if (terminated_) break;
            lower_statement(child);
            if (failed_) {
                class_local_unsafe_context_ = saved_unsafe;
                pop_scope();
                return false;
            }
        }
        if (!terminated_) {
            if (!emit_scope_destructors(scopes_.size() - 1,
                                        statement->location)) {
                class_local_unsafe_context_ = saved_unsafe;
                pop_scope();
                return false;
            }
        }
        class_local_unsafe_context_ = saved_unsafe;
        pop_scope();
        return terminated_;
    }
    case StmtKind::VarDecl:
        if (!lower_local(statement->var)) return false;
        return terminated_;
    case StmtKind::Expr:
        if (!statement->expr) return terminated_;
        if (!lower_discarded_expression(statement->expr)) return false;
        return terminated_;
    case StmtKind::If:
        return lower_if(statement);
    case StmtKind::While:
        return lower_while(statement);
    case StmtKind::DoWhile:
        return lower_do_while(statement);
    case StmtKind::For:
        return lower_for(statement);
    case StmtKind::Switch:
        return lower_switch(statement);
    case StmtKind::Break:
        return lower_break(statement);
    case StmtKind::Continue:
        return lower_continue(statement);
    case StmtKind::Return: {
        const TypePtr& return_type = current_entry_->decl->return_type;
        if (return_type && return_type->kind == TypeKind::Void) {
            if (statement->expr) {
                return fail(statement->location,
                            "void function '" + current_entry_->decl->name +
                                "' cannot return a value in the M0 RCIF lowering pass");
            }
            if (!emit_scope_destructors(0, statement->location)) return false;
            emit(rcif::Opcode::Ret, 0);
            terminated_ = true;
            return true;
        }
        if (!statement->expr) {
            return fail(statement->location,
                        "non-void function '" + current_entry_->decl->name +
                            "' returns no value");
        }
        if (return_type && return_type->kind == TypeKind::Reference) {
            if (return_type->is_rvalue) {
                // M0 rvalue-reference returns return the target value, not a
                // persistent address. The Function/signature still records the
                // RvalueReference return type; RET uses the target value type
                // and no return temporary or global is created.
                const TypePtr& target = return_type->element;
                if (!target) {
                    return fail(statement->location,
                                "rvalue-reference return of function '" +
                                    current_entry_->decl->name +
                                    "' has no target type in the M0 RCIF "
                                    "lowering pass");
                }
                if (!lower_value_as(statement->expr, target,
                                    statement->expr->location)) {
                    return false;
                }
                const std::uint64_t target_type_id = value_type_id(target);
                if (failed_) return false;
                if (!emit_scope_destructors(0, statement->location)) return false;
                emit(rcif::Opcode::Ret, target_type_id);
                terminated_ = true;
                return true;
            }
            // A reference return yields the address of the returned lvalue.
            // The checker has already verified that the expression is an
            // lvalue of the target type (and const-correct); this pass only
            // emits the address chain. A class reference return records the
            // target pointer type (derived-to-base/const is a no-op CAST).
            if (!emit_reference_address(statement->expr,
                                        return_type->element,
                                        statement->location)) {
                return false;
            }
            if (!emit_scope_destructors(0, statement->location)) return false;
            emit(rcif::Opcode::Ret, current_entry_->return_type_id);
            terminated_ = true;
            return true;
        }
        if (return_type && return_type->kind == TypeKind::Class) {
            // M1D-B2b: returning a class object by value copy-constructs a
            // return object from the returned lvalue/expression with the
            // checker-selected user copy constructor (or implicit memberwise
            // copy). The return object travels by value to the caller, where
            // it is materialized as the caller-owned temporary; it is never
            // destroyed in the callee.
            const TypePtr storage_type = makeClassType(return_type->name);
            const bool source_const =
                statement->expr->class_copy_checked
                    ? statement->expr->class_copy_source_const
                    : (statement->expr->type &&
                       (statement->expr->type->is_const ||
                        !is_lvalue_expression(statement->expr)));
            const bool source_rvalue =
                statement->expr->class_copy_checked &&
                statement->expr->class_copy_rvalue;
            const std::uint64_t return_slot = local_count_;
            ++local_count_;
            if (!emit_class_copy_construct_into(
                    return_slot, storage_type, statement->expr,
                    statement->expr->class_copy_checked
                        ? statement->expr->class_copy_ctor
                        : nullptr,
                    source_const, source_rvalue,
                    statement->expr->location)) {
                return false;
            }
            if (!emit_temp_load(return_slot, storage_type)) return false;
            if (!convert_to(storage_type, return_type,
                            statement->expr->location)) {
                return false;
            }
            if (!emit_scope_destructors(0, statement->location)) return false;
            emit(rcif::Opcode::Ret, current_entry_->return_type_id);
            terminated_ = true;
            return true;
        }
        if (return_type && return_type->kind == TypeKind::Struct &&
            type_contains_class_value(return_type)) {
            // M1D-B2b: returning a struct that stores class objects by value
            // copy/move-constructs its class fields into the return object; no
            // default constructor runs and the return object is never destroyed
            // in the callee.
            const TypePtr storage_type =
                makeStructType(return_type->name);
            bool source_const = false;
            bool source_rvalue = false;
            classify_struct_source(statement->expr, &source_const,
                                   &source_rvalue);
            if (statement->return_move) source_rvalue = true;
            const std::uint64_t return_slot = local_count_;
            ++local_count_;
            if (!emit_struct_copy_construct_into_slot(
                    return_slot, storage_type, statement->expr, source_const,
                    source_rvalue, statement->expr->location)) {
                return false;
            }
            if (!emit_temp_load(return_slot, storage_type)) return false;
            if (!convert_to(storage_type, return_type,
                            statement->expr->location)) {
                return false;
            }
            if (!emit_scope_destructors(0, statement->location)) return false;
            emit(rcif::Opcode::Ret, current_entry_->return_type_id);
            terminated_ = true;
            return true;
        }
        if (!lower_value_as(statement->expr, return_type,
                            statement->expr->location)) {
            return false;
        }
        if (!emit_scope_destructors(0, statement->location)) return false;
        emit(rcif::Opcode::Ret, current_entry_->return_type_id);
        terminated_ = true;
        return true;
    }
    case StmtKind::Exit:
        return lower_exit(statement);
    case StmtKind::Empty:
    case StmtKind::Using:
    case StmtKind::Alias:
        return terminated_;
    }
    return fail(statement->location,
                "unsupported statement kind in the M0 RCIF lowering subset");
}

// ---------------------------------------------------------------------------
// Control-flow lowering
// ---------------------------------------------------------------------------

bool Lowerer::emit_bool_constant(bool value, const SourceLocation& location) {
    (void)location;
    const TypePtr bool_type = makeScalar(TypeKind::Bool);
    const std::uint64_t type_id = intern_scalar_type(bool_type);
    const std::uint64_t constant_id =
        intern_i64_constant(bool_type, value ? 1 : 0);
    if (failed_) return false;
    emit(rcif::Opcode::Const, type_id, {rcif::Operand::const_id(constant_id)});
    return !failed_;
}

bool Lowerer::lower_bool_value(const ExprPtr& expression, const char* context) {
    if (!expression) {
        return fail(SourceLocation{},
                    std::string(context) + " condition is missing from the AST");
    }
    // `null` is the zero value; the checker resolves it to bool in bool
    // contexts, and a hand-built Program may still carry the unresolved Null
    // type here. Emit the false bool constant without treating null as a
    // pointer.
    if (expression->kind == ExprKind::NullLiteral && expression->null_value) {
        return emit_bool_constant(false, expression->location);
    }
    if (!lower_expression(expression)) return false;
    if (!expression->type || expression->type->kind != TypeKind::Bool) {
        return fail(expression->location,
                    std::string(context) + " condition has type " +
                        describe_type(expression->type) +
                        ", but RCIF1 control flow requires a bool condition");
    }
    return true;
}

bool Lowerer::lower_condition(const ExprPtr& expression, const char* context) {
    return lower_bool_value(expression, context);
}

bool Lowerer::lower_if(const StmtPtr& statement) {
    if (!lower_condition(statement->cond, "if")) return false;

    const std::uint64_t then_block = allocate_block();
    const std::uint64_t else_block =
        statement->else_branch ? allocate_block() : 0;
    const std::uint64_t join_block = allocate_block();

    emit_cond_br(then_block, statement->else_branch ? else_block : join_block);

    begin_block(then_block);
    bool then_falls_through = false;
    if (!lower_scoped_statement(statement->then_branch, then_falls_through)) {
        return false;
    }
    if (then_falls_through) emit_br(join_block);

    bool else_falls_through = false;
    if (statement->else_branch) {
        begin_block(else_block);
        if (!lower_scoped_statement(statement->else_branch,
                                    else_falls_through)) {
            return false;
        }
        if (else_falls_through) emit_br(join_block);
    }

    const bool join_reachable = !statement->else_branch ||
                                then_falls_through || else_falls_through;
    begin_block(join_block);
    if (!join_reachable) {
        // Both branches left the current path. The join is structurally
        // unreachable; give it its required terminator and report the path as
        // terminated so following statements in this statement list are
        // ignored.
        emit_unreachable();
        return true;
    }
    return false;
}

bool Lowerer::lower_while(const StmtPtr& statement) {
    if (!statement->cond) {
        return fail(statement->location,
                    "while statement is missing its condition");
    }
    const std::uint64_t cond_block = allocate_block();
    const std::uint64_t body_block = allocate_block();
    const std::uint64_t end_block = allocate_block();

    emit_br(cond_block);

    begin_block(cond_block);
    if (!lower_condition_in_temp_scope(statement->cond, "while",
                                       statement->location)) {
        return false;
    }
    emit_cond_br(body_block, end_block);

    begin_block(body_block);
    controls_.push_back(ControlContext{ControlKind::Loop, end_block, cond_block,
                                       scopes_.size(), scopes_.size()});
    {
        bool falls_through = false;
        if (!lower_scoped_statement(statement->body, falls_through)) {
            controls_.pop_back();
            return false;
        }
    }
    controls_.pop_back();
    if (!terminated_) emit_br(cond_block);

    begin_block(end_block);
    return false;
}

bool Lowerer::lower_do_while(const StmtPtr& statement) {
    if (!statement->cond) {
        return fail(statement->location,
                    "do-while statement is missing its condition");
    }
    const std::uint64_t body_block = allocate_block();
    const std::uint64_t cond_block = allocate_block();
    const std::uint64_t end_block = allocate_block();

    emit_br(body_block);

    begin_block(body_block);
    controls_.push_back(ControlContext{ControlKind::Loop, end_block, cond_block,
                                       scopes_.size(), scopes_.size()});
    {
        bool falls_through = false;
        if (!lower_scoped_statement(statement->body, falls_through)) {
            controls_.pop_back();
            return false;
        }
    }
    controls_.pop_back();
    if (!terminated_) emit_br(cond_block);

    begin_block(cond_block);
    if (!lower_condition_in_temp_scope(statement->cond, "do-while",
                                       statement->location)) {
        return false;
    }
    emit_cond_br(body_block, end_block);

    begin_block(end_block);
    return false;
}

bool Lowerer::lower_for(const StmtPtr& statement) {
    // The for-init local is visible through the condition, body and step.
    push_scope();
    const std::size_t for_scope = scopes_.size() - 1;
    if (statement->init) {
        const bool saved_unsafe = class_local_unsafe_context_;
        class_local_unsafe_context_ = false;
        lower_statement(statement->init);
        class_local_unsafe_context_ = saved_unsafe;
        if (failed_) {
            pop_scope();
            return false;
        }
    }

    const bool for_has_destructors =
        !destruction_scopes_[for_scope].empty();
    const std::uint64_t cond_block = allocate_block();
    const std::uint64_t body_block = allocate_block();
    const std::uint64_t step_block = allocate_block();
    // The extra exit block exists only when the for-scope owns class locals
    // (a class local in the for-init). M0-only loops keep their original block
    // numbering and instruction stream byte-for-byte.
    const std::uint64_t exit_block =
        for_has_destructors ? allocate_block() : 0;
    const std::uint64_t end_block = allocate_block();

    emit_br(cond_block);

    begin_block(cond_block);
    if (statement->cond) {
        if (!lower_condition_in_temp_scope(statement->cond, "for",
                                           statement->location)) {
            pop_scope();
            return false;
        }
    } else if (!emit_bool_constant(true, statement->location)) {
        pop_scope();
        return false;
    }
    // The condition-false exit destroys the for-scope (for-init class objects)
    // before reaching the join. A break destroys the same scopes on its own
    // path and jumps straight to end_block, so cleanup is never run twice.
    emit_cond_br(body_block, for_has_destructors ? exit_block : end_block);

    begin_block(body_block);
    controls_.push_back(ControlContext{ControlKind::Loop, end_block, step_block,
                                       for_scope, for_scope + 1});
    {
        bool falls_through = false;
        if (!lower_scoped_statement(statement->body, falls_through)) {
            controls_.pop_back();
            pop_scope();
            return false;
        }
    }
    controls_.pop_back();
    if (!terminated_) emit_br(step_block);

    begin_block(step_block);
    if (statement->step) {
        if (!lower_discarded_in_temp_scope(statement->step,
                                           statement->location)) {
            pop_scope();
            return false;
        }
    }
    emit_br(cond_block);

    if (for_has_destructors) {
        begin_block(exit_block);
        if (!emit_scope_destructors(for_scope, statement->location)) {
            pop_scope();
            return false;
        }
        emit_br(end_block);
    }

    begin_block(end_block);
    pop_scope();
    return false;
}

bool Lowerer::lower_switch(const StmtPtr& statement) {
    if (!statement->cond) {
        return fail(statement->location,
                    "switch statement is missing its expression");
    }
    if (!lower_expression(statement->cond)) return false;
    const TypePtr switch_type = statement->cond->type;
    if (!is_integral_value_type(switch_type)) {
        return fail(statement->cond->location,
                    "switch expression type " + describe_type(switch_type) +
                        " is not a supported scalar integral type in the M0 RCIF "
                        "lowering pass");
    }

    // The switch expression is evaluated once into a hidden scalar temp local.
    const std::uint64_t temp_slot = local_count_;
    ++local_count_;
    const std::uint64_t temp_type_id = value_type_id(switch_type);
    const std::uint64_t temp_pointer_type = intern_pointer_type(temp_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, temp_pointer_type,
         {rcif::Operand::immediate(temp_slot)});
    emit(rcif::Opcode::Store, 0);

    std::vector<std::uint64_t> case_blocks;
    case_blocks.reserve(statement->cases.size());
    for (std::size_t i = 0; i < statement->cases.size(); ++i) {
        case_blocks.push_back(allocate_block());
    }
    const std::uint64_t end_block = allocate_block();

    std::vector<std::size_t> nondefault_cases;
    std::size_t default_index = std::size_t(-1);
    for (std::size_t i = 0; i < statement->cases.size(); ++i) {
        if (statement->cases[i].is_default) {
            default_index = i;
        } else {
            nondefault_cases.push_back(i);
        }
    }
    const std::uint64_t fallback_block =
        default_index == std::size_t(-1) ? end_block
                                         : case_blocks[default_index];

    std::vector<std::uint64_t> dispatch_blocks;
    for (std::size_t i = 1; i < nondefault_cases.size(); ++i) {
        dispatch_blocks.push_back(allocate_block());
    }

    if (nondefault_cases.empty()) {
        emit_br(fallback_block);
    } else {
        for (std::size_t k = 0; k < nondefault_cases.size(); ++k) {
            if (k > 0) begin_block(dispatch_blocks[k - 1]);
            const std::size_t case_index = nondefault_cases[k];
            if (!emit_switch_case_test(switch_type, temp_slot,
                                       statement->cases[case_index])) {
                return false;
            }
            const std::uint64_t next_block =
                k + 1 < nondefault_cases.size() ? dispatch_blocks[k]
                                                : fallback_block;
            emit_cond_br(case_blocks[case_index], next_block);
        }
    }

    push_scope();
    const std::size_t switch_scope = scopes_.size() - 1;
    controls_.push_back(ControlContext{ControlKind::Switch, end_block, 0,
                                       switch_scope, switch_scope});
    for (std::size_t i = 0; i < statement->cases.size(); ++i) {
        begin_block(case_blocks[i]);
        // M1D-B2b: each case body is its own destruction scope for class
        // return temporaries. A fallthrough destroys them at the end of the
        // case; break/continue/return leave through the existing scope
        // cleanup that destroys this case scope too.
        push_scope();
        const std::size_t case_scope = scopes_.size() - 1;
        for (const StmtPtr& child : statement->cases[i].statements) {
            if (terminated_) break;
            {
                const bool saved_unsafe = class_local_unsafe_context_;
                class_local_unsafe_context_ = true;
                lower_statement(child);
                class_local_unsafe_context_ = saved_unsafe;
            }
            if (failed_) {
                controls_.pop_back();
                pop_scope();
                pop_scope();
                return false;
            }
        }
        if (!terminated_) {
            if (!emit_scope_destructors(case_scope, statement->location)) {
                controls_.pop_back();
                pop_scope();
                pop_scope();
                return false;
            }
            pop_scope();
            if (i + 1 < statement->cases.size()) {
                emit_br(case_blocks[i + 1]);
            } else {
                // Normal fallthrough leaves the switch scope; break paths
                // already destroyed it and branch directly to end_block.
                if (!emit_scope_destructors(switch_scope,
                                            statement->location)) {
                    controls_.pop_back();
                    pop_scope();
                    return false;
                }
                emit_br(end_block);
            }
        } else {
            pop_scope();
        }
    }
    begin_block(end_block);
    controls_.pop_back();
    pop_scope();
    return false;
}

bool Lowerer::emit_switch_case_test(const TypePtr& switch_type,
                                    std::uint64_t temp_slot,
                                    const SwitchCase& entry) {
    const TypePtr label_type =
        (entry.label && entry.label->type) ? entry.label->type : switch_type;
    if (!is_integral_value_type(label_type)) {
        return fail(entry.location,
                    "case label type " + describe_type(label_type) +
                        " is not a supported scalar integral type in the M0 RCIF "
                        "lowering pass");
    }
    const TypePtr compare_type = common_scalar_type(switch_type, label_type);
    if (!compare_type) {
        return fail(entry.location,
                    "switch comparison between " + describe_type(switch_type) +
                        " and " + describe_type(label_type) +
                        " is not supported by the M0 RCIF lowering subset");
    }

    const std::uint64_t temp_type_id = value_type_id(switch_type);
    emit(rcif::Opcode::Local, temp_type_id,
         {rcif::Operand::immediate(temp_slot)});
    if (!convert_to(switch_type, compare_type, entry.location)) return false;

    std::uint64_t constant_id = 0;
    if (is_unsigned_capable(label_type->kind) && label_type->is_unsigned) {
        constant_id = intern_u64_constant(
            label_type, static_cast<std::uint64_t>(entry.constant_value));
    } else {
        constant_id = intern_i64_constant(label_type, entry.constant_value);
    }
    if (failed_) return false;
    emit(rcif::Opcode::Const, value_type_id(label_type),
         {rcif::Operand::const_id(constant_id)});
    if (!convert_to(label_type, compare_type, entry.location)) return false;

    emit(rcif::Opcode::Eq, intern_scalar_type(makeScalar(TypeKind::Bool)));
    return !failed_;
}

bool Lowerer::lower_break(const StmtPtr& statement) {
    if (controls_.empty()) {
        return fail(statement->location,
                    "break is not inside a loop or switch");
    }
    const ControlContext& context = controls_.back();
    if (!emit_scope_destructors(context.break_scope, statement->location)) {
        return false;
    }
    emit_br(context.break_target);
    return true;
}

bool Lowerer::lower_continue(const StmtPtr& statement) {
    for (auto it = controls_.rbegin(); it != controls_.rend(); ++it) {
        if (it->kind == ControlKind::Loop) {
            if (!emit_scope_destructors(it->continue_scope,
                                        statement->location)) {
                return false;
            }
            emit_br(it->continue_target);
            return true;
        }
    }
    return fail(statement->location,
                "continue is not inside a loop");
}

bool Lowerer::lower_exit(const StmtPtr& statement) {
    if (!statement->expr) {
        return fail(statement->location,
                    "exit statement has no exit-code expression in the M0 RCIF "
                    "lowering pass");
    }
    // EXIT pops one integer exit-code value; it has no result type
    // (type_ref 0) and does not add a host call or import. The code can be any
    // M0 integer/enum expression; bool and floating types are not integers.
    if (!lower_expression(statement->expr)) return false;
    const TypePtr& code_type = statement->expr->type;
    if (!code_type || !is_integral_value_type(code_type) ||
        code_type->kind == TypeKind::Bool) {
        return fail(statement->location,
                    "exit code has type " + describe_type(code_type) +
                        ", but exit requires an integer expression in the M0 "
                        "RCIF lowering pass");
    }
    // EXIT terminates the current path like return/break/continue. D17's
    // frozen static terminator set does not contain the pseudo opcode EXIT, so
    // the block is closed with UNREACHABLE after it; following statements on
    // the path are ignored.
    emit(rcif::Opcode::Exit, 0);
    emit(rcif::Opcode::Unreachable, 0);
    terminated_ = true;
    return true;
}

bool Lowerer::lower_local(const VariableDeclPtr& var) {
    if (!var) {
        return fail(SourceLocation{}, "incomplete local variable declaration");
    }
    if (var->type && var->type->kind == TypeKind::Class) {
        return lower_class_local(var);
    }
    if (is_class_object_array_type(var->type)) {
        return lower_class_array_local(var);
    }
    if (var->type && var->type->kind == TypeKind::Reference) {
        if (var->type->is_rvalue) {
            return fail(var->location,
                        "local variable '" + var->name + "' has type " +
                            describe_type(var->type) +
                            " (an rvalue reference); rvalue reference locals "
                            "(including auto&&) are not supported by the M0 RCIF "
                            "lowering subset (rvalue references are limited to "
                            "function parameters and returns)");
        }
        TypePtr target;
        if (!validate_reference_type(
                var->type, var->location,
                "local variable '" + var->name + "' has type " +
                    describe_type(var->type),
                target)) {
            return false;
        }
        if (!var->init) {
            return fail(var->location,
                        "reference local '" + var->name +
                            "' must be initialized by an lvalue; reference "
                            "zero-initialization is not supported in the M0 RCIF "
                            "lowering subset");
        }
        if (var->init->kind == ExprKind::InitList) {
            return fail(var->init->location,
                        "reference local '" + var->name +
                            "' cannot be initialized by an initializer list in "
                            "the M0 RCIF lowering subset");
        }
        // Bind the reference before declaring it visible in the scope. The
        // binding slot stores the target's address, never a copy of the target
        // value; a non-lvalue initializer is rejected by emit_lvalue_address.
        const std::uint64_t slot = local_count_;
        ++local_count_;
        if (!emit_lvalue_address(var->init)) return false;
        const std::uint64_t target_type_id = value_type_id(target);
        if (failed_) return false;
        const std::uint64_t target_pointer_id =
            intern_pointer_type(target_type_id);
        if (failed_) return false;
        if (target && target->kind == TypeKind::Class) {
            // M1D-A: bind derived-to-base (and const) class references by
            // recording the target pointer type; the address is unchanged
            // because the base subobject is at offset 0.
            emit(rcif::Opcode::Cast, target_pointer_id);
        }
        const std::uint64_t slot_pointer_id =
            intern_pointer_type(target_pointer_id);
        if (failed_) return false;
        emit(rcif::Opcode::AddrLocal, slot_pointer_id,
             {rcif::Operand::immediate(slot)});
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
        LocalSlot local;
        local.type = target;
        local.slot = slot;
        local.reference = true;
        declare_local(var->name, local);
        return true;
    }
    const TypeClass type_class = classify_type(var->type);
    if (type_class != TypeClass::Scalar && type_class != TypeClass::Enum &&
        type_class != TypeClass::NominalScalar &&
        type_class != TypeClass::Pointer &&
        type_class != TypeClass::Function &&
        type_class != TypeClass::NominalPointer &&
        type_class != TypeClass::Struct &&
        type_class != TypeClass::NominalStruct &&
        type_class != TypeClass::Array &&
        type_class != TypeClass::NominalArray) {
        return fail(var->location,
                    "local variable '" + var->name + "' has type " +
                        describe_type(var->type) +
                        ", which is not a supported scalar, pointer, struct or "
                        "fixed array type in the M0 RCIF lowering pass");
    }

    const std::uint64_t slot = local_count_;
    ++local_count_;
    AddressRoot root;
    root.is_global = false;
    root.slot = slot;
    root.type = var->type;

    if (type_class == TypeClass::NominalArray) {
        // A nominal over a fixed array has array storage plus the first-class
        // aggregate value ABI: no initializer is the zero aggregate, an
        // initializer list initializes the backing array, and any other value
        // (another nominal array, a call result, a cast) is a whole-value
        // aggregate copy.
        if (!var->init) {
            if (!emit_zero_aggregate(root, var->type, {}, var->location)) {
                return false;
            }
        } else if (var->init->kind == ExprKind::NullLiteral &&
                   var->init->null_value) {
            if (!emit_zero_aggregate(root, var->type, {}, var->init->location)) {
                return false;
            }
        } else if (var->init->kind == ExprKind::InitList) {
            const TypePtr backing = backing_array_type(var->type);
            if (!backing ||
                !emit_array_initializer_list(root, backing, var->init, {})) {
                return false;
            }
        } else {
            if (!lower_value_as(var->init, var->type, var->init->location)) {
                return false;
            }
            if (!emit_root_address(root)) return false;
            emit(rcif::Opcode::Store, 0);
            if (failed_) return false;
        }
        LocalSlot local;
        local.type = var->type;
        local.slot = slot;
        declare_local(var->name, local);
        return true;
    }

    if (type_class == TypeClass::Array) {
        const bool class_containing = type_contains_class_value(var->type);
        auto emit_root_pointer =
            [&](const TypePtr& target,
                const SourceLocation& location) -> bool {
            if (!emit_root_address(root)) return false;
            const TypePtr root_pointer = makePointer(var->type);
            if (!same_value_type(root_pointer, target)) {
                const std::uint64_t target_id = value_type_id(target);
                if (failed_) return false;
                emit(rcif::Opcode::Cast, target_id);
                if (failed_) return false;
            }
            return !failed_;
        };
        if (!var->init) {
            if (!emit_zero_aggregate(root, var->type, {}, var->location)) {
                return false;
            }
            if (class_containing &&
                !emit_default_construct_aggregate(var->type, emit_root_pointer,
                                                  var->location)) {
                return false;
            }
        } else if (var->init->kind == ExprKind::InitList) {
            if (!emit_array_initializer_list(root, var->type, var->init, {})) {
                return false;
            }
        } else if (var->init->kind == ExprKind::NullLiteral &&
                   var->init->null_value) {
            // null is the zero value for an array initializer; class fields
            // still default-construct.
            if (!emit_zero_aggregate(root, var->type, {}, var->init->location)) {
                return false;
            }
            if (class_containing &&
                !emit_default_construct_aggregate(var->type, emit_root_pointer,
                                                  var->init->location)) {
                return false;
            }
        } else {
            return fail(var->init->location,
                        "array local '" + var->name +
                            "' must be initialized by an initializer list or null; "
                            "whole-array copies are not supported in this pass");
        }
        if (type_needs_destruction(var->type)) {
            if (destruction_scopes_.empty()) {
                return fail(var->location,
                            "internal lowering error: no active scope for "
                            "struct array local '" + var->name + "'");
            }
            DestructionEntry entry;
            entry.slot = slot;
            entry.value_type = var->type;
            destruction_scopes_.back().push_back(std::move(entry));
        }
        LocalSlot local;
        local.type = var->type;
        local.slot = slot;
        declare_local(var->name, local);
        return true;
    }

    if (type_class == TypeClass::Struct ||
        type_class == TypeClass::NominalStruct) {
        const bool class_containing =
            type_class == TypeClass::Struct &&
            type_contains_class_value(var->type);
        auto emit_root_pointer =
            [&](const TypePtr& target,
                const SourceLocation& location) -> bool {
            if (!emit_root_address(root)) return false;
            const TypePtr root_pointer = makePointer(var->type);
            if (!same_value_type(root_pointer, target)) {
                const std::uint64_t target_id = value_type_id(target);
                if (failed_) return false;
                emit(rcif::Opcode::Cast, target_id);
                if (failed_) return false;
            }
            return !failed_;
        };
        if (!var->init) {
            if (!emit_zero_aggregate(root, var->type, {}, var->location)) {
                return false;
            }
            if (class_containing &&
                !emit_default_construct_aggregate(var->type, emit_root_pointer,
                                                  var->location)) {
                return false;
            }
        } else if (var->init->kind == ExprKind::InitList) {
            if (type_class != TypeClass::Struct) {
                return fail(var->init->location,
                            "initializer list for nominal type " +
                                describe_type(var->type) +
                                " is not supported by the M0 RCIF lowering subset");
            }
            if (!emit_struct_initializer_list(root, var->type, var->init, {})) {
                return false;
            }
        } else if (var->init->kind == ExprKind::NullLiteral &&
                   var->init->null_value && class_containing) {
            if (!emit_zero_aggregate(root, var->type, {}, var->init->location)) {
                return false;
            }
            if (!emit_default_construct_aggregate(var->type,
                                                  emit_root_pointer,
                                                  var->init->location)) {
                return false;
            }
        } else if (class_containing) {
            bool source_const = false;
            bool source_rvalue = false;
            classify_struct_source(var->init, &source_const, &source_rvalue);
            if (!emit_struct_copy_construct_into_slot(
                    slot, var->type, var->init, source_const, source_rvalue,
                    var->init->location)) {
                return false;
            }
        } else {
            if (!lower_value_as(var->init, var->type, var->init->location)) {
                return false;
            }
            if (!emit_root_address(root)) return false;
            emit(rcif::Opcode::Store, 0);
            if (failed_) return false;
        }
        if (type_class == TypeClass::Struct &&
            type_needs_destruction(var->type)) {
            if (destruction_scopes_.empty()) {
                return fail(var->location,
                            "internal lowering error: no active scope for "
                            "struct local '" + var->name + "'");
            }
            DestructionEntry entry;
            entry.slot = slot;
            entry.value_type = var->type;
            destruction_scopes_.back().push_back(std::move(entry));
        }
        LocalSlot local;
        local.type = var->type;
        local.slot = slot;
        declare_local(var->name, local);
        return true;
    }

    if (var->init && var->init->kind == ExprKind::InitList) {
        return fail(var->init->location,
                    "initializer lists are not supported by the M0 RCIF lowering "
                    "subset");
    }

    if (var->init) {
        if (!lower_value_as(var->init, var->type, var->init->location)) {
            return false;
        }
    } else {
        if (!emit_zero_constant(var->type, var->location)) return false;
    }

    if (!emit_root_address(root)) return false;
    emit(rcif::Opcode::Store, 0);

    LocalSlot local;
    local.type = var->type;
    local.slot = slot;
    declare_local(var->name, local);
    return true;
}

// ---------------------------------------------------------------------------
// M1B class lowering (hidden `this`-parameter free functions)
// ---------------------------------------------------------------------------

TypePtr Lowerer::class_this_type(const std::string& class_name,
                                 bool is_const) const {
    TypePtr class_type = makeClassType(class_name);
    class_type->is_const = is_const;
    return makePointer(class_type);
}

// M1D-B2b: copy the declared class fields from a class-value temporary into a
// target object addressed through a pointer temporary. Synthetic padding and
// the hidden vptr field are not copied, so a base-subobject assignment
// never clobbers derived fields that share base tail padding and never changes
// the target's vptr.
bool Lowerer::emit_class_copy_fields(const TypePtr& class_type,
                                     std::uint64_t source_slot,
                                     std::uint64_t target_address_slot,
                                     bool constructing, bool source_const,
                                     bool moving,
                                     const SourceLocation& location) {
    const ClassDecl* cls = direct_class_decl(class_type);
    if (!cls) {
        return fail(location,
                    "class copy of unknown class type " +
                        describe_type(class_type));
    }
    const TypePtr object_type = makeClassType(cls->name);
    const TypePtr object_pointer_type = makePointer(object_type);
    const std::uint64_t object_pointer_id =
        value_type_id(object_pointer_type);
    if (failed_) return false;
    const std::uint64_t source_value_pointer_id =
        value_type_id(makePointer(class_type));
    if (failed_) return false;
    // Normalize both object addresses to the non-const class record so the
    // recursive copy can add field offsets with the shared field layout.
    std::uint64_t source_pointer_slot = local_count_;
    ++local_count_;
    emit(rcif::Opcode::AddrLocal, source_value_pointer_id,
         {rcif::Operand::immediate(source_slot)});
    if (source_value_pointer_id != object_pointer_id) {
        emit(rcif::Opcode::Cast, object_pointer_id);
    }
    if (!emit_temp_store(source_pointer_slot, object_pointer_type)) {
        return false;
    }
    const std::uint64_t target_pointer_slot = local_count_;
    ++local_count_;
    if (!emit_temp_load(target_address_slot, makePointer(class_type))) {
        return false;
    }
    if (source_value_pointer_id != object_pointer_id) {
        emit(rcif::Opcode::Cast, object_pointer_id);
    }
    if (!emit_temp_store(target_pointer_slot, object_pointer_type)) {
        return false;
    }
    return emit_class_copy_object(cls->name, source_pointer_slot,
                                  target_pointer_slot, constructing,
                                  source_const, moving, location);
}

bool Lowerer::emit_class_assignment_call(
    const FunctionDeclPtr& selected, std::uint64_t target_pointer_slot,
    const TypePtr& target_pointer_type, std::uint64_t source_pointer_slot,
    const TypePtr& source_pointer_type, const SourceLocation& location) {
    if (!selected || !selected->is_operator_assign) {
        return fail(location,
                    "class assignment call has no user assignment operator");
    }
    auto entry_found = member_entry_by_decl_.find(selected.get());
    if (entry_found == member_entry_by_decl_.end()) {
        return fail(location,
                    "assignment operator of class '" + selected->owner_class +
                        "' has no M1D lowering entry");
    }
    const FunctionEntry& entry = entries_[entry_found->second];
    if (entry.decl->params.size() != 2 || selected->params.size() != 1) {
        return fail(location,
                    "assignment operator of class '" + selected->owner_class +
                        "' has an invalid hidden signature");
    }
    const TypePtr& arg_param = selected->params[0].type;
    if (!arg_param || arg_param->kind != TypeKind::Reference ||
        !arg_param->element) {
        return fail(location,
                    "assignment operator of class '" + selected->owner_class +
                        "' does not take a reference parameter");
    }
    const TypePtr argument_pointer = makePointer(arg_param->element);
    const std::uint64_t this_id = value_type_id(entry.decl->params[0].type);
    const std::uint64_t argument_id = value_type_id(argument_pointer);
    const std::uint64_t target_id = value_type_id(target_pointer_type);
    const std::uint64_t source_id = value_type_id(source_pointer_type);
    if (failed_) return false;
    if (!emit_temp_load(target_pointer_slot, target_pointer_type)) return false;
    if (target_id != this_id) {
        emit(rcif::Opcode::Cast, this_id);
        if (failed_) return false;
    }
    if (!emit_temp_load(source_pointer_slot, source_pointer_type)) return false;
    if (source_id != argument_id) {
        emit(rcif::Opcode::Cast, argument_id);
        if (failed_) return false;
    }
    emit(rcif::Opcode::Call, entry.return_type_id,
         {rcif::Operand::symbol_id(entry.symbol_id)});
    if (failed_) return false;
    // The selected operator returns C& (the receiver). The assignment
    // expression's own value is produced by the caller from the receiver
    // address, so discard this reference result.
    emit(rcif::Opcode::Pop, 0);
    return !failed_;
}

bool Lowerer::emit_class_copy_object(const std::string& class_name,
                                     std::uint64_t source_pointer_slot,
                                     std::uint64_t target_pointer_slot,
                                     bool constructing, bool source_const,
                                     bool moving,
                                     const SourceLocation& location) {
    const ClassDecl* cls = class_decl_by_name(class_name);
    if (!cls) {
        return fail(location,
                    "class copy of unknown class type '" + class_name + "'");
    }
    const TypePtr object_type = makeClassType(class_name);
    const TypePtr object_pointer_type = makePointer(object_type);
    const std::uint64_t object_pointer_id =
        value_type_id(object_pointer_type);
    if (failed_) return false;
    const std::vector<Field>* layout = fields_for_type(object_type);
    if (!layout) {
        return fail(location,
                    "class '" + class_name +
                        "' has no flattened field layout in the lowering pass");
    }
    const std::vector<Field>& declared_fields =
        cls->all_fields.empty() ? cls->fields : cls->all_fields;
    for (const Field& field : declared_fields) {
        std::uint64_t field_index = 0;
        bool found = false;
        for (std::size_t i = 0; i < layout->size(); ++i) {
            if ((*layout)[i].name == field.name) {
                field_index = static_cast<std::uint64_t>(i);
                found = true;
                break;
            }
        }
        if (!found) {
            return fail(location,
                        "internal lowering error: class field '" + field.name +
                            "' of '" + class_name +
                            "' is missing from the D17 class layout");
        }
        const TypePtr storage_type =
            field_storage_type(object_type, field.type);
        const std::uint64_t storage_type_id = value_type_id(storage_type);
        if (failed_) return false;
        const std::uint64_t field_pointer_type_id =
            intern_pointer_type(storage_type_id);
        if (failed_) return false;
        if (field.type && field.type->kind == TypeKind::Class) {
            const bool field_source_const =
                source_const || field.type->is_const || field.is_const;
            FunctionDeclPtr selected;
            if (constructing) {
                if (moving && !field_source_const) {
                    selected = field.move_ctor;
                } else if (moving) {
                    selected = field.const_move_ctor;
                    if (!selected) selected = field.const_copy_ctor;
                } else {
                    selected =
                        field_source_const ? field.const_copy_ctor
                                           : field.copy_ctor;
                }
            }
            const bool has_user_copy =
                field.copy_ctor || field.const_copy_ctor;
            const bool field_moving = moving && !field_source_const;
            if (constructing && selected) {
                auto entry_found =
                    member_entry_by_decl_.find(selected.get());
                if (entry_found == member_entry_by_decl_.end()) {
                    return fail(location,
                                "copy constructor of class '" +
                                    field.type->name +
                                    "' has no M1D lowering entry");
                }
                const FunctionEntry& ctor_entry =
                    entries_[entry_found->second];
                const FunctionDecl& ctor = *selected;
                if (!emit_temp_load(target_pointer_slot,
                                    object_pointer_type)) {
                    return false;
                }
                emit(rcif::Opcode::AddrField, field_pointer_type_id,
                     {rcif::Operand::immediate(field_index)});
                const TypePtr& target_this = ctor_entry.decl->params[0].type;
                const std::uint64_t target_this_id =
                    value_type_id(target_this);
                if (failed_) return false;
                if (field_pointer_type_id != target_this_id) {
                    emit(rcif::Opcode::Cast, target_this_id);
                    if (failed_) return false;
                }
                if (!emit_temp_load(source_pointer_slot,
                                    object_pointer_type)) {
                    return false;
                }
                emit(rcif::Opcode::AddrField, field_pointer_type_id,
                     {rcif::Operand::immediate(field_index)});
                if (ctor.params.empty() ||
                    ctor.params[0].type->kind != TypeKind::Reference ||
                    !ctor.params[0].type->element) {
                    return fail(location,
                                "copy constructor of class '" +
                                    field.type->name +
                                    "' does not have a reference parameter");
                }
                const TypePtr argument_pointer =
                    makePointer(ctor.params[0].type->element);
                const std::uint64_t argument_pointer_id =
                    value_type_id(argument_pointer);
                if (failed_) return false;
                if (field_pointer_type_id != argument_pointer_id) {
                    emit(rcif::Opcode::Cast, argument_pointer_id);
                    if (failed_) return false;
                }
                emit(rcif::Opcode::Call, 0,
                     {rcif::Operand::symbol_id(ctor_entry.symbol_id)});
                if (failed_) return false;
                continue;
            }
            if (constructing && has_user_copy && !selected &&
                !field_moving) {
                return fail(location,
                            "class field '" + field.name + "' of '" +
                                class_name +
                                "' has no usable copy constructor for this "
                                "copy construction");
            }
            // Recursive memberwise copy for a field class without a user copy
            // constructor, or for copy assignment (which never calls a
            // constructor). Both recursive addresses are normalized to the
            // non-const field class record.
            const TypePtr field_object_pointer_type =
                makePointer(makeClassType(field.type->name));
            const std::uint64_t field_object_pointer_id =
                value_type_id(field_object_pointer_type);
            if (failed_) return false;
            const std::uint64_t source_field_slot = local_count_;
            ++local_count_;
            const std::uint64_t target_field_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(source_pointer_slot, object_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(field_index)});
            if (failed_) return false;
            if (field_pointer_type_id != field_object_pointer_id) {
                emit(rcif::Opcode::Cast, field_object_pointer_id);
                if (failed_) return false;
            }
            if (!emit_temp_store(source_field_slot,
                                 field_object_pointer_type)) {
                return false;
            }
            if (!emit_temp_load(target_pointer_slot, object_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(field_index)});
            if (failed_) return false;
            if (field_pointer_type_id != field_object_pointer_id) {
                emit(rcif::Opcode::Cast, field_object_pointer_id);
                if (failed_) return false;
            }
            if (!emit_temp_store(target_field_slot,
                                 field_object_pointer_type)) {
                return false;
            }
            if (!constructing) {
                // Default copy/move assignment recurses into a class field
                // through the field class's own user assignment operator when
                // one is declared, otherwise memberwise.
                FunctionDeclPtr assignment_op;
                bool has_user_assignment = false;
                if (field_moving) {
                    assignment_op = field.move_assign;
                    has_user_assignment = field.has_move_assign;
                } else {
                    assignment_op = field_source_const
                                        ? field.const_copy_assign
                                        : field.copy_assign;
                    has_user_assignment = field.has_copy_assign;
                }
                if (assignment_op) {
                    if (assignment_op->is_deleted) {
                        return fail(location,
                                    "use of deleted assignment operator of "
                                    "class '" + field.type->name +
                                        "' for field '" + field.name + "'");
                    }
                    if (!emit_class_assignment_call(
                            assignment_op, target_field_slot,
                            field_object_pointer_type, source_field_slot,
                            field_object_pointer_type, location)) {
                        return false;
                    }
                    continue;
                }
                if (has_user_assignment) {
                    return fail(location,
                                "class field '" + field.name + "' of '" +
                                    class_name + "' has no usable assignment "
                                    "operator for this assignment");
                }
            }
            if (!emit_class_copy_object(field.type->name, source_field_slot,
                                        target_field_slot, constructing,
                                        field_source_const, field_moving,
                                        location)) {
                return false;
            }
            if (constructing &&
                class_has_virtual_layout(field.type->name)) {
                if (!emit_vptr_store_pointer(
                        field.type->name, target_field_slot,
                        field_object_pointer_type, location)) {
                    return false;
                }
            }
            continue;
        }
        if (is_class_object_array_type(field.type)) {
            if (!emit_class_array_field_copy(
                    field, storage_type, field_index, object_pointer_type,
                    source_pointer_slot, target_pointer_slot, constructing,
                    source_const, moving, location,
                    "class '" + class_name + "'")) {
                return false;
            }
            continue;
        }
        // M1D-B2b: a class field of struct type that stores class objects by
        // value is copied/assigned recursively (its class fields use their own
        // user copy/move constructors and assignment operators).
        if (field.type && type_contains_class_value(field.type)) {
            const TypePtr normalized =
                field.type->kind == TypeKind::Struct
                    ? makeStructType(field.type->name)
                    : field.type;
            const TypePtr normalized_pointer = makePointer(normalized);
            const std::uint64_t normalized_pointer_id =
                value_type_id(normalized_pointer);
            if (failed_) return false;
            const std::uint64_t source_struct_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(source_pointer_slot, object_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(field_index)});
            if (failed_) return false;
            if (!same_value_type(makePointer(storage_type),
                                 normalized_pointer)) {
                emit(rcif::Opcode::Cast, normalized_pointer_id);
                if (failed_) return false;
            }
            if (!emit_temp_store(source_struct_slot, normalized_pointer)) {
                return false;
            }
            const std::uint64_t target_struct_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(target_pointer_slot, object_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(field_index)});
            if (failed_) return false;
            if (!same_value_type(makePointer(storage_type),
                                 normalized_pointer)) {
                emit(rcif::Opcode::Cast, normalized_pointer_id);
                if (failed_) return false;
            }
            if (!emit_temp_store(target_struct_slot, normalized_pointer)) {
                return false;
            }
            if (!emit_struct_copy_object(
                    normalized, source_struct_slot, target_struct_slot,
                    constructing,
                    source_const || field.type->is_const || field.is_const,
                    moving, location)) {
                return false;
            }
            continue;
        }
        // Scalar, struct, array and reference fields copy their value bytes.
        if (!emit_temp_load(source_pointer_slot, object_pointer_type)) {
            return false;
        }
        emit(rcif::Opcode::AddrField, field_pointer_type_id,
             {rcif::Operand::immediate(field_index)});
        emit(rcif::Opcode::Load, storage_type_id);
        if (failed_) return false;
        if (!emit_temp_load(target_pointer_slot, object_pointer_type)) {
            return false;
        }
        emit(rcif::Opcode::AddrField, field_pointer_type_id,
             {rcif::Operand::immediate(field_index)});
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// M1D-B2b: class-typed struct fields / implicit struct lifetime
// ---------------------------------------------------------------------------

const StructDecl* Lowerer::struct_decl_by_name(const std::string& name) const {
    auto found = named_types_.find(name);
    if (found == named_types_.end() ||
        found->second.kind != NamedTypeEntry::Kind::Struct ||
        !found->second.struct_decl || !found->second.complete) {
        return nullptr;
    }
    return found->second.struct_decl.get();
}

bool Lowerer::type_contains_class_value(const TypePtr& type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Class:
        return true;
    case TypeKind::Array:
        return type_contains_class_value(type->element);
    case TypeKind::Nominal:
        return type->element && type_contains_class_value(type->element);
    case TypeKind::Struct: {
        const StructDecl* decl = struct_decl_by_name(type->name);
        if (!decl) return false;
        for (const Field& field : decl->fields) {
            if (type_contains_class_value(field.type)) return true;
        }
        return false;
    }
    default:
        return false;
    }
}

bool Lowerer::type_needs_destruction(const TypePtr& type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Class:
        return class_has_destructor_chain(type->name);
    case TypeKind::Array:
        return type_needs_destruction(type->element);
    case TypeKind::Nominal: {
        if (!type->element) return false;
        TypePtr current = type->element;
        int guard = 0;
        while (current && current->kind == TypeKind::Nominal &&
               ++guard <= 64) {
            current = current->element;
        }
        return current && type_needs_destruction(current);
    }
    case TypeKind::Struct: {
        const StructDecl* decl = struct_decl_by_name(type->name);
        if (!decl) return false;
        for (const Field& field : decl->fields) {
            if (type_needs_destruction(field.type)) return true;
        }
        return false;
    }
    default:
        return false;
    }
}

void Lowerer::classify_struct_source(const ExprPtr& source, bool* source_const,
                                     bool* source_rvalue) const {
    if (source_const) *source_const = false;
    if (source_rvalue) *source_rvalue = false;
    if (!source) return;
    if (source->value_copy_source_checked) {
        if (source_const) *source_const = source->value_copy_source_const;
        if (source_rvalue) *source_rvalue = source->value_copy_source_rvalue;
        return;
    }
    if (source_const) {
        *source_const = source->type && source->type->is_const;
    }
    if (source_rvalue) {
        *source_rvalue = !is_lvalue_expression(source);
    }
}

FunctionDeclPtr Lowerer::select_struct_field_constructor(
    const Field& field, bool source_const, bool source_rvalue,
    bool* error) const {
    if (error) *error = false;
    const bool class_array = is_class_object_array_type(field.type);
    if (!field.type ||
        (field.type->kind != TypeKind::Class && !class_array)) {
        if (error) *error = true;
        return nullptr;
    }
    const bool field_source_const =
        source_const || field.type->is_const || field.is_const ||
        (class_array && field.type->element && field.type->element->is_const);
    const bool moving = source_rvalue && !field_source_const;
    FunctionDeclPtr selected;
    if (moving) {
        selected = field.move_ctor;
    } else if (source_rvalue) {
        selected = field.const_move_ctor;
        if (!selected) selected = field.const_copy_ctor;
    } else {
        selected = field_source_const ? field.const_copy_ctor
                                      : field.copy_ctor;
    }
    const bool has_user_copy = field.copy_ctor || field.const_copy_ctor;
    if (!selected && has_user_copy && !moving && error) *error = true;
    return selected;
}

bool Lowerer::emit_default_construct_aggregate(
    const TypePtr& type,
    const std::function<bool(const TypePtr&, const SourceLocation&)>&
        emit_pointer,
    const SourceLocation& location) {
    if (!type || !type_contains_class_value(type)) return true;
    if (type->kind == TypeKind::Nominal) {
        return emit_default_construct_aggregate(type->element, emit_pointer,
                                                location);
    }
    if (type->kind == TypeKind::Class) {
        if (!emit_default_constructor_call(type->name, emit_pointer,
                                           location)) {
            return false;
        }
        if (class_has_virtual_layout(type->name)) {
            const TypePtr pointer_type = makePointer(makeClassType(type->name));
            const std::uint64_t pointer_type_id = value_type_id(pointer_type);
            if (failed_) return false;
            const std::uint64_t slot = local_count_;
            ++local_count_;
            if (!emit_pointer(pointer_type, location)) return false;
            if (!emit_temp_store(slot, pointer_type)) return false;
            if (!emit_vptr_store_pointer(type->name, slot, pointer_type,
                                             location)) {
                return false;
            }
        }
        return !failed_;
    }
    if (type->kind == TypeKind::Struct) {
        const std::vector<Field>* fields = fields_for_type(type);
        if (!fields) {
            return fail(location, "struct '" + type->name +
                                      "' has no field layout for construction");
        }
        const TypePtr owner_type = makeStructType(type->name);
        const TypePtr owner_pointer_type = makePointer(owner_type);
        const std::uint64_t owner_pointer_type_id =
            value_type_id(owner_pointer_type);
        if (failed_) return false;
        for (std::size_t i = 0; i < fields->size(); ++i) {
            const Field& field = (*fields)[i];
            if (!field.type || !type_contains_class_value(field.type)) {
                continue;
            }
            const TypePtr storage_type = field_storage_type(type, field.type);
            const std::uint64_t storage_type_id = value_type_id(storage_type);
            if (failed_) return false;
            const std::uint64_t field_pointer_type_id =
                intern_pointer_type(storage_type_id);
            if (failed_) return false;
            const TypePtr field_pointer_type = makePointer(storage_type);
            auto emit_field_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& field_location) -> bool {
                if (!emit_pointer(owner_pointer_type, field_location)) {
                    return false;
                }
                emit(rcif::Opcode::AddrField, field_pointer_type_id,
                     {rcif::Operand::immediate(
                         static_cast<std::uint64_t>(i))});
                if (failed_) return false;
                if (!same_value_type(field_pointer_type, target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            // A class-array field's constness is checked on every declared
            // use; its physical storage is always the non-const class record
            // array. Recurse with the storage type so const class-array fields
            // are addressed by the same D17 element type as construction.
            if (!emit_default_construct_aggregate(storage_type,
                                                  emit_field_pointer,
                                                  location)) {
                return false;
            }
        }
        return !failed_;
    }
    if (type->kind == TypeKind::Array) {
        const TypePtr& element = type->element;
        if (!element || !type_contains_class_value(element) ||
            type->array_size <= 0) {
            return true;
        }
        const TypePtr owner_pointer_type = makePointer(type);
        const std::uint64_t owner_pointer_type_id =
            value_type_id(owner_pointer_type);
        if (failed_) return false;
        const std::uint64_t element_type_id = value_type_id(element);
        if (failed_) return false;
        const std::uint64_t element_pointer_type_id =
            intern_pointer_type(element_type_id);
        if (failed_) return false;
        const TypePtr index_type = makeScalar(TypeKind::Int);
        const std::uint64_t index_type_id = intern_scalar_type(index_type);
        if (failed_) return false;
        for (std::int64_t i = 0; i < type->array_size; ++i) {
            auto emit_element_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& element_location) -> bool {
                if (!emit_pointer(owner_pointer_type, element_location)) {
                    return false;
                }
                const std::uint64_t constant_id =
                    intern_i64_constant(index_type, i);
                if (failed_) return false;
                emit(rcif::Opcode::Const, index_type_id,
                     {rcif::Operand::const_id(constant_id)});
                emit(rcif::Opcode::AddrElem, element_pointer_type_id);
                if (failed_) return false;
                if (!same_value_type(makePointer(element), target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (!emit_default_construct_aggregate(element, emit_element_pointer,
                                                  location)) {
                return false;
            }
        }
        return !failed_;
    }
    return true;
}

bool Lowerer::emit_value_destruction(
    const TypePtr& type,
    const std::function<bool(const TypePtr&, const SourceLocation&)>&
        emit_pointer,
    const SourceLocation& location) {
    if (!type || !type_contains_class_value(type)) return true;
    if (type->kind == TypeKind::Nominal) {
        return emit_value_destruction(type->element, emit_pointer, location);
    }
    if (type->kind == TypeKind::Class) {
        return emit_class_destruction_chain(type->name, emit_pointer, location);
    }
    if (type->kind == TypeKind::Struct) {
        const std::vector<Field>* fields = fields_for_type(type);
        if (!fields) {
            return fail(location, "struct '" + type->name +
                                      "' has no field layout for destruction");
        }
        const TypePtr owner_pointer_type = makePointer(makeStructType(type->name));
        const std::uint64_t owner_pointer_type_id =
            value_type_id(owner_pointer_type);
        if (failed_) return false;
        for (std::size_t index = fields->size(); index > 0; --index) {
            const std::size_t i = index - 1;
            const Field& field = (*fields)[i];
            if (!field.type || !type_contains_class_value(field.type)) {
                continue;
            }
            const TypePtr storage_type = field_storage_type(type, field.type);
            const std::uint64_t storage_type_id = value_type_id(storage_type);
            if (failed_) return false;
            const std::uint64_t field_pointer_type_id =
                intern_pointer_type(storage_type_id);
            if (failed_) return false;
            const TypePtr field_pointer_type = makePointer(storage_type);
            auto emit_field_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& field_location) -> bool {
                if (!emit_pointer(owner_pointer_type, field_location)) {
                    return false;
                }
                emit(rcif::Opcode::AddrField, field_pointer_type_id,
                     {rcif::Operand::immediate(
                         static_cast<std::uint64_t>(i))});
                if (failed_) return false;
                if (!same_value_type(field_pointer_type, target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (!emit_value_destruction(storage_type, emit_field_pointer,
                                        location)) {
                return false;
            }
        }
        return !failed_;
    }
    if (type->kind == TypeKind::Array) {
        const TypePtr& element = type->element;
        if (!element || !type_contains_class_value(element) ||
            type->array_size <= 0) {
            return true;
        }
        const TypePtr owner_pointer_type = makePointer(type);
        const std::uint64_t owner_pointer_type_id =
            value_type_id(owner_pointer_type);
        if (failed_) return false;
        const std::uint64_t element_type_id = value_type_id(element);
        if (failed_) return false;
        const std::uint64_t element_pointer_type_id =
            intern_pointer_type(element_type_id);
        if (failed_) return false;
        const TypePtr index_type = makeScalar(TypeKind::Int);
        const std::uint64_t index_type_id = intern_scalar_type(index_type);
        if (failed_) return false;
        for (std::int64_t i = type->array_size - 1; i >= 0; --i) {
            auto emit_element_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& element_location) -> bool {
                if (!emit_pointer(owner_pointer_type, element_location)) {
                    return false;
                }
                const std::uint64_t constant_id =
                    intern_i64_constant(index_type, i);
                if (failed_) return false;
                emit(rcif::Opcode::Const, index_type_id,
                     {rcif::Operand::const_id(constant_id)});
                emit(rcif::Opcode::AddrElem, element_pointer_type_id);
                if (failed_) return false;
                if (!same_value_type(makePointer(element), target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (!emit_value_destruction(element, emit_element_pointer,
                                        location)) {
                return false;
            }
        }
        return !failed_;
    }
    return true;
}

bool Lowerer::emit_struct_copy_object(const TypePtr& type,
                                      std::uint64_t source_pointer_slot,
                                      std::uint64_t target_pointer_slot,
                                      bool constructing, bool source_const,
                                      bool moving,
                                      const SourceLocation& location) {
    if (!type) return true;
    if (type->kind == TypeKind::Nominal) {
        return emit_struct_copy_object(type->element, source_pointer_slot,
                                       target_pointer_slot, constructing,
                                       source_const, moving, location);
    }
    if (type->kind == TypeKind::Array) {
        const TypePtr& element = type->element;
        if (!element || !type_contains_class_value(element)) return true;
        if (element->kind == TypeKind::Class) {
            return fail(location,
                        "a class-array value has no containing field for its "
                        "element-wise copy");
        }
        if (type->array_size <= 0) return true;
        const TypePtr array_pointer_type = makePointer(type);
        const std::uint64_t array_pointer_type_id =
            value_type_id(array_pointer_type);
        if (failed_) return false;
        const std::uint64_t element_type_id = value_type_id(element);
        if (failed_) return false;
        const std::uint64_t element_pointer_type_id =
            intern_pointer_type(element_type_id);
        if (failed_) return false;
        const TypePtr element_pointer_type = makePointer(element);
        const TypePtr index_type = makeScalar(TypeKind::Int);
        const std::uint64_t index_type_id = intern_scalar_type(index_type);
        if (failed_) return false;
        for (std::int64_t i = 0; i < type->array_size; ++i) {
            const std::uint64_t constant_id =
                intern_i64_constant(index_type, i);
            if (failed_) return false;
            const std::uint64_t source_element_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(source_pointer_slot, array_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::Const, index_type_id,
                 {rcif::Operand::const_id(constant_id)});
            emit(rcif::Opcode::AddrElem, element_pointer_type_id);
            if (failed_) return false;
            if (!emit_temp_store(source_element_slot, element_pointer_type)) {
                return false;
            }
            const std::uint64_t target_element_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(target_pointer_slot, array_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::Const, index_type_id,
                 {rcif::Operand::const_id(constant_id)});
            emit(rcif::Opcode::AddrElem, element_pointer_type_id);
            if (failed_) return false;
            if (!emit_temp_store(target_element_slot, element_pointer_type)) {
                return false;
            }
            if (!emit_struct_copy_object(element, source_element_slot,
                                         target_element_slot, constructing,
                                         source_const || element->is_const,
                                         moving, location)) {
                return false;
            }
        }
        return !failed_;
    }
    if (type->kind != TypeKind::Struct) return true;
    const StructDecl* decl = struct_decl_by_name(type->name);
    if (!decl) {
        return fail(location,
                    "struct copy of unknown struct type '" + type->name + "'");
    }
    const TypePtr object_type = makeStructType(decl->name);
    const TypePtr object_pointer_type = makePointer(object_type);
    const std::uint64_t object_pointer_type_id =
        value_type_id(object_pointer_type);
    if (failed_) return false;
    const std::vector<Field>* fields = fields_for_type(object_type);
    if (!fields) {
        return fail(location, "struct '" + decl->name +
                                  "' has no field layout in the lowering pass");
    }
    for (std::size_t i = 0; i < fields->size(); ++i) {
        const Field& field = (*fields)[i];
        if (!field.type) continue;
        const TypePtr storage_type = field_storage_type(type, field.type);
        const std::uint64_t storage_type_id = value_type_id(storage_type);
        if (failed_) return false;
        const std::uint64_t field_pointer_type_id =
            intern_pointer_type(storage_type_id);
        if (failed_) return false;
        const TypePtr field_pointer_type = makePointer(storage_type);
        if (field.type->kind == TypeKind::Class) {
            const bool field_source_const =
                source_const || field.type->is_const || field.is_const;
            const bool field_moving = moving && !field_source_const;
            FunctionDeclPtr selected;
            if (constructing) {
                if (field_moving) {
                    selected = field.move_ctor;
                } else if (moving) {
                    selected = field.const_move_ctor;
                    if (!selected) selected = field.const_copy_ctor;
                } else {
                    selected = field_source_const ? field.const_copy_ctor
                                                  : field.copy_ctor;
                }
            }
            const bool has_user_copy =
                field.copy_ctor || field.const_copy_ctor;
            if (constructing && selected) {
                auto entry_found =
                    member_entry_by_decl_.find(selected.get());
                if (entry_found == member_entry_by_decl_.end()) {
                    return fail(location,
                                "copy constructor of class '" +
                                    field.type->name +
                                    "' has no M1D lowering entry");
                }
                const FunctionEntry& ctor_entry =
                    entries_[entry_found->second];
                const FunctionDecl& ctor = *selected;
                if (!emit_temp_load(target_pointer_slot,
                                    object_pointer_type)) {
                    return false;
                }
                emit(rcif::Opcode::AddrField, field_pointer_type_id,
                     {rcif::Operand::immediate(
                         static_cast<std::uint64_t>(i))});
                const TypePtr& target_this = ctor_entry.decl->params[0].type;
                const std::uint64_t target_this_id =
                    value_type_id(target_this);
                if (failed_) return false;
                if (field_pointer_type_id != target_this_id) {
                    emit(rcif::Opcode::Cast, target_this_id);
                    if (failed_) return false;
                }
                if (!emit_temp_load(source_pointer_slot,
                                    object_pointer_type)) {
                    return false;
                }
                emit(rcif::Opcode::AddrField, field_pointer_type_id,
                     {rcif::Operand::immediate(
                         static_cast<std::uint64_t>(i))});
                if (ctor.params.empty() ||
                    ctor.params[0].type->kind != TypeKind::Reference ||
                    !ctor.params[0].type->element) {
                    return fail(location,
                                "copy constructor of class '" +
                                    field.type->name +
                                    "' does not have a reference parameter");
                }
                const TypePtr argument_pointer =
                    makePointer(ctor.params[0].type->element);
                const std::uint64_t argument_pointer_id =
                    value_type_id(argument_pointer);
                if (failed_) return false;
                if (field_pointer_type_id != argument_pointer_id) {
                    emit(rcif::Opcode::Cast, argument_pointer_id);
                    if (failed_) return false;
                }
                emit(rcif::Opcode::Call, 0,
                     {rcif::Operand::symbol_id(ctor_entry.symbol_id)});
                if (failed_) return false;
                continue;
            }
            if (constructing && has_user_copy && !selected &&
                !field_moving) {
                return fail(location,
                            "class field '" + field.name + "' of struct '" +
                                decl->name +
                                "' has no usable copy constructor for this "
                                "copy construction");
            }
            const TypePtr field_object_pointer_type =
                makePointer(makeClassType(field.type->name));
            const std::uint64_t field_object_pointer_id =
                value_type_id(field_object_pointer_type);
            if (failed_) return false;
            const std::uint64_t source_field_slot = local_count_;
            ++local_count_;
            const std::uint64_t target_field_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(source_pointer_slot, object_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
            if (failed_) return false;
            if (field_pointer_type_id != field_object_pointer_id) {
                emit(rcif::Opcode::Cast, field_object_pointer_id);
                if (failed_) return false;
            }
            if (!emit_temp_store(source_field_slot,
                                 field_object_pointer_type)) {
                return false;
            }
            if (!emit_temp_load(target_pointer_slot, object_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
            if (failed_) return false;
            if (field_pointer_type_id != field_object_pointer_id) {
                emit(rcif::Opcode::Cast, field_object_pointer_id);
                if (failed_) return false;
            }
            if (!emit_temp_store(target_field_slot,
                                 field_object_pointer_type)) {
                return false;
            }
            if (!constructing) {
                FunctionDeclPtr assignment_op;
                bool has_user_assignment = false;
                if (field_moving) {
                    assignment_op = field.move_assign;
                    has_user_assignment = field.has_move_assign;
                } else {
                    assignment_op = field_source_const
                                        ? field.const_copy_assign
                                        : field.copy_assign;
                    has_user_assignment = field.has_copy_assign;
                }
                if (assignment_op) {
                    if (assignment_op->is_deleted) {
                        return fail(location,
                                    "use of deleted assignment operator of "
                                    "class '" + field.type->name +
                                        "' for struct field '" + field.name +
                                        "'");
                    }
                    if (!emit_class_assignment_call(
                            assignment_op, target_field_slot,
                            field_object_pointer_type, source_field_slot,
                            field_object_pointer_type, location)) {
                        return false;
                    }
                    continue;
                }
                if (has_user_assignment) {
                    return fail(location,
                                "class field '" + field.name + "' of struct '" +
                                    decl->name +
                                    "' has no usable assignment operator for "
                                    "this assignment");
                }
            }
            if (!emit_class_copy_object(field.type->name, source_field_slot,
                                        target_field_slot, constructing,
                                        field_source_const, field_moving,
                                        location)) {
                return false;
            }
            if (constructing && class_has_virtual_layout(field.type->name)) {
                if (!emit_vptr_store_pointer(
                        field.type->name, target_field_slot,
                        field_object_pointer_type, location)) {
                    return false;
                }
            }
            continue;
        }
        if (is_class_object_array_type(field.type)) {
            if (!emit_class_array_field_copy(
                    field, storage_type, static_cast<std::uint64_t>(i),
                    object_pointer_type, source_pointer_slot,
                    target_pointer_slot, constructing, source_const, moving,
                    location, "struct '" + decl->name + "'")) {
                return false;
            }
            continue;
        }
        if (type_contains_class_value(field.type)) {
            const TypePtr normalized =
                field.type->kind == TypeKind::Struct
                    ? makeStructType(field.type->name)
                    : field.type;
            const TypePtr normalized_pointer = makePointer(normalized);
            const std::uint64_t normalized_pointer_id =
                value_type_id(normalized_pointer);
            if (failed_) return false;
            const std::uint64_t source_field_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(source_pointer_slot, object_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
            if (failed_) return false;
            if (!same_value_type(field_pointer_type, normalized_pointer)) {
                emit(rcif::Opcode::Cast, normalized_pointer_id);
                if (failed_) return false;
            }
            if (!emit_temp_store(source_field_slot, normalized_pointer)) {
                return false;
            }
            const std::uint64_t target_field_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(target_pointer_slot, object_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
            if (failed_) return false;
            if (!same_value_type(field_pointer_type, normalized_pointer)) {
                emit(rcif::Opcode::Cast, normalized_pointer_id);
                if (failed_) return false;
            }
            if (!emit_temp_store(target_field_slot, normalized_pointer)) {
                return false;
            }
            if (!emit_struct_copy_object(
                    normalized, source_field_slot, target_field_slot,
                    constructing,
                    source_const || field.type->is_const || field.is_const,
                    moving, location)) {
                return false;
            }
            continue;
        }
        // Scalar, pointer, array and reference fields copy their value bytes.
        if (!emit_temp_load(source_pointer_slot, object_pointer_type)) {
            return false;
        }
        emit(rcif::Opcode::AddrField, field_pointer_type_id,
             {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
        emit(rcif::Opcode::Load, storage_type_id);
        if (failed_) return false;
        if (!emit_temp_load(target_pointer_slot, object_pointer_type)) {
            return false;
        }
        emit(rcif::Opcode::AddrField, field_pointer_type_id,
             {rcif::Operand::immediate(static_cast<std::uint64_t>(i))});
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
    }
    return !failed_;
}

bool Lowerer::emit_class_array_field_copy(
    const Field& field, const TypePtr& storage_type,
    std::uint64_t field_index, const TypePtr& owner_pointer_type,
    std::uint64_t source_pointer_slot, std::uint64_t target_pointer_slot,
    bool constructing, bool source_const, bool moving,
    const SourceLocation& location, const std::string& owner_label) {
    if (!field.type || !is_class_object_array_type(field.type)) {
        return fail(location,
                    "internal lowering error: class array field '" +
                        field.name + "' has no class array type");
    }
    if (failed_) return false;
    const std::uint64_t storage_type_id = value_type_id(storage_type);
    if (failed_) return false;
    const std::uint64_t field_pointer_type_id =
        intern_pointer_type(storage_type_id);
    if (failed_) return false;
    // A class-array field copies every element in index order. Copy
    // construction calls the element class's viable user copy constructor when
    // one exists (implicit memberwise otherwise) and never default-constructs
    // an element; assignment selects the element class's user copy/move
    // assignment when one is declared.
    const bool field_source_const =
        source_const || field.type->is_const || field.is_const ||
        (field.type->element && field.type->element->is_const);
    FunctionDeclPtr selected;
    if (constructing) {
        if (moving && !field_source_const) {
            selected = field.move_ctor;
        } else if (moving) {
            selected = field.const_move_ctor;
            if (!selected) selected = field.const_copy_ctor;
        } else {
            selected = field_source_const ? field.const_copy_ctor
                                          : field.copy_ctor;
        }
    }
    const bool has_user_copy = field.copy_ctor || field.const_copy_ctor;
    const bool field_moving = moving && !field_source_const;
    if (constructing && has_user_copy && !selected && !field_moving) {
        return fail(location,
                    "class array field '" + field.name + "' of " + owner_label +
                        " has no usable copy constructor for this copy "
                        "construction");
    }
    const TypePtr element_type = storage_type->element;
    if (!element_type || element_type->kind != TypeKind::Class) {
        return fail(location,
                    "class array field '" + field.name + "' of " + owner_label +
                        " has no class element type");
    }
    const TypePtr element_pointer_type =
        makePointer(makeClassType(element_type->name));
    const std::uint64_t element_pointer_type_id =
        value_type_id(element_pointer_type);
    if (failed_) return false;
    const TypePtr index_type = makeScalar(TypeKind::Int);
    const std::uint64_t index_type_id = intern_scalar_type(index_type);
    if (failed_) return false;
    const std::uint64_t count =
        static_cast<std::uint64_t>(field.type->array_size);
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t constant_id = intern_i64_constant(
            index_type, static_cast<std::int64_t>(i));
        if (failed_) return false;
        if (constructing && selected) {
            auto entry_found = member_entry_by_decl_.find(selected.get());
            if (entry_found == member_entry_by_decl_.end()) {
                return fail(location,
                            "copy constructor of class '" +
                                element_type->name +
                                "' has no M1D lowering entry");
            }
            const FunctionEntry& ctor_entry = entries_[entry_found->second];
            const FunctionDecl& ctor = *selected;
            const TypePtr& target_this = ctor_entry.decl->params[0].type;
            const std::uint64_t target_this_id = value_type_id(target_this);
            if (failed_) return false;
            if (!emit_temp_load(target_pointer_slot, owner_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(field_index)});
            emit(rcif::Opcode::Const, index_type_id,
                 {rcif::Operand::const_id(constant_id)});
            emit(rcif::Opcode::AddrElem, element_pointer_type_id);
            if (failed_) return false;
            if (element_pointer_type_id != target_this_id) {
                emit(rcif::Opcode::Cast, target_this_id);
                if (failed_) return false;
            }
            if (ctor.params.empty() ||
                ctor.params[0].type->kind != TypeKind::Reference ||
                !ctor.params[0].type->element) {
                return fail(location,
                            "copy constructor of class '" +
                                element_type->name +
                                "' does not have a reference parameter");
            }
            const TypePtr argument_pointer =
                makePointer(ctor.params[0].type->element);
            const std::uint64_t argument_pointer_id =
                value_type_id(argument_pointer);
            if (failed_) return false;
            if (!emit_temp_load(source_pointer_slot, owner_pointer_type)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(field_index)});
            emit(rcif::Opcode::Const, index_type_id,
                 {rcif::Operand::const_id(constant_id)});
            emit(rcif::Opcode::AddrElem, element_pointer_type_id);
            if (failed_) return false;
            if (element_pointer_type_id != argument_pointer_id) {
                emit(rcif::Opcode::Cast, argument_pointer_id);
                if (failed_) return false;
            }
            emit(rcif::Opcode::Call, 0,
                 {rcif::Operand::symbol_id(ctor_entry.symbol_id)});
            if (failed_) return false;
            continue;
        }
        const std::uint64_t source_element_slot = local_count_;
        ++local_count_;
        const std::uint64_t target_element_slot = local_count_;
        ++local_count_;
        if (!emit_temp_load(source_pointer_slot, owner_pointer_type)) {
            return false;
        }
        emit(rcif::Opcode::AddrField, field_pointer_type_id,
             {rcif::Operand::immediate(field_index)});
        emit(rcif::Opcode::Const, index_type_id,
             {rcif::Operand::const_id(constant_id)});
        emit(rcif::Opcode::AddrElem, element_pointer_type_id);
        if (failed_) return false;
        if (!emit_temp_store(source_element_slot, element_pointer_type)) {
            return false;
        }
        if (!emit_temp_load(target_pointer_slot, owner_pointer_type)) {
            return false;
        }
        emit(rcif::Opcode::AddrField, field_pointer_type_id,
             {rcif::Operand::immediate(field_index)});
        emit(rcif::Opcode::Const, index_type_id,
             {rcif::Operand::const_id(constant_id)});
        emit(rcif::Opcode::AddrElem, element_pointer_type_id);
        if (failed_) return false;
        if (!emit_temp_store(target_element_slot, element_pointer_type)) {
            return false;
        }
        if (!constructing) {
            FunctionDeclPtr assignment_op;
            bool has_user_assignment = false;
            if (field_moving) {
                assignment_op = field.move_assign;
                has_user_assignment = field.has_move_assign;
            } else {
                assignment_op = field_source_const
                                    ? field.const_copy_assign
                                    : field.copy_assign;
                has_user_assignment = field.has_copy_assign;
            }
            if (assignment_op) {
                if (assignment_op->is_deleted) {
                    return fail(location,
                                "use of deleted assignment operator of class '" +
                                    element_type->name +
                                    "' for class array field '" + field.name +
                                    "'");
                }
                if (!emit_class_assignment_call(
                        assignment_op, target_element_slot,
                        element_pointer_type, source_element_slot,
                        element_pointer_type, location)) {
                    return false;
                }
                continue;
            }
            if (has_user_assignment) {
                return fail(location,
                            "class array field '" + field.name + "' of " +
                                owner_label +
                                " has no usable assignment operator for this "
                                "assignment");
            }
        }
        if (!emit_class_copy_object(element_type->name, source_element_slot,
                                    target_element_slot, constructing,
                                    field_source_const, field_moving,
                                    location)) {
            return false;
        }
        if (constructing && class_has_virtual_layout(element_type->name)) {
            if (!emit_vptr_store_pointer(
                    element_type->name, target_element_slot,
                    element_pointer_type, location)) {
                return false;
            }
        }
    }
    return !failed_;
}

bool Lowerer::emit_struct_source_address(
    const ExprPtr& source, const TypePtr& struct_type,
    std::uint64_t* source_pointer_slot, const SourceLocation& location) {
    if (!source || !struct_type || struct_type->kind != TypeKind::Struct) {
        return fail(location,
                    "struct source has no struct object type in the lowering "
                    "pass");
    }
    // RC-CLS-05: the source may be a struct derived from the requested target.
    // The base subobject is the base-first field prefix at offset 0, so a
    // pointer to the derived record can be CAST to a base-record pointer and
    // the ordinary base field walk then copies exactly the base fields.
    TypePtr source_type = source->type;
    int reference_guard = 0;
    while (source_type && source_type->kind == TypeKind::Reference &&
           ++reference_guard <= 64) {
        source_type = source_type->element;
    }
    if (!source_type || source_type->kind != TypeKind::Struct) {
        return fail(location,
                    "struct source expression has no struct object type in the "
                    "lowering pass");
    }
    const bool sliced = source_type->name != struct_type->name;
    if (sliced &&
        !struct_derives_from(source_type->name, struct_type->name)) {
        return fail(location,
                    "struct source type '" + source_type->name +
                        "' is not derived from '" + struct_type->name + "'");
    }
    const TypePtr storage_type = makeStructType(source_type->name);
    const TypePtr target_storage_type = makeStructType(struct_type->name);
    const TypePtr object_pointer = makePointer(storage_type);
    const TypePtr target_pointer = makePointer(target_storage_type);
    const std::uint64_t object_pointer_id = value_type_id(object_pointer);
    const std::uint64_t target_pointer_id = value_type_id(target_pointer);
    if (failed_) return false;
    // The source object address is on the stack. When the source is a derived
    // struct, CAST the source pointer to the base pointer so the caller's
    // base-field walk reads the base subobject at offset 0.
    auto finish_pointer = [&]() -> bool {
        if (!same_value_type(object_pointer, target_pointer)) {
            emit(rcif::Opcode::Cast, target_pointer_id);
            if (failed_) return false;
        }
        const std::uint64_t slot = local_count_;
        ++local_count_;
        if (!emit_temp_store(slot, target_pointer)) return false;
        *source_pointer_slot = slot;
        return true;
    };
    if (is_lvalue_expression(source)) {
        if (!emit_reference_address(source, storage_type,
                                    source->location)) {
            return false;
        }
        // A const struct lvalue addresses a const struct record; normalize to
        // the non-const record (constructors/destructors and the recursive
        // field copy write through the non-const pointer).
        if (source_type->is_const) {
            emit(rcif::Opcode::Cast, object_pointer_id);
            if (failed_) return false;
        }
        return finish_pointer();
    }
    if (source->kind == ExprKind::Call && source->type &&
        source->type->kind == TypeKind::Struct &&
        type_contains_class_value(storage_type)) {
        // A class-containing struct-by-value call result is materialized by the
        // normal lower_value_as path into the caller temporary whose destructor
        // is registered in this scope; that temporary is the source object.
        if (!lower_value_as(source, storage_type, source->location)) {
            return false;
        }
        emit(rcif::Opcode::Pop, 0);
        auto found = struct_call_temp_slots_.find(source.get());
        if (found == struct_call_temp_slots_.end()) {
            return fail(source->location,
                        "struct call result has no materialized caller "
                        "temporary");
        }
        emit(rcif::Opcode::AddrLocal, object_pointer_id,
             {rcif::Operand::immediate(found->second)});
        return finish_pointer();
    }
    // Other struct rvalue forms (a ternary result, a cast, ...) are evaluated
    // into an unregistered carrier temporary.
    const std::uint64_t slot = local_count_;
    ++local_count_;
    if (!lower_value_as(source, storage_type, source->location)) return false;
    if (!emit_temp_store(slot, storage_type)) return false;
    emit(rcif::Opcode::AddrLocal, object_pointer_id,
         {rcif::Operand::immediate(slot)});
    return finish_pointer();
}

bool Lowerer::emit_struct_copy_construct_at_pointer(
    std::uint64_t target_pointer_slot, const TypePtr& struct_type,
    const ExprPtr& source, bool source_const, bool source_rvalue,
    const SourceLocation& location) {
    if (!struct_type || struct_type->kind != TypeKind::Struct) {
        return fail(location,
                    "struct construction requires a struct object type, got " +
                        describe_type(struct_type));
    }
    std::uint64_t source_pointer_slot = local_count_;
    ++local_count_;
    if (!emit_struct_source_address(source, struct_type,
                                    &source_pointer_slot, location)) {
        return false;
    }
    const bool moving = source_rvalue && !source_const;
    return emit_struct_copy_object(struct_type, source_pointer_slot,
                                   target_pointer_slot, true, source_const,
                                   moving, location);
}

bool Lowerer::emit_struct_copy_construct_into_slot(
    std::uint64_t target_slot, const TypePtr& struct_type,
    const ExprPtr& source, bool source_const, bool source_rvalue,
    const SourceLocation& location) {
    if (!struct_type || struct_type->kind != TypeKind::Struct) {
        return fail(location,
                    "struct copy construction requires a struct object type, "
                    "got " + describe_type(struct_type));
    }
    const TypePtr storage_type = makeStructType(struct_type->name);
    AddressRoot target_root;
    target_root.is_global = false;
    target_root.slot = target_slot;
    target_root.type = storage_type;
    if (!emit_zero_aggregate(target_root, storage_type, {}, location)) {
        return false;
    }
    const TypePtr object_pointer = makePointer(storage_type);
    const std::uint64_t object_pointer_id = value_type_id(object_pointer);
    if (failed_) return false;
    const std::uint64_t target_pointer_slot = local_count_;
    ++local_count_;
    emit(rcif::Opcode::AddrLocal, object_pointer_id,
         {rcif::Operand::immediate(target_slot)});
    if (!emit_temp_store(target_pointer_slot, object_pointer)) return false;
    if (!emit_struct_copy_construct_at_pointer(
            target_pointer_slot, storage_type, source, source_const,
            source_rvalue, location)) {
        return false;
    }
    return !failed_;
}

bool Lowerer::emit_class_source_address(
    const ExprPtr& source, const TypePtr& storage_type,
    std::uint64_t* source_pointer_slot, const SourceLocation& location) {
    if (!source || !storage_type || storage_type->kind != TypeKind::Class) {
        return fail(location,
                    "class source has no class object type in the lowering "
                    "pass");
    }
    const TypePtr object_pointer = makePointer(storage_type);
    const std::uint64_t object_pointer_id = value_type_id(object_pointer);
    if (failed_) return false;
    if (is_lvalue_expression(source)) {
        // Bind in place: a return-context local is the actual object and a
        // move constructor must be able to modify it.
        if (!emit_reference_address(source, storage_type, source->location)) {
            return false;
        }
        const std::uint64_t slot = local_count_;
        ++local_count_;
        if (!emit_temp_store(slot, object_pointer)) return false;
        *source_pointer_slot = slot;
        return true;
    }
    if (source->kind == ExprKind::Call && source->type &&
        source->type->kind == TypeKind::Class) {
        // A class-by-value call result is materialized by the normal
        // lower_value_as path into the caller temporary whose destructor is
        // registered in this scope; that temporary is the source object. The
        // value left on the stack is discarded and its address is reused.
        if (!lower_value_as(source, storage_type, source->location)) {
            return false;
        }
        emit(rcif::Opcode::Pop, 0);
        auto found = class_call_temp_slots_.find(source.get());
        if (found == class_call_temp_slots_.end()) {
            return fail(source->location,
                        "class call result has no materialized caller "
                        "temporary");
        }
        const std::uint64_t pointer_slot = local_count_;
        ++local_count_;
        emit(rcif::Opcode::AddrLocal, object_pointer_id,
             {rcif::Operand::immediate(found->second)});
        if (!emit_temp_store(pointer_slot, object_pointer)) return false;
        *source_pointer_slot = pointer_slot;
        return true;
    }
    // Other class rvalue forms (a ternary/conditional result, an rvalue
    // reference-returning call value, ...) are evaluated into an unregistered
    // carrier temporary. The value is self-contained; the carrier is not an
    // owning temporary with a destructor of its own.
    const std::uint64_t slot = local_count_;
    ++local_count_;
    if (!lower_value_as(source, storage_type, source->location)) return false;
    if (!emit_temp_store(slot, storage_type)) return false;
    const std::uint64_t pointer_slot = local_count_;
    ++local_count_;
    emit(rcif::Opcode::AddrLocal, object_pointer_id,
         {rcif::Operand::immediate(slot)});
    if (!emit_temp_store(pointer_slot, object_pointer)) return false;
    *source_pointer_slot = pointer_slot;
    return true;
}

bool Lowerer::emit_class_construct_into_pointer(
    std::uint64_t target_pointer_slot, const TypePtr& class_type,
    const ExprPtr& source, const FunctionDeclPtr& selected, bool source_const,
    bool source_rvalue, const SourceLocation& location) {
    if (!class_type || class_type->kind != TypeKind::Class) {
        return fail(location,
                    "class construction requires a class object type, got " +
                        describe_type(class_type));
    }
    const std::string& class_name = class_type->name;
    const TypePtr storage_type = makeClassType(class_name);
    const TypePtr object_pointer = makePointer(storage_type);
    const std::uint64_t object_pointer_id = value_type_id(object_pointer);
    if (failed_) return false;

    if (selected) {
        auto entry_found = member_entry_by_decl_.find(selected.get());
        if (entry_found == member_entry_by_decl_.end()) {
            return fail(location,
                        "copy/move constructor of class '" + class_name +
                            "' has no M1D lowering entry");
        }
        const FunctionEntry& ctor_entry = entries_[entry_found->second];
        const FunctionDecl& ctor = *selected;
        if (ctor.params.size() != 1 || !ctor.params[0].type ||
            ctor.params[0].type->kind != TypeKind::Reference ||
            !ctor.params[0].type->element) {
            return fail(location,
                        "copy/move constructor of class '" + class_name +
                            "' does not have a single reference parameter");
        }
        const TypePtr& reference_target = ctor.params[0].type->element;
        const TypePtr& this_param = ctor_entry.decl->params[0].type;
        const std::uint64_t this_type_id = value_type_id(this_param);
        if (failed_) return false;
        const TypePtr argument_pointer = makePointer(reference_target);
        const std::uint64_t argument_pointer_id =
            value_type_id(argument_pointer);
        if (failed_) return false;

        // Evaluate the source first: a class rvalue may contain CFG branches,
        // and the target this pointer must not be left on the stack across
        // them. The source is evaluated exactly once. For a class-by-value call
        // this yields the address of the caller temporary itself, so a move
        // constructor steals from (and leaves destructible) the real source.
        std::uint64_t source_address_slot = local_count_;
        ++local_count_;
        if (!emit_class_source_address(source, storage_type,
                                       &source_address_slot,
                                       source->location)) {
            return false;
        }
        if (!emit_temp_load(target_pointer_slot, object_pointer)) {
            return false;
        }
        if (object_pointer_id != this_type_id) {
            emit(rcif::Opcode::Cast, this_type_id);
            if (failed_) return false;
        }
        if (!emit_temp_load(source_address_slot, object_pointer)) {
            return false;
        }
        if (object_pointer_id != argument_pointer_id) {
            emit(rcif::Opcode::Cast, argument_pointer_id);
            if (failed_) return false;
        }
        emit(rcif::Opcode::Call, 0,
             {rcif::Operand::symbol_id(ctor_entry.symbol_id)});
        return !failed_;
    }

    const bool moving = source_rvalue && !source_const;
    if (moving) {
        // Implicit memberwise move: bind the source object itself. Class and
        // class-array fields move through their user move constructors (or
        // recurse); scalar/pointer fields copy.
        std::uint64_t source_pointer_slot = local_count_;
        ++local_count_;
        if (!emit_class_source_address(source, storage_type,
                                       &source_pointer_slot,
                                       source->location)) {
            return false;
        }
        return emit_class_copy_object(class_name, source_pointer_slot,
                                      target_pointer_slot, true, false, true,
                                      location);
    }

    // Implicit memberwise copy: snapshot the source class value once, then
    // copy only the declared fields. No default constructor runs.
    const std::uint64_t source_slot = local_count_;
    ++local_count_;
    if (!lower_value_as(source, storage_type, source->location)) return false;
    if (!emit_temp_store(source_slot, storage_type)) return false;
    std::uint64_t source_pointer_slot = local_count_;
    ++local_count_;
    emit(rcif::Opcode::AddrLocal, object_pointer_id,
         {rcif::Operand::immediate(source_slot)});
    if (!emit_temp_store(source_pointer_slot, object_pointer)) return false;
    return emit_class_copy_object(class_name, source_pointer_slot,
                                  target_pointer_slot, true, source_const,
                                  false, location);
}

bool Lowerer::emit_class_copy_construct_into(
    std::uint64_t target_slot, const TypePtr& class_type, const ExprPtr& source,
    const FunctionDeclPtr& selected, bool source_const, bool source_rvalue,
    const SourceLocation& location) {
    if (!class_type || class_type->kind != TypeKind::Class) {
        return fail(location,
                    "class copy construction requires a class object type, got " +
                        describe_type(class_type));
    }
    const std::string& class_name = class_type->name;
    const ClassDecl* cls = class_decl_by_name(class_name);
    if (!cls) {
        return fail(location, "class copy of unknown class type '" +
                                  class_name + "'");
    }
    if (!source) {
        return fail(location,
                    "class copy construction of '" + class_name +
                        "' has no source expression");
    }
    // Storage is always the non-const class record: constructors/destructors
    // take C* and the checker enforces source-level constness.
    const TypePtr storage_type = makeClassType(class_name);
    AddressRoot target_root;
    target_root.is_global = false;
    target_root.slot = target_slot;
    target_root.type = storage_type;
    if (!emit_zero_aggregate(target_root, storage_type, {}, location)) {
        return false;
    }
    const TypePtr object_pointer = makePointer(storage_type);
    const std::uint64_t object_pointer_id = value_type_id(object_pointer);
    if (failed_) return false;
    const std::uint64_t target_pointer_slot = local_count_;
    ++local_count_;
    emit(rcif::Opcode::AddrLocal, object_pointer_id,
         {rcif::Operand::immediate(target_slot)});
    if (!emit_temp_store(target_pointer_slot, object_pointer)) return false;
    if (!emit_class_construct_into_pointer(target_pointer_slot, class_type,
                                           source, selected, source_const,
                                           source_rvalue, location)) {
        return false;
    }
    // Every copy/move-constructed object ends with its static (most-derived)
    // vptr, exactly like a constructor-initialized local.
    if (!emit_vptr_store_slot(class_name, target_slot, location)) {
        return false;
    }
    return true;
}

bool Lowerer::register_class_temp_slot(const std::string& class_name,
                                       std::uint64_t slot,
                                       const SourceLocation& location) {
    if (!class_has_destructor_chain(class_name)) return true;
    if (destruction_scopes_.empty()) {
        return fail(location,
                    "internal lowering error: no active scope for class "
                    "temporary");
    }
    DestructionEntry entry;
    entry.slot = slot;
    entry.class_name = class_name;
    destruction_scopes_.back().push_back(std::move(entry));
    return true;
}

bool Lowerer::lower_struct_argument(const ExprPtr& argument,
                                    const TypePtr& param_type,
                                    const SourceLocation& location) {
    if (!argument || !param_type || param_type->kind != TypeKind::Struct) {
        return fail(location,
                    "by-value struct argument has no struct parameter type");
    }
    const TypePtr storage_type = makeStructType(param_type->name);
    const std::uint64_t target_slot = local_count_;
    ++local_count_;
    bool source_const = false;
    bool source_rvalue = false;
    classify_struct_source(argument, &source_const, &source_rvalue);
    if (!emit_struct_copy_construct_into_slot(
            target_slot, storage_type, argument, source_const, source_rvalue,
            location)) {
        return false;
    }
    if (!emit_temp_load(target_slot, storage_type)) return false;
    return convert_to(storage_type, param_type, location);
}

bool Lowerer::materialize_struct_call_result(const ExprPtr& expression) {
    if (!expression || !expression->type ||
        expression->type->kind != TypeKind::Struct ||
        !type_contains_class_value(expression->type)) {
        return true;
    }
    const TypePtr storage_type = makeStructType(expression->type->name);
    const std::uint64_t slot = local_count_;
    ++local_count_;
    if (!convert_to(expression->type, storage_type,
                    expression->location)) {
        return false;
    }
    const TypePtr object_pointer = makePointer(storage_type);
    const std::uint64_t object_pointer_id =
        value_type_id(object_pointer);
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, object_pointer_id,
         {rcif::Operand::immediate(slot)});
    emit(rcif::Opcode::Store, 0);
    if (failed_) return false;
    if (type_needs_destruction(storage_type)) {
        if (destruction_scopes_.empty()) {
            return fail(expression->location,
                        "internal lowering error: no active scope for struct "
                        "temporary");
        }
        DestructionEntry entry;
        entry.slot = slot;
        entry.value_type = storage_type;
        destruction_scopes_.back().push_back(std::move(entry));
    }
    struct_call_temp_slots_[expression.get()] = slot;
    if (!emit_temp_load(slot, storage_type)) return false;
    return !failed_;
}

bool Lowerer::lower_class_argument(const ExprPtr& argument,
                                   const TypePtr& param_type,
                                   const SourceLocation& location) {
    if (!argument || !param_type || param_type->kind != TypeKind::Class) {
        return fail(location,
                    "by-value class argument has no class parameter type");
    }
    const TypePtr storage_type = makeClassType(param_type->name);
    const std::uint64_t target_slot = local_count_;
    ++local_count_;
    if (!emit_class_copy_construct_into(target_slot, storage_type, argument,
                                        argument->class_copy_ctor,
                                        argument->class_copy_source_const,
                                        argument->class_copy_rvalue,
                                        location)) {
        return false;
    }
    // Push the carrier aggregate as the argument value, using the callee's
    // declared parameter type (const class records included). The callee
    // parameter binding copies these bytes into its own owning local.
    if (!emit_temp_load(target_slot, storage_type)) return false;
    return convert_to(storage_type, param_type, location);
}

bool Lowerer::lower_ctor_call(const ExprPtr& expression) {
    if (!expression || !expression->callee ||
        !expression->callee->is_constructor) {
        return fail(expression ? expression->location : SourceLocation{},
                    "conversion constructor call has no selected constructor");
    }
    if (!expression->type || expression->type->kind != TypeKind::Class) {
        return fail(expression->location,
                    "conversion constructor call has no class target type");
    }
    const std::string& class_name = expression->type->name;
    const ClassDecl* cls = direct_class_decl(expression->type);
    if (!cls) {
        return fail(expression->location,
                    "conversion constructor names unknown class '" +
                        class_name + "'");
    }
    const TypePtr storage_type = makeClassType(class_name);
    const std::uint64_t slot = local_count_;
    ++local_count_;
    AddressRoot root;
    root.is_global = false;
    root.slot = slot;
    root.type = storage_type;
    if (!emit_zero_aggregate(root, storage_type, {}, expression->location)) {
        return false;
    }
    auto entry_found = member_entry_by_decl_.find(expression->callee.get());
    if (entry_found == member_entry_by_decl_.end()) {
        return fail(expression->location,
                    "constructor of class '" + cls->name +
                        "' has no lowering entry");
    }
    const FunctionEntry& entry = entries_[entry_found->second];
    const FunctionDecl& ctor = *expression->callee;
    const TypePtr pointer_type = makePointer(storage_type);
    const std::uint64_t pointer_type_id = value_type_id(pointer_type);
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, pointer_type_id,
         {rcif::Operand::immediate(slot)});
    if (expression->args.size() > ctor.params.size()) {
        return fail(expression->location,
                    "too many constructor arguments for class '" +
                        cls->name + "'");
    }
    const std::string label = cls->name + "::" + cls->short_name;
    for (std::size_t i = 0; i < ctor.params.size(); ++i) {
        const bool present =
            i < expression->args.size() && expression->args[i] != nullptr &&
            !(i < expression->arg_present.size() &&
              expression->arg_present[i] == 0);
        if (!emit_bound_argument(present ? expression->args[i] : nullptr,
                                 present, ctor.params[i], label, i)) {
            return false;
        }
    }
    emit(rcif::Opcode::Call, 0,
         {rcif::Operand::symbol_id(entry.symbol_id)});
    if (failed_) return false;
    if (!emit_vptr_store_slot(class_name, slot, expression->location)) {
        return false;
    }
    if (!register_class_temp_slot(class_name, slot, expression->location)) {
        return false;
    }
    class_call_temp_slots_[expression.get()] = slot;
    if (!emit_temp_load(slot, storage_type)) return false;
    return !failed_;
}

bool Lowerer::materialize_class_call_result(const ExprPtr& expression) {
    if (!expression || !expression->type ||
        expression->type->kind != TypeKind::Class) {
        return true;
    }
    const std::string& class_name = expression->type->name;
    const TypePtr storage_type = makeClassType(class_name);
    const std::uint64_t slot = local_count_;
    ++local_count_;
    // The CALL result is a value of the declared (possibly const) class type.
    // Store it into non-const class storage; the temporary is an ordinary
    // object whose destructor is registered in the current lexical scope.
    const TypePtr call_type = expression->type;
    // convert_to is a no-op for the common non-const C result and emits the
    // no-op aggregate CAST for a const-qualified C result.
    if (!convert_to(call_type, storage_type, expression->location)) {
        return false;
    }
    const TypePtr object_pointer = makePointer(storage_type);
    const std::uint64_t object_pointer_id = value_type_id(object_pointer);
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, object_pointer_id,
         {rcif::Operand::immediate(slot)});
    emit(rcif::Opcode::Store, 0);
    if (failed_) return false;
    if (!register_class_temp_slot(class_name, slot, expression->location)) {
        return false;
    }
    // Remember the caller temporary so a move/copy construction from this call
    // result can bind the constructor reference to this object, not a copy.
    class_call_temp_slots_[expression.get()] = slot;
    if (!emit_temp_load(slot, storage_type)) return false;
    return !failed_;
}

// M1D-B2a: emit the static destruction chain (most-derived body first, then
// each base body) for an object whose address is held in a pointer temp slot.
bool Lowerer::emit_class_destruction_chain(
    const std::string& class_name,
    const std::function<bool(const TypePtr&, const SourceLocation&)>&
        emit_object_pointer,
    const SourceLocation& location) {
    const ClassDecl* cls = class_decl_by_name(class_name);
    if (!cls) {
        return fail(location,
                    "internal lowering error: unknown class '" + class_name +
                        "' in destructor chain");
    }
    if (cls->dtor && !cls->dtor->is_pure) {
        if (!cls->dtor->has_body) {
            return fail(location,
                        "destructor of class '" + class_name +
                            "' is declared but has no definition");
        }
        auto entry_found = member_entry_by_decl_.find(cls->dtor.get());
        if (entry_found == member_entry_by_decl_.end()) {
            return fail(location,
                        "destructor of class '" + class_name +
                            "' has no M1D lowering entry");
        }
        const FunctionEntry& dtor_entry = entries_[entry_found->second];
        const TypePtr& target_this = dtor_entry.decl->params[0].type;
        if (!emit_object_pointer(target_this, location)) return false;
        emit(rcif::Opcode::Call, 0,
             {rcif::Operand::symbol_id(dtor_entry.symbol_id)});
        if (failed_) return false;
    }
    // M1D-B2b: destroy class-typed fields in reverse declaration order after
    // the owning destructor body and before the base destructor chain.
    const TypePtr class_type = makeClassType(class_name);
    const std::vector<Field>* layout = fields_for_type(class_type);
    if (!layout) {
        return fail(location,
                    "class '" + class_name +
                        "' has no flattened field layout for destruction");
    }
    for (auto it = cls->fields.rbegin(); it != cls->fields.rend(); ++it) {
        const Field& field = *it;
        if (!field.type) continue;
        const bool class_field = field.type->kind == TypeKind::Class;
        const bool class_array = is_class_object_array_type(field.type);
        if (!class_field && !class_array) {
            // M1D-B2b: a class-containing struct field is destroyed
            // recursively (nested structs and struct arrays run their class
            // destructors in reverse field/element order).
            if (type_contains_class_value(field.type)) {
                std::uint64_t struct_field_index = 0;
                bool struct_found = false;
                for (std::size_t i = 0; i < layout->size(); ++i) {
                    if ((*layout)[i].name == field.name) {
                        struct_field_index = static_cast<std::uint64_t>(i);
                        struct_found = true;
                        break;
                    }
                }
                if (!struct_found) {
                    return fail(location,
                                "internal lowering error: class field '" +
                                    field.name + "' of '" + class_name +
                                    "' is missing from the D17 class layout");
                }
                const TypePtr struct_storage_type =
                    field_storage_type(class_type, field.type);
                const std::uint64_t struct_storage_type_id =
                    value_type_id(struct_storage_type);
                if (failed_) return false;
                const std::uint64_t struct_pointer_type_id =
                    intern_pointer_type(struct_storage_type_id);
                if (failed_) return false;
                auto emit_struct_field_pointer =
                    [&](const TypePtr& target,
                        const SourceLocation& field_location) -> bool {
                    if (!emit_object_pointer(class_this_type(class_name, false),
                                             field_location)) {
                        return false;
                    }
                    emit(rcif::Opcode::AddrField, struct_pointer_type_id,
                         {rcif::Operand::immediate(struct_field_index)});
                    if (failed_) return false;
                    const TypePtr pointer = makePointer(struct_storage_type);
                    if (!same_value_type(pointer, target)) {
                        const std::uint64_t target_id = value_type_id(target);
                        if (failed_) return false;
                        emit(rcif::Opcode::Cast, target_id);
                        if (failed_) return false;
                    }
                    return !failed_;
                };
                if (!emit_value_destruction(field.type,
                                            emit_struct_field_pointer,
                                            location)) {
                    return false;
                }
            }
            continue;
        }
        std::uint64_t field_index = 0;
        bool found = false;
        for (std::size_t i = 0; i < layout->size(); ++i) {
            if ((*layout)[i].name == field.name) {
                field_index = static_cast<std::uint64_t>(i);
                found = true;
                break;
            }
        }
        if (!found) {
            return fail(location,
                        "internal lowering error: class field '" + field.name +
                            "' of '" + class_name +
                            "' is missing from the D17 class layout");
        }
        const TypePtr storage_type = field_storage_type(class_type, field.type);
        const std::uint64_t storage_type_id = value_type_id(storage_type);
        if (failed_) return false;
        const std::uint64_t field_pointer_type_id =
            intern_pointer_type(storage_type_id);
        if (failed_) return false;
        auto emit_field_pointer =
            [&](const TypePtr& target, const SourceLocation& field_location)
                -> bool {
            if (!emit_object_pointer(class_this_type(class_name, false),
                                     field_location)) {
                return false;
            }
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(field_index)});
            if (failed_) return false;
            const TypePtr field_pointer = makePointer(storage_type);
            if (!same_value_type(field_pointer, target)) {
                const std::uint64_t target_id = value_type_id(target);
                if (failed_) return false;
                emit(rcif::Opcode::Cast, target_id);
                if (failed_) return false;
            }
            return !failed_;
        };
        if (!class_array) {
            if (!emit_class_destruction_chain(field.type->name,
                                              emit_field_pointer, location)) {
                return false;
            }
            continue;
        }
        // M1D-B2b: a class-array field destroys its elements in reverse index
        // order before the next field (and before the base chain). The element
        // address is the field address + the D17 array stride.
        const TypePtr element_type = storage_type->element;
        if (!element_type || element_type->kind != TypeKind::Class) {
            return fail(location,
                        "class array field '" + field.name + "' of '" +
                            class_name + "' has no class element type");
        }
        const TypePtr element_pointer_type =
            makePointer(makeClassType(element_type->name));
        const std::uint64_t element_pointer_type_id =
            value_type_id(element_pointer_type);
        if (failed_) return false;
        const TypePtr index_type = makeScalar(TypeKind::Int);
        const std::uint64_t index_type_id = intern_scalar_type(index_type);
        if (failed_) return false;
        const std::uint64_t count =
            static_cast<std::uint64_t>(field.type->array_size);
        for (std::uint64_t ordinal = count; ordinal > 0; --ordinal) {
            const std::uint64_t element_index = ordinal - 1;
            auto emit_element_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& field_location) -> bool {
                if (!emit_field_pointer(makePointer(storage_type),
                                        field_location)) {
                    return false;
                }
                const std::uint64_t constant_id = intern_i64_constant(
                    index_type, static_cast<std::int64_t>(element_index));
                if (failed_) return false;
                emit(rcif::Opcode::Const, index_type_id,
                     {rcif::Operand::const_id(constant_id)});
                emit(rcif::Opcode::AddrElem, element_pointer_type_id);
                if (failed_) return false;
                if (!same_value_type(element_pointer_type, target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (!emit_class_destruction_chain(element_type->name,
                                              emit_element_pointer,
                                              location)) {
                return false;
            }
        }
    }
    if (cls->has_base) {
        return emit_class_destruction_chain(cls->base_name,
                                            emit_object_pointer, location);
    }
    return !failed_;
}

bool Lowerer::emit_destructor_chain_via_address(
    const std::string& class_name,
    const std::function<bool(const TypePtr&, const SourceLocation&)>&
        emit_pointer,
    const SourceLocation& location) {
    return emit_class_destruction_chain(class_name, emit_pointer, location);
}

// M1D-B2a: `new Class(args)` / `new Class`. D17 New allocates a zeroed object
// of the class type and yields its pointer (D37 NEW_OBJECT); the hidden
// constructor chain runs against that pointer and the vptr is written before
// the pointer is returned as the expression value.
bool Lowerer::lower_new_expression(const ExprPtr& expression) {
    if (!expression->target_type) {
        return fail(expression->location,
                    "new expression has no target type in the lowering pass");
    }
    // M1D-B2b: non-class new. One object is zero-initialized (D17 New) or the
    // runtime count expression is evaluated and consumed by D17 NewArray; both
    // yield a T* without any construction calls.
    if (expression->target_type->kind != TypeKind::Class) {
        if (expression->target_type->kind == TypeKind::Void ||
            expression->target_type->kind == TypeKind::Reference) {
            return fail(expression->location,
                        "new of void/reference is not supported in the "
                        "M1D-B2b lowering pass");
        }
        const TypePtr pointer_type = makePointer(expression->target_type);
        const std::uint64_t pointer_type_id = value_type_id(pointer_type);
        if (failed_) return false;
        if (expression->target_type->kind == TypeKind::Struct &&
            type_contains_class_value(expression->target_type)) {
            // M1D-B2b: a heap struct that stores class objects by value
            // default-constructs its class fields (per element for new T[n]).
            const TypePtr struct_type =
                makeStructType(expression->target_type->name);
            if (!expression->is_array_new) {
                emit(rcif::Opcode::New, pointer_type_id);
                const std::uint64_t slot = local_count_;
                ++local_count_;
                if (!emit_temp_store(slot, pointer_type)) return false;
                auto emit_object_pointer =
                    [&](const TypePtr& target,
                        const SourceLocation& target_location) -> bool {
                    if (!emit_temp_load(slot, pointer_type)) return false;
                    if (!same_value_type(pointer_type, target)) {
                        return convert_to(pointer_type, target,
                                          target_location);
                    }
                    return !failed_;
                };
                if (!emit_default_construct_aggregate(
                        struct_type, emit_object_pointer,
                        expression->location)) {
                    return false;
                }
                return emit_temp_load(slot, pointer_type);
            }
            if (!expression->array_count) {
                return fail(expression->location,
                            "new array expression has no element count");
            }
            if (!lower_expression(expression->array_count)) return false;
            const TypePtr long_type = makeScalar(TypeKind::Long);
            const std::uint64_t long_type_id =
                intern_scalar_type(long_type);
            if (failed_) return false;
            const TypePtr bool_type = makeScalar(TypeKind::Bool);
            const std::uint64_t bool_type_id =
                intern_scalar_type(bool_type);
            if (failed_) return false;
            if (!expression->array_count->type ||
                !convert_to(expression->array_count->type, long_type,
                            expression->array_count->location)) {
                return false;
            }
            const std::uint64_t count_slot = local_count_;
            ++local_count_;
            if (!emit_temp_store(count_slot, long_type)) return false;
            if (!emit_temp_load(count_slot, long_type)) return false;
            emit(rcif::Opcode::NewArray, pointer_type_id);
            const std::uint64_t pointer_slot = local_count_;
            ++local_count_;
            if (!emit_temp_store(pointer_slot, pointer_type)) return false;
            const std::uint64_t index_slot = local_count_;
            ++local_count_;
            auto emit_long_constant = [&](std::int64_t value) -> bool {
                const std::uint64_t constant_id =
                    intern_i64_constant(long_type, value);
                if (failed_) return false;
                emit(rcif::Opcode::Const, long_type_id,
                     {rcif::Operand::const_id(constant_id)});
                return !failed_;
            };
            if (!emit_long_constant(0)) return false;
            if (!emit_temp_store(index_slot, long_type)) return false;
            const std::uint64_t cond_block = allocate_block();
            const std::uint64_t body_block = allocate_block();
            const std::uint64_t end_block = allocate_block();
            emit_br(cond_block);
            begin_block(cond_block);
            if (!emit_temp_load(index_slot, long_type)) return false;
            if (!emit_temp_load(count_slot, long_type)) return false;
            emit(rcif::Opcode::Lt, bool_type_id);
            emit_cond_br(body_block, end_block);
            begin_block(body_block);
            auto emit_element_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& target_location) -> bool {
                if (!emit_temp_load(pointer_slot, pointer_type)) {
                    return false;
                }
                if (!emit_temp_load(index_slot, long_type)) return false;
                emit(rcif::Opcode::AddrElem, pointer_type_id);
                if (failed_) return false;
                if (!same_value_type(pointer_type, target)) {
                    return convert_to(pointer_type, target, target_location);
                }
                return !failed_;
            };
            if (!emit_default_construct_aggregate(
                    struct_type, emit_element_pointer,
                    expression->location)) {
                return false;
            }
            if (!emit_temp_load(index_slot, long_type)) return false;
            if (!emit_long_constant(1)) return false;
            emit(rcif::Opcode::Add, long_type_id);
            if (!emit_temp_store(index_slot, long_type)) return false;
            emit_br(cond_block);
            begin_block(end_block);
            return emit_temp_load(pointer_slot, pointer_type);
        }
        if (expression->is_array_new) {
            if (!expression->array_count) {
                return fail(expression->location,
                            "new array expression has no element count");
            }
            if (!lower_expression(expression->array_count)) return false;
            emit(rcif::Opcode::NewArray, pointer_type_id);
        } else {
            emit(rcif::Opcode::New, pointer_type_id);
        }
        return !failed_;
    }
    const ClassDecl* cls = direct_class_decl(expression->target_type);
    if (!cls) {
        return fail(expression->location,
                    "new expression names unknown class '" +
                        expression->target_type->name + "'");
    }
    const TypePtr class_type = makeClassType(cls->name);
    const TypePtr pointer_type = makePointer(class_type);
    const std::uint64_t pointer_type_id = value_type_id(pointer_type);
    if (failed_) return false;

    if (expression->is_array_new) {
        // M1D-B2b: `new C[n]`. Evaluate the count once, allocate n physical
        // class records (D17 NewArray), then default-construct each element in
        // index order and write the vptr. The count is kept in
        // a long temp so the loop can use it after NewArray consumes the stack
        // value; the pointer temp yields the C* expression result.
        if (!expression->array_count) {
            return fail(expression->location,
                        "new class array expression has no element count");
        }
        if (!lower_expression(expression->array_count)) return false;
        const TypePtr long_type = makeScalar(TypeKind::Long);
        const std::uint64_t long_type_id = intern_scalar_type(long_type);
        if (failed_) return false;
        const TypePtr bool_type = makeScalar(TypeKind::Bool);
        const std::uint64_t bool_type_id = intern_scalar_type(bool_type);
        if (failed_) return false;
        if (!expression->array_count->type) {
            return fail(expression->location,
                        "new class array count has no type");
        }
        if (!convert_to(expression->array_count->type, long_type,
                        expression->array_count->location)) {
            return false;
        }
        const std::uint64_t count_slot = local_count_;
        ++local_count_;
        if (!emit_temp_store(count_slot, long_type)) return false;
        if (!emit_temp_load(count_slot, long_type)) return false;
        emit(rcif::Opcode::NewArray, pointer_type_id);
        const std::uint64_t pointer_slot = local_count_;
        ++local_count_;
        if (!emit_temp_store(pointer_slot, pointer_type)) return false;
        const std::uint64_t index_slot = local_count_;
        ++local_count_;

        auto emit_long_constant = [&](std::int64_t value) -> bool {
            const std::uint64_t constant_id =
                intern_i64_constant(long_type, value);
            if (failed_) return false;
            emit(rcif::Opcode::Const, long_type_id,
                 {rcif::Operand::const_id(constant_id)});
            return !failed_;
        };
        // index = 0; construct in index order, matching the AST interpreter and
        // the fixed class-array element order.
        if (!emit_long_constant(0)) return false;
        if (!emit_temp_store(index_slot, long_type)) return false;

        const std::uint64_t cond_block = allocate_block();
        const std::uint64_t body_block = allocate_block();
        const std::uint64_t end_block = allocate_block();
        emit_br(cond_block);
        begin_block(cond_block);
        if (!emit_temp_load(index_slot, long_type)) return false;
        if (!emit_temp_load(count_slot, long_type)) return false;
        emit(rcif::Opcode::Lt, bool_type_id);
        emit_cond_br(body_block, end_block);

        begin_block(body_block);
        auto emit_element_pointer =
            [&](const TypePtr& target,
                const SourceLocation& target_location) -> bool {
            if (!emit_temp_load(pointer_slot, pointer_type)) return false;
            if (!emit_temp_load(index_slot, long_type)) return false;
            emit(rcif::Opcode::AddrElem, pointer_type_id);
            if (failed_) return false;
            if (target && !same_value_type(pointer_type, target)) {
                if (!convert_to(pointer_type, target, target_location)) {
                    return false;
                }
            }
            return !failed_;
        };
        if (expression->callee) {
            auto entry_found =
                member_entry_by_decl_.find(expression->callee.get());
            if (entry_found == member_entry_by_decl_.end()) {
                return fail(expression->location,
                            "constructor of class '" + cls->name +
                                "' has no M1D lowering entry");
            }
            const FunctionEntry& ctor_entry = entries_[entry_found->second];
            const FunctionDecl& ctor = *expression->callee;
            if (!ctor.params.empty() || !expression->args.empty()) {
                return fail(expression->location,
                            "new class array constructor must be a zero-argument "
                            "default constructor");
            }
            if (!emit_element_pointer(
                    class_this_type(cls->name, false), expression->location)) {
                return false;
            }
            emit(rcif::Opcode::Call, 0,
                 {rcif::Operand::symbol_id(ctor_entry.symbol_id)});
            if (failed_) return false;
        } else {
            if (!emit_default_constructor_call(cls->name, emit_element_pointer,
                                               expression->location)) {
                return false;
            }
        }
        if (class_has_virtual_layout(cls->name)) {
            // Store the element's materialized vptr through its element
            // address (field 0 of the dynamic class record).
            if (!emit_vptr_value(cls->name, expression->location)) {
                return false;
            }
            if (!emit_temp_load(pointer_slot, pointer_type)) return false;
            if (!emit_temp_load(index_slot, long_type)) return false;
            emit(rcif::Opcode::AddrElem, pointer_type_id);
            const std::uint64_t vptr_type_id =
                value_type_id(vptr_value_type());
            if (failed_) return false;
            const std::uint64_t vptr_field_pointer_id =
                intern_pointer_type(vptr_type_id);
            if (failed_) return false;
            emit(rcif::Opcode::AddrField, vptr_field_pointer_id,
                 {rcif::Operand::immediate(0)});
            emit(rcif::Opcode::Store, 0);
            if (failed_) return false;
        }
        // index = index + 1; loop while index < count.
        if (!emit_temp_load(index_slot, long_type)) return false;
        if (!emit_long_constant(1)) return false;
        emit(rcif::Opcode::Add, long_type_id);
        if (!emit_temp_store(index_slot, long_type)) return false;
        emit_br(cond_block);
        begin_block(end_block);
        return emit_temp_load(pointer_slot, pointer_type);
    }

    emit(rcif::Opcode::New, pointer_type_id);
    const std::uint64_t slot = local_count_;
    ++local_count_;
    if (!emit_temp_store(slot, pointer_type)) return false;

    if (expression->new_move_init) {
        // M1D-B2b: `new C(make())` with no user move constructor constructs
        // the heap object with the implicit memberwise move; no default
        // constructor runs and the source call temporary stays destructible.
        if (expression->args.empty() || !expression->args[0]) {
            return fail(expression->location,
                        "new class move initialization has no source "
                        "expression");
        }
        if (!emit_class_construct_into_pointer(slot, class_type,
                                               expression->args[0], nullptr,
                                               false, true,
                                               expression->location)) {
            return false;
        }
    } else if (expression->callee) {
        auto entry_found =
            member_entry_by_decl_.find(expression->callee.get());
        if (entry_found == member_entry_by_decl_.end()) {
            return fail(expression->location,
                        "constructor of class '" + cls->name +
                            "' has no M1D lowering entry");
        }
        const FunctionEntry& ctor_entry = entries_[entry_found->second];
        const FunctionDecl& ctor = *expression->callee;
        if (expression->args.size() > ctor.params.size()) {
            return fail(expression->location,
                        "too many constructor arguments for class '" +
                            cls->name + "'");
        }
        if (!emit_temp_load(slot, pointer_type)) return false;
        const TypePtr& target_this = ctor_entry.decl->params[0].type;
        if (!same_value_type(pointer_type, target_this)) {
            if (!convert_to(pointer_type, target_this, expression->location)) {
                return false;
            }
        }
        const std::string label = cls->name + "::" + cls->short_name;
        for (std::size_t i = 0; i < ctor.params.size(); ++i) {
            const bool present =
                i < expression->args.size() &&
                expression->args[i] != nullptr &&
                !(i < expression->arg_present.size() &&
                  expression->arg_present[i] == 0);
            if (!emit_bound_argument(
                    present ? expression->args[i] : nullptr, present,
                    ctor.params[i], label, i)) {
                return false;
            }
        }
        emit(rcif::Opcode::Call, 0,
             {rcif::Operand::symbol_id(ctor_entry.symbol_id)});
        if (failed_) return false;
    } else {
        auto emit_receiver =
            [&](const TypePtr& target,
                const SourceLocation& location) -> bool {
            if (!emit_temp_load(slot, pointer_type)) return false;
            if (!same_value_type(pointer_type, target)) {
                if (!convert_to(pointer_type, target, location)) return false;
            }
            return !failed_;
        };
        if (!emit_default_constructor_call(cls->name, emit_receiver,
                                           expression->location)) {
            return false;
        }
    }

    if (!emit_vptr_store_pointer(cls->name, slot, pointer_type,
                                     expression->location)) {
        return false;
    }
    return emit_temp_load(slot, pointer_type);
}

// M1D-B2a: `delete pointer`. The operand is evaluated once into a pointer
// temp. Null deletes are no-ops (the destructor dispatch is guarded and D37
// DELETE itself ignores a null pointer). A virtual destructor dispatches
// through the materialized vtable destructor slot; otherwise the static
// class's destruction chain runs. D17 Delete then releases the allocation.
bool Lowerer::lower_delete_expression(const ExprPtr& expression) {
    if (!expression->lhs) {
        return fail(expression->location,
                    "delete expression has no pointer operand");
    }
    // `delete nullptr` is a statically null delete and needs no code.
    if (expression->lhs->kind == ExprKind::NullLiteral) return true;
    const TypePtr& pointer_type = expression->lhs->type;
    if (!pointer_type || pointer_type->kind != TypeKind::Pointer ||
        !pointer_type->element) {
        return fail(expression->location,
                    "delete requires a pointer in the lowering pass");
    }
    // M1D-B2b: a heap struct that stores class objects by value destroys its
    // class fields (per element for `new S[n]`) in reverse index order before
    // the allocation is released. The allocation length is read first so an
    // invalid delete fails before any destructor runs.
    if (pointer_type->element->kind == TypeKind::Struct &&
        type_contains_class_value(pointer_type->element) &&
        type_needs_destruction(pointer_type->element)) {
        if (!lower_expression(expression->lhs)) return false;
        const std::uint64_t slot = local_count_;
        ++local_count_;
        if (!emit_temp_store(slot, pointer_type)) return false;
        const std::uint64_t pointer_type_id = value_type_id(pointer_type);
        if (failed_) return false;
        const TypePtr struct_type =
            makeStructType(pointer_type->element->name);
        const TypePtr struct_pointer_type = makePointer(struct_type);
        const std::uint64_t struct_pointer_type_id =
            value_type_id(struct_pointer_type);
        if (failed_) return false;
        const TypePtr bool_type = makeScalar(TypeKind::Bool);
        const std::uint64_t bool_type_id = intern_scalar_type(bool_type);
        if (failed_) return false;
        const std::uint64_t destroy_block = allocate_block();
        const std::uint64_t skip_block = allocate_block();
        const std::uint64_t end_block = allocate_block();
        if (!emit_temp_load(slot, pointer_type)) return false;
        if (!emit_null_pointer_constant(pointer_type, expression->location)) {
            return false;
        }
        emit(rcif::Opcode::Eq, bool_type_id);
        emit_cond_br(skip_block, destroy_block);
        begin_block(destroy_block);
        const TypePtr long_type = makeScalar(TypeKind::Long);
        const std::uint64_t long_type_id =
            intern_scalar_type(long_type);
        if (failed_) return false;
        const std::uint64_t length_slot = local_count_;
        ++local_count_;
        if (!emit_temp_load(slot, pointer_type)) return false;
        emit(rcif::Opcode::ArrayLength, long_type_id);
        if (failed_) return false;
        if (!emit_temp_store(length_slot, long_type)) return false;
        const std::uint64_t index_slot = local_count_;
        ++local_count_;
        auto emit_long_constant = [&](std::int64_t value) -> bool {
            const std::uint64_t constant_id =
                intern_i64_constant(long_type, value);
            if (failed_) return false;
            emit(rcif::Opcode::Const, long_type_id,
                 {rcif::Operand::const_id(constant_id)});
            return !failed_;
        };
        if (!emit_temp_load(length_slot, long_type)) return false;
        if (!emit_long_constant(1)) return false;
        emit(rcif::Opcode::Sub, long_type_id);
        if (failed_) return false;
        if (!emit_temp_store(index_slot, long_type)) return false;
        const std::uint64_t cond_block = allocate_block();
        const std::uint64_t body_block = allocate_block();
        const std::uint64_t loop_end_block = allocate_block();
        emit_br(cond_block);
        begin_block(cond_block);
        if (!emit_temp_load(index_slot, long_type)) return false;
        if (!emit_long_constant(0)) return false;
        emit(rcif::Opcode::Ge, bool_type_id);
        emit_cond_br(body_block, loop_end_block);
        begin_block(body_block);
        auto emit_element_pointer =
            [&](const TypePtr& target,
                const SourceLocation& target_location) -> bool {
            if (!emit_temp_load(slot, pointer_type)) return false;
            if (!same_value_type(pointer_type, struct_pointer_type)) {
                if (!convert_to(pointer_type, struct_pointer_type,
                                target_location)) {
                    return false;
                }
            }
            if (!emit_temp_load(index_slot, long_type)) return false;
            emit(rcif::Opcode::AddrElem, struct_pointer_type_id);
            if (failed_) return false;
            if (!same_value_type(struct_pointer_type, target)) {
                if (!convert_to(struct_pointer_type, target,
                                target_location)) {
                    return false;
                }
            }
            return !failed_;
        };
        if (!emit_value_destruction(struct_type, emit_element_pointer,
                                    expression->location)) {
            return false;
        }
        if (!emit_temp_load(index_slot, long_type)) return false;
        if (!emit_long_constant(1)) return false;
        emit(rcif::Opcode::Sub, long_type_id);
        if (failed_) return false;
        if (!emit_temp_store(index_slot, long_type)) return false;
        emit_br(cond_block);
        begin_block(loop_end_block);
        emit_br(end_block);
        begin_block(skip_block);
        emit_br(end_block);
        begin_block(end_block);
        if (!emit_temp_load(slot, pointer_type)) return false;
        emit(rcif::Opcode::Delete, pointer_type_id);
        return !failed_;
    }
    // M1D-B2b: non-class delete has no destructor chain to run. The pointer is
    // consumed by D37 DELETE, whose allocation registry rejects non-heap,
    // stale and interior pointers with E_RUNTIME_BAD_DELETE.
    if (pointer_type->element->kind != TypeKind::Class) {
        if (!lower_expression(expression->lhs)) return false;
        const std::uint64_t pointer_type_id = value_type_id(pointer_type);
        if (failed_) return false;
        emit(rcif::Opcode::Delete, pointer_type_id);
        return !failed_;
    }
    const std::string static_class = pointer_type->element->name;
    const ClassDecl* cls = class_decl_by_name(static_class);
    if (!cls) {
        return fail(expression->location,
                    "delete of unknown class '" + static_class + "'");
    }
    if (!lower_expression(expression->lhs)) return false;
    const std::uint64_t slot = local_count_;
    ++local_count_;
    if (!emit_temp_store(slot, pointer_type)) return false;
    const std::uint64_t pointer_type_id = value_type_id(pointer_type);
    if (failed_) return false;

    const TypePtr bool_type = makeScalar(TypeKind::Bool);
    const std::uint64_t bool_type_id = intern_scalar_type(bool_type);
    if (failed_) return false;
    const std::uint64_t destroy_block = allocate_block();
    const std::uint64_t skip_block = allocate_block();
    const std::uint64_t end_block = allocate_block();

    if (!emit_temp_load(slot, pointer_type)) return false;
    if (!emit_null_pointer_constant(pointer_type, expression->location)) {
        return false;
    }
    emit(rcif::Opcode::Eq, bool_type_id);
    emit_cond_br(skip_block, destroy_block);

    begin_block(destroy_block);
    // M1D-B2b: `delete p` where p is C* may name a single `new C` allocation
    // (length 1) or a `new C[n]` allocation (length n). The length is read from
    // the live allocation before any destructor runs, so an invalid delete
    // (local/stale/interior pointer) fails without an observable destructor.
    // Elements are then destroyed from n-1 down to 0, each element running the
    // same static/dynamic destructor semantics as a single object; DELETE frees
    // the whole allocation afterwards.
    const TypePtr long_type = makeScalar(TypeKind::Long);
    const std::uint64_t long_type_id = intern_scalar_type(long_type);
    if (failed_) return false;
    const std::uint64_t length_slot = local_count_;
    ++local_count_;
    if (!emit_temp_load(slot, pointer_type)) return false;
    emit(rcif::Opcode::ArrayLength, long_type_id);
    if (failed_) return false;
    if (!emit_temp_store(length_slot, long_type)) return false;
    const bool needs_element_loop =
        class_has_virtual_destructor(static_class) ||
        class_has_destructor_chain(static_class);
    if (needs_element_loop) {
        const std::uint64_t index_slot = local_count_;
        ++local_count_;
        auto emit_long_constant = [&](std::int64_t value) -> bool {
            const std::uint64_t constant_id =
                intern_i64_constant(long_type, value);
            if (failed_) return false;
            emit(rcif::Opcode::Const, long_type_id,
                 {rcif::Operand::const_id(constant_id)});
            return !failed_;
        };
        // Emit one reverse destruction loop for elements whose dynamic class is
        // `dynamic_class`. The static pointer is cast (offset 0) to that
        // class's pointer type before ADDR_ELEM, so the stride is the physical
        // record size of the dynamic class; a base-pointer delete of
        // `new Derived[n]` therefore walks Derived elements, not Base ones.
        auto emit_loop_for =
            [&](const std::string& dynamic_class,
                const TypePtr& dynamic_pointer_type) -> bool {
            const std::uint64_t dynamic_pointer_type_id =
                value_type_id(dynamic_pointer_type);
            if (failed_) return false;
            if (!emit_temp_load(length_slot, long_type)) return false;
            if (!emit_long_constant(1)) return false;
            emit(rcif::Opcode::Sub, long_type_id);
            if (!emit_temp_store(index_slot, long_type)) return false;
            const std::uint64_t cond_block = allocate_block();
            const std::uint64_t body_block = allocate_block();
            const std::uint64_t loop_end_block = allocate_block();
            emit_br(cond_block);
            begin_block(cond_block);
            if (!emit_temp_load(index_slot, long_type)) return false;
            if (!emit_long_constant(0)) return false;
            emit(rcif::Opcode::Ge, bool_type_id);
            emit_cond_br(body_block, loop_end_block);

            begin_block(body_block);
            auto emit_element_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& target_location) -> bool {
                if (!emit_temp_load(slot, pointer_type)) return false;
                if (!same_value_type(pointer_type, dynamic_pointer_type)) {
                    emit(rcif::Opcode::Cast, dynamic_pointer_type_id);
                    if (failed_) return false;
                }
                if (!emit_temp_load(index_slot, long_type)) return false;
                emit(rcif::Opcode::AddrElem, dynamic_pointer_type_id);
                if (failed_) return false;
                if (target && !same_value_type(dynamic_pointer_type, target)) {
                    if (!convert_to(dynamic_pointer_type, target,
                                    target_location)) {
                        return false;
                    }
                }
                return !failed_;
            };
            if (!emit_destructor_chain_via_address(dynamic_class,
                                                   emit_element_pointer,
                                                   expression->location)) {
                return false;
            }
            if (!emit_temp_load(index_slot, long_type)) return false;
            if (!emit_long_constant(1)) return false;
            emit(rcif::Opcode::Sub, long_type_id);
            if (!emit_temp_store(index_slot, long_type)) return false;
            emit_br(cond_block);
            begin_block(loop_end_block);
            return !failed_;
        };
        if (class_has_virtual_destructor(static_class)) {
            // Materialized vtable dispatch for delete: the element's vptr
            // selects the complete-destructor thunk of the dynamic class, and
            // the typeinfo descriptor reached through vtable[-1] supplies the
            // dynamic element stride. This replaces the old class-id candidate
            // search and works for every materialized class in the hierarchy,
            // including a base-pointer delete of `new Derived[n]`.
            auto info = virtual_classes_.find(static_class);
            if (info == virtual_classes_.end() ||
                info->second.dtor_slot == static_cast<std::size_t>(-1)) {
                return fail(expression->location,
                            "delete of class '" + static_class +
                                "' has no materialized virtual destructor slot");
            }
            const VirtualSlotInfo& dtor_slot_info =
                virtual_slots_[info->second.slot_ids[info->second.dtor_slot]];
            const std::uint64_t dtor_pointer_type_id =
                dtor_slot_info.function_pointer_type_id;
            if (dtor_pointer_type_id == 0) {
                return fail(expression->location,
                            "delete of class '" + static_class +
                                "' has no materialized virtual destructor "
                                "signature");
            }
            const TypePtr owner_this =
                class_this_type(dtor_slot_info.owner_class, false);
            const std::uint64_t owner_this_id = value_type_id(owner_this);
            if (failed_) return false;
            const std::uint64_t vptr_type_id =
                value_type_id(vptr_value_type());
            if (failed_) return false;
            const std::uint64_t vptr_field_pointer_id =
                intern_pointer_type(vptr_type_id);
            if (failed_) return false;
            const std::uint64_t void_pointer_type_id =
                intern_pointer_type(intern_void_type());
            if (failed_) return false;
            const TypePtr typeinfo_pointer_type =
                makePointer(makeStructType("$typeinfo"));
            const std::uint64_t typeinfo_pointer_type_id =
                intern_pointer_type(value_type_id(
                    makeStructType("$typeinfo")));
            if (failed_) return false;
            const std::uint64_t long_pointer_type_id =
                intern_pointer_type(long_type_id);
            if (failed_) return false;
            const TypePtr char_pointer_type =
                makePointer(makeScalar(TypeKind::Char));
            const std::uint64_t char_pointer_type_id =
                value_type_id(char_pointer_type);
            if (failed_) return false;

            const std::uint64_t dispatch_block = allocate_block();
            const std::uint64_t loop_end_block = allocate_block();
            if (!emit_temp_load(length_slot, long_type)) return false;
            if (!emit_long_constant(0)) return false;
            emit(rcif::Opcode::Gt, bool_type_id);
            emit_cond_br(dispatch_block, loop_end_block);
            begin_block(dispatch_block);

            // Dynamic element stride = ((typeinfo*)vptr[-1])->size. vtable[-1]
            // is one `void*` element before the vptr's address point.
            const std::uint64_t stride_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(slot, pointer_type)) return false;
            emit(rcif::Opcode::AddrField, vptr_field_pointer_id,
                 {rcif::Operand::immediate(0)});
            emit(rcif::Opcode::Load, vptr_type_id);
            if (!emit_long_constant(1)) return false;
            emit(rcif::Opcode::Sub, vptr_type_id);
            if (failed_) return false;
            emit(rcif::Opcode::Load, void_pointer_type_id);
            emit(rcif::Opcode::Cast, typeinfo_pointer_type_id);
            emit(rcif::Opcode::AddrField, long_pointer_type_id,
                 {rcif::Operand::immediate(format::typeinfo::kFieldSize)});
            emit(rcif::Opcode::Load, long_type_id);
            if (failed_) return false;
            if (!emit_temp_store(stride_slot, long_type)) return false;

            const std::uint64_t index_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(length_slot, long_type)) return false;
            if (!emit_long_constant(1)) return false;
            emit(rcif::Opcode::Sub, long_type_id);
            if (!emit_temp_store(index_slot, long_type)) return false;

            const std::uint64_t cond_block = allocate_block();
            const std::uint64_t body_block = allocate_block();
            emit_br(cond_block);
            begin_block(cond_block);
            if (!emit_temp_load(index_slot, long_type)) return false;
            if (!emit_long_constant(0)) return false;
            emit(rcif::Opcode::Ge, bool_type_id);
            emit_cond_br(body_block, loop_end_block);
            begin_block(body_block);

            // Function value: the first element's vtable destructor slot.
            if (!emit_temp_load(slot, pointer_type)) return false;
            emit(rcif::Opcode::AddrField, vptr_field_pointer_id,
                 {rcif::Operand::immediate(0)});
            emit(rcif::Opcode::Load, vptr_type_id);
            const std::uint64_t slot_index_constant = intern_i64_constant(
                long_type,
                static_cast<std::int64_t>(info->second.dtor_slot));
            if (failed_) return false;
            emit(rcif::Opcode::Const, long_type_id,
                 {rcif::Operand::const_id(slot_index_constant)});
            emit(rcif::Opcode::AddrElem, vptr_type_id);
            emit(rcif::Opcode::Load, void_pointer_type_id);
            emit(rcif::Opcode::Cast, dtor_pointer_type_id);
            if (failed_) return false;

            // this = (owner*)head + index * dynamic_stride bytes. The byte
            // pointer arithmetic gives the dynamic class size a run-time
            // stride; the pointer is cast to the destructor slot's owner this.
            if (!emit_temp_load(slot, pointer_type)) return false;
            emit(rcif::Opcode::Cast, char_pointer_type_id);
            if (!emit_temp_load(index_slot, long_type)) return false;
            if (!emit_temp_load(stride_slot, long_type)) return false;
            emit(rcif::Opcode::Mul, long_type_id);
            emit(rcif::Opcode::Add, char_pointer_type_id);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, owner_this_id);
            if (failed_) return false;
            emit(rcif::Opcode::CallIndirect, 0,
                 {rcif::Operand::immediate(1)});
            if (failed_) return false;

            if (!emit_temp_load(index_slot, long_type)) return false;
            if (!emit_long_constant(1)) return false;
            emit(rcif::Opcode::Sub, long_type_id);
            if (!emit_temp_store(index_slot, long_type)) return false;
            emit_br(cond_block);
            begin_block(loop_end_block);
        } else {
            if (!emit_loop_for(static_class, pointer_type)) return false;
        }
    }
    emit_br(end_block);

    begin_block(skip_block);
    emit_br(end_block);

    begin_block(end_block);
    if (!emit_temp_load(slot, pointer_type)) return false;
    emit(rcif::Opcode::Delete, pointer_type_id);
    return !failed_;
}

bool Lowerer::emit_this_pointer(const TypePtr& target_type,
                                const SourceLocation& location) {
    LocalSlot slot;
    if (!lookup_local("this", slot) || !slot.type ||
        slot.type->kind != TypeKind::Pointer) {
        return fail(location,
                    "'this' is not bound to a class pointer in this function");
    }
    const std::uint64_t type_id = value_type_id(slot.type);
    if (failed_) return false;
    emit(rcif::Opcode::Local, type_id,
         {rcif::Operand::immediate(slot.slot)});
    if (target_type && !same_value_type(slot.type, target_type)) {
        if (!convert_to(slot.type, target_type, location)) return false;
    }
    return !failed_;
}

bool Lowerer::emit_class_field_construct(
    const std::string& owner_class, const Field& field,
    std::uint64_t field_index, const MemberInit* init,
    const std::function<bool(const TypePtr&, const SourceLocation&)>&
        emit_owner,
    const SourceLocation& location) {
    if (!field.type) return true;
    const bool class_array = is_class_object_array_type(field.type);
    if (!class_array && field.type->kind != TypeKind::Class) return true;
    const TypePtr owner_type = makeClassType(owner_class);
    const TypePtr storage_type = field_storage_type(owner_type, field.type);
    const std::uint64_t storage_type_id = value_type_id(storage_type);
    if (failed_) return false;
    const std::uint64_t field_pointer_type_id =
        intern_pointer_type(storage_type_id);
    if (failed_) return false;
    const TypePtr field_pointer = makePointer(storage_type);
    const TypePtr nonconst_field_pointer =
        makePointer(makeClassType(class_array ? field.type->element->name
                                              : field.type->name));
    auto emit_field_address =
        [&](const TypePtr& target, const SourceLocation& field_location)
            -> bool {
        if (!emit_owner(class_this_type(owner_class, false),
                        field_location)) {
            return false;
        }
        emit(rcif::Opcode::AddrField, field_pointer_type_id,
             {rcif::Operand::immediate(field_index)});
        if (failed_) return false;
        if (!same_value_type(field_pointer, target)) {
            const std::uint64_t target_id = value_type_id(target);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, target_id);
            if (failed_) return false;
        }
        return !failed_;
    };

    if (class_array) {
        // M1D-B2b: class-array fields have no constructor argument list. Every
        // element is default-constructed in index order at the field's
        // declaration point; a virtual-layout element then receives its
        // vptr. The element address is the field address +
        // the D17 array stride (the physical nested class record).
        if (init) {
            return fail(location,
                        "class array field '" + field.name +
                            "' cannot be initialized in a constructor member "
                            "initializer list");
        }
        if (field.type->array_size <= 0) {
            return fail(location,
                        "class array field '" + field.name +
                            "' has no fixed positive element count");
        }
        const TypePtr element_type = storage_type->element;
        if (!element_type || element_type->kind != TypeKind::Class) {
            return fail(location,
                        "class array field '" + field.name +
                            "' has no class element type");
        }
        const TypePtr element_pointer_type =
            makePointer(makeClassType(element_type->name));
        const std::uint64_t element_pointer_type_id =
            value_type_id(element_pointer_type);
        if (failed_) return false;
        const TypePtr index_type = makeScalar(TypeKind::Int);
        const std::uint64_t index_type_id = intern_scalar_type(index_type);
        if (failed_) return false;
        const std::uint64_t count =
            static_cast<std::uint64_t>(field.type->array_size);
        for (std::uint64_t i = 0; i < count; ++i) {
            auto emit_element_address =
                [&](const TypePtr& target,
                    const SourceLocation& field_location) -> bool {
                if (!emit_field_address(field_pointer, field_location)) {
                    return false;
                }
                const std::uint64_t constant_id = intern_i64_constant(
                    index_type, static_cast<std::int64_t>(i));
                if (failed_) return false;
                emit(rcif::Opcode::Const, index_type_id,
                     {rcif::Operand::const_id(constant_id)});
                emit(rcif::Opcode::AddrElem, element_pointer_type_id);
                if (failed_) return false;
                if (!same_value_type(element_pointer_type, target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (!emit_default_constructor_call(element_type->name,
                                               emit_element_address,
                                               location)) {
                return false;
            }
            if (class_has_virtual_layout(element_type->name)) {
                const std::uint64_t element_slot = local_count_;
                ++local_count_;
                if (!emit_element_address(element_pointer_type, location)) {
                    return false;
                }
                if (!emit_temp_store(element_slot, element_pointer_type)) {
                    return false;
                }
                if (!emit_vptr_store_pointer(element_type->name,
                                                 element_slot,
                                                 element_pointer_type,
                                                 location)) {
                    return false;
                }
            }
        }
        return !failed_;
    }

    if (init && init->constructor) {
        auto entry_found = member_entry_by_decl_.find(init->constructor.get());
        if (entry_found == member_entry_by_decl_.end()) {
            return fail(location,
                        "constructor of class field '" + field.name +
                            "' has no M1D lowering entry");
        }
        const FunctionEntry& ctor_entry = entries_[entry_found->second];
        const FunctionDecl& ctor = *init->constructor;
        const TypePtr& target_this = ctor_entry.decl->params[0].type;
        if (!emit_field_address(target_this, location)) return false;
        if (init->args.size() > ctor.params.size()) {
            return fail(location,
                        "too many constructor arguments for class field '" +
                            field.name + "'");
        }
        const std::string label =
            ctor.owner_class.empty() ? ctor.name
                                     : ctor.owner_class + "::" + ctor.name;
        for (std::size_t i = 0; i < ctor.params.size(); ++i) {
            const bool present =
                i < init->args.size() && init->args[i] != nullptr &&
                !(i < init->arg_present.size() &&
                  init->arg_present[i] == 0);
            if (!emit_bound_argument(present ? init->args[i] : nullptr,
                                     present, ctor.params[i], label, i)) {
                return false;
            }
        }
        emit(rcif::Opcode::Call, 0,
             {rcif::Operand::symbol_id(ctor_entry.symbol_id)});
        if (failed_) return false;
    } else if (init && init->implicit_move) {
        // M1D-B2b: `c(make())` with no user move constructor: implicit
        // memberwise move construction from a non-const class rvalue source.
        // No default constructor of the field is run.
        if (init->args.size() != 1 || !init->args[0]) {
            return fail(location,
                        "implicit class-field move of '" + field.name +
                            "' has no source expression");
        }
        const TypePtr field_storage_type = makeClassType(field.type->name);
        const std::uint64_t target_field_slot = local_count_;
        ++local_count_;
        if (!emit_field_address(nonconst_field_pointer, location)) {
            return false;
        }
        if (!emit_temp_store(target_field_slot, nonconst_field_pointer)) {
            return false;
        }
        if (!emit_class_construct_into_pointer(target_field_slot,
                                               field_storage_type,
                                               init->args[0], nullptr, false,
                                               true, location)) {
            return false;
        }
    } else if (init && init->implicit_copy) {
        // `c(other)` where the field class has no user copy constructor:
        // implicit memberwise copy construction from the same-type class
        // lvalue. No default constructor of the field is run.
        if (init->args.size() != 1 || !init->args[0]) {
            return fail(location,
                        "implicit class-field copy of '" + field.name +
                            "' has no source expression");
        }
        const ExprPtr& source = init->args[0];
        bool source_const = false;
        TypePtr source_type = source->type;
        while (source_type && source_type->kind == TypeKind::Reference) {
            if (source_type->is_const) source_const = true;
            source_type = source_type->element;
        }
        if (source_type && source_type->is_const) source_const = true;
        const std::uint64_t source_field_slot = local_count_;
        ++local_count_;
        if (!emit_lvalue_address(source)) return false;
        const std::uint64_t nonconst_field_pointer_id =
            value_type_id(nonconst_field_pointer);
        if (failed_) return false;
        if (!source_type ||
            !same_value_type(makePointer(source_type),
                             nonconst_field_pointer)) {
            emit(rcif::Opcode::Cast, nonconst_field_pointer_id);
            if (failed_) return false;
        }
        if (!emit_temp_store(source_field_slot, nonconst_field_pointer)) {
            return false;
        }
        const std::uint64_t target_field_slot = local_count_;
        ++local_count_;
        if (!emit_field_address(nonconst_field_pointer, location)) {
            return false;
        }
        if (!emit_temp_store(target_field_slot, nonconst_field_pointer)) {
            return false;
        }
        if (!emit_class_copy_object(field.type->name, source_field_slot,
                                    target_field_slot, true, source_const,
                                    false, location)) {
            return false;
        }
    } else {
        if (!emit_default_constructor_call(field.type->name,
                                           emit_field_address, location)) {
            return false;
        }
    }
    // M1D-B2b: a virtual-layout class field stores its vptr in its own hidden
    // field. The constructor sets it too; writing it after
    // the implicit default chain keeps classes without a user constructor
    // consistent as well.
    if (class_has_virtual_layout(field.type->name)) {
        // The field object is an actual object of the field's static class, so
        // its vptr is the address point of that class's vtable.
        if (!emit_vptr_value(field.type->name, location)) return false;
        if (!emit_field_address(nonconst_field_pointer, location)) {
            return false;
        }
        const std::uint64_t vptr_type_id =
            value_type_id(vptr_value_type());
        if (failed_) return false;
        const std::uint64_t vptr_field_pointer_id =
            intern_pointer_type(vptr_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::AddrField, vptr_field_pointer_id,
             {rcif::Operand::immediate(0)});
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
    }
    return !failed_;
}

bool Lowerer::emit_default_constructor_call(
    const std::string& class_name,
    const std::function<bool(const TypePtr&, const SourceLocation&)>&
        emit_receiver,
    const SourceLocation& location) {
    const ClassDecl* cls = class_decl_by_name(class_name);
    if (!cls) {
        return fail(location,
                    "default construction of unknown class '" + class_name +
                        "' cannot be lowered");
    }
    if (!cls->ctors.empty()) {
        FunctionDeclPtr zero;
        for (const FunctionDeclPtr& ctor : cls->ctors) {
            if (ctor && ctor->params.empty()) {
                zero = ctor;
                break;
            }
        }
        if (!zero) {
            return fail(location,
                        "class '" + class_name +
                            "' has no zero-argument constructor for default "
                            "construction");
        }
        auto entry_found = member_entry_by_decl_.find(zero.get());
        if (entry_found == member_entry_by_decl_.end()) {
            return fail(zero->location,
                        "constructor of class '" + class_name +
                            "' has no M1D lowering entry");
        }
        const FunctionEntry& entry = entries_[entry_found->second];
        if (!emit_receiver(class_this_type(class_name, false), location)) {
            return false;
        }
        emit(rcif::Opcode::Call, 0,
             {rcif::Operand::symbol_id(entry.symbol_id)});
        return !failed_;
    }
    if (cls->has_base) {
        if (!emit_default_constructor_call(cls->base_name, emit_receiver,
                                           location)) {
            return false;
        }
    }
    // M1D-B2b: default-construct every class-typed field in declaration order
    // after the base chain and before the (implicit empty) body.
    const TypePtr owner_type = makeClassType(class_name);
    const std::vector<Field>* layout = fields_for_type(owner_type);
    if (!layout) {
        return fail(location,
                    "class '" + class_name +
                        "' has no flattened field layout for default "
                        "construction");
    }
    for (const Field& field : cls->fields) {
        if (!field.type) continue;
        const bool class_field = field.type->kind == TypeKind::Class;
        const bool class_array_field =
            is_class_object_array_type(field.type);
        if (!class_field && !class_array_field &&
            !type_contains_class_value(field.type)) {
            continue;
        }
        std::uint64_t field_index = 0;
        bool found = false;
        for (std::size_t i = 0; i < layout->size(); ++i) {
            if ((*layout)[i].name == field.name) {
                field_index = static_cast<std::uint64_t>(i);
                found = true;
                break;
            }
        }
        if (!found) {
            return fail(location,
                        "internal lowering error: class field '" + field.name +
                            "' of '" + class_name +
                            "' is missing from the D17 class layout");
        }
        if (!class_field && !class_array_field) {
            const TypePtr storage_type =
                field_storage_type(owner_type, field.type);
            const std::uint64_t storage_type_id =
                value_type_id(storage_type);
            if (failed_) return false;
            const std::uint64_t field_pointer_type_id =
                intern_pointer_type(storage_type_id);
            if (failed_) return false;
            const TypePtr field_pointer_type = makePointer(storage_type);
            auto emit_field_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& field_location) -> bool {
                if (!emit_receiver(class_this_type(class_name, false),
                                   field_location)) {
                    return false;
                }
                emit(rcif::Opcode::AddrField, field_pointer_type_id,
                     {rcif::Operand::immediate(field_index)});
                if (failed_) return false;
                if (!same_value_type(field_pointer_type, target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (!emit_default_construct_aggregate(field.type,
                                                  emit_field_pointer,
                                                  location)) {
                return false;
            }
            continue;
        }
        if (!emit_class_field_construct(class_name, field, field_index,
                                        nullptr, emit_receiver, location)) {
            return false;
        }
    }
    return true;
}

bool Lowerer::emit_reference_address(const ExprPtr& expression,
                                     const TypePtr& target,
                                     const SourceLocation& location) {
    if (!emit_lvalue_address(expression)) return false;
    if (!target) return true;
    // Class references always bind through a pointer CAST: derived-to-base
    // and const-qualified bindings are no-op value casts (the base subobject
    // is at offset 0). Struct references only need the CAST when the target
    // adds const over the argument's source type; D37 keeps const aggregate
    // records distinct, so a `const S&` parameter would otherwise receive an
    // `S&` handle and fail verification.
    if (target->kind == TypeKind::Struct) {
        TypePtr source = expression && expression->type ? expression->type : nullptr;
        while (source && source->kind == TypeKind::Reference) {
            source = source->element;
        }
        if (!source ||
            (source->name == target->name &&
             source->is_const == target->is_const)) {
            return true;
        }
    } else if (target->kind != TypeKind::Class) {
        return true;
    }
    const std::uint64_t target_type_id = value_type_id(target);
    if (failed_) return false;
    const std::uint64_t pointer_type_id =
        intern_pointer_type(target_type_id);
    if (failed_) return false;
    // Derived-to-base and const-qualified reference bindings are no-op value
    // casts; the base subobject is at offset 0.
    emit(rcif::Opcode::Cast, pointer_type_id);
    return !failed_;
}

bool Lowerer::lower_this_expression(const ExprPtr& expression) {
    if (!expression->type || expression->type->kind != TypeKind::Pointer) {
        return fail(expression->location,
                    "'this' has an unsupported type " +
                        describe_type(expression->type));
    }
    return emit_this_pointer(expression->type, expression->location);
}

bool Lowerer::emit_rvalue_reference_argument(const ExprPtr& argument,
                                             const TypePtr& target,
                                             const SourceLocation& location) {
    if (!argument || !target) {
        return fail(location,
                    "rvalue-reference argument has no target type");
    }
    const TypePtr pointer_type = makePointer(target);
    if (!pointer_type) {
        return fail(location,
                    "rvalue-reference target cannot be pointed to");
    }
    if (target->kind == TypeKind::Class &&
        !is_lvalue_expression(argument)) {
        const TypePtr storage_type = makeClassType(target->name);
        std::uint64_t address_slot = local_count_;
        ++local_count_;
        if (!emit_class_source_address(argument, storage_type,
                                       &address_slot,
                                       argument->location)) {
            return false;
        }
        const TypePtr storage_pointer = makePointer(storage_type);
        const std::uint64_t storage_pointer_id =
            value_type_id(storage_pointer);
        const std::uint64_t pointer_type_id = value_type_id(pointer_type);
        if (failed_) return false;
        if (!emit_temp_load(address_slot, storage_pointer)) return false;
        if (storage_pointer_id != pointer_type_id) {
            emit(rcif::Opcode::Cast, pointer_type_id);
            if (failed_) return false;
        }
        return true;
    }
    const std::uint64_t temp_slot = local_count_;
    ++local_count_;
    if (!lower_value_as(argument, target, argument->location)) return false;
    const std::uint64_t target_type_id = value_type_id(target);
    if (failed_) return false;
    const std::uint64_t pointer_type_id =
        intern_pointer_type(target_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, pointer_type_id,
         {rcif::Operand::immediate(temp_slot)});
    emit(rcif::Opcode::Store, 0);
    if (failed_) return false;
    emit(rcif::Opcode::AddrLocal, pointer_type_id,
         {rcif::Operand::immediate(temp_slot)});
    if (failed_) return false;
    return true;
}

bool Lowerer::emit_bound_argument(const ExprPtr& argument, bool present,
                                 const Param& param, const std::string& label,
                                  std::size_t index) {
    if (!argument || !present) {
        return fail(param.location,
                    "missing argument " + std::to_string(index + 1) +
                        " of '" + label + "'");
    }
    if (!param.type) {
        return fail(param.location,
                    "parameter " + std::to_string(index + 1) + " of '" + label +
                        "' has no resolved type");
    }
    if (param.type->kind == TypeKind::Reference) {
        TypePtr target;
        if (!validate_reference_type(
                param.type, param.location,
                "parameter " + std::to_string(index + 1) + " ('" + param.name +
                    "') of '" + label + "'",
                target)) {
            return false;
        }
        if (param.type->is_rvalue) {
            if (!target) {
                return fail(argument->location,
                            "rvalue-reference argument " +
                                std::to_string(index + 1) + " of '" + label +
                                "' has no target type");
            }
            if (!emit_rvalue_reference_argument(argument, target,
                                                argument->location)) {
                return false;
            }
            return true;
        }
        // RC-EXP-06: a class/struct temporary (including a conversion result or
        // synthesized converting-constructor temporary) binds to a const
        // lvalue-reference parameter by materializing a temporary at the call
        // site.
        if (target && target->is_const && !is_lvalue_expression(argument)) {
            const TypeClass target_class = classify_type(target);
            const TypeClass argument_class = classify_type(argument->type);
            if ((target_class == TypeClass::Struct ||
                 target_class == TypeClass::NominalStruct) &&
                (argument_class == TypeClass::Struct ||
                 argument_class == TypeClass::NominalStruct)) {
                return emit_rvalue_reference_argument(argument, target,
                                                      argument->location);
            }
        }
        return emit_reference_address(argument, target, argument->location);
    }
    if (param.type->kind == TypeKind::Class) {
        // M1D-B2b: by-value class argument for a method/constructor parameter.
        // Copy-construct the callee parameter's object in a caller carrier with
        // the checker-selected copy constructor (or implicit memberwise copy).
        return lower_class_argument(argument, param.type, argument->location);
    }
    if (param.type->kind == TypeKind::Struct &&
        type_contains_class_value(param.type)) {
        // Copy/move-construct the struct's class fields into a caller carrier;
        // the callee parameter binding owns and destroys that copy.
        return lower_struct_argument(argument, param.type,
                                     argument->location);
    }
    if (classify_type(argument->type) == TypeClass::Array &&
        (!param.type || param.type->kind != TypeKind::Pointer)) {
        // A pointer parameter accepts the decayed array address; any other
        // target has no whole-array ABI (RC-TYP-02).
        return fail(argument->location,
                    "plain array values cannot be passed as member function "
                    "arguments in the RCIF lowering pass (no array ABI)");
    }
    return lower_value_as(argument, param.type, argument->location);
}

bool Lowerer::lower_method_call(const ExprPtr& expression) {
    if (!expression->callee) {
        return fail(expression->location,
                    "member call has no selected member declaration");
    }
    const FunctionDecl& method = *expression->callee;
    // A declared virtual function (including an override and a pure virtual)
    // is dispatched through the materialized vtable: load the object's vptr,
    // index the vtable slot named by the declaration, and call the function
    // pointer stored there with CALL_INDIRECT. Every non-virtual call keeps the
    // direct hidden-function call.
    const bool virtual_call = method.is_virtual || method.is_override ||
                              method.is_pure || method.is_final;

    std::size_t entry_index = 0;
    std::size_t slot_id = static_cast<std::size_t>(-1);
    TypePtr this_param;
    if (virtual_call) {
        auto slot_found = virtual_slot_by_decl_.find(expression->callee.get());
        if (slot_found == virtual_slot_by_decl_.end()) {
            return fail(expression->location,
                        "virtual member function '" + method.name +
                            "' has no materialized vtable slot");
        }
        slot_id = slot_found->second;
        const VirtualSlotInfo& slot = virtual_slots_[slot_id];
        this_param =
            class_this_type(slot.owner_class, slot.is_const_method);
    } else {
        auto entry_found =
            member_entry_by_decl_.find(expression->callee.get());
        if (entry_found == member_entry_by_decl_.end()) {
            return fail(expression->location,
                        "member function '" + method.name +
                            "' has no M1B lowering entry");
        }
        entry_index = entry_found->second;
        if (entries_[entry_index].decl->params.empty()) {
            return fail(expression->location,
                        "internal lowering error: hidden member function has no "
                        "this parameter");
        }
        this_param = entries_[entry_index].decl->params[0].type;
    }

    // Receiver evaluation (source order before the arguments). Leaves the
    // converted this pointer on the stack.
    auto emit_receiver_this = [&]() -> bool {
        if (expression->implicit_this) {
            return emit_this_pointer(this_param, expression->location);
        }
        if (!expression->lhs ||
            expression->lhs->kind != ExprKind::Member ||
            !expression->lhs->lhs) {
            return fail(expression->location,
                        "member call has no receiver expression");
        }
        const ExprPtr& receiver = expression->lhs->lhs;
        if (receiver->kind == ExprKind::This) {
            return emit_this_pointer(this_param, expression->location);
        }
        if (receiver->type && receiver->type->kind == TypeKind::Pointer) {
            // p->f(), including a base method selected through a derived class
            // pointer. The hidden function's explicit this parameter may name a
            // base class and/or add const; the base subobject is at offset 0 so
            // the conversion is a pointer CAST.
            if (!receiver->type->element ||
                receiver->type->element->kind != TypeKind::Class) {
                return fail(expression->location,
                            "member call receiver has type " +
                                describe_type(receiver->type) +
                                ", not a pointer to a class");
            }
            if (!lower_expression(receiver)) return false;
            if (!same_value_type(receiver->type, this_param)) {
                if (!convert_to(receiver->type, this_param,
                                expression->location)) {
                    return false;
                }
            }
            return !failed_;
        }
        if (!receiver->type || receiver->type->kind != TypeKind::Class) {
            return fail(expression->location,
                        "member call receiver has type " +
                            describe_type(receiver->type) +
                            ", not a class object or class pointer");
        }
        if (is_lvalue_expression(receiver)) {
            if (!emit_lvalue_address(receiver)) return false;
        } else {
            // Method calls on class rvalue temporaries: materialize the
            // receiver into its owning caller temporary and bind `this` to that
            // object so the vtable load and any method side effects reach the
            // temporary's destructor.
            const TypePtr storage_type = makeClassType(receiver->type->name);
            std::uint64_t receiver_address_slot = local_count_;
            ++local_count_;
            if (!emit_class_source_address(receiver, storage_type,
                                           &receiver_address_slot,
                                           receiver->location)) {
                return false;
            }
            if (!emit_temp_load(receiver_address_slot,
                                makePointer(storage_type))) {
                return false;
            }
        }
        // Class local storage and all its addresses use the non-const class
        // record (constructors/destructors always take C*); a const method call
        // converts the C* to const C* here.
        const TypePtr from = makePointer(makeClassType(receiver->type->name));
        if (!convert_to(from, this_param, expression->location)) {
            return false;
        }
        return !failed_;
    };

    std::uint64_t this_slot = 0;
    if (virtual_call) {
        this_slot = local_count_;
        ++local_count_;
        if (!emit_receiver_this()) return false;
        if (!emit_temp_store(this_slot, this_param)) return false;

        const VirtualSlotInfo& slot = virtual_slots_[slot_id];
        if (slot.function_pointer_type_id == 0) {
            return fail(expression->location,
                        "virtual member function '" + method.name +
                            "' has no materialized vtable signature");
        }
        const TypePtr long_type = makeScalar(TypeKind::Long);
        const std::uint64_t long_type_id = intern_scalar_type(long_type);
        if (failed_) return false;
        const std::uint64_t vptr_type_id = value_type_id(vptr_value_type());
        if (failed_) return false;
        const std::uint64_t field_pointer_type_id =
            intern_pointer_type(vptr_type_id);
        if (failed_) return false;
        const std::uint64_t void_pointer_type_id =
            intern_pointer_type(intern_void_type());
        if (failed_) return false;

        // Load the vptr stored at object offset 0 and index the slot.
        if (!emit_temp_load(this_slot, this_param)) return false;
        emit(rcif::Opcode::AddrField, field_pointer_type_id,
             {rcif::Operand::immediate(0)});
        emit(rcif::Opcode::Load, vptr_type_id);
        const std::uint64_t index_constant = intern_i64_constant(
            long_type, static_cast<std::int64_t>(slot.vtable_index));
        if (failed_) return false;
        emit(rcif::Opcode::Const, long_type_id,
             {rcif::Operand::const_id(index_constant)});
        emit(rcif::Opcode::AddrElem, vptr_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::Load, void_pointer_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::Cast, slot.function_pointer_type_id);
        if (failed_) return false;
        // The this argument follows the function value in the CALL_INDIRECT
        // stack shape; it is reloaded from the receiver temporary.
        if (!emit_temp_load(this_slot, this_param)) return false;
    } else {
        if (!emit_receiver_this()) return false;
    }

    const std::string label = method.owner_class.empty()
                                  ? method.name
                                  : method.owner_class + "::" + method.name;
    if (expression->args.size() > method.params.size()) {
        return fail(expression->location,
                    "member function '" + label + "' expects at most " +
                        std::to_string(method.params.size()) +
                        " arguments, got " +
                        std::to_string(expression->args.size()));
    }
    for (std::size_t i = 0; i < method.params.size(); ++i) {
        const bool present =
            i < expression->args.size() && expression->args[i] != nullptr &&
            !(i < expression->arg_present.size() &&
              expression->arg_present[i] == 0);
        if (!emit_bound_argument(present ? expression->args[i] : nullptr,
                                 present, method.params[i], label, i)) {
            return false;
        }
    }

    std::uint64_t call_type_id = 0;
    const TypePtr& return_type = method.return_type;
    if (return_type && return_type->kind == TypeKind::Reference &&
        return_type->is_rvalue) {
        if (!return_type->element) {
            return fail(expression->location,
                        "member function '" + label +
                            "' returns an rvalue reference with no target type");
        }
        call_type_id = value_type_id(return_type->element);
    } else if (!return_type || return_type->kind == TypeKind::Void) {
        call_type_id = 0;
    } else if (virtual_call) {
        call_type_id = virtual_slots_[slot_id].return_type_id;
    } else {
        call_type_id = entries_[entry_index].return_type_id;
    }
    if (failed_) return false;
    if (virtual_call) {
        emit(rcif::Opcode::CallIndirect, call_type_id,
             {rcif::Operand::immediate(
                 static_cast<std::uint64_t>(method.params.size()) + 1)});
    } else {
        emit(rcif::Opcode::Call, call_type_id,
             {rcif::Operand::symbol_id(entries_[entry_index].symbol_id)});
    }
    return !failed_;
}

bool Lowerer::lower_class_local(const VariableDeclPtr& var) {
    if (!var->type || var->type->kind != TypeKind::Class) return false;
    if (class_local_unsafe_context_) {
        return fail(var->location,
                    "class local '" + var->name +
                        "' is declared in an unbraced conditional/loop body or "
                        "switch case; M1B requires class local declarations to "
                        "be direct statements of a block, function body or "
                        "for-init so the destructor scope is represented");
    }
    const ClassDecl* cls = direct_class_decl(var->type);
    if (!cls) {
        return fail(var->location,
                    "class local '" + var->name + "' has unknown class type " +
                        describe_type(var->type));
    }
    if (var->init && !var->copy_init) {
        return fail(var->location,
                    "class local '" + var->name +
                        "' has an initializer expression; M1A class locals only "
                        "support constructor initialization");
    }
    if (var->copy_init && !var->copy_source) {
        return fail(var->location,
                    "class local '" + var->name +
                        "' is a copy initialization with no source expression");
    }
    if (!var->constructor && var->has_ctor_init && !var->copy_init) {
        return fail(var->location,
                    "class local '" + var->name +
                        "' has constructor arguments but no selected constructor");
    }

    const std::uint64_t slot = local_count_;
    ++local_count_;
    // The object's storage is non-const: constructors and destructors always
    // receive a non-const C*, and a const object's constness is enforced by
    // the checker on method/field uses. The local binding itself keeps the
    // declared (possibly const) class type.
    TypePtr class_type = makeClassType(var->type->name);
    AddressRoot root;
    root.is_global = false;
    root.slot = slot;
    root.type = class_type;
    if (!emit_zero_aggregate(root, class_type, {}, var->location)) {
        return false;
    }

    if (var->copy_init) {
        // M1D-B2b class copy initialization. A checker-selected user copy
        // constructor is called through the ordinary hidden-constructor ABI;
        // otherwise the implicit memberwise copy copies only the declared
        // fields of the static class type. Neither path runs a default
        // constructor. The source may be a class lvalue or a class rvalue
        // (function return value), handled by the shared copy helper.
        const bool source_const = var->copy_source_const;
        if (!emit_class_copy_construct_into(slot, class_type,
                                            var->copy_source,
                                            var->constructor, source_const,
                                            var->copy_rvalue, var->location)) {
            return false;
        }
    } else if (var->constructor) {
        auto entry_found =
            member_entry_by_decl_.find(var->constructor.get());
        if (entry_found == member_entry_by_decl_.end()) {
            return fail(var->location,
                        "constructor of class '" + cls->name +
                            "' has no M1B lowering entry");
        }
        const FunctionEntry& entry = entries_[entry_found->second];
        const FunctionDecl& ctor = *var->constructor;
        const std::uint64_t class_type_id = value_type_id(class_type);
        if (failed_) return false;
        const std::uint64_t pointer_type_id =
            intern_pointer_type(class_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::AddrLocal, pointer_type_id,
             {rcif::Operand::immediate(slot)});
        if (var->ctor_args.size() > ctor.params.size()) {
            return fail(var->location,
                        "too many constructor arguments for class '" +
                            cls->name + "'");
        }
        const std::string label = cls->name + "::" + cls->short_name;
        for (std::size_t i = 0; i < ctor.params.size(); ++i) {
            const bool present =
                i < var->ctor_args.size() && var->ctor_args[i] != nullptr &&
                !(i < var->ctor_arg_present.size() &&
                  var->ctor_arg_present[i] == 0);
            if (!emit_bound_argument(present ? var->ctor_args[i] : nullptr,
                                     present, ctor.params[i], label, i)) {
                return false;
            }
        }
        emit(rcif::Opcode::Call, 0,
             {rcif::Operand::symbol_id(entry.symbol_id)});
        if (failed_) return false;
    } else if (!var->has_ctor_init) {
        // No user constructor was selected for this declaration. M1D-A
        // default construction still calls a user-declared zero-argument
        // base constructor when the implicit default-constructor chain reaches
        // one; a class with no constructors/bases emits no code (its fields
        // were zeroed above).
        const TypePtr object_pointer = makePointer(class_type);
        auto emit_receiver =
            [&](const TypePtr& target,
                const SourceLocation& location) -> bool {
            const std::uint64_t object_type_id = value_type_id(class_type);
            if (failed_) return false;
            const std::uint64_t object_pointer_id =
                intern_pointer_type(object_type_id);
            if (failed_) return false;
            emit(rcif::Opcode::AddrLocal, object_pointer_id,
                 {rcif::Operand::immediate(slot)});
            if (!same_value_type(object_pointer, target)) {
                if (!convert_to(object_pointer, target, location)) {
                    return false;
                }
            }
            return !failed_;
        };
        if (!emit_default_constructor_call(cls->name, emit_receiver,
                                           var->location)) {
            return false;
        }
    }

    // M1D-B1: every constructed local object ends with its most-derived class
    // id, including classes with no user constructor (the implicit default
    // path above emits no constructor call of its own).
    if (!emit_vptr_store_slot(cls->name, slot, var->location)) {
        return false;
    }

    LocalSlot local;
    // Storage is addressed as the non-const class; the checker has already
    // enforced const-object reads/writes. Keeping one slot type for all
    // accesses avoids conflicting addr-local pointee types in the verifier.
    local.type = class_type;
    local.slot = slot;
    declare_local(var->name, local);

    if (class_has_destructor_chain(cls->name)) {
        if (destruction_scopes_.empty()) {
            return fail(var->location,
                        "internal lowering error: no active scope for class "
                        "local '" + var->name + "'");
        }
        DestructionEntry entry;
        entry.slot = slot;
        entry.class_name = var->type->name;
        destruction_scopes_.back().push_back(std::move(entry));
    }
    return true;
}

// M1D-B2b: default-construct one element of a local class array whose storage
// root is `root` and whose compile-time element index is `element_index`. The
// per-element code mirrors lower_class_local: the checker-selected
// constructor (normally the zero-argument one) wins; otherwise the implicit
// base/default chain runs because the array storage was already zeroed.
bool Lowerer::emit_class_array_element_constructor(
    const VariableDeclPtr& var, const std::string& class_name,
    const AddressRoot& root, std::uint64_t element_index,
    const SourceLocation& location) {
    const ClassDecl* cls = class_decl_by_name(class_name);
    if (!cls) {
        return fail(location,
                    "class array element has unknown class type " + class_name);
    }
    AddressStep step;
    step.kind = AddressStep::Kind::Element;
    step.index = element_index;
    const std::vector<AddressStep> path{step};
    const TypePtr object_pointer = makePointer(makeClassType(class_name));
    auto emit_receiver =
        [&](const TypePtr& target,
            const SourceLocation& target_location) -> bool {
        if (!emit_path_address(root, path)) return false;
        if (!same_value_type(object_pointer, target)) {
            if (!convert_to(object_pointer, target, target_location)) {
                return false;
            }
        }
        return !failed_;
    };

    if (var->constructor) {
        auto entry_found = member_entry_by_decl_.find(var->constructor.get());
        if (entry_found == member_entry_by_decl_.end()) {
            return fail(location,
                        "constructor of class '" + cls->name +
                            "' has no M1D lowering entry");
        }
        const FunctionEntry& entry = entries_[entry_found->second];
        const FunctionDecl& ctor = *var->constructor;
        if (var->ctor_args.size() > ctor.params.size()) {
            return fail(location,
                        "too many constructor arguments for class '" +
                            cls->name + "'");
        }
        if (!emit_receiver(class_this_type(cls->name, false), location)) {
            return false;
        }
        const std::string label = cls->name + "::" + cls->short_name;
        for (std::size_t i = 0; i < ctor.params.size(); ++i) {
            const bool present =
                i < var->ctor_args.size() && var->ctor_args[i] != nullptr &&
                !(i < var->ctor_arg_present.size() &&
                  var->ctor_arg_present[i] == 0);
            if (!emit_bound_argument(present ? var->ctor_args[i] : nullptr,
                                     present, ctor.params[i], label, i)) {
                return false;
            }
        }
        emit(rcif::Opcode::Call, 0,
             {rcif::Operand::symbol_id(entry.symbol_id)});
        return !failed_;
    }
    if (var->has_ctor_init) {
        return fail(location,
                    "class array '" + var->name +
                        "' has constructor arguments but no selected "
                        "constructor");
    }
    return emit_default_constructor_call(cls->name, emit_receiver, location);
}

bool Lowerer::lower_class_array_local(const VariableDeclPtr& var) {
    if (!is_class_object_array_type(var->type)) return false;
    if (class_local_unsafe_context_) {
        return fail(var->location,
                    "class array local '" + var->name +
                        "' is declared in an unbraced conditional/loop body or "
                        "switch case; M1D-B2b requires class local declarations "
                        "to be direct statements of a block, function body or "
                        "for-init so the destructor scope is represented");
    }
    const ClassDecl* cls = direct_class_decl(var->type->element);
    if (!cls) {
        return fail(var->location,
                    "class array local '" + var->name +
                        "' has unknown class type " +
                        describe_type(var->type->element));
    }
    if (var->init && var->init->kind != ExprKind::InitList) {
        return fail(var->location,
                    "class array local '" + var->name +
                        "' must be initialized with an aggregate initializer "
                        "list or default-constructed without an initializer");
    }
    if (var->has_ctor_init) {
        return fail(var->location,
                    "class array local '" + var->name +
                        "' has constructor arguments; class arrays do not take "
                        "constructor arguments");
    }
    if (var->type->array_size <= 0) {
        return fail(var->location,
                    "class array local '" + var->name +
                        "' has no fixed positive element count");
    }

    const TypePtr storage_type =
        class_object_array_storage_type(var->type);
    const std::uint64_t slot = local_count_;
    ++local_count_;
    AddressRoot root;
    root.is_global = false;
    root.slot = slot;
    root.type = storage_type;
    if (!emit_zero_aggregate(root, storage_type, {}, var->location)) {
        return false;
    }
    const std::uint64_t count =
        static_cast<std::uint64_t>(var->type->array_size);
    if (var->init) {
        std::vector<bool> supplied(static_cast<std::size_t>(count), false);
        std::vector<std::size_t> arg_targets(var->init->args.size(), 0);
        for (std::size_t i = 0; i < var->init->args.size(); ++i) {
            const int64_t target = initializer_target_index(var->init, i);
            if (target < 0 || target >= var->type->array_size) {
                return fail(var->location,
                            "initializer target is out of range for class "
                            "array '" + var->name + "'");
            }
            arg_targets[i] = static_cast<std::size_t>(target);
            supplied[arg_targets[i]] = true;
        }
        const TypePtr element_pointer_type =
            makePointer(makeClassType(cls->name));
        // Supplied elements evaluate in source order.
        for (std::size_t i = 0; i < var->init->args.size(); ++i) {
            const ExprPtr& arg = var->init->args[i];
            const std::size_t target = arg_targets[i];
            AddressStep step;
            step.kind = AddressStep::Kind::Element;
            step.index = static_cast<std::uint64_t>(target);
            std::vector<AddressStep> element_path{step};
            if (!arg ||
                (arg->kind == ExprKind::NullLiteral &&
                 arg->null_value)) {
                if (!emit_class_array_element_constructor(
                        var, cls->name, root,
                        static_cast<std::uint64_t>(target),
                        var->location)) {
                    return false;
                }
                if (!emit_vptr_store_array_element(
                        cls->name, root,
                        static_cast<std::uint64_t>(target),
                        var->location)) {
                    return false;
                }
                continue;
            }
            const std::uint64_t target_slot = local_count_;
            ++local_count_;
            if (!emit_path_address(root, element_path)) return false;
            if (!emit_temp_store(target_slot, element_pointer_type)) {
                return false;
            }
            bool source_const = false;
            bool source_rvalue = false;
            classify_struct_source(arg, &source_const, &source_rvalue);
            if (!emit_class_construct_into_pointer(
                    target_slot, makeClassType(cls->name), arg,
                    arg->class_copy_ctor, source_const, source_rvalue,
                    arg->location)) {
                return false;
            }
            if (class_has_virtual_layout(cls->name)) {
                if (!emit_vptr_store_pointer(cls->name, target_slot,
                                                 element_pointer_type,
                                                 arg->location)) {
                    return false;
                }
            }
        }
        // Omitted elements default-construct in index order.
        for (std::uint64_t i = 0; i < count; ++i) {
            if (supplied[static_cast<std::size_t>(i)]) continue;
            if (!emit_class_array_element_constructor(var, cls->name, root, i,
                                                      var->location)) {
                return false;
            }
            if (!emit_vptr_store_array_element(cls->name, root, i,
                                                   var->location)) {
                return false;
            }
        }
    } else {
        for (std::uint64_t i = 0; i < count; ++i) {
            if (!emit_class_array_element_constructor(var, cls->name, root, i,
                                                      var->location)) {
                return false;
            }
            if (!emit_vptr_store_array_element(cls->name, root, i,
                                                   var->location)) {
                return false;
            }
        }
    }

    LocalSlot local;
    local.type = storage_type;
    local.slot = slot;
    declare_local(var->name, local);

    if (class_has_destructor_chain(cls->name)) {
        if (destruction_scopes_.empty()) {
            return fail(var->location,
                        "internal lowering error: no active scope for class "
                        "array local '" + var->name + "'");
        }
        DestructionEntry entry;
        entry.slot = slot;
        entry.class_name = var->type->element->name;
        entry.array_count = count;
        destruction_scopes_.back().push_back(std::move(entry));
    }
    return true;
}

bool Lowerer::class_has_destructor_chain(const std::string& class_name) const {
    // M1D-B2b: a class needs a destruction chain when any class in its base
    // chain declares a concrete destructor body, or when any class-typed field
    // (at any nesting depth) needs one. Reference fields do not own their
    // referent and are skipped.
    std::unordered_set<std::string> visited;
    std::function<bool(const std::string&)> needs =
        [&](const std::string& name) -> bool {
        if (name.empty() || !visited.insert(name).second) return false;
        std::string current = name;
        for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
            const ClassDecl* cls = class_decl_by_name(current);
            if (!cls) return false;
            // A declared non-pure destructor needs the chain even before its
            // out-of-line definition is attached: emitting the chain then
            // reports the missing definition instead of silently skipping it.
            if (cls->dtor && !cls->dtor->is_pure) {
                return true;
            }
            for (const Field& field : cls->fields) {
                if (!field.type) continue;
                const TypePtr element =
                    field.type->kind == TypeKind::Class
                        ? field.type
                        : (is_class_object_array_type(field.type)
                               ? field.type->element
                               : nullptr);
                if (element && element->kind == TypeKind::Class &&
                    needs(element->name)) {
                    return true;
                }
                if (field.type->kind != TypeKind::Class &&
                    !is_class_object_array_type(field.type) &&
                    type_contains_class_value(field.type) &&
                    type_needs_destruction(field.type)) {
                    return true;
                }
            }
            if (!cls->has_base) break;
            current = cls->base_name;
        }
        return false;
    };
    return needs(class_name);
}

bool Lowerer::emit_destructor_call(const DestructionEntry& entry,
                                   const SourceLocation& location) {
    if (entry.value_type) {
        const TypePtr storage_type =
            entry.value_type->kind == TypeKind::Struct
                ? makeStructType(entry.value_type->name)
                : entry.value_type;
        // The local/global slot keeps its declared (possibly const) record
        // type. Address it with that record's pointer type, then cast to the
        // non-const pointer the recursive destructor chain uses.
        const TypePtr declared_pointer_type =
            makePointer(entry.value_type);
        const std::uint64_t declared_pointer_type_id =
            value_type_id(declared_pointer_type);
        if (failed_) return false;
        auto emit_object_pointer =
            [&](const TypePtr& target,
                const SourceLocation& target_location) -> bool {
            (void)target_location;
            if (entry.is_global) {
                emit(rcif::Opcode::AddrGlobal, declared_pointer_type_id,
                     {rcif::Operand::symbol_id(entry.global_symbol_id)});
            } else {
                emit(rcif::Opcode::AddrLocal, declared_pointer_type_id,
                     {rcif::Operand::immediate(entry.slot)});
            }
            if (failed_) return false;
            if (!same_value_type(declared_pointer_type, target)) {
                const std::uint64_t target_id = value_type_id(target);
                if (failed_) return false;
                emit(rcif::Opcode::Cast, target_id);
                if (failed_) return false;
            }
            return !failed_;
        };
        return emit_value_destruction(storage_type, emit_object_pointer,
                                      location);
    }
    const ClassDecl* declared = class_decl_by_name(entry.class_name);
    if (!declared) {
        return fail(location,
                    "internal lowering error: class '" + entry.class_name +
                        "' has no destructor to call");
    }
    TypePtr class_type = makeClassType(entry.class_name);
    const std::uint64_t class_type_id = value_type_id(class_type);
    if (failed_) return false;
    const std::uint64_t pointer_type_id =
        intern_pointer_type(class_type_id);
    if (failed_) return false;
    // M1D-B2b: a class array registers one entry for the whole array. Its
    // elements are destroyed in reverse index order; each element runs the
    // same static most-derived-first destruction chain as a single object.
    const std::uint64_t count =
        entry.array_count == 0 ? 1 : entry.array_count;
    for (std::uint64_t ordinal = count; ordinal > 0; --ordinal) {
        const std::uint64_t element_index = ordinal - 1;
        // M1D-B2b destruction chain: the most-derived destructor body first,
        // its class-typed fields in reverse declaration order, then each base
        // destructor body and its class-typed fields (mirrors the interpreter).
        const std::uint64_t object_pointer_id = pointer_type_id;
        auto emit_object_pointer =
            [&](const TypePtr& target, const SourceLocation& target_location)
                -> bool {
            (void)target_location;
            if (entry.array_count == 0) {
                if (entry.is_global) {
                    emit(rcif::Opcode::AddrGlobal, object_pointer_id,
                         {rcif::Operand::symbol_id(entry.global_symbol_id)});
                } else if (entry.const_qualified) {
                    TypePtr const_class = makeClassType(entry.class_name);
                    const_class->is_const = true;
                    const TypePtr const_pointer =
                        makePointer(const_class);
                    const std::uint64_t const_pointer_id =
                        value_type_id(const_pointer);
                    if (failed_) return false;
                    emit(rcif::Opcode::AddrLocal, const_pointer_id,
                         {rcif::Operand::immediate(entry.slot)});
                    emit(rcif::Opcode::Cast, object_pointer_id);
                    if (failed_) return false;
                } else {
                    emit(rcif::Opcode::AddrLocal, object_pointer_id,
                         {rcif::Operand::immediate(entry.slot)});
                }
            } else {
                AddressRoot root;
                root.is_global = entry.is_global;
                if (entry.is_global) {
                    root.symbol_id = entry.global_symbol_id;
                } else {
                    root.slot = entry.slot;
                }
                root.type = makeArray(
                    makeClassType(entry.class_name),
                    static_cast<std::int64_t>(entry.array_count));
                AddressStep step;
                step.kind = AddressStep::Kind::Element;
                step.index = element_index;
                if (!emit_path_address(root, {step})) return false;
            }
            const TypePtr object_pointer =
                makePointer(makeClassType(entry.class_name));
            if (!same_value_type(object_pointer, target)) {
                const std::uint64_t target_id = value_type_id(target);
                if (failed_) return false;
                emit(rcif::Opcode::Cast, target_id);
                if (failed_) return false;
            }
            return !failed_;
        };
        if (!emit_class_destruction_chain(entry.class_name,
                                          emit_object_pointer, location)) {
            return false;
        }
    }
    return !failed_;
}

bool Lowerer::emit_scope_destructors(std::size_t target_depth,
                                     const SourceLocation& location) {
    if (target_depth > destruction_scopes_.size()) target_depth = destruction_scopes_.size();
    for (std::size_t depth = destruction_scopes_.size(); depth > target_depth;
         --depth) {
        const std::vector<DestructionEntry>& entries =
            destruction_scopes_[depth - 1];
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (!emit_destructor_call(*it, location)) return false;
        }
    }
    return true;
}

bool Lowerer::emit_constructor_member_initializers(const FunctionDecl& decl) {
    if (!decl.is_constructor) return true;
    const ClassDecl* cls = class_decl_by_name(decl.owner_class);
    if (!cls) {
        return fail(decl.location,
                    "constructor '" + decl.name +
                        "' has no class declaration in the lowering pass");
    }
    LocalSlot this_slot;
    if (!lookup_local("this", this_slot)) {
        return fail(decl.location,
                    "constructor '" + decl.name + "' has no this parameter");
    }
    // A constructor's vptr starts as the class whose body is executing (C++
    // current-class rule); a base constructor overwrites it with its own
    // vtable, so it is written again after the base chain below.
    if (!emit_vptr_store_this(cls->name, decl.location)) return false;
    const std::uint64_t this_type_id = value_type_id(this_slot.type);
    if (failed_) return false;

    // M1D-A constructor chain: a derived constructor runs the base
    // constructor (explicit : Base(args), or default-construction recursively
    // through the base chain) before its own field initializers and body.
    if (cls->has_base) {
        const MemberInit* base_init = nullptr;
        for (const MemberInit& init : decl.member_inits) {
            if (init.is_base) {
                base_init = &init;
                break;
            }
        }
        if (base_init && !base_init->constructor &&
            base_init->implicit_move) {
            // M1D-B2b: implicit memberwise move of the base subobject from a
            // non-const class rvalue initializer.
            if (base_init->args.empty() || !base_init->args[0]) {
                return fail(base_init->location,
                            "implicit base move of class '" +
                                cls->base_name + "' has no source expression");
            }
            const TypePtr base_storage_type = makeClassType(cls->base_name);
            const TypePtr base_pointer_type = makePointer(base_storage_type);
            const std::uint64_t target_pointer_slot = local_count_;
            ++local_count_;
            if (!emit_this_pointer(base_pointer_type, base_init->location)) {
                return false;
            }
            if (!emit_temp_store(target_pointer_slot, base_pointer_type)) {
                return false;
            }
            if (!emit_class_construct_into_pointer(target_pointer_slot,
                                                   base_storage_type,
                                                   base_init->args[0], nullptr,
                                                   false, true,
                                                   base_init->location)) {
                return false;
            }
        } else if (base_init && base_init->constructor) {
            auto entry_found =
                member_entry_by_decl_.find(base_init->constructor.get());
            if (entry_found == member_entry_by_decl_.end()) {
                return fail(base_init->location,
                            "base constructor of class '" + cls->base_name +
                                "' has no M1D lowering entry");
            }
            const FunctionEntry& base_entry = entries_[entry_found->second];
            const FunctionDecl& base_ctor = *base_init->constructor;
            if (!emit_this_pointer(class_this_type(cls->base_name, false),
                                   base_init->location)) {
                return false;
            }
            if (base_init->args.size() > base_ctor.params.size()) {
                return fail(base_init->location,
                            "too many constructor arguments for base class '" +
                                cls->base_name + "'");
            }
            const std::string base_label =
                base_ctor.owner_class.empty()
                    ? base_ctor.name
                    : base_ctor.owner_class + "::" + base_ctor.name;
            for (std::size_t i = 0; i < base_ctor.params.size(); ++i) {
                const bool present =
                    i < base_init->args.size() && base_init->args[i] != nullptr &&
                    !(i < base_init->arg_present.size() &&
                      base_init->arg_present[i] == 0);
                if (!emit_bound_argument(
                        present ? base_init->args[i] : nullptr, present,
                        base_ctor.params[i], base_label, i)) {
                    return false;
                }
            }
            emit(rcif::Opcode::Call, 0,
                 {rcif::Operand::symbol_id(base_entry.symbol_id)});
            if (failed_) return false;
        } else {
            if (base_init && !base_init->args.empty()) {
                return fail(base_init->location,
                            "base constructor arguments for class '" +
                                cls->base_name +
                                "' have no selected constructor to lower");
            }
            auto emit_receiver =
                [&](const TypePtr& target,
                    const SourceLocation& location) -> bool {
                return emit_this_pointer(target, location);
            };
            if (!emit_default_constructor_call(
                    cls->base_name, emit_receiver,
                    base_init ? base_init->location : decl.location)) {
                return false;
            }
        }
    }

    // The base constructor chain may have set its own id (and possibly run
    // virtual calls as the base); restore this class before field
    // initializers and the constructor body.
    if (!emit_vptr_store_this(cls->name, decl.location)) return false;

    const TypePtr owner_type = makeClassType(cls->name);
    const std::vector<Field>* all_fields = fields_for_type(owner_type);
    if (!all_fields) {
        return fail(decl.location,
                    "constructor '" + decl.name +
                        "' has no flattened class field layout");
    }
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        const Field& field = cls->fields[i];
        const MemberInit* selected = nullptr;
        for (const MemberInit& init : decl.member_inits) {
            if (!init.is_base && init.field == field.name) {
                selected = &init;
                break;
            }
        }
        const bool class_field =
            field.type && field.type->kind == TypeKind::Class;
        const bool class_array_field =
            field.type && is_class_object_array_type(field.type);
        if (!class_field && !class_array_field &&
            !(field.type && type_contains_class_value(field.type)) &&
            (!selected || !selected->value)) {
            continue;
        }
        // Absolute field index in the flattened D17 class layout. The checker's
        // field_index counts source fields only; synthetic layout padding
        // fields may precede them, so resolve the D17 index by name.
        std::uint64_t field_index = static_cast<std::uint64_t>(i);
        for (std::size_t k = 0; k < all_fields->size(); ++k) {
            if ((*all_fields)[k].name == field.name) {
                field_index = static_cast<std::uint64_t>(k);
                break;
            }
        }
        if (class_field || class_array_field) {
            // M1D-B2b: construct every class-typed field (and every element of
            // a class-array field) in declaration order, using the
            // constructor selected by the checker (or the field class's
            // default constructor when no initializer was written).
            auto emit_owner =
                [&](const TypePtr& target,
                    const SourceLocation& target_location) -> bool {
                return emit_this_pointer(target, target_location);
            };
            if (!emit_class_field_construct(cls->name, field, field_index,
                                            selected, emit_owner,
                                            decl.location)) {
                return false;
            }
            continue;
        }
        // M1D-B2b: a class field of struct type that stores class objects by
        // value is constructed in place (default, copy/move or aggregate
        // initializer) before the constructor body.
        if (field.type && type_contains_class_value(field.type)) {
            const TypePtr storage_type =
                field_storage_type(owner_type, field.type);
            const std::uint64_t storage_type_id = value_type_id(storage_type);
            if (failed_) return false;
            const std::uint64_t field_pointer_type_id =
                intern_pointer_type(storage_type_id);
            if (failed_) return false;
            const TypePtr field_pointer_type = makePointer(storage_type);
            const TypePtr normalized =
                field.type->kind == TypeKind::Struct
                    ? makeStructType(field.type->name)
                    : field.type;
            const TypePtr normalized_pointer = makePointer(normalized);
            const std::uint64_t normalized_pointer_id =
                value_type_id(normalized_pointer);
            if (failed_) return false;
            auto emit_field_pointer =
                [&](const TypePtr& target,
                    const SourceLocation& field_location) -> bool {
                if (!emit_this_pointer(class_this_type(cls->name, false),
                                       field_location)) {
                    return false;
                }
                emit(rcif::Opcode::AddrField, field_pointer_type_id,
                     {rcif::Operand::immediate(field_index)});
                if (failed_) return false;
                if (!same_value_type(field_pointer_type, target)) {
                    const std::uint64_t target_id = value_type_id(target);
                    if (failed_) return false;
                    emit(rcif::Opcode::Cast, target_id);
                    if (failed_) return false;
                }
                return !failed_;
            };
            if (selected && selected->value) {
                if (selected->value->kind == ExprKind::InitList) {
                    // Construct the aggregate in a zeroed temporary via the
                    // ordinary initializer-list path, then move its bytes into
                    // the field. The temporary is never destroyed, so class
                    // field ownership transfers to the containing object.
                    const std::uint64_t temp_slot = local_count_;
                    ++local_count_;
                    AddressRoot temp_root;
                    temp_root.is_global = false;
                    temp_root.slot = temp_slot;
                    temp_root.type = field.type;
                    if (!emit_zero_aggregate(temp_root, field.type, {},
                                             selected->value->location)) {
                        return false;
                    }
                    if (field.type->kind == TypeKind::Struct) {
                        if (!emit_struct_initializer_list(
                                temp_root, field.type, selected->value, {})) {
                            return false;
                        }
                    } else if (field.type->kind == TypeKind::Array) {
                        if (!emit_array_initializer_list(
                                temp_root, field.type, selected->value, {})) {
                            return false;
                        }
                    } else {
                        return fail(selected->value->location,
                                    "unsupported struct field initializer "
                                    "list type");
                    }
                    if (!emit_temp_load(temp_slot, field.type)) return false;
                    if (!emit_field_pointer(field_pointer_type,
                                            selected->value->location)) {
                        return false;
                    }
                    emit(rcif::Opcode::Store, 0);
                    if (failed_) return false;
                    continue;
                }
                if (selected->value->kind == ExprKind::NullLiteral &&
                    selected->value->null_value) {
                    if (!emit_default_construct_aggregate(
                            field.type, emit_field_pointer,
                            selected->value->location)) {
                        return false;
                    }
                    continue;
                }
                if (field.type->kind == TypeKind::Struct) {
                    const std::uint64_t target_slot = local_count_;
                    ++local_count_;
                    if (!emit_field_pointer(normalized_pointer,
                                            selected->value->location)) {
                        return false;
                    }
                    if (!emit_temp_store(target_slot, normalized_pointer)) {
                        return false;
                    }
                    bool source_const = false;
                    bool source_rvalue = false;
                    classify_struct_source(selected->value, &source_const,
                                           &source_rvalue);
                    if (!emit_struct_copy_construct_at_pointer(
                            target_slot, normalized, selected->value,
                            source_const, source_rvalue,
                            selected->value->location)) {
                        return false;
                    }
                    continue;
                }
                return fail(selected->value->location,
                            "array fields with class objects cannot be "
                            "initialized from a single expression in a "
                            "constructor member initializer list");
            }
            if (!emit_default_construct_aggregate(field.type,
                                                  emit_field_pointer,
                                                  decl.location)) {
                return false;
            }
            continue;
        }
        const TypePtr storage_type = field_storage_type(owner_type, field.type);
        if (field.type && field.type->kind == TypeKind::Array &&
            selected && selected->value &&
            selected->value->kind == ExprKind::InitList) {
            // M1E: a char array field initialized from a string literal. The
            // checker rewrote the literal into an ordinary positional
            // initializer list. Plain arrays have no whole-value ABI, so every
            // element is stored through the field's element address; omitted
            // elements (the terminating NUL and any padding) are written as
            // zero. Only character elements are handled by this path.
            if (!storage_type || storage_type->kind != TypeKind::Array ||
                !storage_type->element ||
                storage_type->element->kind != TypeKind::Char) {
                return fail(selected->value->location,
                            "array field '" + field.name +
                                "' in a constructor member initializer list "
                                "must have character elements");
            }
            const TypePtr element_type = storage_type->element;
            const int64_t count = storage_type->array_size;
            if (count < 0) {
                return fail(selected->value->location,
                            "array field '" + field.name +
                                "' has no fixed size");
            }
            const TypePtr field_pointer_type = makePointer(storage_type);
            const std::uint64_t field_pointer_slot = local_count_;
            ++local_count_;
            if (!emit_this_pointer(class_this_type(cls->name, false),
                                   selected->value->location)) {
                return false;
            }
            const std::uint64_t field_pointer_type_id =
                value_type_id(field_pointer_type);
            if (failed_) return false;
            emit(rcif::Opcode::AddrField, field_pointer_type_id,
                 {rcif::Operand::immediate(field_index)});
            if (!emit_temp_store(field_pointer_slot, field_pointer_type)) {
                return false;
            }
            // Map positional/designated initializer elements to field indices.
            std::vector<ExprPtr> supplied(
                static_cast<std::size_t>(count));
            for (std::size_t k = 0; k < selected->value->args.size(); ++k) {
                const int64_t target =
                    initializer_target_index(selected->value, k);
                if (target < 0 || target >= count) {
                    return fail(selected->value->args[k]
                                    ? selected->value->args[k]->location
                                    : selected->value->location,
                                "initializer target is out of range for array "
                                "field '" + field.name + "'");
                }
                supplied[static_cast<std::size_t>(target)] =
                    selected->value->args[k];
            }
            const TypePtr index_type = makeScalar(TypeKind::Int);
            const std::uint64_t index_type_id = intern_scalar_type(index_type);
            if (failed_) return false;
            const std::uint64_t element_type_id = value_type_id(element_type);
            if (failed_) return false;
            const std::uint64_t element_pointer_id =
                intern_pointer_type(element_type_id);
            if (failed_) return false;
            for (int64_t i = 0; i < count; ++i) {
                const ExprPtr& item = supplied[static_cast<std::size_t>(i)];
                if (item && item->kind == ExprKind::InitList) {
                    return fail(item->location,
                                "nested initializer lists are not supported for "
                                "array field '" + field.name + "'");
                }
                if (item) {
                    if (!lower_value_as(item, element_type,
                                        item->location)) {
                        return false;
                    }
                } else if (!emit_zero_constant(element_type,
                                               selected->value->location)) {
                    return false;
                }
                if (!emit_temp_load(field_pointer_slot, field_pointer_type)) {
                    return false;
                }
                const std::uint64_t index_constant = intern_i64_constant(
                    index_type, static_cast<std::int64_t>(i));
                if (failed_) return false;
                emit(rcif::Opcode::Const, index_type_id,
                     {rcif::Operand::const_id(index_constant)});
                emit(rcif::Opcode::AddrElem, element_pointer_id);
                emit(rcif::Opcode::Store, 0);
                if (failed_) return false;
            }
            continue;
        }
        if (field.type && field.type->kind == TypeKind::Reference) {
            // Class reference field: store the address of the referred object.
            if (!emit_reference_address(selected->value, field.type->element,
                                        selected->value->location)) {
                return false;
            }
        } else if (!lower_value_as(selected->value, field.type,
                                   selected->value->location)) {
            return false;
        }
        emit(rcif::Opcode::Local, this_type_id,
             {rcif::Operand::immediate(this_slot.slot)});
        const std::uint64_t field_type_id = value_type_id(storage_type);
        if (failed_) return false;
        const std::uint64_t field_pointer_id =
            intern_pointer_type(field_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::AddrField, field_pointer_id,
             {rcif::Operand::immediate(field_index)});
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
    }
    return true;
}

bool Lowerer::collect_class_members() {
    for (const TopDecl& top : program_.declarations) {
        if (top.kind != TopKind::Class || !top.class_decl) continue;
        const ClassDeclPtr& cls = top.class_decl;
        auto add_member = [&](const FunctionDeclPtr& member,
                              bool force_nonconst_this) -> bool {
            // A pure virtual member has no body and no hidden implementation entry;
            // its vtable slot is filled by the generated pure-virtual trap thunk.
            if (member && member->is_pure) return true;
            // M1D-B2b: a deleted special member has no body and no lowering
            // entry; selecting it is rejected by the checker before lowering.
            if (member && member->is_deleted) return true;
            // RC-DEC-01: a non-pure declaration without a body stays
            // undefined, exactly like a free-function declaration: no hidden
            // implementation entry is emitted and a use fails while lowering
            // (never a fabricated body).
            if (!member) return true;
            if (!member->has_body) return true;
            auto hidden = std::make_shared<FunctionDecl>(*member);
            hidden->name = "$class$" + cls->name + "$" + member->name + "$" +
                           std::to_string(entries_.size());
            Param this_param;
            this_param.name = "this";
            const bool this_const =
                !force_nonconst_this &&
                !member->is_constructor && !member->is_destructor &&
                member->is_const_method;
            this_param.type = class_this_type(cls->name, this_const);
            this_param.location = member->location;
            hidden->params.insert(hidden->params.begin(), this_param);
            if (!validate_signature(*hidden)) return false;
            const std::string key = function_key(*hidden);
            if (entry_index_by_key_.find(key) != entry_index_by_key_.end()) {
                return fail(member->location,
                            "duplicate hidden class-member lowering entry for '" +
                                cls->name + "::" + member->name + "'");
            }
            FunctionEntry entry;
            entry.decl = hidden;
            entry.key = key;
            entry.func_id = static_cast<std::uint64_t>(entries_.size()) + 1;
            entry.symbol_id = entry.func_id;
            entry_index_by_key_[key] = entries_.size();
            member_entry_by_decl_[member.get()] = entries_.size();
            entries_.push_back(std::move(entry));
            return true;
        };
        for (const FunctionDeclPtr& method : cls->methods) {
            if (!add_member(method, false)) return false;
        }
        for (const FunctionDeclPtr& ctor : cls->ctors) {
            if (!add_member(ctor, true)) return false;
        }
        if (cls->dtor) {
            if (!add_member(cls->dtor, true)) return false;
        }
    }
    return true;
}

const FunctionDecl* Lowerer::final_overrider(
    const std::string& class_name, const FunctionDecl& method) const {
    std::string current = class_name;
    for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
        const ClassDecl* cls = class_decl_by_name(current);
        if (!cls) break;
        for (const FunctionDeclPtr& candidate : cls->methods) {
            if (!candidate) continue;
            if (candidate->is_deleted) continue;
            if (candidate->name != method.name) continue;
            if (candidate->signature_key != method.signature_key) continue;
            return candidate.get();
        }
        if (!cls->has_base) break;
        current = cls->base_name;
    }
    return nullptr;
}

bool Lowerer::emit_array_decay(const ExprPtr& expression, const TypePtr& target,
                               const SourceLocation& location) {
    if (!expression || !expression->type ||
        expression->type->kind != TypeKind::Array ||
        !expression->type->element) {
        return fail(location,
                    "array decay requires an array expression in the M0 RCIF "
                    "lowering pass");
    }
    const TypePtr array_type = expression->type;
    if (!is_supported_array_type(array_type)) {
        return fail(location,
                    "array decay of " + describe_type(array_type) +
                        " is not supported by the M0 RCIF lowering subset");
    }
    // Take the address of the array object. An lvalue (variable, member,
    // dereference, reference-returning call, ...) has real storage; any other
    // array value is materialized once in a hidden local so the decayed
    // pointer names that temporary's first element.
    if (is_lvalue_expression(expression)) {
        if (!emit_lvalue_address(expression)) return false;
    } else {
        const std::uint64_t temp_slot = local_count_;
        ++local_count_;
        if (!lower_value_as(expression, array_type,
                            expression->location)) {
            return false;
        }
        AddressRoot temp_root;
        temp_root.is_global = false;
        temp_root.slot = temp_slot;
        temp_root.type = array_type;
        if (!emit_root_address(temp_root)) return false;
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
        if (!emit_root_address(temp_root)) return false;
        if (failed_) return false;
    }

    // Address of element 0. Class arrays store the non-const class record
    // (exactly like the indexing path); the visible const element type is
    // restored with a no-op pointer CAST below.
    TypePtr address_element_type = array_type->element;
    if (is_class_object_array_type(array_type)) {
        address_element_type = makeClassType(array_type->element->name);
    }
    const std::uint64_t element_type_id =
        value_type_id(address_element_type);
    if (failed_) return false;
    const std::uint64_t pointer_type_id =
        intern_pointer_type(element_type_id);
    if (failed_) return false;
    const TypePtr index_type = makeScalar(TypeKind::Int);
    const std::uint64_t index_type_id = intern_scalar_type(index_type);
    const std::uint64_t index_constant =
        intern_i64_constant(index_type, 0);
    if (failed_) return false;
    emit(rcif::Opcode::Const, index_type_id,
         {rcif::Operand::const_id(index_constant)});
    emit(rcif::Opcode::AddrElem, pointer_type_id);
    if (failed_) return false;

    TypePtr produced = makePointer(array_type->element);
    if (is_class_object_array_type(array_type) &&
        array_type->element->is_const) {
        const std::uint64_t visible_element_id =
            value_type_id(array_type->element);
        if (failed_) return false;
        const std::uint64_t visible_pointer_id =
            intern_pointer_type(visible_element_id);
        if (failed_) return false;
        emit(rcif::Opcode::Cast, visible_pointer_id);
        if (failed_) return false;
    }
    if (array_type->is_const && produced->element &&
        !produced->element->is_const) {
        TypePtr element = std::make_shared<Type>(*produced->element);
        element->is_const = true;
        produced = makePointer(element);
    }
    return convert_to(produced, target, location);
}

bool Lowerer::lower_value_as(const ExprPtr& expression, const TypePtr& target,
                             const SourceLocation& location) {
    if (!expression) {
        return fail(location,
                    "missing expression in the M0 RCIF lowering pass");
    }
    if (expression->kind == ExprKind::NullLiteral && expression->null_value) {
        if (!target) {
            return fail(expression->location,
                        "null has no target type in the M0 RCIF lowering pass");
        }
        const TypeClass target_class = classify_type(target);
        if (target_class == TypeClass::Scalar ||
            target_class == TypeClass::Enum ||
            target_class == TypeClass::NominalScalar) {
            // null is the ordinary scalar zero value of the checker-resolved
            // target type; it is never a pointer (use nullptr for pointers).
            return emit_zero_constant(target, expression->location);
        }
        if (is_aggregate_value_type(target)) {
            // null is also the aggregate zero value for struct/nominal-array
            // aggregate values.
            return emit_null_aggregate_value(target, expression->location);
        }
        return fail(expression->location,
                    "null is the ordinary zero value and cannot be lowered as a "
                    "value of type " + describe_type(target) +
                    " (null is not a pointer; use nullptr for pointers)");
    }
    if (is_nullptr_literal(expression)) {
        if (!target || target->kind != TypeKind::Pointer ||
            classify_pointer_type(target) != TypeClass::Pointer) {
            return fail(expression->location,
                        "nullptr is only supported as a value of a representable "
                        "pointer type in the M0 RCIF lowering pass");
        }
        return emit_null_pointer_constant(target, expression->location);
    }
    // RC-TYP-02: a plain array used where a pointer value is required decays
    // to the address of its first element. `sizeof`, `&` and reference
    // binding never reach this path (they do not ask for a pointer value).
    if (expression->type && expression->type->kind == TypeKind::Array &&
        target && target->kind == TypeKind::Pointer) {
        return emit_array_decay(expression, target, expression->location);
    }
    // RC-CLS-05 value slicing: a derived struct value converts to its base by
    // constructing the base subobject (base-first field prefix) at an address.
    // A base that stores class objects by value reaches this only through the
    // dedicated address-copy paths; the generic carrier covers the plain
    // aggregate forms (no class lifetime to register on the carrier).
    if (expression->type && expression->type->kind == TypeKind::Struct &&
        target && target->kind == TypeKind::Struct &&
        expression->type->name != target->name &&
        struct_derives_from(expression->type->name, target->name) &&
        !type_contains_class_value(target)) {
        const TypePtr target_storage = makeStructType(target->name);
        const std::uint64_t slot = local_count_;
        ++local_count_;
        bool source_const = false;
        bool source_rvalue = false;
        classify_struct_source(expression, &source_const, &source_rvalue);
        if (!emit_struct_copy_construct_into_slot(
                slot, target_storage, expression, source_const, source_rvalue,
                expression->location)) {
            return false;
        }
        if (!emit_temp_load(slot, target_storage)) return false;
        return convert_to(target_storage, target, expression->location);
    }
    if (!lower_expression(expression)) return false;
    return convert_to(expression->type, target, expression->location);
}

bool Lowerer::lower_expression(const ExprPtr& expression) {
    if (!expression) {
        return fail(SourceLocation{}, "missing expression in the M0 RCIF lowering pass");
    }

    switch (expression->kind) {
    case ExprKind::IntLiteral: {
        if (!is_supported_scalar_type(expression->type)) {
            return fail(expression->location,
                        "integer literal has unsupported type " +
                            describe_type(expression->type));
        }
        if (expression->type->kind == TypeKind::Float ||
            expression->type->kind == TypeKind::Double) {
            return fail(expression->location,
                        "integer literal unexpectedly resolved to a floating type");
        }
        std::uint64_t constant_id = 0;
        if (is_unsigned_capable(expression->type->kind) &&
            expression->type->is_unsigned) {
            constant_id = intern_u64_constant(
                expression->type, static_cast<std::uint64_t>(expression->int_value));
        } else {
            constant_id = intern_i64_constant(expression->type, expression->int_value);
        }
        if (failed_) return false;
        emit(rcif::Opcode::Const, intern_scalar_type(expression->type),
             {rcif::Operand::const_id(constant_id)});
        return true;
    }
    case ExprKind::FloatLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            (expression->type->kind != TypeKind::Float &&
             expression->type->kind != TypeKind::Double)) {
            return fail(expression->location,
                        "floating literal has unsupported type " +
                            describe_type(expression->type));
        }
        const std::uint64_t constant_id =
            intern_f64_constant(expression->type, expression->float_value);
        if (failed_) return false;
        emit(rcif::Opcode::Const, intern_scalar_type(expression->type),
             {rcif::Operand::const_id(constant_id)});
        return true;
    }
    case ExprKind::BoolLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind != TypeKind::Bool) {
            return fail(expression->location, "boolean literal has an unsupported type");
        }
        const std::uint64_t constant_id =
            intern_i64_constant(expression->type, expression->bool_value ? 1 : 0);
        if (failed_) return false;
        emit(rcif::Opcode::Const, intern_scalar_type(expression->type),
             {rcif::Operand::const_id(constant_id)});
        return true;
    }
    case ExprKind::CharLiteral: {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind != TypeKind::Char) {
            return fail(expression->location, "character literal has an unsupported type");
        }
        const std::uint64_t constant_id =
            intern_i64_constant(expression->type, expression->int_value);
        if (failed_) return false;
        emit(rcif::Opcode::Const, intern_scalar_type(expression->type),
             {rcif::Operand::const_id(constant_id)});
        return true;
    }
    case ExprKind::StringLiteral:
        // M1E: a string literal's array object has no whole-array value ABI.
        // Value contexts are pointers (decay via emit_array_decay), indexing
        // and address-of use emit_lvalue_address, and sizeof never lowers the
        // operand. Reaching here would mean an unsupported whole-array value.
        return fail(expression->location,
                    "string literal of type " +
                        describe_type(expression->type) +
                        " has no whole-array value in the RCIF lowering pass; "
                        "use indexing, decay to const char* or sizeof");
    case ExprKind::NullLiteral:
        if (expression->null_value) {
            const TypeClass null_class = classify_type(expression->type);
            if (null_class == TypeClass::Scalar ||
                null_class == TypeClass::Enum ||
                null_class == TypeClass::NominalScalar) {
                // The checker resolved this null to a scalar/enum/nominal-scalar
                // target type (for example in a bool condition or logical
                // operand). Emit the zero constant of that type; null is never
                // a pointer value.
                return emit_zero_constant(expression->type,
                                          expression->location);
            }
            return fail(expression->location,
                        "null is the ordinary zero value; it has no resolved "
                        "scalar/enum/nominal target type here and is not a "
                        "pointer value (use nullptr for pointers)");
        }
        return fail(expression->location,
                    "nullptr is only supported in pointer value contexts in the M0 "
                    "RCIF lowering pass");
    case ExprKind::This:
        return lower_this_expression(expression);
    case ExprKind::Name: {
        LocalSlot slot;
        if (lookup_local(expression->name, slot)) {
            if (slot.reference) {
                // Reading a reference name yields the target value: the slot
                // holds the target address (Pointer(target)), so LOAD from it.
                // A reference to a nominal array with a value ABI loads the
                // aggregate; a plain array still has no whole-array value.
                if (slot.type &&
                    classify_type(slot.type) == TypeClass::Array) {
                    return fail(expression->location,
                                "local reference '" + expression->name +
                                    "' refers to an array; reading the whole array "
                                    "as a value is not supported by the M0 RCIF "
                                    "lowering subset (use indexing or address-of)");
                }
                if (!is_value_type(slot.type)) {
                    return fail(expression->location,
                                "local reference '" + expression->name +
                                    "' has unsupported target type " +
                                    describe_type(slot.type));
                }
                const std::uint64_t target_type_id =
                    value_type_id(slot.type);
                if (failed_) return false;
                const std::uint64_t pointer_type_id =
                    intern_pointer_type(target_type_id);
                if (failed_) return false;
                emit(rcif::Opcode::Local, pointer_type_id,
                     {rcif::Operand::immediate(slot.slot)});
                emit(rcif::Opcode::Load, target_type_id);
                return !failed_;
            }
            if (is_scalar_value_type(slot.type)) {
                const std::uint64_t type_id = value_type_id(slot.type);
                if (failed_) return false;
                emit(rcif::Opcode::Local, type_id,
                     {rcif::Operand::immediate(slot.slot)});
                return true;
            }
            if (is_aggregate_value_type(slot.type)) {
                AddressRoot root;
                root.is_global = false;
                root.slot = slot.slot;
                root.type = slot.type;
                if (!emit_root_address(root)) return false;
                const std::uint64_t type_id = value_type_id(slot.type);
                if (failed_) return false;
                emit(rcif::Opcode::Load, type_id);
                return !failed_;
            }
            return fail(expression->location,
                        "local variable '" + expression->name + "' has unsupported type " +
                            describe_type(slot.type));
        }
        if (expression->function_ref) {
            // A function name used as a value: LoadFunc pushes the 8-byte
            // function/code address with the Function record as type_ref.
            return emit_function_value(expression, expression->type);
        }
        if (const GlobalEntry* global =
                find_global(expression->resolved_name)) {
            if (global->reference) {
                // M1D-A: reading a class reference global loads the stored
                // target address and then the referred object's value (the
                // same shape as a local reference read). The checker never
                // permits a class object value to be copied/returned/passed by
                // value; member/method/address uses take the lvalue-address
                // path above instead.
                const TypePtr& target = global->reference_target;
                if (!target) {
                    return fail(expression->location,
                                "class reference global '" + global->name +
                                    "' has no reference target type");
                }
                const std::uint64_t pointer_type_id = value_type_id(global->type);
                if (failed_) return false;
                emit(rcif::Opcode::Global, pointer_type_id,
                     {rcif::Operand::symbol_id(global->symbol_id)});
                if (!is_scalar_value_type(target) &&
                    !is_aggregate_value_type(target)) {
                    return fail(expression->location,
                                "class reference global '" + global->name +
                                    "' has unsupported target type " +
                                    describe_type(target));
                }
                const std::uint64_t target_type_id = value_type_id(target);
                if (failed_) return false;
                emit(rcif::Opcode::Load, target_type_id);
                return !failed_;
            }
            if (is_scalar_value_type(global->type)) {
                const std::uint64_t type_id = value_type_id(global->type);
                if (failed_) return false;
                emit(rcif::Opcode::Global, type_id,
                     {rcif::Operand::symbol_id(global->symbol_id)});
                return true;
            }
            if (is_aggregate_value_type(global->type)) {
                AddressRoot root;
                root.is_global = true;
                root.symbol_id = global->symbol_id;
                root.type = global->type;
                if (!emit_root_address(root)) return false;
                const std::uint64_t type_id = value_type_id(global->type);
                if (failed_) return false;
                emit(rcif::Opcode::Load, type_id);
                return !failed_;
            }
            return fail(expression->location,
                        "global variable '" + expression->name +
                            "' has unsupported type " +
                            describe_type(global->type));
        }
        const std::string& enum_key = expression->resolved_name.empty()
                                          ? expression->name
                                          : expression->resolved_name;
        auto enum_found = enum_constant_values_.find(enum_key);
        if (enum_found != enum_constant_values_.end()) {
            if (classify_type(expression->type) != TypeClass::Enum) {
                return fail(expression->location,
                            "enum constant '" + enum_key +
                                "' has unsupported enum type " +
                                describe_type(expression->type));
            }
            const std::uint64_t bits = normalize_integer_bits(
                static_cast<std::uint64_t>(enum_found->second),
                makeScalar(TypeKind::Int));
            const std::uint64_t constant_id = intern_i64_constant(
                expression->type, static_cast<std::int64_t>(bits));
            if (failed_) return false;
            emit(rcif::Opcode::Const, value_type_id(expression->type),
                 {rcif::Operand::const_id(constant_id)});
            return !failed_;
        }
        if (!expression->resolved_name.empty()) {
            return fail(expression->location,
                        "name '" + expression->name +
                            "' resolves outside the supported local and global "
                            "variable set");
        }
        return fail(expression->location,
                    "name '" + expression->name +
                        "' is not a local or global variable in the M0 RCIF "
                        "lowering pass");
    }
    case ExprKind::Unary:
        return lower_unary(expression);
    case ExprKind::Binary:
        return lower_binary(expression);
    case ExprKind::Assign:
        return lower_assignment(expression);
    case ExprKind::Call:
        // RC-EXP-06 phase 2b: a synthesized converting-constructor temporary
        // is constructed directly into a hidden local; the aggregate value is
        // left on the stack and its destructor is registered in this scope.
        if (expression->ctor_call) {
            return lower_ctor_call(expression);
        }
        if (!lower_call(expression)) return false;
        if (is_reference_returning_call(expression)) {
            // The CALL pushed the target address. As a value, load the target.
            // Lvalue contexts (assignment target, &, indexing, member access,
            // reference arguments, reference returns) use the address directly
            // through emit_lvalue_address and never take this branch.
            const TypePtr& target = expression->type;
            if (!target) {
                return fail(expression->location,
                            "reference-returning call has no resolved target "
                            "type in the M0 RCIF lowering pass");
            }
            if (classify_type(target) == TypeClass::Array) {
                return fail(expression->location,
                            "reference-returning call returns a reference to an "
                            "array; reading the whole array as a value is not "
                            "supported by the M0 RCIF lowering subset (use "
                            "indexing or address-of)");
            }
            if (!is_value_type(target)) {
                return fail(expression->location,
                            "reference-returning call target type " +
                                describe_type(target) +
                                " is not a supported value type in the M0 RCIF "
                                "lowering pass");
            }
            const std::uint64_t type_id = value_type_id(target);
            if (failed_) return false;
            emit(rcif::Opcode::Load, type_id);
            return !failed_;
        }
        if (expression->type && expression->type->kind == TypeKind::Class) {
            // M1D-B2b: a by-value class call result is materialized into a
            // caller temporary whose destructor is registered in the current
            // scope. The aggregate value remains on the stack for the caller's
            // copy/assignment/argument use; the temporary itself is never
            // returned as an address.
            return materialize_class_call_result(expression);
        }
        if (expression->type && expression->type->kind == TypeKind::Struct &&
            type_contains_class_value(expression->type)) {
            // M1D-B2b: a struct call result that stores class objects by value
            // is materialized into a caller temporary so its class destructors
            // run at the end of the enclosing scope. The value remains on the
            // stack for the caller's copy/initialization use.
            return materialize_struct_call_result(expression);
        }
        return true;
    case ExprKind::Ternary:
        return lower_ternary(expression);
    case ExprKind::Index: {
        if (!expression->lhs || !expression->lhs->type) {
            return fail(expression->location,
                        "element access has no base expression type");
        }
        const TypePtr& base_type = expression->lhs->type;
        if (base_type->kind != TypeKind::Array &&
            base_type->kind != TypeKind::Pointer) {
            return fail(expression->location,
                        "indexing requires a fixed array value or a pointer in "
                        "this pass");
        }
        if (base_type->kind == TypeKind::Pointer && base_type->element &&
            base_type->element->kind == TypeKind::Function) {
            return fail(expression->location,
                        "function pointers do not support indexing in the M0 "
                        "RCIF lowering subset");
        }
        if (base_type->kind == TypeKind::Pointer) {
            if (classify_pointer_type(base_type) != TypeClass::Pointer) {
                return fail(expression->location,
                            "pointer indexing on " + describe_type(base_type) +
                                " is not supported by the M0 RCIF lowering "
                                "subset");
            }
            if (!base_type->element ||
                base_type->element->kind == TypeKind::Void) {
                return fail(expression->location,
                            "pointer indexing on a void pointer is not supported "
                            "by the M0 RCIF lowering subset");
            }
        }
        const TypeClass element_class = classify_type(expression->type);
        if (element_class != TypeClass::Scalar &&
            element_class != TypeClass::Enum &&
            element_class != TypeClass::NominalScalar &&
            element_class != TypeClass::Pointer &&
            element_class != TypeClass::Function &&
            element_class != TypeClass::NominalPointer &&
            element_class != TypeClass::Struct &&
            element_class != TypeClass::NominalStruct &&
            element_class != TypeClass::NominalArray) {
            return fail(expression->location,
                        "array/pointer element read has unsupported type " +
                            describe_type(expression->type));
        }
        if (!emit_lvalue_address(expression)) return false;
        const std::uint64_t type_id = value_type_id(expression->type);
        if (failed_) return false;
        emit(rcif::Opcode::Load, type_id);
        return !failed_;
    }
    case ExprKind::Member: {
        if (!emit_lvalue_address(expression)) return false;
        const TypeClass member_class = classify_type(expression->type);
        if (member_class != TypeClass::Scalar &&
            member_class != TypeClass::Enum &&
            member_class != TypeClass::NominalScalar &&
            member_class != TypeClass::Pointer &&
            member_class != TypeClass::Function &&
            member_class != TypeClass::NominalPointer &&
            member_class != TypeClass::Struct &&
            member_class != TypeClass::NominalStruct &&
            member_class != TypeClass::NominalArray) {
            return fail(expression->location,
                        "member access has unsupported type " +
                            describe_type(expression->type));
        }
        const std::uint64_t type_id = value_type_id(expression->type);
        if (failed_) return false;
        emit(rcif::Opcode::Load, type_id);
        return !failed_;
    }
    case ExprKind::Cast: {
        const TypePtr& target_type = expression->type;
        const TypePtr& operand_type =
            expression->lhs ? expression->lhs->type : nullptr;
        const TypeClass target_class = classify_type(target_type);
        const TypeClass operand_class = classify_type(operand_type);
        if (target_class == TypeClass::Function ||
            operand_class == TypeClass::Function) {
            // A function value cast is only valid between the same function
            // type (the checker's same_type for Function is signature
            // equality). It is an 8-byte no-op CAST that records the target
            // Function record.
            if (target_class != TypeClass::Function ||
                operand_class != TypeClass::Function ||
                !same_signature_type(target_type, operand_type)) {
                return fail(expression->location,
                            "explicit cast from " + describe_type(operand_type) +
                                " to " + describe_type(target_type) +
                                " is not supported by the M0 RCIF lowering subset "
                                "(function values can only be cast to the same "
                                "function type)");
            }
            if (!lower_expression(expression->lhs)) return false;
            const std::uint64_t target_type_id = value_type_id(target_type);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, target_type_id);
            return !failed_;
        }
        if (target_type && target_type->kind == TypeKind::Pointer) {
            if (classify_pointer_type(target_type) != TypeClass::Pointer) {
                return fail(expression->location,
                            "explicit cast to pointer type " +
                                describe_type(target_type) +
                                " is not supported by the M0 RCIF lowering "
                                "subset");
            }
            if (is_nullptr_literal(expression->lhs)) {
                // nullptr casts directly to a null pointer constant of the
                // target pointer type; there is no source representation to
                // convert, so no CAST is needed.
                return emit_null_pointer_constant(target_type,
                                                  expression->location);
            }
            if (operand_type && operand_type->kind == TypeKind::Array) {
                // RC-TYP-02: an explicit cast of a plain array first decays it
                // to the element pointer, then applies the explicit pointer
                // CAST (the target itself is restricted by the checker to an
                // object pointer, never a pointer-to-array/function target).
                const TypePtr decayed =
                    decayed_array_pointer_type(operand_type);
                if (failed_) return false;
                if (!emit_array_decay(expression->lhs, decayed,
                                      expression->lhs->location)) {
                    return false;
                }
                const std::uint64_t target_type_id = value_type_id(target_type);
                if (failed_) return false;
                emit(rcif::Opcode::Cast, target_type_id);
                return !failed_;
            }
            if (operand_type && operand_type->kind == TypeKind::Pointer &&
                classify_pointer_type(operand_type) == TypeClass::Pointer) {
                // Pointer-to-pointer casts are no-op 8-byte value conversions.
                // Emit the CAST so the result carries the target pointer type
                // record.
                if (!lower_expression(expression->lhs)) return false;
                const std::uint64_t target_type_id = value_type_id(target_type);
                if (failed_) return false;
                emit(rcif::Opcode::Cast, target_type_id);
                return !failed_;
            }
            if (operand_class == TypeClass::NominalPointer) {
                // A nominal over pointer-to-function can be explicitly cast to
                // exactly that pointer type (and not to void* or another
                // signature).
                const TypePtr underlying = nominal_underlying_type(operand_type);
                if (!underlying || !same_value_type(underlying, target_type)) {
                    return fail(expression->location,
                                "explicit cast from " + describe_type(operand_type) +
                                    " to pointer type " +
                                    describe_type(target_type) +
                                    " is not supported by the M0 RCIF lowering "
                                    "subset");
                }
                if (!lower_expression(expression->lhs)) return false;
                const std::uint64_t target_type_id = value_type_id(target_type);
                if (failed_) return false;
                emit(rcif::Opcode::Cast, target_type_id);
                return !failed_;
            }
            return fail(expression->location,
                        "explicit cast from " + describe_type(operand_type) +
                            " to pointer type " + describe_type(target_type) +
                            " is not supported by the M0 RCIF lowering subset");
        }
        if (target_class == TypeClass::NominalPointer) {
            bool allowed = false;
            if (operand_type && operand_type->kind == TypeKind::Pointer &&
                classify_pointer_type(operand_type) == TypeClass::Pointer) {
                // The pointer must be exactly the nominal's underlying
                // pointer-to-function type.
                const TypePtr underlying = nominal_underlying_type(target_type);
                allowed = underlying && same_value_type(underlying, operand_type);
            } else if (operand_class == TypeClass::NominalPointer) {
                // Only the same nominal (same underlying, same name) converts.
                allowed = same_value_type(operand_type, target_type);
            }
            if (!allowed) {
                return fail(expression->location,
                            "explicit cast from " + describe_type(operand_type) +
                                " to " + describe_type(target_type) +
                                " is not supported by the M0 RCIF lowering "
                                "subset");
            }
            if (!lower_expression(expression->lhs)) return false;
            const std::uint64_t target_type_id = value_type_id(target_type);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, target_type_id);
            return !failed_;
        }
        if ((operand_type && operand_type->kind == TypeKind::Pointer) ||
            operand_class == TypeClass::NominalPointer) {
            return fail(expression->location,
                        "explicit cast from " + describe_type(operand_type) + " to " +
                            describe_type(target_type) +
                            " is not supported by the M0 RCIF lowering subset");
        }
        if (!is_scalar_value_type(operand_type) ||
            !is_scalar_value_type(target_type)) {
            // Nominal-array <-> base-array casts are same-size aggregate value
            // conversions (the checker permits only the direct base/chain
            // relation). A nominal-array value is loaded normally; a plain
            // base-array operand must be addressable (or already be an array
            // value produced by another cast) because plain arrays have no
            // whole-value expression ABI.
            const bool operand_array = is_array_value_type(operand_type);
            const bool target_array = is_array_value_type(target_type);
            if (operand_array && target_array) {
                bool allowed = false;
                if (operand_type->kind == TypeKind::Array &&
                    target_type->kind == TypeKind::Array) {
                    // The checker permits a same-type array cast (an identity
                    // conversion). The value is still not a copyable array ABI;
                    // the cast only produces an array value for an enclosing
                    // cast/index expression.
                    allowed = same_value_type(operand_type, target_type);
                } else if (operand_type->kind == TypeKind::Nominal &&
                           target_type->kind == TypeKind::Nominal) {
                    allowed =
                        same_value_type(operand_type, target_type) ||
                        (target_type->element &&
                         same_value_type(target_type->element, operand_type)) ||
                        (operand_type->element &&
                         same_value_type(operand_type->element, target_type));
                } else if (target_type->kind == TypeKind::Nominal) {
                    allowed = target_type->element &&
                              same_value_type(operand_type, target_type->element);
                } else if (operand_type->kind == TypeKind::Nominal) {
                    allowed = operand_type->element &&
                              same_value_type(operand_type->element, target_type);
                }
                if (!allowed) {
                    return fail(expression->location,
                                "explicit cast from " +
                                    describe_type(operand_type) + " to " +
                                    describe_type(target_type) +
                                    " is not a same-size nominal/base array "
                                    "value cast");
                }
                if (operand_type->kind == TypeKind::Array) {
                    const ExprPtr& source = expression->lhs;
                    const bool array_value_source =
                        source && source->kind == ExprKind::Cast &&
                        source->type &&
                        classify_type(source->type) == TypeClass::Array;
                    if (array_value_source) {
                        if (!lower_expression(source)) return false;
                    } else if (source && is_lvalue_expression(source)) {
                        if (!emit_lvalue_address(source)) return false;
                        const std::uint64_t source_type_id =
                            value_type_id(operand_type);
                        if (failed_) return false;
                        emit(rcif::Opcode::Load, source_type_id);
                    } else {
                        return fail(expression->location,
                                    "explicit cast from a plain array expression "
                                    "requires an addressable array operand in the "
                                    "M0 RCIF lowering subset (no whole-array "
                                    "expression ABI)");
                    }
                } else {
                    if (!lower_expression(expression->lhs)) return false;
                }
                const std::uint64_t target_type_id =
                    value_type_id(target_type);
                if (failed_) return false;
                emit(rcif::Opcode::Cast, target_type_id);
                return !failed_;
            }
            return fail(expression->location,
                        "explicit cast from " + describe_type(operand_type) + " to " +
                            describe_type(target_type) +
                            " is not supported by the M0 RCIF lowering subset "
                            "(structs, plain arrays and function values cannot "
                            "be cast)");
        }
        if (is_nullptr_literal(expression->lhs)) {
            return fail(expression->location,
                        "nullptr can only be cast to a pointer type");
        }
        if (!lower_expression(expression->lhs)) return false;
        const std::uint64_t target_type_id = value_type_id(target_type);
        if (failed_) return false;
        emit(rcif::Opcode::Cast, target_type_id);
        return !failed_;
    }
    case ExprKind::Sizeof:
        return lower_sizeof(expression);
    case ExprKind::Countof:
        return lower_countof(expression);
    case ExprKind::Alignof:
        return lower_alignof(expression);
    case ExprKind::IncDec:
        return lower_incdec(expression, true);
    case ExprKind::New:
        return lower_new_expression(expression);
    case ExprKind::Delete:
        return lower_delete_expression(expression);
    case ExprKind::InitList:
        return fail(expression->location,
                    "initializer lists are not supported by the M0 RCIF lowering "
                    "subset");
    }
    return fail(expression->location,
                "unsupported expression kind in the M0 RCIF lowering subset");
}

bool Lowerer::lower_unary(const ExprPtr& expression) {
    const std::string& op = expression->op;

    if (op == "&") {
        if (!expression->lhs) {
            return fail(expression->location,
                        "address-of expression has no operand");
        }
        if (expression->lhs->kind == ExprKind::Name &&
            expression->lhs->function_ref) {
            // `&f`: LoadFunc with the Pointer(Function) record as type_ref.
            return emit_function_value(expression->lhs, expression->type);
        }
        if (expression->lhs->kind == ExprKind::Unary &&
            expression->lhs->op == "*") {
            // &*p is just p. The dereference must still be a valid non-void
            // dereference; a void pointer is never dereferenceable here.
            const ExprPtr& inner = expression->lhs;
            if (!inner->lhs || !inner->lhs->type ||
                classify_type(inner->lhs->type) != TypeClass::Pointer) {
                return fail(expression->location,
                            "address-of a dereference requires a representable "
                            "pointer operand in this pass");
            }
            if (inner->type && inner->type->kind == TypeKind::Void) {
                return fail(expression->location,
                            "dereference of a void pointer is not supported by the "
                            "M0 RCIF lowering subset");
            }
            if (!lower_expression(inner->lhs)) return false;
            if (!convert_to(inner->lhs->type, expression->type,
                            expression->location)) {
                return false;
            }
            return !failed_;
        }
        if (!expression->type || expression->type->kind != TypeKind::Pointer ||
            classify_pointer_type(expression->type) != TypeClass::Pointer) {
            return fail(expression->location,
                        "address-of produces pointer type " +
                            describe_type(expression->type) +
                            ", which is not supported by the M0 RCIF lowering "
                            "subset");
        }
        if (expression->lhs->type &&
            expression->lhs->type->kind == TypeKind::Function) {
            // A function-valued object already stores its 8-byte function/code
            // address. Pointer(Function) values in this pass denote such an
            // address, so `&g` for a function-typed lvalue is the object's
            // stored function address with the Pointer(Function) record (a
            // no-op CAST). It is deliberately not the slot address: the
            // dereference rule for Pointer(Function) is the function-address
            // path, not a memory LOAD.
            if (!lower_expression(expression->lhs)) return false;
            const std::uint64_t type_id = value_type_id(expression->type);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, type_id);
            return !failed_;
        }
        // Emit the lvalue address chain. The chain's pointer type is derived
        // from the addressed object/field/element and matches the checker's
        // pointer-to-operand type.
        return emit_lvalue_address(expression->lhs);
    }
    if (op == "*") {
        if (!expression->lhs || !expression->lhs->type) {
            return fail(expression->location,
                        "dereference has no pointer operand type");
        }
        if (classify_type(expression->lhs->type) != TypeClass::Pointer) {
            return fail(expression->location,
                        "dereference requires a representable pointer operand in "
                        "this pass");
        }
        if (expression->lhs->type->element &&
            expression->lhs->type->element->kind == TypeKind::Function) {
            // *fp where fp is Pointer(Function): the pointer value itself is
            // the function/code address, NOT an object address. No LOAD is
            // emitted; the value is carried into the Function record with a
            // no-op 8-byte CAST.
            if (!lower_expression(expression->lhs)) return false;
            if (!expression->type ||
                expression->type->kind != TypeKind::Function) {
                return fail(expression->location,
                            "function pointer dereference has unsupported result "
                            "type " + describe_type(expression->type));
            }
            const std::uint64_t type_id = value_type_id(expression->type);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, type_id);
            return !failed_;
        }
        if (expression->type && expression->type->kind == TypeKind::Void) {
            return fail(expression->location,
                        "dereference of a void pointer is not supported by the M0 "
                        "RCIF lowering subset");
        }
        if (!expression->type ||
            classify_type(expression->type) == TypeClass::Array ||
            classify_type(expression->type) == TypeClass::Unsupported) {
            return fail(expression->location,
                        "dereference read of type " +
                            describe_type(expression->type) +
                            " is not supported by the M0 RCIF lowering subset "
                            "(plain array values are never read as a whole)");
        }
        // STORE-style address chain: the pointer value is the address of the
        // pointee; LOAD reads it with the pointee's type.
        if (!emit_lvalue_address(expression)) return false;
        const std::uint64_t type_id = value_type_id(expression->type);
        if (failed_) return false;
        emit(rcif::Opcode::Load, type_id);
        return !failed_;
    }
    if (op == "+") {
        const TypePtr& result_type = expression->type;
        if (!is_supported_scalar_type(result_type) ||
            !is_scalar_value_type(expression->lhs ? expression->lhs->type : nullptr)) {
            return fail(expression->location,
                        "unary '+' operand or result type " + describe_type(result_type) +
                            " is not a supported scalar");
        }
        if (!lower_expression(expression->lhs)) return false;
        return convert_to(expression->lhs->type, result_type, expression->location);
    }
    if (op == "-") {
        if (expression->direct_negative_literal && expression->lhs &&
            expression->lhs->kind == ExprKind::IntLiteral &&
            expression->lhs->is_int64_min_magnitude) {
            if (!is_supported_scalar_type(expression->type)) {
                return fail(expression->location,
                            "negative integer literal has unsupported type " +
                                describe_type(expression->type));
            }
            std::uint64_t constant_id = 0;
            if (is_unsigned_capable(expression->type->kind) &&
                expression->type->is_unsigned) {
                constant_id = intern_u64_constant(
                    expression->type,
                    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::min()));
            } else {
                constant_id = intern_i64_constant(
                    expression->type, std::numeric_limits<std::int64_t>::min());
            }
            if (failed_) return false;
            emit(rcif::Opcode::Const, intern_scalar_type(expression->type),
                 {rcif::Operand::const_id(constant_id)});
            return true;
        }
        if (!is_supported_scalar_type(expression->type)) {
            return fail(expression->location,
                        "unary '-' result type " + describe_type(expression->type) +
                            " is not a supported scalar");
        }
        if (!lower_expression(expression->lhs)) return false;
        if (expression->direct_negative_literal && expression->lhs &&
            expression->lhs->kind == ExprKind::IntLiteral) {
            if (!is_supported_scalar_type(expression->lhs->type)) {
                return fail(expression->location,
                            "negative integer literal operand has unsupported type " +
                                describe_type(expression->lhs->type));
            }
            // Negate in the literal's own type before converting to the target
            // type. Converting the positive magnitude first would overflow
            // narrow targets such as `char c = -128;`.
            emit(rcif::Opcode::Neg, intern_scalar_type(expression->lhs->type));
            if (failed_) return false;
            return convert_to(expression->lhs->type, expression->type,
                              expression->location);
        }
        if (!convert_to(expression->lhs->type, expression->type,
                        expression->location)) {
            return false;
        }
        emit(rcif::Opcode::Neg, intern_scalar_type(expression->type));
        return !failed_;
    }
    if (op == "!") {
        if (!is_supported_scalar_type(expression->type) ||
            expression->type->kind != TypeKind::Bool) {
            return fail(expression->location,
                        "logical not has unsupported result type " +
                            describe_type(expression->type));
        }
        if (!lower_expression(expression->lhs)) return false;
        if (!convert_to(expression->lhs->type, expression->type,
                        expression->location)) {
            return false;
        }
        emit(rcif::Opcode::Lnot, intern_scalar_type(expression->type));
        return !failed_;
    }
    if (op == "~") {
        if (!is_supported_scalar_type(expression->type)) {
            return fail(expression->location,
                        "bitwise not has unsupported result type " +
                            describe_type(expression->type));
        }
        if (!lower_expression(expression->lhs)) return false;
        if (!convert_to(expression->lhs->type, expression->type,
                        expression->location)) {
            return false;
        }
        emit(rcif::Opcode::Not, intern_scalar_type(expression->type));
        return !failed_;
    }
    return fail(expression->location,
                "unary operator '" + op +
                    "' is not supported by the M0 RCIF lowering subset");
}

bool Lowerer::lower_binary(const ExprPtr& expression) {
    const std::string& op = expression->op;
    if (op == "&&" || op == "||") {
        return lower_logical(expression);
    }

    const TypePtr& left_type = expression->lhs ? expression->lhs->type : nullptr;
    const TypePtr& right_type = expression->rhs ? expression->rhs->type : nullptr;
    const bool left_pointer =
        left_type && classify_type(left_type) == TypeClass::Pointer;
    const bool right_pointer =
        right_type && classify_type(right_type) == TypeClass::Pointer;
    // RC-TYP-02: an array equality operand decays to a pointer to its first
    // element. Array ordering/arithmetic is still rejected below (the checker
    // never produces it).
    const bool left_array = left_type && left_type->kind == TypeKind::Array &&
                            left_type->element;
    const bool right_array = right_type && right_type->kind == TypeKind::Array &&
                             right_type->element;
    const bool left_nullptr = is_nullptr_literal(expression->lhs);
    const bool right_nullptr = is_nullptr_literal(expression->rhs);
    if (left_pointer || right_pointer || left_array || right_array ||
        left_nullptr || right_nullptr) {
        if (op == "==" || op == "!=") {
            return lower_pointer_comparison(expression, op == "==");
        }
        // RC-EXP-04: built-in object pointer arithmetic and relational
        // ordering. `nullptr` is never an arithmetic operand, so a null
        // literal still falls through to the guard below.
        if ((op == "+" || op == "-") && !left_nullptr && !right_nullptr) {
            return lower_pointer_arithmetic(expression);
        }
        if ((op == "<" || op == "<=" || op == ">" || op == ">=") &&
            !left_nullptr && !right_nullptr) {
            return lower_pointer_relational(expression);
        }
        // The checker rejects every other pointer/array operator; guard a
        // hand-built Program so no unsupported opcode is produced.
        return fail(expression->location,
                    "operator '" + op +
                        "' is not supported for pointer or array operands by "
                        "the M0 RCIF lowering subset");
    }

    rcif::Opcode opcode = rcif::Opcode::Nop;
    bool comparison = false;
    if (op == "+") opcode = rcif::Opcode::Add;
    else if (op == "-") opcode = rcif::Opcode::Sub;
    else if (op == "*") opcode = rcif::Opcode::Mul;
    else if (op == "/") opcode = rcif::Opcode::Div;
    else if (op == "%") opcode = rcif::Opcode::Mod;
    else if (op == "&") opcode = rcif::Opcode::And;
    else if (op == "|") opcode = rcif::Opcode::Or;
    else if (op == "^") opcode = rcif::Opcode::Xor;
    else if (op == "<<") opcode = rcif::Opcode::Shl;
    else if (op == ">>") opcode = rcif::Opcode::Shr;
    else if (op == "==") { opcode = rcif::Opcode::Eq; comparison = true; }
    else if (op == "!=") { opcode = rcif::Opcode::Ne; comparison = true; }
    else if (op == "<") { opcode = rcif::Opcode::Lt; comparison = true; }
    else if (op == "<=") { opcode = rcif::Opcode::Le; comparison = true; }
    else if (op == ">") { opcode = rcif::Opcode::Gt; comparison = true; }
    else if (op == ">=") { opcode = rcif::Opcode::Ge; comparison = true; }
    else {
        return fail(expression->location,
                    "binary operator '" + op +
                        "' is not supported by the M0 RCIF lowering subset");
    }

    TypePtr operand_type;
    if (comparison) {
        if (left_type && right_type && left_type->kind == TypeKind::Bool &&
            right_type->kind == TypeKind::Bool) {
            operand_type = makeScalar(TypeKind::Bool);
        } else {
            operand_type = common_scalar_type(left_type, right_type);
            if (!operand_type) {
                return fail(expression->location,
                            "comparison operand types " + describe_type(left_type) +
                                " and " + describe_type(right_type) +
                                " are not supported by the M0 RCIF lowering subset");
            }
        }
    } else {
        operand_type = expression->type;
        if (!is_numeric_scalar(operand_type)) {
            return fail(expression->location,
                        "binary '" + op + "' has unsupported operand/result type " +
                            describe_type(operand_type));
        }
    }

    if (!lower_expression(expression->lhs)) return false;
    if (!convert_to(left_type, operand_type, expression->location)) return false;
    if (!lower_expression(expression->rhs)) return false;
    if (!convert_to(right_type, operand_type, expression->location)) return false;

    if (!is_supported_scalar_type(expression->type)) {
        return fail(expression->location,
                    "binary '" + op + "' has unsupported result type " +
                        describe_type(expression->type));
    }
    if (comparison && expression->type->kind != TypeKind::Bool) {
        return fail(expression->location,
                    "comparison result is expected to be bool but is " +
                        describe_type(expression->type));
    }
    emit(opcode, intern_scalar_type(expression->type));
    return !failed_;
}

bool Lowerer::lower_pointer_comparison(const ExprPtr& expression,
                                       bool is_equal) {
    const ExprPtr& lhs = expression->lhs;
    const ExprPtr& rhs = expression->rhs;
    if (!lhs || !rhs) {
        return fail(expression->location,
                    "pointer comparison is missing an operand");
    }
    const bool left_array = lhs->type && lhs->type->kind == TypeKind::Array &&
                            lhs->type->element;
    const bool right_array = rhs->type && rhs->type->kind == TypeKind::Array &&
                             rhs->type->element;
    const bool left_pointer =
        left_array || (lhs->type && classify_type(lhs->type) == TypeClass::Pointer);
    const bool right_pointer =
        right_array || (rhs->type && classify_type(rhs->type) == TypeClass::Pointer);
    const bool left_nullptr = is_nullptr_literal(lhs);
    const bool right_nullptr = is_nullptr_literal(rhs);
    if (left_nullptr && right_nullptr) {
        return fail(expression->location,
                    "nullptr cannot be compared with nullptr in this pass");
    }
    if (!left_pointer && !right_pointer) {
        return fail(expression->location,
                    "pointer comparison requires at least one pointer operand "
                    "in this pass");
    }
    if (left_nullptr && !right_pointer) {
        return fail(expression->location,
                    "nullptr comparison requires a pointer operand in this pass");
    }
    if (right_nullptr && !left_pointer) {
        return fail(expression->location,
                    "nullptr comparison requires a pointer operand in this pass");
    }
    // The checker only permits pointer==pointer and pointer==nullptr. Guard a
    // hand-built Program so a pointer is never compared with an integer/target
    // of another type (integer zero is not a pointer in this language).
    if (!left_pointer && !left_nullptr) {
        return fail(expression->location,
                    "pointer comparison requires pointer or nullptr operands in "
                    "this pass");
    }
    if (!right_pointer && !right_nullptr) {
        return fail(expression->location,
                    "pointer comparison requires pointer or nullptr operands in "
                    "this pass");
    }
    // Stack order: lhs then rhs. A nullptr operand becomes a null pointer
    // constant of the other operand's pointer type. A plain array operand
    // decays to the address of its first element. Two pointer operands are
    // compared as their 8-byte values; no conversion is required.
    const TypePtr left_pointer_type = decayed_array_pointer_type(lhs->type);
    const TypePtr right_pointer_type = decayed_array_pointer_type(rhs->type);
    if (left_nullptr) {
        if (!emit_null_pointer_constant(right_pointer_type, lhs->location))
            return false;
    } else if (left_array) {
        if (!emit_array_decay(lhs, left_pointer_type, lhs->location))
            return false;
    } else if (!lower_expression(lhs)) {
        return false;
    }
    if (right_nullptr) {
        if (!emit_null_pointer_constant(left_pointer_type, rhs->location))
            return false;
    } else if (right_array) {
        if (!emit_array_decay(rhs, right_pointer_type, rhs->location))
            return false;
    } else if (!lower_expression(rhs)) {
        return false;
    }
    if (!expression->type || expression->type->kind != TypeKind::Bool) {
        return fail(expression->location,
                    "pointer comparison result is expected to be bool in this pass");
    }
    emit(is_equal ? rcif::Opcode::Eq : rcif::Opcode::Ne,
         intern_scalar_type(makeScalar(TypeKind::Bool)));
    return !failed_;
}

bool Lowerer::pointer_arithmetic_stride(const TypePtr& pointer_type,
                                        const SourceLocation& location,
                                        std::int64_t& stride) {
    if (!pointer_type || pointer_type->kind != TypeKind::Pointer ||
        !pointer_type->element) {
        return fail(location,
                    "pointer arithmetic requires an object pointer operand");
    }
    TypePtr pointee = pointer_type->element;
    // RC-EXP-04: void*, function pointers and references have no element
    // stride. The checker rejects them; a hand-built Program is guarded here.
    if (pointee->kind == TypeKind::Void ||
        pointee->kind == TypeKind::Function ||
        pointee->kind == TypeKind::Reference) {
        return fail(location,
                    "pointer arithmetic on " + describe_type(pointer_type) +
                        " has no sized object pointee");
    }
    // Validate that the pointee is complete and has a positive physical
    // layout. The actual stride used by every engine comes from the D17 type
    // record (a class record includes the hidden vptr field), so this
    // helper only guards hand-built Programs here. The logical sizeof value
    // is sufficient to prove the type is sized; virtual class records are
    // physically larger by their vptr.
    std::int64_t size = 0;
    if (!compute_sizeof_type(pointee, location, size)) return false;
    if (size <= 0) {
        return fail(location,
                    "pointer arithmetic on " + describe_type(pointer_type) +
                        " has a zero-sized pointee");
    }
    stride = size;
    return true;
}

bool Lowerer::lower_pointer_arithmetic(const ExprPtr& expression) {
    if (!expression->lhs || !expression->rhs) {
        return fail(expression->location,
                    "pointer arithmetic is missing an operand");
    }
    const std::string& op = expression->op;
    const TypePtr lhs_type = expression->lhs->type;
    const TypePtr rhs_type = expression->rhs->type;
    const TypePtr lhs_pointer_type = decayed_array_pointer_type(lhs_type);
    const TypePtr rhs_pointer_type = decayed_array_pointer_type(rhs_type);
    const bool lhs_pointer =
        classify_type(lhs_pointer_type) == TypeClass::Pointer;
    const bool rhs_pointer =
        classify_type(rhs_pointer_type) == TypeClass::Pointer;
    const bool lhs_integral = is_integral_value_type(lhs_type);
    const bool rhs_integral = is_integral_value_type(rhs_type);

    std::int64_t lhs_stride = 0;
    std::int64_t rhs_stride = 0;
    if (lhs_pointer &&
        !pointer_arithmetic_stride(lhs_pointer_type, expression->location,
                                   lhs_stride)) {
        return false;
    }
    if (rhs_pointer &&
        !pointer_arithmetic_stride(rhs_pointer_type, expression->location,
                                   rhs_stride)) {
        return false;
    }

    // The checker selects the result type: a pointer for p +/- n, long for
    // p - q. Guard the hand-built shapes before emitting anything.
    const bool pointer_result =
        !expression->type || expression->type->kind == TypeKind::Pointer;
    if (op == "+") {
        if (!((lhs_pointer && rhs_integral && !rhs_pointer) ||
              (rhs_pointer && lhs_integral && !lhs_pointer)) ||
            !pointer_result) {
            return fail(expression->location,
                        "operator '+' with a pointer operand requires one "
                        "object pointer and one integral offset");
        }
    } else if (op == "-") {
        const bool pointer_minus_integral =
            lhs_pointer && rhs_integral && !rhs_pointer && pointer_result;
        const bool pointer_difference =
            lhs_pointer && rhs_pointer && expression->type &&
            expression->type->kind == TypeKind::Long &&
            !expression->type->is_unsigned;
        if (!pointer_minus_integral && !pointer_difference) {
            return fail(expression->location,
                        "operator '-' with a pointer operand requires a "
                        "pointer minus an integral offset or two compatible "
                        "object pointers");
        }
    } else {
        return fail(expression->location,
                    "operator '" + op +
                        "' is not a pointer arithmetic operator");
    }

    // Lower operands in source order. A plain array operand decays to its
    // element pointer first, exactly like the checker's value conversion.
    auto lower_operand = [&](const ExprPtr& operand,
                             const TypePtr& pointer_type) -> bool {
        if (operand->type && operand->type->kind == TypeKind::Array &&
            operand->type->element) {
            return emit_array_decay(operand, pointer_type, operand->location);
        }
        return lower_expression(operand);
    };
    if (!lower_operand(expression->lhs, lhs_pointer_type)) return false;
    if (!lower_operand(expression->rhs, rhs_pointer_type)) return false;

    const std::uint64_t result_type_id = value_type_id(expression->type);
    if (failed_) return false;
    emit(op == "+" ? rcif::Opcode::Add : rcif::Opcode::Sub, result_type_id);
    return !failed_;
}

bool Lowerer::lower_pointer_relational(const ExprPtr& expression) {
    if (!expression->lhs || !expression->rhs) {
        return fail(expression->location,
                    "pointer relational comparison is missing an operand");
    }
    const TypePtr lhs_type = expression->lhs->type;
    const TypePtr rhs_type = expression->rhs->type;
    const TypePtr lhs_pointer_type = decayed_array_pointer_type(lhs_type);
    const TypePtr rhs_pointer_type = decayed_array_pointer_type(rhs_type);
    if (classify_type(lhs_pointer_type) != TypeClass::Pointer ||
        classify_type(rhs_pointer_type) != TypeClass::Pointer) {
        return fail(expression->location,
                    "pointer relational comparison requires two object "
                    "pointer operands");
    }
    if (!expression->type || expression->type->kind != TypeKind::Bool) {
        return fail(expression->location,
                    "pointer relational comparison result is expected to be "
                    "bool in this pass");
    }
    // Lower operands in source order, decaying plain arrays to pointers.
    uint64_t opcode = 0;
    if (expression->op == "<") opcode = static_cast<uint64_t>(rcif::Opcode::Lt);
    else if (expression->op == "<=") opcode = static_cast<uint64_t>(rcif::Opcode::Le);
    else if (expression->op == ">") opcode = static_cast<uint64_t>(rcif::Opcode::Gt);
    else if (expression->op == ">=") opcode = static_cast<uint64_t>(rcif::Opcode::Ge);
    else {
        return fail(expression->location,
                    "operator '" + expression->op +
                        "' is not a pointer relational operator");
    }
    auto lower_operand = [&](const ExprPtr& operand,
                             const TypePtr& pointer_type) -> bool {
        if (operand->type && operand->type->kind == TypeKind::Array &&
            operand->type->element) {
            return emit_array_decay(operand, pointer_type, operand->location);
        }
        return lower_expression(operand);
    };
    if (!lower_operand(expression->lhs, lhs_pointer_type)) return false;
    if (!lower_operand(expression->rhs, rhs_pointer_type)) return false;
    emit(static_cast<rcif::Opcode>(opcode),
         intern_scalar_type(makeScalar(TypeKind::Bool)));
    return !failed_;
}

bool Lowerer::lower_assignment(const ExprPtr& expression, bool value_used,
                               bool lvalue_result) {
    if (expression->op != "=") {
        if (lvalue_result) {
            return fail(expression->location,
                        "compound assignment result is not an lvalue in this "
                        "lowering subset");
        }
        return lower_compound_assignment(expression, value_used);
    }
    if (lvalue_result && !(expression->lhs && expression->lhs->type &&
                           expression->lhs->type->kind == TypeKind::Class)) {
        return fail(expression->location,
                    "only class assignment produces an lvalue result in this "
                    "lowering subset");
    }
    if (!expression->lhs ||
        (expression->lhs->kind != ExprKind::Name &&
         expression->lhs->kind != ExprKind::Member &&
         expression->lhs->kind != ExprKind::Index &&
         expression->lhs->kind != ExprKind::Call &&
         !(expression->lhs->kind == ExprKind::Unary &&
           expression->lhs->op == "*"))) {
        return fail(expression->lhs ? expression->lhs->location : expression->location,
                    "only assignment to a local, global, struct field, array "
                    "element, pointer dereference or a call returning an lvalue "
                    "reference is supported by the M0 RCIF lowering subset");
    }
    if (expression->lhs->kind == ExprKind::Call &&
        !is_reference_returning_call(expression->lhs)) {
        return fail(expression->lhs->location,
                    "assignment target call does not return an lvalue reference "
                    "in the M0 RCIF lowering subset");
    }

    // M1D-B2b: same-type class assignment. A checker-selected user copy/move
    // assignment operator is called with the target lvalue as `this` and the
    // source as its reference argument. With no user operator the default
    // memberwise copy/move assignment is emitted: a non-const rvalue source
    // binds the real source object (so a user move assignment of a class
    // field can steal from it), while a copy snapshots the source value. The
    // source is evaluated exactly once before the target address. Only the
    // declared fields of the target expression's static class are written:
    // the target's vptr and any derived fields are preserved, so
    // `B& r = d; r = b;` assigns the B subobject of d without turning the
    // object into a B. The class assignment expression evaluates to the
    // receiver lvalue (`lvalue_result` leaves its address on the stack).
    if (expression->lhs->type &&
        expression->lhs->type->kind == TypeKind::Class) {
        if (!expression->rhs) {
            return fail(expression->location,
                        "assignment has no right-hand expression");
        }
        const TypePtr target_type = makeClassType(expression->lhs->type->name);
        const TypePtr pointer_type = makePointer(target_type);
        const uint64_t address_slot = local_count_;
        ++local_count_;
        if (expression->class_assign_op) {
            const FunctionDeclPtr& selected = expression->class_assign_op;
            uint64_t source_pointer_slot = local_count_;
            ++local_count_;
            if (!emit_class_source_address(expression->rhs, target_type,
                                           &source_pointer_slot,
                                           expression->rhs->location)) {
                return false;
            }
            if (!emit_lvalue_address(expression->lhs)) return false;
            if (!emit_temp_store(address_slot, pointer_type)) return false;
            if (!emit_class_assignment_call(
                    selected, address_slot, pointer_type, source_pointer_slot,
                    pointer_type, expression->lhs->location)) {
                return false;
            }
        } else if (expression->class_assign_moving) {
            uint64_t source_pointer_slot = local_count_;
            ++local_count_;
            if (!emit_class_source_address(expression->rhs, target_type,
                                           &source_pointer_slot,
                                           expression->rhs->location)) {
                return false;
            }
            if (!emit_lvalue_address(expression->lhs)) return false;
            if (!emit_temp_store(address_slot, pointer_type)) return false;
            if (!emit_class_copy_object(target_type->name, source_pointer_slot,
                                        address_slot, false, false, true,
                                        expression->lhs->location)) {
                return false;
            }
        } else {
            const uint64_t source_slot = local_count_;
            ++local_count_;
            if (!lower_value_as(expression->rhs, target_type,
                                expression->rhs->location)) {
                return false;
            }
            if (!emit_temp_store(source_slot, target_type)) return false;
            if (!emit_lvalue_address(expression->lhs)) return false;
            if (!emit_temp_store(address_slot, pointer_type)) return false;
            if (!emit_class_copy_fields(
                    target_type, source_slot, address_slot, false,
                    expression->class_assign_source_const, false,
                    expression->lhs->location)) {
                return false;
            }
        }
        if (lvalue_result) {
            if (!emit_temp_load(address_slot, pointer_type)) return false;
            return !failed_;
        }
        if (value_used) {
            if (!emit_temp_load(address_slot, pointer_type)) return false;
            const std::uint64_t type_id = value_type_id(target_type);
            if (failed_) return false;
            emit(rcif::Opcode::Load, type_id);
            if (failed_) return false;
        }
        return true;
    }

    // M1D-B2b: same-type struct assignment whose fields include class objects.
    // The fields are assigned recursively (user class copy/move assignment
    // operators when declared, implicit memberwise otherwise); the target's
    // class-field dynamic ids are preserved.
    if (expression->lhs->type &&
        expression->lhs->type->kind == TypeKind::Struct &&
        type_contains_class_value(expression->lhs->type)) {
        if (!expression->rhs) {
            return fail(expression->location,
                        "assignment has no right-hand expression");
        }
        const TypePtr storage_type =
            makeStructType(expression->lhs->type->name);
        const TypePtr pointer_type = makePointer(storage_type);
        bool source_const = false;
        bool source_rvalue = false;
        classify_struct_source(expression->rhs, &source_const,
                               &source_rvalue);
        std::uint64_t source_slot = local_count_;
        ++local_count_;
        if (!emit_struct_source_address(expression->rhs, storage_type,
                                        &source_slot,
                                        expression->rhs->location)) {
            return false;
        }
        const std::uint64_t address_slot = local_count_;
        ++local_count_;
        if (!emit_lvalue_address(expression->lhs)) return false;
        if (!same_value_type(makePointer(expression->lhs->type),
                             pointer_type)) {
            const std::uint64_t pointer_type_id =
                value_type_id(pointer_type);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, pointer_type_id);
            if (failed_) return false;
        }
        if (!emit_temp_store(address_slot, pointer_type)) return false;
        if (!emit_struct_copy_object(storage_type, source_slot, address_slot,
                                     false, source_const,
                                     source_rvalue && !source_const,
                                     expression->lhs->location)) {
            return false;
        }
        if (value_used) {
            if (!emit_temp_load(address_slot, pointer_type)) return false;
            const TypePtr result_type = makeStructType(expression->lhs->type->name);
            const std::uint64_t result_type_id = value_type_id(result_type);
            if (failed_) return false;
            emit(rcif::Opcode::Load, result_type_id);
            if (failed_) return false;
        }
        return true;
    }

    if (lvalue_requires_single_evaluation(expression->lhs)) {
        if (!expression->rhs) {
            return fail(expression->location,
                        "assignment has no right-hand expression");
        }
        const TypeClass target_class = classify_type(expression->lhs->type);
        if (target_class != TypeClass::Scalar &&
            target_class != TypeClass::Enum &&
            target_class != TypeClass::NominalScalar &&
            target_class != TypeClass::Pointer &&
            target_class != TypeClass::Function &&
            target_class != TypeClass::NominalPointer &&
            target_class != TypeClass::Struct &&
            target_class != TypeClass::NominalStruct &&
            target_class != TypeClass::NominalArray) {
            return fail(expression->lhs->location,
                        "assignment target has unsupported type " +
                            describe_type(expression->lhs->type));
        }
        if (value_used) {
            const TypePtr& target_type = expression->lhs->type;
            const TypePtr address_type = makePointer(target_type);
            // Assignment is an expression when its value is consumed. Preserve
            // the RHS and the one-time lvalue address so neither the RHS nor an
            // index/dereference/pointer-member chain is evaluated twice.
            const std::uint64_t rhs_slot = local_count_;
            ++local_count_;
            if (!lower_value_as(expression->rhs, target_type,
                                expression->rhs->location)) {
                return false;
            }
            if (!emit_temp_store(rhs_slot, target_type)) return false;

            std::uint64_t address_slot = local_count_;
            ++local_count_;
            if (!emit_lvalue_address(expression->lhs)) return false;
            if (!emit_temp_store(address_slot, address_type)) return false;

            const std::uint64_t target_type_id = value_type_id(target_type);
            if (failed_) return false;

            if (!emit_temp_load(rhs_slot, target_type)) return false;
            if (!emit_temp_load(address_slot, address_type)) return false;
            emit(rcif::Opcode::Store, 0);
            if (failed_) return false;

            // The value of the assignment is the stored value of the target.
            if (!emit_temp_load(address_slot, address_type)) return false;
            emit(rcif::Opcode::Load, target_type_id);
            return !failed_;
        }
        // Evaluate the RHS first, then emit the lvalue address chain once and
        // store. Any index/pointer expression is part of that chain and is
        // evaluated exactly once.
        if (!lower_value_as(expression->rhs, expression->lhs->type,
                            expression->rhs->location)) {
            return false;
        }
        if (!emit_lvalue_address(expression->lhs)) return false;
        emit(rcif::Opcode::Store, 0);
        return !failed_;
    }

    if (expression->lhs->kind == ExprKind::Member) {
        const TypeClass target_class = classify_type(expression->lhs->type);
        if (target_class != TypeClass::Scalar &&
            target_class != TypeClass::Enum &&
            target_class != TypeClass::NominalScalar &&
            target_class != TypeClass::Pointer &&
            target_class != TypeClass::Function &&
            target_class != TypeClass::NominalPointer &&
            target_class != TypeClass::Struct &&
            target_class != TypeClass::NominalStruct &&
            target_class != TypeClass::NominalArray) {
            return fail(expression->lhs->location,
                        "assignment target has unsupported type " +
                            describe_type(expression->lhs->type));
        }
        if (!lower_value_as(expression->rhs, expression->lhs->type,
                            expression->rhs->location)) {
            return false;
        }
        if (!emit_lvalue_address(expression->lhs)) return false;
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
        if (!emit_lvalue_address(expression->lhs)) return false;
        const std::uint64_t target_type_id = value_type_id(expression->lhs->type);
        if (failed_) return false;
        emit(rcif::Opcode::Load, target_type_id);
        return !failed_;
    }

    const std::string& target_name = expression->lhs->name;
    LocalSlot slot;
    if (lookup_local(target_name, slot)) {
        if (slot.reference) {
            // Assignment through a reference writes the referenced object, not
            // the binding: evaluate the RHS, read the stored target address,
            // and STORE into it. The reload for the expression value uses the
            // same address; neither side has a side effect.
            const TypePtr& target = slot.type;
            if (!target) {
                return fail(expression->lhs->location,
                            "assignment target reference '" + target_name +
                                "' has no resolved target type");
            }
            if (target->is_const) {
                return fail(expression->lhs->location,
                            "assignment through const reference '" + target_name +
                                "' is not supported");
            }
            const TypeClass target_class = classify_type(target);
            if (target_class != TypeClass::Scalar &&
                target_class != TypeClass::Enum &&
                target_class != TypeClass::NominalScalar &&
                target_class != TypeClass::Pointer &&
                target_class != TypeClass::Function &&
                target_class != TypeClass::NominalPointer &&
                target_class != TypeClass::Struct &&
                target_class != TypeClass::NominalStruct &&
                target_class != TypeClass::NominalArray) {
                return fail(expression->lhs->location,
                            "assignment target '" + target_name + "' refers to " +
                                describe_type(target) +
                                ", which is not a supported value type");
            }
            if (!lower_value_as(expression->rhs, target,
                                expression->rhs->location)) {
                return false;
            }
            if (!emit_lvalue_address(expression->lhs)) return false;
            emit(rcif::Opcode::Store, 0);
            if (failed_) return false;
            if (!emit_lvalue_address(expression->lhs)) return false;
            const std::uint64_t type_id = value_type_id(target);
            if (failed_) return false;
            emit(rcif::Opcode::Load, type_id);
            return !failed_;
        }
        const TypeClass target_class = classify_type(slot.type);
        if (target_class != TypeClass::Scalar &&
            target_class != TypeClass::Enum &&
            target_class != TypeClass::NominalScalar &&
            target_class != TypeClass::Pointer &&
            target_class != TypeClass::Function &&
            target_class != TypeClass::NominalPointer &&
            target_class != TypeClass::Struct &&
            target_class != TypeClass::NominalStruct &&
            target_class != TypeClass::NominalArray) {
            return fail(expression->lhs->location,
                        "assignment target '" + target_name + "' has type " +
                            describe_type(slot.type) +
                            ", which is not a supported value type");
        }
        if (slot.type->is_const) {
            return fail(expression->lhs->location,
                        "assignment to const local '" + target_name +
                            "' is not supported");
        }

        if (!lower_value_as(expression->rhs, slot.type,
                            expression->rhs->location)) {
            return false;
        }

        if (target_class == TypeClass::Struct ||
            target_class == TypeClass::NominalStruct ||
            target_class == TypeClass::NominalArray) {
            AddressRoot root;
            root.is_global = false;
            root.slot = slot.slot;
            root.type = slot.type;
            if (!emit_root_address(root)) return false;
            emit(rcif::Opcode::Store, 0);
            if (failed_) return false;
            if (!emit_root_address(root)) return false;
            const std::uint64_t type_id = value_type_id(slot.type);
            if (failed_) return false;
            emit(rcif::Opcode::Load, type_id);
            return !failed_;
        }

        const std::uint64_t local_type_id = value_type_id(slot.type);
        const std::uint64_t pointer_type_id = intern_pointer_type(local_type_id);
        if (failed_) return false;
        emit(rcif::Opcode::AddrLocal, pointer_type_id,
             {rcif::Operand::immediate(slot.slot)});
        emit(rcif::Opcode::Store, 0);
        emit(rcif::Opcode::Local, local_type_id,
             {rcif::Operand::immediate(slot.slot)});
        return !failed_;
    }

    const GlobalEntry* global = find_global(expression->lhs->resolved_name);
    if (!global) {
        return fail(expression->lhs->location,
                    "assignment target '" + target_name +
                        "' is not a supported local or global variable");
    }
    const TypeClass target_class = classify_type(global->type);
    if (target_class != TypeClass::Scalar &&
        target_class != TypeClass::Enum &&
        target_class != TypeClass::NominalScalar &&
        target_class != TypeClass::Pointer &&
        target_class != TypeClass::Function &&
        target_class != TypeClass::NominalPointer &&
        target_class != TypeClass::Struct &&
        target_class != TypeClass::NominalStruct &&
        target_class != TypeClass::NominalArray) {
        return fail(expression->lhs->location,
                    "assignment target '" + target_name + "' has type " +
                        describe_type(global->type) +
                        ", which is not a supported value type");
    }
    if (global->type->is_const) {
        return fail(expression->lhs->location,
                    "assignment to const global '" + target_name +
                        "' is not supported");
    }

    if (!lower_value_as(expression->rhs, global->type,
                        expression->rhs->location)) {
        return false;
    }

    if (target_class == TypeClass::Struct ||
        target_class == TypeClass::NominalStruct ||
        target_class == TypeClass::NominalArray) {
        AddressRoot root;
        root.is_global = true;
        root.symbol_id = global->symbol_id;
        root.type = global->type;
        if (!emit_root_address(root)) return false;
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
        if (!emit_root_address(root)) return false;
        const std::uint64_t type_id = value_type_id(global->type);
        if (failed_) return false;
        emit(rcif::Opcode::Load, type_id);
        return !failed_;
    }

    const std::uint64_t global_type_id = value_type_id(global->type);
    const std::uint64_t pointer_type_id = intern_pointer_type(global_type_id);
    if (failed_) return false;
    emit(rcif::Opcode::AddrGlobal, pointer_type_id,
         {rcif::Operand::symbol_id(global->symbol_id)});
    emit(rcif::Opcode::Store, 0);
    emit(rcif::Opcode::Global, global_type_id,
         {rcif::Operand::symbol_id(global->symbol_id)});
    return !failed_;
}

bool Lowerer::lower_ternary(const ExprPtr& expression) {
    if (!expression->lhs || !expression->rhs || !expression->third) {
        return fail(expression->location,
                    "ternary expression is missing its condition or a branch");
    }
    if (!lower_bool_value(expression->lhs, "ternary")) return false;
    const TypePtr& result_type = expression->type;
    if (!result_type) {
        return fail(expression->location,
                    "ternary expression has no checker-resolved result type");
    }
    const TypeClass result_class = classify_type(result_type);
    if (result_class != TypeClass::Scalar &&
        result_class != TypeClass::Enum &&
        result_class != TypeClass::NominalScalar &&
        result_class != TypeClass::Pointer &&
        result_class != TypeClass::Function &&
        result_class != TypeClass::NominalPointer &&
        result_class != TypeClass::Struct &&
        result_class != TypeClass::NominalStruct &&
        result_class != TypeClass::NominalArray) {
        return fail(expression->location,
                    "ternary result type " + describe_type(result_type) +
                        " is not a supported value type in the M0 RCIF lowering "
                        "pass");
    }

    // Both branches must produce the checker-resolved result type. The stack
    // is empty across CFG edges, so the selected value travels through one
    // hidden local temp and is loaded at the join.
    const std::uint64_t result_slot = local_count_;
    ++local_count_;
    const std::uint64_t then_block = allocate_block();
    const std::uint64_t else_block = allocate_block();
    const std::uint64_t join_block = allocate_block();
    emit_cond_br(then_block, else_block);

    begin_block(then_block);
    push_scope();
    if (!lower_value_as(expression->rhs, result_type,
                        expression->rhs->location)) {
        pop_scope();
        return false;
    }
    if (!emit_temp_store(result_slot, result_type)) {
        pop_scope();
        return false;
    }
    // Class return temporaries created in a conditionally evaluated ternary
    // branch are destroyed at the end of that branch, never at the enclosing
    // scope when the branch was not taken.
    if (!emit_scope_destructors(scopes_.size() - 1,
                                expression->rhs->location)) {
        pop_scope();
        return false;
    }
    pop_scope();
    emit_br(join_block);

    begin_block(else_block);
    push_scope();
    if (!lower_value_as(expression->third, result_type,
                        expression->third->location)) {
        pop_scope();
        return false;
    }
    if (!emit_temp_store(result_slot, result_type)) {
        pop_scope();
        return false;
    }
    if (!emit_scope_destructors(scopes_.size() - 1,
                                expression->third->location)) {
        pop_scope();
        return false;
    }
    pop_scope();
    emit_br(join_block);

    begin_block(join_block);
    return emit_temp_load(result_slot, result_type);
}

bool Lowerer::lower_logical(const ExprPtr& expression) {
    if (!expression->lhs || !expression->rhs) {
        return fail(expression->location,
                    "logical expression is missing an operand");
    }
    const bool is_and = expression->op == "&&";
    if (!is_and && expression->op != "||") {
        return fail(expression->location,
                    "unsupported logical operator '" + expression->op + "'");
    }
    if (!lower_bool_value(expression->lhs, "logical operator")) return false;
    const TypePtr bool_type = makeScalar(TypeKind::Bool);
    // The result temp first holds the lhs value; the rhs overwrites it only
    // when evaluation actually reaches the rhs block (short-circuit).
    const std::uint64_t result_slot = local_count_;
    ++local_count_;
    if (!emit_temp_store(result_slot, bool_type)) return false;
    const std::uint64_t rhs_block = allocate_block();
    const std::uint64_t join_block = allocate_block();
    if (!emit_temp_load(result_slot, bool_type)) return false;
    if (is_and) {
        emit_cond_br(rhs_block, join_block);
    } else {
        emit_cond_br(join_block, rhs_block);
    }

    begin_block(rhs_block);
    push_scope();
    if (!lower_bool_value(expression->rhs, "logical operator")) {
        pop_scope();
        return false;
    }
    if (!emit_temp_store(result_slot, bool_type)) {
        pop_scope();
        return false;
    }
    // The short-circuit rhs is conditionally evaluated; destroy class return
    // temporaries it created at the end of the rhs, not at the enclosing scope.
    if (!emit_scope_destructors(scopes_.size() - 1,
                                expression->rhs->location)) {
        pop_scope();
        return false;
    }
    pop_scope();
    emit_br(join_block);

    begin_block(join_block);
    return emit_temp_load(result_slot, bool_type);
}

bool Lowerer::lower_compound_assignment(const ExprPtr& expression,
                                        bool value_used) {
    if (!expression->lhs || !expression->rhs) {
        return fail(expression->location,
                    "compound assignment is missing its target or right-hand "
                    "expression");
    }
    const TypePtr& target_type = expression->lhs->type;
    const bool pointer_target =
        target_type && target_type->kind == TypeKind::Pointer;
    if (!target_type ||
        (!is_numeric_operand_type(target_type) && !pointer_target)) {
        return fail(expression->lhs->location,
                    "compound assignment target has type " +
                        describe_type(target_type) +
                        "; the checker only permits a numeric or object "
                        "pointer target");
    }
    if (target_type->is_const) {
        return fail(expression->lhs->location,
                    "compound assignment to a const object is not supported");
    }
    const std::string& op_text = expression->op;
    if (op_text.size() < 2 || op_text.back() != '=') {
        return fail(expression->location,
                    "malformed compound assignment operator '" + op_text + "'");
    }
    const std::string op = op_text.substr(0, op_text.size() - 1);
    rcif::Opcode opcode = rcif::Opcode::Nop;
    if (op == "+") opcode = rcif::Opcode::Add;
    else if (op == "-") opcode = rcif::Opcode::Sub;
    else if (op == "*") opcode = rcif::Opcode::Mul;
    else if (op == "/") opcode = rcif::Opcode::Div;
    else if (op == "%") opcode = rcif::Opcode::Mod;
    else if (op == "&") opcode = rcif::Opcode::And;
    else if (op == "|") opcode = rcif::Opcode::Or;
    else if (op == "^") opcode = rcif::Opcode::Xor;
    else if (op == "<<") opcode = rcif::Opcode::Shl;
    else if (op == ">>") opcode = rcif::Opcode::Shr;
    else {
        return fail(expression->location,
                    "compound assignment operator '" + op_text +
                        "' is not supported by the M0 RCIF lowering pass");
    }

    // RC-EXP-04: pointer compound assignment (`p += n` / `p -= n`). The
    // offset is evaluated first, the pointer lvalue address chain exactly once,
    // and the element step is the physical pointee stride selected by the
    // pointer type. The stored pointer value is the assignment result.
    if (pointer_target) {
        if (op != "+" && op != "-") {
            return fail(expression->location,
                        "pointer compound assignment supports only += and -=");
        }
        std::int64_t stride = 0;
        if (!pointer_arithmetic_stride(target_type, expression->lhs->location,
                                       stride)) {
            return false;
        }
        TypePtr offset_type = expression->rhs->type;
        if (!offset_type || !is_integral_value_type(offset_type)) {
            return fail(expression->rhs->location,
                        "pointer compound assignment requires an integral "
                        "offset");
        }
        const std::uint64_t rhs_slot = local_count_;
        ++local_count_;
        if (!lower_expression(expression->rhs)) return false;
        if (!emit_temp_store(rhs_slot, offset_type)) return false;

        std::uint64_t address_slot = local_count_;
        ++local_count_;
        if (!emit_lvalue_address(expression->lhs)) return false;
        const TypePtr address_type = makePointer(target_type);
        if (!emit_temp_store(address_slot, address_type)) return false;
        const std::uint64_t target_type_id = value_type_id(target_type);
        if (failed_) return false;

        if (!emit_temp_load(address_slot, address_type)) return false;
        emit(rcif::Opcode::Load, target_type_id);
        if (!emit_temp_load(rhs_slot, offset_type)) return false;
        emit(op == "+" ? rcif::Opcode::Add : rcif::Opcode::Sub,
             target_type_id);
        if (failed_) return false;
        if (!emit_temp_load(address_slot, address_type)) return false;
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
        if (!value_used) return true;
        if (!emit_temp_load(address_slot, address_type)) return false;
        emit(rcif::Opcode::Load, target_type_id);
        return !failed_;
    }

    TypePtr rhs_type = expression->rhs->type;
    if (expression->rhs->kind == ExprKind::NullLiteral &&
        expression->rhs->null_value) {
        // `x += null` reaches the checker as a zero-valued RHS; null is never
        // a pointer. Treat the zero as a value of the target type.
        rhs_type = target_type;
    }
    if (!rhs_type) {
        return fail(expression->rhs->location,
                    "compound assignment right-hand expression has no resolved "
                    "type");
    }
    const TypePtr common = common_scalar_type(target_type, rhs_type);
    if (!common) {
        return fail(expression->location,
                    "compound assignment between " + describe_type(target_type) +
                        " and " + describe_type(rhs_type) +
                        " is not supported by the M0 RCIF lowering pass");
    }
    const bool common_floating = common->kind == TypeKind::Float ||
                                 common->kind == TypeKind::Double;
    if (common_floating && op != "+" && op != "-" && op != "*" &&
        op != "/") {
        return fail(expression->location,
                    "compound assignment operator '" + op_text +
                        "' is not supported for a floating common type in the "
                        "M0 RCIF lowering pass");
    }

    // Evaluate the RHS first and preserve its value in a hidden temp.
    const std::uint64_t rhs_slot = local_count_;
    ++local_count_;
    if (!lower_value_as(expression->rhs, rhs_type,
                        expression->rhs->location)) {
        return false;
    }
    if (!emit_temp_store(rhs_slot, rhs_type)) return false;

    // Evaluate the lvalue address chain exactly once and preserve the address.
    std::uint64_t address_slot = local_count_;
    ++local_count_;
    if (!emit_lvalue_address(expression->lhs)) return false;
    const TypePtr address_type = makePointer(target_type);
    if (!emit_temp_store(address_slot, address_type)) return false;

    const std::uint64_t target_type_id = value_type_id(target_type);
    if (failed_) return false;

    // old = *address; convert both operands to the binary common type.
    if (!emit_temp_load(address_slot, address_type)) return false;
    emit(rcif::Opcode::Load, target_type_id);
    if (!convert_to(target_type, common, expression->location)) return false;
    if (!emit_temp_load(rhs_slot, rhs_type)) return false;
    if (!convert_to(rhs_type, common, expression->location)) return false;
    if (!is_supported_scalar_type(common)) {
        return fail(expression->location,
                    "compound assignment has unsupported common type " +
                        describe_type(common));
    }
    emit(opcode, intern_scalar_type(common));
    if (failed_) return false;
    if (!convert_numeric_to_target(common, target_type,
                                   expression->location)) {
        return false;
    }

    // *address = result
    if (!emit_temp_load(address_slot, address_type)) return false;
    emit(rcif::Opcode::Store, 0);
    if (failed_) return false;
    if (!value_used) return true;

    // The value of the assignment is the stored value of the target type.
    if (!emit_temp_load(address_slot, address_type)) return false;
    emit(rcif::Opcode::Load, target_type_id);
    return !failed_;
}

bool Lowerer::lower_incdec(const ExprPtr& expression, bool value_used) {
    if (!expression->lhs) {
        return fail(expression->location,
                    "increment/decrement is missing its operand");
    }
    if (expression->op != "++" && expression->op != "--") {
        return fail(expression->location,
                    "unsupported increment/decrement operator '" +
                        expression->op + "'");
    }
    const TypePtr& target_type = expression->lhs->type;
    const bool pointer_target =
        target_type && target_type->kind == TypeKind::Pointer;
    if (!target_type ||
        (!is_numeric_operand_type(target_type) && !pointer_target)) {
        return fail(expression->lhs->location,
                    "increment/decrement operand has type " +
                        describe_type(target_type) +
                        "; the checker only permits a numeric or object "
                        "pointer lvalue");
    }
    if (target_type->is_const) {
        return fail(expression->lhs->location,
                    "increment/decrement of a const object is not supported");
    }
    // RC-EXP-04: pointer ++/-- moves by one physical element. The address is
    // evaluated once and preserved; the old pointer value is the postfix
    // result and the stored pointer value is the prefix result.
    if (pointer_target) {
        std::int64_t stride = 0;
        if (!pointer_arithmetic_stride(target_type, expression->lhs->location,
                                       stride)) {
            return false;
        }
        std::uint64_t address_slot = local_count_;
        ++local_count_;
        if (!emit_lvalue_address(expression->lhs)) return false;
        const TypePtr address_type = makePointer(target_type);
        if (!emit_temp_store(address_slot, address_type)) return false;
        const std::uint64_t target_type_id = value_type_id(target_type);
        if (failed_) return false;

        std::uint64_t old_slot = 0;
        const bool need_old = !expression->prefix && value_used;
        if (need_old) {
            old_slot = local_count_;
            ++local_count_;
            if (!emit_temp_load(address_slot, address_type)) return false;
            emit(rcif::Opcode::Load, target_type_id);
            if (!emit_temp_store(old_slot, target_type)) return false;
        }
        if (!emit_temp_load(address_slot, address_type)) return false;
        emit(rcif::Opcode::Load, target_type_id);
        if (!emit_numeric_one(makeScalar(TypeKind::Long),
                              expression->location)) {
            return false;
        }
        emit(expression->op == "++" ? rcif::Opcode::Add : rcif::Opcode::Sub,
             target_type_id);
        if (failed_) return false;
        if (!emit_temp_load(address_slot, address_type)) return false;
        emit(rcif::Opcode::Store, 0);
        if (failed_) return false;
        if (!value_used) return true;
        if (need_old) return emit_temp_load(old_slot, target_type);
        if (!emit_temp_load(address_slot, address_type)) return false;
        emit(rcif::Opcode::Load, target_type_id);
        return !failed_;
    }
    const TypePtr common = common_scalar_type(target_type, target_type);
    if (!common) {
        return fail(expression->location,
                    "increment/decrement of " + describe_type(target_type) +
                        " is not supported by the M0 RCIF lowering pass");
    }

    std::uint64_t address_slot = local_count_;
    ++local_count_;
    if (!emit_lvalue_address(expression->lhs)) return false;
    const TypePtr address_type = makePointer(target_type);
    if (!emit_temp_store(address_slot, address_type)) return false;
    const std::uint64_t target_type_id = value_type_id(target_type);
    if (failed_) return false;

    std::uint64_t old_slot = 0;
    const bool need_old = !expression->prefix && value_used;
    if (need_old) {
        old_slot = local_count_;
        ++local_count_;
        if (!emit_temp_load(address_slot, address_type)) return false;
        emit(rcif::Opcode::Load, target_type_id);
        if (!emit_temp_store(old_slot, target_type)) return false;
    }

    if (!emit_temp_load(address_slot, address_type)) return false;
    emit(rcif::Opcode::Load, target_type_id);
    if (!convert_to(target_type, common, expression->location)) return false;
    if (!emit_numeric_one(common, expression->location)) return false;
    emit(expression->op == "++" ? rcif::Opcode::Add : rcif::Opcode::Sub,
         intern_scalar_type(common));
    if (failed_) return false;
    if (!convert_numeric_to_target(common, target_type,
                                   expression->location)) {
        return false;
    }
    if (!emit_temp_load(address_slot, address_type)) return false;
    emit(rcif::Opcode::Store, 0);
    if (failed_) return false;
    if (!value_used) return true;

    if (need_old) {
        return emit_temp_load(old_slot, target_type);
    }
    // Prefix form yields the new value stored in the address.
    if (!emit_temp_load(address_slot, address_type)) return false;
    emit(rcif::Opcode::Load, target_type_id);
    return !failed_;
}

bool Lowerer::lower_sizeof(const ExprPtr& expression) {
    TypePtr operand_type =
        expression->target_type
            ? expression->target_type
            : (expression->lhs ? expression->lhs->type : nullptr);
    if (!operand_type) {
        return fail(expression->location,
                    "sizeof operand has no resolved type in the M0 RCIF lowering "
                    "pass");
    }
    // sizeof is compile-time: the operand expression is never lowered and no
    // side effect, temporary or constant for the operand is emitted.
    std::int64_t size = 0;
    if (!compute_sizeof_type(operand_type, expression->location, size)) {
        return false;
    }
    return emit_query_result_constant(expression, size, "sizeof");
}

bool Lowerer::lower_countof(const ExprPtr& expression) {
    TypePtr operand_type =
        expression->target_type
            ? expression->target_type
            : (expression->lhs ? expression->lhs->type : nullptr);
    if (!operand_type) {
        return fail(expression->location,
                    "countof operand has no resolved type in the M0 RCIF "
                    "lowering pass");
    }
    // countof is compile-time for every supported fixed form; the operand is
    // never lowered, so no side effect or string global is produced.
    std::int64_t count = 0;
    if (!compute_countof_type(operand_type, expression->location, count)) {
        return false;
    }
    return emit_query_result_constant(expression, count, "countof");
}

bool Lowerer::lower_alignof(const ExprPtr& expression) {
    TypePtr operand_type =
        expression->target_type
            ? expression->target_type
            : (expression->lhs ? expression->lhs->type : nullptr);
    if (!operand_type) {
        return fail(expression->location,
                    "alignof operand has no resolved type in the M0 RCIF "
                    "lowering pass");
    }
    // alignof is compile-time; the operand is never lowered.
    std::int64_t alignment = 1;
    if (!compute_alignof_type(operand_type, expression->location, alignment)) {
        return false;
    }
    return emit_query_result_constant(expression, alignment, "alignof");
}

bool Lowerer::emit_query_result_constant(const ExprPtr& expression,
                                         std::int64_t value,
                                         const char* query) {
    const TypePtr& result_type = expression->type;
    if (!result_type || !is_supported_scalar_type(result_type)) {
        return fail(expression->location,
                    std::string(query) + " has unsupported result type " +
                        describe_type(result_type));
    }
    std::uint64_t constant_id = 0;
    if (result_type->kind == TypeKind::Float ||
        result_type->kind == TypeKind::Double) {
        constant_id = intern_f64_constant(result_type,
                                          static_cast<double>(value));
    } else if (is_unsigned_capable(result_type->kind) &&
               result_type->is_unsigned) {
        constant_id = intern_u64_constant(
            result_type, static_cast<std::uint64_t>(value));
    } else {
        constant_id = intern_i64_constant(result_type,
                                          static_cast<std::int64_t>(value));
    }
    if (failed_) return false;
    emit(rcif::Opcode::Const, intern_scalar_type(result_type),
         {rcif::Operand::const_id(constant_id)});
    return !failed_;
}

bool Lowerer::lower_host_call(const ExprPtr& expression,
                              const HostFunction& host) {
    if (expression->args.size() > host.param_types.size()) {
        return fail(expression->location,
                    "call to host function '" + host.name +
                        "' has more arguments than host parameters");
    }
    std::uint64_t import_id = 0;
    if (!ensure_host_import(host, import_id)) return false;

    for (std::size_t i = 0; i < host.param_types.size(); ++i) {
        const bool present =
            i < expression->args.size() && expression->args[i] != nullptr &&
            !(i < expression->arg_present.size() &&
              expression->arg_present[i] == 0);
        if (!present) {
            return fail(expression->location,
                        "missing argument " + std::to_string(i + 1) +
                            " of host function '" + host.name +
                            "' (host functions have no default arguments in the "
                            "M0 RCIF lowering pass)");
        }
        const TypePtr& param = host.param_types[i];
        if (!param) {
            return fail(expression->args[i]->location,
                        "argument " + std::to_string(i + 1) +
                            " of host function '" + host.name +
                            "' has no parameter type");
        }
        if (param->kind == TypeKind::Reference) {
            TypePtr target;
            if (!validate_reference_type(
                    param, expression->args[i]->location,
                    "parameter " + std::to_string(i + 1) +
                        " of host function '" + host.name + "'",
                    target)) {
                return false;
            }
            if (param->is_rvalue) {
                if (!target) {
                    return fail(expression->args[i]->location,
                                "rvalue-reference argument " +
                                    std::to_string(i + 1) +
                                    " of host function '" + host.name +
                                    "' has no target type in the M0 RCIF "
                                    "lowering pass");
                }
                const std::uint64_t temp_slot = local_count_;
                ++local_count_;
                if (!lower_value_as(expression->args[i], target,
                                    expression->args[i]->location)) {
                    return false;
                }
                const std::uint64_t target_type_id = value_type_id(target);
                if (failed_) return false;
                const std::uint64_t pointer_type_id =
                    intern_pointer_type(target_type_id);
                if (failed_) return false;
                emit(rcif::Opcode::AddrLocal, pointer_type_id,
                     {rcif::Operand::immediate(temp_slot)});
                emit(rcif::Opcode::Store, 0);
                if (failed_) return false;
                emit(rcif::Opcode::AddrLocal, pointer_type_id,
                     {rcif::Operand::immediate(temp_slot)});
                if (failed_) return false;
                continue;
            }
            if (!emit_reference_address(expression->args[i], target,
                                        expression->args[i]->location)) {
                return false;
            }
            continue;
        }
        if (is_aggregate_value_type(expression->args[i]->type)) {
            return fail(expression->args[i]->location,
                        "aggregate values (struct or nominal array) cannot be "
                        "passed as host function arguments in the M0 RCIF "
                        "lowering pass (no aggregate host ABI)");
        }
        if (!lower_value_as(expression->args[i], param,
                            expression->args[i]->location)) {
            return false;
        }
    }

    std::uint64_t call_type_id = 0;
    if (host.return_type && host.return_type->kind != TypeKind::Void) {
        call_type_id = value_type_id(host.return_type);
        if (failed_) return false;
    }
    emit(rcif::Opcode::CallNative, call_type_id,
         {rcif::Operand::import_id(import_id)});
    return !failed_;
}

bool Lowerer::emit_function_value(const ExprPtr& name,
                                  const TypePtr& result_type) {
    if (!name || name->kind != ExprKind::Name || !name->function_ref) {
        return fail(name ? name->location : SourceLocation{},
                    "function value lowering requires a function name");
    }
    std::size_t entry_index = 0;
    if (!name->callee || name->callee->is_host) {
        // Host function values (M0 surface): the checker resolves `print` /
        // `&print` to a host FunctionInfo (callee is null). The wrapper
        // function synthesized by collect_host_value_wrappers() has the same
        // signature and a body that performs the usual direct CALL_NATIVE, so
        // LoadFunc obtains a real code address that works through D17, the
        // VM/JIT and AOT without a new import kind or opcode.
        const std::string host_name =
            name->resolved_name.empty() ? name->name : name->resolved_name;
        auto wrapper = host_value_wrapper_by_name_.find(host_name);
        if (wrapper == host_value_wrapper_by_name_.end()) {
            return fail(name->location,
                        "host function '" + name->name +
                            "' cannot be used as a function value or function "
                            "pointer in the M0 RCIF lowering subset; only a direct "
                            "named host call is supported");
        }
        entry_index = wrapper->second;
    } else {
        const std::string key = function_key(*name->callee);
        auto found = entry_index_by_key_.find(key);
        if (found == entry_index_by_key_.end()) {
            return fail(name->location,
                        "function '" + name->name +
                            "' cannot be used as a value because it has no definition "
                            "in this Program");
        }
        entry_index = found->second;
    }
    if (!result_type) {
        return fail(name->location,
                    "function value '" + name->name +
                        "' has no resolved result type in the M0 RCIF lowering "
                        "pass");
    }
    const bool function_value = result_type->kind == TypeKind::Function;
    const bool function_pointer = is_function_pointer_type(result_type);
    if (!function_value && !function_pointer) {
        return fail(name->location,
                    "function value '" + name->name + "' has unsupported result "
                    "type " + describe_type(result_type));
    }
    const std::uint64_t type_id = value_type_id(result_type);
    if (failed_) return false;
    const FunctionEntry& entry = entries_[entry_index];
    // LoadFunc's operand is the function's SymbolId. Its type_ref is the
    // function-value Function record for `f`, or the Pointer(Function) record
    // for `&f`; the pushed 8-byte value is the function/code address in both
    // cases.
    emit(rcif::Opcode::LoadFunc, type_id,
         {rcif::Operand::symbol_id(entry.symbol_id)});
    return !failed_;
}

bool Lowerer::lower_call(const ExprPtr& expression) {
    if (expression->method_call) {
        return lower_method_call(expression);
    }
    if (expression->indirect_call) {
        return lower_indirect_call(expression);
    }
    if (!expression->lhs || expression->lhs->kind != ExprKind::Name) {
        return fail(expression->location,
                    "only direct calls to named functions are supported by the M0 "
                    "RCIF lowering subset");
    }

    const std::string& name = expression->lhs->name;
    if (!expression->callee || expression->callee->is_host) {
        if (const HostFunction* host = find_host_call(name)) {
            return lower_host_call(expression, *host);
        }
        return fail(expression->location,
                    "call to '" + name +
                        "' does not resolve to a function defined in this Program "
                        "or to a host function passed to lower_to_rcif");
    }

    const std::string key = function_key(*expression->callee);
    auto found = entry_index_by_key_.find(key);
    if (found == entry_index_by_key_.end()) {
        return fail(expression->location,
                    "call to '" + name +
                        "' does not resolve to a function defined in this Program");
    }
    const FunctionEntry& entry = entries_[found->second];
    const FunctionDecl& callee = *expression->callee;
    if (expression->args.size() > callee.params.size()) {
        return fail(expression->location,
                    "call to '" + name + "' has more arguments than parameters");
    }

    for (std::size_t i = 0; i < callee.params.size(); ++i) {
        const bool present =
            i < expression->args.size() && expression->args[i] != nullptr &&
            !(i < expression->arg_present.size() && expression->arg_present[i] == 0);
        const Param& param = callee.params[i];
        const bool reference_param =
            param.type && param.type->kind == TypeKind::Reference;
        if (reference_param) {
            // A T& argument is passed as the lvalue's address. The checker has
            // already enforced lvalue binding and const rules; no value
            // conversion is performed. Rvalue references and defaults are
            // rejected explicitly even if a hand-built or newer checker
            // Program supplies them.
            TypePtr target;
            if (!validate_reference_type(
                    param.type, param.location,
                    "parameter " + std::to_string(i + 1) + " ('" + param.name +
                        "') of function '" + name + "'",
                    target)) {
                return false;
            }
            if (!present) {
                return fail(expression->location,
                            "argument " + std::to_string(i + 1) + " of '" + name +
                                "' is a reference parameter and cannot be omitted "
                                "(reference parameters have no default value in "
                                "the M0 RCIF lowering subset)");
            }
            if (param.type->is_rvalue) {
                // M1D-B2b: an rvalue-reference argument materializes (or, for
                // a class rvalue, directly addresses) the source object; a
                // move constructor steals from the real source temporary.
                if (!target) {
                    return fail(expression->args[i]->location,
                                "rvalue-reference argument " +
                                    std::to_string(i + 1) + " of '" + name +
                                    "' has no target type in the M0 RCIF "
                                    "lowering pass");
                }
                if (!emit_rvalue_reference_argument(
                        expression->args[i], target,
                        expression->args[i]->location)) {
                    return false;
                }
                continue;
            }
            // RC-EXP-06: a class/struct temporary (for example a chained
            // operator result) binds to a const lvalue-reference parameter by
            // materializing a temporary at the call site, exactly like the
            // rvalue-reference argument path above.
            if (!is_lvalue_expression(expression->args[i]) && target &&
                target->is_const) {
                const TypeClass target_class = classify_type(target);
                const TypeClass argument_class =
                    classify_type(expression->args[i]->type);
                if ((target_class == TypeClass::Struct ||
                     target_class == TypeClass::NominalStruct) &&
                    (argument_class == TypeClass::Struct ||
                     argument_class == TypeClass::NominalStruct)) {
                    if (!emit_rvalue_reference_argument(
                            expression->args[i], target,
                            expression->args[i]->location)) {
                        return false;
                    }
                    continue;
                }
            }
            if (!emit_reference_address(expression->args[i], target,
                                        expression->args[i]->location)) {
                return false;
            }
            continue;
        }
        if (present) {
            if (callee.params[i].type &&
                callee.params[i].type->kind == TypeKind::Class) {
                // M1D-B2b: copy-construct the by-value class argument into a
                // caller carrier using the checker-selected copy constructor
                // (or implicit memberwise copy), then pass the carrier value.
                if (!lower_class_argument(expression->args[i],
                                          callee.params[i].type,
                                          expression->args[i]->location)) {
                    return false;
                }
                continue;
            }
            if (callee.params[i].type &&
                callee.params[i].type->kind == TypeKind::Struct &&
                type_contains_class_value(callee.params[i].type)) {
                if (!lower_struct_argument(expression->args[i],
                                           callee.params[i].type,
                                           expression->args[i]->location)) {
                    return false;
                }
                continue;
            }
            if (classify_type(expression->args[i]->type) == TypeClass::Array &&
                (!callee.params[i].type ||
                 callee.params[i].type->kind != TypeKind::Pointer)) {
                return fail(expression->args[i]->location,
                            "plain array values cannot be passed as function "
                            "arguments in the M0 RCIF lowering pass (no array ABI; "
                            "only a nominal array has an aggregate value ABI)");
            }
            if (!lower_value_as(expression->args[i], callee.params[i].type,
                                expression->args[i]->location)) {
                return false;
            }
            continue;
        }

        ExprPtr default_value = callee.params[i].default_value;
        if (!default_value && i < entry.decl->params.size()) {
            default_value = entry.decl->params[i].default_value;
        }
        if (!default_value) {
            return fail(expression->location,
                        "missing argument " + std::to_string(i + 1) + " of '" +
                            name + "' has no default expression to lower");
        }
        if (callee.params[i].type &&
            callee.params[i].type->kind == TypeKind::Class) {
            if (!lower_class_argument(default_value, callee.params[i].type,
                                      default_value->location)) {
                return false;
            }
            continue;
        }
        if (callee.params[i].type &&
            callee.params[i].type->kind == TypeKind::Struct &&
            type_contains_class_value(callee.params[i].type)) {
            if (!lower_struct_argument(default_value, callee.params[i].type,
                                       default_value->location)) {
                return false;
            }
            continue;
        }
        if (classify_type(default_value->type) == TypeClass::Array &&
            (!callee.params[i].type ||
             callee.params[i].type->kind != TypeKind::Pointer)) {
            return fail(default_value->location,
                        "plain array values cannot be used as default function "
                        "arguments in the M0 RCIF lowering pass (no array ABI; "
                        "only a nominal array has an aggregate value ABI)");
        }
        if (!lower_value_as(default_value, callee.params[i].type,
                            default_value->location)) {
            return false;
        }
    }

    // An lvalue-reference return keeps the Reference record as the CALL
    // type_ref and pushes the target address. An rvalue-reference return is a
    // value return in M0: CALL's type_ref is the target value type and the
    // stack receives the target value. The Function signature still records
    // the RvalueReference return type.
    std::uint64_t call_type_id = 0;
    const TypePtr& entry_return = entry.decl->return_type;
    if (entry_return && entry_return->kind == TypeKind::Reference &&
        entry_return->is_rvalue) {
        const TypePtr& target = entry_return->element;
        if (!target) {
            return fail(expression->location,
                        "call to rvalue-reference-returning function '" + name +
                            "' has no resolved target type in the M0 RCIF "
                            "lowering pass");
        }
        call_type_id = value_type_id(target);
        if (failed_) return false;
    } else if (entry_return && entry_return->kind == TypeKind::Void) {
        call_type_id = 0;
    } else {
        call_type_id = entry.return_type_id;
    }
    emit(rcif::Opcode::Call, call_type_id,
         {rcif::Operand::symbol_id(entry.symbol_id)});
    return !failed_;
}

bool Lowerer::lower_indirect_call(const ExprPtr& expression) {
    if (!expression->lhs) {
        return fail(expression->location,
                    "indirect call has no function value/pointer operand");
    }
    TypePtr function_type = expression->lhs->type;
    if (function_type && function_type->kind == TypeKind::Pointer &&
        function_type->element &&
        function_type->element->kind == TypeKind::Function) {
        // Defensive: the checker rejects a direct call through a function
        // pointer (`fp(...)`), but a hand-built Program may still mark the
        // call indirect. The call then uses the pointee function type.
        function_type = function_type->element;
    }
    if (!function_type || function_type->kind != TypeKind::Function) {
        return fail(expression->location,
                    "indirect call target has type " +
                        describe_type(expression->lhs->type) +
                        ", which is not a function value or function pointer in "
                        "the M0 RCIF lowering subset");
    }
    const TypePtr& return_type = function_type->element;
    if (!return_type) {
        return fail(expression->location,
                    "indirect call target function type has no return type");
    }
    if (classify_type(return_type) == TypeClass::Array ||
        classify_type(return_type) == TypeClass::NominalStruct) {
        return fail(expression->location,
                    "indirect call returning " + describe_type(return_type) +
                        " is not supported by the M0 RCIF lowering subset (no "
                        "plain-array/nominal-struct ABI; a nominal array has an "
                        "aggregate value ABI)");
    }
    const std::vector<TypePtr>& params = function_type->params;
    if (expression->args.size() > params.size()) {
        return fail(expression->location,
                    "indirect call has more arguments than the function type "
                    "parameters");
    }

    // D17 CALL_INDIRECT stack convention: the function value/pointer is
    // evaluated first, then the arguments left to right, then CALL_INDIRECT
    // with an Immediate argc operand. This mirrors the existing stack-IR
    // convention (CALL carries a SymbolId and CALL_NATIVE an ImportId; argv
    // count is already an operand of those forms, so the indirect form uses
    // the same Immediate kind because it has no symbol id).
    if (!lower_expression(expression->lhs)) return false;

    for (std::size_t i = 0; i < params.size(); ++i) {
        const bool present =
            i < expression->args.size() && expression->args[i] != nullptr &&
            !(i < expression->arg_present.size() &&
              expression->arg_present[i] == 0);
        if (!present) {
            return fail(expression->location,
                        "argument " + std::to_string(i + 1) +
                            " is missing in a call through a function value or "
                            "pointer (function values require the full "
                            "argument list)");
        }
        const ExprPtr& argument = expression->args[i];
        const TypePtr& param = params[i];
        if (!param) {
            return fail(argument->location,
                        "indirect call parameter " + std::to_string(i + 1) +
                            " has no resolved type");
        }
        if (param->kind == TypeKind::Reference) {
            TypePtr target;
            if (!validate_reference_type(
                    param, argument->location,
                    "parameter " + std::to_string(i + 1) +
                        " of an indirect call",
                    target)) {
                return false;
            }
            if (param->is_rvalue) {
                if (!target) {
                    return fail(argument->location,
                                "rvalue-reference argument " +
                                    std::to_string(i + 1) +
                                    " of an indirect call has no target type");
                }
                if (!emit_rvalue_reference_argument(argument, target,
                                                    argument->location)) {
                    return false;
                }
                continue;
            }
            if (target && target->is_const && !is_lvalue_expression(argument)) {
                const TypeClass target_class = classify_type(target);
                const TypeClass argument_class = classify_type(argument->type);
                if ((target_class == TypeClass::Struct ||
                     target_class == TypeClass::NominalStruct) &&
                    (argument_class == TypeClass::Struct ||
                     argument_class == TypeClass::NominalStruct)) {
                    if (!emit_rvalue_reference_argument(argument, target,
                                                        argument->location)) {
                        return false;
                    }
                    continue;
                }
            }
            if (!emit_reference_address(argument, target,
                                        argument->location)) {
                return false;
            }
            continue;
        }
        if (param->kind == TypeKind::Class) {
            if (!lower_class_argument(argument, param, argument->location)) {
                return false;
            }
            continue;
        }
        if (param->kind == TypeKind::Struct &&
            type_contains_class_value(param)) {
            if (!lower_struct_argument(argument, param,
                                       argument->location)) {
                return false;
            }
            continue;
        }
        if (classify_type(param) == TypeClass::Array ||
            classify_type(param) == TypeClass::NominalStruct) {
            return fail(argument->location,
                        "parameter " + std::to_string(i + 1) +
                            " of an indirect call has type " +
                            describe_type(param) +
                            ", which has no ABI in the M0 RCIF lowering subset "
                            "(no plain-array/nominal-struct ABI; a nominal array "
                            "has an aggregate value ABI)");
        }
        if (!lower_value_as(argument, param, argument->location)) return false;
    }

    std::uint64_t call_type_id = 0;
    if (return_type->kind == TypeKind::Void) {
        call_type_id = 0;
    } else if (return_type->kind == TypeKind::Reference) {
        if (return_type->is_rvalue) {
            // Rvalue-reference values are returned by value in M0; the
            // Function type still records the RvalueReference return.
            const TypePtr& target = return_type->element;
            if (!target) {
                return fail(expression->location,
                            "indirect call returning an rvalue reference has no "
                            "target type");
            }
            call_type_id = value_type_id(target);
        } else {
            // An lvalue-reference return pushes the target address; type_ref
            // is the Reference record, exactly like a direct CALL.
            call_type_id = value_type_id(return_type);
        }
    } else {
        call_type_id = value_type_id(return_type);
    }
    if (failed_) return false;
    emit(rcif::Opcode::CallIndirect, call_type_id,
         {rcif::Operand::immediate(static_cast<std::uint64_t>(params.size()))});
    return !failed_;
}

bool Lowerer::same_value_type(const TypePtr& a, const TypePtr& b) const {
    if (!a || !b) return false;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case TypeKind::Bool:
    case TypeKind::Void:
        return true;
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
    case TypeKind::Float:
    case TypeKind::Double:
        return a->is_unsigned == b->is_unsigned;
    case TypeKind::Enum:
    case TypeKind::Nominal:
    case TypeKind::Struct:
    case TypeKind::Class:
        return a->name == b->name;
    case TypeKind::Function:
        // Function values are identified by their signature (the same
        // relation as the checker's same_type/same_signature_type).
        return same_signature_type(a, b);
    case TypeKind::Pointer:
        // Const on the pointee is part of the pointer's value type; the
        // pointer node's own const flag is object constness, not a value type
        // difference (this mirrors Checker::same_type).
        return a->element && b->element &&
               a->element->is_const == b->element->is_const &&
               same_value_type(a->element, b->element);
    case TypeKind::Array:
        return a->array_size == b->array_size &&
               same_value_type(a->element, b->element);
    default:
        return false;
    }
}

bool Lowerer::pointer_implicitly_convertible(const TypePtr& from,
                                             const TypePtr& to) const {
    if (!from || !to || from->kind != TypeKind::Pointer ||
        to->kind != TypeKind::Pointer || !from->element || !to->element) {
        return false;
    }
    if (from->element->kind == TypeKind::Function ||
        to->element->kind == TypeKind::Function) {
        return false;
    }
    if (to->element->kind == TypeKind::Void) {
        // T* -> void* (and T* -> const void*, although const void is rejected
        // by the checker). A const T* drops const and is not allowed.
        return !from->element->is_const && !to->element->is_const;
    }
    if (from->element->kind == TypeKind::Class &&
        to->element->kind == TypeKind::Class) {
        // M1D-A derived-to-base class pointer conversion. The base subobject is
        // at offset 0; const may be added but never dropped. A class path is
        // checked in both the same-class (const add) and derived-base cases.
        if (from->element->is_const && !to->element->is_const) return false;
        if (from->element->name == to->element->name) return true;
        return class_derives_from(from->element->name, to->element->name);
    }
    // T* -> const T* adds const. Dropping const or changing the pointee type
    // is not an implicit conversion.
    if (from->element->is_const) return false;
    if (!to->element->is_const) return false;
    return same_value_type(from->element, to->element);
}

bool Lowerer::convert_to(const TypePtr& from, const TypePtr& to,
                         const SourceLocation& location) {
    if (!from || !to) {
        return fail(location,
                    "cannot lower a value with a missing type in the M0 RCIF "
                    "lowering pass");
    }
    const TypeClass from_class = classify_type(from);
    const TypeClass to_class = classify_type(to);
    if (from_class == TypeClass::Unsupported ||
        to_class == TypeClass::Unsupported) {
        return fail(location,
                    "conversion from " + describe_type(from) + " to " +
                        describe_type(to) +
                        " is not supported by the M0 RCIF lowering subset");
    }
    if (same_value_type(from, to)) {
        // Named aggregate const variants have distinct TYPES records (the
        // const flag lives on the record). D17's aggregate STORE/CALL/RET
        // requires the source and target type ids to agree, so a same-value
        // copy between `const S`/`S` (or `const Buf`/`Buf`) needs the no-op
        // same-size aggregate CAST to the target record.
        const bool named_aggregate = from_class == TypeClass::Struct ||
                                     from_class == TypeClass::NominalStruct ||
                                     from_class == TypeClass::NominalArray;
        if (named_aggregate && from->is_const != to->is_const) {
            const std::uint64_t target_type_id = value_type_id(to);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, target_type_id);
            return !failed_;
        }
        return true;
    }

    if (from_class == TypeClass::Pointer || to_class == TypeClass::Pointer) {
        if (to_class != TypeClass::Pointer || from_class != TypeClass::Pointer) {
            return fail(location,
                        "implicit conversion from " + describe_type(from) + " to " +
                            describe_type(to) +
                            " is not supported by the M0 RCIF lowering subset");
        }
        // T* -> const T* and T* -> void* are the only implicit pointer
        // conversions the checker permits. The conversion is an 8-byte no-op;
        // CAST records the target pointer type record.
        if (!pointer_implicitly_convertible(from, to)) {
            return fail(location,
                        "implicit conversion from " + describe_type(from) + " to " +
                            describe_type(to) +
                            " is not supported by the M0 RCIF lowering subset");
        }
        const std::uint64_t target_type_id = value_type_id(to);
        if (failed_) return false;
        emit(rcif::Opcode::Cast, target_type_id);
        return !failed_;
    }

    if (to_class == TypeClass::Function ||
        to_class == TypeClass::NominalPointer) {
        // Function values and nominal function-pointer types only convert to
        // themselves (handled by same_value_type above); M0 has no implicit
        // conversion into or out of them.
        return fail(location,
                    "conversion from " + describe_type(from) + " to " +
                        describe_type(to) +
                        " is not supported by the M0 RCIF lowering subset");
    }

    if (from_class == TypeClass::Array ||
        from_class == TypeClass::NominalArray ||
        to_class == TypeClass::Array ||
        to_class == TypeClass::NominalArray) {
        // There are no whole-array values in this pass: arrays only convert to
        // an identical array type (handled above) and are never cast or copied
        // as values.
        return fail(location,
                    "conversion from " + describe_type(from) + " to " +
                        describe_type(to) +
                        " is not supported (whole-array values are not part of the "
                        "M0 RCIF lowering subset)");
    }

    if (to_class == TypeClass::Struct || to_class == TypeClass::NominalStruct ||
        to_class == TypeClass::Enum || to_class == TypeClass::NominalScalar) {
        // Named and aggregate types only convert to themselves (handled above);
        // this pass has no implicit conversion to or from them.
        return fail(location,
                    "conversion from " + describe_type(from) + " to " +
                        describe_type(to) +
                        " is not supported by the M0 RCIF lowering subset");
    }

    // Scalar target.
    if (from_class == TypeClass::Scalar) {
        if (same_value_type(from, to)) return true;
        const std::uint64_t target_type_id = intern_scalar_type(to);
        if (failed_) return false;
        emit(rcif::Opcode::Cast, target_type_id);
        return !failed_;
    }
    if (from_class == TypeClass::Enum) {
        // Mirror Checker::can_implicit: an enum degrades implicitly to int,
        // long, float and double, but not to bool, char or short.
        if (to->kind == TypeKind::Int || to->kind == TypeKind::Long ||
            to->kind == TypeKind::Float || to->kind == TypeKind::Double) {
            const std::uint64_t target_type_id = intern_scalar_type(to);
            if (failed_) return false;
            emit(rcif::Opcode::Cast, target_type_id);
            return !failed_;
        }
        return fail(location,
                    "implicit conversion from " + describe_type(from) + " to " +
                        describe_type(to) +
                        " is not supported by the M0 RCIF lowering subset");
    }
    return fail(location,
                "conversion from " + describe_type(from) + " to " +
                    describe_type(to) +
                    " is not supported by the M0 RCIF lowering subset");
}

} // namespace

bool lower_to_rcif(const Program& program, const HostTable& hosts,
                   format::rcif::RcifFile& out, Diagnostics& diagnostics) {
    out = format::rcif::RcifFile{};

    // Virtual single-inheritance classes lower through the materialized
    // vptr/vtable/typeinfo surface: per-class vtable globals, typeinfo
    // descriptor globals and hidden thunk functions. Virtual calls and virtual
    // destructor deletion dispatch through CALL_INDIRECT; no class-id
    // dispatcher remains.
    try {
        Lowerer lowerer(program, hosts, diagnostics);
        if (!lowerer.run()) return false;
        out = lowerer.file();
        return true;
    } catch (const format::rcif::Error& error) {
        // A format-level rejection means this lowering could not produce a
        // valid RCIF1 image. Keep the API contract: false plus a stable
        // diagnostic, never a partial file.
        diagnostics.error(kLowerUnsupportedCode, SourceLocation{},
                          std::string("RCIF1 lowering failed: ") + error.what());
        out = format::rcif::RcifFile{};
        return false;
    }
}

} // namespace rc
