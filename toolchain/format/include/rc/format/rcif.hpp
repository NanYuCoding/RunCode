#ifndef RC_FORMAT_RCIF_HPP
#define RC_FORMAT_RCIF_HPP

#include "rc/format/binary.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// D17 RCIF1 (.rci) -- container plus the IR / CONST / STRINGS / TYPES core.
//
// This pass implements:
//   * the exact 64-byte D17 header and the 24-byte segment table entries;
//   * segment IDs, segment flags, ordering / overlap / alignment / range rules;
//   * file-size, feature, target-id and required-segment rules for .rci;
//   * STRINGS (D17 section 7) encode/decode;
//   * IR (D17 section 8) structures, a builder, encode/decode, and the
//     approved block-terminator rule described below;
//   * CONST (D17 section 10) encode/decode for kinds 0..6;
//   * TYPES (D17 section 11) TypeTable/TypeRecord/TypeItem encode/decode and
//     structural validation under the corrected kind, flag and item-role
//     schema described below;
//   * SYMBOLS (D17 section 12), IMPORTS (section 14), DEPENDS (section 15) and
//     GLOBALS (section 16) table encode/decode and structural validation;
//   * opaque payload storage for every other .rci-allowed D17 segment ID.
//
// Deliberately NOT implemented in this pass (payloads stay opaque):
//   TEMPLATES, EMBED, EXTINFO, TARGETS, ALIASES, DEBUG. The writer validates
//   only the container rules for those segments, never their payload bytes.
//
// Approved corrections to the D17 type schema (section 11) implemented here:
//   * Type kinds are 0..20 in contiguous categories:
//     scalars 0 Void, 1 Bool, 2 Char, 3 Short, 4 Int, 5 Long, 6 Float,
//     7 Double; named aggregates 8 Struct, 9 Class, 10 Enum, 11 Nominal;
//     indirection 12 Pointer, 13 Reference (T&), 14 RvalueReference (T&&);
//     compounds 15 Array, 16 Function, 17 Method; generic/packs
//     18 TypeParam, 19 Group, 20 Pack.
//     D17's "record" is named Struct (kind 8); there is no Record kind.
//   * Type flags use bits 0..7 (std_origin, const, virtual, override, final,
//     thread_local, vtable, unsigned); unsigned (bit7) is valid only on
//     Char/Short/Int/Long. TypeId semantic flags (used by encode_type_id) use
//     bits 0..5 (const, virtual, override, final, vtable, unsigned).
//   * const applies to the type node it directly prefixes: `const int*` is a
//     Pointer node whose base_type_id names a const Int node and whose own
//     flags are clear; `const (int*)` is a Pointer node carrying the const
//     flag; `const int&` is a Reference node with no const flag whose base
//     names the const Int node.
//   * TypeRecord carries the metadata required for canonical TypeId:
//     Array records store dimensions outer-to-inner in array_bounds (+ the
//     element base_type_id); TypeParam records store type_param_index.
//     Named aggregate name_ref holds the fully qualified name; canonical
//     TypeId splits its final `::` outside template angle brackets into
//     owner and name.
//   * TYPES and every IR/CONST type reference remain local varuint type IDs,
//     as D17 writes them. The tagged TypeRef canonical encoding (tag + payload)
//     is not mixed into the on-disk form.
//   * Canonical TypeId / TypeRef bytes are produced only by encode_type_id and
//     encode_type_ref (see below). They are never persisted into .rci.
//   * TypeItem roles GroupItem (11) and PackItem (12) carry only type_id; their
//     flags and all other role fields must be zero. Group/Pack records must use
//     exactly the matching role for every item.
//   * TypeRecord.type_id 0 is reserved as no-type/none: a recorded type may
//     never use it, and encode_type_ref(..., 0) emits the 0x00 "none" tag.
//   * Canonical TypeRef tags: 0x00 none; 0x01 nominal (owner string + name
//     string); 0x02 structural (varuint length + TypeId bytes). Named kinds
//     (Struct/Class/Enum/Nominal) always use nominal; every other kind uses
//     structural.
//   * TypeItem names: field / parameter / return / enum_value / type_param /
//     capture / method / constructor / destructor / operator / nested_type /
//     group_item / pack_item are encoded canonically as role u8 + flags u16
//     followed by the role fields. Parameters drop defaults, method-like items
//     drop symbol_id, and methods carry a TypeRef to their signature type.
//     The canonical list of a named aggregate is a stable sort: role first,
//     then role-specific keys (methods by slot then name, constructors /
//     destructors / operators by signature TypeRef bytes, nested types by
//     name); all other roles keep their stored order. The TypeTable is never
//     mutated for this.
//   * A function or method TypeId is structural: return TypeRef + parameter
//     count + parameter TypeRefs, extracted from exactly one Return item and
//     any Parameter items. Missing or multiple Return items are rejected.
//   * Structural TypeRefs recurse with a cycle guard; a cycle through
//     structural references is rejected. Nominal references never recurse, so
//     Node -> Node* -> NominalRef(Node) terminates.
//   * D17 gives no widths for the TypeItem role fields: default_kind,
//     param_kind and visibility are u8, value_bits is u64, slot is u16, and
//     every ID/ref is varuint. TypeItem keeps D17's common header (role u8 +
//     flags u16); D17 defines no TypeItem flag bits, so those flags are
//     preserved verbatim and not interpreted. visibility, default_kind and
//     param_kind values are carried without interpretation too.
//
// Remaining limitations and D17 ambiguities that this implementation does not
// silently resolve:
//   * Canonical TypeId bytes are computed here but not persisted. A TypeId is
//     domain ("RCIF-TYPE-v1\0") + kind u8 + semantic_flags u16 + kind payload.
//     semantic_flags map TypeRecord.flags as const->bit0, virtual->bit1,
//     override->bit2, final->bit3, vtable->bit4, unsigned->bit5; std_origin,
//     thread_local and the local type_id are excluded.
//   * D17's TypeId header lists five semantic flag bits while the recommended
//     schema also includes unsigned; this implementation appends unsigned as
//     bit5 (kTypeSemanticFlagUnsigned) without changing its documented value.
//   * Magic text: the offset table gives four magic bytes at offset 0 but
//     labels them "RCIF1" (five characters), while D00/D33/FORMATS call the
//     magic RCIF1. Because format_major sits at offset 4, this pass stores the
//     4-byte magic "RCIF" at [0..3] and requires format_major=1 at [4..5]; the
//     "1" suffix is carried by format_major, not by a fifth magic byte.
//   * Section 11 defines TypeRef as `tag u8 + payload`, but every binary
//     field named type_ref/signature_ref is a varuint. This pass treats every
//     such field as a local numeric type ID (see above).
//   * CONST payload layouts are not spelled out by D17. This pass uses the
//     natural encoding: i64/u64 = 8-byte little-endian, f64 = 8-byte IEEE-754
//     little-endian, string = varuint length + bytes, bytes = varuint length +
//     bytes, type_ref = varuint reference, null = no payload.
//   * The D17 section 8 rule "the last instruction of a block must be a
//     terminator" is enforced with an approved correction: D17 never lists
//     which opcodes terminate (it explicitly says there is no
//     terminator_kind), so this implementation uses the fixed set RET (0x28),
//     BR (0x29), COND_BR (0x2A), SWITCH (0x2B), UNREACHABLE (0x2C) and
//     THROW (0x36). Every Block must contain at least one instruction and its
//     last instruction must be in that set. The COND_BR operand/target layout
//     is not validated: D17 defines no operand layout for it.
//   * Function target_id membership in TARGETS, variant signature equality,
//     and TRY_* opcode/exception-table agreement need TARGETS (still opaque
//     here) or semantic opcode knowledge; only the numeric target range
//     (0..4), uniqueness of (symbol_id, target_id), block terminators and
//     exception block references are checked in IR.
//   * SYMBOLS/IMPORTS/DEPENDS/GLOBALS tables are validated structurally only:
//     name_ref, provider_ref, signature_ref, definition_ref, init_ref,
//     type_id and symbol_id are never resolved against STRINGS, TYPES,
//     SYMBOLS, CONST or IR. Undefined reference resolution and ID derivation
//     are not implemented in this pass.
//   * D17 does not define a closed set of Import.kind (u8) or Import.flags
//     (u16) values, nor any meaning for Depend.flags (u16). Those fields are
//     preserved verbatim; no value is rejected and none is interpreted.
//   * Segment payload consistency for feature bits (for example has_debug vs
//     a DEBUG segment) is not cross-checked: D17 does not state such a rule.
//
// Error reporting: every API that can fail throws rc::format::rcif::Error
// carrying a stable rc::format::rcif::ErrorCode (code()) plus a human-readable
// what(). There are no silent fallbacks; malformed input never produces a
// partially filled object.

namespace rc::format::rcif {

// ---------------------------------------------------------------------------
// Constants and enums
// ---------------------------------------------------------------------------

inline constexpr std::size_t kHeaderSize = 64;
inline constexpr std::size_t kSegmentEntrySize = 24;

inline constexpr std::uint16_t kFormatMajor = 1;
inline constexpr std::uint16_t kFormatMinor = 0;
inline constexpr std::uint8_t kKindRci = 1;
inline constexpr std::uint8_t kEndianLittle = 1;

inline constexpr std::uint16_t kHeaderFlagHasDebug = 0x0001u;
inline constexpr std::uint16_t kHeaderFlagsMask = 0x0001u;

inline constexpr std::uint16_t kSegmentFlagRequired = 0x0001u;
inline constexpr std::uint16_t kSegmentFlagOptional = 0x0002u;
inline constexpr std::uint16_t kSegmentFlagsMask =
    static_cast<std::uint16_t>(kSegmentFlagRequired | kSegmentFlagOptional);

inline constexpr std::uint64_t kFeatureCore = 1ull << 0;
inline constexpr std::uint64_t kFeatureTemplates = 1ull << 1;
inline constexpr std::uint64_t kFeatureEmbed = 1ull << 2;
inline constexpr std::uint64_t kFeatureDebug = 1ull << 3;
inline constexpr std::uint64_t kFeatureTargetConditions = 1ull << 4;
inline constexpr std::uint64_t kFeatureDocs = 1ull << 5;
inline constexpr std::uint64_t kFeatureAliases = 1ull << 6;
inline constexpr std::uint64_t kKnownFeaturesMask = 0x7Full;

inline constexpr std::uint16_t kTargetIdMax = 4;

enum class TargetId : std::uint16_t {
    Portable = 0,
    WindowsX86 = 1,
    WindowsX64 = 2,
    LinuxX86 = 3,
    LinuxX64 = 4
};

enum class SegmentId : std::uint16_t {
    Ir = 0x01,
    Strings = 0x02,
    Const = 0x03,
    Types = 0x04,
    Symbols = 0x05,
    Exports = 0x06,
    Imports = 0x07,
    Depends = 0x08,
    Globals = 0x09,
    Templates = 0x0A,
    Embed = 0x0B,
    Extinfo = 0x0C,
    Docs = 0x0D,
    Targets = 0x0E,
    Aliases = 0x0F,
    Debug = 0x10
};

// Name used in diagnostics; "unknown" for values outside D17's ID table.
const char* segment_name(SegmentId id) noexcept;

enum class ErrorCode : std::uint32_t {
    BadMagic = 1,
    UnsupportedVersion = 2,
    BadHeader = 3,
    BadFileSize = 4,
    UnsupportedFeature = 5,
    BadTargetId = 6,
    BadSegmentTable = 7,
    SegmentOrder = 8,
    SegmentDuplicate = 9,
    SegmentOverlap = 10,
    SegmentAlignment = 11,
    SegmentRange = 12,
    SegmentFlags = 13,
    UnknownSegment = 14,
    ForbiddenSegment = 15,
    MissingSegment = 16,
    Truncated = 17,
    MalformedSection = 18,
    TrailingBytes = 19,
    InvalidOperandKind = 20,
    InvalidConstKind = 21,
    InvalidExceptionReference = 22,
    DuplicateFunctionVariant = 23,
    CountOverflow = 24,
    BuilderMisuse = 25,
    InvalidTypeKind = 26,
    InvalidTypeFlags = 27,
    InvalidTypeItemRole = 28,
    DuplicateTypeId = 29,
    InvalidSymbolKind = 30,
    InvalidSymbolFlags = 31,
    DuplicateSymbolId = 32,
    DuplicateImportId = 33,
    InvalidGlobalInitKind = 34,
    InvalidGlobalFlags = 35,
    DuplicateGlobalId = 36,
    EmptyBlock = 37,
    InvalidBlockTerminator = 38,
    InvalidTypeMetadata = 39
};

const char* error_code_name(ErrorCode code) noexcept;

class Error : public std::runtime_error {
public:
    Error(ErrorCode code, const std::string& message);

    ErrorCode code() const noexcept {
        return code_;
    }

private:
    ErrorCode code_;
};

// ---------------------------------------------------------------------------
// Header (64 bytes, little endian) and segment table entries (24 bytes)
// ---------------------------------------------------------------------------

struct Header {
    std::uint16_t format_major = kFormatMajor;
    std::uint16_t format_minor = kFormatMinor;
    std::uint8_t kind = kKindRci;
    std::uint8_t endian = kEndianLittle;
    std::uint16_t flags = 0;
    std::uint32_t segment_count = 0;
    std::uint64_t file_size = 0;
    std::uint64_t required_features = 0;
    std::uint64_t optional_features = 0;
    std::uint16_t target_id = static_cast<std::uint16_t>(TargetId::Portable);
};

struct SegmentEntry {
    SegmentId id = SegmentId::Ir;
    std::uint16_t flags = 0;
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
};

// Appends exactly 64 bytes. Fixed header fields are validated, so callers
// cannot emit a non-RCIF1 header through this function.
void encode_header(Bytes& out, const Header& header);

// Reads exactly the 64-byte header from `data[0..63]` (requires size >= 64)
// and validates magic, version, kind, endian, reserved bytes, header flags,
// required features and target_id. It does NOT compare file_size with the
// buffer size; RcifFile::parse does that.
Header decode_header(const std::uint8_t* data, std::size_t size);

// Appends exactly 24 bytes (reserved word is always written as zero).
void encode_segment_entry(Bytes& out, const SegmentEntry& entry);

// Reads one 24-byte entry and validates the ID and flags. It does not check
// ordering/alignment/overlap/range; those need the whole table.
SegmentEntry decode_segment_entry(const std::uint8_t* data, std::size_t size);

// ---------------------------------------------------------------------------
// STRINGS (D17 section 7)
// ---------------------------------------------------------------------------

struct StringTable {
    std::vector<std::string> entries;

    // Appends `value` and returns its u32 index.
    std::uint32_t add(const std::string& value);

    const std::string& at(std::uint32_t index) const;

    std::size_t size() const noexcept {
        return entries.size();
    }

    bool empty() const noexcept {
        return entries.empty();
    }

    // Returns true and stores the index when `value` is already present.
    bool find(const std::string& value, std::uint32_t& index) const;
};

Bytes encode_strings(const StringTable& table);
StringTable decode_strings(const std::uint8_t* data, std::size_t size);
inline StringTable decode_strings(const Bytes& data) {
    return decode_strings(data.data(), data.size());
}

// ---------------------------------------------------------------------------
// CONST (D17 section 10)
// ---------------------------------------------------------------------------

enum class ConstKind : std::uint8_t {
    I64 = 0,
    U64 = 1,
    F64 = 2,
    String = 3,
    Bytes = 4,
    TypeRef = 5,
    Null = 6
};

struct Constant {
    std::uint64_t id = 0;
    ConstKind kind = ConstKind::Null;
    std::uint64_t type_ref = 0;

    // Exactly one payload member is meaningful, selected by `kind`.
    std::int64_t i64_value = 0;
    std::uint64_t u64_value = 0;
    double f64_value = 0.0;
    std::string string_value; // String
    Bytes bytes_value;        // Bytes
    std::uint64_t reference = 0; // TypeRef

    static Constant make_i64(std::uint64_t const_id, std::uint64_t type_ref,
                             std::int64_t value);
    static Constant make_u64(std::uint64_t const_id, std::uint64_t type_ref,
                             std::uint64_t value);
    static Constant make_f64(std::uint64_t const_id, std::uint64_t type_ref,
                             double value);
    static Constant make_string(std::uint64_t const_id, std::uint64_t type_ref,
                                std::string value);
    static Constant make_bytes(std::uint64_t const_id, std::uint64_t type_ref,
                               Bytes value);
    static Constant make_type_ref(std::uint64_t const_id, std::uint64_t type_ref,
                                  std::uint64_t referenced_type_ref);
    static Constant make_null(std::uint64_t const_id, std::uint64_t type_ref);
};

struct ConstPool {
    std::vector<Constant> constants;

    // Appends a constant and returns its pool index (not its const_id).
    std::size_t add(Constant value);

    // Linear lookup by const_id; nullptr when absent.
    const Constant* find(std::uint64_t const_id) const noexcept;

    std::size_t size() const noexcept {
        return constants.size();
    }

    bool empty() const noexcept {
        return constants.empty();
    }
};

Bytes encode_consts(const ConstPool& pool);
ConstPool decode_consts(const std::uint8_t* data, std::size_t size);
inline ConstPool decode_consts(const Bytes& data) {
    return decode_consts(data.data(), data.size());
}

// ---------------------------------------------------------------------------
// TYPES (D17 section 11, corrected schema)
// ---------------------------------------------------------------------------

// Kind values 0..20, grouped by category:
//   0..7   Void/Bool/Char/Short/Int/Long/Float/Double (scalar block)
//   8..11  Struct/Class/Enum/Nominal (named aggregate block)
//   12..14 Pointer/Reference/RvalueReference (indirection block)
//   15..17 Array/Function/Method (compound block)
//   18..20 TypeParam/Group/Pack (generic/pack block)
// Kind 8 is Struct; D17's old "record" is not a separate kind.
enum class TypeKind : std::uint8_t {
    Void = 0,
    Bool = 1,
    Char = 2,
    Short = 3,
    Int = 4,
    Long = 5,
    Float = 6,
    Double = 7,
    Struct = 8,
    Class = 9,
    Enum = 10,
    Nominal = 11,
    Pointer = 12,
    Reference = 13,
    RvalueReference = 14,
    Array = 15,
    Function = 16,
    Method = 17,
    TypeParam = 18,
    Group = 19,
    Pack = 20
};

inline constexpr std::uint8_t kTypeKindMax = 20;

inline constexpr std::uint16_t kTypeFlagStdOrigin = 0x0001u;
inline constexpr std::uint16_t kTypeFlagConst = 0x0002u;
inline constexpr std::uint16_t kTypeFlagVirtual = 0x0004u;
inline constexpr std::uint16_t kTypeFlagOverride = 0x0008u;
inline constexpr std::uint16_t kTypeFlagFinal = 0x0010u;
inline constexpr std::uint16_t kTypeFlagThreadLocal = 0x0020u;
inline constexpr std::uint16_t kTypeFlagVtable = 0x0040u;
inline constexpr std::uint16_t kTypeFlagUnsigned = 0x0080u;
inline constexpr std::uint16_t kTypeFlagsMask = 0x00FFu;

// TypeId semantic flags from D17 section 11 (plus unsigned as bit5 in the
// recommended design). encode_type_id maps TypeRecord.flags onto these bits.
inline constexpr std::uint16_t kTypeSemanticFlagConst = 0x0001u;
inline constexpr std::uint16_t kTypeSemanticFlagVirtual = 0x0002u;
inline constexpr std::uint16_t kTypeSemanticFlagOverride = 0x0004u;
inline constexpr std::uint16_t kTypeSemanticFlagFinal = 0x0008u;
inline constexpr std::uint16_t kTypeSemanticFlagVtable = 0x0010u;
inline constexpr std::uint16_t kTypeSemanticFlagUnsigned = 0x0020u;
inline constexpr std::uint16_t kTypeSemanticFlagsMask = 0x003Fu;

enum class TypeItemRole : std::uint8_t {
    Field = 0,
    Parameter = 1,
    Return = 2,
    EnumValue = 3,
    TypeParam = 4,
    Capture = 5,
    Method = 6,
    Constructor = 7,
    Destructor = 8,
    Operator = 9,
    NestedType = 10,
    GroupItem = 11,
    PackItem = 12
};

inline constexpr std::uint8_t kTypeItemRoleMax = 12;
inline constexpr std::uint16_t kTypeItemNoSlot = 0xFFFFu;

// One TypeItem. Only the fields of the selected role are encoded; the rest
// keep their defaults and are zero on decode. All u8/u16/u64 fields below are
// written little endian; every ID/ref is a varuint local to the TYPES table.
//
// GroupItem (11) and PackItem (12) carry only type_id on disk. For these two
// roles flags must be 0 and every field other than role/type_id must be zero;
// validate_types rejects any other value. They are legal only inside a Group
// (GroupItem) or Pack (PackItem) TypeRecord, where every item must match.
struct TypeItem {
    TypeItemRole role = TypeItemRole::Field;

    // D17 TypeItem common header flags. D17 defines no bits here, so values
    // are preserved verbatim and never interpreted.
    std::uint16_t flags = 0;

    std::uint64_t name_ref = 0;        // field/parameter/enum_value/type_param/capture/method/nested_type
    std::uint64_t type_id = 0;         // field/parameter/return/capture/nested_type
    std::uint8_t visibility = 0;       // field/method/constructor/destructor/operator/nested_type
    std::uint8_t default_kind = 0;     // parameter
    std::uint64_t default_ref = 0;     // parameter
    std::uint64_t value_bits = 0;      // enum_value
    std::uint8_t param_kind = 0;       // type_param
    std::uint64_t symbol_id = 0;       // method/constructor/destructor/operator
    std::uint64_t signature_ref = 0;   // method/constructor/destructor/operator
    std::uint16_t slot = 0;            // method (0xFFFF = non-virtual/no slot)
};

struct TypeRecord {
    // 0 is reserved as no-type/none and is rejected for a recorded type.
    std::uint64_t type_id = 0;
    TypeKind kind = TypeKind::Void;
    std::uint16_t flags = 0;

    // For named aggregate kinds this points at the fully qualified canonical
    // name (for example "ns::Name") in STRINGS. The canonical TypeId splits
    // the last "::" outside template angle brackets into owner + unqualified
    // name; there is no separate owner_ref field. 0 remains a valid STRINGS
    // index; consumers must only read this for named kinds. For TypeParam
    // records it names the type parameter.
    std::uint64_t name_ref = 0;
    std::uint64_t base_type_id = 0;

    // Array only: dimensions from outermost to innermost, e.g. int[3][4]
    // stores {3, 4} with base_type_id naming int. Non-array records must keep
    // this empty. TypeId canonicalization uses rank = size() and these bounds.
    std::vector<std::uint64_t> array_bounds;

    // TypeParam only: zero-based template/generic type-parameter index.
    // Non-TypeParam records must keep this zero.
    std::uint64_t type_param_index = 0;

    std::vector<TypeItem> items;
};

struct TypeTable {
    std::vector<TypeRecord> types;

    // Appends a record and returns its table index (not its type_id).
    std::size_t add(TypeRecord value);

    // Linear lookup by type_id; nullptr when absent.
    const TypeRecord* find(std::uint64_t type_id) const noexcept;

    std::size_t size() const noexcept {
        return types.size();
    }

    bool empty() const noexcept {
        return types.empty();
    }
};

// Structural validation shared by the TYPES encoder and decoder:
//   * kind is in 0..20;
//   * type flags use only bits 0..7, and bit7 (unsigned) is set only on
//     Char/Short/Int/Long;
//   * no type record uses type_id 0 (reserved as no-type/none);
//   * type IDs are unique;
//   * every item role is in 0..12;
//   * Group/Pack records have base_type_id 0, no array bounds and
//     type_param_index 0, and all their items use the matching role
//     (GroupItem for Group, PackItem for Pack); a mixed or other role is
//     InvalidTypeMetadata;
//   * GroupItem/PackItem items carry only type_id: flags and every other role
//     field must be zero (InvalidTypeMetadata otherwise), and they may only
//     appear in the matching Group/Pack record. A GroupItem/PackItem in a
//     non-Group/Pack record is InvalidTypeItemRole.
// It does not resolve base_type_id/item type_id references against STRINGS
// (local IDs may be forward references, and no StringTable is available), does
// not interpret visibility/default_kind/param_kind, and does not compute
// canonical TypeId bytes. References to unknown IDs and invalid name
// references are rejected by encode_type_id/encode_type_ref.
void validate_types(const TypeTable& table);

// Canonical TypeId bytes for `type_id` (D17 section 11, recommended design):
// domain "RCIF-TYPE-v1\0" + kind u8 + semantic_flags u16 + kind payload.
//   * semantic_flags: const->bit0, virtual->bit1, override->bit2, final->bit3,
//     vtable->bit4, unsigned->bit5; std_origin, thread_local and local type
//     IDs are excluded;
//   * scalar/void: no payload;
//   * pointer/reference/rvalue_reference: target TypeRef (base_type_id);
//   * array: element TypeRef + rank + bounds outer-to-inner;
//   * named Struct/Class/Enum/Nominal: owner string + name string + base
//     TypeRef + canonical item count + canonical items (see below);
//   * Group/Pack: member count + member TypeRefs in stored item order;
//   * TypeParam: type_param_index + name string;
//   * Function/Method: return TypeRef + parameter count + parameter TypeRefs,
//     extracted from Return/Parameter items (exactly one Return is required;
//     parameter names and defaults are not part of the identity).
// `type_id` 0 (none) is rejected; use encode_type_ref(..., 0) for the 0x00
// TypeRef. Unknown type IDs, invalid name references, and structural
// reference cycles throw Error(InvalidTypeMetadata).
Bytes encode_type_id(const TypeTable& table, const StringTable& strings,
                     std::uint64_t type_id);

// Canonical TypeRef bytes: 0x00 for type_id 0 (none); 0x01 + owner string +
// name string for named kinds; 0x02 + varuint byte length + TypeId bytes for
// every other kind (which recursively encodes that TypeId). Structural cycles
// throw Error(InvalidTypeMetadata); nominal references never recurse.
Bytes encode_type_ref(const TypeTable& table, const StringTable& strings,
                      std::uint64_t type_id);

Bytes encode_types(const TypeTable& table);
TypeTable decode_types(const std::uint8_t* data, std::size_t size);
inline TypeTable decode_types(const Bytes& data) {
    return decode_types(data.data(), data.size());
}

// ---------------------------------------------------------------------------
// SYMBOLS (D17 section 12)
// ---------------------------------------------------------------------------

enum class SymbolKind : std::uint8_t {
    Function = 0,
    Type = 1,
    Global = 2,
    Constant = 3,
    TemplateGroup = 4,
    TemplateMember = 5
};

inline constexpr std::uint8_t kSymbolKindMax = 5;

inline constexpr std::uint16_t kSymbolFlagExported = 0x0001u;
inline constexpr std::uint16_t kSymbolFlagConst = 0x0002u;
inline constexpr std::uint16_t kSymbolFlagThreadLocal = 0x0004u;
inline constexpr std::uint16_t kSymbolFlagStdOrigin = 0x0008u;
inline constexpr std::uint16_t kSymbolFlagTemplateMember = 0x0010u;
inline constexpr std::uint16_t kSymbolFlagStaticLocal = 0x0020u;
inline constexpr std::uint16_t kSymbolFlagOperator = 0x0040u;
inline constexpr std::uint16_t kSymbolFlagMethodConst = 0x0080u;
inline constexpr std::uint16_t kSymbolFlagsMask = 0x00FFu;

// D17 gives no widths for the variable fields, but "id -> varuint" and the
// header/count words fix the rest: kind is u8, flags is u16, and every ID or
// reference field (symbol_id, name_ref, signature_ref, definition_ref) is a
// varuint.
struct Symbol {
    std::uint64_t symbol_id = 0;
    std::uint64_t name_ref = 0;
    SymbolKind kind = SymbolKind::Function;
    std::uint16_t flags = 0;
    std::uint64_t signature_ref = 0;
    std::uint64_t definition_ref = 0;
};

struct SymbolTable {
    std::vector<Symbol> symbols;

    // Appends a symbol and returns its table index (not its symbol_id).
    std::size_t add(Symbol value);

    // Linear lookup by symbol_id; nullptr when absent.
    const Symbol* find(std::uint64_t symbol_id) const noexcept;

    std::size_t size() const noexcept {
        return symbols.size();
    }

    bool empty() const noexcept {
        return symbols.empty();
    }
};

// Structural validation: kind in 0..5, only bits 0..7 in flags, symbol_id
// values unique, symbol_count fits u32.
// References are not resolved and the flags are not interpreted beyond the
// bit mask.
void validate_symbols(const SymbolTable& table);

Bytes encode_symbols(const SymbolTable& table);
SymbolTable decode_symbols(const std::uint8_t* data, std::size_t size);
inline SymbolTable decode_symbols(const Bytes& data) {
    return decode_symbols(data.data(), data.size());
}

// ---------------------------------------------------------------------------
// IMPORTS (D17 section 14)
// ---------------------------------------------------------------------------

// D17 does not define the semantics or a closed value set for Import.kind
// (u8) or Import.flags (u16). Both fields are preserved verbatim and are never
// rejected or interpreted by this implementation. import_id uniqueness is a
// structural rule of this implementation, not a D17 semantic constraint.
struct Import {
    std::uint64_t import_id = 0;
    std::uint64_t name_ref = 0;
    std::uint64_t provider_ref = 0;
    std::uint8_t kind = 0;
    std::uint64_t signature_ref = 0;
    std::uint16_t flags = 0;
};

struct ImportTable {
    std::vector<Import> imports;

    // Appends an import and returns its table index (not its import_id).
    std::size_t add(Import value);

    // Linear lookup by import_id; nullptr when absent.
    const Import* find(std::uint64_t import_id) const noexcept;

    std::size_t size() const noexcept {
        return imports.size();
    }

    bool empty() const noexcept {
        return imports.empty();
    }
};

// Structural validation: import_id values unique and import_count fits u32.
// kind and flags are deliberately unconstrained (see the comment above).
void validate_imports(const ImportTable& table);

Bytes encode_imports(const ImportTable& table);
ImportTable decode_imports(const std::uint8_t* data, std::size_t size);
inline ImportTable decode_imports(const Bytes& data) {
    return decode_imports(data.data(), data.size());
}

// ---------------------------------------------------------------------------
// DEPENDS (D17 section 15)
// ---------------------------------------------------------------------------

// D17 defines no Depend.flags bits, so flags is preserved verbatim and never
// interpreted. A Depend has no ID; DependTable::find matches the name_ref.
struct Depend {
    std::uint64_t name_ref = 0;
    std::uint16_t flags = 0;
};

struct DependTable {
    std::vector<Depend> depends;

    // Appends a depend and returns its table index.
    std::size_t add(Depend value);

    // Linear lookup by name_ref (first match); nullptr when absent.
    const Depend* find(std::uint64_t name_ref) const noexcept;

    std::size_t size() const noexcept {
        return depends.size();
    }

    bool empty() const noexcept {
        return depends.empty();
    }
};

// Structural validation: depend_count fits u32. name_ref and flags are not
// constrained or resolved.
void validate_depends(const DependTable& table);

Bytes encode_depends(const DependTable& table);
DependTable decode_depends(const std::uint8_t* data, std::size_t size);
inline DependTable decode_depends(const Bytes& data) {
    return decode_depends(data.data(), data.size());
}

// ---------------------------------------------------------------------------
// GLOBALS (D17 section 16)
// ---------------------------------------------------------------------------

enum class GlobalInitKind : std::uint8_t {
    Zero = 0,
    Const = 1,
    Function = 2
};

inline constexpr std::uint8_t kGlobalInitKindMax = 2;

inline constexpr std::uint16_t kGlobalFlagStaticLocal = 0x0001u;
inline constexpr std::uint16_t kGlobalFlagThreadLocal = 0x0002u;
inline constexpr std::uint16_t kGlobalFlagInitGuard = 0x0004u;
inline constexpr std::uint16_t kGlobalFlagsMask = 0x0007u;

// D17 gives no widths for the variable fields: global_id, symbol_id, type_id
// and init_ref are varuints, init_kind is u8, flags is u16.
struct Global {
    std::uint64_t global_id = 0;
    std::uint64_t symbol_id = 0;
    std::uint64_t type_id = 0;
    GlobalInitKind init_kind = GlobalInitKind::Zero;
    std::uint64_t init_ref = 0;
    std::uint16_t flags = 0;
};

struct GlobalTable {
    std::vector<Global> globals;

    // Appends a global and returns its table index (not its global_id).
    std::size_t add(Global value);

    // Linear lookup by global_id; nullptr when absent.
    const Global* find(std::uint64_t global_id) const noexcept;

    std::size_t size() const noexcept {
        return globals.size();
    }

    bool empty() const noexcept {
        return globals.empty();
    }
};

// Structural validation: init_kind in 0..2, only bits 0..2 in flags,
// global_id values unique, global_count fits u32. type_id/symbol_id/init_ref
// are not resolved.
void validate_globals(const GlobalTable& table);

Bytes encode_globals(const GlobalTable& table);
GlobalTable decode_globals(const std::uint8_t* data, std::size_t size);
inline GlobalTable decode_globals(const Bytes& data) {
    return decode_globals(data.data(), data.size());
}

// ---------------------------------------------------------------------------
// IR (D17 section 8)
// ---------------------------------------------------------------------------

inline constexpr std::uint16_t kFunctionFlagTemplateBody = 0x0001u;
inline constexpr std::uint16_t kFunctionFlagSpecializationBody = 0x0002u;
// M1D-B2b module teardown (additive). A symbol-less D17 Function with flag
// bit 2 set is the hidden module-teardown function emitted after the hidden
// module-init function. It takes no parameters, returns void (return_type_id
// and symbol_id 0) and runs once after the program entry returns normally.
// Bit 2 was reserved before this extension; functions without it (including
// the hidden init function) are unchanged.
inline constexpr std::uint16_t kFunctionFlagModuleTeardown = 0x0004u;

enum class Opcode : std::uint16_t {
    Nop = 0x00,
    Const = 0x01,
    Arg = 0x02,
    Local = 0x03,
    Global = 0x04,
    Load = 0x05,
    Store = 0x06,
    AddrLocal = 0x07,
    AddrGlobal = 0x08,
    AddrField = 0x09,
    AddrElem = 0x0A,
    Field = 0x0B,
    Elem = 0x0C,
    Add = 0x0D,
    Sub = 0x0E,
    Mul = 0x0F,
    Div = 0x10,
    Mod = 0x11,
    Neg = 0x12,
    And = 0x13,
    Or = 0x14,
    Xor = 0x15,
    Not = 0x16,
    Shl = 0x17,
    Shr = 0x18,
    Eq = 0x19,
    Ne = 0x1A,
    Lt = 0x1B,
    Le = 0x1C,
    Gt = 0x1D,
    Ge = 0x1E,
    Land = 0x1F,
    Lor = 0x20,
    Lnot = 0x21,
    Cast = 0x22,
    Bitcast = 0x23,
    Call = 0x24,
    CallIndirect = 0x25,
    CallMethod = 0x26,
    CallNative = 0x27,
    Ret = 0x28,
    Br = 0x29,
    CondBr = 0x2A,
    Switch = 0x2B,
    Unreachable = 0x2C,
    New = 0x2D,
    Delete = 0x2E,
    Construct = 0x2F,
    Destruct = 0x30,
    Copy = 0x31,
    Move = 0x32,
    MakeRecord = 0x33,
    Extract = 0x34,
    MakeArray = 0x35,
    Throw = 0x36,
    TryBegin = 0x37,
    TryEnd = 0x38,
    Catch = 0x39,
    Cleanup = 0x3A,
    TypeId = 0x3B,
    Pop = 0x3C,
    Exit = 0x3D,
    LoadFunc = 0x3E,
    // M1D-B2b additive extension. NEW_ARRAY carries the result pointer type in
    // type_ref and no operands; the element count is on the evaluation stack
    // (the same stack convention as D37 NEW_ARRAY). NEW keeps allocating one
    // object for both class and non-class targets. A class element type is
    // accepted and every element uses the physical class record (including the
    // hidden virtual class-id); D17 lowering runs the per-element default
    // constructor chain and writes each element's most-derived class id.
    NewArray = 0x3F,
    // M1D-B2b new-class-array extension (additive). ARRAY_LENGTH carries the
    // result integer type in type_ref (the lowering uses D17 long, a 64-bit
    // signed integer) and no operands. It pops one pointer to a live
    // NEW_OBJECT/NEW_ARRAY allocation and pushes that allocation's element
    // count: 1 for NEW_OBJECT, the runtime NEW_ARRAY count otherwise. The
    // count is unsigned-normalized (0 is a valid length; a signed negative
    // NEW_ARRAY count never reaches this instruction because NEW_ARRAY itself
    // fails allocation). Null/local/stale/interior/foreign pointers are
    // rejected with E_RUNTIME_BAD_DELETE. D17 delete lowering reads this length
    // before running a class destructor loop, so emitting ARRAY_LENGTH is what
    // makes `delete p` destroy all elements of a `new C[n]` allocation in
    // reverse index order. The matching D37 opcode is ARRAY_LENGTH=69.
    ArrayLength = 0x40
};

enum class OperandKind : std::uint8_t {
    ValueId = 0,
    ConstId = 1,
    SymbolId = 2,
    BlockId = 3,
    FieldId = 4,
    Immediate = 5,
    ImportId = 6
};

inline constexpr std::uint8_t kOperandKindMax = 6;

struct Operand {
    OperandKind kind = OperandKind::ValueId;
    std::uint64_t value = 0;

    static Operand value_id(std::uint64_t id);
    static Operand const_id(std::uint64_t id);
    static Operand symbol_id(std::uint64_t id);
    static Operand block_id(std::uint64_t id);
    static Operand field_id(std::uint64_t id);
    static Operand immediate(std::uint64_t value);
    static Operand import_id(std::uint64_t id);
};

struct Instruction {
    std::uint16_t opcode = 0;
    std::uint8_t flags = 0;
    std::uint64_t type_ref = 0;
    std::vector<Operand> operands;
};

struct Block {
    std::uint64_t block_id = 0;
    std::vector<Instruction> instructions;
};

struct ExceptionRecord {
    std::uint64_t try_block = 0;
    std::uint64_t catch_block = 0;
    std::uint64_t cleanup_block = 0;
    std::uint64_t catch_type = 0;
    std::uint16_t flags = 0;
};

struct Function {
    std::uint64_t func_id = 0;
    std::uint64_t symbol_id = 0;
    std::uint16_t target_id = static_cast<std::uint16_t>(TargetId::Portable);
    std::uint32_t unit_id = 0;
    std::uint16_t flags = 0;
    std::uint64_t local_count = 0;
    std::vector<Block> blocks;
    std::vector<ExceptionRecord> exceptions;

    // Present in the encoding only when flags.template_body is set.
    std::uint64_t template_id = 0;
    std::uint64_t member_index = 0;

    bool template_body() const noexcept {
        return (flags & kFunctionFlagTemplateBody) != 0;
    }
};

struct IrModule {
    std::vector<Function> functions;
};

// The block-terminator set used by this implementation (an approved correction;
// D17 section 8 states the rule but never enumerates the opcodes): RET (0x28),
// BR (0x29), COND_BR (0x2A), SWITCH (0x2B), UNREACHABLE (0x2C), THROW (0x36).
bool is_terminator_opcode(std::uint16_t opcode) noexcept;

// Structural validation shared by the IR encoder and decoder:
//   * function target_id is in 0..4 (membership in the opaque TARGETS segment
//     is not checked in this pass);
//   * each Block has at least one instruction and its last instruction is a
//     terminator from is_terminator_opcode();
//   * operand kinds are 0..6;
//   * exception block references are 0 or name a block of the same function;
//   * (symbol_id, target_id) pairs are unique across the module; for
//     symbol-less functions (symbol_id 0) the D17 function flags join the key,
//     so the hidden init function and the additive hidden module-teardown
//     function (kFunctionFlagModuleTeardown) can coexist while two functions
//     with the same symbol/flags/target remain duplicates.
// It does not validate COND_BR operand/target layout (D17 defines none), does
// not enforce signature equality of variants, TARGETS membership, or
// TRY_*/CATCH opcode/table agreement (see file header).
void validate_ir(const IrModule& module);

Bytes encode_ir(const IrModule& module);
IrModule decode_ir(const std::uint8_t* data, std::size_t size);
inline IrModule decode_ir(const Bytes& data) {
    return decode_ir(data.data(), data.size());
}

// Builder-style construction. Instructions are appended to the block opened by
// the most recent begin_block() call; exception records are appended to the
// function-level exception table.
class FunctionBuilder {
public:
    FunctionBuilder(std::uint64_t func_id, std::uint64_t symbol_id);

    FunctionBuilder& target(std::uint16_t target_id);
    FunctionBuilder& unit(std::uint32_t unit_id);
    FunctionBuilder& flags(std::uint16_t function_flags);
    FunctionBuilder& locals(std::uint64_t local_count);

    // Sets flags.template_body and the two conditional fields.
    FunctionBuilder& template_body(std::uint64_t template_id,
                                   std::uint64_t member_index);

    FunctionBuilder& begin_block(std::uint64_t block_id);

    FunctionBuilder& emit(std::uint16_t opcode, std::uint64_t type_ref,
                          std::vector<Operand> operands = {},
                          std::uint8_t instruction_flags = 0);
    FunctionBuilder& emit(Opcode opcode, std::uint64_t type_ref,
                          std::vector<Operand> operands = {},
                          std::uint8_t instruction_flags = 0);

    FunctionBuilder& add_exception(const ExceptionRecord& exception);

    const Function& function() const noexcept {
        return function_;
    }

    Function build() const {
        return function_;
    }

private:
    Function function_;
    bool has_block_ = false;
};

class IrBuilder {
public:
    // The returned reference stays valid until the IrBuilder is destroyed.
    FunctionBuilder& begin_function(std::uint64_t func_id,
                                    std::uint64_t symbol_id);

    IrModule build() const;

private:
    std::vector<std::unique_ptr<FunctionBuilder>> builders_;
};

// ---------------------------------------------------------------------------
// Opaque segments and the RCIF1 file container
// ---------------------------------------------------------------------------

struct HeaderOptions {
    std::uint16_t flags = 0;
    std::uint64_t required_features = 0;
    std::uint64_t optional_features = 0;
    std::uint16_t target_id = static_cast<std::uint16_t>(TargetId::Portable);
};

struct Segment {
    SegmentId id = SegmentId::Ir;
    std::uint16_t flags = 0;
    Bytes payload;
};

// .rci container. Every D17 segment ID allowed in .rci is stored (the segment
// table codec itself covers all 16 IDs); payloads other than
// IR/STRINGS/CONST/TYPES/SYMBOLS/IMPORTS/DEPENDS/GLOBALS are opaque and never
// interpreted or validated.
//
// Writer rules (serialize): known IDs only, no duplicate IDs, valid segment
// flags, EXPORTS and DOCS forbidden, all mandatory .rci segments present
// (IR/STRINGS/CONST/TYPES/SYMBOLS/IMPORTS/DEPENDS/GLOBALS), DEBUG (if present)
// last, segments emitted in ascending ID order, 8-byte aligned offsets,
// IR/STRINGS/CONST/TYPES/SYMBOLS/IMPORTS/DEPENDS/GLOBALS payloads structurally
// validated.
//
// Reader rules (parse): the same rules plus magic/version/kind/endian,
// header_size/file_size, reserved bytes, headers flags, required features,
// target_id, segment table bounds, ordering, non-overlap, alignment, range.
//
// Feature bits are written verbatim. Unknown required-feature bits are
// rejected; unknown optional-feature bits are tolerated.
class RcifFile {
public:
    HeaderOptions header;
    std::vector<Segment> segments;

    Segment* find(SegmentId id) noexcept;
    const Segment* find(SegmentId id) const noexcept;
    bool has(SegmentId id) const noexcept;

    // Adds or replaces the segment. The default flag is "required", which is
    // the default chosen for the mandatory structured sections; pass
    // kSegmentFlagOptional explicitly for optional opaque segments.
    void set_segment(SegmentId id, Bytes payload,
                     std::uint16_t flags = kSegmentFlagRequired);

    void set_strings(const StringTable& table);
    void set_ir(const IrModule& module);
    void set_constants(const ConstPool& pool);
    void set_types(const TypeTable& table);
    void set_symbols(const SymbolTable& table);
    void set_imports(const ImportTable& table);
    void set_depends(const DependTable& table);
    void set_globals(const GlobalTable& table);

    // Typed accessors; throw MissingSegment when the segment is absent and the
    // section decoding error when the payload is malformed.
    StringTable strings() const;
    IrModule ir() const;
    ConstPool constants() const;
    TypeTable types() const;
    SymbolTable symbols() const;
    ImportTable imports() const;
    DependTable depends() const;
    GlobalTable globals() const;

    // Serializes the whole file. The segment vector may be in any order; it is
    // emitted sorted by ID. Returns the complete byte image.
    Bytes serialize() const;

    // Parses and validates a complete .rci image.
    static RcifFile parse(const Bytes& data);
};

} // namespace rc::format::rcif

#endif
