#include "rc/format/rcs.hpp"

#include <limits>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace rc::format {
namespace {

[[noreturn]] void fail(RcsErrorCode code, const std::string& detail) {
    throw RcsError(code, detail);
}

std::string dec(std::uint64_t value) {
    return std::to_string(value);
}

std::string hex(std::uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

constexpr std::uint64_t u64_of(std::size_t value) noexcept {
    return static_cast<std::uint64_t>(value);
}

bool fits(std::uint64_t offset, std::uint64_t length, std::uint64_t limit) noexcept {
    return offset <= limit && length <= limit - offset;
}

bool intervals_overlap(std::uint64_t a_off, std::uint64_t a_size, std::uint64_t b_off,
                       std::uint64_t b_size) noexcept {
    if (a_size == 0 || b_size == 0) return false;
    return a_off < b_off + b_size && b_off < a_off + a_size;
}

std::uint64_t align8(std::uint64_t value) {
    const std::uint64_t remainder = value % 8;
    if (remainder == 0) return value;
    const std::uint64_t padding = 8 - remainder;
    if (value > std::numeric_limits<std::uint64_t>::max() - padding) {
        fail(RcsErrorCode::BadValue, "size overflow while aligning to 8 bytes");
    }
    return value + padding;
}

std::uint64_t read_u64_at(const Bytes& data, std::size_t offset) {
    if (!fits(offset, 8, u64_of(data.size()))) {
        fail(RcsErrorCode::BadValue, "internal error: read past the end of a buffer");
    }
    std::uint64_t value = 0;
    for (int index = 0; index < 8; ++index) {
        value |= static_cast<std::uint64_t>(data[offset + static_cast<std::size_t>(index)])
                 << (index * 8);
    }
    return value;
}

void write_u64_at(Bytes& out, std::size_t offset, std::uint64_t value) {
    if (!fits(offset, 8, u64_of(out.size()))) {
        fail(RcsErrorCode::BadValue, "internal error: write past the end of a buffer");
    }
    for (int index = 0; index < 8; ++index) {
        out[offset + static_cast<std::size_t>(index)] =
            static_cast<std::uint8_t>((value >> (index * 8)) & 0xFFu);
    }
}

// FNV-1a-64 over the module blob with the 8-byte checksum field treated as
// zero.  binary.hpp's fnv1a64 cannot be used directly because the hashed
// range is non-contiguous; the constants match binary.hpp exactly.
std::uint64_t module_checksum(const std::uint8_t* data, std::size_t size) {
    const std::size_t offset = kRcsModuleChecksumOffset;
    if (size < offset + 8) {
        fail(RcsErrorCode::BadModuleSize, "module blob is too small to hold the checksum field");
    }
    std::uint64_t hash = 1469598103934665603ULL;
    const auto feed = [&hash](const std::uint8_t* bytes, std::size_t count) {
        for (std::size_t index = 0; index < count; ++index) {
            hash ^= bytes[index];
            hash *= 1099511628211ULL;
        }
    };
    feed(data, offset);
    for (std::size_t index = 0; index < 8; ++index) {
        hash ^= 0u;
        hash *= 1099511628211ULL;
    }
    feed(data + offset + 8, size - offset - 8);
    return hash;
}

// ---------------------------------------------------------------------------
// Little-endian wire I/O for the fixed records
// ---------------------------------------------------------------------------

void append_rcs_header(Bytes& out, const RcsHeader& header) {
    append_bytes(out, header.magic.data(), header.magic.size());
    append_u16(out, header.format_version);
    append_u16(out, header.kind);
    append_u16(out, header.abi_major);
    append_u16(out, header.abi_minor);
    append_u32(out, header.flags);
    append_u32(out, header.header_size);
    append_u32(out, header.section_count);
    append_u32(out, header.reserved);
    append_u64(out, header.file_size);
    append_bytes(out, header.fingerprint.data(), header.fingerprint.size());
    append_u32(out, header.compiler_version);
    append_u32(out, header.isa_version);
    append_u32(out, header.reserved3);
}

RcsHeader read_rcs_header(Reader& reader) {
    RcsHeader header;
    for (std::size_t index = 0; index < header.magic.size(); ++index) {
        header.magic[index] = reader.u8();
    }
    header.format_version = reader.u16();
    header.kind = reader.u16();
    header.abi_major = reader.u16();
    header.abi_minor = reader.u16();
    header.flags = reader.u32();
    header.header_size = reader.u32();
    header.section_count = reader.u32();
    header.reserved = reader.u32();
    header.file_size = reader.u64();
    for (std::size_t index = 0; index < header.fingerprint.size(); ++index) {
        header.fingerprint[index] = reader.u8();
    }
    header.compiler_version = reader.u32();
    header.isa_version = reader.u32();
    header.reserved3 = reader.u32();
    return header;
}

void append_section_entry(Bytes& out, const RcsSectionEntry& entry) {
    append_u16(out, entry.id);
    append_u16(out, entry.flags);
    append_u64(out, entry.offset);
    append_u64(out, entry.size);
    append_u64(out, entry.hash);
}

RcsSectionEntry read_section_entry(Reader& reader) {
    RcsSectionEntry entry;
    entry.id = reader.u16();
    entry.flags = reader.u16();
    entry.offset = reader.u64();
    entry.size = reader.u64();
    entry.hash = reader.u64();
    return entry;
}

void append_module_header(Bytes& out, const RcsModuleHeader& header) {
    append_bytes(out, header.magic.data(), header.magic.size());
    append_u16(out, header.format_version);
    append_u16(out, header.target_id);
    append_u32(out, header.module_id);
    append_u32(out, header.flags);
    append_u32(out, header.section_count);
    append_u32(out, header.header_size);
    append_u64(out, header.module_size);
    append_u32(out, header.init_rank);
    append_u32(out, header.symbol_count);
    append_u32(out, header.reloc_count);
    append_u64(out, header.checksum);
    append_u32(out, header.isa_version);
    append_u64(out, header.reserved2);
}

RcsModuleHeader read_module_header(Reader& reader) {
    RcsModuleHeader header;
    for (std::size_t index = 0; index < header.magic.size(); ++index) {
        header.magic[index] = reader.u8();
    }
    header.format_version = reader.u16();
    header.target_id = reader.u16();
    header.module_id = reader.u32();
    header.flags = reader.u32();
    header.section_count = reader.u32();
    header.header_size = reader.u32();
    header.module_size = reader.u64();
    header.init_rank = reader.u32();
    header.symbol_count = reader.u32();
    header.reloc_count = reader.u32();
    header.checksum = reader.u64();
    header.isa_version = reader.u32();
    header.reserved2 = reader.u64();
    return header;
}

void append_module_entry(Bytes& out, const RcsModuleEntry& entry) {
    append_u32(out, entry.module_id);
    append_u16(out, entry.target_id);
    append_u16(out, entry.codec);
    append_u64(out, entry.offset);
    append_u64(out, entry.stored_size);
    append_u64(out, entry.raw_size);
    append_u64(out, entry.checksum);
    append_u32(out, entry.symbol_count);
    append_u32(out, entry.reloc_count);
    append_u32(out, entry.init_rank);
    append_u32(out, entry.flags);
}

RcsModuleEntry read_module_entry(Reader& reader) {
    RcsModuleEntry entry;
    entry.module_id = reader.u32();
    entry.target_id = reader.u16();
    entry.codec = reader.u16();
    entry.offset = reader.u64();
    entry.stored_size = reader.u64();
    entry.raw_size = reader.u64();
    entry.checksum = reader.u64();
    entry.symbol_count = reader.u32();
    entry.reloc_count = reader.u32();
    entry.init_rank = reader.u32();
    entry.flags = reader.u32();
    return entry;
}

// ---------------------------------------------------------------------------
// MANIFEST / TARGETS payloads
// ---------------------------------------------------------------------------

Bytes encode_manifest(const RcsManifest& manifest) {
    if (manifest.manifest_version != 1) {
        fail(RcsErrorCode::BadManifestVersion,
             "manifest_version " + dec(manifest.manifest_version) + " is not supported (expected 1)");
    }
    if (u64_of(manifest.dependencies.size()) > 0xFFFFFFFFull) {
        fail(RcsErrorCode::BadManifest, "too many manifest dependencies");
    }
    Bytes out;
    append_u32(out, manifest.manifest_version);
    append_u32(out, manifest.link_flags);
    append_u32(out, static_cast<std::uint32_t>(manifest.dependencies.size()));
    for (const RcsDependency& dependency : manifest.dependencies) {
        append_u32(out, dependency.from_module);
        append_u32(out, dependency.to_module);
    }
    return out;
}

RcsManifest decode_manifest(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < kRcsManifestSize) {
        fail(RcsErrorCode::BadManifest,
             "MANIFEST payload is " + dec(size) + " bytes; the fixed header needs 12");
    }
    Reader reader(data, size);
    RcsManifest manifest;
    manifest.manifest_version = reader.u32();
    manifest.link_flags = reader.u32();
    const std::uint32_t count = reader.u32();
    if (reader.failed()) {
        fail(RcsErrorCode::BadManifest, "MANIFEST header is truncated");
    }
    if (manifest.manifest_version != 1) {
        fail(RcsErrorCode::BadManifestVersion,
             "manifest_version " + dec(manifest.manifest_version) + " is not supported (expected 1)");
    }
    const std::uint64_t expected =
        static_cast<std::uint64_t>(kRcsManifestSize) + static_cast<std::uint64_t>(count) * kRcsDependencyEntrySize;
    if (u64_of(size) != expected) {
        fail(RcsErrorCode::BadManifest,
             "MANIFEST payload is " + dec(size) + " bytes but dependency_count " + dec(count) +
                 " requires exactly " + dec(expected));
    }
    manifest.dependencies.resize(static_cast<std::size_t>(count));
    for (RcsDependency& dependency : manifest.dependencies) {
        dependency.from_module = reader.u32();
        dependency.to_module = reader.u32();
    }
    if (reader.failed()) {
        fail(RcsErrorCode::BadManifest, "MANIFEST dependency array is truncated");
    }
    return manifest;
}

Bytes encode_targets(const std::vector<RcsTargetEntry>& targets) {
    if (u64_of(targets.size()) > 0xFFFFFFFFull) {
        fail(RcsErrorCode::BadTargets, "too many target entries");
    }
    std::unordered_set<std::uint16_t> seen;
    Bytes out;
    append_u32(out, static_cast<std::uint32_t>(targets.size()));
    for (const RcsTargetEntry& target : targets) {
        if (!seen.insert(target.target_id).second) {
            fail(RcsErrorCode::BadTargetEntry,
                 "duplicate TARGETS target_id " + dec(target.target_id));
        }
        if (target.target_id > 4) {
            fail(RcsErrorCode::BadTargetEntry,
                 "TARGETS target_id " + dec(target.target_id) + " is outside 0..4");
        }
        append_u16(out, target.target_id);
        append_u16(out, target.pointer_size);
        append_u32(out, target.os);
        append_u32(out, target.arch);
        append_u32(out, target.abi);
        append_u32(out, target.feature_bits);
        append_u32(out, target.reserved);
    }
    return out;
}

std::vector<RcsTargetEntry> decode_targets(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < 4) {
        fail(RcsErrorCode::BadTargets,
             "TARGETS payload is " + dec(size) + " bytes; target_count needs 4");
    }
    Reader reader(data, size);
    const std::uint32_t count = reader.u32();
    if (reader.failed()) {
        fail(RcsErrorCode::BadTargets, "TARGETS payload is truncated before target_count");
    }
    const std::uint64_t expected =
        4ull + static_cast<std::uint64_t>(count) * kRcsTargetEntrySize;
    if (u64_of(size) != expected) {
        fail(RcsErrorCode::BadTargets,
             "TARGETS payload is " + dec(size) + " bytes but target_count " + dec(count) +
                 " requires exactly " + dec(expected));
    }
    std::vector<RcsTargetEntry> targets(static_cast<std::size_t>(count));
    std::unordered_set<std::uint16_t> seen;
    for (RcsTargetEntry& target : targets) {
        target.target_id = reader.u16();
        target.pointer_size = reader.u16();
        target.os = reader.u32();
        target.arch = reader.u32();
        target.abi = reader.u32();
        target.feature_bits = reader.u32();
        target.reserved = reader.u32();
        if (reader.failed()) {
            fail(RcsErrorCode::BadTargets, "TARGETS entry array is truncated");
        }
        if (target.target_id > 4) {
            fail(RcsErrorCode::BadTargetEntry,
                 "TARGETS target_id " + dec(target.target_id) + " is outside 0..4");
        }
        if (!seen.insert(target.target_id).second) {
            fail(RcsErrorCode::BadTargetEntry,
                 "duplicate TARGETS target_id " + dec(target.target_id));
        }
    }
    return targets;
}

// ---------------------------------------------------------------------------
// MODULES payload
// ---------------------------------------------------------------------------

struct ModulesPayloadData {
    std::vector<RcsModuleEntry> entries;
    std::vector<Bytes> blobs;
};

ModulesPayloadData decode_modules_payload(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < 4) {
        fail(RcsErrorCode::BadModuleEntry,
             "MODULES payload is " + dec(size) + " bytes; module_count needs 4");
    }
    Reader count_reader(data, 4);
    const std::uint32_t count = count_reader.u32();
    if (count_reader.failed()) {
        fail(RcsErrorCode::BadModuleEntry, "MODULES payload is truncated before module_count");
    }
    const std::uint64_t entry_table_end =
        4ull + static_cast<std::uint64_t>(count) * kRcsModuleEntrySize;
    if (entry_table_end > u64_of(size)) {
        fail(RcsErrorCode::BadModuleEntry,
             "MODULES payload declares " + dec(count) + " modules; the " +
                 dec(kRcsModuleEntrySize) + "-byte entry table needs " + dec(entry_table_end) +
                 " bytes but the payload is " + dec(size));
    }

    std::vector<RcsModuleEntry> entries(static_cast<std::size_t>(count));
    if (count != 0) {
        Reader entry_reader(data + 4,
                            static_cast<std::size_t>(entry_table_end - 4));
        for (RcsModuleEntry& entry : entries) {
            entry = read_module_entry(entry_reader);
        }
        if (entry_reader.failed()) {
            fail(RcsErrorCode::BadModuleEntry, "MODULES module entry table is truncated");
        }
    }

    std::unordered_set<std::uint32_t> ids;
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const RcsModuleEntry& entry = entries[index];
        if (entry.target_id > 4) {
            fail(RcsErrorCode::BadModuleEntry,
                 "module " + dec(entry.module_id) + " has target_id " + dec(entry.target_id) +
                     " (expected 0..4)");
        }
        if (entry.codec > kRcsCodecLz4) {
            fail(RcsErrorCode::BadCodec,
                 "module " + dec(entry.module_id) + " has unknown codec " +
                     dec(entry.codec));
        }
        if (entry.offset < entry_table_end) {
            fail(RcsErrorCode::BadModuleEntry,
                 "module " + dec(entry.module_id) + " blob offset " + hex(entry.offset) +
                     " points into the MODULES header/entry table (ends at " +
                     hex(entry_table_end) + ")");
        }
        if (entry.offset % 8 != 0) {
            fail(RcsErrorCode::BadModuleEntry,
                 "module " + dec(entry.module_id) + " blob offset " + hex(entry.offset) +
                     " is not 8-byte aligned (D39 4)");
        }
        if (!fits(entry.offset, entry.stored_size, u64_of(size))) {
            fail(RcsErrorCode::BadModuleEntry,
                 "module " + dec(entry.module_id) + " blob [" + hex(entry.offset) + ", +" +
                     dec(entry.stored_size) + ") lies outside the MODULES payload");
        }
        if (entry.codec == kRcsCodecNone && entry.stored_size != entry.raw_size) {
            fail(RcsErrorCode::BadModuleEntry,
                 "module " + dec(entry.module_id) + " uses codec 0 but stored_size " +
                     dec(entry.stored_size) + " != raw_size " + dec(entry.raw_size));
        }
        if (!ids.insert(entry.module_id).second) {
            fail(RcsErrorCode::DuplicateModuleId,
                 "duplicate module_id " + dec(entry.module_id) + " in MODULES");
        }
        for (std::size_t other = 0; other < index; ++other) {
            if (intervals_overlap(entry.offset, entry.stored_size, entries[other].offset,
                                  entries[other].stored_size)) {
                fail(RcsErrorCode::BadModuleEntry,
                     "module " + dec(entry.module_id) + " blob overlaps module " +
                         dec(entries[other].module_id) + " blob");
            }
        }
    }

    ModulesPayloadData result;
    result.entries = std::move(entries);
    result.blobs.resize(result.entries.size());
    for (std::size_t index = 0; index < result.entries.size(); ++index) {
        const RcsModuleEntry& entry = result.entries[index];
        if (entry.stored_size != 0) {
            const std::size_t offset = static_cast<std::size_t>(entry.offset);
            const std::size_t length = static_cast<std::size_t>(entry.stored_size);
            result.blobs[index].assign(data + offset, data + offset + length);
        }
    }
    return result;
}

} // namespace

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

const char* rcsErrorCodeName(RcsErrorCode code) noexcept {
    switch (code) {
    case RcsErrorCode::Ok:
        return "Ok";
    case RcsErrorCode::Truncated:
        return "Truncated";
    case RcsErrorCode::BadMagic:
        return "BadMagic";
    case RcsErrorCode::BadVersion:
        return "BadVersion";
    case RcsErrorCode::BadKind:
        return "BadKind";
    case RcsErrorCode::BadHeaderSize:
        return "BadHeaderSize";
    case RcsErrorCode::BadFileSize:
        return "BadFileSize";
    case RcsErrorCode::BadSectionCount:
        return "BadSectionCount";
    case RcsErrorCode::BadSectionOrder:
        return "BadSectionOrder";
    case RcsErrorCode::BadSectionLayout:
        return "BadSectionLayout";
    case RcsErrorCode::BadSectionHash:
        return "BadSectionHash";
    case RcsErrorCode::MissingSection:
        return "MissingSection";
    case RcsErrorCode::BadIsaVersion:
        return "BadIsaVersion";
    case RcsErrorCode::BadModuleEntry:
        return "BadModuleEntry";
    case RcsErrorCode::DuplicateModuleId:
        return "DuplicateModuleId";
    case RcsErrorCode::BadCodec:
        return "BadCodec";
    case RcsErrorCode::UnsupportedCodec:
        return "UnsupportedCodec";
    case RcsErrorCode::BadModuleMagic:
        return "BadModuleMagic";
    case RcsErrorCode::BadModuleVersion:
        return "BadModuleVersion";
    case RcsErrorCode::BadModuleHeaderSize:
        return "BadModuleHeaderSize";
    case RcsErrorCode::BadModuleSectionCount:
        return "BadModuleSectionCount";
    case RcsErrorCode::BadModuleSectionOrder:
        return "BadModuleSectionOrder";
    case RcsErrorCode::BadModuleLayout:
        return "BadModuleLayout";
    case RcsErrorCode::BadModuleSectionHash:
        return "BadModuleSectionHash";
    case RcsErrorCode::BadModuleChecksum:
        return "BadModuleChecksum";
    case RcsErrorCode::BadModuleEntryChecksum:
        return "BadModuleEntryChecksum";
    case RcsErrorCode::BadModuleSize:
        return "BadModuleSize";
    case RcsErrorCode::BadModuleConsistency:
        return "BadModuleConsistency";
    case RcsErrorCode::BadManifestVersion:
        return "BadManifestVersion";
    case RcsErrorCode::BadManifest:
        return "BadManifest";
    case RcsErrorCode::BadTargets:
        return "BadTargets";
    case RcsErrorCode::BadTargetEntry:
        return "BadTargetEntry";
    case RcsErrorCode::BadSymbolEntry:
        return "BadSymbolEntry";
    case RcsErrorCode::BadImportEntry:
        return "BadImportEntry";
    case RcsErrorCode::BadRelocEntry:
        return "BadRelocEntry";
    case RcsErrorCode::BadNameRange:
        return "BadNameRange";
    case RcsErrorCode::BadValue:
        return "BadValue";
    }
    return "Unknown";
}

RcsError::RcsError(RcsErrorCode code, const std::string& detail)
    : std::runtime_error(std::string(rcsErrorCodeName(code)) + ": " + detail), code_(code) {}

// ---------------------------------------------------------------------------
// Name ranges
// ---------------------------------------------------------------------------

void validateRcsNameRange(std::uint32_t name_off, std::uint32_t name_len,
                          std::size_t names_size) {
    const std::uint64_t limit = u64_of(names_size);
    const std::uint64_t offset = name_off;
    const std::uint64_t length = name_len;
    if (offset > limit || length > limit - offset) {
        fail(RcsErrorCode::BadNameRange,
             "name range [off " + dec(offset) + ", len " + dec(length) +
                 ") exceeds NAMES size " + dec(limit));
    }
}

// ---------------------------------------------------------------------------
// SYMBOLS / IMPORTS / RELOCS
// ---------------------------------------------------------------------------

Bytes encodeRcsSymbolTable(const std::vector<RcsSymbolEntry>& entries) {
    if (entries.size() > std::numeric_limits<std::size_t>::max() / kRcsSymbolEntrySize) {
        fail(RcsErrorCode::BadSymbolEntry, "symbol table is too large");
    }
    Bytes out;
    out.reserve(entries.size() * kRcsSymbolEntrySize);
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const RcsSymbolEntry& entry = entries[index];
        const std::uint16_t kind = static_cast<std::uint16_t>(entry.kind);
        const std::uint16_t binding = static_cast<std::uint16_t>(entry.binding);
        if (kind > static_cast<std::uint16_t>(RcsSymbolKind::Const)) {
            fail(RcsErrorCode::BadSymbolEntry,
                 "symbol " + dec(index) + " has unknown kind " + dec(kind));
        }
        if (binding > static_cast<std::uint16_t>(RcsSymbolBinding::Global)) {
            fail(RcsErrorCode::BadSymbolEntry,
                 "symbol " + dec(index) + " has unknown binding " + dec(binding));
        }
        append_u32(out, entry.name_off);
        append_u32(out, entry.name_len);
        append_u16(out, kind);
        append_u16(out, binding);
        append_u32(out, entry.type_id);
        append_u32(out, entry.def_section);
        append_u32(out, entry.def_offset);
        append_u32(out, entry.flags);
    }
    return out;
}

std::vector<RcsSymbolEntry> decodeRcsSymbolTable(const std::uint8_t* data,
                                                 std::size_t size,
                                                 std::size_t count,
                                                 std::size_t names_size) {
    if (count > size / kRcsSymbolEntrySize) {
        fail(RcsErrorCode::BadSymbolEntry,
             "SYMBOLS table declares " + dec(count) + " entries but is only " + dec(size) +
                 " bytes (" + dec(kRcsSymbolEntrySize) + " bytes per entry)");
    }
    if (count * kRcsSymbolEntrySize != size) {
        fail(RcsErrorCode::BadSymbolEntry,
             "SYMBOLS table has " + dec(size) + " bytes; " + dec(count) + " entries require " +
                 dec(count * kRcsSymbolEntrySize));
    }
    Reader reader(data, size);
    std::vector<RcsSymbolEntry> entries(count);
    for (std::size_t index = 0; index < count; ++index) {
        RcsSymbolEntry& entry = entries[index];
        entry.name_off = reader.u32();
        entry.name_len = reader.u32();
        const std::uint16_t kind = reader.u16();
        const std::uint16_t binding = reader.u16();
        entry.type_id = reader.u32();
        entry.def_section = reader.u32();
        entry.def_offset = reader.u32();
        entry.flags = reader.u32();
        if (reader.failed()) {
            fail(RcsErrorCode::BadSymbolEntry,
                 "symbol " + dec(index) + " is truncated");
        }
        validateRcsNameRange(entry.name_off, entry.name_len, names_size);
        if (kind > static_cast<std::uint16_t>(RcsSymbolKind::Const)) {
            fail(RcsErrorCode::BadSymbolEntry,
                 "symbol " + dec(index) + " has unknown kind " + dec(kind));
        }
        if (binding > static_cast<std::uint16_t>(RcsSymbolBinding::Global)) {
            fail(RcsErrorCode::BadSymbolEntry,
                 "symbol " + dec(index) + " has unknown binding " + dec(binding));
        }
        entry.kind = static_cast<RcsSymbolKind>(kind);
        entry.binding = static_cast<RcsSymbolBinding>(binding);
    }
    return entries;
}

Bytes encodeRcsImportTable(const std::vector<RcsImportEntry>& entries) {
    if (entries.size() > std::numeric_limits<std::size_t>::max() / kRcsImportEntrySize) {
        fail(RcsErrorCode::BadImportEntry, "import table is too large");
    }
    Bytes out;
    out.reserve(entries.size() * kRcsImportEntrySize);
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const RcsImportEntry& entry = entries[index];
        const std::uint16_t kind = static_cast<std::uint16_t>(entry.kind);
        if (kind > static_cast<std::uint16_t>(RcsImportKind::Const)) {
            fail(RcsErrorCode::BadImportEntry,
                 "import " + dec(index) + " has unknown kind " + dec(kind));
        }
        append_u32(out, entry.name_off);
        append_u32(out, entry.name_len);
        append_u16(out, kind);
        append_u16(out, entry.flags);
        append_u32(out, entry.expected_type);
    }
    return out;
}

std::vector<RcsImportEntry> decodeRcsImportTable(const std::uint8_t* data,
                                                 std::size_t size,
                                                 std::size_t names_size) {
    if (size % kRcsImportEntrySize != 0) {
        fail(RcsErrorCode::BadImportEntry,
             "IMPORTS payload size " + dec(size) + " is not a multiple of " +
                 dec(kRcsImportEntrySize));
    }
    const std::size_t count = size / kRcsImportEntrySize;
    Reader reader(data, size);
    std::vector<RcsImportEntry> entries(count);
    for (std::size_t index = 0; index < count; ++index) {
        RcsImportEntry& entry = entries[index];
        entry.name_off = reader.u32();
        entry.name_len = reader.u32();
        const std::uint16_t kind = reader.u16();
        entry.flags = reader.u16();
        entry.expected_type = reader.u32();
        if (reader.failed()) {
            fail(RcsErrorCode::BadImportEntry,
                 "import " + dec(index) + " is truncated");
        }
        validateRcsNameRange(entry.name_off, entry.name_len, names_size);
        if (kind > static_cast<std::uint16_t>(RcsImportKind::Const)) {
            fail(RcsErrorCode::BadImportEntry,
                 "import " + dec(index) + " has unknown kind " + dec(kind));
        }
        entry.kind = static_cast<RcsImportKind>(kind);
    }
    return entries;
}

Bytes encodeRcsRelocTable(const std::vector<RcsRelocEntry>& entries) {
    if (entries.size() > std::numeric_limits<std::size_t>::max() / kRcsRelocEntrySize) {
        fail(RcsErrorCode::BadRelocEntry, "relocation table is too large");
    }
    Bytes out;
    out.reserve(entries.size() * kRcsRelocEntrySize);
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const RcsRelocEntry& entry = entries[index];
        const std::uint16_t site_field = static_cast<std::uint16_t>(entry.site_field);
        const std::uint16_t kind = static_cast<std::uint16_t>(entry.kind);
        const std::uint32_t target_kind = static_cast<std::uint32_t>(entry.target_kind);
        if (site_field > static_cast<std::uint16_t>(RcsRelocSiteField::Aux)) {
            fail(RcsErrorCode::BadRelocEntry,
                 "relocation " + dec(index) + " has unknown site_field " + dec(site_field));
        }
        if (kind > static_cast<std::uint16_t>(RcsRelocKind::Import)) {
            fail(RcsErrorCode::BadRelocEntry,
                 "relocation " + dec(index) + " has unknown kind " + dec(kind));
        }
        if (target_kind > static_cast<std::uint32_t>(RcsRelocTargetKind::Absolute)) {
            fail(RcsErrorCode::BadRelocEntry,
                 "relocation " + dec(index) + " has unknown target_kind " +
                     dec(target_kind));
        }
        append_u32(out, entry.site_func);
        append_u32(out, entry.site_pc);
        append_u16(out, site_field);
        append_u16(out, kind);
        append_u32(out, target_kind);
        append_u32(out, entry.target_index);
        append_u32(out, entry.addend);
    }
    return out;
}

std::vector<RcsRelocEntry> decodeRcsRelocTable(const std::uint8_t* data,
                                               std::size_t size,
                                               std::size_t count,
                                               std::size_t symbol_count,
                                               std::size_t import_count) {
    if (count > size / kRcsRelocEntrySize) {
        fail(RcsErrorCode::BadRelocEntry,
             "RELOCS table declares " + dec(count) + " entries but is only " + dec(size) +
                 " bytes (" + dec(kRcsRelocEntrySize) + " bytes per entry)");
    }
    if (count * kRcsRelocEntrySize != size) {
        fail(RcsErrorCode::BadRelocEntry,
             "RELOCS table has " + dec(size) + " bytes; " + dec(count) + " entries require " +
                 dec(count * kRcsRelocEntrySize));
    }
    Reader reader(data, size);
    std::vector<RcsRelocEntry> entries(count);
    for (std::size_t index = 0; index < count; ++index) {
        RcsRelocEntry& entry = entries[index];
        entry.site_func = reader.u32();
        entry.site_pc = reader.u32();
        const std::uint16_t site_field = reader.u16();
        const std::uint16_t kind = reader.u16();
        const std::uint32_t target_kind = reader.u32();
        entry.target_index = reader.u32();
        entry.addend = reader.u32();
        if (reader.failed()) {
            fail(RcsErrorCode::BadRelocEntry,
                 "relocation " + dec(index) + " is truncated");
        }
        if (site_field > static_cast<std::uint16_t>(RcsRelocSiteField::Aux)) {
            fail(RcsErrorCode::BadRelocEntry,
                 "relocation " + dec(index) + " has unknown site_field " + dec(site_field));
        }
        if (kind > static_cast<std::uint16_t>(RcsRelocKind::Import)) {
            fail(RcsErrorCode::BadRelocEntry,
                 "relocation " + dec(index) + " has unknown kind " + dec(kind));
        }
        if (target_kind > static_cast<std::uint32_t>(RcsRelocTargetKind::Absolute)) {
            fail(RcsErrorCode::BadRelocEntry,
                 "relocation " + dec(index) + " has unknown target_kind " +
                     dec(target_kind));
        }
        if (target_kind == static_cast<std::uint32_t>(RcsRelocTargetKind::Symbol) &&
            u64_of(entry.target_index) >= u64_of(symbol_count)) {
            fail(RcsErrorCode::BadRelocEntry,
                 "relocation " + dec(index) + " targets SYMBOL " + dec(entry.target_index) +
                     " but the module has " + dec(symbol_count) + " symbols");
        }
        if (target_kind == static_cast<std::uint32_t>(RcsRelocTargetKind::Import) &&
            u64_of(entry.target_index) >= u64_of(import_count)) {
            fail(RcsErrorCode::BadRelocEntry,
                 "relocation " + dec(index) + " targets IMPORT " + dec(entry.target_index) +
                     " but the module has " + dec(import_count) + " imports");
        }
        entry.site_field = static_cast<RcsRelocSiteField>(site_field);
        entry.kind = static_cast<RcsRelocKind>(kind);
        entry.target_kind = static_cast<RcsRelocTargetKind>(target_kind);
    }
    return entries;
}

// ---------------------------------------------------------------------------
// RCSM1 module
// ---------------------------------------------------------------------------

Bytes encodeRcsModule(const RcsModule& module) {
    if (module.target_id > 4) {
        fail(RcsErrorCode::BadValue,
             "module target_id " + dec(module.target_id) + " is outside 0..4");
    }

    const Bytes& names =
        module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Names)];
    const Bytes& symbols =
        module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Symbols)];
    const Bytes& imports =
        module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Imports)];
    const Bytes& relocs =
        module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Relocs)];

    if (symbols.size() % kRcsSymbolEntrySize != 0) {
        fail(RcsErrorCode::BadSymbolEntry,
             "SYMBOLS payload size " + dec(symbols.size()) + " is not a multiple of " +
                 dec(kRcsSymbolEntrySize));
    }
    if (relocs.size() % kRcsRelocEntrySize != 0) {
        fail(RcsErrorCode::BadRelocEntry,
             "RELOCS payload size " + dec(relocs.size()) + " is not a multiple of " +
                 dec(kRcsRelocEntrySize));
    }
    if (imports.size() % kRcsImportEntrySize != 0) {
        fail(RcsErrorCode::BadImportEntry,
             "IMPORTS payload size " + dec(imports.size()) + " is not a multiple of " +
                 dec(kRcsImportEntrySize));
    }

    const std::size_t symbol_count = symbols.size() / kRcsSymbolEntrySize;
    const std::size_t reloc_count = relocs.size() / kRcsRelocEntrySize;
    const std::size_t import_count = imports.size() / kRcsImportEntrySize;
    if (u64_of(symbol_count) > 0xFFFFFFFFull) {
        fail(RcsErrorCode::BadSymbolEntry, "too many symbols for a module header");
    }
    if (u64_of(reloc_count) > 0xFFFFFFFFull) {
        fail(RcsErrorCode::BadRelocEntry, "too many relocations for a module header");
    }

    // Structural validation of the three record tables before anything is
    // written.  This also enforces name ranges against NAMES and reloc target
    // indices against the derived symbol/import counts.
    decodeRcsSymbolTable(symbols.data(), symbols.size(), symbol_count, names.size());
    decodeRcsImportTable(imports.data(), imports.size(), names.size());
    decodeRcsRelocTable(relocs.data(), relocs.size(), reloc_count, symbol_count,
                        import_count);

    RcsModuleHeader header;
    header.magic = kRcsModuleMagic;
    header.format_version = kRcsModuleFormatVersion;
    header.target_id = module.target_id;
    header.module_id = module.module_id;
    header.flags = module.flags;
    header.section_count = static_cast<std::uint32_t>(kRcsModuleSectionCount);
    header.header_size = static_cast<std::uint32_t>(kRcsModuleHeaderSize);
    header.init_rank = module.init_rank;
    header.symbol_count = static_cast<std::uint32_t>(symbol_count);
    header.reloc_count = static_cast<std::uint32_t>(reloc_count);
    header.checksum = 0; // patched after the blob is assembled
    header.isa_version = module.isa_version;
    header.reserved2 = 0;

    std::array<RcsSectionEntry, kRcsModuleSectionCount> table{};
    std::uint64_t cursor = kRcsModuleSectionPayloadStart;
    for (std::size_t index = 0; index < kRcsModuleSectionCount; ++index) {
        cursor = align8(cursor);
        table[index].id = static_cast<std::uint16_t>(index + 1);
        table[index].flags = module.section_flags[index];
        table[index].offset = cursor;
        table[index].size = u64_of(module.sections[index].size());
        table[index].hash = fnv1a64(module.sections[index]);
        if (table[index].size > std::numeric_limits<std::uint64_t>::max() - cursor) {
            fail(RcsErrorCode::BadValue, "module section sizes overflow");
        }
        cursor += table[index].size;
    }
    header.module_size = cursor;

    if (cursor > u64_of(std::numeric_limits<std::size_t>::max())) {
        fail(RcsErrorCode::BadValue, "module is too large for this host");
    }
    Bytes out;
    out.reserve(static_cast<std::size_t>(cursor));
    append_module_header(out, header);
    for (const RcsSectionEntry& entry : table) {
        append_section_entry(out, entry);
    }
    for (std::size_t index = 0; index < kRcsModuleSectionCount; ++index) {
        const std::size_t offset = static_cast<std::size_t>(table[index].offset);
        if (offset < out.size() || offset > out.size() + 7) {
            fail(RcsErrorCode::BadValue, "internal error: module section layout is not contiguous");
        }
        append_zeros(out, offset - out.size());
        append_bytes(out, module.sections[index]);
    }
    if (u64_of(out.size()) != cursor) {
        fail(RcsErrorCode::BadValue, "internal error: module size mismatch");
    }

    // The checksum field is zero in the assembled header, so hashing the whole
    // blob now is the "checksum field zeroed" definition.
    const std::uint64_t checksum = fnv1a64(out);
    write_u64_at(out, kRcsModuleChecksumOffset, checksum);
    return out;
}

RcsModuleImage decodeRcsModule(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr && size != 0) {
        fail(RcsErrorCode::Truncated, "module data pointer is null");
    }
    if (size < kRcsModuleHeaderSize) {
        fail(RcsErrorCode::Truncated,
             "module blob is " + dec(size) + " bytes; the header needs " +
                 dec(kRcsModuleHeaderSize));
    }
    Reader header_reader(data, kRcsModuleHeaderSize);
    RcsModuleHeader header = read_module_header(header_reader);
    if (header_reader.failed()) {
        fail(RcsErrorCode::Truncated, "module header is truncated");
    }
    if (header.magic != kRcsModuleMagic) {
        fail(RcsErrorCode::BadModuleMagic,
             "module magic is not the 4-byte RCSM marker");
    }
    if (header.format_version != kRcsModuleFormatVersion) {
        fail(RcsErrorCode::BadModuleVersion,
             "module format_version " + dec(header.format_version) + " (expected " +
                 dec(kRcsModuleFormatVersion) + ")");
    }
    if (header.header_size != kRcsModuleHeaderSize) {
        fail(RcsErrorCode::BadModuleHeaderSize,
             "module header_size " + dec(header.header_size) + " (expected " +
                 dec(kRcsModuleHeaderSize) + ")");
    }
    if (header.section_count != kRcsModuleSectionCount) {
        fail(RcsErrorCode::BadModuleSectionCount,
             "module section_count " + dec(header.section_count) + " (expected " +
                 dec(kRcsModuleSectionCount) + ")");
    }
    if (header.target_id > 4) {
        fail(RcsErrorCode::BadValue,
             "module target_id " + dec(header.target_id) + " is outside 0..4");
    }
    if (header.module_size > u64_of(size)) {
        fail(RcsErrorCode::Truncated,
             "module blob is " + dec(size) + " bytes but the header declares module_size " +
                 dec(header.module_size));
    }
    if (header.module_size < u64_of(size)) {
        fail(RcsErrorCode::BadModuleSize,
             "module blob has " + dec(u64_of(size) - header.module_size) +
                 " trailing bytes after module_size " + dec(header.module_size));
    }
    if (header.module_size < kRcsModuleSectionPayloadStart) {
        fail(RcsErrorCode::BadModuleSize,
             "module_size " + dec(header.module_size) +
                 " is smaller than the header plus the 9-entry section table");
    }

    const std::uint64_t computed =
        module_checksum(data, static_cast<std::size_t>(header.module_size));
    if (computed != header.checksum) {
        fail(RcsErrorCode::BadModuleChecksum,
             "module checksum mismatch: header " + hex(header.checksum) + ", computed " +
                 hex(computed));
    }

    Reader table_reader(data + kRcsModuleHeaderSize, kRcsModuleSectionTableSize);
    std::array<RcsSectionEntry, kRcsModuleSectionCount> table{};
    for (RcsSectionEntry& entry : table) {
        entry = read_section_entry(table_reader);
    }
    if (table_reader.failed()) {
        fail(RcsErrorCode::Truncated, "module section table is truncated");
    }
    for (std::size_t index = 0; index < table.size(); ++index) {
        if (table[index].id != static_cast<std::uint16_t>(index + 1)) {
            fail(RcsErrorCode::BadModuleSectionOrder,
                 "module section table entry " + dec(index) + " has id " +
                     dec(table[index].id) + " (expected " + dec(index + 1) + ")");
        }
    }
    for (std::size_t index = 0; index < table.size(); ++index) {
        const RcsSectionEntry& entry = table[index];
        if (entry.offset < kRcsModuleSectionPayloadStart) {
            fail(RcsErrorCode::BadModuleLayout,
                 "module section " + dec(entry.id) + " offset " + hex(entry.offset) +
                     " is inside the module header/section table");
        }
        if (entry.offset % 8 != 0) {
            fail(RcsErrorCode::BadModuleLayout,
                 "module section " + dec(entry.id) + " offset " + hex(entry.offset) +
                     " is not 8-byte aligned");
        }
        if (!fits(entry.offset, entry.size, header.module_size)) {
            fail(RcsErrorCode::BadModuleLayout,
                 "module section " + dec(entry.id) + " [" + hex(entry.offset) + ", +" +
                     dec(entry.size) + ") lies outside module_size " +
                     hex(header.module_size));
        }
        for (std::size_t other = 0; other < index; ++other) {
            if (intervals_overlap(entry.offset, entry.size, table[other].offset,
                                  table[other].size)) {
                fail(RcsErrorCode::BadModuleLayout,
                     "module sections " + dec(entry.id) + " and " + dec(table[other].id) +
                         " overlap");
            }
        }
    }
    for (const RcsSectionEntry& entry : table) {
        const std::uint64_t hash =
            fnv1a64(data + static_cast<std::size_t>(entry.offset),
                    static_cast<std::size_t>(entry.size));
        if (hash != entry.hash) {
            fail(RcsErrorCode::BadModuleSectionHash,
                 "module section " + dec(entry.id) + " hash mismatch: table " +
                     hex(entry.hash) + ", computed " + hex(hash));
        }
    }

    std::array<Bytes, kRcsModuleSectionCount> sections;
    for (std::size_t index = 0; index < table.size(); ++index) {
        if (table[index].size != 0) {
            const std::size_t offset = static_cast<std::size_t>(table[index].offset);
            const std::size_t length = static_cast<std::size_t>(table[index].size);
            sections[index].assign(data + offset, data + offset + length);
        }
    }

    const Bytes& names = sections[rcsModuleSectionIndex(RcsModuleSectionId::Names)];
    const Bytes& symbols = sections[rcsModuleSectionIndex(RcsModuleSectionId::Symbols)];
    const Bytes& imports = sections[rcsModuleSectionIndex(RcsModuleSectionId::Imports)];
    const Bytes& relocs = sections[rcsModuleSectionIndex(RcsModuleSectionId::Relocs)];

    if (symbols.size() % kRcsSymbolEntrySize != 0) {
        fail(RcsErrorCode::BadSymbolEntry,
             "SYMBOLS payload size " + dec(symbols.size()) + " is not a multiple of " +
                 dec(kRcsSymbolEntrySize));
    }
    if (relocs.size() % kRcsRelocEntrySize != 0) {
        fail(RcsErrorCode::BadRelocEntry,
             "RELOCS payload size " + dec(relocs.size()) + " is not a multiple of " +
                 dec(kRcsRelocEntrySize));
    }
    if (imports.size() % kRcsImportEntrySize != 0) {
        fail(RcsErrorCode::BadImportEntry,
             "IMPORTS payload size " + dec(imports.size()) + " is not a multiple of " +
                 dec(kRcsImportEntrySize));
    }
    const std::size_t symbol_count = symbols.size() / kRcsSymbolEntrySize;
    const std::size_t reloc_count = relocs.size() / kRcsRelocEntrySize;
    const std::size_t import_count = imports.size() / kRcsImportEntrySize;
    if (u64_of(symbol_count) != u64_of(header.symbol_count)) {
        fail(RcsErrorCode::BadModuleConsistency,
             "module header symbol_count " + dec(header.symbol_count) +
                 " does not match the SYMBOLS table (" + dec(symbol_count) + " entries)");
    }
    if (u64_of(reloc_count) != u64_of(header.reloc_count)) {
        fail(RcsErrorCode::BadModuleConsistency,
             "module header reloc_count " + dec(header.reloc_count) +
                 " does not match the RELOCS table (" + dec(reloc_count) + " entries)");
    }

    decodeRcsSymbolTable(symbols.data(), symbols.size(), symbol_count, names.size());
    decodeRcsImportTable(imports.data(), imports.size(), names.size());
    decodeRcsRelocTable(relocs.data(), relocs.size(), reloc_count, symbol_count,
                        import_count);

    RcsModuleImage image;
    image.header = header;
    image.section_table = table;
    image.sections = std::move(sections);
    return image;
}

// ---------------------------------------------------------------------------
// RCS1 container
// ---------------------------------------------------------------------------

Bytes encodeRcsContainer(const RcsContainerSpec& container) {
    if (container.isa_version != kRcsIsaVersion) {
        fail(RcsErrorCode::BadIsaVersion,
             "container isa_version " + hex(container.isa_version) + " (expected " +
                 hex(kRcsIsaVersion) + ")");
    }
    if (u64_of(container.modules.size()) > 0xFFFFFFFFull) {
        fail(RcsErrorCode::BadModuleEntry, "too many modules for a container");
    }

    const Bytes manifest_payload = encode_manifest(container.manifest);
    const Bytes targets_payload = encode_targets(container.targets);

    struct BuiltModule {
        Bytes blob;
        RcsModuleEntry entry;
    };
    std::vector<BuiltModule> built;
    built.reserve(container.modules.size());
    std::unordered_set<std::uint32_t> ids;
    std::uint64_t cursor =
        4ull + static_cast<std::uint64_t>(container.modules.size()) * kRcsModuleEntrySize;
    for (const RcsModule& module : container.modules) {
        if (module.isa_version != container.isa_version) {
            fail(RcsErrorCode::BadIsaVersion,
                 "module " + dec(module.module_id) + " isa_version " +
                     hex(module.isa_version) + " does not match the container isa_version " +
                     hex(container.isa_version));
        }
        if (!ids.insert(module.module_id).second) {
            fail(RcsErrorCode::DuplicateModuleId,
                 "duplicate module_id " + dec(module.module_id) + " in the container");
        }
        Bytes blob = encodeRcsModule(module);
        RcsModuleEntry entry;
        entry.module_id = module.module_id;
        entry.target_id = module.target_id;
        entry.codec = kRcsCodecNone;
        cursor = align8(cursor);
        entry.offset = cursor;
        entry.stored_size = u64_of(blob.size());
        entry.raw_size = entry.stored_size;
        entry.checksum = read_u64_at(blob, kRcsModuleChecksumOffset);
        entry.symbol_count = static_cast<std::uint32_t>(
            module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Symbols)].size() /
            kRcsSymbolEntrySize);
        entry.reloc_count = static_cast<std::uint32_t>(
            module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Relocs)].size() /
            kRcsRelocEntrySize);
        entry.init_rank = module.init_rank;
        entry.flags = module.flags;
        if (entry.stored_size > std::numeric_limits<std::uint64_t>::max() - cursor) {
            fail(RcsErrorCode::BadModuleEntry, "module blob sizes overflow");
        }
        cursor += entry.stored_size;
        built.push_back(BuiltModule{std::move(blob), entry});
    }

    Bytes modules_payload;
    append_u32(modules_payload, static_cast<std::uint32_t>(built.size()));
    for (const BuiltModule& module : built) {
        append_module_entry(modules_payload, module.entry);
    }
    for (const BuiltModule& module : built) {
        const std::size_t offset = static_cast<std::size_t>(module.entry.offset);
        if (offset < modules_payload.size()) {
            fail(RcsErrorCode::BadValue, "internal error: MODULES layout overlap");
        }
        append_zeros(modules_payload, offset - modules_payload.size());
        append_bytes(modules_payload, module.blob);
    }

    std::array<Bytes, kRcsSectionCount> payloads;
    payloads[0] = std::move(modules_payload);
    payloads[1] = manifest_payload;
    payloads[2] = targets_payload;
    payloads[3] = container.extinfo;
    payloads[4] = container.embed;
    payloads[5] = container.debug;

    std::array<RcsSectionEntry, kRcsSectionCount> table{};
    std::uint64_t file_cursor = kRcsSectionPayloadStart;
    for (std::size_t index = 0; index < table.size(); ++index) {
        file_cursor = align8(file_cursor);
        table[index].id = static_cast<std::uint16_t>(index + 1);
        table[index].flags = container.section_flags[index];
        table[index].offset = file_cursor;
        table[index].size = u64_of(payloads[index].size());
        table[index].hash = fnv1a64(payloads[index]);
        if (table[index].size > std::numeric_limits<std::uint64_t>::max() - file_cursor) {
            fail(RcsErrorCode::BadValue, "container section sizes overflow");
        }
        file_cursor += table[index].size;
    }

    RcsHeader header;
    header.magic = kRcsMagic;
    header.format_version = kRcsFormatVersion;
    header.kind = kRcsKind;
    header.abi_major = container.abi_major;
    header.abi_minor = container.abi_minor;
    header.flags = container.flags;
    header.header_size = static_cast<std::uint32_t>(kRcsHeaderSize);
    header.section_count = static_cast<std::uint32_t>(kRcsSectionCount);
    header.reserved = 0;
    header.file_size = file_cursor;
    header.fingerprint = container.fingerprint;
    header.compiler_version = container.compiler_version;
    header.isa_version = container.isa_version;
    header.reserved3 = 0;

    if (file_cursor > u64_of(std::numeric_limits<std::size_t>::max())) {
        fail(RcsErrorCode::BadValue, "container is too large for this host");
    }
    Bytes out;
    out.reserve(static_cast<std::size_t>(file_cursor));
    append_rcs_header(out, header);
    for (const RcsSectionEntry& entry : table) {
        append_section_entry(out, entry);
    }
    for (std::size_t index = 0; index < table.size(); ++index) {
        const std::size_t offset = static_cast<std::size_t>(table[index].offset);
        if (offset < out.size() || offset > out.size() + 7) {
            fail(RcsErrorCode::BadValue, "internal error: container section layout is not contiguous");
        }
        append_zeros(out, offset - out.size());
        append_bytes(out, payloads[index]);
    }
    if (u64_of(out.size()) != file_cursor) {
        fail(RcsErrorCode::BadValue, "internal error: container size mismatch");
    }
    return out;
}

RcsContainerImage decodeRcsContainer(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr && size != 0) {
        fail(RcsErrorCode::Truncated, "container data pointer is null");
    }
    if (size < kRcsHeaderSize) {
        fail(RcsErrorCode::Truncated,
             "container is " + dec(size) + " bytes; the header needs " +
                 dec(kRcsHeaderSize));
    }
    Reader header_reader(data, kRcsHeaderSize);
    RcsHeader header = read_rcs_header(header_reader);
    if (header_reader.failed()) {
        fail(RcsErrorCode::Truncated, "container header is truncated");
    }
    if (header.magic != kRcsMagic) {
        fail(RcsErrorCode::BadMagic, "container magic is not RCS1");
    }
    if (header.format_version != kRcsFormatVersion) {
        fail(RcsErrorCode::BadVersion,
             "container format_version " + dec(header.format_version) + " (expected " +
                 dec(kRcsFormatVersion) + ")");
    }
    if (header.kind != kRcsKind) {
        fail(RcsErrorCode::BadKind, "container kind " + dec(header.kind) + " (expected " +
                                        dec(kRcsKind) + ")");
    }
    if (header.header_size != kRcsHeaderSize) {
        fail(RcsErrorCode::BadHeaderSize,
             "container header_size " + dec(header.header_size) + " (expected " +
                 dec(kRcsHeaderSize) + ")");
    }
    if (header.section_count != kRcsSectionCount) {
        fail(RcsErrorCode::BadSectionCount,
             "container section_count " + dec(header.section_count) + " (expected " +
                 dec(kRcsSectionCount) + ")");
    }
    if (header.isa_version != kRcsIsaVersion) {
        fail(RcsErrorCode::BadIsaVersion,
             "container isa_version " + hex(header.isa_version) + " (expected " +
                 hex(kRcsIsaVersion) + ")");
    }
    if (header.file_size > u64_of(size)) {
        fail(RcsErrorCode::Truncated,
             "container is " + dec(size) + " bytes but the header declares file_size " +
                 dec(header.file_size));
    }
    if (header.file_size < u64_of(size)) {
        fail(RcsErrorCode::BadFileSize,
             "container has " + dec(u64_of(size) - header.file_size) +
                 " trailing bytes after file_size " + dec(header.file_size));
    }
    if (header.file_size < kRcsSectionPayloadStart) {
        fail(RcsErrorCode::BadFileSize,
             "file_size " + dec(header.file_size) +
                 " is smaller than the header plus the 6-entry section table");
    }

    Reader table_reader(data + kRcsHeaderSize, kRcsSectionTableSize);
    std::array<RcsSectionEntry, kRcsSectionCount> table{};
    for (RcsSectionEntry& entry : table) {
        entry = read_section_entry(table_reader);
    }
    if (table_reader.failed()) {
        fail(RcsErrorCode::Truncated, "container section table is truncated");
    }
    for (std::size_t index = 0; index < table.size(); ++index) {
        if (table[index].id != static_cast<std::uint16_t>(index + 1)) {
            fail(RcsErrorCode::BadSectionOrder,
                 "container section table entry " + dec(index) + " has id " +
                     dec(table[index].id) + " (expected " + dec(index + 1) + ")");
        }
    }
    for (std::size_t index = 0; index < table.size(); ++index) {
        const RcsSectionEntry& entry = table[index];
        if (entry.offset < kRcsSectionPayloadStart) {
            fail(RcsErrorCode::BadSectionLayout,
                 "section " + dec(entry.id) + " offset " + hex(entry.offset) +
                     " is inside the header/section table");
        }
        if (!fits(entry.offset, entry.size, header.file_size)) {
            fail(RcsErrorCode::BadSectionLayout,
                 "section " + dec(entry.id) + " [" + hex(entry.offset) + ", +" +
                     dec(entry.size) + ") lies outside file_size " +
                     hex(header.file_size));
        }
        for (std::size_t other = 0; other < index; ++other) {
            if (intervals_overlap(entry.offset, entry.size, table[other].offset,
                                  table[other].size)) {
                fail(RcsErrorCode::BadSectionLayout,
                     "sections " + dec(entry.id) + " and " + dec(table[other].id) +
                         " overlap");
            }
        }
    }

    // Required sections must have a payload (D39 3.1).  A zero-size optional
    // section is the representation of an absent optional section.
    if (table[rcsSectionIndex(RcsSectionId::Modules)].size < 4) {
        fail(RcsErrorCode::MissingSection,
             "MODULES is required and must at least contain module_count");
    }
    if (table[rcsSectionIndex(RcsSectionId::Manifest)].size < kRcsManifestSize) {
        fail(RcsErrorCode::MissingSection,
             "MANIFEST is required and must at least contain manifest_version/link_flags/"
             "dependency_count");
    }
    if (table[rcsSectionIndex(RcsSectionId::Targets)].size < 4) {
        fail(RcsErrorCode::MissingSection,
             "TARGETS is required and must at least contain target_count");
    }

    for (const RcsSectionEntry& entry : table) {
        const std::uint64_t hash =
            fnv1a64(data + static_cast<std::size_t>(entry.offset),
                    static_cast<std::size_t>(entry.size));
        if (hash != entry.hash) {
            fail(RcsErrorCode::BadSectionHash,
                 "section " + dec(entry.id) + " hash mismatch: table " + hex(entry.hash) +
                     ", computed " + hex(hash));
        }
    }

    std::array<Bytes, kRcsSectionCount> payloads;
    for (std::size_t index = 0; index < table.size(); ++index) {
        if (table[index].size != 0) {
            const std::size_t offset = static_cast<std::size_t>(table[index].offset);
            const std::size_t length = static_cast<std::size_t>(table[index].size);
            payloads[index].assign(data + offset, data + offset + length);
        }
    }

    RcsContainerImage image;
    image.header = header;
    image.section_table = table;
    image.manifest = decode_manifest(
        payloads[rcsSectionIndex(RcsSectionId::Manifest)].data(),
        payloads[rcsSectionIndex(RcsSectionId::Manifest)].size());
    image.targets = decode_targets(
        payloads[rcsSectionIndex(RcsSectionId::Targets)].data(),
        payloads[rcsSectionIndex(RcsSectionId::Targets)].size());

    ModulesPayloadData modules = decode_modules_payload(
        payloads[rcsSectionIndex(RcsSectionId::Modules)].data(),
        payloads[rcsSectionIndex(RcsSectionId::Modules)].size());
    image.modules.resize(modules.entries.size());
    for (std::size_t index = 0; index < modules.entries.size(); ++index) {
        RcsContainerModule& module = image.modules[index];
        module.entry = modules.entries[index];
        module.blob = std::move(modules.blobs[index]);
        if (module.entry.codec != kRcsCodecNone) {
            // codec 1/2: structural checks only; decompression/checksum
            // verification belongs to the loader.
            continue;
        }
        const RcsModuleImage decoded = decodeRcsModule(module.blob);
        if (decoded.header.isa_version != header.isa_version) {
            fail(RcsErrorCode::BadIsaVersion,
                 "module " + dec(module.entry.module_id) + " isa_version " +
                     hex(decoded.header.isa_version) +
                     " does not match the container isa_version " +
                     hex(header.isa_version));
        }
        if (module.entry.raw_size != decoded.header.module_size) {
            fail(RcsErrorCode::BadModuleSize,
                 "module " + dec(module.entry.module_id) + " ModuleEntry raw_size " +
                     dec(module.entry.raw_size) + " != RCSM1 module_size " +
                     dec(decoded.header.module_size));
        }
        if (module.entry.checksum != decoded.header.checksum) {
            fail(RcsErrorCode::BadModuleEntryChecksum,
                 "module " + dec(module.entry.module_id) + " ModuleEntry checksum " +
                     hex(module.entry.checksum) + " != RCSM1 checksum " +
                     hex(decoded.header.checksum));
        }
        if (module.entry.module_id != decoded.header.module_id ||
            module.entry.target_id != decoded.header.target_id ||
            module.entry.symbol_count != decoded.header.symbol_count ||
            module.entry.reloc_count != decoded.header.reloc_count ||
            module.entry.init_rank != decoded.header.init_rank ||
            module.entry.flags != decoded.header.flags) {
            fail(RcsErrorCode::BadModuleConsistency,
                 "module " + dec(module.entry.module_id) +
                     " ModuleEntry metadata differs from the RCSM1 header");
        }
    }

    image.extinfo = std::move(payloads[rcsSectionIndex(RcsSectionId::ExtInfo)]);
    image.embed = std::move(payloads[rcsSectionIndex(RcsSectionId::Embed)]);
    image.debug = std::move(payloads[rcsSectionIndex(RcsSectionId::Debug)]);
    return image;
}

} // namespace rc::format
