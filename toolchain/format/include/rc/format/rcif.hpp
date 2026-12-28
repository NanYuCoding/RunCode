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
//   * IR (D17 section 8) structures, a builder, and encode/decode;
//   * CONST (D17 section 10) encode/decode for kinds 0..6;
//   * TYPES (D17 section 11) TypeTable/TypeRecord/TypeItem encode/decode and
//     structural validation under the corrected kind, flag and item-role
//     schema described below;
//   * opaque payload storage for every other .rci-allowed D17 segment ID.
//
// Deliberately NOT implemented in this pass (payloads stay opaque):
//   SYMBOLS, IMPORTS, DEPENDS, GLOBALS, TEMPLATES, EMBED, EXTINFO, TARGETS,
//   ALIASES, DEBUG. The writer validates only the container rules for those
//   segments, never their payload bytes.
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
//     Char/Short/Int/Long. TypeId semantic flags (documentation only) use
//     bits 0..5 (const, virtual, override, final, vtable, unsigned).
//   * const applies to the type node it directly prefixes: `const int*` is a
//     Pointer node whose base_type_id names a const Int node and whose own
//     flags are clear; `const (int*)` is a Pointer node carrying the const
//     flag; `const int&` is a Reference node with no const flag whose base
//     names the const Int node.
//   * TYPES and every IR/CONST type reference remain local varuint type IDs,
//     as D17 writes them. The tagged TypeRef canonical encoding (tag + payload)
//     is not mixed into the on-disk form.
//   * D17 gives no widths for the TypeItem role fields: default_kind,
//     param_kind and visibility are u8, value_bits is u64, slot is u16, and
//     every ID/ref is varuint. TypeItem keeps D17's common header (role u8 +
//     flags u16); D17 defines no TypeItem flag bits, so those flags are
//     preserved verbatim and not interpreted. visibility, default_kind and
//     param_kind values are carried without interpretation too.
//
// Remaining limitations and D17 ambiguities that this implementation does not
// silently resolve:
//   * Canonical TypeId bytes (D17 "RCIF-TYPE-v1") are NOT computed in this
//     pass. TypeRecord.type_id is a table-local id, the semantic flag
//     constants are documentation only, and no API derives, compares or
//     persists TypeIds. This is the remaining type-model gap.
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
//   * IR "last instruction must be a terminator" cannot be checked because
//     D17 never enumerates which opcodes terminate (it explicitly says there
//     is no terminator_kind). That rule is not enforced.
//   * Function target_id membership in TARGETS, variant signature equality,
//     and TRY_* opcode/exception-table agreement need SYMBOLS/TARGETS (still
//     opaque here) or semantic opcode knowledge; only the numeric target range
//     (0..4), uniqueness of (symbol_id, target_id) and exception block
//     references are checked in IR.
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
    DuplicateTypeId = 29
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

// TypeId semantic flags from D17 section 11. They are documented here (and
// their bit values are fixed) but this pass does not compute canonical TypeId
// bytes, so no codec or validator consumes them yet.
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
    NestedType = 10
};

inline constexpr std::uint8_t kTypeItemRoleMax = 10;
inline constexpr std::uint16_t kTypeItemNoSlot = 0xFFFFu;

// One TypeItem. Only the fields of the selected role are encoded; the rest
// keep their defaults and are zero on decode. All u8/u16/u64 fields below are
// written little endian; every ID/ref is a varuint local to the TYPES table.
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
    std::uint64_t type_id = 0;
    TypeKind kind = TypeKind::Void;
    std::uint16_t flags = 0;
    std::uint64_t name_ref = 0;
    std::uint64_t base_type_id = 0;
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
//   * type IDs are unique;
//   * every item role is in 0..10.
// It does not resolve base_type_id/item type_id references (local IDs may be
// forward references), does not interpret visibility/default_kind/param_kind
// or TypeItem flags, and does not compute canonical TypeId bytes.
void validate_types(const TypeTable& table);

Bytes encode_types(const TypeTable& table);
TypeTable decode_types(const std::uint8_t* data, std::size_t size);
inline TypeTable decode_types(const Bytes& data) {
    return decode_types(data.data(), data.size());
}

// ---------------------------------------------------------------------------
// IR (D17 section 8)
// ---------------------------------------------------------------------------

inline constexpr std::uint16_t kFunctionFlagTemplateBody = 0x0001u;
inline constexpr std::uint16_t kFunctionFlagSpecializationBody = 0x0002u;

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
    TypeId = 0x3B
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

// Structural validation shared by the IR encoder and decoder:
//   * function target_id is in 0..4 (membership in the opaque TARGETS segment
//     is not checked in this pass);
//   * operand kinds are 0..6;
//   * exception block references are 0 or name a block of the same function;
//   * (symbol_id, target_id) pairs are unique across the module.
// It does not enforce terminator opcodes, signature equality of variants,
// TARGETS membership, or TRY_*/CATCH opcode/table agreement (see file header).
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
// IR/STRINGS/CONST/TYPES are opaque and never interpreted or validated.
//
// Writer rules (serialize): known IDs only, no duplicate IDs, valid segment
// flags, EXPORTS and DOCS forbidden, all mandatory .rci segments present
// (IR/STRINGS/CONST/TYPES/SYMBOLS/IMPORTS/DEPENDS/GLOBALS), DEBUG (if present)
// last, segments emitted in ascending ID order, 8-byte aligned offsets,
// IR/STRINGS/CONST/TYPES payloads structurally validated.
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

    // Typed accessors; throw MissingSegment when the segment is absent and the
    // section decoding error when the payload is malformed.
    StringTable strings() const;
    IrModule ir() const;
    ConstPool constants() const;
    TypeTable types() const;

    // Serializes the whole file. The segment vector may be in any order; it is
    // emitted sorted by ID. Returns the complete byte image.
    Bytes serialize() const;

    // Parses and validates a complete .rci image.
    static RcifFile parse(const Bytes& data);
};

} // namespace rc::format::rcif

#endif
