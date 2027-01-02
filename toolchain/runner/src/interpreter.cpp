#include "rc/runner/interpreter.hpp"

#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rc {

namespace {

enum class ValueKind {
    Void,
    Bool,
    Int,
    Float,
    Pointer,
    Reference,
    Array,
    Struct,
    Class,
    Null,
    Function,
};

struct Cell;
struct ArrayStorage;

struct Value {
    TypePtr type;
    ValueKind kind = ValueKind::Void;
    int64_t integer = 0;
    double floating = 0.0;
    std::shared_ptr<Cell> cell;
    std::shared_ptr<ArrayStorage> array;
    int64_t index = 0;
    // RC-EXP-04: byte offset of a pointer value from its base cell/array.
    // Pointer arithmetic adds count * physical pointee size here; array-based
    // pointers normalize the offset into index + remainder so ordinary array
    // indexing keeps working for every stride-equal-element case.
    int64_t byte_offset = 0;
    std::vector<std::shared_ptr<Cell>> fields;
    // Function values: the selected callee (null for host functions) and the
    // resolved function name used for host dispatch and diagnostics.
    FunctionDeclPtr function;
    std::string function_name;
};

struct Cell {
    Value value;
    // M1D-B2a heap lifetime. A heap object cell is created by `new`, owns its
    // field cells, and is released by `delete`; `heap` distinguishes it from a
    // local/global cell (which must not be deleted), and `alive` detects a
    // double delete. Ordinary cells leave both flags at their defaults.
    bool heap = false;
    bool alive = true;
};

struct ArrayStorage {
    std::vector<std::shared_ptr<Cell>> elements;
    // RC-EXP-04: the physical byte stride of one element. For class elements
    // this includes the hidden class-id field, matching the D17 class record
    // used by the VM/JIT/AOT; arrays of structs with virtual class fields use
    // the same physical layout.
    int64_t element_size = 0;
    // M1D-B2b: for an array created by `new T[n]`, the heap container cell that
    // owns this storage. Element addresses (&p[0]) carry the storage; delete
    // uses this back-link to recognize the allocation start (index 0) while
    // interior element addresses still fail E_RUNTIME_BAD_DELETE.
    std::weak_ptr<Cell> heap_owner;
};

struct LValue {
    std::shared_ptr<Cell> cell;
    std::shared_ptr<ArrayStorage> array;
    int64_t index = 0;
};

// M1D-B2b: a fixed-size array whose elements are class objects. Inside a
// class or struct, such arrays are stored as class-array fields; each element
// cell is a nested class object constructed/destroyed independently.
bool is_class_object_array_type(const TypePtr& type) {
    return type && type->kind == TypeKind::Array && type->element &&
           type->element->kind == TypeKind::Class;
}

// RC-TYP-02: the pointer type produced by decaying a plain fixed array
// (`T[N]` -> `T*`). A const array decays to a pointer to const T. Nominal
// arrays are aggregate value types and do not decay.
TypePtr decayed_array_pointer_type(TypePtr type) {
    if (!type || type->kind != TypeKind::Array || !type->element) return type;
    TypePtr element = type->element;
    if (type->is_const && !element->is_const) {
        element = std::make_shared<Type>(*element);
        element->is_const = true;
    }
    return makePointer(element);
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

// M15: canonical object address for pointer equality. The interpreter stores
// an object pointer either as the address of a Cell (&x, &s, &a) or as an
// array storage plus element index (&a[i], &p[i]). Casts keep the stored form
// and only change the pointer type, so equality must compare what the pointer
// denotes rather than how it was formed. An aggregate cell has the same
// address as its first element/member (C object-address semantics), so follow
// address-zero subobjects until a non-aggregate cell is reached. Only the M0
// aggregate kinds (Array/Struct) are unwrapped: M1 class objects have their
// own layout (a virtual class may place a vtable slot at offset zero), so
// class pointers stay cell-identical here. Function pointer cells hold a
// Function value and stop there; null pointers have no target. This helper
// does not affect pointer arithmetic, storage or ABI.
const Cell* canonical_pointer_target(const Value& pointer) {
    const Cell* cell = nullptr;
    if (pointer.array) {
        if (pointer.index < 0 ||
            static_cast<std::size_t>(pointer.index) >= pointer.array->elements.size()) {
            return nullptr;
        }
        cell = pointer.array->elements[static_cast<std::size_t>(pointer.index)].get();
    } else if (pointer.cell) {
        cell = pointer.cell.get();
    } else {
        return nullptr;
    }
    // Aggregate nesting is bounded by the type system; the guard only keeps
    // malformed in-memory graphs from looping forever.
    for (int guard = 0; cell != nullptr && guard < 1024; ++guard) {
        if (cell->value.kind == ValueKind::Array && cell->value.array &&
            !cell->value.array->elements.empty()) {
            cell = cell->value.array->elements[0].get();
            continue;
        }
        if (cell->value.kind == ValueKind::Struct && !cell->value.fields.empty()) {
            cell = cell->value.fields[0].get();
            continue;
        }
        break;
    }
    return cell;
}

struct RuntimeFailure {
    std::string code;
    std::string message;
};

struct ReturnSignal {
    Value value;
};

struct BreakSignal {};
struct ContinueSignal {};

struct ExitSignal {
    int code = 0;
};

int64_t integer_bits(TypePtr type) {
    if (!type) return 0;
    switch (type->kind) {
    case TypeKind::Bool: return 1;
    case TypeKind::Char: return 8;
    case TypeKind::Short: return 16;
    case TypeKind::Int: return 32;
    case TypeKind::Long: return 64;
    case TypeKind::Enum: return 32;
    default: return 0;
    }
}

bool is_floating(TypePtr type) {
    return type && (type->kind == TypeKind::Float || type->kind == TypeKind::Double);
}

bool is_integer(TypePtr type) {
    return type && (type->kind == TypeKind::Char || type->kind == TypeKind::Short ||
                    type->kind == TypeKind::Int || type->kind == TypeKind::Long ||
                    type->kind == TypeKind::Enum);
}

bool is_numeric(TypePtr type) {
    return is_integer(type) || is_floating(type);
}

bool is_bool(TypePtr type) {
    return type && type->kind == TypeKind::Bool;
}

bool is_pointer(TypePtr type) {
    return type && type->kind == TypeKind::Pointer;
}

bool is_struct(TypePtr type) {
    return type && type->kind == TypeKind::Struct;
}

bool is_array(TypePtr type) {
    return type && type->kind == TypeKind::Array;
}

// For a nominal whose base chain ends at a fixed array, returns that backing
// array type; otherwise nullptr.
TypePtr nominal_array_base(TypePtr type) {
    if (!type || type->kind != TypeKind::Nominal) return nullptr;
    int guard = 0;
    while (type && type->kind == TypeKind::Nominal) {
        if (++guard > 64) return nullptr;
        type = type->element;
    }
    return (type && type->kind == TypeKind::Array) ? type : nullptr;
}

// A pointer whose pointee is an array value type (a plain array or a nominal
// over an array) keeps its pointee as the aggregate value. A pointer to any
// other type that happens to point at an aggregate cell (e.g. `(int*)&buf`)
// indexes the aggregate's array storage element-wise in the AST interpreter.
bool pointer_element_is_array_value(TypePtr pointer_type) {
    if (!pointer_type || pointer_type->kind != TypeKind::Pointer ||
        !pointer_type->element) {
        return false;
    }
    TypePtr element = pointer_type->element;
    return element->kind == TypeKind::Array ||
           (element->kind == TypeKind::Nominal &&
            nominal_array_base(element) != nullptr);
}

bool same_type(TypePtr a, TypePtr b) {
    if (!a || !b) return false;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case TypeKind::Function:
        if (!same_type(a->element, b->element)) return false;
        if (a->params.size() != b->params.size()) return false;
        for (std::size_t i = 0; i < a->params.size(); ++i) {
            if (!same_type(a->params[i], b->params[i])) return false;
        }
        return true;
    case TypeKind::Pointer:
        return same_type(a->element, b->element);
    case TypeKind::Reference:
        return a->is_rvalue == b->is_rvalue && same_type(a->element, b->element);
    case TypeKind::Array:
        return a->array_size == b->array_size && same_type(a->element, b->element);
    case TypeKind::Struct:
    case TypeKind::Enum:
    case TypeKind::Class:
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
    }
    return false;
}

int64_t signed_minimum(TypePtr type) {
    const int64_t bits = integer_bits(type);
    if (bits <= 0 || bits >= 64) return std::numeric_limits<int64_t>::min();
    return -(int64_t{1} << (bits - 1));
}

int64_t truncate_integer(int64_t value, TypePtr type) {
    if (!type) return value;
    const int64_t bits = integer_bits(type);
    if (bits <= 0) return value;
    if (bits >= 64) return value;
    const uint64_t mask = (uint64_t{1} << bits) - 1;
    const uint64_t masked = static_cast<uint64_t>(value) & mask;
    if (type->is_unsigned || bits == 64) {
        return static_cast<int64_t>(masked);
    }
    const uint64_t sign = uint64_t{1} << (bits - 1);
    if (masked & sign) {
        return static_cast<int64_t>(masked | ~mask);
    }
    return static_cast<int64_t>(masked);
}

uint64_t as_unsigned_bits(int64_t value) {
    return static_cast<uint64_t>(value);
}

int64_t promote_value(int64_t value, TypePtr type) {
    return truncate_integer(value, type);
}

TypePtr promote_type(TypePtr type) {
    if (!type) return type;
    if (type->kind == TypeKind::Char || type->kind == TypeKind::Short ||
        type->kind == TypeKind::Enum) {
        return makeScalar(TypeKind::Int);
    }
    return type;
}

TypePtr common_type(TypePtr a, TypePtr b) {
    if (!is_numeric(a) || !is_numeric(b)) return nullptr;
    if (a->kind == TypeKind::Double || b->kind == TypeKind::Double) {
        return makeScalar(TypeKind::Double);
    }
    if (a->kind == TypeKind::Float || b->kind == TypeKind::Float) {
        return makeScalar(TypeKind::Float);
    }
    a = promote_type(a);
    b = promote_type(b);
    if (!a || !b) return nullptr;
    if (a->is_unsigned == b->is_unsigned) {
        return integer_bits(a) >= integer_bits(b) ? a : b;
    }
    TypePtr unsigned_type = a->is_unsigned ? a : b;
    TypePtr signed_type = a->is_unsigned ? b : a;
    if (integer_bits(unsigned_type) >= integer_bits(signed_type)) {
        return unsigned_type;
    }
    return signed_type;
}

std::string type_name(TypePtr type) {
    if (!type) return "<unknown>";
    switch (type->kind) {
    case TypeKind::Void: return "void";
    case TypeKind::Bool: return "bool";
    case TypeKind::Char: return type->is_unsigned ? "unsigned char" : "char";
    case TypeKind::Short: return type->is_unsigned ? "unsigned short" : "short";
    case TypeKind::Int: return type->is_unsigned ? "unsigned int" : "int";
    case TypeKind::Long: return type->is_unsigned ? "unsigned long" : "long";
    case TypeKind::Float: return "float";
    case TypeKind::Double: return "double";
    case TypeKind::Function: {
        std::string text = type_name(type->element) + "(";
        for (std::size_t i = 0; i < type->params.size(); ++i) {
            if (i > 0) text += ", ";
            text += type_name(type->params[i]);
        }
        text += ")";
        return text;
    }
    case TypeKind::Pointer: return type_name(type->element) + "*";
    case TypeKind::Reference:
        return type_name(type->element) + (type->is_rvalue ? "&&" : "&");
    case TypeKind::Array: {
        std::string count = type->array_size < 0 ? "" : std::to_string(type->array_size);
        return type_name(type->element) + "[" + count + "]";
    }
    case TypeKind::Struct: return "struct " + type->name;
    case TypeKind::Enum: return "enum " + type->name;
    case TypeKind::Class: return "class " + type->name;
    case TypeKind::Named: return type->name;
    case TypeKind::Nominal: return type->name;
    case TypeKind::Auto: return "auto";
    case TypeKind::Null: return "nullptr";
    }
    return "<unknown>";
}

} // namespace

struct Interpreter::Impl {
    explicit Impl(const Program& program, HostTable hosts, PrintCallback print)
        : program_(program), hosts_(std::move(hosts)), print_(std::move(print)) {}

    const Program& program_;
    HostTable hosts_;
    PrintCallback print_;

    std::unordered_map<std::string, StructDeclPtr> structs_;
    std::unordered_map<std::string, ClassDeclPtr> classes_;
    std::unordered_map<std::string, EnumDeclPtr> enums_;
    std::unordered_map<std::string, std::pair<EnumDeclPtr, int64_t>> enum_constants_;
    FunctionDeclPtr main_function_;
    std::vector<VariableDeclPtr> globals_order_;
    std::unordered_map<std::string, std::shared_ptr<Cell>> globals_;
    std::vector<std::unordered_map<std::string, std::shared_ptr<Cell>>> scopes_;

    struct DestructionEntry {
        std::shared_ptr<Cell> object;
        // Most-derived destructor first, then each base destructor.
        std::vector<FunctionDeclPtr> destructors;
        std::string class_name;
        // M1D-B2b: struct/array-of-struct object whose class-typed subobjects
        // are destroyed recursively instead of a single class chain.
        TypePtr value_type;
    };
    struct ConstructionContext {
        const Cell* object = nullptr;
        std::string class_name;
    };
    // Active constructor/destructor bodies: virtual calls on that object
    // dispatch as the class whose constructor/destructor is running.
    std::vector<ConstructionContext> construction_;
    // Aligned with scopes_: class objects whose destructor must run when the
    // scope exits normally.
    std::vector<std::vector<DestructionEntry>> destruction_scopes_;
    // M1D-B2b module teardown: class-object globals with a destructor chain,
    // in construction (global declaration) order. They run in reverse order
    // only when the program ends normally; explicit exit and runtime errors
    // never reach the teardown. The vector is emptied when teardown starts so
    // a destructor's own exit/error cannot lead to a second run.
    std::vector<DestructionEntry> global_destruction_entries_;
    // Canonical cells for function pointers so that &f compares equal to &f.
    std::unordered_map<const FunctionDecl*, std::shared_ptr<Cell>> function_pointer_cells_;
    std::unordered_map<std::string, std::shared_ptr<Cell>> host_pointer_cells_;
    // M1E: static storage for string literals, one cell per literal
    // expression. The literal object is read-only (the checker rejects
    // writes) and keeps its identity across evaluations, so a function that
    // returns "..." always yields the same address.
    std::unordered_map<const Expr*, std::shared_ptr<Cell>> string_literal_cells_;

    int call_depth_ = 0;
    std::size_t steps_ = 0;
    TypePtr current_return_type_;

    static constexpr int kMaxCallDepth = 1024;
    static constexpr std::size_t kMaxSteps = 10000000;

    [[noreturn]] void fail(const std::string& code, const std::string& message) const {
        throw RuntimeFailure{code, message};
    }

    void step() {
        if (++steps_ > kMaxSteps) {
            fail("E_RUNTIME_STEP_LIMIT", "execution step limit exceeded");
        }
    }

    int64_t size_of(TypePtr type) const {
        if (!type) return 1;
        switch (type->kind) {
        case TypeKind::Void: return 0;
        case TypeKind::Bool:
        case TypeKind::Char: return 1;
        case TypeKind::Short: return 2;
        case TypeKind::Int:
        case TypeKind::Float:
        case TypeKind::Enum: return 4;
        case TypeKind::Long:
        case TypeKind::Double:
        case TypeKind::Pointer:
        case TypeKind::Function: return 8;
        case TypeKind::Array:
            if (type->array_size < 0) return 0;
            return type->array_size * size_of(type->element);
        case TypeKind::Struct: {
            auto it = structs_.find(type->name);
            return it == structs_.end() ? 0 : it->second->size;
        }
        case TypeKind::Class: {
            auto it = classes_.find(type->name);
            return it == classes_.end() ? 0 : it->second->size;
        }
        case TypeKind::Reference: return 8;
        case TypeKind::Named:
            return 0;
        case TypeKind::Nominal:
            return type->element ? size_of(type->element) : 0;
        case TypeKind::Null: return 0;
        }
        return 0;
    }

    // RC-EXP-04: pointer arithmetic uses the physical D17 record sizes. A
    // polymorphic class record carries an 8-byte hidden class-id field at
    // offset 0; a struct that contains such a class (directly or through a
    // fixed array) grows accordingly. The checker's sizeof stays logical and
    // keeps its own parity rule; these helpers are used only for pointer
    // strides and the storage stride of class/struct array elements.
    static int64_t align_to_value(int64_t value, int64_t alignment) {
        if (alignment <= 1) return value;
        const int64_t remainder = value % alignment;
        return remainder == 0 ? value : value + (alignment - remainder);
    }
    bool class_decl_has_virtual_surface(const ClassDecl& cls) const {
        if (cls.is_abstract) return true;
        for (const FunctionDeclPtr& method : cls.methods) {
            if (!method) continue;
            if (method->is_virtual || method->is_override ||
                method->is_final || method->is_pure) {
                return true;
            }
        }
        for (const FunctionDeclPtr& ctor : cls.ctors) {
            if (!ctor) continue;
            if (ctor->is_virtual || ctor->is_override ||
                ctor->is_final || ctor->is_pure) {
                return true;
            }
        }
        return cls.dtor && (cls.dtor->is_virtual || cls.dtor->is_override ||
                            cls.dtor->is_final || cls.dtor->is_pure);
    }
    std::string class_hierarchy_root(const std::string& name) const {
        std::string current = name;
        for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
            auto it = classes_.find(current);
            if (it == classes_.end() || !it->second) break;
            if (!it->second->has_base || it->second->base_name.empty()) {
                return current;
            }
            current = it->second->base_name;
        }
        return current;
    }
    bool class_has_virtual_layout(const std::string& name) const {
        const std::string root = class_hierarchy_root(name);
        for (const auto& entry : classes_) {
            if (!entry.second) continue;
            if (class_hierarchy_root(entry.first) != root) continue;
            if (class_decl_has_virtual_surface(*entry.second)) return true;
        }
        return false;
    }
    int64_t physical_size_of(TypePtr type) const;
    int64_t physical_align_of(TypePtr type) const;
    // The checker-visible alignment of a type (the logical layout used by
    // sizeof). Pointer strides need it to reproduce the synthetic padding the
    // D17 class record inserts to preserve the checker's field offsets.
    int64_t logical_align_of(TypePtr type) const;

    int64_t pointer_stride(const TypePtr& pointer_type) const;
    struct PointerLocation {
        // 0 = null/unknown, 1 = cell, 2 = array storage.
        int kind = 0;
        const void* base = nullptr;
        int64_t offset = 0;
    };
    PointerLocation pointer_location(const Value& pointer) const;
    bool pointer_is_null_value(const Value& pointer) const;
    bool pointer_is_unoffset(const Value& pointer) const;
    bool pointers_equal(const Value& left, const Value& right) const;
    int compare_pointers(const Value& left, const Value& right) const;
    Value offset_pointer(const Value& pointer, int64_t count,
                         const TypePtr& result_type) const;
    int64_t pointer_difference(const Value& left, const Value& right) const;

    Value default_value(TypePtr type);
    Value clone(const Value& value);
    // M1D-B2b: cell for an rvalue-reference argument. A class rvalue binds the
    // caller temporary itself (its field cells are shared, so a move
    // constructor steals from the real object); scalar/struct rvalues keep the
    // M0 materialized-copy binding.
    std::shared_ptr<Cell> rvalue_argument_cell(const Value& value,
                                               const TypePtr& target);
    Value make_int(TypePtr type, int64_t value) const;
    Value make_bool(bool value) const;
    Value make_float(TypePtr type, double value) const;
    Value make_pointer_to(TypePtr type, std::shared_ptr<Cell> cell) const;
    Value make_pointer_to_element(TypePtr type, std::shared_ptr<ArrayStorage> array, int64_t index) const;
    Value make_null(TypePtr type) const;
    Value make_function_value(TypePtr type, FunctionDeclPtr decl, const std::string& name) const;
    std::shared_ptr<Cell> function_pointer_cell(const Value& function);

    std::shared_ptr<Cell> make_cell(Value value) const {
        auto cell = std::make_shared<Cell>();
        cell->value = std::move(value);
        return cell;
    }

    Value read_cell(const std::shared_ptr<Cell>& cell) const {
        if (!cell) fail("E_RUNTIME_NULL", "attempt to read a null cell");
        return cell->value;
    }

    void write_cell(const std::shared_ptr<Cell>& cell, Value value) const {
        if (!cell) fail("E_RUNTIME_NULL", "attempt to write a null cell");
        cell->value = std::move(value);
    }

    std::shared_ptr<Cell> dereference(const Value& pointer) const {
        if (pointer.kind != ValueKind::Pointer || pointer.type == nullptr) {
            fail("E_RUNTIME_DEREF", "dereference of a non-pointer value");
        }
        if (pointer.array) {
            // A pointer into an array element may be dereferenced only at an
            // element boundary; a byte offset inside an element is not an
            // element address in the interpreter's cell model.
            if (pointer.byte_offset != 0) {
                fail("E_RUNTIME_BOUNDS",
                     "pointer dereference is not at an element boundary");
            }
            if (pointer.index < 0 ||
                static_cast<std::size_t>(pointer.index) >= pointer.array->elements.size()) {
                fail("E_RUNTIME_BOUNDS", "pointer dereference out of bounds");
            }
            return pointer.array->elements[static_cast<std::size_t>(pointer.index)];
        }
        if (pointer.cell) {
            // A pointer cast into an aggregate cell (for example
            // `(int*)&nominal_array` or `(int*)&plain_array`) dereferences the
            // aggregate's first array element. A pointer whose declared
            // pointee is itself an array value keeps the whole aggregate cell.
            if (pointer_element_is_array_value(pointer.type)) {
                if (pointer.byte_offset != 0) {
                    fail("E_RUNTIME_BOUNDS",
                         "pointer-to-array dereference is outside the object");
                }
                return pointer.cell;
            }
            if (pointer.cell->value.kind == ValueKind::Array &&
                pointer.cell->value.array) {
                const int64_t element_size =
                    pointer.cell->value.array->element_size > 0
                        ? pointer.cell->value.array->element_size
                        : pointer_stride(pointer.type);
                if (element_size <= 0 ||
                    pointer.byte_offset % element_size != 0) {
                    fail("E_RUNTIME_BOUNDS",
                         "pointer dereference is not at an element boundary");
                }
                const int64_t element_index = pointer.byte_offset / element_size;
                if (element_index < 0 ||
                    static_cast<std::size_t>(element_index) >=
                        pointer.cell->value.array->elements.size()) {
                    fail("E_RUNTIME_BOUNDS", "pointer dereference out of bounds");
                }
                return pointer.cell->value.array->elements
                    [static_cast<std::size_t>(element_index)];
            }
            if (pointer.byte_offset != 0) {
                fail("E_RUNTIME_BOUNDS",
                     "pointer dereference is outside the addressed object");
            }
            return pointer.cell;
        }
        fail("E_RUNTIME_NULL", "null pointer dereference");
    }

    Value convert(Value value, TypePtr to);
    bool struct_derives_from(const std::string& derived,
                             const std::string& base) const;
    // RC-TYP-02: in-place array-to-pointer decay for an operand value. Kept
    // out of eval_binary's frame so the recursive interpreter's stack use
    // stays unchanged for non-array programs.
    void decay_array_operand(Value& value);
    // RC-TYP-02: convert an array-valued ternary branch to the checker's
    // pointer result type. Out-of-line so eval's stack frame stays at its
    // pre-decay size for the recursive interpreter.
    void decay_array_result(Value& value, const TypePtr& target);
    Value init_value(TypePtr type, const ExprPtr& init);
    // M1E: the static read-only char[N] object of a string literal. The cell is
    // created once per literal expression and reused, so decayed pointers stay
    // comparable across evaluations and writes are impossible through the
    // checker's const rules.
    std::shared_ptr<Cell> string_literal_cell(const ExprPtr& expr);
    Value eval(const ExprPtr& expr);
    LValue eval_lvalue(const ExprPtr& expr);
    bool is_lvalue_expr(const ExprPtr& expr) const;
    Value eval_call(const ExprPtr& expr);
    Value eval_binary(const ExprPtr& expr);
    Value eval_unary(const ExprPtr& expr);
    // RC-TYP-02 / 04: ternary evaluation with array-branch decay. Out-of-line
    // so eval()'s stack frame keeps its pre-decay size (deep recursion stack
    // budget).
    Value eval_ternary(const ExprPtr& expr);
    Value eval_assign(const ExprPtr& expr, LValue* target_out = nullptr);
    Value eval_index(const ExprPtr& expr);
    Value eval_member(const ExprPtr& expr);
    Value eval_sizeof(const ExprPtr& expr);
    Value eval_countof(const ExprPtr& expr);
    Value eval_alignof(const ExprPtr& expr);
    Value eval_incdec(const ExprPtr& expr);

    void eval_statement(const StmtPtr& stmt);
    void eval_block(const StmtPtr& stmt);
    // M1D-B2b: a conditionally or repeatedly executed statement/expression gets
    // its own runtime scope. Class return temporaries are destroyed when that
    // scope exits (or skipped/false-popped on exit/runtime error), matching the
    // D17 lowering's synthetic scopes.
    void eval_scoped_statement(const StmtPtr& stmt);
    Value eval_scoped_expression(const ExprPtr& expr);
    void eval_switch(const StmtPtr& stmt);
    void eval_for(const StmtPtr& stmt);

    std::shared_ptr<Cell> lookup_variable(const std::string& name) const;
    void declare_local(const std::string& name, std::shared_ptr<Cell> cell);
    void push_scope();
    void pop_scope(bool run_destructors = true);
    void run_destructor(const DestructionEntry& entry);
    // M1D-B2b: run the global class-object destructors in reverse construction
    // order. Called once by run() after main returns normally.
    void run_global_destructors();
    // M1D-B2b: does the class (or any class-typed field at any nesting depth,
    // or any base) have a concrete destructor body?
    bool class_needs_destruction(const std::string& class_name) const;
    // M1D-B2b: run the full destruction chain of a class object: the class's
    // own destructor body, its class-typed fields in reverse declaration order,
    // then the base destructor chain.
    void destroy_class_object(const ClassDeclPtr& cls,
                              const std::shared_ptr<Cell>& object);
    void apply_member_initializers(const FunctionDeclPtr& decl);
    void run_base_constructor(const FunctionDeclPtr& decl,
                              const std::shared_ptr<Cell>& this_cell);
    void call_default_constructor(const ClassDeclPtr& cls,
                                  const std::shared_ptr<Cell>& this_cell,
                                  const std::string& dynamic_class);
    void call_constructor_with_args(const FunctionDeclPtr& ctor,
                                    const std::vector<ExprPtr>& arg_exprs,
                                    const std::vector<unsigned char>& arg_present,
                                    const std::shared_ptr<Cell>& this_cell);
    FunctionDeclPtr virtual_target(const FunctionDeclPtr& decl,
                                   const std::string& dynamic_class,
                                   const Cell* object = nullptr) const;
    std::vector<FunctionDeclPtr> destructor_chain(const std::string& class_name) const;
    const std::vector<Field>& class_fields(const ClassDeclPtr& decl) const;
    // M1D-B2b: implicit memberwise class copy (copy initialization and copy
    // assignment). `type` is the static class of the target; only its fields
    // are written, so copying through a base lvalue cannot read past the base
    // subobject. Scalar/struct/array fields are cloned recursively, pointer
    // fields stay shallow and a class reference field copies its binding.
    // `constructing` selects copy construction: a class field with a viable
    // user copy constructor is copied by calling it (a field without one is
    // copied memberwise); assignment is always memberwise. `source_const` is
    // whether the source subobject is const, used to pick the copy constructor.
    void copy_class_value(const Value& source, Value& target,
                          const TypePtr& type, bool constructing,
                          bool source_const, bool moving = false);
    // M1D-B2b: class-typed struct fields and implicit struct lifetime. A
    // struct that stores class objects by value constructs/destroys/copies
    // those class subobjects recursively; structs themselves have no user
    // special members.
    bool type_contains_class_value(const TypePtr& type) const;
    bool type_needs_destruction(const TypePtr& type) const;
    void default_construct_cell_value(const std::shared_ptr<Cell>& cell,
                                      const TypePtr& type);
    void destroy_struct_value(Value& value, const TypePtr& type);
    void copy_struct_value(const Value& source, Value& target,
                           const TypePtr& type, bool constructing,
                           bool source_const, bool source_rvalue, bool moving);
    void assign_struct_value(const Value& source, Value& target,
                             const TypePtr& type, bool source_const,
                             bool source_rvalue, bool moving);
    void construct_class_field_value(const std::shared_ptr<Cell>& target,
                                     const Field& field,
                                     const ExprPtr& source);
    // M1D-B2b class-array struct fields: element-wise copy/move construction
    // and assignment using the element class's selected special members, and
    // in-place aggregate initialization (supplied class values copy/move;
    // omitted elements default-construct exactly once).
    void copy_class_array_field_value(const Field& field, const Value& source,
                                      Value& target, bool constructing,
                                      bool source_const, bool moving);
    void init_class_array_field_into_cell(const std::shared_ptr<Cell>& cell,
                                          const Field& field,
                                          const ExprPtr& init);
    void construct_class_array_element_value(
        const std::shared_ptr<Cell>& target, const Field& field,
        const ExprPtr& source);
    // M1D-B3: copy/move-construct one element of a direct class-array variable
    // (local or module-scope) from a supplied aggregate-list value. The
    // checker records the selected special member on the expression.
    void construct_class_array_variable_element_value(
        const std::shared_ptr<Cell>& target, const TypePtr& element_type,
        const ExprPtr& source);
    // In-place struct/array initialization used by struct locals, globals,
    // aggregate initializers, class fields and struct parameters. The target
    // cell already holds a default_value of `type` (zero scalar fields, class
    // fields present as empty class cells); class fields are constructed
    // exactly once (default, copy or move) without a zero-blob overwrite.
    void init_struct_into_cell(const std::shared_ptr<Cell>& cell,
                               const TypePtr& type, const ExprPtr& init);
    void init_array_into_cell(const std::shared_ptr<Cell>& cell,
                              const TypePtr& type, const ExprPtr& init);
    void struct_source_annotations(const ExprPtr& source, bool* source_const,
                                   bool* source_rvalue) const;
    // Convert an already evaluated argument to a by-value parameter type. A
    // struct that stores class objects by value is kept as the real source
    // object so call_user_function can copy/move-construct the parameter (no
    // raw aggregate clone); every other type follows the ordinary conversion.
    Value convert_argument(Value value, const TypePtr& param_type);
    std::shared_ptr<Cell> bind_struct_parameter(const Param& param,
                                                const Value& arg,
                                                bool source_const,
                                                bool source_rvalue);
    Value make_struct_return_value(const StmtPtr& stmt);
    Value materialize_struct_temporary(Value result, const TypePtr& type);
    std::shared_ptr<Cell> object_cell_from_this() const;
    std::shared_ptr<Cell> construct_class_object(const VariableDeclPtr& variable,
                                                 bool register_destructor = true);
    // M1D-B2b: one local/global class-array element, default-constructed with
    // the constructor selected for the declaration (or the implicit default
    // chain). Array elements never take constructor arguments.
    std::shared_ptr<Cell> construct_class_array_element(
        TypePtr element_type, const FunctionDeclPtr& selected_ctor,
        bool register_destructor);
    // M1D-B3: build the value of a direct local class-array variable declaration
    // (default construction, or supplied aggregate elements and omitted
    // default construction). Kept out of eval_statement so that function's
    // stack frame does not grow with aggregate-initializer temporaries.
    Value construct_class_array_local_value(const VariableDeclPtr& variable);
    // M1D-B2a heap new/delete.
    bool class_has_virtual_destructor(const std::string& class_name) const;
    Value eval_new(const ExprPtr& expr);
    Value eval_delete(const ExprPtr& expr);
    // RC-EXP-06 phase 2b: evaluate a synthesized converting-constructor
    // temporary (the checker wrote a `ctor_call` expression).
    Value eval_ctor_call(const ExprPtr& expr);
    std::shared_ptr<Cell> global_cell(const std::string& name) const;
    std::shared_ptr<Cell> local_cell(const std::string& name) const;

    Value call_function(const std::string& name, const std::vector<Value>& args);
    Value call_user_function(const FunctionDeclPtr& decl, const std::vector<Value>& args,
                             const std::vector<std::shared_ptr<Cell>>& arg_cells,
                             const std::shared_ptr<Cell>& this_cell = nullptr,
                             const std::vector<FunctionDeclPtr>& class_copy_ctors = {},
                             const std::vector<unsigned char>& class_source_const = {},
                             const std::vector<unsigned char>& struct_source_const = {},
                             const std::vector<unsigned char>& struct_source_rvalue = {});
    // M1D-B2b: materialize a by-value class call result as a caller-owned
    // temporary registered in the current scope. The returned Value is the raw
    // aggregate value; the hidden cell owns the temporary object whose
    // destructor runs at scope exit.
    Value materialize_class_temporary(Value result, const TypePtr& type);
    // M1D-B2b: copy-construct one by-value class parameter into its callee
    // local and register the parameter object's destructor in the call scope.
    void bind_class_parameter(const Param& param, const Value& arg,
                              const FunctionDeclPtr& selected,
                              bool source_const, bool moving);
    // M1D-B2b: call a user function collecting the checker's class copy
    // annotations from the argument expressions. This helper is used only when
    // a call has a by-value class parameter or a class return, so ordinary
    // calls stay on the original low-stack path.
    Value invoke_user_function(const FunctionDeclPtr& decl,
                               const std::vector<Value>& args,
                               const std::vector<std::shared_ptr<Cell>>& arg_cells,
                               const std::shared_ptr<Cell>& this_cell,
                               const std::vector<ExprPtr>& arg_exprs,
                               bool materialize_return);
    // M1D-B2b: copy-construct the by-value class return object for a return
    // statement from the returned lvalue/expression. The object is returned by
    // value to the caller and is never destroyed in the callee.
    Value make_class_return_value(const StmtPtr& stmt);
    Value call_member_function(const FunctionDeclPtr& decl, const ExprPtr& call,
                               const Value& this_pointer);
    bool is_host_function(const std::string& name) const;
    void setup();
    void initialize_globals();
    int run();
};

int64_t Interpreter::Impl::physical_size_of(TypePtr type) const {
    if (!type) return 1;
    switch (type->kind) {
    case TypeKind::Void: return 0;
    case TypeKind::Bool:
    case TypeKind::Char: return 1;
    case TypeKind::Short: return 2;
    case TypeKind::Int:
    case TypeKind::Float:
    case TypeKind::Enum: return 4;
    case TypeKind::Long:
    case TypeKind::Double:
    case TypeKind::Pointer:
    case TypeKind::Reference:
    case TypeKind::Function: return 8;
    case TypeKind::Array:
        if (type->array_size < 0) return 0;
        return type->array_size * physical_size_of(type->element);
    case TypeKind::Struct: {
        auto it = structs_.find(type->name);
        if (it == structs_.end() || !it->second) return 0;
        const StructDecl& decl = *it->second;
        if (decl.fields.empty()) return 1;
        int64_t offset = 0;
        int64_t max_align = 1;
        std::size_t first_own_field = 0;
        // RC-CLS-01/RC-CLS-05: a non-empty base subobject keeps its physical
        // size; an empty base contributes nothing (EBO). The flattened field
        // list is base fields first, so the derived fields start after the
        // base field count.
        if (decl.has_base) {
            auto base_it = structs_.find(decl.base_name);
            if (base_it != structs_.end() && base_it->second) {
                const StructDecl& base = *base_it->second;
                if (!base.fields.empty()) {
                    const TypePtr base_type = makeStructType(base.name);
                    offset = physical_size_of(base_type);
                    max_align = physical_align_of(base_type);
                }
                first_own_field = base.fields.size();
            }
        }
        for (std::size_t i = first_own_field; i < decl.fields.size(); ++i) {
            const Field& field = decl.fields[i];
            const int64_t alignment = physical_align_of(field.type);
            offset = align_to_value(offset, alignment);
            offset += physical_size_of(field.type);
            if (alignment > max_align) max_align = alignment;
        }
        return align_to_value(offset, max_align);
    }
    case TypeKind::Class: {
        auto it = classes_.find(type->name);
        if (it == classes_.end() || !it->second) return 0;
        const ClassDecl& cls = *it->second;
        const bool hidden = class_has_virtual_layout(type->name);
        const std::vector<Field>& source_fields =
            cls.all_fields.empty() ? cls.fields : cls.all_fields;
        if (!hidden && source_fields.empty()) return 1;
        // Mirror the lowerer's flattened class record: hidden class-id field,
        // synthetic char[] gaps that preserve the checker field offsets, then
        // each declared field. The D37 record lays these items out sequentially
        // using each field's physical size (a virtual class field is larger
        // than its checker sizeof), so the physical size can differ from the
        // logical class size and its trailing padding.
        int64_t logical_cursor = hidden ? 8 : 0;
        int64_t physical_cursor = hidden ? 8 : 0;
        int64_t max_align = hidden ? 8 : 1;
        for (const Field& field : source_fields) {
            int64_t logical_size = 0;
            int64_t logical_align = 1;
            if (field.type && (field.type->kind == TypeKind::Reference ||
                               field.type->kind == TypeKind::Function)) {
                logical_size = 8;
                logical_align = 8;
            } else {
                logical_size = size_of(field.type);
                logical_align = logical_align_of(field.type);
            }
            const int64_t aligned =
                align_to_value(logical_cursor, logical_align);
            const int64_t target_offset =
                field.offset + (hidden ? 8 : 0);
            int64_t gap = target_offset - aligned;
            if (gap < 0) gap = 0;
            if (gap > 0) {
                physical_cursor += gap;
            }
            const int64_t field_align = physical_align_of(field.type);
            physical_cursor = align_to_value(physical_cursor, field_align) +
                              physical_size_of(field.type);
            if (field_align > max_align) max_align = field_align;
            logical_cursor = target_offset + logical_size;
        }
        const int64_t size = align_to_value(physical_cursor, max_align);
        return size > 0 ? size : 1;
    }
    case TypeKind::Nominal:
        return type->element ? physical_size_of(type->element) : 0;
    default:
        return 0;
    }
}

int64_t Interpreter::Impl::logical_align_of(TypePtr type) const {
    if (!type) return 1;
    switch (type->kind) {
    case TypeKind::Bool:
    case TypeKind::Char: return 1;
    case TypeKind::Short: return 2;
    case TypeKind::Int:
    case TypeKind::Float:
    case TypeKind::Enum: return 4;
    case TypeKind::Long:
    case TypeKind::Double:
    case TypeKind::Pointer:
    case TypeKind::Reference:
    case TypeKind::Function: return 8;
    case TypeKind::Array:
        return type->element ? logical_align_of(type->element) : 1;
    case TypeKind::Struct: {
        auto it = structs_.find(type->name);
        return it == structs_.end() || !it->second ? 1 : it->second->align;
    }
    case TypeKind::Class: {
        auto it = classes_.find(type->name);
        return it == classes_.end() || !it->second ? 1 : it->second->align;
    }
    case TypeKind::Nominal:
        return type->element ? logical_align_of(type->element) : 1;
    default:
        return 1;
    }
}

int64_t Interpreter::Impl::physical_align_of(TypePtr type) const {
    if (!type) return 1;
    switch (type->kind) {
    case TypeKind::Bool:
    case TypeKind::Char: return 1;
    case TypeKind::Short: return 2;
    case TypeKind::Int:
    case TypeKind::Float:
    case TypeKind::Enum: return 4;
    case TypeKind::Long:
    case TypeKind::Double:
    case TypeKind::Pointer:
    case TypeKind::Reference:
    case TypeKind::Function: return 8;
    case TypeKind::Array:
        return type->element ? physical_align_of(type->element) : 1;
    case TypeKind::Struct: {
        auto it = structs_.find(type->name);
        if (it == structs_.end() || !it->second) return 1;
        const StructDecl& decl = *it->second;
        int64_t alignment = 1;
        std::size_t first_own_field = 0;
        if (decl.has_base) {
            auto base_it = structs_.find(decl.base_name);
            if (base_it != structs_.end() && base_it->second) {
                const StructDecl& base = *base_it->second;
                if (!base.fields.empty()) {
                    alignment = physical_align_of(makeStructType(base.name));
                }
                first_own_field = base.fields.size();
            }
        }
        for (std::size_t i = first_own_field; i < decl.fields.size(); ++i) {
            const Field& field = decl.fields[i];
            const int64_t field_alignment = physical_align_of(field.type);
            if (field_alignment > alignment) alignment = field_alignment;
        }
        return alignment;
    }
    case TypeKind::Class: {
        auto it = classes_.find(type->name);
        if (it == classes_.end() || !it->second) return 1;
        int64_t alignment = it->second->align;
        if (class_has_virtual_layout(type->name)) {
            alignment = alignment < 8 ? 8 : alignment;
        }
        return alignment > 0 ? alignment : 1;
    }
    case TypeKind::Nominal:
        return type->element ? physical_align_of(type->element) : 1;
    default:
        return 1;
    }
}

int64_t Interpreter::Impl::pointer_stride(const TypePtr& pointer_type) const {
    if (!pointer_type || pointer_type->kind != TypeKind::Pointer ||
        !pointer_type->element) {
        return 0;
    }
    const TypePtr pointee = pointer_type->element;
    if (pointee->kind == TypeKind::Void ||
        pointee->kind == TypeKind::Function ||
        pointee->kind == TypeKind::Reference) {
        return 0;
    }
    const int64_t size = physical_size_of(pointee);
    return size > 0 ? size : 0;
}

Interpreter::Impl::PointerLocation Interpreter::Impl::pointer_location(
    const Value& pointer) const {
    PointerLocation location;
    if (pointer.array) {
        location.kind = 2;
        location.base = pointer.array.get();
        const int64_t element_size = pointer.array->element_size;
        location.offset = pointer.index * element_size + pointer.byte_offset;
        return location;
    }
    if (pointer.cell) {
        if (pointer.cell->value.kind == ValueKind::Array &&
            pointer.cell->value.array) {
            location.kind = 2;
            location.base = pointer.cell->value.array.get();
            location.offset = pointer.byte_offset;
            return location;
        }
        location.kind = 1;
        location.base = pointer.cell.get();
        location.offset = pointer.byte_offset;
        return location;
    }
    location.kind = 0;
    location.offset = pointer.byte_offset;
    return location;
}

bool Interpreter::Impl::pointer_is_null_value(const Value& pointer) const {
    return pointer.kind == ValueKind::Pointer && !pointer.cell &&
           !pointer.array && pointer.byte_offset == 0;
}

bool Interpreter::Impl::pointer_is_unoffset(const Value& pointer) const {
    if (pointer.byte_offset != 0) return false;
    if (pointer.array) {
        const int64_t count =
            static_cast<int64_t>(pointer.array->elements.size());
        return pointer.index >= 0 && pointer.index < count;
    }
    return true;
}

bool Interpreter::Impl::pointers_equal(const Value& left,
                                       const Value& right) const {
    if (pointer_is_unoffset(left) && pointer_is_unoffset(right)) {
        return canonical_pointer_target(left) ==
               canonical_pointer_target(right);
    }
    const PointerLocation a = pointer_location(left);
    const PointerLocation b = pointer_location(right);
    return a.kind == b.kind && a.base == b.base && a.offset == b.offset;
}

int Interpreter::Impl::compare_pointers(const Value& left,
                                        const Value& right) const {
    const PointerLocation a = pointer_location(left);
    const PointerLocation b = pointer_location(right);
    if (a.kind == b.kind && a.base == b.base) {
        if (a.offset < b.offset) return -1;
        if (a.offset > b.offset) return 1;
        return 0;
    }
    // Address-zero aggregate subobjects (for example &s and &s.x) have the
    // same canonical cell address even though their arithmetic bases differ.
    if (pointer_is_unoffset(left) && pointer_is_unoffset(right)) {
        const Cell* ca = canonical_pointer_target(left);
        const Cell* cb = canonical_pointer_target(right);
        if (ca == cb) return 0;
        return std::less<const Cell*>()(ca, cb) ? -1 : 1;
    }
    // Pointers into different objects are undefined for ordering; use a
    // deterministic fallback so the interpreter never crashes.
    if (a.kind != b.kind) return a.kind < b.kind ? -1 : 1;
    if (a.base != b.base) return std::less<const void*>()(a.base, b.base) ? -1 : 1;
    if (a.offset < b.offset) return -1;
    if (a.offset > b.offset) return 1;
    return 0;
}

Value Interpreter::Impl::offset_pointer(const Value& pointer, int64_t count,
                                        const TypePtr& result_type) const {
    const int64_t stride = pointer_stride(pointer.type);
    if (stride <= 0) {
        fail("E_RUNTIME_TYPE",
             "pointer arithmetic requires a complete object pointee");
    }
    const int64_t delta = count * stride;
    Value result = pointer;
    if (result.array) {
        const int64_t element_size =
            result.array->element_size > 0 ? result.array->element_size
                                           : stride;
        const int64_t total = result.index * element_size +
                              result.byte_offset + delta;
        int64_t quotient = total / element_size;
        int64_t remainder = total % element_size;
        if (remainder < 0) {
            --quotient;
            remainder += element_size;
        }
        result.index = quotient;
        result.byte_offset = remainder;
    } else {
        result.byte_offset += delta;
    }
    result.type = result_type ? result_type : pointer.type;
    return result;
}

int64_t Interpreter::Impl::pointer_difference(const Value& left,
                                              const Value& right) const {
    const PointerLocation a = pointer_location(left);
    const PointerLocation b = pointer_location(right);
    if (a.kind == b.kind && a.base == b.base) {
        const int64_t stride = pointer_stride(left.type);
        if (stride <= 0) {
            fail("E_RUNTIME_TYPE",
                 "pointer difference requires a complete object pointee");
        }
        return (a.offset - b.offset) / stride;
    }
    if (pointer_is_unoffset(left) && pointer_is_unoffset(right) &&
        canonical_pointer_target(left) == canonical_pointer_target(right)) {
        return 0;
    }
    fail("E_RUNTIME_COMPARE",
         "pointer difference requires pointers into the same object");
}

Value Interpreter::Impl::make_int(TypePtr type, int64_t value) const {
    Value result;
    result.type = type;
    result.kind = ValueKind::Int;
    result.integer = truncate_integer(value, type);
    return result;
}

Value Interpreter::Impl::make_bool(bool value) const {
    Value result;
    result.type = makeScalar(TypeKind::Bool);
    result.kind = ValueKind::Bool;
    result.integer = value ? 1 : 0;
    return result;
}

Value Interpreter::Impl::make_float(TypePtr type, double value) const {
    Value result;
    result.type = type;
    result.kind = ValueKind::Float;
    if (type->kind == TypeKind::Float) {
        result.floating = static_cast<double>(static_cast<float>(value));
    } else {
        result.floating = value;
    }
    return result;
}

Value Interpreter::Impl::make_pointer_to(TypePtr type, std::shared_ptr<Cell> cell) const {
    Value result;
    result.type = type;
    result.kind = ValueKind::Pointer;
    result.cell = std::move(cell);
    return result;
}

Value Interpreter::Impl::make_pointer_to_element(TypePtr type, std::shared_ptr<ArrayStorage> array,
                                                 int64_t index) const {
    Value result;
    result.type = type;
    result.kind = ValueKind::Pointer;
    result.array = std::move(array);
    result.index = index;
    return result;
}

Value Interpreter::Impl::make_null(TypePtr type) const {
    Value result;
    result.type = type;
    result.kind = (type && type->kind == TypeKind::Pointer) ? ValueKind::Pointer
                                                           : ValueKind::Null;
    return result;
}

Value Interpreter::Impl::make_function_value(TypePtr type, FunctionDeclPtr decl,
                                             const std::string& name) const {
    Value result;
    result.type = type;
    result.kind = ValueKind::Function;
    result.function = std::move(decl);
    result.function_name = name;
    return result;
}

std::shared_ptr<Cell> Interpreter::Impl::function_pointer_cell(const Value& function) {
    if (function.function) {
        auto it = function_pointer_cells_.find(function.function.get());
        if (it != function_pointer_cells_.end()) return it->second;
        auto cell = make_cell(function);
        function_pointer_cells_[function.function.get()] = cell;
        return cell;
    }
    if (!function.function_name.empty()) {
        auto it = host_pointer_cells_.find(function.function_name);
        if (it != host_pointer_cells_.end()) return it->second;
        auto cell = make_cell(function);
        host_pointer_cells_[function.function_name] = cell;
        return cell;
    }
    return make_cell(function);
}

Value Interpreter::Impl::default_value(TypePtr type) {
    if (!type) {
        Value value;
        value.kind = ValueKind::Void;
        return value;
    }
    switch (type->kind) {
    case TypeKind::Void: {
        Value value;
        value.type = type;
        value.kind = ValueKind::Void;
        return value;
    }
    case TypeKind::Bool:
        return make_bool(false);
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
    case TypeKind::Enum:
        return make_int(type, 0);
    case TypeKind::Float:
    case TypeKind::Double:
        return make_float(type, 0.0);
    case TypeKind::Pointer:
        return make_null(type);
    case TypeKind::Function: {
        // An uninitialized function value has no selected callee; calling it
        // is a runtime error rather than an arbitrary default.
        Value value;
        value.type = type;
        value.kind = ValueKind::Function;
        return value;
    }
    case TypeKind::Array: {
        Value value;
        value.type = type;
        value.kind = ValueKind::Array;
        value.array = std::make_shared<ArrayStorage>();
        value.array->element_size = physical_size_of(type->element);
        if (type->array_size >= 0) {
            value.array->elements.reserve(static_cast<std::size_t>(type->array_size));
            for (int64_t i = 0; i < type->array_size; ++i) {
                value.array->elements.push_back(make_cell(default_value(type->element)));
            }
        }
        return value;
    }
    case TypeKind::Struct: {
        Value value;
        value.type = type;
        value.kind = ValueKind::Struct;
        auto it = structs_.find(type->name);
        if (it != structs_.end()) {
            for (const Field& field : it->second->fields) {
                value.fields.push_back(make_cell(default_value(field.type)));
            }
        }
        return value;
    }
    case TypeKind::Class: {
        Value value;
        value.type = type;
        value.kind = ValueKind::Class;
        auto it = classes_.find(type->name);
        if (it != classes_.end()) {
            const std::vector<Field>& fields = class_fields(it->second);
            for (const Field& field : fields) {
                value.fields.push_back(make_cell(default_value(field.type)));
            }
        }
        return value;
    }
    case TypeKind::Nominal: {
        if (!type->element) {
            fail("E_RUNTIME_TYPE", "incomplete nominal type");
        }
        Value value = default_value(type->element);
        value.type = type;
        return value;
    }
    case TypeKind::Null:
        return make_null(type);
    }
    Value value;
    value.type = type;
    value.kind = ValueKind::Void;
    return value;
}

std::shared_ptr<Cell> Interpreter::Impl::rvalue_argument_cell(
    const Value& value, const TypePtr& target) {
    if (target && target->kind == TypeKind::Class) {
        return make_cell(value);
    }
    return make_cell(clone(value));
}

Value Interpreter::Impl::clone(const Value& value) {
    Value result = value;
    if (value.kind == ValueKind::Array && value.array) {
        result.array = std::make_shared<ArrayStorage>();
        result.array->element_size = value.array->element_size;
        result.array->elements.reserve(value.array->elements.size());
        for (const std::shared_ptr<Cell>& element : value.array->elements) {
            result.array->elements.push_back(make_cell(clone(element->value)));
        }
    } else if (value.kind == ValueKind::Struct) {
        result.fields.clear();
        result.fields.reserve(value.fields.size());
        for (const std::shared_ptr<Cell>& field : value.fields) {
            result.fields.push_back(make_cell(clone(field->value)));
        }
    } else if (value.kind == ValueKind::Class) {
        result.fields.clear();
        result.fields.reserve(value.fields.size());
        for (const std::shared_ptr<Cell>& field : value.fields) {
            result.fields.push_back(make_cell(clone(field->value)));
        }
    }
    return result;
}

bool Interpreter::Impl::struct_derives_from(const std::string& derived,
                                            const std::string& base) const {
    if (derived == base) return true;
    std::string current = derived;
    for (int guard = 0; guard < 64; ++guard) {
        auto it = structs_.find(current);
        if (it == structs_.end() || !it->second) return false;
        if (!it->second->has_base) return false;
        current = it->second->base_name;
        if (current == base) return true;
    }
    return false;
}

Value Interpreter::Impl::convert(Value value, TypePtr to) {
    if (!to) return value;

    if (same_type(value.type, to)) {
        if (value.kind == ValueKind::Array || value.kind == ValueKind::Struct ||
            value.kind == ValueKind::Class) {
            // Aggregate values are copied by value; a nominal array carries
            // array storage whose Type::kind is Nominal, so it must take this
            // path too (same-type copy/assignment/parameter/return).
            Value result = clone(value);
            result.type = to;
            return result;
        }
        value.type = to;
        return value;
    }

    if (to->kind == TypeKind::Nominal) {
        if (value.kind == ValueKind::Null) {
            // `null` is the aggregate zero value of a nominal over a fixed
            // array (nominal scalars/pointers are rejected by the checker).
            return default_value(to);
        }
        if (value.type && value.type->kind == TypeKind::Nominal &&
            value.type->element && to->element &&
            same_type(value.type->element, to)) {
            Value result = clone(value);
            result.type = to;
            return result;
        }
        if (to->element && value.type && same_type(value.type, to->element)) {
            Value result = clone(value);
            result.type = to;
            return result;
        }
        fail("E_RUNTIME_CONVERT", "cannot convert " + type_name(value.type) + " to " +
                                     type_name(to));
    }

    if (value.type && value.type->kind == TypeKind::Nominal) {
        if (value.type->element && same_type(value.type->element, to)) {
            Value result = clone(value);
            result.type = to;
            return result;
        }
        fail("E_RUNTIME_CONVERT", "cannot convert " + type_name(value.type) + " to " +
                                     type_name(to));
    }

    // `null` is an ordinary zero value; `nullptr` is only accepted by pointer
    // targets, which are handled below.  The checker rejects all other cases,
    // so treating a null ValueKind as zero here covers scalar/bool/aggregate
    // conversions for `null` without making `nullptr` convertible.
    if (value.kind == ValueKind::Null) {
        if (to->kind == TypeKind::Bool) return make_bool(false);
        if (is_integer(to)) return make_int(to, 0);
        if (is_floating(to)) return make_float(to, 0.0);
        if (to->kind == TypeKind::Struct || to->kind == TypeKind::Array) {
            return default_value(to);
        }
    }

    if (to->kind == TypeKind::Bool) {
        if (value.kind == ValueKind::Bool) return value;
        if (value.kind == ValueKind::Int) return make_bool(value.integer != 0);
        if (value.kind == ValueKind::Float) return make_bool(value.floating != 0.0);
        fail("E_RUNTIME_CONVERT", "cannot convert " + type_name(value.type) + " to bool");
    }

    if (is_integer(to)) {
        if (value.kind == ValueKind::Bool) return make_int(to, value.integer != 0 ? 1 : 0);
        if (value.kind == ValueKind::Int) return make_int(to, value.integer);
        if (value.kind == ValueKind::Float) {
            // M10: truncate toward zero, but reject NaN and any value outside
            // the target integer type's own range (including unsigned targets,
            // unsigned long and negative values for unsigned targets).
            const double number = value.floating;
            const int64_t bits = integer_bits(to);
            if (!std::isfinite(number)) {
                fail("E_RUNTIME_FLOAT_TO_INT", "float-to-integer conversion is out of range");
            }
            if (to->is_unsigned) {
                const double upper =
                    std::ldexp(1.0, static_cast<int>(bits));
                if (number < 0.0 || number >= upper) {
                    fail("E_RUNTIME_FLOAT_TO_INT",
                         "float-to-integer conversion is out of range");
                }
                return make_int(to, static_cast<int64_t>(static_cast<uint64_t>(number)));
            }
            const double bound = std::ldexp(1.0, static_cast<int>(bits - 1));
            if (number < -bound || number >= bound) {
                fail("E_RUNTIME_FLOAT_TO_INT", "float-to-integer conversion is out of range");
            }
            return make_int(to, static_cast<int64_t>(number));
        }
        fail("E_RUNTIME_CONVERT", "cannot convert " + type_name(value.type) + " to " + type_name(to));
    }

    if (is_floating(to)) {
        if (value.kind == ValueKind::Int) {
            // M11: convert the source integer according to its own signedness.
            // Unsigned long values above INT64_MAX must stay positive.
            if (value.type && value.type->is_unsigned) {
                const int64_t bits = integer_bits(value.type);
                if (bits >= 64) {
                    return make_float(
                        to, static_cast<double>(static_cast<uint64_t>(value.integer)));
                }
                const uint64_t mask = (uint64_t{1} << bits) - 1;
                return make_float(
                    to, static_cast<double>(
                            static_cast<uint64_t>(value.integer) & mask));
            }
            return make_float(to, static_cast<double>(value.integer));
        }
        if (value.kind == ValueKind::Float) return make_float(to, value.floating);
        if (value.kind == ValueKind::Bool) return make_float(to, value.integer != 0 ? 1.0 : 0.0);
        fail("E_RUNTIME_CONVERT", "cannot convert " + type_name(value.type) + " to " + type_name(to));
    }

    if (to->kind == TypeKind::Function) {
        fail("E_RUNTIME_CONVERT", "cannot convert " + type_name(value.type) + " to " +
                                     type_name(to));
    }

    if (to->kind == TypeKind::Pointer) {
        if (value.kind == ValueKind::Array) {
            // RC-TYP-02 array-to-pointer decay: the pointer names element 0 of
            // the array storage. The storage stays shared with the array
            // object, so writes through the pointer are observable there.
            if (!value.array) {
                fail("E_RUNTIME_CONVERT",
                     "array decay requires array storage");
            }
            return make_pointer_to_element(to, value.array, 0);
        }
        if (value.kind == ValueKind::Null) {
            Value result = value;
            result.type = to;
            result.kind = ValueKind::Pointer;
            return result;
        }
        if (value.kind == ValueKind::Int && value.integer == 0) {
            return make_null(to);
        }
        if (value.kind == ValueKind::Pointer) {
            value.type = to;
            return value;
        }
        fail("E_RUNTIME_CONVERT", "cannot convert " + type_name(value.type) + " to pointer");
    }

    if (to->kind == TypeKind::Struct) {
        if (!same_type(value.type, to)) {
            // RC-CLS-05 value slicing: a derived struct erases to its struct
            // base. The base subobject is the base-first field prefix; copy
            // only the target's fields so the derived tail is dropped.
            if (value.type && value.type->kind == TypeKind::Struct &&
                struct_derives_from(value.type->name, to->name)) {
                auto cell = make_cell(default_value(to));
                const bool source_const =
                    value.type && value.type->is_const;
                copy_struct_value(value, cell->value, to, true, source_const,
                                  false, false);
                return cell->value;
            }
            fail("E_RUNTIME_CONVERT", "cannot convert between different struct types");
        }
        return clone(value);
    }

    if (to->kind == TypeKind::Class) {
        fail("E_RUNTIME_CONVERT", "cannot convert " + type_name(value.type) +
                                      " to " + type_name(to));
    }

    if (to->kind == TypeKind::Void) {
        Value result;
        result.type = to;
        result.kind = ValueKind::Void;
        return result;
    }

    return value;
}

void Interpreter::Impl::decay_array_operand(Value& value) {
    if (value.kind == ValueKind::Array && value.type &&
        value.type->kind == TypeKind::Array && value.type->element) {
        value = convert(std::move(value), decayed_array_pointer_type(value.type));
    }
}

void Interpreter::Impl::decay_array_result(Value& value, const TypePtr& target) {
    if (value.kind == ValueKind::Array && target &&
        target->kind == TypeKind::Pointer && value.type &&
        value.type->kind == TypeKind::Array) {
        value = convert(std::move(value), target);
    }
}

Value Interpreter::Impl::convert_argument(Value value, const TypePtr& param_type) {
    if (param_type && param_type->kind == TypeKind::Struct &&
        type_contains_class_value(param_type)) {
        // The callee parameter is copy/move-constructed from the real source
        // object by call_user_function (no raw aggregate clone here).
        return value;
    }
    return convert(std::move(value), param_type);
}

Value Interpreter::Impl::init_value(TypePtr type, const ExprPtr& init) {
    if (!init) {
        Value value = default_value(type);
        if (type && type->kind != TypeKind::Class &&
            type_contains_class_value(type)) {
            auto cell = make_cell(value);
            default_construct_cell_value(cell, type);
            return cell->value;
        }
        return value;
    }

    if (type && type->kind == TypeKind::Class) {
        fail("E_RUNTIME_INIT", "class objects cannot be initialized from an expression");
    }

    // M1D-B2b: struct/array values that store class objects by value are
    // constructed in place: supplied class fields copy/move-construct, omitted
    // ones default-construct, and no default constructor is followed by an
    // overwrite.
    if (type && type->kind == TypeKind::Struct &&
        type_contains_class_value(type)) {
        auto cell = make_cell(default_value(type));
        init_struct_into_cell(cell, type, init);
        return cell->value;
    }
    if (type && type->kind == TypeKind::Array && type->element &&
        type->element->kind != TypeKind::Class &&
        type_contains_class_value(type->element) &&
        (init->kind == ExprKind::InitList ||
         (init->kind == ExprKind::NullLiteral && init->null_value))) {
        auto cell = make_cell(default_value(type));
        init_array_into_cell(cell, type, init);
        return cell->value;
    }

    if (init->kind == ExprKind::InitList) {
        Value value = default_value(type);
        TypePtr array_type = type;
        if (type->kind == TypeKind::Nominal) {
            // A nominal over a fixed array shares the backing array's
            // aggregate initialization; its Value still has Array storage.
            array_type = nominal_array_base(type);
        }
        if (array_type && array_type->kind == TypeKind::Array) {
            for (std::size_t i = 0; i < init->args.size(); ++i) {
                const int64_t target = initializer_target_index(init, i);
                if (target < 0 ||
                    static_cast<std::size_t>(target) >=
                        value.array->elements.size()) {
                    fail("E_RUNTIME_INIT",
                         "initializer target is out of range for array");
                }
                value.array->elements[static_cast<std::size_t>(target)] =
                    make_cell(init_value(array_type->element, init->args[i]));
            }
            return value;
        }
        if (type->kind == TypeKind::Struct) {
            auto it = structs_.find(type->name);
            if (it == structs_.end()) {
                fail("E_RUNTIME_CONSTRUCT",
                     "unknown struct type '" + type->name + "'");
            }
            for (std::size_t i = 0; i < init->args.size(); ++i) {
                const int64_t target = initializer_target_index(init, i);
                if (target < 0 ||
                    static_cast<std::size_t>(target) >= value.fields.size()) {
                    fail("E_RUNTIME_INIT",
                         "initializer target is out of range for struct '" +
                             type->name + "'");
                }
                value.fields[static_cast<std::size_t>(target)] = make_cell(
                    init_value(it->second->fields[static_cast<std::size_t>(
                                   target)]
                                   .type,
                               init->args[i]));
            }
            return value;
        }
        fail("E_RUNTIME_INIT", "initializer list used for a scalar");
    }

    if (type->kind == TypeKind::Struct) {
        return convert(eval(init), type);
    }
    return convert(eval(init), type);
}

std::shared_ptr<Cell> Interpreter::Impl::string_literal_cell(
    const ExprPtr& expr) {
    auto found = string_literal_cells_.find(expr.get());
    if (found != string_literal_cells_.end()) return found->second;
    if (!expr || !expr->type || expr->type->kind != TypeKind::Array) {
        fail("E_RUNTIME_TYPE", "string literal has no char array type");
    }
    Value value = default_value(expr->type);
    if (value.kind != ValueKind::Array || !value.array) {
        fail("E_RUNTIME_TYPE", "string literal has no array storage");
    }
    const TypePtr element_type =
        expr->type->element ? expr->type->element : makeScalar(TypeKind::Char);
    // Decoded bytes become the leading character elements. Each numeric escape
    // is a one-byte bit pattern interpreted as signed char (01 §1.6); the
    // remaining elements (the terminating NUL and any zero padding) were
    // created as zero by default_value above.
    for (std::size_t i = 0;
         i < expr->string_value.size() && i < value.array->elements.size();
         ++i) {
        const unsigned char byte =
            static_cast<unsigned char>(expr->string_value[i]);
        const int64_t signed_value =
            byte >= 0x80u ? static_cast<int64_t>(byte) - 256
                          : static_cast<int64_t>(byte);
        value.array->elements[i]->value =
            make_int(element_type, signed_value);
    }
    auto cell = make_cell(value);
    string_literal_cells_[expr.get()] = cell;
    return cell;
}

void Interpreter::Impl::push_scope() {
    scopes_.emplace_back();
    destruction_scopes_.emplace_back();
}

void Interpreter::Impl::pop_scope(bool run_destructors) {
    std::vector<DestructionEntry> entries;
    if (!destruction_scopes_.empty()) {
        entries = std::move(destruction_scopes_.back());
        destruction_scopes_.pop_back();
    }
    if (!scopes_.empty()) scopes_.pop_back();
    if (!run_destructors) return;
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        run_destructor(*it);
    }
}

const std::vector<Field>& Interpreter::Impl::class_fields(
    const ClassDeclPtr& decl) const {
    if (!decl) {
        static const std::vector<Field> empty;
        return empty;
    }
    return decl->all_fields.empty() ? decl->fields : decl->all_fields;
}

void Interpreter::Impl::copy_class_value(const Value& source, Value& target,
                                         const TypePtr& type,
                                         bool constructing, bool source_const,
                                         bool moving) {
    if (!type || type->kind != TypeKind::Class) {
        fail("E_RUNTIME_ASSIGN", "class copy target has no class type");
    }
    if (source.kind != ValueKind::Class) {
        fail("E_RUNTIME_ASSIGN", "class copy source is not a class object");
    }
    if (target.kind != ValueKind::Class) {
        fail("E_RUNTIME_ASSIGN", "class copy target is not a class object");
    }
    auto class_it = classes_.find(type->name);
    if (class_it == classes_.end() || !class_it->second) {
        fail("E_RUNTIME_ASSIGN", "class copy target has an unknown class type");
    }
    // The checker accepts only same-static-type copies; use the target's
    // static field list (base fields first) so a base-lvalue copy slices
    // exactly like the D17 aggregate copy of the same static type.
    const std::vector<Field>& fields = class_fields(class_it->second);
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i >= source.fields.size() || i >= target.fields.size()) {
            fail("E_RUNTIME_ASSIGN",
                 "class copy source or target is missing a field");
        }
        if (fields[i].type && fields[i].type->kind == TypeKind::Reference) {
            // A reference field copies its binding, not the referred value.
            target.fields[i] = source.fields[i];
            continue;
        }
        if (fields[i].type && fields[i].type->kind == TypeKind::Class) {
            const bool field_source_const =
                source_const || fields[i].type->is_const || fields[i].is_const;
            const bool field_moving = moving && !field_source_const;
            if (constructing) {
                FunctionDeclPtr selected;
                if (field_moving) {
                    selected = fields[i].move_ctor;
                } else if (moving) {
                    selected = fields[i].const_move_ctor;
                    if (!selected) selected = fields[i].const_copy_ctor;
                } else {
                    selected = field_source_const ? fields[i].const_copy_ctor
                                                  : fields[i].copy_ctor;
                }
                const bool has_user_copy =
                    fields[i].copy_ctor || fields[i].const_copy_ctor;
                if (selected) {
                    // Move/copy construction calls the field class's user
                    // constructor on the target field cell, passing the source
                    // field cell as the reference argument. The source is the
                    // real field object, so a move constructor can steal from
                    // it and leave it destructible.
                    Value this_value = make_pointer_to(
                        makePointer(makeClassType(fields[i].type->name)),
                        target.fields[i]);
                    auto field_this = make_cell(this_value);
                    std::vector<Value> args(1);
                    std::vector<std::shared_ptr<Cell>> arg_cells(1);
                    args[0] = source.fields[i]->value;
                    arg_cells[0] = source.fields[i];
                    call_user_function(selected, args, arg_cells, field_this);
                    continue;
                }
                if (has_user_copy && !field_moving) {
                    fail("E_RUNTIME_CONSTRUCT",
                         "class field '" + fields[i].name +
                             "' has no usable copy constructor for this copy "
                             "construction");
                }
                copy_class_value(source.fields[i]->value,
                                 target.fields[i]->value, fields[i].type,
                                 true, field_source_const, field_moving);
                continue;
            }
            // Default assignment recurses through the field class's user
            // assignment operator when one is declared, otherwise memberwise.
            FunctionDeclPtr assignment_op;
            bool has_user_assignment = false;
            if (field_moving) {
                assignment_op = fields[i].move_assign;
                has_user_assignment = fields[i].has_move_assign;
            } else {
                assignment_op = field_source_const
                                    ? fields[i].const_copy_assign
                                    : fields[i].copy_assign;
                has_user_assignment = fields[i].has_copy_assign;
            }
            if (assignment_op) {
                if (assignment_op->is_deleted) {
                    fail("E_RUNTIME_ASSIGN",
                         "use of deleted assignment operator of class '" +
                             fields[i].type->name + "' for field '" +
                             fields[i].name + "'");
                }
                Value this_value = make_pointer_to(
                    makePointer(makeClassType(fields[i].type->name)),
                    target.fields[i]);
                auto field_this = make_cell(this_value);
                std::vector<Value> args(1);
                std::vector<std::shared_ptr<Cell>> arg_cells(1);
                args[0] = source.fields[i]->value;
                arg_cells[0] = source.fields[i];
                call_user_function(assignment_op, args, arg_cells, field_this);
                continue;
            }
            if (has_user_assignment) {
                fail("E_RUNTIME_ASSIGN",
                     "class field '" + fields[i].name +
                         "' has no usable assignment operator for this "
                         "assignment");
            }
            copy_class_value(source.fields[i]->value,
                             target.fields[i]->value, fields[i].type, false,
                             field_source_const, field_moving);
            continue;
        }
        if (is_class_object_array_type(fields[i].type)) {
            // M1D-B2b: a class-array field copies every element in index
            // order. Constructing copy uses the element class's viable user
            // copy constructor (implicit memberwise otherwise) and never
            // default-constructs an element; assignment selects the element
            // class's user copy/move assignment when one is declared.
            const TypePtr element = fields[i].type->element;
            const bool field_source_const =
                source_const || fields[i].type->is_const ||
                fields[i].is_const ||
                (element && element->is_const);
            const bool field_moving = moving && !field_source_const;
            FunctionDeclPtr selected;
            if (constructing) {
                if (field_moving) {
                    selected = fields[i].move_ctor;
                } else if (moving) {
                    selected = fields[i].const_move_ctor;
                    if (!selected) selected = fields[i].const_copy_ctor;
                } else {
                    selected = field_source_const ? fields[i].const_copy_ctor
                                                  : fields[i].copy_ctor;
                }
            }
            const bool has_user_copy =
                fields[i].copy_ctor || fields[i].const_copy_ctor;
            if (!source.fields[i] || !target.fields[i] ||
                source.fields[i]->value.kind != ValueKind::Array ||
                target.fields[i]->value.kind != ValueKind::Array ||
                !source.fields[i]->value.array ||
                !target.fields[i]->value.array) {
                fail("E_RUNTIME_ASSIGN",
                     "class array field '" + fields[i].name +
                         "' has no array storage");
            }
            if (constructing && has_user_copy && !selected && !field_moving) {
                fail("E_RUNTIME_CONSTRUCT",
                     "class array field '" + fields[i].name +
                         "' has no usable copy constructor for this copy "
                         "construction");
            }
            const std::vector<std::shared_ptr<Cell>>& source_elements =
                source.fields[i]->value.array->elements;
            std::vector<std::shared_ptr<Cell>>& target_elements =
                target.fields[i]->value.array->elements;
            if (source_elements.size() != target_elements.size()) {
                fail("E_RUNTIME_ASSIGN",
                     "class array field '" + fields[i].name +
                         "' copy source and target have different element "
                         "counts");
            }
            for (std::size_t k = 0; k < target_elements.size(); ++k) {
                if (constructing && selected) {
                    Value this_value = make_pointer_to(
                        makePointer(makeClassType(element->name)),
                        target_elements[k]);
                    auto element_this = make_cell(this_value);
                    std::vector<Value> args(1);
                    std::vector<std::shared_ptr<Cell>> arg_cells(1);
                    args[0] = source_elements[k]->value;
                    arg_cells[0] = source_elements[k];
                    call_user_function(selected, args, arg_cells,
                                       element_this);
                    continue;
                }
                if (!constructing) {
                    FunctionDeclPtr assignment_op;
                    bool has_user_assignment = false;
                    if (field_moving) {
                        assignment_op = fields[i].move_assign;
                        has_user_assignment = fields[i].has_move_assign;
                    } else {
                        assignment_op = field_source_const
                                            ? fields[i].const_copy_assign
                                            : fields[i].copy_assign;
                        has_user_assignment = fields[i].has_copy_assign;
                    }
                    if (assignment_op) {
                        if (assignment_op->is_deleted) {
                            fail("E_RUNTIME_ASSIGN",
                                 "use of deleted assignment operator of class '" +
                                     element->name +
                                     "' for class array field '" +
                                     fields[i].name + "'");
                        }
                        Value this_value = make_pointer_to(
                            makePointer(makeClassType(element->name)),
                            target_elements[k]);
                        auto element_this = make_cell(this_value);
                        std::vector<Value> args(1);
                        std::vector<std::shared_ptr<Cell>> arg_cells(1);
                        args[0] = source_elements[k]->value;
                        arg_cells[0] = source_elements[k];
                        call_user_function(assignment_op, args, arg_cells,
                                           element_this);
                        continue;
                    }
                    if (has_user_assignment) {
                        fail("E_RUNTIME_ASSIGN",
                             "class array field '" + fields[i].name +
                                 "' has no usable assignment operator for "
                                 "this assignment");
                    }
                }
                copy_class_value(source_elements[k]->value,
                                 target_elements[k]->value, element,
                                 constructing, field_source_const,
                                 field_moving);
            }
            continue;
        }
        // M1D-B2b: a struct field that stores class objects by value is
        // copied/assigned recursively (its class fields use their own copy,
        // move and assignment operators).
        if (fields[i].type && type_contains_class_value(fields[i].type)) {
            const bool struct_source_const =
                source_const || fields[i].type->is_const ||
                fields[i].is_const;
            const bool struct_moving = moving && !struct_source_const;
            copy_struct_value(source.fields[i]->value,
                              target.fields[i]->value, fields[i].type,
                              constructing, struct_source_const, struct_moving,
                              struct_moving);
            continue;
        }
        target.fields[i] = make_cell(clone(source.fields[i]->value));
    }
}

bool Interpreter::Impl::type_contains_class_value(const TypePtr& type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Class:
        return true;
    case TypeKind::Array:
        return type_contains_class_value(type->element);
    case TypeKind::Nominal:
        return type->element && type_contains_class_value(type->element);
    case TypeKind::Struct: {
        auto it = structs_.find(type->name);
        if (it == structs_.end() || !it->second) return false;
        for (const Field& field : it->second->fields) {
            if (type_contains_class_value(field.type)) return true;
        }
        return false;
    }
    default:
        return false;
    }
}

bool Interpreter::Impl::type_needs_destruction(const TypePtr& type) const {
    if (!type) return false;
    switch (type->kind) {
    case TypeKind::Class:
        return class_needs_destruction(type->name);
    case TypeKind::Array:
        return type_needs_destruction(type->element);
    case TypeKind::Nominal:
        return type->element && type_needs_destruction(type->element);
    case TypeKind::Struct: {
        auto it = structs_.find(type->name);
        if (it == structs_.end() || !it->second) return false;
        for (const Field& field : it->second->fields) {
            if (type_needs_destruction(field.type)) return true;
        }
        return false;
    }
    default:
        return false;
    }
}

void Interpreter::Impl::default_construct_cell_value(
    const std::shared_ptr<Cell>& cell, const TypePtr& type) {
    if (!cell || !type) return;
    if (type->kind == TypeKind::Class) {
        auto class_it = classes_.find(type->name);
        if (class_it == classes_.end() || !class_it->second) {
            fail("E_RUNTIME_CONSTRUCT",
                 "unknown class type '" + type->name +
                     "' during struct default construction");
        }
        Value this_value = make_pointer_to(
            makePointer(makeClassType(type->name)), cell);
        auto this_cell = make_cell(this_value);
        call_default_constructor(class_it->second, this_cell, type->name);
        return;
    }
    if (type->kind == TypeKind::Array) {
        if (cell->value.kind != ValueKind::Array || !cell->value.array) {
            fail("E_RUNTIME_CONSTRUCT",
                 "array field has no array storage during default "
                 "construction");
        }
        for (const std::shared_ptr<Cell>& element :
             cell->value.array->elements) {
            if (type_contains_class_value(type->element)) {
                default_construct_cell_value(element, type->element);
            }
        }
        return;
    }
    if (type->kind == TypeKind::Nominal) {
        default_construct_cell_value(cell, type->element);
        return;
    }
    if (type->kind != TypeKind::Struct) return;
    auto struct_it = structs_.find(type->name);
    if (struct_it == structs_.end() || !struct_it->second) {
        fail("E_RUNTIME_CONSTRUCT",
             "unknown struct type '" + type->name +
                 "' during default construction");
    }
    const std::vector<Field>& fields = struct_it->second->fields;
    if (cell->value.kind != ValueKind::Struct ||
        cell->value.fields.size() != fields.size()) {
        fail("E_RUNTIME_CONSTRUCT",
             "struct '" + type->name +
                 "' has no field storage during default construction");
    }
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (fields[i].type && type_contains_class_value(fields[i].type)) {
            default_construct_cell_value(cell->value.fields[i],
                                         fields[i].type);
        }
    }
}

void Interpreter::Impl::destroy_struct_value(Value& value,
                                             const TypePtr& type) {
    if (!type) return;
    if (type->kind == TypeKind::Array) {
        if (value.kind != ValueKind::Array || !value.array) return;
        for (auto it = value.array->elements.rbegin();
             it != value.array->elements.rend(); ++it) {
            if (type->element && type->element->kind == TypeKind::Class) {
                auto class_it = classes_.find(type->element->name);
                if (class_it != classes_.end() && class_it->second) {
                    destroy_class_object(class_it->second, *it);
                }
            } else if (type_contains_class_value(type->element)) {
                destroy_struct_value((*it)->value, type->element);
            }
        }
        return;
    }
    if (type->kind != TypeKind::Struct) return;
    auto struct_it = structs_.find(type->name);
    if (struct_it == structs_.end() || !struct_it->second) return;
    if (value.kind != ValueKind::Struct) return;
    const std::vector<Field>& fields = struct_it->second->fields;
    for (std::size_t index = fields.size(); index > 0; --index) {
        const std::size_t i = index - 1;
        if (i >= value.fields.size()) continue;
        const Field& field = fields[i];
        if (!field.type) continue;
        if (field.type->kind == TypeKind::Class) {
            auto class_it = classes_.find(field.type->name);
            if (class_it != classes_.end() && class_it->second) {
                destroy_class_object(class_it->second, value.fields[i]);
            }
            continue;
        }
        if (type_contains_class_value(field.type)) {
            destroy_struct_value(value.fields[i]->value, field.type);
        }
    }
}

void Interpreter::Impl::copy_struct_value(const Value& source, Value& target,
                                          const TypePtr& type,
                                          bool constructing, bool source_const,
                                          bool source_rvalue, bool moving) {
    if (!type) return;
    if (type->kind == TypeKind::Array) {
        if (source.kind != ValueKind::Array || !source.array ||
            target.kind != ValueKind::Array || !target.array) {
            fail("E_RUNTIME_ASSIGN", "struct array copy has no array storage");
        }
        const bool element_const =
            source_const || (type->element && type->element->is_const);
        const std::size_t count =
            std::min(source.array->elements.size(),
                     target.array->elements.size());
        for (std::size_t i = 0; i < count; ++i) {
            if (type->element && type->element->kind == TypeKind::Class) {
                fail("E_RUNTIME_ASSIGN",
                     "a class-array value has no containing field for its "
                     "element-wise copy");
            }
            if (type_contains_class_value(type->element)) {
                copy_struct_value(source.array->elements[i]->value,
                                  target.array->elements[i]->value,
                                  type->element, constructing, element_const,
                                  source_rvalue, moving && !element_const);
            } else if (constructing) {
                target.array->elements[i] = make_cell(
                    clone(source.array->elements[i]->value));
            } else {
                write_cell(target.array->elements[i],
                           clone(source.array->elements[i]->value));
            }
        }
        return;
    }
    if (type->kind == TypeKind::Nominal) {
        copy_struct_value(source, target, type->element, constructing,
                          source_const, source_rvalue, moving);
        return;
    }
    if (type->kind != TypeKind::Struct) return;
    auto struct_it = structs_.find(type->name);
    if (struct_it == structs_.end() || !struct_it->second) {
        fail("E_RUNTIME_ASSIGN",
             "unknown struct type '" + type->name + "' during copy");
    }
    if (source.kind != ValueKind::Struct || target.kind != ValueKind::Struct) {
        fail("E_RUNTIME_ASSIGN", "struct copy source/target is not a struct");
    }
    const std::vector<Field>& fields = struct_it->second->fields;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i >= source.fields.size() || i >= target.fields.size()) {
            fail("E_RUNTIME_ASSIGN",
                 "struct copy source or target is missing a field");
        }
        const Field& field = fields[i];
        if (!field.type) continue;
        const bool field_source_const =
            source_const || field.type->is_const || field.is_const;
        const bool field_moving = moving && !field_source_const;
        if (field.type->kind == TypeKind::Class) {
            auto field_class_it = classes_.find(field.type->name);
            if (field_class_it == classes_.end() ||
                !field_class_it->second) {
                fail("E_RUNTIME_ASSIGN",
                     "unknown class type '" + field.type->name +
                         "' for struct field '" + field.name + "'");
            }
            if (constructing) {
                FunctionDeclPtr selected;
                if (field_moving) {
                    selected = field.move_ctor;
                } else if (moving) {
                    selected = field.const_move_ctor;
                    if (!selected) selected = field.const_copy_ctor;
                } else {
                    selected = field_source_const ? field.const_copy_ctor
                                                  : field.copy_ctor;
                }
                const bool has_user_copy = field.copy_ctor ||
                                           field.const_copy_ctor;
                if (selected) {
                    Value this_value = make_pointer_to(
                        makePointer(makeClassType(field.type->name)),
                        target.fields[i]);
                    auto this_cell = make_cell(this_value);
                    std::vector<Value> args(1, source.fields[i]->value);
                    std::vector<std::shared_ptr<Cell>> arg_cells(
                        1, source.fields[i]);
                    call_user_function(selected, args, arg_cells, this_cell);
                    continue;
                }
                if (has_user_copy && !field_moving) {
                    fail("E_RUNTIME_CONSTRUCT",
                         "class field '" + field.name +
                             "' has no usable copy constructor for this "
                             "struct copy construction");
                }
                copy_class_value(source.fields[i]->value,
                                 target.fields[i]->value, field.type, true,
                                 field_source_const, field_moving);
                continue;
            }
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
                    fail("E_RUNTIME_ASSIGN",
                         "use of deleted assignment operator of class '" +
                             field.type->name + "' for struct field '" +
                             field.name + "'");
                }
                Value this_value = make_pointer_to(
                    makePointer(makeClassType(field.type->name)),
                    target.fields[i]);
                auto this_cell = make_cell(this_value);
                std::vector<Value> args(1, source.fields[i]->value);
                std::vector<std::shared_ptr<Cell>> arg_cells(
                    1, source.fields[i]);
                call_user_function(assignment_op, args, arg_cells, this_cell);
                continue;
            }
            if (has_user_assignment) {
                fail("E_RUNTIME_ASSIGN",
                     "class field '" + field.name +
                         "' has no usable assignment operator for this "
                         "struct assignment");
            }
            copy_class_value(source.fields[i]->value,
                             target.fields[i]->value, field.type, false,
                             field_source_const, field_moving);
            continue;
        }
        if (is_class_object_array_type(field.type)) {
            copy_class_array_field_value(field, source.fields[i]->value,
                                         target.fields[i]->value,
                                         constructing, source_const, moving);
            continue;
        }
        if (type_contains_class_value(field.type)) {
            copy_struct_value(source.fields[i]->value,
                              target.fields[i]->value, field.type,
                              constructing, field_source_const, source_rvalue,
                              field_moving);
            continue;
        }
        if (constructing) {
            target.fields[i] =
                make_cell(clone(source.fields[i]->value));
        } else {
            write_cell(target.fields[i],
                       clone(source.fields[i]->value));
        }
    }
}

void Interpreter::Impl::assign_struct_value(const Value& source, Value& target,
                                            const TypePtr& type,
                                            bool source_const,
                                            bool source_rvalue,
                                            bool moving) {
    copy_struct_value(source, target, type, false, source_const, source_rvalue,
                      moving);
}

void Interpreter::Impl::struct_source_annotations(const ExprPtr& source,
                                                  bool* source_const,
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
        *source_rvalue = !is_lvalue_expr(source);
    }
}

void Interpreter::Impl::construct_class_field_value(
    const std::shared_ptr<Cell>& target, const Field& field,
    const ExprPtr& source) {
    if (!field.type || field.type->kind != TypeKind::Class) {
        fail("E_RUNTIME_CONSTRUCT",
             "class field '" + field.name + "' has no class type");
    }
    if (!source) {
        default_construct_cell_value(target, field.type);
        return;
    }
    bool source_const = false;
    bool source_rvalue = false;
    struct_source_annotations(source, &source_const, &source_rvalue);
    const bool field_source_const =
        source_const || field.type->is_const || field.is_const;
    const bool moving = source_rvalue && !field_source_const;
    Value source_value;
    std::shared_ptr<Cell> source_cell;
    if (is_lvalue_expr(source)) {
        LValue lvalue = eval_lvalue(source);
        source_cell = lvalue.cell;
        if (!source_cell) {
            fail("E_RUNTIME_CONSTRUCT",
                 "class field initializer source has no storage");
        }
        source_value = read_cell(source_cell);
    } else {
        source_value = eval(source);
        source_cell = make_cell(source_value);
    }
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
    const bool has_user_copy =
        field.copy_ctor || field.const_copy_ctor;
    if (selected) {
        Value this_value = make_pointer_to(
            makePointer(makeClassType(field.type->name)), target);
        auto this_cell = make_cell(this_value);
        std::vector<Value> args(1, source_value);
        std::vector<std::shared_ptr<Cell>> arg_cells(1, source_cell);
        call_user_function(selected, args, arg_cells, this_cell);
        return;
    }
    if (has_user_copy && !moving) {
        fail("E_RUNTIME_CONSTRUCT",
             "class field '" + field.name +
                 "' has no usable copy constructor for this initializer");
    }
    copy_class_value(source_value, target->value, field.type, true,
                     field_source_const, moving);
}

void Interpreter::Impl::construct_class_array_element_value(
    const std::shared_ptr<Cell>& target, const Field& field,
    const ExprPtr& source) {
    if (!field.type || !is_class_object_array_type(field.type) ||
        !field.type->element) {
        fail("E_RUNTIME_CONSTRUCT",
             "class array field '" + field.name + "' has no class array type");
    }
    const TypePtr& element = field.type->element;
    if (!source) {
        default_construct_cell_value(target, element);
        return;
    }
    bool source_const = false;
    bool source_rvalue = false;
    struct_source_annotations(source, &source_const, &source_rvalue);
    const bool field_source_const = source_const || field.type->is_const ||
                                    field.is_const || element->is_const;
    const bool moving = source_rvalue && !field_source_const;
    Value source_value;
    std::shared_ptr<Cell> source_cell;
    if (is_lvalue_expr(source)) {
        LValue lvalue = eval_lvalue(source);
        source_cell = lvalue.cell;
        if (!source_cell) {
            fail("E_RUNTIME_CONSTRUCT",
                 "class array field initializer source has no storage");
        }
        source_value = read_cell(source_cell);
    } else {
        source_value = eval(source);
        source_cell = make_cell(source_value);
    }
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
    if (selected) {
        Value this_value = make_pointer_to(
            makePointer(makeClassType(element->name)), target);
        auto this_cell = make_cell(this_value);
        std::vector<Value> args(1, source_value);
        std::vector<std::shared_ptr<Cell>> arg_cells(1, source_cell);
        call_user_function(selected, args, arg_cells, this_cell);
        return;
    }
    if (has_user_copy && !moving) {
        fail("E_RUNTIME_CONSTRUCT",
             "class array field '" + field.name +
                 "' has no usable copy constructor for this initializer");
    }
    copy_class_value(source_value, target->value, element, true,
                     field_source_const, moving);
}

void Interpreter::Impl::construct_class_array_variable_element_value(
    const std::shared_ptr<Cell>& target, const TypePtr& element_type,
    const ExprPtr& source) {
    if (!element_type || element_type->kind != TypeKind::Class) {
        fail("E_RUNTIME_CONSTRUCT",
             "class array element has no class type");
    }
    if (!source) {
        default_construct_cell_value(target, element_type);
        return;
    }
    bool source_const = false;
    bool source_rvalue = false;
    struct_source_annotations(source, &source_const, &source_rvalue);
    const bool element_source_const = source_const || element_type->is_const;
    const bool moving = source_rvalue && !element_source_const;
    Value source_value;
    std::shared_ptr<Cell> source_cell;
    if (is_lvalue_expr(source)) {
        LValue lvalue = eval_lvalue(source);
        source_cell = lvalue.cell;
        if (!source_cell) {
            fail("E_RUNTIME_CONSTRUCT",
                 "class array element initializer source has no storage");
        }
        source_value = read_cell(source_cell);
    } else {
        source_value = eval(source);
        source_cell = make_cell(source_value);
    }
    const FunctionDeclPtr& selected = source->class_copy_ctor;
    if (selected) {
        Value this_value = make_pointer_to(
            makePointer(makeClassType(element_type->name)), target);
        auto this_cell = make_cell(this_value);
        std::vector<Value> args(1, source_value);
        std::vector<std::shared_ptr<Cell>> arg_cells(1, source_cell);
        call_user_function(selected, args, arg_cells, this_cell);
        return;
    }
    copy_class_value(source_value, target->value, element_type, true,
                     element_source_const, moving);
}

void Interpreter::Impl::init_class_array_field_into_cell(
    const std::shared_ptr<Cell>& cell, const Field& field,
    const ExprPtr& init) {
    if (!cell || !field.type || !is_class_object_array_type(field.type) ||
        !field.type->element) {
        fail("E_RUNTIME_CONSTRUCT",
             "class array field '" + field.name +
                 "' initialization has no class array type");
    }
    if (cell->value.kind != ValueKind::Array || !cell->value.array) {
        fail("E_RUNTIME_CONSTRUCT",
             "class array field '" + field.name + "' has no array storage");
    }
    const std::vector<std::shared_ptr<Cell>>& elements =
        cell->value.array->elements;
    if (!init || (init->kind == ExprKind::NullLiteral && init->null_value)) {
        default_construct_cell_value(cell, field.type);
        return;
    }
    if (init->kind != ExprKind::InitList) {
        fail("E_RUNTIME_INIT",
             "class array field '" + field.name +
                 "' must be initialized with an initializer list");
    }
    std::vector<bool> supplied(elements.size(), false);
    std::vector<std::size_t> arg_targets(init->args.size(), 0);
    for (std::size_t i = 0; i < init->args.size(); ++i) {
        const int64_t target = initializer_target_index(init, i);
        if (target < 0 ||
            static_cast<std::size_t>(target) >= elements.size()) {
            fail("E_RUNTIME_INIT",
                 "initializer target is out of range for class array field '" +
                     field.name + "'");
        }
        arg_targets[i] = static_cast<std::size_t>(target);
        supplied[arg_targets[i]] = true;
    }
    // Supplied elements construct in source order; omitted elements
    // default-construct in index order.
    std::vector<std::pair<std::size_t, ExprPtr>> element_order;
    element_order.reserve(elements.size());
    for (std::size_t i = 0; i < init->args.size(); ++i) {
        element_order.emplace_back(arg_targets[i], init->args[i]);
    }
    for (std::size_t i = 0; i < elements.size(); ++i) {
        if (!supplied[i]) element_order.emplace_back(i, nullptr);
    }
    for (const auto& order_item : element_order) {
        const std::size_t index = order_item.first;
        const ExprPtr& arg = order_item.second;
        if (arg &&
            !(arg->kind == ExprKind::NullLiteral && arg->null_value)) {
            construct_class_array_element_value(elements[index], field, arg);
        } else {
            default_construct_cell_value(elements[index], field.type->element);
        }
    }
}

void Interpreter::Impl::copy_class_array_field_value(
    const Field& field, const Value& source, Value& target, bool constructing,
    bool source_const, bool moving) {
    if (!field.type || !is_class_object_array_type(field.type) ||
        !field.type->element) {
        fail("E_RUNTIME_ASSIGN",
             "class array field '" + field.name + "' has no class array type");
    }
    const TypePtr& element = field.type->element;
    const bool field_source_const =
        source_const || field.type->is_const || field.is_const ||
        element->is_const;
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
    const bool has_user_copy = field.copy_ctor || field.const_copy_ctor;
    if (constructing && has_user_copy && !selected && !field_moving) {
        fail("E_RUNTIME_CONSTRUCT",
             "class array field '" + field.name +
                 "' has no usable copy constructor for this copy "
                 "construction");
    }
    if (source.kind != ValueKind::Array || target.kind != ValueKind::Array ||
        !source.array || !target.array) {
        fail("E_RUNTIME_ASSIGN",
             "class array field '" + field.name + "' has no array storage");
    }
    const std::vector<std::shared_ptr<Cell>>& source_elements =
        source.array->elements;
    std::vector<std::shared_ptr<Cell>>& target_elements =
        target.array->elements;
    if (source_elements.size() != target_elements.size()) {
        fail("E_RUNTIME_ASSIGN",
             "class array field '" + field.name +
                 "' copy source and target have different element counts");
    }
    for (std::size_t k = 0; k < target_elements.size(); ++k) {
        if (constructing && selected) {
            Value this_value = make_pointer_to(
                makePointer(makeClassType(element->name)),
                target_elements[k]);
            auto element_this = make_cell(this_value);
            std::vector<Value> args(1);
            std::vector<std::shared_ptr<Cell>> arg_cells(1);
            args[0] = source_elements[k]->value;
            arg_cells[0] = source_elements[k];
            call_user_function(selected, args, arg_cells, element_this);
            continue;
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
                    fail("E_RUNTIME_ASSIGN",
                         "use of deleted assignment operator of class '" +
                             element->name + "' for class array field '" +
                             field.name + "'");
                }
                Value this_value = make_pointer_to(
                    makePointer(makeClassType(element->name)),
                    target_elements[k]);
                auto element_this = make_cell(this_value);
                std::vector<Value> args(1);
                std::vector<std::shared_ptr<Cell>> arg_cells(1);
                args[0] = source_elements[k]->value;
                arg_cells[0] = source_elements[k];
                call_user_function(assignment_op, args, arg_cells,
                                   element_this);
                continue;
            }
            if (has_user_assignment) {
                fail("E_RUNTIME_ASSIGN",
                     "class array field '" + field.name +
                         "' has no usable assignment operator for this "
                         "assignment");
            }
        }
        copy_class_value(source_elements[k]->value,
                         target_elements[k]->value, element, constructing,
                         field_source_const, field_moving);
    }
}

void Interpreter::Impl::init_struct_into_cell(const std::shared_ptr<Cell>& cell,
                                              const TypePtr& type,
                                              const ExprPtr& init) {
    if (!cell || !type || type->kind != TypeKind::Struct) {
        fail("E_RUNTIME_INIT", "struct initialization requires a struct cell");
    }
    auto struct_it = structs_.find(type->name);
    if (struct_it == structs_.end() || !struct_it->second) {
        fail("E_RUNTIME_CONSTRUCT",
             "unknown struct type '" + type->name + "'");
    }
    const std::vector<Field>& fields = struct_it->second->fields;
    if (cell->value.kind != ValueKind::Struct) {
        write_cell(cell, default_value(type));
    }
    if (cell->value.fields.size() < fields.size()) {
        fail("E_RUNTIME_CONSTRUCT",
             "struct '" + type->name + "' has no field storage");
    }
    if (!init) {
        default_construct_cell_value(cell, type);
        return;
    }
    if (init->kind == ExprKind::InitList) {
        std::vector<bool> supplied(fields.size(), false);
        std::vector<std::size_t> arg_targets(init->args.size(), 0);
        for (std::size_t i = 0; i < init->args.size(); ++i) {
            const int64_t target = initializer_target_index(init, i);
            if (target < 0 ||
                target >= static_cast<int64_t>(fields.size())) {
                fail("E_RUNTIME_INIT",
                     "initializer target is out of range for struct '" +
                         type->name + "'");
            }
            arg_targets[i] = static_cast<std::size_t>(target);
            supplied[arg_targets[i]] = true;
        }
        // Supplied field expressions evaluate in source order; omitted fields
        // default-construct in declaration order.
        std::vector<std::pair<std::size_t, ExprPtr>> field_order;
        field_order.reserve(fields.size());
        for (std::size_t i = 0; i < init->args.size(); ++i) {
            field_order.emplace_back(arg_targets[i], init->args[i]);
        }
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (!supplied[i]) field_order.emplace_back(i, nullptr);
        }
        for (const auto& order_item : field_order) {
            const std::size_t i = order_item.first;
            const Field& field = fields[i];
            const ExprPtr& arg = order_item.second;
            const std::shared_ptr<Cell>& field_cell = cell->value.fields[i];
            if (field.type && field.type->kind == TypeKind::Class) {
                if (arg) {
                    construct_class_field_value(field_cell, field, arg);
                } else {
                    default_construct_cell_value(field_cell, field.type);
                }
                continue;
            }
            if (field.type && is_class_object_array_type(field.type)) {
                init_class_array_field_into_cell(field_cell, field, arg);
                continue;
            }
            if (field.type && type_contains_class_value(field.type)) {
                if (!arg) {
                    default_construct_cell_value(field_cell, field.type);
                } else if (field.type->kind == TypeKind::Struct) {
                    init_struct_into_cell(field_cell, field.type, arg);
                } else if (field.type->kind == TypeKind::Array) {
                    init_array_into_cell(field_cell, field.type, arg);
                } else {
                    default_construct_cell_value(field_cell, field.type);
                }
                continue;
            }
            if (arg) {
                Value value = init_value(field.type, arg);
                write_cell(field_cell, value);
            }
        }
        return;
    }
    if (init->kind == ExprKind::NullLiteral && init->null_value) {
        default_construct_cell_value(cell, type);
        return;
    }
    // Same-type struct expression: copy/move-construct the target (no
    // default constructor runs for its class fields).
    Value source_value;
    if (is_lvalue_expr(init)) {
        LValue source_lvalue = eval_lvalue(init);
        if (!source_lvalue.cell) {
            fail("E_RUNTIME_INIT",
                 "struct copy source has no storage");
        }
        source_value = read_cell(source_lvalue.cell);
    } else {
        source_value = eval(init);
    }
    bool source_const = false;
    bool source_rvalue = false;
    struct_source_annotations(init, &source_const, &source_rvalue);
    copy_struct_value(source_value, cell->value, type, true, source_const,
                      source_rvalue, source_rvalue && !source_const);
}

void Interpreter::Impl::init_array_into_cell(const std::shared_ptr<Cell>& cell,
                                             const TypePtr& type,
                                             const ExprPtr& init) {
    if (!cell || !type || type->kind != TypeKind::Array) {
        fail("E_RUNTIME_INIT", "array initialization requires an array cell");
    }
    if (cell->value.kind != ValueKind::Array || !cell->value.array) {
        write_cell(cell, default_value(type));
    }
    if (!type->element || !type_contains_class_value(type->element)) return;
    const bool has_init_list =
        init && init->kind == ExprKind::InitList;
    if (init && !has_init_list &&
        !(init->kind == ExprKind::NullLiteral && init->null_value)) {
        fail("E_RUNTIME_INIT",
             "array of structs must be initialized with an initializer list "
             "or null");
    }
    const std::size_t count = cell->value.array->elements.size();
    std::vector<bool> supplied(count, false);
    std::vector<std::size_t> arg_targets(
        has_init_list ? init->args.size() : 0, 0);
    if (has_init_list) {
        for (std::size_t i = 0; i < init->args.size(); ++i) {
            const int64_t target = initializer_target_index(init, i);
            if (target < 0 || static_cast<std::size_t>(target) >= count) {
                fail("E_RUNTIME_INIT",
                     "initializer target is out of range for array type '" +
                         type->name + "'");
            }
            arg_targets[i] = static_cast<std::size_t>(target);
            supplied[arg_targets[i]] = true;
        }
    }
    std::vector<std::pair<std::size_t, ExprPtr>> element_order;
    element_order.reserve(count);
    if (has_init_list) {
        for (std::size_t i = 0; i < init->args.size(); ++i) {
            element_order.emplace_back(arg_targets[i], init->args[i]);
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (!supplied[i]) element_order.emplace_back(i, nullptr);
    }
    for (const auto& order_item : element_order) {
        const std::size_t i = order_item.first;
        const ExprPtr& arg = order_item.second;
        const std::shared_ptr<Cell>& element = cell->value.array->elements[i];
        if (arg) {
            if (type->element->kind == TypeKind::Struct) {
                init_struct_into_cell(element, type->element, arg);
            } else if (type->element->kind == TypeKind::Class) {
                fail("E_RUNTIME_INIT",
                     "class arrays cannot be initialized element-wise");
            } else {
                write_cell(element, init_value(type->element, arg));
            }
        } else {
            default_construct_cell_value(element, type->element);
        }
    }
}

std::shared_ptr<Cell> Interpreter::Impl::bind_struct_parameter(
    const Param& param, const Value& arg, bool source_const,
    bool source_rvalue) {
    const TypePtr& param_type = param.type;
    if (!param_type || param_type->kind != TypeKind::Struct) {
        fail("E_RUNTIME_CONSTRUCT",
             "by-value parameter has no struct type");
    }
    auto object_cell = make_cell(default_value(param_type));
    copy_struct_value(arg, object_cell->value, param_type, true, source_const,
                      source_rvalue, source_rvalue && !source_const);
    declare_local(param.name, object_cell);
    if (type_needs_destruction(param_type)) {
        if (destruction_scopes_.empty()) {
            fail("E_RUNTIME_SCOPE", "no active scope for a struct parameter");
        }
        DestructionEntry entry;
        entry.object = object_cell;
        entry.value_type = param_type;
        destruction_scopes_.back().push_back(std::move(entry));
    }
    return object_cell;
}

Value Interpreter::Impl::make_struct_return_value(const StmtPtr& stmt) {
    const TypePtr storage_type =
        makeStructType(current_return_type_->name);
    auto object_cell = make_cell(default_value(storage_type));
    Value source_value;
    if (stmt->expr) {
        if (is_lvalue_expr(stmt->expr)) {
            LValue source_lvalue = eval_lvalue(stmt->expr);
            if (!source_lvalue.cell) {
                fail("E_RUNTIME_RETURN", "struct return source has no storage");
            }
            source_value = read_cell(source_lvalue.cell);
        } else {
            source_value = eval(stmt->expr);
        }
    }
    bool source_const = false;
    bool source_rvalue = false;
    struct_source_annotations(stmt->expr, &source_const, &source_rvalue);
    if (stmt->return_move) {
        source_rvalue = true;
    }
    copy_struct_value(source_value, object_cell->value, storage_type, true,
                      source_const, source_rvalue,
                      source_rvalue && !source_const);
    return object_cell->value;
}

Value Interpreter::Impl::materialize_struct_temporary(Value result,
                                                      const TypePtr& type) {
    if (!type || type->kind != TypeKind::Struct ||
        !type_contains_class_value(type)) {
        return result;
    }
    if (type_needs_destruction(type)) {
        if (destruction_scopes_.empty()) {
            fail("E_RUNTIME_SCOPE",
                 "no active scope for a struct return temporary");
        }
        auto cell = make_cell(result);
        DestructionEntry entry;
        entry.object = cell;
        entry.value_type = type;
        destruction_scopes_.back().push_back(std::move(entry));
    }
    return result;
}

std::vector<FunctionDeclPtr> Interpreter::Impl::destructor_chain(
    const std::string& class_name) const {
    std::vector<FunctionDeclPtr> chain;
    std::string current = class_name;
    for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
        auto it = classes_.find(current);
        if (it == classes_.end() || !it->second) break;
        if (it->second->dtor) chain.push_back(it->second->dtor);
        if (!it->second->has_base) break;
        current = it->second->base_name;
    }
    return chain;
}

bool Interpreter::Impl::class_needs_destruction(
    const std::string& class_name) const {
    std::unordered_set<std::string> visited;
    std::function<bool(const std::string&)> needs =
        [&](const std::string& name) -> bool {
        if (name.empty() || !visited.insert(name).second) return false;
        std::string current = name;
        for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
            auto it = classes_.find(current);
            if (it == classes_.end() || !it->second) return false;
            const ClassDeclPtr& cls = it->second;
            if (cls->dtor && !cls->dtor->is_pure && cls->dtor->has_body) {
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

void Interpreter::Impl::destroy_class_object(
    const ClassDeclPtr& cls, const std::shared_ptr<Cell>& object) {
    if (!cls || !object) return;
    if (cls->dtor && !cls->dtor->is_pure && cls->dtor->has_body) {
        Value this_value;
        this_value.type = makePointer(makeClassType(cls->name));
        this_value.kind = ValueKind::Pointer;
        this_value.cell = object;
        auto this_cell = make_cell(this_value);
        std::vector<Value> args;
        std::vector<std::shared_ptr<Cell>> arg_cells;
        call_user_function(cls->dtor, args, arg_cells, this_cell);
    }
    // M1D-B2b: class-typed fields are destroyed in reverse declaration order
    // after the owning destructor body and before the base destructor chain.
    if (object->value.kind == ValueKind::Class) {
        const std::vector<Field>& fields = class_fields(cls);
        for (auto it = cls->fields.rbegin(); it != cls->fields.rend(); ++it) {
            const Field& field = *it;
            if (!field.type) continue;
            const bool class_field = field.type->kind == TypeKind::Class;
            const bool class_array = is_class_object_array_type(field.type);
            if (!class_field && !class_array) {
                // M1D-B2b: a class-containing struct field is destroyed
                // recursively in reverse declaration order.
                if (type_contains_class_value(field.type)) {
                    std::size_t struct_index = fields.size();
                    for (std::size_t i = 0; i < fields.size(); ++i) {
                        if (fields[i].name == field.name) {
                            struct_index = i;
                            break;
                        }
                    }
                    if (struct_index >= object->value.fields.size()) {
                        fail("E_RUNTIME_CONSTRUCT",
                             "class object has no storage for struct field '" +
                                 field.name + "' during destruction");
                    }
                    destroy_struct_value(
                        object->value.fields[struct_index]->value,
                        field.type);
                }
                continue;
            }
            std::size_t index = fields.size();
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (fields[i].name == field.name) {
                    index = i;
                    break;
                }
            }
            if (index >= object->value.fields.size()) {
                fail("E_RUNTIME_CONSTRUCT",
                     "class object has no storage for field '" + field.name +
                         "' during destruction");
            }
            if (!class_array) {
                auto field_class_it = classes_.find(field.type->name);
                if (field_class_it == classes_.end() || !field_class_it->second) {
                    continue;
                }
                destroy_class_object(field_class_it->second,
                                     object->value.fields[index]);
                continue;
            }
            // M1D-B2b: class-array field elements are destroyed in reverse
            // index order before the next field and before the base chain.
            const TypePtr element = field.type->element;
            auto element_class_it =
                element ? classes_.find(element->name) : classes_.end();
            if (element_class_it == classes_.end() ||
                !element_class_it->second) {
                continue;
            }
            const std::shared_ptr<Cell>& array_cell =
                object->value.fields[index];
            if (!array_cell || array_cell->value.kind != ValueKind::Array ||
                !array_cell->value.array) {
                fail("E_RUNTIME_CONSTRUCT",
                     "class object has no class-array storage for field '" +
                         field.name + "' during destruction");
            }
            for (auto elem = array_cell->value.array->elements.rbegin();
                 elem != array_cell->value.array->elements.rend(); ++elem) {
                destroy_class_object(element_class_it->second, *elem);
            }
        }
    }
    if (cls->has_base) {
        auto base_it = classes_.find(cls->base_name);
        if (base_it != classes_.end() && base_it->second) {
            destroy_class_object(base_it->second, object);
        }
    }
}

FunctionDeclPtr Interpreter::Impl::virtual_target(
    const FunctionDeclPtr& decl, const std::string& dynamic_class,
    const Cell* object) const {
    if (!decl || !decl->is_virtual) return decl;
    std::string current = dynamic_class;
    for (auto it = construction_.rbegin(); it != construction_.rend(); ++it) {
        if (it->object == object && !it->class_name.empty()) {
            current = it->class_name;
            break;
        }
    }
    for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
        auto it = classes_.find(current);
        if (it == classes_.end() || !it->second) break;
        for (const FunctionDeclPtr& method : it->second->methods) {
            if (!method) continue;
            if (method->name != decl->name) continue;
            if (method->signature_key != decl->signature_key) continue;
            if (method->is_pure) {
                fail("E_RUNTIME_PURE_VIRTUAL",
                     "pure virtual member function '" + decl->name +
                         "' has no final overrider in '" + dynamic_class + "'");
            }
            return method;
        }
        if (!it->second->has_base) break;
        current = it->second->base_name;
    }
    fail("E_RUNTIME_PURE_VIRTUAL",
         "virtual member function '" + decl->name +
             "' has no final overrider in '" + dynamic_class + "'");
}

void Interpreter::Impl::run_destructor(const DestructionEntry& entry) {
    if (!entry.object) return;
    // M1D-B2b: struct (or struct-array) destruction recursively runs the
    // contained class destructors in reverse field/element order.
    if (entry.value_type &&
        (entry.value_type->kind == TypeKind::Struct ||
         entry.value_type->kind == TypeKind::Array)) {
        destroy_struct_value(entry.object->value, entry.value_type);
        return;
    }
    auto class_it = classes_.find(entry.class_name);
    if (class_it != classes_.end() && class_it->second) {
        destroy_class_object(class_it->second, entry.object);
        return;
    }
    if (entry.destructors.empty()) return;
    Value this_value;
    this_value.type = makePointer(makeClassType(entry.class_name));
    this_value.kind = ValueKind::Pointer;
    this_value.cell = entry.object;
    auto this_cell = make_cell(this_value);
    std::vector<Value> args;
    std::vector<std::shared_ptr<Cell>> arg_cells;
    for (const FunctionDeclPtr& destructor : entry.destructors) {
        if (!destructor || !destructor->has_body) continue;
        call_user_function(destructor, args, arg_cells, this_cell);
    }
}

void Interpreter::Impl::run_global_destructors() {
    std::vector<DestructionEntry> entries;
    entries.swap(global_destruction_entries_);
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        run_destructor(*it);
    }
}

std::shared_ptr<Cell> Interpreter::Impl::object_cell_from_this() const {
    auto cell = local_cell("this");
    if (!cell) fail("E_RUNTIME_THIS", "'this' is not bound in this call");
    Value pointer = read_cell(cell);
    if (pointer.kind != ValueKind::Pointer || !pointer.cell) {
        fail("E_RUNTIME_THIS", "'this' is not a valid object pointer");
    }
    return pointer.cell;
}

void Interpreter::Impl::apply_member_initializers(const FunctionDeclPtr& decl) {
    if (!decl || !decl->is_constructor) return;
    auto object = object_cell_from_this();
    Value& object_value = object->value;
    if (object_value.kind != ValueKind::Class || !object_value.type) {
        fail("E_RUNTIME_CONSTRUCT", "constructor receiver is not a class object");
    }
    auto class_it = classes_.find(decl->owner_class);
    if (class_it == classes_.end()) {
        class_it = classes_.find(object_value.type->name);
    }
    if (class_it == classes_.end()) {
        fail("E_RUNTIME_CONSTRUCT", "unknown class type");
    }
    const ClassDeclPtr& class_decl = class_it->second;
    const std::vector<Field>& fields = class_fields(class_decl);
    // Initializers and class-object field construction run in field
    // declaration order, not source order. Base fields are owned by the base
    // constructor and are skipped here.
    for (std::size_t i = 0; i < class_decl->fields.size(); ++i) {
        const Field& field = class_decl->fields[i];
        const MemberInit* selected = nullptr;
        for (const MemberInit& init : decl->member_inits) {
            if (!init.is_base && init.field == field.name) {
                selected = &init;
                break;
            }
        }
        std::size_t index = fields.size();
        if (selected && selected->field_index >= 0) {
            index = static_cast<std::size_t>(selected->field_index);
        } else {
            for (std::size_t k = 0; k < fields.size(); ++k) {
                if (fields[k].name == field.name) {
                    index = k;
                    break;
                }
            }
        }
        if (index >= object_value.fields.size()) {
            fail("E_RUNTIME_CONSTRUCT",
                 "class object has no storage for field '" + field.name + "'");
        }
        if (field.type && field.type->kind == TypeKind::Reference) {
            if (selected && selected->value) {
                object_value.fields[index] = eval_lvalue(selected->value).cell;
            }
            continue;
        }
        if (is_class_object_array_type(field.type)) {
            if (selected) {
                fail("E_RUNTIME_CONSTRUCT",
                     "class array field '" + field.name +
                         "' cannot be initialized in a constructor member "
                         "initializer list");
            }
            const TypePtr element = field.type->element;
            auto element_class_it =
                classes_.find(element ? element->name : std::string());
            if (element_class_it == classes_.end() ||
                !element_class_it->second) {
                fail("E_RUNTIME_CONSTRUCT",
                     "unknown class type '" +
                         (element ? element->name : std::string()) + "'");
            }
            const std::shared_ptr<Cell>& array_cell =
                object_value.fields[index];
            if (!array_cell || array_cell->value.kind != ValueKind::Array ||
                !array_cell->value.array) {
                fail("E_RUNTIME_CONSTRUCT",
                     "class object has no class-array storage for field '" +
                         field.name + "'");
            }
            for (const std::shared_ptr<Cell>& element_cell :
                 array_cell->value.array->elements) {
                Value element_this_value = make_pointer_to(
                    makePointer(makeClassType(element->name)), element_cell);
                auto element_this_cell = make_cell(element_this_value);
                call_default_constructor(element_class_it->second,
                                         element_this_cell, element->name);
            }
            continue;
        }
        if (field.type && field.type->kind == TypeKind::Class) {
            auto field_class_it = classes_.find(field.type->name);
            if (field_class_it == classes_.end() || !field_class_it->second) {
                fail("E_RUNTIME_CONSTRUCT",
                     "unknown class type '" + field.type->name + "'");
            }
            Value field_this_value = make_pointer_to(
                makePointer(makeClassType(field.type->name)),
                object_value.fields[index]);
            auto field_this_cell = make_cell(field_this_value);
            if (selected && selected->implicit_move) {
                if (selected->args.empty() || !selected->args[0]) {
                    fail("E_RUNTIME_CONSTRUCT",
                         "implicit class-field move of '" + field.name +
                             "' has no source expression");
                }
                Value source_value = eval(selected->args[0]);
                copy_class_value(source_value,
                                 object_value.fields[index]->value,
                                 field.type, true, false, true);
            } else if (selected && selected->implicit_copy) {
                if (selected->args.empty() || !selected->args[0]) {
                    fail("E_RUNTIME_CONSTRUCT",
                         "implicit class-field copy of '" + field.name +
                             "' has no source expression");
                }
                LValue source = eval_lvalue(selected->args[0]);
                if (!source.cell) {
                    fail("E_RUNTIME_CONSTRUCT",
                         "class-field copy source has no storage");
                }
                bool source_const = false;
                TypePtr source_type = selected->args[0]->type;
                while (source_type &&
                       source_type->kind == TypeKind::Reference) {
                    if (source_type->is_const) source_const = true;
                    source_type = source_type->element;
                }
                if (source_type && source_type->is_const) source_const = true;
                copy_class_value(source.cell->value,
                                 object_value.fields[index]->value,
                                 field.type, true, source_const);
            } else if (selected && selected->constructor) {
                call_constructor_with_args(selected->constructor,
                                           selected->args,
                                           selected->arg_present,
                                           field_this_cell);
            } else {
                if (selected && !selected->args.empty()) {
                    fail("E_RUNTIME_UNDEFINED_CTOR",
                         "class field '" + field.name + "' has no constructor "
                         "to call");
                }
                call_default_constructor(field_class_it->second,
                                         field_this_cell, field.type->name);
            }
            continue;
        }
        if (field.type && type_contains_class_value(field.type)) {
            if (selected && selected->value) {
                if (field.type->kind == TypeKind::Array) {
                    init_array_into_cell(object_value.fields[index],
                                         field.type, selected->value);
                } else {
                    init_struct_into_cell(object_value.fields[index],
                                          field.type, selected->value);
                }
            } else {
                default_construct_cell_value(object_value.fields[index],
                                             field.type);
            }
            continue;
        }
        if (selected && selected->value) {
            Value value = init_value(field.type, selected->value);
            write_cell(object_value.fields[index],
                       convert(value, field.type));
        }
    }
}

void Interpreter::Impl::call_constructor_with_args(
    const FunctionDeclPtr& ctor, const std::vector<ExprPtr>& arg_exprs,
    const std::vector<unsigned char>& arg_present,
    const std::shared_ptr<Cell>& this_cell) {
    if (!ctor) fail("E_RUNTIME_UNDEFINED_CTOR", "missing constructor");
    if (arg_exprs.size() > ctor->params.size()) {
        fail("E_RUNTIME_ARGUMENTS", "too many constructor arguments for '" +
                                        ctor->owner_class + "'");
    }
    std::vector<Value> args(ctor->params.size());
    std::vector<std::shared_ptr<Cell>> arg_cells(ctor->params.size());
    for (std::size_t i = 0; i < ctor->params.size(); ++i) {
        const TypePtr& param_type = ctor->params[i].type;
        const bool present = i < arg_exprs.size() &&
                             (i >= arg_present.size() || arg_present[i] != 0) &&
                             arg_exprs[i] != nullptr;
        if (!present) {
            fail("E_RUNTIME_ARGUMENTS", "missing constructor argument for '" +
                                            ctor->owner_class + "'");
        }
        if (param_type && param_type->kind == TypeKind::Reference) {
            const TypePtr& target = param_type->element;
            // RC-EXP-06 phase 2b: a class/struct rvalue (a conversion result,
            // a converting-constructor temporary, or a class-by-value call
            // result) binds to a const lvalue-reference parameter through a
            // materialized temporary, exactly like an ordinary call argument.
            const bool const_class_temporary =
                !param_type->is_rvalue && target && target->is_const &&
                arg_exprs[i] && arg_exprs[i]->type &&
                (target->kind == TypeKind::Class ||
                 target->kind == TypeKind::Struct) &&
                (arg_exprs[i]->type->kind == TypeKind::Class ||
                 arg_exprs[i]->type->kind == TypeKind::Struct) &&
                !is_lvalue_expr(arg_exprs[i]);
            if (param_type->is_rvalue || const_class_temporary) {
                args[i] = convert(eval(arg_exprs[i]), target);
                arg_cells[i] = rvalue_argument_cell(args[i], target);
            } else {
                arg_cells[i] = eval_lvalue(arg_exprs[i]).cell;
            }
        } else if (param_type && param_type->kind == TypeKind::Struct &&
                   type_contains_class_value(param_type)) {
            // A struct with class fields is copy/move-constructed into the
            // callee parameter by call_user_function; evaluate the source
            // without a raw aggregate clone so move constructors steal from
            // the real temporary.
            args[i] = eval(arg_exprs[i]);
        } else {
            args[i] = convert(eval(arg_exprs[i]), param_type);
        }
    }
    std::vector<FunctionDeclPtr> class_copy_ctors(ctor->params.size());
    std::vector<unsigned char> class_source_const(ctor->params.size(), 0);
    std::vector<unsigned char> struct_source_const(ctor->params.size(), 0);
    std::vector<unsigned char> struct_source_rvalue(ctor->params.size(), 0);
    for (std::size_t i = 0;
         i < ctor->params.size() && i < arg_exprs.size(); ++i) {
        if (arg_exprs[i] && arg_exprs[i]->class_copy_checked) {
            class_copy_ctors[i] = arg_exprs[i]->class_copy_ctor;
            class_source_const[i] =
                arg_exprs[i]->class_copy_source_const
                    ? 1
                    : (arg_exprs[i]->class_copy_rvalue ? 2 : 0);
        }
        if (arg_exprs[i] &&
            (arg_exprs[i]->value_copy_source_checked ||
             !is_lvalue_expr(arg_exprs[i]))) {
            bool source_const = false;
            bool source_rvalue = false;
            struct_source_annotations(arg_exprs[i], &source_const,
                                      &source_rvalue);
            struct_source_const[i] = source_const ? 1 : 0;
            struct_source_rvalue[i] = source_rvalue ? 1 : 0;
        }
    }
    call_user_function(ctor, args, arg_cells, this_cell, class_copy_ctors,
                       class_source_const, struct_source_const,
                       struct_source_rvalue);
}

void Interpreter::Impl::call_default_constructor(
    const ClassDeclPtr& cls, const std::shared_ptr<Cell>& this_cell,
    const std::string& dynamic_class) {
    if (!cls) return;
    if (!cls->ctors.empty()) {
        FunctionDeclPtr zero;
        for (const FunctionDeclPtr& ctor : cls->ctors) {
            if (ctor && ctor->params.empty()) {
                zero = ctor;
                break;
            }
        }
        if (!zero) {
            fail("E_RUNTIME_UNDEFINED_CTOR",
                 "base class '" + cls->name + "' has no default constructor");
        }
        std::vector<ExprPtr> no_args;
        std::vector<unsigned char> no_present;
        call_constructor_with_args(zero, no_args, no_present, this_cell);
        return;
    }
    if (cls->has_base) {
        auto base_it = classes_.find(cls->base_name);
        if (base_it != classes_.end()) {
            call_default_constructor(base_it->second, this_cell, dynamic_class);
        }
    }
    // M1D-B2b: the implicit default constructor default-constructs every
    // class-typed field in declaration order after the base chain.
    if (!this_cell || this_cell->value.kind != ValueKind::Pointer ||
        !this_cell->value.cell ||
        this_cell->value.cell->value.kind != ValueKind::Class) {
        fail("E_RUNTIME_CONSTRUCT",
             "default construction receiver is not a class object");
    }
    Value& object_value = this_cell->value.cell->value;
    const std::vector<Field>& fields = class_fields(cls);
    for (const Field& field : cls->fields) {
        if (!field.type) continue;
        const bool class_field = field.type->kind == TypeKind::Class;
        const bool class_array = is_class_object_array_type(field.type);
        if (!class_field && !class_array) {
            if (type_contains_class_value(field.type)) {
                std::size_t struct_index = fields.size();
                for (std::size_t i = 0; i < fields.size(); ++i) {
                    if (fields[i].name == field.name) {
                        struct_index = i;
                        break;
                    }
                }
                if (struct_index >= object_value.fields.size()) {
                    fail("E_RUNTIME_CONSTRUCT",
                         "class object has no storage for struct field '" +
                             field.name + "'");
                }
                default_construct_cell_value(
                    object_value.fields[struct_index], field.type);
            }
            continue;
        }
        std::size_t index = fields.size();
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (fields[i].name == field.name) {
                index = i;
                break;
            }
        }
        if (index >= object_value.fields.size()) {
            fail("E_RUNTIME_CONSTRUCT",
                 "class object has no storage for field '" + field.name + "'");
        }
        const TypePtr element = class_field ? field.type : field.type->element;
        auto field_class_it =
            classes_.find(element ? element->name : std::string());
        if (field_class_it == classes_.end() || !field_class_it->second) {
            fail("E_RUNTIME_CONSTRUCT",
                 "unknown class type '" +
                     (element ? element->name : std::string()) + "'");
        }
        if (!class_array) {
            Value field_this_value = make_pointer_to(
                makePointer(makeClassType(element->name)),
                object_value.fields[index]);
            auto field_this_cell = make_cell(field_this_value);
            call_default_constructor(field_class_it->second, field_this_cell,
                                     element->name);
            continue;
        }
        const std::shared_ptr<Cell>& array_cell =
            object_value.fields[index];
        if (!array_cell || array_cell->value.kind != ValueKind::Array ||
            !array_cell->value.array) {
            fail("E_RUNTIME_CONSTRUCT",
                 "class object has no class-array storage for field '" +
                     field.name + "'");
        }
        for (const std::shared_ptr<Cell>& element_cell :
             array_cell->value.array->elements) {
            Value element_this_value = make_pointer_to(
                makePointer(makeClassType(element->name)), element_cell);
            auto element_this_cell = make_cell(element_this_value);
            call_default_constructor(field_class_it->second,
                                     element_this_cell, element->name);
        }
    }
}

void Interpreter::Impl::run_base_constructor(const FunctionDeclPtr& decl,
                                             const std::shared_ptr<Cell>& this_cell) {
    if (!decl || !decl->is_constructor) return;
    auto owner_it = classes_.find(decl->owner_class);
    if (owner_it == classes_.end() || !owner_it->second) return;
    const ClassDeclPtr& cls = owner_it->second;
    if (!cls->has_base) return;
    auto base_it = classes_.find(cls->base_name);
    if (base_it == classes_.end()) {
        fail("E_RUNTIME_CONSTRUCT", "unknown base class '" + cls->base_name + "'");
    }
    const ClassDeclPtr& base = base_it->second;
    const MemberInit* base_init = nullptr;
    for (const MemberInit& init : decl->member_inits) {
        if (init.is_base) {
            base_init = &init;
            break;
        }
    }
    if (base_init && base_init->constructor) {
        call_constructor_with_args(base_init->constructor, base_init->args,
                                   base_init->arg_present, this_cell);
    } else if (base_init && base_init->implicit_move) {
        if (base_init->args.empty() || !base_init->args[0]) {
            fail("E_RUNTIME_CONSTRUCT",
                 "implicit base move has no source expression");
        }
        Value source_value = eval(base_init->args[0]);
        if (!this_cell || this_cell->value.kind != ValueKind::Pointer ||
            !this_cell->value.cell ||
            this_cell->value.cell->value.kind != ValueKind::Class) {
            fail("E_RUNTIME_CONSTRUCT",
                 "base move target is not a class object");
        }
        copy_class_value(source_value, this_cell->value.cell->value,
                         makeClassType(base->name), true, false, true);
    } else {
        std::string dynamic_class;
        if (this_cell && this_cell->value.type) dynamic_class = this_cell->value.type->name;
        call_default_constructor(base, this_cell, dynamic_class);
    }
}

std::shared_ptr<Cell> Interpreter::Impl::construct_class_object(
    const VariableDeclPtr& variable, bool register_destructor) {
    TypePtr type = variable->type;
    auto class_it = classes_.find(type->name);
    if (class_it == classes_.end()) {
        fail("E_RUNTIME_CONSTRUCT", "unknown class type '" + type->name + "'");
    }
    auto object_cell = make_cell(default_value(type));
    Value this_value;
    this_value.type = makePointer(makeClassType(type->name));
    this_value.kind = ValueKind::Pointer;
    this_value.cell = object_cell;
    auto this_cell = make_cell(this_value);

    if (variable->copy_init) {
        if (!variable->copy_source) {
            fail("E_RUNTIME_CONSTRUCT",
                 "class copy initialization has no source expression");
        }
        const bool source_lvalue = is_lvalue_expr(variable->copy_source);
        Value source_value;
        std::shared_ptr<Cell> source_cell;
        if (source_lvalue) {
            LValue source = eval_lvalue(variable->copy_source);
            if (!source.cell) {
                fail("E_RUNTIME_CONSTRUCT",
                     "class copy source has no storage");
            }
            source_cell = source.cell;
            source_value = source_cell->value;
        } else {
            // A class rvalue (function return value or constructed value)
            // cannot bind to a non-const reference. The checker only selects
            // C(const C&) for such a source; the value is materialized in a
            // non-owning carrier cell for the copy.
            source_value = eval(variable->copy_source);
            source_cell = make_cell(source_value);
        }
        if (variable->constructor) {
            // A user-declared copy constructor C(const C&)/C(C&) selected by
            // the checker. No default constructor runs.
            std::vector<Value> ctor_args(1, source_value);
            std::vector<std::shared_ptr<Cell>> ctor_cells(1, source_cell);
            call_user_function(variable->constructor, ctor_args, ctor_cells,
                               this_cell);
        } else {
            // Implicit memberwise copy. The object was created by
            // default_value (zero fields) without running any default
            // constructor; overwrite the fields from the source's class
            // lvalue/rvalue storage.
            const bool source_const = variable->copy_source_const;
            copy_class_value(source_value, object_cell->value, type, true,
                             source_const,
                             variable->copy_rvalue && !source_const);
        }
    } else if (variable->constructor) {
        call_constructor_with_args(variable->constructor, variable->ctor_args,
                                   variable->ctor_arg_present, this_cell);
    } else if (variable->has_ctor_init) {
        fail("E_RUNTIME_UNDEFINED_CTOR",
             "class '" + type->name + "' has no constructor to call");
    } else {
        call_default_constructor(class_it->second, this_cell, type->name);
    }

    if (register_destructor && class_needs_destruction(type->name)) {
        if (destruction_scopes_.empty()) {
            fail("E_RUNTIME_SCOPE", "no active local scope for class object");
        }
        DestructionEntry entry;
        entry.object = object_cell;
        entry.class_name = type->name;
        destruction_scopes_.back().push_back(std::move(entry));
    }
    return object_cell;
}

Value Interpreter::Impl::construct_class_array_local_value(
    const VariableDeclPtr& variable) {
    if (!variable || !variable->type ||
        variable->type->kind != TypeKind::Array || !variable->type->element ||
        variable->type->element->kind != TypeKind::Class) {
        fail("E_RUNTIME_INIT",
             "class array declaration has no class array type");
    }
    if (variable->has_ctor_init) {
        fail("E_RUNTIME_INIT",
             "class arrays do not take constructor arguments");
    }
    if (variable->init && variable->init->kind != ExprKind::InitList) {
        fail("E_RUNTIME_INIT",
             "class arrays must be initialized with an aggregate "
             "initializer list");
    }
    // Supplied elements construct in source order; omitted elements
    // default-construct in index order. Destructor entries are registered
    // afterwards in index order so scope exit destroys the array in reverse
    // index order (matching the lowered program).
    Value value = default_value(variable->type);
    if (value.kind == ValueKind::Array && value.array) {
        const TypePtr& element_type = variable->type->element;
        if (variable->init) {
            std::vector<bool> supplied(value.array->elements.size(), false);
            std::vector<std::size_t> arg_targets(
                variable->init->args.size(), 0);
            for (std::size_t i = 0; i < variable->init->args.size(); ++i) {
                const int64_t target =
                    initializer_target_index(variable->init, i);
                if (target < 0 ||
                    static_cast<std::size_t>(target) >=
                        value.array->elements.size()) {
                    fail("E_RUNTIME_INIT",
                         "initializer target is out of range for class array '" +
                             variable->name + "'");
                }
                arg_targets[i] = static_cast<std::size_t>(target);
                supplied[arg_targets[i]] = true;
            }
            for (std::size_t i = 0; i < variable->init->args.size(); ++i) {
                const ExprPtr& arg = variable->init->args[i];
                const std::size_t target = arg_targets[i];
                if (arg &&
                    !(arg->kind == ExprKind::NullLiteral &&
                      arg->null_value)) {
                    auto element_cell = make_cell(default_value(element_type));
                    construct_class_array_variable_element_value(
                        element_cell, element_type, arg);
                    value.array->elements[target] = element_cell;
                } else {
                    value.array->elements[target] =
                        construct_class_array_element(
                            element_type, variable->constructor, false);
                }
            }
            for (std::size_t i = 0; i < value.array->elements.size(); ++i) {
                if (supplied[i]) continue;
                value.array->elements[i] = construct_class_array_element(
                    element_type, variable->constructor, false);
            }
            if (class_needs_destruction(element_type->name)) {
                if (destruction_scopes_.empty()) {
                    fail("E_RUNTIME_SCOPE",
                         "no active local scope for class array");
                }
                for (const std::shared_ptr<Cell>& element :
                     value.array->elements) {
                    DestructionEntry entry;
                    entry.object = element;
                    entry.class_name = element_type->name;
                    destruction_scopes_.back().push_back(std::move(entry));
                }
            }
        } else {
            for (std::size_t i = 0; i < value.array->elements.size(); ++i) {
                value.array->elements[i] = construct_class_array_element(
                    element_type, variable->constructor, true);
            }
        }
    }
    return value;
}

std::shared_ptr<Cell> Interpreter::Impl::construct_class_array_element(
    TypePtr element_type, const FunctionDeclPtr& selected_ctor,
    bool register_destructor) {
    if (!element_type || element_type->kind != TypeKind::Class) {
        fail("E_RUNTIME_CONSTRUCT",
             "class array element has no class type");
    }
    auto class_it = classes_.find(element_type->name);
    if (class_it == classes_.end()) {
        fail("E_RUNTIME_CONSTRUCT",
             "unknown class type '" + element_type->name + "'");
    }
    auto object_cell = make_cell(default_value(element_type));
    Value this_value;
    this_value.type = makePointer(makeClassType(element_type->name));
    this_value.kind = ValueKind::Pointer;
    this_value.cell = object_cell;
    auto this_cell = make_cell(this_value);

    if (selected_ctor) {
        // Class array declarations have no constructor argument list; the
        // checker-selected constructor is the zero-argument/default one. The
        // empty argument vectors let call_constructor_with_args validate that
        // every parameter is actually defaulted.
        std::vector<ExprPtr> no_args;
        std::vector<unsigned char> no_present;
        call_constructor_with_args(selected_ctor, no_args, no_present, this_cell);
    } else {
        call_default_constructor(class_it->second, this_cell,
                                 element_type->name);
    }

    if (register_destructor && class_needs_destruction(element_type->name)) {
        if (destruction_scopes_.empty()) {
            fail("E_RUNTIME_SCOPE",
                 "no active local scope for class array element");
        }
        DestructionEntry entry;
        entry.object = object_cell;
        entry.class_name = element_type->name;
        destruction_scopes_.back().push_back(std::move(entry));
    }
    return object_cell;
}

bool Interpreter::Impl::class_has_virtual_destructor(
    const std::string& class_name) const {
    std::string current = class_name;
    for (int guard = 0; guard < 64 && !current.empty(); ++guard) {
        auto it = classes_.find(current);
        if (it == classes_.end() || !it->second) break;
        const ClassDeclPtr& cls = it->second;
        // The checker marks an overriding destructor virtual (and a
        // destructor that inherits a virtual base destructor only through the
        // base edge), so walking the chain covers a derived class without its
        // own destructor.
        if (cls->dtor && cls->dtor->is_virtual) return true;
        if (!cls->has_base) break;
        current = cls->base_name;
    }
    return false;
}

Value Interpreter::Impl::eval_ctor_call(const ExprPtr& expr) {
    if (!expr->callee || !expr->callee->is_constructor) {
        fail("E_RUNTIME_CONSTRUCT",
             "conversion constructor call has no selected constructor");
    }
    if (!expr->type || expr->type->kind != TypeKind::Class) {
        fail("E_RUNTIME_CONSTRUCT",
             "conversion constructor call has no class target type");
    }
    auto class_it = classes_.find(expr->type->name);
    if (class_it == classes_.end()) {
        fail("E_RUNTIME_CONSTRUCT",
             "unknown class type '" + expr->type->name +
                 "' for a conversion constructor");
    }
    const TypePtr storage_type = makeClassType(expr->type->name);
    auto object_cell = make_cell(default_value(storage_type));
    Value this_value;
    this_value.type = makePointer(storage_type);
    this_value.kind = ValueKind::Pointer;
    this_value.cell = object_cell;
    auto this_cell = make_cell(this_value);
    call_constructor_with_args(expr->callee, expr->args, expr->arg_present,
                               this_cell);
    Value result = object_cell->value;
    return materialize_class_temporary(result, storage_type);
}

Value Interpreter::Impl::eval_new(const ExprPtr& expr) {
    if (!expr->target_type) {
        fail("E_RUNTIME_NEW", "new requires a target type");
    }
    // M1D-B2b: `new T` / `new T[n]` for non-class T. One object is a heap cell
    // holding the default value of T (zero for scalars/pointers, zeroed fields
    // for structs); an array is one heap cell whose value is an ArrayStorage of
    // n default-initialized element cells. Both return the object/first-element
    // pointer and are released by the same delete path.
    if (expr->target_type->kind != TypeKind::Class) {
        const TypePtr& element_type = expr->target_type;
        if (element_type->kind == TypeKind::Void ||
            element_type->kind == TypeKind::Reference) {
            fail("E_RUNTIME_NEW",
                 "new of void/reference is not supported at run time");
        }
        std::shared_ptr<Cell> object_cell;
        if (expr->is_array_new) {
            if (!expr->array_count) {
                fail("E_RUNTIME_NEW", "new array has no element count");
            }
            const Value count_value = eval(expr->array_count);
            if (!is_integer(count_value.type)) {
                fail("E_RUNTIME_TYPE",
                     "new[] element count is not an integer value");
            }
            if (count_value.integer < 0) {
                fail("E_RUNTIME_OUT_OF_MEMORY",
                     "new[] element count is negative");
            }
            const int64_t count = count_value.integer;
            // The interpreter and the D37 engines share the 24-bit address
            // offset limit: an allocation larger than this is an out-of-memory
            // runtime error, never a null pointer or a host allocation failure.
            const int64_t element_size = physical_size_of(element_type);
            if (element_size <= 0 ||
                count > static_cast<int64_t>(0xFFFFFF) / element_size) {
                fail("E_RUNTIME_OUT_OF_MEMORY",
                     "new[] allocation exceeds the addressable heap limit");
            }
            Value array_value;
            array_value.type = makeArray(element_type, count);
            array_value.kind = ValueKind::Array;
            array_value.array = std::make_shared<ArrayStorage>();
            array_value.array->element_size = element_size;
            array_value.array->elements.reserve(
                static_cast<std::size_t>(count));
            for (int64_t i = 0; i < count; ++i) {
                array_value.array->elements.push_back(
                    make_cell(default_value(element_type)));
            }
            // M1D-B2b: every heap-allocated struct element default-constructs
            // its class fields.
            if (element_type->kind == TypeKind::Struct &&
                type_contains_class_value(element_type)) {
                for (const std::shared_ptr<Cell>& element :
                     array_value.array->elements) {
                    default_construct_cell_value(element, element_type);
                }
            }
            object_cell = make_cell(Value{});
            array_value.array->heap_owner = object_cell;
            object_cell->value = std::move(array_value);
        } else {
            object_cell = make_cell(default_value(element_type));
            if (element_type->kind == TypeKind::Struct &&
                type_contains_class_value(element_type)) {
                default_construct_cell_value(object_cell, element_type);
            }
        }
        object_cell->heap = true;
        object_cell->alive = true;
        return make_pointer_to(makePointer(element_type), object_cell);
    }
    const TypePtr class_type = makeClassType(expr->target_type->name);
    auto class_it = classes_.find(class_type->name);
    if (class_it == classes_.end() || !class_it->second) {
        fail("E_RUNTIME_NEW", "unknown class type '" + class_type->name + "'");
    }
    if (expr->is_array_new) {
        // M1D-B2b: `new C[n]`. One heap-owned array storage holds n separately
        // constructed class cells; the returned pointer names element 0. The
        // allocation's length is the storage element count, which delete reads
        // back to destroy the elements in reverse index order before releasing
        // the storage. A zero count is valid and creates no element.
        if (!expr->array_count) {
            fail("E_RUNTIME_NEW", "new class array has no element count");
        }
        const Value count_value = eval(expr->array_count);
        if (!is_integer(count_value.type)) {
            fail("E_RUNTIME_TYPE",
                 "new class array element count is not an integer value");
        }
        if (count_value.integer < 0) {
            fail("E_RUNTIME_OUT_OF_MEMORY",
                 "new class array element count is negative");
        }
        const int64_t count = count_value.integer;
        const int64_t element_size = physical_size_of(class_type);
        if (element_size <= 0 ||
            count > static_cast<int64_t>(0xFFFFFF) / element_size) {
            fail("E_RUNTIME_OUT_OF_MEMORY",
                 "new class array exceeds the addressable heap limit");
        }
        Value array_value;
        array_value.type = makeArray(class_type, count);
        array_value.kind = ValueKind::Array;
        array_value.array = std::make_shared<ArrayStorage>();
        array_value.array->element_size = element_size;
        array_value.array->elements.reserve(static_cast<std::size_t>(count));
        // Each element is default-constructed with the checker-selected
        // zero-argument constructor (or the implicit base chain); no
        // destructor is registered with the local scope because the heap
        // allocation owns the elements until delete.
        for (int64_t i = 0; i < count; ++i) {
            array_value.array->elements.push_back(
                construct_class_array_element(class_type, expr->callee, false));
        }
        auto owner = make_cell(Value{});
        array_value.array->heap_owner = owner;
        const std::shared_ptr<ArrayStorage> storage = array_value.array;
        owner->value = std::move(array_value);
        owner->heap = true;
        owner->alive = true;
        // The pointer names element 0 through the array storage (so p[i]
        // indexes it) and also holds the heap container cell strongly, keeping
        // the allocation — and its owning length — alive exactly like the
        // non-class new T[n] pointer's container cell.
        Value pointer = make_pointer_to_element(makePointer(class_type), storage, 0);
        pointer.cell = owner;
        return pointer;
    }
    auto object_cell = make_cell(default_value(class_type));
    object_cell->heap = true;
    object_cell->alive = true;
    Value this_value;
    this_value.type = makePointer(class_type);
    this_value.kind = ValueKind::Pointer;
    this_value.cell = object_cell;
    auto this_cell = make_cell(this_value);

    if (expr->new_move_init) {
        // M1D-B2b: new C(make()) with no user move constructor uses the
        // implicit memberwise move; no default constructor runs.
        if (expr->args.empty() || !expr->args[0]) {
            fail("E_RUNTIME_NEW",
                 "new class move initialization has no source expression");
        }
        Value source_value = eval(expr->args[0]);
        copy_class_value(source_value, object_cell->value, class_type, true,
                         false, true);
    } else if (expr->callee) {
        call_constructor_with_args(expr->callee, expr->args, expr->arg_present,
                                   this_cell);
    } else {
        // No user constructor was selected: the checker verified that the
        // implicit default-construction chain is usable.
        call_default_constructor(class_it->second, this_cell, class_type->name);
    }
    const TypePtr pointer_type =
        expr->type ? expr->type : makePointer(class_type);
    return make_pointer_to(pointer_type, object_cell);
}

Value Interpreter::Impl::eval_delete(const ExprPtr& expr) {
    Value pointer = eval(expr->lhs);
    Value result;
    result.type = expr->type ? expr->type : makeScalar(TypeKind::Void);
    result.kind = ValueKind::Void;

    // delete of a null pointer (including a statically null `nullptr`) is a
    // no-op. `delete nullptr` has ValueKind::Null; a typed null pointer has
    // ValueKind::Pointer with no cell.
    if (pointer.kind == ValueKind::Null) return result;
    if (pointer.kind != ValueKind::Pointer) {
        fail("E_RUNTIME_BAD_DELETE",
             "delete operand is not a heap object pointer");
    }
    // A pointer formed as an element address carries array storage instead of
    // the allocation cell. `&p[0]` of a heap array names the allocation start
    // and is accepted through the storage's owner back-link; any other element
    // index (or an element of a non-heap array) is an interior pointer and is
    // rejected.
    const TypePtr pointee_type =
        (pointer.type && pointer.type->kind == TypeKind::Pointer)
            ? pointer.type->element
            : nullptr;
    if (pointer.array) {
        std::shared_ptr<Cell> owner = pointer.array->heap_owner.lock();
        if (!owner || pointer.index != 0 || pointer.byte_offset != 0 ||
            !owner->heap || !owner->alive) {
            fail("E_RUNTIME_BAD_DELETE",
                 "delete operand is an interior pointer, not an allocation "
                 "start");
        }
        // M1D-B2b: `delete p` through C* also names a `new C[n]` allocation.
        // The array storage's element count is the live allocation length;
        // destroy the elements in reverse index order with the same static/
        // virtual destructor semantics as a single object, then release the
        // container. A pointer whose static pointee is a class may only name a
        // class-element array, never a foreign (type-confused) allocation.
        if (pointee_type && pointee_type->kind == TypeKind::Class) {
            if (!owner->value.type ||
                owner->value.type->kind != TypeKind::Array ||
                !owner->value.type->element ||
                owner->value.type->element->kind != TypeKind::Class) {
                fail("E_RUNTIME_BAD_DELETE",
                     "delete operand does not name a live class array "
                     "allocation");
            }
            const std::string static_class = pointee_type->name;
            if (static_class.empty()) {
                fail("E_RUNTIME_BAD_DELETE",
                     "delete operand has no class pointee type");
            }
            for (auto it = owner->value.array->elements.rbegin();
                 it != owner->value.array->elements.rend(); ++it) {
                const std::shared_ptr<Cell>& element = *it;
                if (!element || !element->value.type ||
                    element->value.type->kind != TypeKind::Class) {
                    fail("E_RUNTIME_BAD_DELETE",
                         "delete operand's class array element is not a class "
                         "object");
                }
                std::string chain_class = static_class;
                if (class_has_virtual_destructor(static_class)) {
                    chain_class = element->value.type->name;
                }
                DestructionEntry entry;
                entry.object = element;
                entry.destructors = destructor_chain(chain_class);
                entry.class_name = chain_class;
                run_destructor(entry);
            }
        }
        // M1D-B2b: a heap struct array destroys its class fields in reverse
        // element order before the allocation is released.
        if (pointee_type && pointee_type->kind != TypeKind::Class &&
            type_needs_destruction(pointee_type) &&
            owner->value.kind == ValueKind::Array && owner->value.type &&
            owner->value.type->kind == TypeKind::Array) {
            destroy_struct_value(owner->value, owner->value.type);
        }
        owner->alive = false;
        owner->heap = false;
        owner->value = Value{};
        return result;
    }
    if (!pointer.cell) {
        // Only an actual null pointer is a no-op; an arithmetic offset from
        // null has no allocation start and must not be silently ignored.
        if (pointer_is_null_value(pointer)) return result;
        fail("E_RUNTIME_BAD_DELETE",
             "delete operand is not a live heap object pointer");
    }
    if (pointer.byte_offset != 0) {
        fail("E_RUNTIME_BAD_DELETE",
             "delete operand is an interior pointer, not an allocation start");
    }
    const std::shared_ptr<Cell>& target = pointer.cell;
    if (!target->heap || !target->alive || !target->value.type) {
        fail("E_RUNTIME_BAD_DELETE",
             "delete operand is not a live heap object pointer (it may be a "
             "local/global object, an already-deleted object, or otherwise "
             "not allocated by new)");
    }
    if (!pointee_type) {
        fail("E_RUNTIME_BAD_DELETE",
             "delete operand has no pointee type");
    }
    if (pointee_type->kind != TypeKind::Class) {
        // M1D-B2b: a non-class allocation has no destructor chain, except a
        // struct whose class fields must be destroyed. Release the cell
        // (object, array container or scalar/struct object) and leave a
        // non-heap tombstone so a stale delete is rejected.
        if (type_needs_destruction(pointee_type)) {
            if (target->value.kind == ValueKind::Array &&
                target->value.type &&
                target->value.type->kind == TypeKind::Array) {
                destroy_struct_value(target->value, target->value.type);
            } else if (target->value.kind == ValueKind::Struct &&
                       pointee_type->kind == TypeKind::Struct) {
                destroy_struct_value(target->value, pointee_type);
            }
        }
        target->alive = false;
        target->heap = false;
        target->value = Value{};
        return result;
    }
    if (target->value.type->kind != TypeKind::Class) {
        fail("E_RUNTIME_BAD_DELETE",
             "delete operand does not name a live class object allocation");
    }
    std::string static_class = pointee_type->name;
    if (static_class.empty()) {
        fail("E_RUNTIME_BAD_DELETE",
             "delete operand has no class pointee type");
    }
    // C++ virtual-destructor rule (M1C): a virtual destructor in the static
    // class dispatches to the dynamic class; a non-virtual destructor runs the
    // static class's destruction chain.
    std::string chain_class = static_class;
    if (class_has_virtual_destructor(static_class)) {
        chain_class = target->value.type->name;
    }
    DestructionEntry entry;
    entry.object = target;
    entry.destructors = destructor_chain(chain_class);
    entry.class_name = chain_class;
    run_destructor(entry);
    // Release the object: its fields are dropped and the cell becomes a
    // non-heap tombstone so a second delete fails instead of double-freeing.
    target->alive = false;
    target->heap = false;
    target->value = Value{};
    return result;
}

void Interpreter::Impl::declare_local(const std::string& name, std::shared_ptr<Cell> cell) {
    if (scopes_.empty()) fail("E_RUNTIME_SCOPE", "no active local scope");
    scopes_.back()[name] = std::move(cell);
}

std::shared_ptr<Cell> Interpreter::Impl::local_cell(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) return found->second;
    }
    return nullptr;
}

std::shared_ptr<Cell> Interpreter::Impl::global_cell(const std::string& name) const {
    auto it = globals_.find(name);
    return it == globals_.end() ? nullptr : it->second;
}

std::shared_ptr<Cell> Interpreter::Impl::lookup_variable(const std::string& name) const {
    if (auto cell = local_cell(name)) return cell;
    return global_cell(name);
}

bool Interpreter::Impl::is_lvalue_expr(const ExprPtr& expr) const {
    if (!expr) return false;
    switch (expr->kind) {
    case ExprKind::Name:
        return true;
    case ExprKind::StringLiteral:
        // M1E: the literal names a static read-only array object.
        return true;
    case ExprKind::Index:
        return true;
    case ExprKind::Member:
        // `f().field` where f returns a value is not an addressable lvalue:
        // the member access must read from a materialized temporary copy.
        // `p->field` is always an lvalue (it names storage through p).
        return expr->arrow || is_lvalue_expr(expr->lhs);
    case ExprKind::Call: {
        if (expr->indirect_call) {
            TypePtr function = expr->lhs ? expr->lhs->type : nullptr;
            return function && function->kind == TypeKind::Function && function->element &&
                   function->element->kind == TypeKind::Reference &&
                   !function->element->is_rvalue;
        }
        return expr->callee && expr->callee->return_type &&
               expr->callee->return_type->kind == TypeKind::Reference &&
               !expr->callee->return_type->is_rvalue;
    }
    case ExprKind::Unary:
        return expr->op == "*";
    case ExprKind::Assign:
        // A class assignment evaluates to the receiver lvalue.
        return expr->lhs && expr->lhs->type &&
               expr->lhs->type->kind == TypeKind::Class;
    default:
        return false;
    }
}

LValue Interpreter::Impl::eval_lvalue(const ExprPtr& expr) {
    if (!expr) fail("E_RUNTIME_LVALUE", "missing lvalue expression");

    if (expr->kind == ExprKind::Assign && expr->lhs && expr->lhs->type &&
        expr->lhs->type->kind == TypeKind::Class) {
        LValue target;
        eval_assign(expr, &target);
        if (!target.cell) {
            fail("E_RUNTIME_LVALUE", "class assignment has no receiver lvalue");
        }
        return target;
    }

    if (expr->kind == ExprKind::Call) {
        if (expr->indirect_call) {
            TypePtr function = expr->lhs ? expr->lhs->type : nullptr;
            if (!function || function->kind != TypeKind::Function || !function->element ||
                function->element->kind != TypeKind::Reference ||
                function->element->is_rvalue) {
                fail("E_RUNTIME_LVALUE", "function call is not an lvalue reference result");
            }
        } else if (!expr->callee || !expr->callee->return_type ||
                   expr->callee->return_type->kind != TypeKind::Reference ||
                   expr->callee->return_type->is_rvalue) {
            fail("E_RUNTIME_LVALUE", "function call is not an lvalue reference result");
        }
        Value value = eval_call(expr);
        if (value.kind != ValueKind::Reference || !value.cell) {
            fail("E_RUNTIME_REFERENCE", "reference-returning function returned no target");
        }
        LValue result;
        result.cell = value.cell;
        return result;
    }

    if (expr->kind == ExprKind::StringLiteral) {
        // M1E: the static string object is an lvalue; indexing, address-of and
        // reference binding observe its storage directly. The checker keeps
        // every write path rejected through the literal's const element type.
        LValue result;
        result.cell = string_literal_cell(expr);
        return result;
    }

    if (expr->kind == ExprKind::Name) {
        const std::string& name =
            expr->resolved_name.empty() ? expr->name : expr->resolved_name;
        auto cell = lookup_variable(name);
        if (!cell) fail("E_RUNTIME_UNDECLARED", "undeclared variable '" + name + "'");
        LValue result;
        result.cell = cell;
        return result;
    }

    if (expr->kind == ExprKind::Unary && expr->op == "*") {
        Value pointer = eval(expr->lhs);
        std::shared_ptr<Cell> cell = dereference(pointer);
        LValue result;
        result.cell = cell;
        if (pointer.array) {
            result.array = pointer.array;
            result.index = pointer.index;
        }
        return result;
    }

    if (expr->kind == ExprKind::Index) {
        Value base;
        if (is_lvalue_expr(expr->lhs)) {
            LValue base_lvalue = eval_lvalue(expr->lhs);
            base = base_lvalue.cell->value;
        } else {
            base = eval(expr->lhs);
        }
        int64_t index = 0;
        Value index_value = eval(expr->rhs);
        if (!is_integer(index_value.type)) {
            fail("E_RUNTIME_INDEX", "array index is not an integer");
        }
        index = index_value.integer;

        if (base.kind == ValueKind::Array) {
            if (index < 0 || static_cast<std::size_t>(index) >= base.array->elements.size()) {
                fail("E_RUNTIME_BOUNDS", "array index out of bounds");
            }
            LValue result;
            result.cell = base.array->elements[static_cast<std::size_t>(index)];
            result.array = base.array;
            result.index = index;
            return result;
        }
        if (base.kind == ValueKind::Pointer) {
            if (base.array) {
                if (base.byte_offset != 0) {
                    fail("E_RUNTIME_BOUNDS",
                         "pointer index is not at an element boundary");
                }
                const int64_t absolute = base.index + index;
                if (absolute < 0 ||
                    static_cast<std::size_t>(absolute) >= base.array->elements.size()) {
                    fail("E_RUNTIME_BOUNDS", "pointer index out of bounds");
                }
                LValue result;
                result.cell = base.array->elements[static_cast<std::size_t>(absolute)];
                result.array = base.array;
                result.index = absolute;
                return result;
            }
            if (base.cell) {
                if (pointer_element_is_array_value(base.type)) {
                    // A pointer to an array object may index element 0 (the
                    // array itself); any other index or byte offset leaves the
                    // object in this cell model.
                    if (index == 0 && base.byte_offset == 0) {
                        LValue result;
                        result.cell = base.cell;
                        return result;
                    }
                    fail("E_RUNTIME_BOUNDS", "pointer index out of bounds");
                }
                if (base.cell->value.kind == ValueKind::Array &&
                    base.cell->value.array) {
                    // Pointer cast into an aggregate cell: index the
                    // aggregate's array storage element-wise. Pointer
                    // arithmetic advances the byte offset from the cell start.
                    const int64_t element_size =
                        base.cell->value.array->element_size > 0
                            ? base.cell->value.array->element_size
                            : pointer_stride(base.type);
                    if (element_size <= 0 ||
                        base.byte_offset % element_size != 0) {
                        fail("E_RUNTIME_BOUNDS",
                             "pointer index is not at an element boundary");
                    }
                    const int64_t absolute =
                        base.byte_offset / element_size + index;
                    if (absolute < 0 ||
                        static_cast<std::size_t>(absolute) >=
                            base.cell->value.array->elements.size()) {
                        fail("E_RUNTIME_BOUNDS", "pointer index out of bounds");
                    }
                    LValue result;
                    result.cell = base.cell->value.array
                                      ->elements[static_cast<std::size_t>(absolute)];
                    result.array = base.cell->value.array;
                    result.index = absolute;
                    return result;
                }
                if (index == 0 && base.byte_offset == 0) {
                    LValue result;
                    result.cell = base.cell;
                    return result;
                }
            }
            fail("E_RUNTIME_BOUNDS", "pointer indexing out of bounds");
        }
        fail("E_RUNTIME_INDEX", "indexing requires an array or pointer");
    }

    if (expr->kind == ExprKind::Member) {
        std::shared_ptr<Cell> struct_cell;
        Value struct_value;
        if (expr->arrow) {
            Value pointer = eval(expr->lhs);
            struct_cell = dereference(pointer);
            struct_value = struct_cell->value;
        } else if (is_lvalue_expr(expr->lhs)) {
            struct_cell = eval_lvalue(expr->lhs).cell;
            struct_value = struct_cell->value;
        } else {
            // A value-returning call (or any other non-addressable struct
            // expression) used as a member base: materialize the returned
            // struct value and read the field from that temporary copy. This
            // is the nearest M0 semantics for `make().v`; mutations through
            // the temporary are not observable on the callee's object.
            struct_value = eval(expr->lhs);
        }
        if (struct_value.kind == ValueKind::Struct) {
            auto it = structs_.find(struct_value.type->name);
            if (it == structs_.end()) fail("E_RUNTIME_MEMBER", "unknown struct type");
            for (std::size_t i = 0; i < it->second->fields.size(); ++i) {
                if (it->second->fields[i].name == expr->name) {
                    LValue result;
                    result.cell = struct_value.fields[i];
                    return result;
                }
            }
        } else if (struct_value.kind == ValueKind::Class) {
            auto it = classes_.find(struct_value.type->name);
            if (it == classes_.end()) fail("E_RUNTIME_MEMBER", "unknown class type");
            const std::vector<Field>& fields = class_fields(it->second);
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (fields[i].name == expr->name) {
                    LValue result;
                    result.cell = struct_value.fields[i];
                    return result;
                }
            }
        } else {
            fail("E_RUNTIME_MEMBER", "member access requires a struct or class");
        }
        fail("E_RUNTIME_MEMBER", "unknown member '" + expr->name + "'");
    }

    fail("E_RUNTIME_LVALUE", "expression is not assignable");
}

Value Interpreter::Impl::eval(const ExprPtr& expr) {
    if (!expr) fail("E_RUNTIME_EXPR", "missing expression");
    step();

    switch (expr->kind) {
    case ExprKind::IntLiteral:
        return make_int(expr->type ? expr->type : makeScalar(TypeKind::Int), expr->int_value);
    case ExprKind::FloatLiteral:
        return make_float(expr->type ? expr->type : makeScalar(TypeKind::Double),
                          expr->float_value);
    case ExprKind::BoolLiteral:
        return make_bool(expr->bool_value);
    case ExprKind::CharLiteral:
        return make_int(expr->type ? expr->type : makeScalar(TypeKind::Char), expr->int_value);
    case ExprKind::StringLiteral:
        // M1E: evaluate to the static read-only array value. Decay to a
        // pointer happens in convert() when the context asks for one.
        return read_cell(string_literal_cell(expr));
    case ExprKind::NullLiteral:
        return make_null(expr->type ? expr->type : makeNullType());
    case ExprKind::This: {
        auto cell = local_cell("this");
        if (!cell) fail("E_RUNTIME_THIS", "'this' is not bound in this call");
        return read_cell(cell);
    }
    case ExprKind::Name: {
        if (expr->function_ref) {
            return make_function_value(expr->type ? expr->type : makeScalar(TypeKind::Int),
                                       expr->callee, expr->resolved_name);
        }
        const std::string& name = expr->resolved_name.empty() ? expr->name : expr->resolved_name;
        if (auto cell = lookup_variable(name)) return read_cell(cell);
        auto enum_it = enum_constants_.find(name);
        if (enum_it != enum_constants_.end()) {
            return make_int(expr->type ? expr->type : makeEnumType(enum_it->second.first->name),
                            enum_it->second.second);
        }
        fail("E_RUNTIME_UNDECLARED", "undeclared name '" + name + "'");
    }
    case ExprKind::Unary:
        return eval_unary(expr);
    case ExprKind::Binary:
        return eval_binary(expr);
    case ExprKind::Assign:
        return eval_assign(expr);
    case ExprKind::Ternary:
        return eval_ternary(expr);
    case ExprKind::Call: {
        Value value = eval_call(expr);
        if (value.kind == ValueKind::Reference) return read_cell(value.cell);
        return value;
    }
    case ExprKind::Index:
        return read_cell(eval_lvalue(expr).cell);    case ExprKind::Member:
        return read_cell(eval_lvalue(expr).cell);
    case ExprKind::Cast: {
        Value value = eval(expr->lhs);
        return convert(value, expr->target_type);
    }
    case ExprKind::Sizeof:
        return eval_sizeof(expr);
    case ExprKind::Countof:
        return eval_countof(expr);
    case ExprKind::Alignof:
        return eval_alignof(expr);
    case ExprKind::IncDec:
        return eval_incdec(expr);
    case ExprKind::New:
        return eval_new(expr);
    case ExprKind::Delete:
        return eval_delete(expr);
    case ExprKind::InitList:
        fail("E_RUNTIME_INIT", "initializer list is not an expression");
    }
    fail("E_RUNTIME_EXPR", "unsupported expression");
}

Value Interpreter::Impl::eval_unary(const ExprPtr& expr) {
    if (expr->op == "&") {
        if (expr->lhs && expr->lhs->kind == ExprKind::Name && expr->lhs->function_ref) {
            Value function = make_function_value(
                expr->lhs->type ? expr->lhs->type : makeScalar(TypeKind::Int),
                expr->lhs->callee, expr->lhs->resolved_name);
            return make_pointer_to(expr->type, function_pointer_cell(function));
        }
        LValue lvalue = eval_lvalue(expr->lhs);
        if (lvalue.array) {
            return make_pointer_to_element(expr->type, lvalue.array, lvalue.index);
        }
        return make_pointer_to(expr->type, lvalue.cell);
    }
    if (expr->op == "*") {
        Value pointer = eval(expr->lhs);
        return read_cell(dereference(pointer));
    }

    Value operand = eval(expr->lhs);
    if (expr->op == "!") {
        if (!is_bool(operand.type)) fail("E_RUNTIME_TYPE", "logical not requires bool");
        return make_bool(operand.integer == 0);
    }

    TypePtr type = expr->type ? expr->type : promote_type(operand.type);
    if (is_floating(type)) {
        double value = operand.floating;
        if (expr->op == "-") value = -value;
        return make_float(type, value);
    }
    int64_t value = truncate_integer(operand.integer, type);
    if (expr->op == "-") value = truncate_integer(static_cast<int64_t>(-as_unsigned_bits(value)), type);
    if (expr->op == "~") value = truncate_integer(~value, type);
    return make_int(type, value);
}

Value Interpreter::Impl::eval_ternary(const ExprPtr& expr) {
    Value condition = eval(expr->lhs);
    if (!is_bool(condition.type)) {
        fail("E_RUNTIME_CONDITION", "ternary condition is not bool");
    }
    condition = eval_scoped_expression(condition.integer != 0 ? expr->rhs
                                                              : expr->third);
    // RC-TYP-02 / 04 conditional-operator rules: an array branch decays to the
    // checker-resolved pointer result type.
    decay_array_result(condition, expr->type);
    return condition;
}

Value Interpreter::Impl::eval_binary(const ExprPtr& expr) {
    if (expr->op == "&&" || expr->op == "||") {
        Value left = eval(expr->lhs);
        if (!is_bool(left.type)) fail("E_RUNTIME_TYPE", "logical operator requires bool");
        if (expr->op == "&&") {
            if (left.integer == 0) return make_bool(false);
            Value right = eval_scoped_expression(expr->rhs);
            if (!is_bool(right.type)) fail("E_RUNTIME_TYPE", "logical operator requires bool");
            return make_bool(right.integer != 0);
        }
        if (left.integer != 0) return make_bool(true);
        Value right = eval_scoped_expression(expr->rhs);
        if (!is_bool(right.type)) fail("E_RUNTIME_TYPE", "logical operator requires bool");
        return make_bool(right.integer != 0);
    }

    Value left = eval(expr->lhs);
    Value right = eval(expr->rhs);
    // RC-TYP-02 / RC-EXP-04: plain array operands decay to element pointers
    // in equality, relational ordering and pointer arithmetic value contexts.
    decay_array_operand(left);
    decay_array_operand(right);

    if (expr->op == "==" || expr->op == "!=") {
        if (is_numeric(left.type) && is_numeric(right.type)) {
            TypePtr common = common_type(left.type, right.type);
            left = convert(left, common);
            right = convert(right, common);
            bool equal = is_floating(common) ? left.floating == right.floating
                                             : as_unsigned_bits(left.integer) ==
                                                   as_unsigned_bits(right.integer);
            if (expr->op == "!=") equal = !equal;
            return make_bool(equal);
        }
        if (is_bool(left.type) && is_bool(right.type)) {
            bool equal = left.integer == right.integer;
            if (expr->op == "!=") equal = !equal;
            return make_bool(equal);
        }
        if ((left.kind == ValueKind::Null && right.kind == ValueKind::Pointer) ||
            (right.kind == ValueKind::Null && left.kind == ValueKind::Pointer)) {
            const Value& pointer = left.kind == ValueKind::Pointer ? left : right;
            bool equal = pointer_is_null_value(pointer);
            if (expr->op == "!=") equal = !equal;
            return make_bool(equal);
        }
        if (left.kind == ValueKind::Null && right.kind == ValueKind::Null) {
            return make_bool(expr->op == "==");
        }
        if (left.kind == ValueKind::Pointer && right.kind == ValueKind::Pointer) {
            // M15 + RC-EXP-04: compare canonical object addresses for plain
            // object pointers; once pointer arithmetic has produced an offset
            // (or a one-past address), compare the computed base/offset pair.
            bool equal = pointers_equal(left, right);
            if (expr->op == "!=") equal = !equal;
            return make_bool(equal);
        }
        fail("E_RUNTIME_COMPARE", "operands are not comparable");
    }

    if (expr->op == "<" || expr->op == "<=" || expr->op == ">" || expr->op == ">=") {
        if (left.kind == ValueKind::Pointer ||
            right.kind == ValueKind::Pointer) {
            if (left.kind != ValueKind::Pointer ||
                right.kind != ValueKind::Pointer) {
                fail("E_RUNTIME_COMPARE",
                     "pointer relational comparison requires two pointer "
                     "operands");
            }
            const int comparison = compare_pointers(left, right);
            bool result = false;
            if (expr->op == "<") result = comparison < 0;
            else if (expr->op == "<=") result = comparison <= 0;
            else if (expr->op == ">") result = comparison > 0;
            else result = comparison >= 0;
            return make_bool(result);
        }
        if (!is_numeric(left.type) || !is_numeric(right.type)) {
            fail("E_RUNTIME_COMPARE", "relational operands must be numeric");
        }
        TypePtr common = common_type(left.type, right.type);
        left = convert(left, common);
        right = convert(right, common);
        bool result = false;
        if (is_floating(common)) {
            if (expr->op == "<") result = left.floating < right.floating;
            else if (expr->op == "<=") result = left.floating <= right.floating;
            else if (expr->op == ">") result = left.floating > right.floating;
            else result = left.floating >= right.floating;
        } else if (common->is_unsigned) {
            const uint64_t a = as_unsigned_bits(left.integer);
            const uint64_t b = as_unsigned_bits(right.integer);
            if (expr->op == "<") result = a < b;
            else if (expr->op == "<=") result = a <= b;
            else if (expr->op == ">") result = a > b;
            else result = a >= b;
        } else {
            const int64_t a = left.integer;
            const int64_t b = right.integer;
            if (expr->op == "<") result = a < b;
            else if (expr->op == "<=") result = a <= b;
            else if (expr->op == ">") result = a > b;
            else result = a >= b;
        }
        return make_bool(result);
    }

    if (left.kind == ValueKind::Pointer ||
        right.kind == ValueKind::Pointer) {
        const bool left_pointer = left.kind == ValueKind::Pointer;
        const bool right_pointer = right.kind == ValueKind::Pointer;
        if (expr->op == "+") {
            if (left_pointer && !right_pointer && is_integer(right.type)) {
                return offset_pointer(left, right.integer, expr->type);
            }
            if (right_pointer && !left_pointer && is_integer(left.type)) {
                return offset_pointer(right, left.integer, expr->type);
            }
        } else if (expr->op == "-") {
            if (left_pointer && !right_pointer && is_integer(right.type)) {
                return offset_pointer(left, -right.integer, expr->type);
            }
            if (left_pointer && right_pointer) {
                TypePtr result_type =
                    expr->type ? expr->type : makeScalar(TypeKind::Long);
                return make_int(result_type, pointer_difference(left, right));
            }
        }
        fail("E_RUNTIME_TYPE",
             "unsupported pointer arithmetic operator or operand");
    }

    TypePtr common = common_type(left.type, right.type);
    if (!common) fail("E_RUNTIME_TYPE", "arithmetic operator requires numeric operands");
    left = convert(left, common);
    right = convert(right, common);

    if (is_floating(common)) {
        double a = left.floating;
        double b = right.floating;
        double result = 0.0;
        if (expr->op == "+") result = a + b;
        else if (expr->op == "-") result = a - b;
        else if (expr->op == "*") result = a * b;
        else if (expr->op == "/") result = a / b;
        else fail("E_RUNTIME_TYPE", "unsupported floating operator");
        return make_float(common, result);
    }

    if (expr->op == "/" || expr->op == "%") {
        if (right.integer == 0) fail("E_RUNTIME_DIV_ZERO", "division by zero");
    }

    if (expr->op == "/" || expr->op == "%") {
        if (common->is_unsigned) {
            const uint64_t a = as_unsigned_bits(left.integer);
            const uint64_t b = as_unsigned_bits(right.integer);
            const uint64_t result = expr->op == "/" ? a / b : a % b;
            return make_int(common, static_cast<int64_t>(result));
        }
        const int64_t a = left.integer;
        const int64_t b = right.integer;
        if (b == 0) fail("E_RUNTIME_DIV_ZERO", "division by zero");
        if (b == -1 && a == signed_minimum(common)) {
            fail("E_RUNTIME_OVERFLOW", "integer division overflow");
        }
        const int64_t result = expr->op == "/" ? a / b : a % b;
        return make_int(common, result);
    }

    if (expr->op == "&" || expr->op == "|" || expr->op == "^") {
        const uint64_t a = as_unsigned_bits(left.integer);
        const uint64_t b = as_unsigned_bits(right.integer);
        uint64_t result = 0;
        if (expr->op == "&") result = a & b;
        else if (expr->op == "|") result = a | b;
        else result = a ^ b;
        return make_int(common, static_cast<int64_t>(result));
    }

    if (expr->op == "<<" || expr->op == ">>") {
        const int64_t bits = integer_bits(common);
        if (right.integer < 0 || (bits > 0 && right.integer >= bits)) {
            fail("E_RUNTIME_SHIFT", "shift count out of range");
        }
        if (expr->op == "<<") {
            return make_int(common, static_cast<int64_t>(as_unsigned_bits(left.integer)
                                                         << right.integer));
        }
        if (common->is_unsigned) {
            return make_int(common, static_cast<int64_t>(as_unsigned_bits(left.integer)
                                                         >> right.integer));
        }
        return make_int(common, left.integer >> right.integer);
    }

    if (expr->op == "+") return make_int(common, static_cast<int64_t>(as_unsigned_bits(left.integer) +
                                                                       as_unsigned_bits(right.integer)));
    if (expr->op == "-") return make_int(common, static_cast<int64_t>(as_unsigned_bits(left.integer) -
                                                                       as_unsigned_bits(right.integer)));
    if (expr->op == "*") return make_int(common, static_cast<int64_t>(as_unsigned_bits(left.integer) *
                                                                       as_unsigned_bits(right.integer)));

    fail("E_RUNTIME_TYPE", "unsupported binary operator");
}

Value Interpreter::Impl::eval_assign(const ExprPtr& expr, LValue* target_out) {
    TypePtr target_static = expr->lhs ? expr->lhs->type : nullptr;
    if (target_static && target_static->kind == TypeKind::Class) {
        // M1D-B2b: same-type class assignment. A checker-selected user copy or
        // move assignment operator is called with the target object as `this`
        // and the source bound to its reference parameter; without one the
        // default memberwise copy/move assignment runs. The source is
        // evaluated first (lvalue sources bind their real object; rvalue
        // sources share the temporary's field cells, so a user move
        // assignment can steal from it). The assignment expression evaluates
        // to the receiver lvalue.
        if (expr->op != "=") {
            fail("E_RUNTIME_ASSIGN",
                 "compound assignment on a class object is not supported");
        }
        if (!expr->rhs) {
            fail("E_RUNTIME_ASSIGN",
                 "class assignment has no right-hand expression");
        }
        const FunctionDeclPtr& assign_op = expr->class_assign_op;
        Value source;
        std::shared_ptr<Cell> source_cell;
        if (assign_op) {
            if (assign_op->params.size() != 1 ||
                !assign_op->params[0].type ||
                assign_op->params[0].type->kind != TypeKind::Reference ||
                !assign_op->params[0].type->element) {
                fail("E_RUNTIME_ASSIGN",
                     "selected class assignment operator has no reference "
                     "parameter");
            }
            const TypePtr& param = assign_op->params[0].type;
            if (!param->is_rvalue && is_lvalue_expr(expr->rhs)) {
                LValue source_lvalue = eval_lvalue(expr->rhs);
                source_cell = source_lvalue.cell;
                source = read_cell(source_cell);
            } else {
                source = eval(expr->rhs);
                source_cell = rvalue_argument_cell(source, param->element);
            }
        } else {
            source = eval(expr->rhs);
        }
        LValue target = eval_lvalue(expr->lhs);
        if (!target.cell) {
            fail("E_RUNTIME_ASSIGN",
                 "class assignment target has no storage");
        }
        TypePtr target_type = target.cell->value.type;
        if (!target_type || target_type->kind != TypeKind::Class) {
            fail("E_RUNTIME_ASSIGN",
                 "class assignment target is not a class object");
        }
        // The checker accepts only a same-static-type source and target. At
        // run time the source or target object may be a derived instance
        // reached through a base lvalue (for example
        // `B b; D d; B* p = &d; b = *p;` or `B& r = d; r = b;`). The
        // assignment then writes only the target expression's static class
        // fields and never changes the target object's dynamic type: a fresh
        // B object is sliced to B, while an existing D object assigned
        // through B& keeps its D fields and class id.
        TypePtr static_source = expr->rhs ? expr->rhs->type : nullptr;
        if (!static_source || static_source->kind != TypeKind::Class ||
            static_source->name != target_static->name ||
            source.kind != ValueKind::Class) {
            fail("E_RUNTIME_ASSIGN",
                 "class assignment requires a same-type class object");
        }
        if (assign_op) {
            if (!source_cell) {
                fail("E_RUNTIME_ASSIGN",
                     "class assignment source has no storage");
            }
            TypePtr class_type = makeClassType(target_static->name);
            Value this_value = make_pointer_to(makePointer(class_type),
                                               target.cell);
            auto this_cell = make_cell(this_value);
            std::vector<Value> args(1, source_cell->value);
            std::vector<std::shared_ptr<Cell>> arg_cells(1, source_cell);
            call_user_function(assign_op, args, arg_cells, this_cell);
        } else {
            TypePtr target_class = makeClassType(target_static->name);
            copy_class_value(source, target.cell->value, target_class, false,
                             expr->class_assign_source_const,
                             expr->class_assign_moving);
        }
        if (target_out) *target_out = target;
        return read_cell(target.cell);
    }

    if (target_static && target_static->kind == TypeKind::Struct &&
        type_contains_class_value(target_static)) {
        if (expr->op != "=") {
            fail("E_RUNTIME_ASSIGN",
                 "compound assignment on a struct object is not supported");
        }
        Value source = eval(expr->rhs);
        LValue target = eval_lvalue(expr->lhs);
        if (!target.cell) {
            fail("E_RUNTIME_ASSIGN",
                 "struct assignment target has no storage");
        }
        bool source_const = false;
        bool source_rvalue = false;
        struct_source_annotations(expr->rhs, &source_const, &source_rvalue);
        assign_struct_value(source, target.cell->value, target_static,
                            source_const, source_rvalue,
                            source_rvalue && !source_const);
        if (target_out) *target_out = target;
        return read_cell(target.cell);
    }

    Value source = eval(expr->rhs);
    LValue target = eval_lvalue(expr->lhs);

    TypePtr target_type = target.cell->value.type;
    if (expr->op == "=") {
        write_cell(target.cell, convert(source, target_type));
        return read_cell(target.cell);
    }

    Value old = read_cell(target.cell);
    // RC-EXP-04: pointer compound assignment adds/subtracts an integral
    // element count; the pointer value is the assignment result.
    if (target_type && target_type->kind == TypeKind::Pointer) {
        if (expr->op != "+=" && expr->op != "-=") {
            fail("E_RUNTIME_TYPE",
                 "pointer compound assignment supports only += and -=");
        }
        if (!is_integer(source.type)) {
            fail("E_RUNTIME_TYPE",
                 "pointer compound assignment requires an integral offset");
        }
        const int64_t count = expr->op == "+=" ? source.integer : -source.integer;
        write_cell(target.cell, offset_pointer(old, count, target_type));
        return read_cell(target.cell);
    }
    std::string op = expr->op.substr(0, expr->op.size() - 1);
    Value synthetic_left = old;
    Value synthetic_right = source;
    TypePtr common = common_type(synthetic_left.type, synthetic_right.type);
    if (!common) fail("E_RUNTIME_TYPE", "compound assignment requires numeric operands");
    synthetic_left = convert(synthetic_left, common);
    synthetic_right = convert(synthetic_right, common);

    Value result;
    if (is_floating(common)) {
        double a = synthetic_left.floating;
        double b = synthetic_right.floating;
        if (op == "+") result = make_float(common, a + b);
        else if (op == "-") result = make_float(common, a - b);
        else if (op == "*") result = make_float(common, a * b);
        else if (op == "/") result = make_float(common, a / b);
        else fail("E_RUNTIME_TYPE", "unsupported compound operator");
    } else if (op == "/" || op == "%") {
        if (synthetic_right.integer == 0) fail("E_RUNTIME_DIV_ZERO", "division by zero");
        if (common->is_unsigned) {
            uint64_t a = as_unsigned_bits(synthetic_left.integer);
            uint64_t b = as_unsigned_bits(synthetic_right.integer);
            result = make_int(common, static_cast<int64_t>(op == "/" ? a / b : a % b));
        } else {
            if (synthetic_right.integer == -1 &&
                synthetic_left.integer == signed_minimum(common)) {
                fail("E_RUNTIME_OVERFLOW", "integer division overflow");
            }
            result = make_int(common, op == "/" ? synthetic_left.integer / synthetic_right.integer
                                                : synthetic_left.integer % synthetic_right.integer);
        }
    } else if (op == "&" || op == "|" || op == "^") {
        uint64_t a = as_unsigned_bits(synthetic_left.integer);
        uint64_t b = as_unsigned_bits(synthetic_right.integer);
        uint64_t value = op == "&" ? a & b : (op == "|" ? a | b : a ^ b);
        result = make_int(common, static_cast<int64_t>(value));
    } else if (op == "<<" || op == ">>") {
        int64_t bits = integer_bits(common);
        if (synthetic_right.integer < 0 ||
            (bits > 0 && synthetic_right.integer >= bits)) {
            fail("E_RUNTIME_SHIFT", "shift count out of range");
        }
        if (op == "<<") {
            result = make_int(common, static_cast<int64_t>(as_unsigned_bits(synthetic_left.integer)
                                                           << synthetic_right.integer));
        } else if (common->is_unsigned) {
            result = make_int(common, static_cast<int64_t>(as_unsigned_bits(synthetic_left.integer)
                                                           >> synthetic_right.integer));
        } else {
            result = make_int(common, synthetic_left.integer >> synthetic_right.integer);
        }
    } else if (op == "+") {
        result = make_int(common, static_cast<int64_t>(as_unsigned_bits(synthetic_left.integer) +
                                                       as_unsigned_bits(synthetic_right.integer)));
    } else if (op == "-") {
        result = make_int(common, static_cast<int64_t>(as_unsigned_bits(synthetic_left.integer) -
                                                       as_unsigned_bits(synthetic_right.integer)));
    } else if (op == "*") {
        result = make_int(common, static_cast<int64_t>(as_unsigned_bits(synthetic_left.integer) *
                                                       as_unsigned_bits(synthetic_right.integer)));
    } else {
        fail("E_RUNTIME_TYPE", "unsupported compound operator");
    }

    write_cell(target.cell, convert(result, target_type));
    return read_cell(target.cell);
}

Value Interpreter::Impl::eval_incdec(const ExprPtr& expr) {
    LValue lvalue = eval_lvalue(expr->lhs);
    Value old = read_cell(lvalue.cell);
    TypePtr type = old.type;
    // RC-EXP-04: pointer ++/-- moves by one element of the pointee.
    if (type && type->kind == TypeKind::Pointer) {
        const int64_t count = expr->op == "++" ? 1 : -1;
        Value updated = offset_pointer(old, count,
                                       expr->type ? expr->type : type);
        write_cell(lvalue.cell, updated);
        return expr->prefix ? read_cell(lvalue.cell) : old;
    }
    if (!is_numeric(type)) fail("E_RUNTIME_TYPE", "increment/decrement requires numeric operand");
    Value one = is_floating(type) ? make_float(type, 1.0) : make_int(type, 1);
    TypePtr common = common_type(type, one.type);
    Value updated;
    if (expr->op == "++") {
        if (is_floating(common)) updated = make_float(common, old.floating + one.floating);
        else updated = make_int(common, static_cast<int64_t>(as_unsigned_bits(old.integer) +
                                                              as_unsigned_bits(one.integer)));
    } else {
        if (is_floating(common)) updated = make_float(common, old.floating - one.floating);
        else updated = make_int(common, static_cast<int64_t>(as_unsigned_bits(old.integer) -
                                                              as_unsigned_bits(one.integer)));
    }
    write_cell(lvalue.cell, convert(updated, type));
    return expr->prefix ? read_cell(lvalue.cell) : old;
}

Value Interpreter::Impl::eval_sizeof(const ExprPtr& expr) {
    if (expr->target_type) {
        return make_int(makeScalar(TypeKind::Long, true), size_of(expr->target_type));
    }
    if (!expr->lhs || !expr->lhs->type) {
        fail("E_RUNTIME_SIZEOF", "sizeof expression has no type");
    }
    return make_int(makeScalar(TypeKind::Long, true), size_of(expr->lhs->type));
}

// RC-TYP-10: countof of the currently implemented fixed forms. The operand is
// never evaluated; arrays answer their outermost element count (a nominal over
// a fixed array unwraps to its underlying array) and every other value
// answers 1. The checker already rejected void/function/incomplete operands.
Value Interpreter::Impl::eval_countof(const ExprPtr& expr) {
    TypePtr type = expr->target_type
                       ? expr->target_type
                       : (expr->lhs ? expr->lhs->type : nullptr);
    if (!type) {
        fail("E_RUNTIME_COUNTOF", "countof expression has no type");
    }
    TypePtr array = type;
    int guard = 0;
    while (array && array->kind == TypeKind::Nominal && array->element &&
           ++guard < 64) {
        array = array->element;
    }
    std::int64_t count = 1;
    if (array && array->kind == TypeKind::Array) {
        count = array->array_size < 0 ? 0 : array->array_size;
    }
    return make_int(makeScalar(TypeKind::Long, true), count);
}

// RC-TYP-10: alignof uses the same source-visible alignment convention as the
// checker's sizeof/alignof (logical class/struct layout).
Value Interpreter::Impl::eval_alignof(const ExprPtr& expr) {
    TypePtr type = expr->target_type
                       ? expr->target_type
                       : (expr->lhs ? expr->lhs->type : nullptr);
    if (!type) {
        fail("E_RUNTIME_ALIGNOF", "alignof expression has no type");
    }
    return make_int(makeScalar(TypeKind::Long, true), logical_align_of(type));
}

Value Interpreter::Impl::eval_index(const ExprPtr& expr) {
    return read_cell(eval_lvalue(expr).cell);
}

Value Interpreter::Impl::eval_member(const ExprPtr& expr) {
    return read_cell(eval_lvalue(expr).cell);
}

bool Interpreter::Impl::is_host_function(const std::string& name) const {
    for (const HostFunction& host : hosts_) {
        if (host.name == name) return true;
    }
    return false;
}

Value Interpreter::Impl::eval_call(const ExprPtr& expr) {
    if (expr->ctor_call) {
        return eval_ctor_call(expr);
    }
    if (expr->method_call) {
        const FunctionDeclPtr& static_decl = expr->callee;
        if (!static_decl) {
            fail("E_RUNTIME_UNDEFINED_FUNCTION", "undefined member function");
        }

        Value this_value;
        std::shared_ptr<Cell> this_object;
        if (expr->implicit_this) {
            auto cell = local_cell("this");
            if (!cell) fail("E_RUNTIME_THIS", "'this' is not bound in this call");
            this_value = read_cell(cell);
            if (this_value.kind != ValueKind::Pointer || !this_value.cell) {
                fail("E_RUNTIME_THIS", "'this' is not a valid object pointer");
            }
            this_object = this_value.cell;
        } else {
            const ExprPtr& member = expr->lhs;
            if (!member || member->kind != ExprKind::Member) {
                fail("E_RUNTIME_CALL", "member call does not have a member expression");
            }
            bool receiver_const = static_decl->is_const_method;
            if (member->arrow) {
                Value pointer = eval(member->lhs);
                if (pointer.kind != ValueKind::Pointer) {
                    fail("E_RUNTIME_CALL", "member call receiver is not a pointer");
                }
                this_object = dereference(pointer);
                if (pointer.type && pointer.type->kind == TypeKind::Pointer &&
                    pointer.type->element && pointer.type->element->is_const) {
                    receiver_const = true;
                }
                this_value = make_pointer_to(pointer.type, this_object);
            } else {
                if (is_lvalue_expr(member->lhs)) {
                    LValue receiver = eval_lvalue(member->lhs);
                    this_object = receiver.cell;
                } else {
                    // M1D-B2b: a method call on a class rvalue temporary
                    // (`make().m()`, chained class-returning method calls).
                    // Evaluating the receiver materializes its class return
                    // temporary and registers exactly one destructor in the
                    // current scope; the carrier cell shares the temporary's
                    // field cells, so method side effects reach the object
                    // the destructor sees, and the dynamic class type on the
                    // value drives virtual dispatch.
                    Value receiver_value = eval(member->lhs);
                    if (receiver_value.kind != ValueKind::Class) {
                        fail("E_RUNTIME_CALL",
                             "member call receiver is not a class object");
                    }
                    this_object = make_cell(receiver_value);
                }
                if (!this_object || !this_object->value.type) {
                    fail("E_RUNTIME_CALL", "member call receiver has no type");
                }
                if (this_object->value.type->is_const) {
                    receiver_const = true;
                }
                TypePtr class_type = makeClassType(this_object->value.type->name);
                class_type->is_const = receiver_const;
                this_value = make_pointer_to(makePointer(class_type), this_object);
            }
            if (!this_object->value.type ||
                this_object->value.type->kind != TypeKind::Class) {
                fail("E_RUNTIME_CALL", "member call receiver is not a class object");
            }
            if (member->arrow && this_value.type && this_value.type->element) {
                TypePtr class_type = makeClassType(this_object->value.type->name);
                class_type->is_const = receiver_const;
                this_value.type = makePointer(class_type);
            }
        }
        if (static_decl->is_const_method && this_value.type &&
            this_value.type->kind == TypeKind::Pointer && this_value.type->element) {
            TypePtr class_type = makeClassType(this_value.type->element->name);
            class_type->is_const = true;
            this_value.type = makePointer(class_type);
        }

        std::string dynamic_class;
        if (this_object && this_object->value.type &&
            this_object->value.type->kind == TypeKind::Class) {
            dynamic_class = this_object->value.type->name;
        } else {
            dynamic_class = static_decl->owner_class;
        }
        FunctionDeclPtr decl = virtual_target(static_decl, dynamic_class,
                                              this_object ? this_object.get() : nullptr);
        if (!decl || !decl->has_body) {
            fail("E_RUNTIME_UNDEFINED_FUNCTION", "undefined member function");
        }

        if (expr->args.size() != decl->params.size()) {
            fail("E_RUNTIME_ARGUMENTS", "wrong argument count for member function '" +
                                            decl->name + "'");
        }
        std::vector<Value> args(decl->params.size());
        std::vector<std::shared_ptr<Cell>> arg_cells(decl->params.size());
        for (std::size_t i = 0; i < decl->params.size(); ++i) {
            const TypePtr& param_type = decl->params[i].type;
            const bool present = expr->args[i] != nullptr &&
                                 (i >= expr->arg_present.size() ||
                                  expr->arg_present[i] != 0);
            if (!present) {
                fail("E_RUNTIME_ARGUMENTS", "missing argument for member function '" +
                                                decl->name + "'");
            }
            if (param_type && param_type->kind == TypeKind::Reference) {
                const TypePtr& target = param_type->element;
                const bool const_class_temporary =
                    !param_type->is_rvalue && target && target->is_const &&
                    expr->args[i] && expr->args[i]->type &&
                    (target->kind == TypeKind::Class ||
                     target->kind == TypeKind::Struct) &&
                    (expr->args[i]->type->kind == TypeKind::Class ||
                     expr->args[i]->type->kind == TypeKind::Struct) &&
                    !is_lvalue_expr(expr->args[i]);
                if (param_type->is_rvalue || const_class_temporary) {
                    args[i] = convert(eval(expr->args[i]), target);
                    arg_cells[i] = rvalue_argument_cell(args[i], target);
                } else {
                    arg_cells[i] = eval_lvalue(expr->args[i]).cell;
                }
            } else {
                args[i] = convert_argument(eval(expr->args[i]), param_type);
            }
        }
        bool has_class_param = false;
        for (const Param& param : decl->params) {
            if (param.type &&
                (param.type->kind == TypeKind::Class ||
                 (param.type->kind == TypeKind::Struct &&
                  type_contains_class_value(param.type)))) {
                has_class_param = true;
                break;
            }
        }
        const bool class_return =
            decl->return_type &&
            (decl->return_type->kind == TypeKind::Class ||
             (decl->return_type->kind == TypeKind::Struct &&
              type_contains_class_value(decl->return_type)));
        if (has_class_param || class_return) {
            return invoke_user_function(decl, args, arg_cells,
                                        make_cell(this_value), expr->args,
                                        class_return);
        }
        return call_user_function(decl, args, arg_cells, make_cell(this_value));
    }

    if (!expr->indirect_call) {
        if (!expr->lhs || expr->lhs->kind != ExprKind::Name) {
            fail("E_RUNTIME_CALL", "direct call does not have a function name");
        }
        const std::string& name = expr->lhs->name;

        // Only an unresolved host declaration is the host symbol. A user
        // function with the same source name (for example namespace A's
        // `print`) has a non-null callee and must be called as that function.
        if (!expr->callee && name == "print") {
            if (!is_host_function("print")) {
                fail("E_RUNTIME_HOST_UNBOUND", "print is not bound");
            }
            if (expr->args.size() != 1) fail("E_RUNTIME_ARGUMENTS", "print expects one argument");
            Value value = convert(eval(expr->args[0]), makeScalar(TypeKind::Int));
            if (print_) print_(value.integer);
            return make_int(makeScalar(TypeKind::Int), 0);
        }

        if (!expr->callee && is_host_function(name)) {
            fail("E_RUNTIME_HOST_UNBOUND", "host function '" + name + "' is not bound");
        }

        const FunctionDeclPtr& decl = expr->callee;
        if (!decl || !decl->has_body) {
            fail("E_RUNTIME_UNDEFINED_FUNCTION", "undefined function '" + name + "'");
        }
        if (expr->args.size() > decl->params.size()) {
            fail("E_RUNTIME_ARGUMENTS", "too many arguments for '" + name + "'");
        }

        std::vector<Value> args(decl->params.size());
        std::vector<std::shared_ptr<Cell>> arg_cells(decl->params.size());
        for (std::size_t i = 0; i < decl->params.size(); ++i) {
            const Param& param = decl->params[i];
            const TypePtr& param_type = param.type;
            const bool present = i < expr->args.size() &&
                                 (i >= expr->arg_present.size() || expr->arg_present[i] != 0) &&
                                 expr->args[i] != nullptr;
            if (param_type && param_type->kind == TypeKind::Reference) {
                if (!present) {
                    fail("E_RUNTIME_REFERENCE", "missing reference argument");
                }
                const TypePtr& target = param_type->element;
                const bool const_class_temporary =
                    !param_type->is_rvalue && target && target->is_const &&
                    expr->args[i] && expr->args[i]->type &&
                    (target->kind == TypeKind::Class ||
                     target->kind == TypeKind::Struct) &&
                    (expr->args[i]->type->kind == TypeKind::Class ||
                     expr->args[i]->type->kind == TypeKind::Struct) &&
                    !is_lvalue_expr(expr->args[i]);
                if (param_type->is_rvalue || const_class_temporary) {
                    args[i] = convert(eval(expr->args[i]), target);
                    arg_cells[i] = rvalue_argument_cell(args[i], target);
                } else {
                    arg_cells[i] = eval_lvalue(expr->args[i]).cell;
                }
            } else {
                Value value;
                if (present) {
                    value = eval(expr->args[i]);
                } else if (param.default_value) {
                    value = eval(param.default_value);
                } else {
                    fail("E_RUNTIME_ARGUMENTS", "missing argument for '" + name + "'");
                }
                args[i] = convert_argument(value, param_type);
            }
        }
        bool has_class_param = false;
        for (const Param& param : decl->params) {
            if (param.type &&
                (param.type->kind == TypeKind::Class ||
                 (param.type->kind == TypeKind::Struct &&
                  type_contains_class_value(param.type)))) {
                has_class_param = true;
                break;
            }
        }
        const bool class_return =
            decl->return_type &&
            (decl->return_type->kind == TypeKind::Class ||
             (decl->return_type->kind == TypeKind::Struct &&
              type_contains_class_value(decl->return_type)));
        if (has_class_param || class_return) {
            return invoke_user_function(decl, args, arg_cells, nullptr,
                                        expr->args, class_return);
        }
        return call_user_function(decl, args, arg_cells);
    }

    // Call through a function value / function pointer. The callee was fully
    // selected at compile time; arguments are checked against the function
    // type and defaults are never applied here.
    Value callee = eval(expr->lhs);
    if (callee.kind != ValueKind::Function) {
        fail("E_RUNTIME_CALL", "call target is not a function value");
    }
    TypePtr function_type = callee.type;
    if (!function_type || function_type->kind != TypeKind::Function) {
        function_type = expr->lhs ? expr->lhs->type : nullptr;
    }
    if (!function_type || function_type->kind != TypeKind::Function) {
        fail("E_RUNTIME_CALL", "function value has no function type");
    }
    if (expr->args.size() != function_type->params.size()) {
        fail("E_RUNTIME_ARGUMENTS", "wrong argument count in function value call");
    }

    std::vector<Value> args(function_type->params.size());
    std::vector<std::shared_ptr<Cell>> arg_cells(function_type->params.size());
    for (std::size_t i = 0; i < function_type->params.size(); ++i) {
        const TypePtr& param_type = function_type->params[i];
        const bool present = i < expr->args.size() && expr->args[i] != nullptr &&
                             (i >= expr->arg_present.size() || expr->arg_present[i] != 0);
        if (!present) {
            fail("E_RUNTIME_ARGUMENTS", "missing argument in function value call");
        }
        if (param_type && param_type->kind == TypeKind::Reference) {
            const TypePtr& target = param_type->element;
            const bool const_class_temporary =
                !param_type->is_rvalue && target && target->is_const &&
                expr->args[i] && expr->args[i]->type &&
                (target->kind == TypeKind::Class ||
                 target->kind == TypeKind::Struct) &&
                (expr->args[i]->type->kind == TypeKind::Class ||
                 expr->args[i]->type->kind == TypeKind::Struct) &&
                !is_lvalue_expr(expr->args[i]);
            if (param_type->is_rvalue || const_class_temporary) {
                args[i] = convert(eval(expr->args[i]), target);
                arg_cells[i] = rvalue_argument_cell(args[i], target);
            } else {
                arg_cells[i] = eval_lvalue(expr->args[i]).cell;
            }
        } else {
            args[i] = convert_argument(eval(expr->args[i]), param_type);
        }
    }

    if (callee.function && callee.function->has_body) {
        bool has_class_param = false;
        for (const TypePtr& param : function_type->params) {
            if (param && (param->kind == TypeKind::Class ||
                          (param->kind == TypeKind::Struct &&
                           type_contains_class_value(param)))) {
                has_class_param = true;
                break;
            }
        }
        const bool class_return = function_type->element &&
                                  (function_type->element->kind == TypeKind::Class ||
                                   (function_type->element->kind == TypeKind::Struct &&
                                    type_contains_class_value(
                                        function_type->element)));
        if (has_class_param || class_return) {
            return invoke_user_function(callee.function, args, arg_cells,
                                        nullptr, expr->args, class_return);
        }
        return call_user_function(callee.function, args, arg_cells);
    }
    if (callee.function_name == "print" && is_host_function("print")) {
        if (args.size() != 1) fail("E_RUNTIME_ARGUMENTS", "print expects one argument");
        Value value = convert(args[0], makeScalar(TypeKind::Int));
        if (print_) print_(value.integer);
        return make_int(makeScalar(TypeKind::Int), 0);
    }
    if (!callee.function_name.empty()) {
        fail("E_RUNTIME_HOST_UNBOUND", "host function '" + callee.function_name + "' is not bound");
    }
    fail("E_RUNTIME_NULL_FUNCTION", "call through an empty function value");
}

Value Interpreter::Impl::materialize_class_temporary(Value result,
                                                      const TypePtr& type) {
    if (!type || type->kind != TypeKind::Class) return result;
    // The hidden cell owns the caller's temporary object. The returned Value
    // is a raw aggregate value used by copy initialization/assignment/
    // argument construction; the temporary's destructor runs when its lexical
    // scope exits (a class rvalue therefore has scope lifetime in this
    // language).
    if (class_needs_destruction(type->name)) {
        if (destruction_scopes_.empty()) {
            fail("E_RUNTIME_SCOPE",
                 "no active scope for a class return temporary");
        }
        auto cell = make_cell(result);
        DestructionEntry entry;
        entry.object = cell;
        entry.class_name = type->name;
        destruction_scopes_.back().push_back(std::move(entry));
    }
    return result;
}

void Interpreter::Impl::bind_class_parameter(const Param& param,
                                             const Value& arg,
                                             const FunctionDeclPtr& selected,
                                             bool source_const,
                                             bool moving) {
    const TypePtr& param_type = param.type;
    if (!param_type || param_type->kind != TypeKind::Class) {
        fail("E_RUNTIME_CONSTRUCT",
             "by-value parameter has no class type");
    }
    auto class_it = classes_.find(param_type->name);
    if (class_it == classes_.end() || !class_it->second) {
        fail("E_RUNTIME_CONSTRUCT",
             "unknown class type '" + param_type->name +
                 "' for a by-value parameter");
    }
    // The parameter object is the callee's owning copy; no default
    // constructor runs. A user copy constructor selected by the checker is
    // called, otherwise the implicit memberwise copy is used.
    const TypePtr storage_type = makeClassType(param_type->name);
    auto object_cell = make_cell(default_value(storage_type));
    if (selected) {
        auto source_cell = make_cell(arg);
        std::vector<Value> ctor_args(1, source_cell->value);
        std::vector<std::shared_ptr<Cell>> ctor_cells(1, source_cell);
        Value this_value;
        this_value.type = makePointer(storage_type);
        this_value.kind = ValueKind::Pointer;
        this_value.cell = object_cell;
        auto parameter_this = make_cell(this_value);
        call_user_function(selected, ctor_args, ctor_cells, parameter_this);
    } else {
        copy_class_value(arg, object_cell->value, storage_type, true,
                         source_const, moving && !source_const);
    }
    declare_local(param.name, object_cell);
    if (class_needs_destruction(param_type->name)) {
        if (destruction_scopes_.empty()) {
            fail("E_RUNTIME_SCOPE", "no active scope for a class parameter");
        }
        DestructionEntry entry;
        entry.object = object_cell;
        entry.class_name = param_type->name;
        destruction_scopes_.back().push_back(std::move(entry));
    }
}

Value Interpreter::Impl::invoke_user_function(
    const FunctionDeclPtr& decl, const std::vector<Value>& args,
    const std::vector<std::shared_ptr<Cell>>& arg_cells,
    const std::shared_ptr<Cell>& this_cell,
    const std::vector<ExprPtr>& arg_exprs, bool materialize_return) {
    std::vector<FunctionDeclPtr> class_copy_ctors(decl->params.size());
    std::vector<unsigned char> class_source_const(decl->params.size(), 0);
    std::vector<unsigned char> struct_source_const(decl->params.size(), 0);
    std::vector<unsigned char> struct_source_rvalue(decl->params.size(), 0);
    for (std::size_t i = 0;
         i < decl->params.size() && i < arg_exprs.size(); ++i) {
        if (arg_exprs[i] && arg_exprs[i]->class_copy_checked) {
            class_copy_ctors[i] = arg_exprs[i]->class_copy_ctor;
            class_source_const[i] =
                arg_exprs[i]->class_copy_source_const
                    ? 1
                    : (arg_exprs[i]->class_copy_rvalue ? 2 : 0);
        }
        if (arg_exprs[i]) {
            bool source_const = false;
            bool source_rvalue = false;
            struct_source_annotations(arg_exprs[i], &source_const,
                                      &source_rvalue);
            struct_source_const[i] = source_const ? 1 : 0;
            struct_source_rvalue[i] = source_rvalue ? 1 : 0;
        }
    }
    Value result = call_user_function(decl, args, arg_cells, this_cell,
                                      class_copy_ctors, class_source_const,
                                      struct_source_const,
                                      struct_source_rvalue);
    if (materialize_return && decl->return_type) {
        if (decl->return_type->kind == TypeKind::Class) {
            return materialize_class_temporary(result, decl->return_type);
        }
        if (decl->return_type->kind == TypeKind::Struct &&
            type_contains_class_value(decl->return_type)) {
            return materialize_struct_temporary(result, decl->return_type);
        }
    }
    return result;
}

Value Interpreter::Impl::call_user_function(
    const FunctionDeclPtr& decl, const std::vector<Value>& args,
    const std::vector<std::shared_ptr<Cell>>& arg_cells,
    const std::shared_ptr<Cell>& this_cell,
    const std::vector<FunctionDeclPtr>& class_copy_ctors,
    const std::vector<unsigned char>& class_source_const,
    const std::vector<unsigned char>& struct_source_const,
    const std::vector<unsigned char>& struct_source_rvalue) {
    if (call_depth_ >= kMaxCallDepth) {
        fail("E_RUNTIME_RECURSION", "call depth limit exceeded");
    }
    ++call_depth_;
    push_scope();
    if (this_cell) declare_local("this", this_cell);
    for (std::size_t i = 0; i < decl->params.size(); ++i) {
        const TypePtr& param_type = decl->params[i].type;
        if (param_type && param_type->kind == TypeKind::Reference) {
            if (i >= arg_cells.size() || !arg_cells[i]) {
                pop_scope(false);
                --call_depth_;
                fail("E_RUNTIME_REFERENCE", "missing reference argument");
            }
            declare_local(decl->params[i].name, arg_cells[i]);
        } else if (param_type && param_type->kind == TypeKind::Class) {
            FunctionDeclPtr selected;
            if (i < class_copy_ctors.size()) selected = class_copy_ctors[i];
            // Annotation encoding: 0 non-const copy source, 1 const source,
            // 2 non-const rvalue source (implicit move).
            const unsigned char annotation =
                i < class_source_const.size() ? class_source_const[i] : 0;
            const bool source_const = annotation == 1;
            const bool moving = annotation == 2;
            bind_class_parameter(decl->params[i], args[i], selected,
                                 source_const, moving);
        } else if (param_type && param_type->kind == TypeKind::Struct &&
                   type_contains_class_value(param_type)) {
            const bool source_const =
                i < struct_source_const.size() && struct_source_const[i] != 0;
            const bool source_rvalue =
                i < struct_source_rvalue.size() ? struct_source_rvalue[i] != 0
                                                : true;
            bind_struct_parameter(decl->params[i], args[i], source_const,
                                  source_rvalue);
        } else {
            declare_local(decl->params[i].name, make_cell(clone(args[i])));
        }
    }
    struct ConstructionGuard {
        std::vector<ConstructionContext>& stack;
        ConstructionGuard(std::vector<ConstructionContext>& s,
                          const ConstructionContext& context)
            : stack(s) {
            stack.push_back(context);
        }
        ~ConstructionGuard() { stack.pop_back(); }
    };
    std::unique_ptr<ConstructionGuard> construction_guard;
    if ((decl->is_constructor || decl->is_destructor) && this_cell &&
        this_cell->value.kind == ValueKind::Pointer && this_cell->value.cell) {
        ConstructionContext context;
        context.object = this_cell->value.cell.get();
        context.class_name = decl->owner_class;
        construction_guard =
            std::make_unique<ConstructionGuard>(construction_, context);
    }
    if (decl->is_constructor) {
        if (this_cell) run_base_constructor(decl, this_cell);
        apply_member_initializers(decl);
    }

    TypePtr previous_return_type = current_return_type_;
    current_return_type_ = decl->return_type;

    Value return_value;
    bool returned = false;
    try {
        for (const StmtPtr& stmt : decl->body) {
            eval_statement(stmt);
        }
    } catch (const ReturnSignal& signal) {
        return_value = signal.value;
        returned = true;
    } catch (const ExitSignal&) {
        current_return_type_ = previous_return_type;
        pop_scope(false);
        --call_depth_;
        throw;
    } catch (const RuntimeFailure&) {
        current_return_type_ = previous_return_type;
        pop_scope(false);
        --call_depth_;
        throw;
    } catch (...) {
        current_return_type_ = previous_return_type;
        pop_scope(false);
        --call_depth_;
        throw;
    }

    current_return_type_ = previous_return_type;
    pop_scope(true);
    --call_depth_;

    if (!returned) {
        if (decl->return_type && decl->return_type->kind == TypeKind::Void) {
            Value value;
            value.type = decl->return_type;
            value.kind = ValueKind::Void;
            return value;
        }
        if (decl->name == "main") {
            return make_int(makeScalar(TypeKind::Int), 0);
        }
        fail("E_RUNTIME_NO_RETURN", "function '" + decl->name + "' ended without returning a value");
    }
    if (decl->return_type && decl->return_type->kind == TypeKind::Reference) {
        if (decl->return_type->is_rvalue) {
            return convert(return_value, decl->return_type->element);
        }
        if (return_value.kind != ValueKind::Reference || !return_value.cell) {
            fail("E_RUNTIME_REFERENCE", "reference-returning function did not produce a target");
        }
        return return_value;
    }
    return convert(return_value, decl->return_type);
}

Value Interpreter::Impl::make_class_return_value(const StmtPtr& stmt) {
    // M1D-B2b: copy-construct the return object from the returned class
    // lvalue/expression. A user copy constructor selected by the checker runs;
    // otherwise the implicit memberwise copy is used. No default constructor
    // runs. The return object travels by value to the caller, which
    // materializes and destroys the caller temporary.
    const TypePtr storage_type = makeClassType(current_return_type_->name);
    const bool lvalue = stmt->expr && is_lvalue_expr(stmt->expr);
    std::shared_ptr<Cell> source_cell;
    Value source_value;
    if (lvalue) {
        LValue source = eval_lvalue(stmt->expr);
        source_cell = source.cell;
        source_value = source_cell ? source_cell->value : Value{};
    } else if (stmt->expr) {
        source_value = eval(stmt->expr);
        source_cell = make_cell(source_value);
    }
    auto object_cell = make_cell(default_value(storage_type));
    Value this_value;
    this_value.type = makePointer(storage_type);
    this_value.kind = ValueKind::Pointer;
    this_value.cell = object_cell;
    auto return_this = make_cell(this_value);
    FunctionDeclPtr selected;
    if (stmt->expr && stmt->expr->class_copy_checked) {
        selected = stmt->expr->class_copy_ctor;
    }
    if (selected) {
        std::vector<Value> ctor_args(1, source_value);
        std::vector<std::shared_ptr<Cell>> ctor_cells(1, source_cell);
        call_user_function(selected, ctor_args, ctor_cells, return_this);
    } else {
        const bool source_const =
            stmt->expr && stmt->expr->class_copy_checked
                ? stmt->expr->class_copy_source_const
                : (stmt->expr && stmt->expr->type &&
                   (stmt->expr->type->is_const || !lvalue));
        copy_class_value(source_value, object_cell->value, storage_type, true,
                         source_const,
                         stmt->expr && stmt->expr->class_copy_rvalue &&
                             !source_const);
    }
    return object_cell->value;
}

void Interpreter::Impl::eval_statement(const StmtPtr& stmt) {
    if (!stmt) return;
    switch (stmt->kind) {
    case StmtKind::Block:
        eval_block(stmt);
        break;
    case StmtKind::VarDecl: {
        if (stmt->var->type && stmt->var->type->kind == TypeKind::Class) {
            auto cell = construct_class_object(stmt->var);
            declare_local(stmt->var->name, cell);
            break;
        }
        if (stmt->var->type && stmt->var->type->kind == TypeKind::Array &&
            stmt->var->type->element &&
            stmt->var->type->element->kind == TypeKind::Class) {
            Value value = construct_class_array_local_value(stmt->var);
            declare_local(stmt->var->name, make_cell(std::move(value)));
            break;
        }
        if (stmt->var->type && stmt->var->type->kind == TypeKind::Reference) {
            if (!stmt->var->init) {
                fail("E_RUNTIME_REFERENCE", "reference variable has no initializer");
            }
            LValue target = eval_lvalue(stmt->var->init);
            declare_local(stmt->var->name, target.cell);
            break;
        }
        Value value = init_value(stmt->var->type, stmt->var->init);
        auto local_cell = make_cell(std::move(value));
        if (stmt->var->type &&
            stmt->var->type->kind != TypeKind::Class &&
            type_needs_destruction(stmt->var->type)) {
            if (destruction_scopes_.empty()) {
                fail("E_RUNTIME_SCOPE",
                     "no active local scope for struct object");
            }
            DestructionEntry entry;
            entry.object = local_cell;
            entry.value_type = stmt->var->type;
            destruction_scopes_.back().push_back(std::move(entry));
        }
        declare_local(stmt->var->name, local_cell);
        break;
    }
    case StmtKind::Expr:
        eval(stmt->expr);
        break;
    case StmtKind::If: {
        Value condition = eval(stmt->cond);
        if (!is_bool(condition.type)) fail("E_RUNTIME_CONDITION", "if condition is not bool");
        if (condition.integer != 0) eval_scoped_statement(stmt->then_branch);
        else if (stmt->else_branch) eval_scoped_statement(stmt->else_branch);
        break;
    }
    case StmtKind::While: {
        while (true) {
            Value condition = eval_scoped_expression(stmt->cond);
            if (!is_bool(condition.type)) fail("E_RUNTIME_CONDITION", "while condition is not bool");
            if (condition.integer == 0) break;
            try {
                eval_scoped_statement(stmt->body);
            } catch (const ContinueSignal&) {
                continue;
            } catch (const BreakSignal&) {
                break;
            }
        }
        break;
    }
    case StmtKind::DoWhile: {
        while (true) {
            try {
                eval_scoped_statement(stmt->body);
            } catch (const ContinueSignal&) {
                // fall through to condition
            } catch (const BreakSignal&) {
                break;
            }
            Value condition = eval_scoped_expression(stmt->cond);
            if (!is_bool(condition.type)) fail("E_RUNTIME_CONDITION", "do-while condition is not bool");
            if (condition.integer == 0) break;
        }
        break;
    }
    case StmtKind::For:
        eval_for(stmt);
        break;
    case StmtKind::Switch:
        eval_switch(stmt);
        break;
    case StmtKind::Break:
        throw BreakSignal{};
    case StmtKind::Continue:
        throw ContinueSignal{};
    case StmtKind::Return: {
        if (current_return_type_ && current_return_type_->kind == TypeKind::Reference) {
            if (!stmt->expr) fail("E_RUNTIME_REFERENCE", "reference return has no expression");
            if (current_return_type_->is_rvalue) {
                Value value = eval(stmt->expr);
                throw ReturnSignal{value};
            }
            LValue target = eval_lvalue(stmt->expr);
            Value value;
            value.type = current_return_type_->element;
            value.kind = ValueKind::Reference;
            value.cell = target.cell;
            throw ReturnSignal{value};
        }
        if (current_return_type_ &&
            current_return_type_->kind == TypeKind::Class) {
            throw ReturnSignal{make_class_return_value(stmt)};
        }
        if (current_return_type_ &&
            current_return_type_->kind == TypeKind::Struct &&
            type_contains_class_value(current_return_type_)) {
            throw ReturnSignal{make_struct_return_value(stmt)};
        }
        Value value;
        if (stmt->expr) value = eval(stmt->expr);
        throw ReturnSignal{value};
    }
    case StmtKind::Exit: {
        Value value = eval(stmt->expr);
        if (!is_integer(value.type)) fail("E_RUNTIME_TYPE", "exit code is not an integer");
        throw ExitSignal{static_cast<int>(value.integer & 0xFF)};
    }
    case StmtKind::Empty:
    case StmtKind::Using:
    case StmtKind::Alias:
        break;
    }
}

void Interpreter::Impl::eval_block(const StmtPtr& stmt) {
    push_scope();
    try {
        for (const StmtPtr& child : stmt->statements) {
            eval_statement(child);
        }
    } catch (const ExitSignal&) {
        pop_scope(false);
        throw;
    } catch (const RuntimeFailure&) {
        pop_scope(false);
        throw;
    } catch (...) {
        pop_scope(true);
        throw;
    }
    pop_scope(true);
}

void Interpreter::Impl::eval_scoped_statement(const StmtPtr& stmt) {
    push_scope();
    try {
        eval_statement(stmt);
    } catch (const ExitSignal&) {
        pop_scope(false);
        throw;
    } catch (const RuntimeFailure&) {
        pop_scope(false);
        throw;
    } catch (...) {
        pop_scope(true);
        throw;
    }
    pop_scope(true);
}

Value Interpreter::Impl::eval_scoped_expression(const ExprPtr& expr) {
    push_scope();
    try {
        Value value = eval(expr);
        pop_scope(true);
        return value;
    } catch (const ExitSignal&) {
        pop_scope(false);
        throw;
    } catch (const RuntimeFailure&) {
        pop_scope(false);
        throw;
    } catch (...) {
        pop_scope(true);
        throw;
    }
}

void Interpreter::Impl::eval_for(const StmtPtr& stmt) {
    push_scope();
    try {
        if (stmt->init) eval_statement(stmt->init);
        while (true) {
            if (stmt->cond) {
                Value condition = eval_scoped_expression(stmt->cond);
                if (!is_bool(condition.type)) fail("E_RUNTIME_CONDITION", "for condition is not bool");
                if (condition.integer == 0) break;
            }
            try {
                eval_scoped_statement(stmt->body);
            } catch (const ContinueSignal&) {
                // execute the step below
            } catch (const BreakSignal&) {
                break;
            }
            if (stmt->step) {
                Value ignored = eval_scoped_expression(stmt->step);
                (void)ignored;
            }
        }
    } catch (const ExitSignal&) {
        pop_scope(false);
        throw;
    } catch (const RuntimeFailure&) {
        pop_scope(false);
        throw;
    } catch (...) {
        pop_scope(true);
        throw;
    }
    pop_scope(true);
}

void Interpreter::Impl::eval_switch(const StmtPtr& stmt) {
    Value condition = eval(stmt->cond);
    if (!is_integer(condition.type)) fail("E_RUNTIME_TYPE", "switch condition is not an integer");

    int match = -1;
    int default_index = -1;
    for (std::size_t i = 0; i < stmt->cases.size(); ++i) {
        const SwitchCase& entry = stmt->cases[i];
        if (entry.is_default) {
            default_index = static_cast<int>(i);
        } else if (entry.constant_value == condition.integer) {
            match = static_cast<int>(i);
            break;
        }
    }
    if (match < 0) match = default_index;

    push_scope();
    try {
        if (match >= 0) {
            for (std::size_t i = static_cast<std::size_t>(match);
                 i < stmt->cases.size(); ++i) {
                // M1D-B2b: each case body has its own runtime scope so class
                // return temporaries are destroyed at the end of that case
                // (fallthrough included), matching the D17 lowering. break,
                // continue and return still leave through the existing scope
                // cleanup (which pops this case scope too).
                push_scope();
                try {
                    for (const StmtPtr& body : stmt->cases[i].statements) {
                        eval_statement(body);
                    }
                } catch (const ExitSignal&) {
                    pop_scope(false);
                    throw;
                } catch (const RuntimeFailure&) {
                    pop_scope(false);
                    throw;
                } catch (...) {
                    pop_scope(true);
                    throw;
                }
                pop_scope(true);
            }
        }
    } catch (const BreakSignal&) {
        // break exits the switch
        pop_scope(true);
        return;
    } catch (const ExitSignal&) {
        pop_scope(false);
        throw;
    } catch (const RuntimeFailure&) {
        pop_scope(false);
        throw;
    } catch (...) {
        pop_scope(true);
        throw;
    }
    pop_scope(true);
}

void Interpreter::Impl::setup() {
    for (const TopDecl& top : program_.declarations) {
        switch (top.kind) {
        case TopKind::Struct:
            if (top.struct_decl && top.struct_decl->complete) {
                structs_[top.struct_decl->name] = top.struct_decl;
            }
            break;
        case TopKind::Enum:
            if (top.enum_decl) {
                if (top.enum_decl->complete) enums_[top.enum_decl->name] = top.enum_decl;
                for (const EnumMember& member : top.enum_decl->members) {
                    enum_constants_[top.enum_decl->name + "::" + member.name] = {
                        top.enum_decl, member.value};
                }
            }
            break;
        case TopKind::Type:
            break;
        case TopKind::Class:
            if (top.class_decl && top.class_decl->complete) {
                classes_[top.class_decl->name] = top.class_decl;
            }
            break;
        case TopKind::Function:
            // An out-of-line member definition is interpreted through its
            // class declaration; a member named `main` is not the free entry
            // point.
            if (top.function && !top.function->is_out_of_line &&
                top.function->has_body && top.function->name == "main") {
                main_function_ = top.function;
            }
            break;
        case TopKind::Variable:
            if (top.variable) globals_order_.push_back(top.variable);
            break;
        case TopKind::Using:
        case TopKind::Alias:
            // Declaration-only forms: the checker resolved every name use.
            break;
        }
    }
}

void Interpreter::Impl::initialize_globals() {
    global_destruction_entries_.clear();
    // M1D-B2b: the hidden module initializer is a scope of its own. Class
    // return temporaries materialized while evaluating global initializers
    // (for example class-returning call results passed to constructors) are
    // destroyed at the end of this scope, before module teardown.
    push_scope();
    for (const VariableDeclPtr& variable : globals_order_) {
        Value value = default_value(variable->type);
        globals_[variable->name] = make_cell(std::move(value));
    }
    // Initialize in global declaration order, after every global has its zero/
    // default cell. Class objects are constructed at their declaration point,
    // and reference globals alias their target cell at theirs, so a constructor
    // sees every earlier global (including an earlier reference alias) in the
    // same order the D17 hidden module init function uses.
    for (const VariableDeclPtr& variable : globals_order_) {
        if (variable->type && variable->type->kind == TypeKind::Array &&
            variable->type->element &&
            variable->type->element->kind == TypeKind::Class) {
            // Module-scope class arrays: supplied elements copy/move-construct
            // in source order, omitted elements default-construct in index
            // order, and every element joins the teardown list in index order
            // (teardown itself walks the list in reverse).
            if (variable->has_ctor_init) {
                fail("E_RUNTIME_INIT",
                     "class arrays do not take constructor arguments");
            }
            if (variable->init &&
                variable->init->kind != ExprKind::InitList) {
                fail("E_RUNTIME_INIT",
                     "class arrays must be initialized with an aggregate "
                     "initializer list");
            }
            auto global_it = globals_.find(variable->name);
            if (global_it != globals_.end() && global_it->second &&
                global_it->second->value.kind == ValueKind::Array &&
                global_it->second->value.array) {
                Value& value = global_it->second->value;
                const TypePtr& element_type = variable->type->element;
                const bool destroyable =
                    class_needs_destruction(element_type->name);
                if (variable->init) {
                    std::vector<bool> supplied(value.array->elements.size(),
                                               false);
                    std::vector<std::size_t> arg_targets(
                        variable->init->args.size(), 0);
                    for (std::size_t i = 0;
                         i < variable->init->args.size(); ++i) {
                        const int64_t target = initializer_target_index(
                            variable->init, i);
                        if (target < 0 ||
                            static_cast<std::size_t>(target) >=
                                value.array->elements.size()) {
                            fail("E_RUNTIME_INIT",
                                 "initializer target is out of range for "
                                 "global class array '" + variable->name +
                                     "'");
                        }
                        arg_targets[i] = static_cast<std::size_t>(target);
                        supplied[arg_targets[i]] = true;
                    }
                    for (std::size_t i = 0;
                         i < variable->init->args.size(); ++i) {
                        const ExprPtr& arg = variable->init->args[i];
                        const std::size_t target = arg_targets[i];
                        if (arg &&
                            !(arg->kind == ExprKind::NullLiteral &&
                              arg->null_value)) {
                            auto element_cell =
                                make_cell(default_value(element_type));
                            construct_class_array_variable_element_value(
                                element_cell, element_type, arg);
                            value.array->elements[target] = element_cell;
                        } else {
                            value.array->elements[target] =
                                construct_class_array_element(
                                    element_type, variable->constructor,
                                    false);
                        }
                    }
                    for (std::size_t i = 0;
                         i < value.array->elements.size(); ++i) {
                        if (supplied[i]) continue;
                        value.array->elements[i] = construct_class_array_element(
                            element_type, variable->constructor, false);
                    }
                } else {
                    for (std::size_t i = 0;
                         i < value.array->elements.size(); ++i) {
                        value.array->elements[i] = construct_class_array_element(
                            element_type, variable->constructor, false);
                    }
                }
                if (destroyable) {
                    for (const std::shared_ptr<Cell>& element :
                         value.array->elements) {
                        DestructionEntry entry;
                        entry.object = element;
                        entry.class_name = element_type->name;
                        global_destruction_entries_.push_back(std::move(entry));
                    }
                }
            }
            continue;
        }
        if (variable->type && variable->type->kind == TypeKind::Class) {
            // Construct without the per-scope registration hook; instead
            // record the object in the module-level teardown list in
            // construction order. A class with no concrete destructor body
            // (including every trivial class) adds no entry, so it gains no
            // destructor call.
            auto cell = construct_class_object(variable, false);
            globals_[variable->name] = cell;
            if (class_needs_destruction(variable->type->name)) {
                DestructionEntry entry;
                entry.object = cell;
                entry.class_name = variable->type->name;
                global_destruction_entries_.push_back(std::move(entry));
            }
            continue;
        }
        // M1D-B2b: module-scope struct (and struct-array) objects construct
        // their class fields at their declaration point and join the module
        // teardown list in construction order. A declaration without an
        // initializer still default-constructs every class field.
        if (variable->type && variable->type->kind != TypeKind::Class &&
            type_contains_class_value(variable->type)) {
            auto global_it = globals_.find(variable->name);
            if (global_it == globals_.end() || !global_it->second) {
                fail("E_RUNTIME_INIT",
                     "global struct '" + variable->name + "' has no storage");
            }
            if (variable->init) {
                Value value = init_value(variable->type, variable->init);
                write_cell(global_it->second, value);
            } else {
                default_construct_cell_value(global_it->second,
                                             variable->type);
            }
            if (type_needs_destruction(variable->type)) {
                DestructionEntry entry;
                entry.object = global_it->second;
                entry.value_type = variable->type;
                global_destruction_entries_.push_back(std::move(entry));
            }
            continue;
        }
        if (!variable->init) continue;
        if (variable->type && variable->type->kind == TypeKind::Reference) {
            LValue target = eval_lvalue(variable->init);
            globals_[variable->name] = target.cell;
            continue;
        }
        Value value = init_value(variable->type, variable->init);
        write_cell(globals_[variable->name], convert(value, variable->type));
    }
    pop_scope(true);
}

int Interpreter::Impl::run() {
    setup();
    initialize_globals();

    if (!main_function_) {
        fail("E_RUNTIME_NO_MAIN", "no main function");
    }

    std::vector<Value> arguments;
    std::vector<std::shared_ptr<Cell>> argument_cells;
    Value result = call_user_function(main_function_, arguments, argument_cells);
    if (is_integer(result.type)) {
        Value integer = convert(result, makeScalar(TypeKind::Int));
        const int exit_code = static_cast<int>(integer.integer & 0xFF);
        // M1D-B2b module teardown: a normal main return runs global
        // class-object destructors in reverse construction order, once. An
        // explicit exit or a runtime error unwinds out of call_user_function
        // and never reaches this point, so those paths run no destructors.
        run_global_destructors();
        return exit_code;
    }
    fail("E_RUNTIME_MAIN_RETURN", "main did not return an integer");
}

Interpreter::Interpreter(const Program& program, HostTable hosts, PrintCallback print)
    : impl_(std::make_unique<Impl>(program, std::move(hosts), std::move(print))) {}

Interpreter::~Interpreter() = default;

ExecutionResult Interpreter::run() {
    ExecutionResult result;
    try {
        result.exit_code = impl_->run();
        result.ok = true;
    } catch (const RuntimeFailure& failure) {
        result.ok = false;
        result.error_code = failure.code;
        result.error_message = failure.message;
    } catch (const ExitSignal& exit) {
        result.ok = true;
        result.exit_code = exit.code;
    } catch (const std::exception& exception) {
        result.ok = false;
        result.error_code = "E_RUNTIME_INTERNAL";
        result.error_message = exception.what();
    }
    return result;
}

} // namespace rc
