#ifndef RC_FORMAT_RCS_HPP
#define RC_FORMAT_RCS_HPP

// RCS1 container / RCSM1 module reader and writer.
//
// This implements D39 (archive/design-2026-12-16/D39-RCS-L模块与链接.md)
// sections 2-7.  It is a format layer only: no target selection, no linking,
// no JIT, and no decompression.  All integers are little-endian and are
// written/read field by field (never via struct layout/padding).
//
// D39 does not spell out every byte of the format.  The choices made here are
// listed below so that no behaviour is invented silently.  They are also
// reported to the integrator.
//
// 1. Module magic.  D39 7.1 says `magic[4] = "RCSM1"` but "RCSM1" is five
//    bytes.  The field is four bytes, so the blob stores "RCSM"; the "1"
//    suffix is carried by format_version (the same convention as RCS1).
// 2. Module section table.  D39 7 defines the module header (64 bytes,
//    section_count = 9) and nine module sections, but no table that locates
//    them.  This format mirrors the container table of D39 3: nine 28-byte
//    SectionEntry records immediately follow the 64-byte module header
//    (table ends at blob offset 316), module section offsets are relative to
//    the module blob start, each section has an FNV-1a-64 payload hash, and
//    module section payloads are 8-byte aligned.  All nine table entries are
//    always present in ID order 1..9; a section may have size 0.
// 3. Container section table.  D39 2 fixes section_count = 6, and D39 3 says
//    the table is 6 x 28 bytes.  All six entries are therefore always
//    present, in ID order 1..6.  Optional sections are represented by a
//    zero-size payload (the archived RCS1-fat rule was "empty section is
//    allowed but must have a table entry").  MODULES/MANIFEST/TARGETS must
//    have a non-empty, parseable payload.  DEBUG is entry 6 (last).
// 4. Container section offsets are absolute file offsets.  D39 does not state
//    a section alignment rule for the container, so the reader accepts any
//    non-overlapping, in-bounds offset; the writer emits 8-byte aligned
//    section starts.  Module blob offsets ARE 8-byte aligned (D39 4) and the
//    reader enforces that.  The writer also 8-byte aligns module sections
//    (a rule of the module layout above) and the reader enforces it.
// 5. Section hashes are FNV-1a-64 over the exact section payload.  This
//    includes empty optional sections (hash = FNV offset basis).
// 6. Module checksum.  D39 says it covers "the whole module blob" but the
//    checksum field lives inside that blob (offset 44..51 of the module
//    header).  It is defined here as FNV-1a-64 over the module blob with the
//    eight checksum bytes treated as zero.  ModuleEntry.checksum (in the
//    container) must equal the module header checksum.
// 7. isa_version.  D39 2 fixes it to 0x00010000; FORMATS.md 4.1 says 1.
//    This implementation follows D39.  A module's isa_version must equal the
//    container header's isa_version (D39 2).
// 8. Widths D39 leaves open: SymbolEntry/ImportEntry name_off and name_len
//    are u32 (entry sizes are 28 and 16 bytes; RelocEntry is 24 bytes).
//    MANIFEST uses u32 manifest_version, u32 link_flags, u32
//    dependency_count; TARGETS uses u32 target_count.
// 9. Numeric values D39 leaves open.  Symbol kind FUNC/TYPE/GLOBAL/CONST =
//    0/1/2/3; binding LOCAL/WEAK/GLOBAL = 0/1/2; reloc kind FUNC/TYPE/GLOBAL/
//    CONST/IMPORT = 0..4; reloc target_kind SYMBOL/IMPORT/ABSOLUTE = 0/1/2;
//    site_field a/b/aux = 0/1/2.  Import kind uses the same 0..3 mapping as
//    symbol kind.  These are the canonical C++ enum values in this header.
// 10. Table wrapping.  D39 7.3-7.5 defines the record fields but not how the
//     records are wrapped in SYMBOLS/IMPORTS/RELOCS.  This implementation
//     stores raw arrays: SYMBOLS holds header.symbol_count records, RELOCS
//     holds header.reloc_count records, and IMPORTS holds size/16 records
//     (there is no import_count field in the module header).  Name ranges
//     are validated against the module NAMES section size; name resolution
//     itself is left to the linker.
// 11. codec.  Writer emits codec 0 only.  Reader validates codec-0 module
//     blobs completely (entry checksums, RCSM1 header, section table,
//     hashes, symbol/import/reloc tables).  codec 1 (zstd) and 2 (lz4) are
//     accepted structurally but not decompressed or checksum-verified; that
//     needs the codec dependency and is left to the loader.  Codec > 2 is an
//     error.  UnsupportedCodec is reserved for a loader helper that cannot
//     decompress codec 1/2; this format layer never throws it.
// 12. Reserved header fields are written as zero and ignored by the reader.
//     fingerprint is opaque bytes (no fingerprint algorithm is defined in
//     D39); flags.bit0 (signature) is preserved but no signature block is
//     implemented.  TARGETS target_id must be 0..4 and unique.
// 13. Errors are exceptions, rc::format::RcsError, carrying a stable
//     RcsErrorCode value (values never change; new codes are appended).
//     The format layer's codes are not D29 err_id values; mapping them to
//     D29 categories is a loader/linker concern.
// 14. encodeRcsContainer always materializes all six section table entries;
//     it reserves 232 bytes (64-byte header + 6 x 28-byte table) before the
//     first section.  MODULES blob offsets are relative to the start of the
//     MODULES payload, as D39 4 requires.
// 15. MANIFEST dependency endpoints, module target selection, init order and
//     symbol resolution are recorded only.  These are linker/Runner work (D39
//     8-12) and are not validated beyond the structural rules above.
//
// Reading and writing a container:
//
//     RcsContainerSpec spec;
//     spec.abi_major = 1; spec.abi_minor = 0;
//     spec.manifest.dependencies.push_back({1, 2});
//     spec.targets.push_back({0, 8, 0, 0, 0, 0, 0});
//     RcsModule module; module.module_id = 1; module.target_id = 0;
//     module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Names)] = ...
//     module.sections[rcsModuleSectionIndex(RcsModuleSectionId::Symbols)] =
//         encodeRcsSymbolTable(symbols);
//     spec.modules.push_back(module);
//     Bytes image = encodeRcsContainer(spec);
//
//     RcsContainerImage parsed = decodeRcsContainer(image);
//     for (const RcsContainerModule& m : parsed.modules) {
//         if (m.entry.codec == 0) {
//             RcsModuleImage module = decodeRcsModule(m.blob);
//         }
//     }

#include "rc/format/binary.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace rc::format {

// ---------------------------------------------------------------------------
// Constants (all sizes are in bytes)
// ---------------------------------------------------------------------------

inline constexpr std::size_t kRcsHeaderSize = 64;
inline constexpr std::size_t kRcsSectionEntrySize = 28;
inline constexpr std::size_t kRcsSectionCount = 6;
inline constexpr std::size_t kRcsSectionTableSize = kRcsSectionEntrySize * kRcsSectionCount; // 168
inline constexpr std::size_t kRcsSectionPayloadStart = kRcsHeaderSize + kRcsSectionTableSize; // 232

inline constexpr std::uint16_t kRcsFormatVersion = 1;
inline constexpr std::uint16_t kRcsKind = 1;
inline constexpr std::uint32_t kRcsIsaVersion = 0x00010000u;
inline constexpr std::uint16_t kRcsCodecNone = 0;
inline constexpr std::uint16_t kRcsCodecZstd = 1;
inline constexpr std::uint16_t kRcsCodecLz4 = 2;

inline constexpr std::array<std::uint8_t, 4> kRcsMagic = {'R', 'C', 'S', '1'};

inline constexpr std::size_t kRcsModuleHeaderSize = 64;
inline constexpr std::size_t kRcsModuleSectionEntrySize = 28;
inline constexpr std::size_t kRcsModuleSectionCount = 9;
inline constexpr std::size_t kRcsModuleSectionTableSize =
    kRcsModuleSectionEntrySize * kRcsModuleSectionCount; // 252
inline constexpr std::size_t kRcsModuleSectionPayloadStart =
    kRcsModuleHeaderSize + kRcsModuleSectionTableSize; // 316
inline constexpr std::size_t kRcsModuleChecksumOffset = 44;

inline constexpr std::uint16_t kRcsModuleFormatVersion = 1;
inline constexpr std::array<std::uint8_t, 4> kRcsModuleMagic = {'R', 'C', 'S', 'M'};

inline constexpr std::size_t kRcsModuleEntrySize = 56;
inline constexpr std::size_t kRcsDependencyEntrySize = 8;
inline constexpr std::size_t kRcsTargetEntrySize = 24;
inline constexpr std::size_t kRcsManifestSize = 12; // three u32 header fields
inline constexpr std::size_t kRcsSymbolEntrySize = 28;
inline constexpr std::size_t kRcsImportEntrySize = 16;
inline constexpr std::size_t kRcsRelocEntrySize = 24;

inline constexpr std::size_t kRcsTargetCommon = 0;
inline constexpr std::size_t kRcsTargetCount = 5; // target ids 0..4

// ---------------------------------------------------------------------------
// Enumerations
// ---------------------------------------------------------------------------

enum class RcsSectionId : std::uint16_t {
    Modules = 0x01,
    Manifest = 0x02,
    Targets = 0x03,
    ExtInfo = 0x04,
    Embed = 0x05,
    Debug = 0x06,
};

enum class RcsModuleSectionId : std::uint16_t {
    Code = 0x01,
    Const = 0x02,
    Types = 0x03,
    Globals = 0x04,
    Names = 0x05,
    Symbols = 0x06,
    Imports = 0x07,
    Relocs = 0x08,
    Debug = 0x09,
};

// D39 7.3 does not assign numeric values; these are the canonical values (see
// the header comment).
enum class RcsSymbolKind : std::uint16_t {
    Func = 0,
    Type = 1,
    Global = 2,
    Const = 3,
};

enum class RcsSymbolBinding : std::uint16_t {
    Local = 0,
    Weak = 1,
    Global = 2,
};

enum class RcsImportKind : std::uint16_t {
    Func = 0,
    Type = 1,
    Global = 2,
    Const = 3,
};

enum class RcsRelocKind : std::uint16_t {
    Func = 0,
    Type = 1,
    Global = 2,
    Const = 3,
    Import = 4,
};

enum class RcsRelocTargetKind : std::uint32_t {
    Symbol = 0,
    Import = 1,
    Absolute = 2,
};

enum class RcsRelocSiteField : std::uint16_t {
    A = 0,
    B = 1,
    Aux = 2,
};

inline constexpr std::size_t rcsSectionIndex(RcsSectionId id) noexcept {
    return static_cast<std::size_t>(id) - 1;
}

inline constexpr std::size_t rcsModuleSectionIndex(RcsModuleSectionId id) noexcept {
    return static_cast<std::size_t>(id) - 1;
}

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

// Stable error codes.  Numeric values are part of the API and must not be
// renumbered.  These are format-layer codes, not D29 err_ids.
enum class RcsErrorCode : std::uint32_t {
    Ok = 0,
    Truncated = 1,
    BadMagic = 2,
    BadVersion = 3,
    BadKind = 4,
    BadHeaderSize = 5,
    BadFileSize = 6,
    BadSectionCount = 7,
    BadSectionOrder = 8,
    BadSectionLayout = 9,
    BadSectionHash = 10,
    MissingSection = 11,
    BadIsaVersion = 12,
    BadModuleEntry = 13,
    DuplicateModuleId = 14,
    BadCodec = 15,
    UnsupportedCodec = 16, // reserved for loader decompression helpers
    BadModuleMagic = 17,
    BadModuleVersion = 18,
    BadModuleHeaderSize = 19,
    BadModuleSectionCount = 20,
    BadModuleSectionOrder = 21,
    BadModuleLayout = 22,
    BadModuleSectionHash = 23,
    BadModuleChecksum = 24,
    BadModuleEntryChecksum = 25,
    BadModuleSize = 26,
    BadModuleConsistency = 27,
    BadManifestVersion = 28,
    BadManifest = 29,
    BadTargets = 30,
    BadTargetEntry = 31,
    BadSymbolEntry = 32,
    BadImportEntry = 33,
    BadRelocEntry = 34,
    BadNameRange = 35,
    BadValue = 36,
};

const char* rcsErrorCodeName(RcsErrorCode code) noexcept;

class RcsError : public std::runtime_error {
public:
    RcsError(RcsErrorCode code, const std::string& detail);

    RcsErrorCode code() const noexcept { return code_; }

private:
    RcsErrorCode code_;
};

// ---------------------------------------------------------------------------
// Wire structures
// ---------------------------------------------------------------------------

// D39 3: SectionEntry, 28 bytes.  Used by the container table and by the
// module section table (the layout is identical).
struct RcsSectionEntry {
    std::uint16_t id = 0;
    std::uint16_t flags = 0;
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
    std::uint64_t hash = 0;
};

// D39 2: RCS1 header, 64 bytes.
struct RcsHeader {
    std::array<std::uint8_t, 4> magic = kRcsMagic;
    std::uint16_t format_version = kRcsFormatVersion;
    std::uint16_t kind = kRcsKind;
    std::uint16_t abi_major = 0;
    std::uint16_t abi_minor = 0;
    std::uint32_t flags = 0;
    std::uint32_t header_size = static_cast<std::uint32_t>(kRcsHeaderSize);
    std::uint32_t section_count = static_cast<std::uint32_t>(kRcsSectionCount);
    std::uint32_t reserved = 0;
    std::uint64_t file_size = 0;
    std::array<std::uint8_t, 16> fingerprint{};
    std::uint32_t compiler_version = 0;
    std::uint32_t isa_version = kRcsIsaVersion;
    std::uint32_t reserved3 = 0;
};

// D39 4: ModuleEntry, 56 bytes.
struct RcsModuleEntry {
    std::uint32_t module_id = 0;
    std::uint16_t target_id = 0;
    std::uint16_t codec = 0;
    std::uint64_t offset = 0; // relative to the MODULES payload start
    std::uint64_t stored_size = 0;
    std::uint64_t raw_size = 0;
    std::uint64_t checksum = 0;
    std::uint32_t symbol_count = 0;
    std::uint32_t reloc_count = 0;
    std::uint32_t init_rank = 0;
    std::uint32_t flags = 0;
};

// D39 7.1: RCSM1 module header, 64 bytes.  magic is "RCSM" (see header note).
struct RcsModuleHeader {
    std::array<std::uint8_t, 4> magic = kRcsModuleMagic;
    std::uint16_t format_version = kRcsModuleFormatVersion;
    std::uint16_t target_id = 0;
    std::uint32_t module_id = 0;
    std::uint32_t flags = 0;
    std::uint32_t section_count = static_cast<std::uint32_t>(kRcsModuleSectionCount);
    std::uint32_t header_size = static_cast<std::uint32_t>(kRcsModuleHeaderSize);
    std::uint64_t module_size = 0;
    std::uint32_t init_rank = 0;
    std::uint32_t symbol_count = 0;
    std::uint32_t reloc_count = 0;
    std::uint64_t checksum = 0;
    std::uint32_t isa_version = kRcsIsaVersion;
    std::uint64_t reserved2 = 0;
};

// D39 5.
struct RcsDependency {
    std::uint32_t from_module = 0;
    std::uint32_t to_module = 0;
};

struct RcsManifest {
    std::uint32_t manifest_version = 1;
    std::uint32_t link_flags = 0;
    std::vector<RcsDependency> dependencies;
};

// D39 6: TargetEntry, 24 bytes.
struct RcsTargetEntry {
    std::uint16_t target_id = 0;
    std::uint16_t pointer_size = 0;
    std::uint32_t os = 0;
    std::uint32_t arch = 0;
    std::uint32_t abi = 0;
    std::uint32_t feature_bits = 0;
    std::uint32_t reserved = 0;
};

// D39 7.3: SymbolEntry, 28 bytes.
struct RcsSymbolEntry {
    std::uint32_t name_off = 0;
    std::uint32_t name_len = 0;
    RcsSymbolKind kind = RcsSymbolKind::Func;
    RcsSymbolBinding binding = RcsSymbolBinding::Local;
    std::uint32_t type_id = 0;
    std::uint32_t def_section = 0;
    std::uint32_t def_offset = 0;
    std::uint32_t flags = 0;
};

// D39 7.4: ImportEntry, 16 bytes.
struct RcsImportEntry {
    std::uint32_t name_off = 0;
    std::uint32_t name_len = 0;
    RcsImportKind kind = RcsImportKind::Func;
    std::uint16_t flags = 0;
    std::uint32_t expected_type = 0;
};

// D39 7.5: RelocEntry, 24 bytes.
struct RcsRelocEntry {
    std::uint32_t site_func = 0;
    std::uint32_t site_pc = 0;
    RcsRelocSiteField site_field = RcsRelocSiteField::A;
    RcsRelocKind kind = RcsRelocKind::Func;
    RcsRelocTargetKind target_kind = RcsRelocTargetKind::Symbol;
    std::uint32_t target_index = 0;
    std::uint32_t addend = 0;
};

// ---------------------------------------------------------------------------
// Document objects (input to encoders)
// ---------------------------------------------------------------------------

// A module to be encoded.  symbol_count and reloc_count are derived from the
// SYMBOLS/RELOCS payload sizes; checksum/module_size are derived by the
// encoder.  `sections` is indexed by RcsModuleSectionId - 1.
struct RcsModule {
    std::uint16_t target_id = 0;
    std::uint32_t module_id = 0;
    std::uint32_t flags = 0;
    std::uint32_t init_rank = 0;
    std::uint32_t isa_version = kRcsIsaVersion;
    std::array<std::uint16_t, kRcsModuleSectionCount> section_flags{};
    std::array<Bytes, kRcsModuleSectionCount> sections{};
};

// A container to be encoded.  All six sections are written; an empty
// extinfo/embed/debug vector produces a zero-size section entry.
struct RcsContainerSpec {
    std::uint16_t abi_major = 0;
    std::uint16_t abi_minor = 0;
    std::uint32_t flags = 0;
    std::array<std::uint8_t, 16> fingerprint{};
    std::uint32_t compiler_version = 0;
    std::uint32_t isa_version = kRcsIsaVersion;
    RcsManifest manifest;
    std::vector<RcsTargetEntry> targets;
    std::vector<RcsModule> modules;
    Bytes extinfo;
    Bytes embed;
    Bytes debug;
    std::array<std::uint16_t, kRcsSectionCount> section_flags{};
};

// ---------------------------------------------------------------------------
// Parsed objects (output of decoders)
// ---------------------------------------------------------------------------

// A module whose sections are still stored payloads.
struct RcsModuleImage {
    RcsModuleHeader header;
    std::array<RcsSectionEntry, kRcsModuleSectionCount> section_table{};
    std::array<Bytes, kRcsModuleSectionCount> sections{};
};

struct RcsContainerModule {
    RcsModuleEntry entry;
    Bytes blob; // stored bytes; when codec == 0 this is an RCSM1 module blob
};

struct RcsContainerImage {
    RcsHeader header;
    std::array<RcsSectionEntry, kRcsSectionCount> section_table{};
    RcsManifest manifest;
    std::vector<RcsTargetEntry> targets;
    std::vector<RcsContainerModule> modules;
    Bytes extinfo;
    Bytes embed;
    Bytes debug;
};

// ---------------------------------------------------------------------------
// Low-level table helpers
// ---------------------------------------------------------------------------

// Throws BadNameRange unless [name_off, name_off + name_len) lies inside a
// NAMES section of names_size bytes.  A zero-length name at the end is valid.
void validateRcsNameRange(std::uint32_t name_off, std::uint32_t name_len,
                          std::size_t names_size);

// SYMBOLS payload = raw array of SymbolEntry records (D39 7.3).
Bytes encodeRcsSymbolTable(const std::vector<RcsSymbolEntry>& entries);
std::vector<RcsSymbolEntry> decodeRcsSymbolTable(const std::uint8_t* data,
                                                 std::size_t size,
                                                 std::size_t count,
                                                 std::size_t names_size);
inline std::vector<RcsSymbolEntry> decodeRcsSymbolTable(const Bytes& payload,
                                                        std::size_t count,
                                                        std::size_t names_size) {
    return decodeRcsSymbolTable(payload.data(), payload.size(), count, names_size);
}

// IMPORTS payload = raw array of ImportEntry records (D39 7.4); the count is
// payload size / 16 because the module header has no import_count field.
Bytes encodeRcsImportTable(const std::vector<RcsImportEntry>& entries);
std::vector<RcsImportEntry> decodeRcsImportTable(const std::uint8_t* data,
                                                 std::size_t size,
                                                 std::size_t names_size);
inline std::vector<RcsImportEntry> decodeRcsImportTable(const Bytes& payload,
                                                        std::size_t names_size) {
    return decodeRcsImportTable(payload.data(), payload.size(), names_size);
}

// RELOCS payload = raw array of RelocEntry records (D39 7.5).
Bytes encodeRcsRelocTable(const std::vector<RcsRelocEntry>& entries);
std::vector<RcsRelocEntry> decodeRcsRelocTable(const std::uint8_t* data,
                                               std::size_t size,
                                               std::size_t count,
                                               std::size_t symbol_count,
                                               std::size_t import_count);
inline std::vector<RcsRelocEntry> decodeRcsRelocTable(const Bytes& payload,
                                                      std::size_t count,
                                                      std::size_t symbol_count,
                                                      std::size_t import_count) {
    return decodeRcsRelocTable(payload.data(), payload.size(), count, symbol_count,
                               import_count);
}

// ---------------------------------------------------------------------------
// Module and container codecs
// ---------------------------------------------------------------------------

// Encodes an RCSM1 module blob.  Validates the header fields, the three
// record tables (including name ranges against NAMES and reloc target
// indices), derives module_size/symbol_count/reloc_count/checksum and fills
// the nine-entry section table.  Throws RcsError.
Bytes encodeRcsModule(const RcsModule& module);

// Fully validates and decodes an RCSM1 module blob.  Throws RcsError.
RcsModuleImage decodeRcsModule(const std::uint8_t* data, std::size_t size);
inline RcsModuleImage decodeRcsModule(const Bytes& data) {
    return decodeRcsModule(data.data(), data.size());
}

// Encodes a complete RCS1 container.  Module blobs are produced with
// encodeRcsModule (codec 0); codec 1/2 are not emitted.  Throws RcsError.
Bytes encodeRcsContainer(const RcsContainerSpec& container);

// Fully validates a complete RCS1 container (header, six-section table,
// hashes, MODULES/MANIFEST/TARGETS, and every codec-0 module blob) and
// decodes it.  codec 1/2 module blobs are returned stored but not verified.
// Throws RcsError.
RcsContainerImage decodeRcsContainer(const std::uint8_t* data, std::size_t size);
inline RcsContainerImage decodeRcsContainer(const Bytes& data) {
    return decodeRcsContainer(data.data(), data.size());
}

} // namespace rc::format

#endif
