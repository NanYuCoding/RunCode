#ifndef RC_FORMAT_TYPEINFO_HPP
#define RC_FORMAT_TYPEINFO_HPP

// Materialized polymorphic-class typeinfo descriptor ABI (M1D single
// inheritance).
//
// This header defines the *runtime* type descriptor that the D17 lowering
// materializes for every class in a virtual hierarchy. It is data only: no
// D17/D37 record, segment, opcode or file-format version changes are required
// to carry it. The descriptor is an ordinary D17 struct value stored in a
// hidden module global (`$typeinfo$<Class>`), and the per-class vtable global
// (`$vtable$<Class>`) stores its address at vtable[-1].
//
// Descriptor layout (D17 natural layout, 8-byte alignment):
//
//   offset  size  field
//   0       8     kind        kKindClass or kKindAbstractClass
//   8       8     class_id    stable per-module numeric class id (nonzero)
//   16      8     base_id     direct base class id, or 0
//   24      8     size        physical class record size in bytes, including
//                             the vptr at offset 0 and all padding
//   32      8     flags       kFlag* bits (polymorphic classes only)
//   40      8     base        descriptor address of the direct base class,
//                             or null; typed as a void pointer
//   48      128   name        NUL-terminated fully qualified class name
//   176
//
// `kind` is 1 for a concrete polymorphic class and 2 for an abstract
// polymorphic class (a class whose vtable contains at least one pure-virtual
// slot). `flags` carries kFlagPolymorphic (always set for a materialized
// descriptor) plus the class specifiers that are stable across a translation
// unit: kFlagFinal and kFlagVirtualDestructor. `base`/`base_id` describe the
// direct base class in the same hierarchy; every base of a polymorphic class
// is itself materialized with a descriptor, so `base` is non-null for every
// class with a base.
//
// vtable layout materialized by the D17 lowering:
//
//   slot -1 : const void* descriptor pointer (`$typeinfo$<Class>`)
//   slot  0 : first virtual function slot (base layout first)
//   slot  n : appended virtual functions of the derived class
//
// The object's vptr (field 0, type `void**` in the materialized D17 class
// record) points at vtable slot 0, so vtable[-1] is the descriptor pointer,
// matching 06-classes RC-CLS-07. A class with no virtual function slots (a
// non-polymorphic base placed inside a virtual hierarchy) still carries a
// materialized vtable with just the descriptor slot; one reserved, never-read
// slot keeps the address point inside the array object.
//
// D17 representation (no RCIF/RCS format change):
//
//   * `$vtable$<Class>` is a hidden module global of type
//     Array(Pointer(Void)) with length 1 + max(1, slot_count). Element 0 is
//     the descriptor pointer, element 1 is the address point (slot 0). A
//     zero-slot class keeps element 1 as a reserved zero so `&table[1]` stays
//     inside the array object.
//   * Slot values are function pointer values (`LOAD_FUNC`) stored through
//     the homogeneous `void*` slot element. A call site loads the slot,
//     casts the pointer to the slot's Pointer(Function) signature and calls it
//     through CALL_INDIRECT. The per-slot Function records live in TYPES; the
//     vtable array itself is one uniform pointer array.
//   * The object vptr field is `Pointer(Pointer(Void))` (a `void**`), and the
//     vptr stored in every object is `&$vtable$<Class>[1]`.
//   * `$typeinfo$<Class>` is a hidden module global of the shared `$typeinfo`
//     struct described above.
//   * Both hidden globals have no source declaration; the hidden module init
//     function zeroes them and fills the descriptor fields, descriptor
//     addresses and slot function pointers before any source global is
//     constructed. No static relocation record is needed: function addresses
//     and descriptor addresses are materialized with LOAD_FUNC/ADDR_GLOBAL
//     and ordinary STORE instructions at module initialization time.
//
// This is a data-surface ABI only. User-facing `typeof`/`typecast` and the
// standard typeinfo library remain staged; nothing in the language reads the
// descriptor yet. The layout is frozen here so those features can be layered
// on without moving the materialized data.

#include <cstddef>
#include <cstdint>

namespace rc::format::typeinfo {

inline constexpr std::size_t kNameSize = 128;

inline constexpr std::uint64_t kKindClass = 1;         // concrete polymorphic
inline constexpr std::uint64_t kKindAbstractClass = 2; // abstract polymorphic

inline constexpr std::uint64_t kFlagFinal = 0x1u;
inline constexpr std::uint64_t kFlagVirtualDestructor = 0x2u;
inline constexpr std::uint64_t kFlagPolymorphic = 0x4u;

inline constexpr std::size_t kFieldKind = 0;
inline constexpr std::size_t kFieldClassId = 1;
inline constexpr std::size_t kFieldBaseId = 2;
inline constexpr std::size_t kFieldSize = 3;
inline constexpr std::size_t kFieldFlags = 4;
inline constexpr std::size_t kFieldBase = 5;
inline constexpr std::size_t kFieldName = 6;
inline constexpr std::size_t kFieldCount = 7;

// C++ mirror of the D17 struct layout above. Descriptors are materialized with
// D17 struct fields, not with this C++ type, so this mirror is only a layout
// check for inspection/consumers.
struct Descriptor {
    std::uint64_t kind;
    std::uint64_t class_id;
    std::uint64_t base_id;
    std::uint64_t size;
    std::uint64_t flags;
    const void* base;
    char name[kNameSize];
};

static_assert(sizeof(Descriptor) == 176, "typeinfo descriptor layout changed");
static_assert(offsetof(Descriptor, kind) == 0, "kind offset");
static_assert(offsetof(Descriptor, class_id) == 8, "class_id offset");
static_assert(offsetof(Descriptor, base_id) == 16, "base_id offset");
static_assert(offsetof(Descriptor, size) == 24, "size offset");
static_assert(offsetof(Descriptor, flags) == 32, "flags offset");
static_assert(offsetof(Descriptor, base) == 40, "base offset");
static_assert(offsetof(Descriptor, name) == 48, "name offset");

// The reserved slot index (relative to the address point, so vtable[0] is
// index 0 and vtable[-1] is the descriptor) that carries the descriptor
// pointer when the descriptor is reached by walking the vtable array from its
// first element. This is documentation for the materialized layout: the vptr
// points at index 1 of the hidden vtable array.
inline constexpr std::size_t kVtableDescriptorIndex = 0;
inline constexpr std::size_t kVtableFirstSlotIndex = 1;

} // namespace rc::format::typeinfo

#endif
