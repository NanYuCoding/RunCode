#include "rc/format/rcif.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <sstream>
#include <tuple>
#include <utility>

namespace rc::format::rcif {
namespace {

[[noreturn]] void fail(ErrorCode code, const std::string& message) {
    throw Error(code, message);
}

std::string number_text(std::uint64_t value) {
    std::ostringstream out;
    out << value;
    return out.str();
}

std::string id_text(std::uint16_t id) {
    std::ostringstream out;
    out << "0x" << std::hex << id;
    return out.str();
}

std::string name_text(SegmentId id) {
    std::ostringstream out;
    out << segment_name(id) << " (" << id_text(static_cast<std::uint16_t>(id)) << ")";
    return out.str();
}

bool is_known_segment_id(std::uint16_t id) {
    return id >= 0x01u && id <= 0x10u;
}

bool is_forbidden_in_rci(SegmentId id) {
    return id == SegmentId::Exports || id == SegmentId::Docs;
}

const SegmentId* mandatory_segments_begin();
const SegmentId* mandatory_segments_end();

const SegmentId kMandatorySegments[] = {
    SegmentId::Ir,      SegmentId::Strings, SegmentId::Const,
    SegmentId::Types,   SegmentId::Symbols, SegmentId::Imports,
    SegmentId::Depends, SegmentId::Globals,
};

const SegmentId* mandatory_segments_begin() {
    return kMandatorySegments;
}

const SegmentId* mandatory_segments_end() {
    return kMandatorySegments + sizeof(kMandatorySegments) / sizeof(kMandatorySegments[0]);
}

void validate_segment_flags(std::uint16_t flags) {
    if ((flags & static_cast<std::uint16_t>(~kSegmentFlagsMask)) != 0) {
        fail(ErrorCode::SegmentFlags,
             "segment flags contain reserved bits: " + id_text(flags));
    }
    const bool required = (flags & kSegmentFlagRequired) != 0;
    const bool optional = (flags & kSegmentFlagOptional) != 0;
    if (required && optional) {
        fail(ErrorCode::SegmentFlags,
             "segment flags set both required and optional");
    }
}

void validate_header_fields(const Header& header) {
    if (header.format_major != kFormatMajor || header.format_minor != kFormatMinor) {
        fail(ErrorCode::UnsupportedVersion,
             "unsupported RCIF version " + number_text(header.format_major) + "." +
                 number_text(header.format_minor) + " (expected " +
                 number_text(kFormatMajor) + "." + number_text(kFormatMinor) + ")");
    }
    if (header.kind != kKindRci) {
        fail(ErrorCode::BadHeader,
             "header kind must be 1 (.rci), got " + number_text(header.kind));
    }
    if (header.endian != kEndianLittle) {
        fail(ErrorCode::BadHeader,
             "header endian must be 1 (little), got " + number_text(header.endian));
    }
    if ((header.flags & static_cast<std::uint16_t>(~kHeaderFlagsMask)) != 0) {
        fail(ErrorCode::BadHeader,
             "header flags contain reserved bits: " + id_text(header.flags));
    }
    if ((header.required_features & ~kKnownFeaturesMask) != 0) {
        fail(ErrorCode::UnsupportedFeature,
             "required_features has unknown bits: " + id_text(header.required_features));
    }
    if (header.target_id > kTargetIdMax) {
        fail(ErrorCode::BadTargetId,
             "target_id " + number_text(header.target_id) + " is not in 0..4");
    }
}

// Count * min_bytes must fit the remaining section bytes. This runs before
// reserve(), so a corrupt count can never force a huge allocation.
void check_count_fits(std::uint64_t count, std::size_t remaining,
                      std::size_t min_bytes, const char* what) {
    if (min_bytes != 0 &&
        count > static_cast<std::uint64_t>(remaining / min_bytes)) {
        fail(ErrorCode::Truncated,
             std::string(what) + " exceeds the remaining section bytes");
    }
}

void require_reader(const Reader& reader, const char* section, const char* what) {
    if (!reader.ok()) {
        fail(ErrorCode::Truncated,
             std::string(section) + ": section is truncated or contains an invalid varuint while reading " +
                 what);
    }
}

std::uint64_t align8(std::uint64_t value) {
    return (value + 7u) & ~std::uint64_t(7u);
}

std::uint16_t segment_raw_id(SegmentId id) {
    return static_cast<std::uint16_t>(id);
}

constexpr std::size_t kMinFunctionBytes = 13;
constexpr std::size_t kMinBlockBytes = 2;
constexpr std::size_t kMinInstructionBytes = 5;
constexpr std::size_t kMinOperandBytes = 2;
constexpr std::size_t kMinExceptionBytes = 6;
constexpr std::size_t kMinConstantBytes = 3;
// type_id, kind, flags, name_ref, base_type_id and item_count.
constexpr std::size_t kMinTypeRecordBytes = 7;
// role, flags and at least one payload byte (return has only type_id).
constexpr std::size_t kMinTypeItemBytes = 4;
// symbol_id, name_ref, kind, flags, signature_ref, definition_ref.
constexpr std::size_t kMinSymbolBytes = 7;
// import_id, name_ref, provider_ref, kind, signature_ref, flags.
constexpr std::size_t kMinImportBytes = 7;
// name_ref, flags.
constexpr std::size_t kMinDependBytes = 3;
// global_id, symbol_id, type_id, init_kind, init_ref, flags.
constexpr std::size_t kMinGlobalBytes = 7;

bool type_kind_allows_unsigned(TypeKind kind) {
    return kind == TypeKind::Char || kind == TypeKind::Short ||
           kind == TypeKind::Int || kind == TypeKind::Long;
}

} // namespace

const char* segment_name(SegmentId id) noexcept {
    switch (id) {
    case SegmentId::Ir: return "IR";
    case SegmentId::Strings: return "STRINGS";
    case SegmentId::Const: return "CONST";
    case SegmentId::Types: return "TYPES";
    case SegmentId::Symbols: return "SYMBOLS";
    case SegmentId::Exports: return "EXPORTS";
    case SegmentId::Imports: return "IMPORTS";
    case SegmentId::Depends: return "DEPENDS";
    case SegmentId::Globals: return "GLOBALS";
    case SegmentId::Templates: return "TEMPLATES";
    case SegmentId::Embed: return "EMBED";
    case SegmentId::Extinfo: return "EXTINFO";
    case SegmentId::Docs: return "DOCS";
    case SegmentId::Targets: return "TARGETS";
    case SegmentId::Aliases: return "ALIASES";
    case SegmentId::Debug: return "DEBUG";
    }
    return "unknown";
}

const char* error_code_name(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::BadMagic: return "bad-magic";
    case ErrorCode::UnsupportedVersion: return "unsupported-version";
    case ErrorCode::BadHeader: return "bad-header";
    case ErrorCode::BadFileSize: return "bad-file-size";
    case ErrorCode::UnsupportedFeature: return "unsupported-feature";
    case ErrorCode::BadTargetId: return "bad-target-id";
    case ErrorCode::BadSegmentTable: return "bad-segment-table";
    case ErrorCode::SegmentOrder: return "segment-order";
    case ErrorCode::SegmentDuplicate: return "segment-duplicate";
    case ErrorCode::SegmentOverlap: return "segment-overlap";
    case ErrorCode::SegmentAlignment: return "segment-alignment";
    case ErrorCode::SegmentRange: return "segment-range";
    case ErrorCode::SegmentFlags: return "segment-flags";
    case ErrorCode::UnknownSegment: return "unknown-segment";
    case ErrorCode::ForbiddenSegment: return "forbidden-segment";
    case ErrorCode::MissingSegment: return "missing-segment";
    case ErrorCode::Truncated: return "truncated";
    case ErrorCode::MalformedSection: return "malformed-section";
    case ErrorCode::TrailingBytes: return "trailing-bytes";
    case ErrorCode::InvalidOperandKind: return "invalid-operand-kind";
    case ErrorCode::InvalidConstKind: return "invalid-const-kind";
    case ErrorCode::InvalidExceptionReference: return "invalid-exception-reference";
    case ErrorCode::DuplicateFunctionVariant: return "duplicate-function-variant";
    case ErrorCode::CountOverflow: return "count-overflow";
    case ErrorCode::BuilderMisuse: return "builder-misuse";
    case ErrorCode::InvalidTypeKind: return "invalid-type-kind";
    case ErrorCode::InvalidTypeFlags: return "invalid-type-flags";
    case ErrorCode::InvalidTypeItemRole: return "invalid-type-item-role";
    case ErrorCode::DuplicateTypeId: return "duplicate-type-id";
    case ErrorCode::InvalidSymbolKind: return "invalid-symbol-kind";
    case ErrorCode::InvalidSymbolFlags: return "invalid-symbol-flags";
    case ErrorCode::DuplicateSymbolId: return "duplicate-symbol-id";
    case ErrorCode::DuplicateImportId: return "duplicate-import-id";
    case ErrorCode::InvalidGlobalInitKind: return "invalid-global-init-kind";
    case ErrorCode::InvalidGlobalFlags: return "invalid-global-flags";
    case ErrorCode::DuplicateGlobalId: return "duplicate-global-id";
    case ErrorCode::EmptyBlock: return "empty-block";
    case ErrorCode::InvalidBlockTerminator: return "invalid-block-terminator";
    case ErrorCode::InvalidTypeMetadata: return "invalid-type-metadata";
    }
    return "unknown";
}

Error::Error(ErrorCode code, const std::string& message)
    : std::runtime_error("rcif[" + std::string(error_code_name(code)) + "]: " + message),
      code_(code) {}

// ---------------------------------------------------------------------------
// Header and segment table
// ---------------------------------------------------------------------------

void encode_header(Bytes& out, const Header& header) {
    validate_header_fields(header);
    // D17 labels the 4-byte magic "RCIF1"; the offset table puts format_major
    // at 4, so the literal 4-byte field is "RCIF" and format_major=1 carries
    // the version suffix. See the file header notes.
    append_bytes(out, reinterpret_cast<const std::uint8_t*>("RCIF"), 4);
    append_u16(out, header.format_major);
    append_u16(out, header.format_minor);
    append_u16(out, 0); // reserved
    append_u16(out, static_cast<std::uint16_t>(kHeaderSize));
    append_u8(out, header.kind);
    append_u8(out, header.endian);
    append_u16(out, header.flags);
    append_u32(out, header.segment_count);
    append_u32(out, 0); // reserved
    append_u64(out, header.file_size);
    append_u64(out, header.required_features);
    append_u64(out, header.optional_features);
    append_u16(out, header.target_id);
    append_zeros(out, 14); // reserved
}

Header decode_header(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < kHeaderSize) {
        fail(ErrorCode::Truncated, "RCIF header requires 64 bytes");
    }
    if (data[0] != 'R' || data[1] != 'C' || data[2] != 'I' || data[3] != 'F') {
        fail(ErrorCode::BadMagic,
             "expected 4-byte magic \"RCIF\" (RCIF1; format_major must be 1)");
    }

    Reader reader(data, size);
    if (!reader.skip(4)) { // magic, already checked above
        fail(ErrorCode::Truncated, "RCIF header requires 64 bytes");
    }
    Header header;
    header.format_major = reader.u16();
    header.format_minor = reader.u16();
    const std::uint16_t reserved0 = reader.u16();
    const std::uint16_t header_size = reader.u16();
    header.kind = reader.u8();
    header.endian = reader.u8();
    header.flags = reader.u16();
    header.segment_count = reader.u32();
    const std::uint32_t reserved1 = reader.u32();
    header.file_size = reader.u64();
    header.required_features = reader.u64();
    header.optional_features = reader.u64();
    header.target_id = reader.u16();
    Bytes reserved_tail;
    const bool tail_ok = reader.bytes(kHeaderSize - 50, reserved_tail);
    if (!reader.ok() || !tail_ok) {
        fail(ErrorCode::Truncated, "RCIF header requires 64 bytes");
    }
    for (std::uint8_t byte : reserved_tail) {
        if (byte != 0) {
            fail(ErrorCode::BadHeader, "reserved header bytes must be zero");
        }
    }
    if (reserved0 != 0 || reserved1 != 0) {
        fail(ErrorCode::BadHeader, "reserved header fields must be zero");
    }
    if (header_size != kHeaderSize) {
        fail(ErrorCode::BadHeader,
             "header_size must be 64, got " + number_text(header_size));
    }
    validate_header_fields(header);
    return header;
}

void encode_segment_entry(Bytes& out, const SegmentEntry& entry) {
    const std::uint16_t raw_id = segment_raw_id(entry.id);
    if (!is_known_segment_id(raw_id)) {
        fail(ErrorCode::UnknownSegment, "unknown segment id " + id_text(raw_id));
    }
    validate_segment_flags(entry.flags);
    append_u16(out, raw_id);
    append_u16(out, entry.flags);
    append_u64(out, entry.offset);
    append_u64(out, entry.size);
    append_u32(out, 0); // reserved
}

SegmentEntry decode_segment_entry(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < kSegmentEntrySize) {
        fail(ErrorCode::Truncated, "segment table entry requires 24 bytes");
    }
    Reader reader(data, size);
    SegmentEntry entry;
    const std::uint16_t raw_id = reader.u16();
    entry.flags = reader.u16();
    entry.offset = reader.u64();
    entry.size = reader.u64();
    const std::uint32_t reserved = reader.u32();
    if (!reader.ok()) {
        fail(ErrorCode::Truncated, "segment table entry requires 24 bytes");
    }
    if (!is_known_segment_id(raw_id)) {
        fail(ErrorCode::UnknownSegment, "unknown segment id " + id_text(raw_id));
    }
    entry.id = static_cast<SegmentId>(raw_id);
    validate_segment_flags(entry.flags);
    if (reserved != 0) {
        fail(ErrorCode::BadSegmentTable,
             "segment table entry reserved word must be zero");
    }
    return entry;
}

// ---------------------------------------------------------------------------
// STRINGS
// ---------------------------------------------------------------------------

std::uint32_t StringTable::add(const std::string& value) {
    const std::uint64_t max_count = std::numeric_limits<std::uint32_t>::max();
    if (static_cast<std::uint64_t>(entries.size()) >= max_count) {
        fail(ErrorCode::CountOverflow, "STRINGS string_count exceeds u32");
    }
    entries.push_back(value);
    return static_cast<std::uint32_t>(entries.size() - 1);
}

const std::string& StringTable::at(std::uint32_t index) const {
    if (static_cast<std::size_t>(index) >= entries.size()) {
        fail(ErrorCode::BuilderMisuse, "STRINGS index " + number_text(index) + " is out of range");
    }
    return entries[index];
}

bool StringTable::find(const std::string& value, std::uint32_t& index) const {
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i] == value) {
            index = static_cast<std::uint32_t>(i);
            return true;
        }
    }
    return false;
}

Bytes encode_strings(const StringTable& table) {
    if (static_cast<std::uint64_t>(table.entries.size()) >
        std::numeric_limits<std::uint32_t>::max()) {
        fail(ErrorCode::CountOverflow, "STRINGS string_count exceeds u32");
    }
    Bytes out;
    append_u32(out, static_cast<std::uint32_t>(table.entries.size()));
    for (const std::string& value : table.entries) {
        append_string(out, value);
    }
    return out;
}

StringTable decode_strings(const std::uint8_t* data, std::size_t size) {
    Reader reader(data, size);
    const std::uint32_t count = reader.u32();
    require_reader(reader, "STRINGS", "string_count");

    StringTable table;
    // Every string needs at least one byte for its varuint length.
    check_count_fits(count, reader.remaining(), 1, "STRINGS string_count");
    table.entries.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint64_t length = reader.varuint();
        require_reader(reader, "STRINGS", "string length");
        if (length > static_cast<std::uint64_t>(reader.remaining())) {
            fail(ErrorCode::Truncated,
                 "STRINGS string length " + number_text(length) +
                     " exceeds the segment payload");
        }
        Bytes bytes;
        if (!reader.bytes(static_cast<std::size_t>(length), bytes)) {
            fail(ErrorCode::Truncated, "STRINGS: truncated string bytes");
        }
        table.entries.emplace_back(bytes.begin(), bytes.end());
    }
    if (reader.remaining() != 0) {
        fail(ErrorCode::TrailingBytes,
             "STRINGS has " + number_text(reader.remaining()) +
                 " trailing bytes after string_count strings");
    }
    return table;
}

// ---------------------------------------------------------------------------
// CONST
// ---------------------------------------------------------------------------

Constant Constant::make_i64(std::uint64_t const_id, std::uint64_t type_ref,
                            std::int64_t value) {
    Constant constant;
    constant.id = const_id;
    constant.kind = ConstKind::I64;
    constant.type_ref = type_ref;
    constant.i64_value = value;
    return constant;
}

Constant Constant::make_u64(std::uint64_t const_id, std::uint64_t type_ref,
                            std::uint64_t value) {
    Constant constant;
    constant.id = const_id;
    constant.kind = ConstKind::U64;
    constant.type_ref = type_ref;
    constant.u64_value = value;
    return constant;
}

Constant Constant::make_f64(std::uint64_t const_id, std::uint64_t type_ref,
                            double value) {
    Constant constant;
    constant.id = const_id;
    constant.kind = ConstKind::F64;
    constant.type_ref = type_ref;
    constant.f64_value = value;
    return constant;
}

Constant Constant::make_string(std::uint64_t const_id, std::uint64_t type_ref,
                               std::string value) {
    Constant constant;
    constant.id = const_id;
    constant.kind = ConstKind::String;
    constant.type_ref = type_ref;
    constant.string_value = std::move(value);
    return constant;
}

Constant Constant::make_bytes(std::uint64_t const_id, std::uint64_t type_ref,
                              Bytes value) {
    Constant constant;
    constant.id = const_id;
    constant.kind = ConstKind::Bytes;
    constant.type_ref = type_ref;
    constant.bytes_value = std::move(value);
    return constant;
}

Constant Constant::make_type_ref(std::uint64_t const_id, std::uint64_t type_ref,
                                 std::uint64_t referenced_type_ref) {
    Constant constant;
    constant.id = const_id;
    constant.kind = ConstKind::TypeRef;
    constant.type_ref = type_ref;
    constant.reference = referenced_type_ref;
    return constant;
}

Constant Constant::make_null(std::uint64_t const_id, std::uint64_t type_ref) {
    Constant constant;
    constant.id = const_id;
    constant.kind = ConstKind::Null;
    constant.type_ref = type_ref;
    return constant;
}

std::size_t ConstPool::add(Constant value) {
    const std::uint64_t max_count = std::numeric_limits<std::uint32_t>::max();
    if (static_cast<std::uint64_t>(constants.size()) >= max_count) {
        fail(ErrorCode::CountOverflow, "CONST const_count exceeds u32");
    }
    constants.push_back(std::move(value));
    return constants.size() - 1;
}

const Constant* ConstPool::find(std::uint64_t const_id) const noexcept {
    for (const Constant& constant : constants) {
        if (constant.id == const_id) return &constant;
    }
    return nullptr;
}

Bytes encode_consts(const ConstPool& pool) {
    if (static_cast<std::uint64_t>(pool.constants.size()) >
        std::numeric_limits<std::uint32_t>::max()) {
        fail(ErrorCode::CountOverflow, "CONST const_count exceeds u32");
    }
    Bytes out;
    append_u32(out, static_cast<std::uint32_t>(pool.constants.size()));
    for (const Constant& constant : pool.constants) {
        const std::uint8_t kind = static_cast<std::uint8_t>(constant.kind);
        if (kind > static_cast<std::uint8_t>(ConstKind::Null)) {
            fail(ErrorCode::InvalidConstKind,
                 "invalid CONST kind " + number_text(kind));
        }
        append_varuint(out, constant.id);
        append_u8(out, kind);
        append_varuint(out, constant.type_ref);
        switch (constant.kind) {
        case ConstKind::I64:
            append_u64(out, static_cast<std::uint64_t>(constant.i64_value));
            break;
        case ConstKind::U64:
            append_u64(out, constant.u64_value);
            break;
        case ConstKind::F64:
            append_f64(out, constant.f64_value);
            break;
        case ConstKind::String:
            append_string(out, constant.string_value);
            break;
        case ConstKind::Bytes:
            append_varuint(out, static_cast<std::uint64_t>(constant.bytes_value.size()));
            append_bytes(out, constant.bytes_value);
            break;
        case ConstKind::TypeRef:
            append_varuint(out, constant.reference);
            break;
        case ConstKind::Null:
            break;
        }
    }
    return out;
}

ConstPool decode_consts(const std::uint8_t* data, std::size_t size) {
    Reader reader(data, size);
    const std::uint32_t count = reader.u32();
    require_reader(reader, "CONST", "const_count");

    ConstPool pool;
    check_count_fits(count, reader.remaining(), kMinConstantBytes, "CONST const_count");
    pool.constants.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        Constant constant;
        constant.id = reader.varuint();
        require_reader(reader, "CONST", "const_id");
        const std::uint8_t kind = reader.u8();
        require_reader(reader, "CONST", "kind");
        constant.type_ref = reader.varuint();
        require_reader(reader, "CONST", "type_ref");
        if (kind > static_cast<std::uint8_t>(ConstKind::Null)) {
            fail(ErrorCode::InvalidConstKind,
                 "invalid CONST kind " + number_text(kind) + " for const_id " +
                     number_text(constant.id));
        }
        constant.kind = static_cast<ConstKind>(kind);

        switch (constant.kind) {
        case ConstKind::I64:
            constant.i64_value = static_cast<std::int64_t>(reader.u64());
            require_reader(reader, "CONST", "i64 payload");
            break;
        case ConstKind::U64:
            constant.u64_value = reader.u64();
            require_reader(reader, "CONST", "u64 payload");
            break;
        case ConstKind::F64:
            constant.f64_value = reader.f64();
            require_reader(reader, "CONST", "f64 payload");
            break;
        case ConstKind::String: {
            const std::uint64_t length = reader.varuint();
            require_reader(reader, "CONST", "string length");
            if (length > static_cast<std::uint64_t>(reader.remaining())) {
                fail(ErrorCode::Truncated,
                     "CONST string length " + number_text(length) +
                         " exceeds the segment payload");
            }
            Bytes bytes;
            if (!reader.bytes(static_cast<std::size_t>(length), bytes)) {
                fail(ErrorCode::Truncated, "CONST: truncated string bytes");
            }
            constant.string_value.assign(bytes.begin(), bytes.end());
            break;
        }
        case ConstKind::Bytes: {
            const std::uint64_t length = reader.varuint();
            require_reader(reader, "CONST", "bytes length");
            if (length > static_cast<std::uint64_t>(reader.remaining())) {
                fail(ErrorCode::Truncated,
                     "CONST bytes length " + number_text(length) +
                         " exceeds the segment payload");
            }
            if (!reader.bytes(static_cast<std::size_t>(length), constant.bytes_value)) {
                fail(ErrorCode::Truncated, "CONST: truncated bytes payload");
            }
            break;
        }
        case ConstKind::TypeRef:
            constant.reference = reader.varuint();
            require_reader(reader, "CONST", "type_ref payload");
            break;
        case ConstKind::Null:
            break;
        }
        pool.constants.push_back(std::move(constant));
    }
    if (reader.remaining() != 0) {
        fail(ErrorCode::TrailingBytes,
             "CONST has " + number_text(reader.remaining()) +
                 " trailing bytes after const_count constants");
    }
    return pool;
}

// ---------------------------------------------------------------------------
// TYPES
// ---------------------------------------------------------------------------

std::size_t TypeTable::add(TypeRecord value) {
    const std::uint64_t max_count = std::numeric_limits<std::uint32_t>::max();
    if (static_cast<std::uint64_t>(types.size()) >= max_count) {
        fail(ErrorCode::CountOverflow, "TYPES type_count exceeds u32");
    }
    types.push_back(std::move(value));
    return types.size() - 1;
}

const TypeRecord* TypeTable::find(std::uint64_t type_id) const noexcept {
    for (const TypeRecord& record : types) {
        if (record.type_id == type_id) return &record;
    }
    return nullptr;
}

void validate_types(const TypeTable& table) {
    if (static_cast<std::uint64_t>(table.types.size()) >
        std::numeric_limits<std::uint32_t>::max()) {
        fail(ErrorCode::CountOverflow, "TYPES type_count exceeds u32");
    }
    std::set<std::uint64_t> ids;
    for (const TypeRecord& record : table.types) {
        if (record.type_id == 0) {
            fail(ErrorCode::InvalidTypeMetadata,
                 "TYPES type_id 0 is reserved as no-type/none");
        }
        const unsigned kind = static_cast<unsigned>(record.kind);
        if (kind > kTypeKindMax) {
            fail(ErrorCode::InvalidTypeKind,
                 "TYPES type " + number_text(record.type_id) +
                     " has invalid kind " + number_text(kind) + " (valid 0..20)");
        }
        if ((record.flags &
             static_cast<std::uint16_t>(~kTypeFlagsMask)) != 0) {
            fail(ErrorCode::InvalidTypeFlags,
                 "TYPES type " + number_text(record.type_id) +
                     " has reserved type flag bits set: " +
                     id_text(record.flags));
        }
        if ((record.flags & kTypeFlagUnsigned) != 0 &&
            !type_kind_allows_unsigned(record.kind)) {
            fail(ErrorCode::InvalidTypeFlags,
                 "TYPES type " + number_text(record.type_id) +
                     " sets the unsigned flag on kind " + number_text(kind) +
                     " (only char/short/int/long may be unsigned)");
        }
        if (!ids.insert(record.type_id).second) {
            fail(ErrorCode::DuplicateTypeId,
                 "TYPES has more than one type with type_id " +
                     number_text(record.type_id));
        }
        if (record.kind == TypeKind::Array) {
            if (record.array_bounds.empty()) {
                fail(ErrorCode::InvalidTypeMetadata,
                     "TYPES array type " + number_text(record.type_id) +
                         " has no dimensions");
            }
            if (record.type_param_index != 0) {
                fail(ErrorCode::InvalidTypeMetadata,
                     "TYPES array type " + number_text(record.type_id) +
                         " sets type_param_index");
            }
        } else {
            if (!record.array_bounds.empty()) {
                fail(ErrorCode::InvalidTypeMetadata,
                     "TYPES non-array type " + number_text(record.type_id) +
                         " sets array_bounds");
            }
            if (record.kind != TypeKind::TypeParam &&
                record.type_param_index != 0) {
                fail(ErrorCode::InvalidTypeMetadata,
                     "TYPES non-type-parameter " + number_text(record.type_id) +
                         " sets type_param_index");
            }
        }
        const bool is_group = record.kind == TypeKind::Group;
        const bool is_pack = record.kind == TypeKind::Pack;
        if ((is_group || is_pack) && record.base_type_id != 0) {
            fail(ErrorCode::InvalidTypeMetadata,
                 "TYPES group/pack type " + number_text(record.type_id) +
                     " sets base_type_id " + number_text(record.base_type_id) +
                     " (must be 0)");
        }
        for (const TypeItem& item : record.items) {
            const unsigned role = static_cast<unsigned>(item.role);
            if (role > kTypeItemRoleMax) {
                fail(ErrorCode::InvalidTypeItemRole,
                     "TYPES type " + number_text(record.type_id) +
                         " has invalid TypeItem role " + number_text(role) +
                         " (valid 0..12)");
            }
            const bool group_item = role ==
                                    static_cast<unsigned>(TypeItemRole::GroupItem);
            const bool pack_item = role ==
                                   static_cast<unsigned>(TypeItemRole::PackItem);
            if (is_group || is_pack) {
                const unsigned expected = static_cast<unsigned>(
                    is_group ? TypeItemRole::GroupItem : TypeItemRole::PackItem);
                if (role != expected) {
                    fail(ErrorCode::InvalidTypeMetadata,
                         "TYPES group/pack type " + number_text(record.type_id) +
                             " has item role " + number_text(role) +
                             " (every item must use " +
                             (is_group ? "GroupItem 11" : "PackItem 12") + ")");
                }
            } else if (group_item || pack_item) {
                fail(ErrorCode::InvalidTypeItemRole,
                     "TYPES type " + number_text(record.type_id) +
                         " has group/pack item role " + number_text(role) +
                         " but kind " + number_text(kind) +
                         " is not Group/Pack");
            }
            if (group_item || pack_item) {
                if (item.flags != 0 || item.name_ref != 0 ||
                    item.visibility != 0 || item.default_kind != 0 ||
                    item.default_ref != 0 || item.value_bits != 0 ||
                    item.param_kind != 0 || item.symbol_id != 0 ||
                    item.signature_ref != 0 || item.slot != 0) {
                    fail(ErrorCode::InvalidTypeMetadata,
                         "TYPES type " + number_text(record.type_id) +
                             " has a group/pack item with fields other than "
                             "type_id set (must all be zero)");
                }
            }
        }
    }
}

namespace {

// "RCIF-TYPE-v1" plus the terminating NUL required by the TypeId domain.
constexpr char kTypeIdDomain[] = "RCIF-TYPE-v1";

bool type_kind_is_named(TypeKind kind) {
    return kind == TypeKind::Struct || kind == TypeKind::Class ||
           kind == TypeKind::Enum || kind == TypeKind::Nominal;
}

std::uint16_t type_semantic_flags(std::uint16_t flags) {
    std::uint16_t semantic = 0;
    if ((flags & kTypeFlagConst) != 0) {
        semantic = static_cast<std::uint16_t>(semantic | kTypeSemanticFlagConst);
    }
    if ((flags & kTypeFlagVirtual) != 0) {
        semantic = static_cast<std::uint16_t>(semantic | kTypeSemanticFlagVirtual);
    }
    if ((flags & kTypeFlagOverride) != 0) {
        semantic = static_cast<std::uint16_t>(semantic | kTypeSemanticFlagOverride);
    }
    if ((flags & kTypeFlagFinal) != 0) {
        semantic = static_cast<std::uint16_t>(semantic | kTypeSemanticFlagFinal);
    }
    if ((flags & kTypeFlagVtable) != 0) {
        semantic = static_cast<std::uint16_t>(semantic | kTypeSemanticFlagVtable);
    }
    if ((flags & kTypeFlagUnsigned) != 0) {
        semantic = static_cast<std::uint16_t>(semantic | kTypeSemanticFlagUnsigned);
    }
    return semantic;
}

const std::string& type_string_ref(const StringTable& strings,
                                   std::uint64_t ref, std::uint64_t type_id,
                                   const char* what) {
    if (ref >= static_cast<std::uint64_t>(strings.entries.size())) {
        fail(ErrorCode::InvalidTypeMetadata,
             "TYPES type " + number_text(type_id) + ": " + what +
                 " references STRINGS index " + number_text(ref) +
                 " but STRINGS has " +
                 number_text(static_cast<std::uint64_t>(strings.entries.size())) +
                 " entries");
    }
    return strings.entries[static_cast<std::size_t>(ref)];
}

// Named aggregate names are fully qualified, e.g. "ns::Box<A::B>". The owner
// is the part before the last "::" that sits outside template angle brackets;
// the unqualified name is the rest. With no such "::" the owner is empty.
void split_named_type_name(const TypeRecord& record, const StringTable& strings,
                           std::string& owner, std::string& name) {
    const std::string& qualified =
        type_string_ref(strings, record.name_ref, record.type_id, "name_ref");
    if (qualified.empty()) {
        fail(ErrorCode::InvalidTypeMetadata,
             "TYPES named type " + number_text(record.type_id) +
                 " has an empty qualified name");
    }
    int depth = 0;
    std::size_t split = std::string::npos;
    for (std::size_t i = 0; i + 1 < qualified.size(); ++i) {
        const char c = qualified[i];
        if (c == '<') {
            ++depth;
        } else if (c == '>') {
            if (depth > 0) --depth;
        } else if (c == ':' && qualified[i + 1] == ':' && depth == 0) {
            split = i;
        }
    }
    if (split == std::string::npos) {
        owner.clear();
        name = qualified;
    } else {
        owner = qualified.substr(0, split);
        name = qualified.substr(split + 2);
    }
    if (name.empty()) {
        fail(ErrorCode::InvalidTypeMetadata,
             "TYPES named type " + number_text(record.type_id) +
                 " has an empty unqualified name in \"" + qualified + "\"");
    }
    if (split != std::string::npos && owner.empty()) {
        fail(ErrorCode::InvalidTypeMetadata,
             "TYPES named type " + number_text(record.type_id) +
                 " has an empty owner in \"" + qualified + "\"");
    }
}

class TypeIdEncoder {
public:
    TypeIdEncoder(const TypeTable& table, const StringTable& strings)
        : table_(table), strings_(strings) {}

    Bytes type_ref(std::uint64_t type_id);
    Bytes type_id(std::uint64_t type_id);

private:
    struct ActiveGuard {
        std::set<std::uint64_t>& active;
        std::uint64_t id;
        ActiveGuard(std::set<std::uint64_t>& set, std::uint64_t value)
            : active(set), id(value) {}
        ~ActiveGuard() {
            active.erase(id);
        }
        ActiveGuard(const ActiveGuard&) = delete;
        ActiveGuard& operator=(const ActiveGuard&) = delete;
    };

    struct CanonicalItem {
        const TypeItem* item = nullptr;
        std::string name;
        Bytes signature;
    };

    const TypeRecord& require_record(std::uint64_t type_id) const;
    void encode_named_payload(Bytes& out, const TypeRecord& record);
    void encode_canonical_item(Bytes& out, const CanonicalItem& entry);
    static bool canonical_item_less(const CanonicalItem& a,
                                    const CanonicalItem& b);

    const TypeTable& table_;
    const StringTable& strings_;
    std::set<std::uint64_t> active_;
};

const TypeRecord& TypeIdEncoder::require_record(std::uint64_t type_id) const {
    const TypeRecord* record = table_.find(type_id);
    if (record == nullptr) {
        fail(ErrorCode::InvalidTypeMetadata,
             "canonical TypeId/TypeRef references unknown type_id " +
                 number_text(type_id));
    }
    return *record;
}

Bytes TypeIdEncoder::type_ref(std::uint64_t type_id) {
    if (type_id == 0) return Bytes{0x00};
    const TypeRecord& record = require_record(type_id);
    if (type_kind_is_named(record.kind)) {
        std::string owner;
        std::string name;
        split_named_type_name(record, strings_, owner, name);
        Bytes out{0x01};
        append_string(out, owner);
        append_string(out, name);
        return out;
    }
    const Bytes inner = this->type_id(type_id);
    Bytes out{0x02};
    append_varuint(out, static_cast<std::uint64_t>(inner.size()));
    append_bytes(out, inner);
    return out;
}

Bytes TypeIdEncoder::type_id(std::uint64_t type_id) {
    if (type_id == 0) {
        fail(ErrorCode::InvalidTypeMetadata,
             "cannot compute a TypeId for reserved type_id 0 (no-type/none)");
    }
    const TypeRecord& record = require_record(type_id);
    if (!active_.insert(type_id).second) {
        fail(ErrorCode::InvalidTypeMetadata,
             "structural TypeId recursion cycle at type_id " +
                 number_text(type_id));
    }
    ActiveGuard guard(active_, type_id);

    Bytes out;
    append_bytes(out, reinterpret_cast<const std::uint8_t*>(kTypeIdDomain),
                 sizeof(kTypeIdDomain));
    append_u8(out, static_cast<std::uint8_t>(record.kind));
    append_u16(out, type_semantic_flags(record.flags));

    switch (record.kind) {
    case TypeKind::Void:
    case TypeKind::Bool:
    case TypeKind::Char:
    case TypeKind::Short:
    case TypeKind::Int:
    case TypeKind::Long:
    case TypeKind::Float:
    case TypeKind::Double:
        break;
    case TypeKind::Struct:
    case TypeKind::Class:
    case TypeKind::Enum:
    case TypeKind::Nominal:
        encode_named_payload(out, record);
        break;
    case TypeKind::Pointer:
    case TypeKind::Reference:
    case TypeKind::RvalueReference:
        append_bytes(out, type_ref(record.base_type_id));
        break;
    case TypeKind::Array:
        append_bytes(out, type_ref(record.base_type_id));
        append_varuint(out,
                       static_cast<std::uint64_t>(record.array_bounds.size()));
        for (std::uint64_t bound : record.array_bounds) {
            append_varuint(out, bound);
        }
        break;
    case TypeKind::Function:
    case TypeKind::Method: {
        const TypeItem* return_item = nullptr;
        std::vector<const TypeItem*> parameters;
        for (const TypeItem& item : record.items) {
            if (item.role == TypeItemRole::Return) {
                if (return_item != nullptr) {
                    fail(ErrorCode::InvalidTypeMetadata,
                         "TYPES function/method type " +
                             number_text(record.type_id) +
                             " has more than one Return item");
                }
                return_item = &item;
            } else if (item.role == TypeItemRole::Parameter) {
                parameters.push_back(&item);
            }
        }
        if (return_item == nullptr) {
            fail(ErrorCode::InvalidTypeMetadata,
                 "TYPES function/method type " + number_text(record.type_id) +
                     " has no Return item");
        }
        append_bytes(out, type_ref(return_item->type_id));
        append_varuint(out, static_cast<std::uint64_t>(parameters.size()));
        for (const TypeItem* parameter : parameters) {
            append_bytes(out, type_ref(parameter->type_id));
        }
        break;
    }
    case TypeKind::TypeParam:
        append_varuint(out, record.type_param_index);
        append_string(out, type_string_ref(strings_, record.name_ref,
                                           record.type_id,
                                           "type_param name_ref"));
        break;
    case TypeKind::Group:
    case TypeKind::Pack: {
        const TypeItemRole expected = record.kind == TypeKind::Group
                                          ? TypeItemRole::GroupItem
                                          : TypeItemRole::PackItem;
        append_varuint(out,
                       static_cast<std::uint64_t>(record.items.size()));
        for (const TypeItem& item : record.items) {
            if (item.role != expected) {
                fail(ErrorCode::InvalidTypeMetadata,
                     "TYPES group/pack type " + number_text(record.type_id) +
                         " has an item with a non-matching role");
            }
            append_bytes(out, type_ref(item.type_id));
        }
        break;
    }
    }
    return out;
}

bool TypeIdEncoder::canonical_item_less(const CanonicalItem& a,
                                        const CanonicalItem& b) {
    const unsigned role_a = static_cast<unsigned>(a.item->role);
    const unsigned role_b = static_cast<unsigned>(b.item->role);
    if (role_a != role_b) return role_a < role_b;
    switch (a.item->role) {
    case TypeItemRole::Method:
        if (a.item->slot != b.item->slot) {
            // 0xFFFF is the largest u16 value, so numeric ascending order also
            // places the no-slot marker last.
            return a.item->slot < b.item->slot;
        }
        return a.name < b.name;
    case TypeItemRole::Constructor:
    case TypeItemRole::Destructor:
    case TypeItemRole::Operator:
        return a.signature < b.signature;
    case TypeItemRole::NestedType:
        return a.name < b.name;
    default:
        // Fields, parameters, returns, enum values, type params, captures and
        // group/pack items keep their stable stored order.
        return false;
    }
}

void TypeIdEncoder::encode_canonical_item(Bytes& out,
                                          const CanonicalItem& entry) {
    const TypeItem& item = *entry.item;
    append_u8(out, static_cast<std::uint8_t>(item.role));
    append_u16(out, item.flags);
    switch (item.role) {
    case TypeItemRole::Field:
        append_string(out, entry.name);
        append_bytes(out, type_ref(item.type_id));
        append_u8(out, item.visibility);
        break;
    case TypeItemRole::Parameter:
        // Defaults (default_kind/default_ref) are not part of the identity.
        append_string(out, entry.name);
        append_bytes(out, type_ref(item.type_id));
        break;
    case TypeItemRole::Return:
        append_bytes(out, type_ref(item.type_id));
        break;
    case TypeItemRole::EnumValue:
        append_string(out, entry.name);
        append_u64(out, item.value_bits);
        break;
    case TypeItemRole::TypeParam:
        append_string(out, entry.name);
        append_u8(out, item.param_kind);
        break;
    case TypeItemRole::Capture:
        append_string(out, entry.name);
        append_bytes(out, type_ref(item.type_id));
        break;
    case TypeItemRole::Method:
        append_string(out, entry.name);
        append_bytes(out, entry.signature);
        append_u8(out, item.visibility);
        append_u16(out, item.slot);
        break;
    case TypeItemRole::Constructor:
    case TypeItemRole::Destructor:
    case TypeItemRole::Operator:
        append_bytes(out, entry.signature);
        append_u8(out, item.visibility);
        break;
    case TypeItemRole::NestedType:
        append_string(out, entry.name);
        append_bytes(out, type_ref(item.type_id));
        append_u8(out, item.visibility);
        break;
    case TypeItemRole::GroupItem:
    case TypeItemRole::PackItem:
        append_bytes(out, type_ref(item.type_id));
        break;
    }
}

void TypeIdEncoder::encode_named_payload(Bytes& out, const TypeRecord& record) {
    std::string owner;
    std::string name;
    split_named_type_name(record, strings_, owner, name);
    append_string(out, owner);
    append_string(out, name);
    append_bytes(out, type_ref(record.base_type_id));

    std::vector<CanonicalItem> entries;
    entries.reserve(record.items.size());
    for (const TypeItem& item : record.items) {
        CanonicalItem entry;
        entry.item = &item;
        switch (item.role) {
        case TypeItemRole::Field:
        case TypeItemRole::Parameter:
        case TypeItemRole::EnumValue:
        case TypeItemRole::TypeParam:
        case TypeItemRole::Capture:
        case TypeItemRole::Method:
        case TypeItemRole::NestedType:
            entry.name = type_string_ref(strings_, item.name_ref,
                                         record.type_id, "TypeItem name_ref");
            break;
        default:
            break;
        }
        switch (item.role) {
        case TypeItemRole::Method:
        case TypeItemRole::Constructor:
        case TypeItemRole::Destructor:
        case TypeItemRole::Operator:
            entry.signature = type_ref(item.signature_ref);
            break;
        default:
            break;
        }
        entries.push_back(std::move(entry));
    }
    std::stable_sort(entries.begin(), entries.end(), canonical_item_less);
    append_varuint(out, static_cast<std::uint64_t>(entries.size()));
    for (const CanonicalItem& entry : entries) {
        encode_canonical_item(out, entry);
    }
}

} // namespace

Bytes encode_type_id(const TypeTable& table, const StringTable& strings,
                     std::uint64_t type_id) {
    validate_types(table);
    TypeIdEncoder encoder(table, strings);
    return encoder.type_id(type_id);
}

Bytes encode_type_ref(const TypeTable& table, const StringTable& strings,
                      std::uint64_t type_id) {
    // The none TypeRef is defined for the reserved id 0 and needs no table.
    if (type_id == 0) return Bytes{0x00};
    validate_types(table);
    TypeIdEncoder encoder(table, strings);
    return encoder.type_ref(type_id);
}

Bytes encode_types(const TypeTable& table) {
    validate_types(table);
    Bytes out;
    append_u32(out, static_cast<std::uint32_t>(table.types.size()));
    for (const TypeRecord& record : table.types) {
        append_varuint(out, record.type_id);
        append_u8(out, static_cast<std::uint8_t>(record.kind));
        append_u16(out, record.flags);
        append_varuint(out, record.name_ref);
        append_varuint(out, record.base_type_id);
        if (record.kind == TypeKind::Array) {
            append_varuint(out, static_cast<std::uint64_t>(record.array_bounds.size()));
            for (std::uint64_t bound : record.array_bounds) {
                append_varuint(out, bound);
            }
        } else if (record.kind == TypeKind::TypeParam) {
            append_varuint(out, record.type_param_index);
        }
        append_varuint(out, static_cast<std::uint64_t>(record.items.size()));
        for (const TypeItem& item : record.items) {
            append_u8(out, static_cast<std::uint8_t>(item.role));
            append_u16(out, item.flags);
            switch (item.role) {
            case TypeItemRole::Field:
                append_varuint(out, item.name_ref);
                append_varuint(out, item.type_id);
                append_u8(out, item.visibility);
                break;
            case TypeItemRole::Parameter:
                append_varuint(out, item.name_ref);
                append_varuint(out, item.type_id);
                append_u8(out, item.default_kind);
                append_varuint(out, item.default_ref);
                break;
            case TypeItemRole::Return:
                append_varuint(out, item.type_id);
                break;
            case TypeItemRole::EnumValue:
                append_varuint(out, item.name_ref);
                append_u64(out, item.value_bits);
                break;
            case TypeItemRole::TypeParam:
                append_varuint(out, item.name_ref);
                append_u8(out, item.param_kind);
                break;
            case TypeItemRole::Capture:
                append_varuint(out, item.name_ref);
                append_varuint(out, item.type_id);
                break;
            case TypeItemRole::Method:
                append_varuint(out, item.name_ref);
                append_varuint(out, item.symbol_id);
                append_varuint(out, item.signature_ref);
                append_u8(out, item.visibility);
                append_u16(out, item.slot);
                break;
            case TypeItemRole::Constructor:
            case TypeItemRole::Destructor:
            case TypeItemRole::Operator:
                append_varuint(out, item.symbol_id);
                append_varuint(out, item.signature_ref);
                append_u8(out, item.visibility);
                break;
            case TypeItemRole::NestedType:
                append_varuint(out, item.name_ref);
                append_varuint(out, item.type_id);
                append_u8(out, item.visibility);
                break;
            case TypeItemRole::GroupItem:
            case TypeItemRole::PackItem:
                append_varuint(out, item.type_id);
                break;
            }
        }
    }
    return out;
}

TypeTable decode_types(const std::uint8_t* data, std::size_t size) {
    Reader reader(data, size);
    const std::uint32_t type_count = reader.u32();
    require_reader(reader, "TYPES", "type_count");

    TypeTable table;
    check_count_fits(type_count, reader.remaining(), kMinTypeRecordBytes,
                     "TYPES type_count");
    table.types.reserve(type_count);
    for (std::uint32_t type_index = 0; type_index < type_count; ++type_index) {
        TypeRecord record;
        record.type_id = reader.varuint();
        require_reader(reader, "TYPES", "type_id");
        const std::uint8_t kind = reader.u8();
        require_reader(reader, "TYPES", "kind");
        if (kind > kTypeKindMax) {
            fail(ErrorCode::InvalidTypeKind,
                 "invalid TYPES kind " + number_text(kind) + " for type " +
                     number_text(record.type_id) + " (valid 0..20)");
        }
        record.kind = static_cast<TypeKind>(kind);
        record.flags = reader.u16();
        require_reader(reader, "TYPES", "type flags");
        record.name_ref = reader.varuint();
        require_reader(reader, "TYPES", "name_ref");
        record.base_type_id = reader.varuint();
        require_reader(reader, "TYPES", "base_type_id");
        if (record.kind == TypeKind::Array) {
            const std::uint64_t rank = reader.varuint();
            require_reader(reader, "TYPES", "array rank");
            check_count_fits(rank, reader.remaining(), 1, "TYPES array rank");
            record.array_bounds.reserve(static_cast<std::size_t>(rank));
            for (std::uint64_t dimension = 0; dimension < rank; ++dimension) {
                record.array_bounds.push_back(reader.varuint());
                require_reader(reader, "TYPES", "array bound");
            }
        } else if (record.kind == TypeKind::TypeParam) {
            record.type_param_index = reader.varuint();
            require_reader(reader, "TYPES", "type_param_index");
        }
        const std::uint64_t item_count = reader.varuint();
        require_reader(reader, "TYPES", "item_count");
        check_count_fits(item_count, reader.remaining(), kMinTypeItemBytes,
                         "TYPES item_count");
        record.items.reserve(static_cast<std::size_t>(item_count));
        for (std::uint64_t item_index = 0; item_index < item_count; ++item_index) {
            TypeItem item;
            const std::uint8_t role = reader.u8();
            require_reader(reader, "TYPES", "TypeItem role");
            if (role > kTypeItemRoleMax) {
                fail(ErrorCode::InvalidTypeItemRole,
                     "invalid TYPES TypeItem role " + number_text(role) +
                         " for type " + number_text(record.type_id) +
                         " (valid 0..12)");
            }
            item.role = static_cast<TypeItemRole>(role);
            item.flags = reader.u16();
            require_reader(reader, "TYPES", "TypeItem flags");
            switch (item.role) {
            case TypeItemRole::Field:
                item.name_ref = reader.varuint();
                require_reader(reader, "TYPES", "field name_ref");
                item.type_id = reader.varuint();
                require_reader(reader, "TYPES", "field type_id");
                item.visibility = reader.u8();
                require_reader(reader, "TYPES", "field visibility");
                break;
            case TypeItemRole::Parameter:
                item.name_ref = reader.varuint();
                require_reader(reader, "TYPES", "parameter name_ref");
                item.type_id = reader.varuint();
                require_reader(reader, "TYPES", "parameter type_id");
                item.default_kind = reader.u8();
                require_reader(reader, "TYPES", "parameter default_kind");
                item.default_ref = reader.varuint();
                require_reader(reader, "TYPES", "parameter default_ref");
                break;
            case TypeItemRole::Return:
                item.type_id = reader.varuint();
                require_reader(reader, "TYPES", "return type_id");
                break;
            case TypeItemRole::EnumValue:
                item.name_ref = reader.varuint();
                require_reader(reader, "TYPES", "enum_value name_ref");
                item.value_bits = reader.u64();
                require_reader(reader, "TYPES", "enum_value value_bits");
                break;
            case TypeItemRole::TypeParam:
                item.name_ref = reader.varuint();
                require_reader(reader, "TYPES", "type_param name_ref");
                item.param_kind = reader.u8();
                require_reader(reader, "TYPES", "type_param param_kind");
                break;
            case TypeItemRole::Capture:
                item.name_ref = reader.varuint();
                require_reader(reader, "TYPES", "capture name_ref");
                item.type_id = reader.varuint();
                require_reader(reader, "TYPES", "capture type_id");
                break;
            case TypeItemRole::Method:
                item.name_ref = reader.varuint();
                require_reader(reader, "TYPES", "method name_ref");
                item.symbol_id = reader.varuint();
                require_reader(reader, "TYPES", "method symbol_id");
                item.signature_ref = reader.varuint();
                require_reader(reader, "TYPES", "method signature_ref");
                item.visibility = reader.u8();
                require_reader(reader, "TYPES", "method visibility");
                item.slot = reader.u16();
                require_reader(reader, "TYPES", "method slot");
                break;
            case TypeItemRole::Constructor:
            case TypeItemRole::Destructor:
            case TypeItemRole::Operator:
                item.symbol_id = reader.varuint();
                require_reader(reader, "TYPES", "method-like symbol_id");
                item.signature_ref = reader.varuint();
                require_reader(reader, "TYPES", "method-like signature_ref");
                item.visibility = reader.u8();
                require_reader(reader, "TYPES", "method-like visibility");
                break;
            case TypeItemRole::NestedType:
                item.name_ref = reader.varuint();
                require_reader(reader, "TYPES", "nested_type name_ref");
                item.type_id = reader.varuint();
                require_reader(reader, "TYPES", "nested_type type_id");
                item.visibility = reader.u8();
                require_reader(reader, "TYPES", "nested_type visibility");
                break;
            case TypeItemRole::GroupItem:
            case TypeItemRole::PackItem:
                item.type_id = reader.varuint();
                require_reader(reader, "TYPES", "group/pack item type_id");
                break;
            }
            record.items.push_back(item);
        }
        table.types.push_back(std::move(record));
    }
    if (reader.remaining() != 0) {
        fail(ErrorCode::TrailingBytes,
             "TYPES has " + number_text(reader.remaining()) +
                 " trailing bytes after type_count types");
    }
    validate_types(table);
    return table;
}

// ---------------------------------------------------------------------------
// SYMBOLS (D17 section 12)
// ---------------------------------------------------------------------------

std::size_t SymbolTable::add(Symbol value) {
    const std::uint64_t max_count = std::numeric_limits<std::uint32_t>::max();
    if (static_cast<std::uint64_t>(symbols.size()) >= max_count) {
        fail(ErrorCode::CountOverflow, "SYMBOLS symbol_count exceeds u32");
    }
    symbols.push_back(std::move(value));
    return symbols.size() - 1;
}

const Symbol* SymbolTable::find(std::uint64_t symbol_id) const noexcept {
    for (const Symbol& symbol : symbols) {
        if (symbol.symbol_id == symbol_id) return &symbol;
    }
    return nullptr;
}

void validate_symbols(const SymbolTable& table) {
    if (static_cast<std::uint64_t>(table.symbols.size()) >
        std::numeric_limits<std::uint32_t>::max()) {
        fail(ErrorCode::CountOverflow, "SYMBOLS symbol_count exceeds u32");
    }
    std::set<std::uint64_t> ids;
    for (const Symbol& symbol : table.symbols) {
        const unsigned kind = static_cast<unsigned>(symbol.kind);
        if (kind > kSymbolKindMax) {
            fail(ErrorCode::InvalidSymbolKind,
                 "SYMBOLS symbol " + number_text(symbol.symbol_id) +
                     " has invalid kind " + number_text(kind) +
                     " (valid 0..5)");
        }
        if ((symbol.flags &
             static_cast<std::uint16_t>(~kSymbolFlagsMask)) != 0) {
            fail(ErrorCode::InvalidSymbolFlags,
                 "SYMBOLS symbol " + number_text(symbol.symbol_id) +
                     " has reserved flag bits set: " +
                     id_text(symbol.flags));
        }
        if (!ids.insert(symbol.symbol_id).second) {
            fail(ErrorCode::DuplicateSymbolId,
                 "SYMBOLS has more than one symbol with symbol_id " +
                     number_text(symbol.symbol_id));
        }
    }
}

Bytes encode_symbols(const SymbolTable& table) {
    validate_symbols(table);
    Bytes out;
    append_u32(out, static_cast<std::uint32_t>(table.symbols.size()));
    for (const Symbol& symbol : table.symbols) {
        append_varuint(out, symbol.symbol_id);
        append_varuint(out, symbol.name_ref);
        append_u8(out, static_cast<std::uint8_t>(symbol.kind));
        append_u16(out, symbol.flags);
        append_varuint(out, symbol.signature_ref);
        append_varuint(out, symbol.definition_ref);
    }
    return out;
}

SymbolTable decode_symbols(const std::uint8_t* data, std::size_t size) {
    Reader reader(data, size);
    const std::uint32_t count = reader.u32();
    require_reader(reader, "SYMBOLS", "symbol_count");

    SymbolTable table;
    check_count_fits(count, reader.remaining(), kMinSymbolBytes,
                     "SYMBOLS symbol_count");
    table.symbols.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        Symbol symbol;
        symbol.symbol_id = reader.varuint();
        require_reader(reader, "SYMBOLS", "symbol_id");
        symbol.name_ref = reader.varuint();
        require_reader(reader, "SYMBOLS", "name_ref");
        const std::uint8_t kind = reader.u8();
        require_reader(reader, "SYMBOLS", "kind");
        if (kind > kSymbolKindMax) {
            fail(ErrorCode::InvalidSymbolKind,
                 "invalid SYMBOLS kind " + number_text(kind) + " for symbol " +
                     number_text(symbol.symbol_id) + " (valid 0..5)");
        }
        symbol.kind = static_cast<SymbolKind>(kind);
        symbol.flags = reader.u16();
        require_reader(reader, "SYMBOLS", "flags");
        symbol.signature_ref = reader.varuint();
        require_reader(reader, "SYMBOLS", "signature_ref");
        symbol.definition_ref = reader.varuint();
        require_reader(reader, "SYMBOLS", "definition_ref");
        table.symbols.push_back(symbol);
    }
    if (reader.remaining() != 0) {
        fail(ErrorCode::TrailingBytes,
             "SYMBOLS has " + number_text(reader.remaining()) +
                 " trailing bytes after symbol_count symbols");
    }
    validate_symbols(table);
    return table;
}

// ---------------------------------------------------------------------------
// IMPORTS (D17 section 14)
// ---------------------------------------------------------------------------

std::size_t ImportTable::add(Import value) {
    const std::uint64_t max_count = std::numeric_limits<std::uint32_t>::max();
    if (static_cast<std::uint64_t>(imports.size()) >= max_count) {
        fail(ErrorCode::CountOverflow, "IMPORTS import_count exceeds u32");
    }
    imports.push_back(std::move(value));
    return imports.size() - 1;
}

const Import* ImportTable::find(std::uint64_t import_id) const noexcept {
    for (const Import& import : imports) {
        if (import.import_id == import_id) return &import;
    }
    return nullptr;
}

void validate_imports(const ImportTable& table) {
    if (static_cast<std::uint64_t>(table.imports.size()) >
        std::numeric_limits<std::uint32_t>::max()) {
        fail(ErrorCode::CountOverflow, "IMPORTS import_count exceeds u32");
    }
    std::set<std::uint64_t> ids;
    for (const Import& import : table.imports) {
        if (!ids.insert(import.import_id).second) {
            fail(ErrorCode::DuplicateImportId,
                 "IMPORTS has more than one import with import_id " +
                     number_text(import.import_id));
        }
        // D17 defines no Import.kind or Import.flags semantics or ranges;
        // both fields are deliberately preserved without validation.
    }
}

Bytes encode_imports(const ImportTable& table) {
    validate_imports(table);
    Bytes out;
    append_u32(out, static_cast<std::uint32_t>(table.imports.size()));
    for (const Import& import : table.imports) {
        append_varuint(out, import.import_id);
        append_varuint(out, import.name_ref);
        append_varuint(out, import.provider_ref);
        append_u8(out, import.kind);
        append_varuint(out, import.signature_ref);
        append_u16(out, import.flags);
    }
    return out;
}

ImportTable decode_imports(const std::uint8_t* data, std::size_t size) {
    Reader reader(data, size);
    const std::uint32_t count = reader.u32();
    require_reader(reader, "IMPORTS", "import_count");

    ImportTable table;
    check_count_fits(count, reader.remaining(), kMinImportBytes,
                     "IMPORTS import_count");
    table.imports.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        Import import;
        import.import_id = reader.varuint();
        require_reader(reader, "IMPORTS", "import_id");
        import.name_ref = reader.varuint();
        require_reader(reader, "IMPORTS", "name_ref");
        import.provider_ref = reader.varuint();
        require_reader(reader, "IMPORTS", "provider_ref");
        import.kind = reader.u8();
        require_reader(reader, "IMPORTS", "kind");
        import.signature_ref = reader.varuint();
        require_reader(reader, "IMPORTS", "signature_ref");
        import.flags = reader.u16();
        require_reader(reader, "IMPORTS", "flags");
        table.imports.push_back(import);
    }
    if (reader.remaining() != 0) {
        fail(ErrorCode::TrailingBytes,
             "IMPORTS has " + number_text(reader.remaining()) +
                 " trailing bytes after import_count imports");
    }
    validate_imports(table);
    return table;
}

// ---------------------------------------------------------------------------
// DEPENDS (D17 section 15)
// ---------------------------------------------------------------------------

std::size_t DependTable::add(Depend value) {
    const std::uint64_t max_count = std::numeric_limits<std::uint32_t>::max();
    if (static_cast<std::uint64_t>(depends.size()) >= max_count) {
        fail(ErrorCode::CountOverflow, "DEPENDS depend_count exceeds u32");
    }
    depends.push_back(value);
    return depends.size() - 1;
}

const Depend* DependTable::find(std::uint64_t name_ref) const noexcept {
    for (const Depend& depend : depends) {
        if (depend.name_ref == name_ref) return &depend;
    }
    return nullptr;
}

void validate_depends(const DependTable& table) {
    if (static_cast<std::uint64_t>(table.depends.size()) >
        std::numeric_limits<std::uint32_t>::max()) {
        fail(ErrorCode::CountOverflow, "DEPENDS depend_count exceeds u32");
    }
    // D17 defines no Depend flag bits and no uniqueness rule; every field is
    // preserved verbatim.
}

Bytes encode_depends(const DependTable& table) {
    validate_depends(table);
    Bytes out;
    append_u32(out, static_cast<std::uint32_t>(table.depends.size()));
    for (const Depend& depend : table.depends) {
        append_varuint(out, depend.name_ref);
        append_u16(out, depend.flags);
    }
    return out;
}

DependTable decode_depends(const std::uint8_t* data, std::size_t size) {
    Reader reader(data, size);
    const std::uint32_t count = reader.u32();
    require_reader(reader, "DEPENDS", "depend_count");

    DependTable table;
    check_count_fits(count, reader.remaining(), kMinDependBytes,
                     "DEPENDS depend_count");
    table.depends.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        Depend depend;
        depend.name_ref = reader.varuint();
        require_reader(reader, "DEPENDS", "name_ref");
        depend.flags = reader.u16();
        require_reader(reader, "DEPENDS", "flags");
        table.depends.push_back(depend);
    }
    if (reader.remaining() != 0) {
        fail(ErrorCode::TrailingBytes,
             "DEPENDS has " + number_text(reader.remaining()) +
                 " trailing bytes after depend_count depends");
    }
    validate_depends(table);
    return table;
}

// ---------------------------------------------------------------------------
// GLOBALS (D17 section 16)
// ---------------------------------------------------------------------------

std::size_t GlobalTable::add(Global value) {
    const std::uint64_t max_count = std::numeric_limits<std::uint32_t>::max();
    if (static_cast<std::uint64_t>(globals.size()) >= max_count) {
        fail(ErrorCode::CountOverflow, "GLOBALS global_count exceeds u32");
    }
    globals.push_back(std::move(value));
    return globals.size() - 1;
}

const Global* GlobalTable::find(std::uint64_t global_id) const noexcept {
    for (const Global& global : globals) {
        if (global.global_id == global_id) return &global;
    }
    return nullptr;
}

void validate_globals(const GlobalTable& table) {
    if (static_cast<std::uint64_t>(table.globals.size()) >
        std::numeric_limits<std::uint32_t>::max()) {
        fail(ErrorCode::CountOverflow, "GLOBALS global_count exceeds u32");
    }
    std::set<std::uint64_t> ids;
    for (const Global& global : table.globals) {
        const unsigned init_kind = static_cast<unsigned>(global.init_kind);
        if (init_kind > kGlobalInitKindMax) {
            fail(ErrorCode::InvalidGlobalInitKind,
                 "GLOBALS global " + number_text(global.global_id) +
                     " has invalid init_kind " + number_text(init_kind) +
                     " (valid 0..2)");
        }
        if ((global.flags &
             static_cast<std::uint16_t>(~kGlobalFlagsMask)) != 0) {
            fail(ErrorCode::InvalidGlobalFlags,
                 "GLOBALS global " + number_text(global.global_id) +
                     " has reserved flag bits set: " +
                     id_text(global.flags));
        }
        if (!ids.insert(global.global_id).second) {
            fail(ErrorCode::DuplicateGlobalId,
                 "GLOBALS has more than one global with global_id " +
                     number_text(global.global_id));
        }
    }
}

Bytes encode_globals(const GlobalTable& table) {
    validate_globals(table);
    Bytes out;
    append_u32(out, static_cast<std::uint32_t>(table.globals.size()));
    for (const Global& global : table.globals) {
        append_varuint(out, global.global_id);
        append_varuint(out, global.symbol_id);
        append_varuint(out, global.type_id);
        append_u8(out, static_cast<std::uint8_t>(global.init_kind));
        append_varuint(out, global.init_ref);
        append_u16(out, global.flags);
    }
    return out;
}

GlobalTable decode_globals(const std::uint8_t* data, std::size_t size) {
    Reader reader(data, size);
    const std::uint32_t count = reader.u32();
    require_reader(reader, "GLOBALS", "global_count");

    GlobalTable table;
    check_count_fits(count, reader.remaining(), kMinGlobalBytes,
                     "GLOBALS global_count");
    table.globals.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        Global global;
        global.global_id = reader.varuint();
        require_reader(reader, "GLOBALS", "global_id");
        global.symbol_id = reader.varuint();
        require_reader(reader, "GLOBALS", "symbol_id");
        global.type_id = reader.varuint();
        require_reader(reader, "GLOBALS", "type_id");
        const std::uint8_t init_kind = reader.u8();
        require_reader(reader, "GLOBALS", "init_kind");
        if (init_kind > kGlobalInitKindMax) {
            fail(ErrorCode::InvalidGlobalInitKind,
                 "invalid GLOBALS init_kind " + number_text(init_kind) +
                     " for global " + number_text(global.global_id) +
                     " (valid 0..2)");
        }
        global.init_kind = static_cast<GlobalInitKind>(init_kind);
        global.init_ref = reader.varuint();
        require_reader(reader, "GLOBALS", "init_ref");
        global.flags = reader.u16();
        require_reader(reader, "GLOBALS", "flags");
        table.globals.push_back(global);
    }
    if (reader.remaining() != 0) {
        fail(ErrorCode::TrailingBytes,
             "GLOBALS has " + number_text(reader.remaining()) +
                 " trailing bytes after global_count globals");
    }
    validate_globals(table);
    return table;
}

// ---------------------------------------------------------------------------
// IR
// ---------------------------------------------------------------------------

Operand Operand::value_id(std::uint64_t id) {
    return Operand{OperandKind::ValueId, id};
}

Operand Operand::const_id(std::uint64_t id) {
    return Operand{OperandKind::ConstId, id};
}

Operand Operand::symbol_id(std::uint64_t id) {
    return Operand{OperandKind::SymbolId, id};
}

Operand Operand::block_id(std::uint64_t id) {
    return Operand{OperandKind::BlockId, id};
}

Operand Operand::field_id(std::uint64_t id) {
    return Operand{OperandKind::FieldId, id};
}

Operand Operand::immediate(std::uint64_t value) {
    return Operand{OperandKind::Immediate, value};
}

Operand Operand::import_id(std::uint64_t id) {
    return Operand{OperandKind::ImportId, id};
}

bool is_terminator_opcode(std::uint16_t opcode) noexcept {
    // Approved correction: D17 states "the last instruction must be a
    // terminator" but never enumerates the opcode set.
    switch (opcode) {
    case static_cast<std::uint16_t>(Opcode::Ret):
    case static_cast<std::uint16_t>(Opcode::Br):
    case static_cast<std::uint16_t>(Opcode::CondBr):
    case static_cast<std::uint16_t>(Opcode::Switch):
    case static_cast<std::uint16_t>(Opcode::Unreachable):
    case static_cast<std::uint16_t>(Opcode::Throw):
        return true;
    default:
        return false;
    }
}

void validate_ir(const IrModule& module) {
    if (static_cast<std::uint64_t>(module.functions.size()) >
        std::numeric_limits<std::uint32_t>::max()) {
        fail(ErrorCode::CountOverflow, "IR function_count exceeds u32");
    }
    std::set<std::tuple<std::uint64_t, std::uint16_t, std::uint16_t>> variants;
    for (const Function& function : module.functions) {
        if (function.target_id > kTargetIdMax) {
            fail(ErrorCode::BadTargetId,
                 "IR function " + number_text(function.func_id) + " has target_id " +
                     number_text(function.target_id) + " outside 0..4");
        }
        for (const Block& block : function.blocks) {
            if (block.instructions.empty()) {
                fail(ErrorCode::EmptyBlock,
                     "IR function " + number_text(function.func_id) +
                         " block " + number_text(block.block_id) +
                         " has no instructions (the last instruction must be a "
                         "terminator)");
            }
            const Instruction& terminator = block.instructions.back();
            if (!is_terminator_opcode(terminator.opcode)) {
                fail(ErrorCode::InvalidBlockTerminator,
                     "IR function " + number_text(function.func_id) +
                         " block " + number_text(block.block_id) +
                         " ends with opcode " + id_text(terminator.opcode) +
                         ", which is not a terminator (RET 0x28, BR 0x29, "
                         "COND_BR 0x2A, SWITCH 0x2B, UNREACHABLE 0x2C, "
                         "THROW 0x36)");
            }
            for (const Instruction& instruction : block.instructions) {
                for (const Operand& operand : instruction.operands) {
                    const unsigned kind = static_cast<unsigned>(operand.kind);
                    if (kind > kOperandKindMax) {
                        fail(ErrorCode::InvalidOperandKind,
                             "IR operand kind " + number_text(kind) +
                                 " is not in 0..6");
                    }
                }
            }
        }
        std::set<std::uint64_t> block_ids;
        for (const Block& block : function.blocks) {
            block_ids.insert(block.block_id);
        }
        for (const ExceptionRecord& exception : function.exceptions) {
            const std::uint64_t references[3] = {exception.try_block,
                                                 exception.catch_block,
                                                 exception.cleanup_block};
            for (std::uint64_t reference : references) {
                if (reference != 0 && block_ids.find(reference) == block_ids.end()) {
                    fail(ErrorCode::InvalidExceptionReference,
                         "IR function " + number_text(function.func_id) +
                             " exception references block " + number_text(reference) +
                             " which is not in the function");
                }
            }
        }
        // D17 variants are keyed by (symbol_id, target_id). The module
        // teardown extension adds a second symbol-less function (the hidden
        // init function is already symbol-less), so symbol-less functions also
        // carry their D17 function flags in the key. Functions with a real
        // symbol keep the original two-field key; files without teardown
        // functions therefore validate exactly as before.
        const std::uint16_t variant_flags =
            function.symbol_id == 0 ? function.flags : 0;
        if (!variants
                 .insert(std::make_tuple(function.symbol_id, function.target_id,
                                         variant_flags))
                 .second) {
            fail(ErrorCode::DuplicateFunctionVariant,
                 "IR has more than one function for symbol " +
                     number_text(function.symbol_id) + " and target " +
                     number_text(function.target_id));
        }
    }
}

Bytes encode_ir(const IrModule& module) {
    validate_ir(module);
    Bytes out;
    append_u32(out, static_cast<std::uint32_t>(module.functions.size()));
    for (const Function& function : module.functions) {
        append_varuint(out, function.func_id);
        append_varuint(out, function.symbol_id);
        append_u16(out, function.target_id);
        append_u32(out, function.unit_id);
        append_u16(out, function.flags);
        append_varuint(out, function.local_count);
        append_varuint(out, static_cast<std::uint64_t>(function.blocks.size()));
        append_varuint(out, static_cast<std::uint64_t>(function.exceptions.size()));
        if (function.template_body()) {
            append_varuint(out, function.template_id);
            append_varuint(out, function.member_index);
        }
        for (const Block& block : function.blocks) {
            append_varuint(out, block.block_id);
            append_varuint(out, static_cast<std::uint64_t>(block.instructions.size()));
            for (const Instruction& instruction : block.instructions) {
                append_u16(out, instruction.opcode);
                append_u8(out, instruction.flags);
                append_varuint(out, instruction.type_ref);
                append_varuint(out,
                               static_cast<std::uint64_t>(instruction.operands.size()));
                for (const Operand& operand : instruction.operands) {
                    append_u8(out, static_cast<std::uint8_t>(operand.kind));
                    append_varuint(out, operand.value);
                }
            }
        }
        for (const ExceptionRecord& exception : function.exceptions) {
            append_varuint(out, exception.try_block);
            append_varuint(out, exception.catch_block);
            append_varuint(out, exception.cleanup_block);
            append_varuint(out, exception.catch_type);
            append_u16(out, exception.flags);
        }
    }
    return out;
}

IrModule decode_ir(const std::uint8_t* data, std::size_t size) {
    Reader reader(data, size);
    IrModule module;
    const std::uint32_t function_count = reader.u32();
    require_reader(reader, "IR", "function_count");
    check_count_fits(function_count, reader.remaining(), kMinFunctionBytes,
                     "IR function_count");
    module.functions.reserve(function_count);

    for (std::uint32_t function_index = 0; function_index < function_count;
         ++function_index) {
        Function function;
        function.func_id = reader.varuint();
        require_reader(reader, "IR", "func_id");
        function.symbol_id = reader.varuint();
        require_reader(reader, "IR", "symbol_id");
        function.target_id = reader.u16();
        require_reader(reader, "IR", "target_id");
        function.unit_id = reader.u32();
        require_reader(reader, "IR", "unit_id");
        function.flags = reader.u16();
        require_reader(reader, "IR", "function flags");
        function.local_count = reader.varuint();
        require_reader(reader, "IR", "local_count");
        const std::uint64_t block_count = reader.varuint();
        require_reader(reader, "IR", "block_count");
        const std::uint64_t exception_count = reader.varuint();
        require_reader(reader, "IR", "exception_count");
        if (function.template_body()) {
            function.template_id = reader.varuint();
            require_reader(reader, "IR", "template_id");
            function.member_index = reader.varuint();
            require_reader(reader, "IR", "member_index");
        }

        check_count_fits(block_count, reader.remaining(), kMinBlockBytes,
                         "IR block_count");
        function.blocks.reserve(static_cast<std::size_t>(block_count));
        for (std::uint64_t block_index = 0; block_index < block_count;
             ++block_index) {
            Block block;
            block.block_id = reader.varuint();
            require_reader(reader, "IR", "block_id");
            const std::uint64_t instruction_count = reader.varuint();
            require_reader(reader, "IR", "inst_count");
            check_count_fits(instruction_count, reader.remaining(),
                             kMinInstructionBytes, "IR inst_count");
            block.instructions.reserve(static_cast<std::size_t>(instruction_count));
            for (std::uint64_t instruction_index = 0;
                 instruction_index < instruction_count; ++instruction_index) {
                Instruction instruction;
                instruction.opcode = reader.u16();
                require_reader(reader, "IR", "instruction opcode");
                instruction.flags = reader.u8();
                require_reader(reader, "IR", "instruction flags");
                instruction.type_ref = reader.varuint();
                require_reader(reader, "IR", "instruction type_ref");
                const std::uint64_t operand_count = reader.varuint();
                require_reader(reader, "IR", "operand_count");
                check_count_fits(operand_count, reader.remaining(), kMinOperandBytes,
                                 "IR operand_count");
                instruction.operands.reserve(static_cast<std::size_t>(operand_count));
                for (std::uint64_t operand_index = 0;
                     operand_index < operand_count; ++operand_index) {
                    const std::uint8_t kind = reader.u8();
                    require_reader(reader, "IR", "operand kind");
                    const std::uint64_t value = reader.varuint();
                    require_reader(reader, "IR", "operand value");
                    if (kind > kOperandKindMax) {
                        fail(ErrorCode::InvalidOperandKind,
                             "IR operand kind " + number_text(kind) +
                                 " is not in 0..6");
                    }
                    instruction.operands.push_back(
                        Operand{static_cast<OperandKind>(kind), value});
                }
                block.instructions.push_back(std::move(instruction));
            }
            function.blocks.push_back(std::move(block));
        }

        check_count_fits(exception_count, reader.remaining(), kMinExceptionBytes,
                         "IR exception_count");
        function.exceptions.reserve(static_cast<std::size_t>(exception_count));
        for (std::uint64_t exception_index = 0; exception_index < exception_count;
             ++exception_index) {
            ExceptionRecord exception;
            exception.try_block = reader.varuint();
            require_reader(reader, "IR", "exception try_block");
            exception.catch_block = reader.varuint();
            require_reader(reader, "IR", "exception catch_block");
            exception.cleanup_block = reader.varuint();
            require_reader(reader, "IR", "exception cleanup_block");
            exception.catch_type = reader.varuint();
            require_reader(reader, "IR", "exception catch_type");
            exception.flags = reader.u16();
            require_reader(reader, "IR", "exception flags");
            function.exceptions.push_back(exception);
        }
        module.functions.push_back(std::move(function));
    }

    if (reader.remaining() != 0) {
        fail(ErrorCode::TrailingBytes,
             "IR has " + number_text(reader.remaining()) +
                 " trailing bytes after function_count functions");
    }
    validate_ir(module);
    return module;
}

FunctionBuilder::FunctionBuilder(std::uint64_t func_id, std::uint64_t symbol_id) {
    function_.func_id = func_id;
    function_.symbol_id = symbol_id;
}

FunctionBuilder& FunctionBuilder::target(std::uint16_t target_id) {
    function_.target_id = target_id;
    return *this;
}

FunctionBuilder& FunctionBuilder::unit(std::uint32_t unit_id) {
    function_.unit_id = unit_id;
    return *this;
}

FunctionBuilder& FunctionBuilder::flags(std::uint16_t function_flags) {
    function_.flags = function_flags;
    return *this;
}

FunctionBuilder& FunctionBuilder::locals(std::uint64_t local_count) {
    function_.local_count = local_count;
    return *this;
}

FunctionBuilder& FunctionBuilder::template_body(std::uint64_t template_id,
                                                std::uint64_t member_index) {
    function_.flags = static_cast<std::uint16_t>(function_.flags |
                                                 kFunctionFlagTemplateBody);
    function_.template_id = template_id;
    function_.member_index = member_index;
    return *this;
}

FunctionBuilder& FunctionBuilder::begin_block(std::uint64_t block_id) {
    Block block;
    block.block_id = block_id;
    function_.blocks.push_back(std::move(block));
    has_block_ = true;
    return *this;
}

FunctionBuilder& FunctionBuilder::emit(std::uint16_t opcode,
                                       std::uint64_t type_ref,
                                       std::vector<Operand> operands,
                                       std::uint8_t instruction_flags) {
    if (!has_block_ || function_.blocks.empty()) {
        fail(ErrorCode::BuilderMisuse,
             "FunctionBuilder::emit requires begin_block() first");
    }
    Instruction instruction;
    instruction.opcode = opcode;
    instruction.flags = instruction_flags;
    instruction.type_ref = type_ref;
    instruction.operands = std::move(operands);
    function_.blocks.back().instructions.push_back(std::move(instruction));
    return *this;
}

FunctionBuilder& FunctionBuilder::emit(Opcode opcode, std::uint64_t type_ref,
                                       std::vector<Operand> operands,
                                       std::uint8_t instruction_flags) {
    return emit(static_cast<std::uint16_t>(opcode), type_ref, std::move(operands),
                instruction_flags);
}

FunctionBuilder& FunctionBuilder::add_exception(const ExceptionRecord& exception) {
    function_.exceptions.push_back(exception);
    return *this;
}

FunctionBuilder& IrBuilder::begin_function(std::uint64_t func_id,
                                           std::uint64_t symbol_id) {
    builders_.push_back(std::make_unique<FunctionBuilder>(func_id, symbol_id));
    return *builders_.back();
}

IrModule IrBuilder::build() const {
    IrModule module;
    module.functions.reserve(builders_.size());
    for (const std::unique_ptr<FunctionBuilder>& builder : builders_) {
        module.functions.push_back(builder->function());
    }
    return module;
}

// ---------------------------------------------------------------------------
// RCIF1 file container
// ---------------------------------------------------------------------------

Segment* RcifFile::find(SegmentId id) noexcept {
    for (Segment& segment : segments) {
        if (segment.id == id) return &segment;
    }
    return nullptr;
}

const Segment* RcifFile::find(SegmentId id) const noexcept {
    for (const Segment& segment : segments) {
        if (segment.id == id) return &segment;
    }
    return nullptr;
}

bool RcifFile::has(SegmentId id) const noexcept {
    return find(id) != nullptr;
}

void RcifFile::set_segment(SegmentId id, Bytes payload, std::uint16_t flags) {
    Segment* existing = find(id);
    if (existing != nullptr) {
        existing->flags = flags;
        existing->payload = std::move(payload);
        return;
    }
    Segment segment;
    segment.id = id;
    segment.flags = flags;
    segment.payload = std::move(payload);
    segments.push_back(std::move(segment));
}

void RcifFile::set_strings(const StringTable& table) {
    Bytes payload = encode_strings(table);
    Segment* existing = find(SegmentId::Strings);
    if (existing != nullptr) {
        existing->payload = std::move(payload);
        return;
    }
    set_segment(SegmentId::Strings, std::move(payload), kSegmentFlagRequired);
}

void RcifFile::set_ir(const IrModule& module) {
    Bytes payload = encode_ir(module);
    Segment* existing = find(SegmentId::Ir);
    if (existing != nullptr) {
        existing->payload = std::move(payload);
        return;
    }
    set_segment(SegmentId::Ir, std::move(payload), kSegmentFlagRequired);
}

void RcifFile::set_constants(const ConstPool& pool) {
    Bytes payload = encode_consts(pool);
    Segment* existing = find(SegmentId::Const);
    if (existing != nullptr) {
        existing->payload = std::move(payload);
        return;
    }
    set_segment(SegmentId::Const, std::move(payload), kSegmentFlagRequired);
}

void RcifFile::set_types(const TypeTable& table) {
    Bytes payload = encode_types(table);
    Segment* existing = find(SegmentId::Types);
    if (existing != nullptr) {
        existing->payload = std::move(payload);
        return;
    }
    set_segment(SegmentId::Types, std::move(payload), kSegmentFlagRequired);
}

void RcifFile::set_symbols(const SymbolTable& table) {
    Bytes payload = encode_symbols(table);
    Segment* existing = find(SegmentId::Symbols);
    if (existing != nullptr) {
        existing->payload = std::move(payload);
        return;
    }
    set_segment(SegmentId::Symbols, std::move(payload), kSegmentFlagRequired);
}

void RcifFile::set_imports(const ImportTable& table) {
    Bytes payload = encode_imports(table);
    Segment* existing = find(SegmentId::Imports);
    if (existing != nullptr) {
        existing->payload = std::move(payload);
        return;
    }
    set_segment(SegmentId::Imports, std::move(payload), kSegmentFlagRequired);
}

void RcifFile::set_depends(const DependTable& table) {
    Bytes payload = encode_depends(table);
    Segment* existing = find(SegmentId::Depends);
    if (existing != nullptr) {
        existing->payload = std::move(payload);
        return;
    }
    set_segment(SegmentId::Depends, std::move(payload), kSegmentFlagRequired);
}

void RcifFile::set_globals(const GlobalTable& table) {
    Bytes payload = encode_globals(table);
    Segment* existing = find(SegmentId::Globals);
    if (existing != nullptr) {
        existing->payload = std::move(payload);
        return;
    }
    set_segment(SegmentId::Globals, std::move(payload), kSegmentFlagRequired);
}

StringTable RcifFile::strings() const {
    const Segment* segment = find(SegmentId::Strings);
    if (segment == nullptr) {
        fail(ErrorCode::MissingSegment, "STRINGS segment is absent");
    }
    return decode_strings(segment->payload.data(), segment->payload.size());
}

IrModule RcifFile::ir() const {
    const Segment* segment = find(SegmentId::Ir);
    if (segment == nullptr) {
        fail(ErrorCode::MissingSegment, "IR segment is absent");
    }
    return decode_ir(segment->payload.data(), segment->payload.size());
}

ConstPool RcifFile::constants() const {
    const Segment* segment = find(SegmentId::Const);
    if (segment == nullptr) {
        fail(ErrorCode::MissingSegment, "CONST segment is absent");
    }
    return decode_consts(segment->payload.data(), segment->payload.size());
}

TypeTable RcifFile::types() const {
    const Segment* segment = find(SegmentId::Types);
    if (segment == nullptr) {
        fail(ErrorCode::MissingSegment, "TYPES segment is absent");
    }
    return decode_types(segment->payload.data(), segment->payload.size());
}

SymbolTable RcifFile::symbols() const {
    const Segment* segment = find(SegmentId::Symbols);
    if (segment == nullptr) {
        fail(ErrorCode::MissingSegment, "SYMBOLS segment is absent");
    }
    return decode_symbols(segment->payload.data(), segment->payload.size());
}

ImportTable RcifFile::imports() const {
    const Segment* segment = find(SegmentId::Imports);
    if (segment == nullptr) {
        fail(ErrorCode::MissingSegment, "IMPORTS segment is absent");
    }
    return decode_imports(segment->payload.data(), segment->payload.size());
}

DependTable RcifFile::depends() const {
    const Segment* segment = find(SegmentId::Depends);
    if (segment == nullptr) {
        fail(ErrorCode::MissingSegment, "DEPENDS segment is absent");
    }
    return decode_depends(segment->payload.data(), segment->payload.size());
}

GlobalTable RcifFile::globals() const {
    const Segment* segment = find(SegmentId::Globals);
    if (segment == nullptr) {
        fail(ErrorCode::MissingSegment, "GLOBALS segment is absent");
    }
    return decode_globals(segment->payload.data(), segment->payload.size());
}

Bytes RcifFile::serialize() const {
    std::vector<Segment> ordered = segments;
    for (const Segment& segment : ordered) {
        const std::uint16_t raw_id = segment_raw_id(segment.id);
        if (!is_known_segment_id(raw_id)) {
            fail(ErrorCode::UnknownSegment, "unknown segment id " + id_text(raw_id));
        }
        validate_segment_flags(segment.flags);
        if (is_forbidden_in_rci(segment.id)) {
            fail(ErrorCode::ForbiddenSegment,
                 "segment " + name_text(segment.id) + " is forbidden in .rci");
        }
    }
    std::sort(ordered.begin(), ordered.end(),
              [](const Segment& left, const Segment& right) {
                  return static_cast<std::uint16_t>(left.id) <
                         static_cast<std::uint16_t>(right.id);
              });
    for (std::size_t i = 1; i < ordered.size(); ++i) {
        if (ordered[i].id == ordered[i - 1].id) {
            fail(ErrorCode::SegmentDuplicate,
                 "segment " + name_text(ordered[i].id) + " appears more than once");
        }
    }
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        if (ordered[i].id == SegmentId::Debug && i + 1 != ordered.size()) {
            fail(ErrorCode::SegmentOrder, "DEBUG must be the last segment");
        }
    }
    for (const SegmentId* it = mandatory_segments_begin();
         it != mandatory_segments_end(); ++it) {
        bool found = false;
        for (const Segment& segment : ordered) {
            if (segment.id == *it) {
                found = true;
                break;
            }
        }
        if (!found) {
            fail(ErrorCode::MissingSegment,
                 "mandatory .rci segment " + name_text(*it) + " is absent");
        }
    }
    // Validate the structured payloads; opaque segments stay opaque.
    for (const Segment& segment : ordered) {
        if (segment.id == SegmentId::Ir) {
            (void)decode_ir(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Strings) {
            (void)decode_strings(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Const) {
            (void)decode_consts(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Types) {
            (void)decode_types(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Symbols) {
            (void)decode_symbols(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Imports) {
            (void)decode_imports(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Depends) {
            (void)decode_depends(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Globals) {
            (void)decode_globals(segment.payload.data(), segment.payload.size());
        }
    }

    if (static_cast<std::uint64_t>(ordered.size()) >
        std::numeric_limits<std::uint32_t>::max()) {
        fail(ErrorCode::CountOverflow, "segment_count exceeds u32");
    }

    Header encoded_header;
    encoded_header.flags = header.flags;
    encoded_header.required_features = header.required_features;
    encoded_header.optional_features = header.optional_features;
    encoded_header.target_id = header.target_id;
    encoded_header.segment_count = static_cast<std::uint32_t>(ordered.size());

    std::uint64_t cursor =
        static_cast<std::uint64_t>(kHeaderSize) +
        static_cast<std::uint64_t>(ordered.size()) * kSegmentEntrySize;
    std::vector<SegmentEntry> entries;
    entries.reserve(ordered.size());
    for (const Segment& segment : ordered) {
        cursor = align8(cursor);
        SegmentEntry entry;
        entry.id = segment.id;
        entry.flags = segment.flags;
        entry.offset = cursor;
        entry.size = static_cast<std::uint64_t>(segment.payload.size());
        cursor += entry.size;
        entries.push_back(entry);
    }
    encoded_header.file_size = cursor;
    if (cursor > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        fail(ErrorCode::CountOverflow, "RCIF file size exceeds size_t");
    }

    Bytes out;
    out.reserve(static_cast<std::size_t>(cursor));
    encode_header(out, encoded_header);
    for (const SegmentEntry& entry : entries) {
        encode_segment_entry(out, entry);
    }
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        while (out.size() < static_cast<std::size_t>(entries[i].offset)) {
            out.push_back(0);
        }
        append_bytes(out, ordered[i].payload);
    }
    if (out.size() != static_cast<std::size_t>(cursor)) {
        fail(ErrorCode::MalformedSection, "internal RCIF writer size mismatch");
    }
    return out;
}

RcifFile RcifFile::parse(const Bytes& data) {
    if (data.size() < kHeaderSize) {
        fail(ErrorCode::BadFileSize, "RCIF file is smaller than the 64-byte header");
    }
    const Header header = decode_header(data.data(), data.size());
    if (header.file_size != static_cast<std::uint64_t>(data.size())) {
        fail(ErrorCode::BadFileSize,
             "header file_size " + number_text(header.file_size) +
                 " does not equal the actual file size " +
                 number_text(data.size()));
    }
    if (header.segment_count >
        (data.size() - kHeaderSize) / kSegmentEntrySize) {
        fail(ErrorCode::BadSegmentTable,
             "segment_count " + number_text(header.segment_count) +
                 " does not fit the file");
    }

    std::vector<SegmentEntry> entries;
    entries.reserve(header.segment_count);
    for (std::uint32_t i = 0; i < header.segment_count; ++i) {
        const std::size_t offset =
            kHeaderSize + static_cast<std::size_t>(i) * kSegmentEntrySize;
        SegmentEntry entry =
            decode_segment_entry(data.data() + offset, kSegmentEntrySize);
        if (is_forbidden_in_rci(entry.id)) {
            fail(ErrorCode::ForbiddenSegment,
                 "segment " + name_text(entry.id) + " is forbidden in .rci");
        }
        if (!entries.empty()) {
            const std::uint16_t previous =
                static_cast<std::uint16_t>(entries.back().id);
            const std::uint16_t current = static_cast<std::uint16_t>(entry.id);
            if (current == previous) {
                fail(ErrorCode::SegmentDuplicate,
                     "segment " + name_text(entry.id) + " appears more than once");
            }
            if (current < previous) {
                fail(ErrorCode::SegmentOrder,
                     "segment table is not sorted by ascending id");
            }
        }
        entries.push_back(entry);
    }
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].id == SegmentId::Debug && i + 1 != entries.size()) {
            fail(ErrorCode::SegmentOrder, "DEBUG must be the last segment");
        }
    }

    const std::uint64_t table_end =
        static_cast<std::uint64_t>(kHeaderSize) +
        static_cast<std::uint64_t>(entries.size()) * kSegmentEntrySize;
    for (const SegmentEntry& entry : entries) {
        if ((entry.offset % 8u) != 0) {
            fail(ErrorCode::SegmentAlignment,
                 "segment " + name_text(entry.id) + " offset " +
                     number_text(entry.offset) + " is not 8-byte aligned");
        }
        if (entry.offset < table_end || entry.offset > header.file_size) {
            fail(ErrorCode::SegmentRange,
                 "segment " + name_text(entry.id) + " offset " +
                     number_text(entry.offset) + " is outside the file body");
        }
        if (entry.size > header.file_size - entry.offset) {
            fail(ErrorCode::SegmentRange,
                 "segment " + name_text(entry.id) + " extends past the end of the file");
        }
    }

    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    for (const SegmentEntry& entry : entries) {
        if (entry.size != 0) {
            ranges.emplace_back(entry.offset, entry.offset + entry.size);
        }
    }
    std::sort(ranges.begin(), ranges.end());
    for (std::size_t i = 1; i < ranges.size(); ++i) {
        if (ranges[i].first < ranges[i - 1].second) {
            fail(ErrorCode::SegmentOverlap, "segment payload ranges overlap");
        }
    }

    for (const SegmentId* it = mandatory_segments_begin();
         it != mandatory_segments_end(); ++it) {
        bool found = false;
        for (const SegmentEntry& entry : entries) {
            if (entry.id == *it) {
                found = true;
                break;
            }
        }
        if (!found) {
            fail(ErrorCode::MissingSegment,
                 "mandatory .rci segment " + name_text(*it) + " is absent");
        }
    }

    RcifFile file;
    file.header.flags = header.flags;
    file.header.required_features = header.required_features;
    file.header.optional_features = header.optional_features;
    file.header.target_id = header.target_id;
    file.segments.reserve(entries.size());
    for (const SegmentEntry& entry : entries) {
        Segment segment;
        segment.id = entry.id;
        segment.flags = entry.flags;
        segment.payload.assign(
            data.begin() + static_cast<std::ptrdiff_t>(entry.offset),
            data.begin() + static_cast<std::ptrdiff_t>(entry.offset + entry.size));
        file.segments.push_back(std::move(segment));
    }

    // Structural validation of the sections this pass understands.
    for (const Segment& segment : file.segments) {
        if (segment.id == SegmentId::Ir) {
            (void)decode_ir(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Strings) {
            (void)decode_strings(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Const) {
            (void)decode_consts(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Types) {
            (void)decode_types(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Symbols) {
            (void)decode_symbols(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Imports) {
            (void)decode_imports(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Depends) {
            (void)decode_depends(segment.payload.data(), segment.payload.size());
        } else if (segment.id == SegmentId::Globals) {
            (void)decode_globals(segment.payload.data(), segment.payload.size());
        }
    }
    return file;
}

} // namespace rc::format::rcif
