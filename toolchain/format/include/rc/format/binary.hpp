#ifndef RC_FORMAT_BINARY_HPP
#define RC_FORMAT_BINARY_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace rc::format {

using Bytes = std::vector<std::uint8_t>;

inline void append_u8(Bytes& out, std::uint8_t value) {
    out.push_back(value);
}

inline void append_u16(Bytes& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
}

inline void append_u32(Bytes& out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
    }
}

inline void append_u64(Bytes& out, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
    }
}

inline void append_f64(Bytes& out, double value) {
    std::uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "double is not 64-bit");
    std::memcpy(&bits, &value, sizeof(bits));
    append_u64(out, bits);
}

// LEB128, at most 10 bytes (64 bits). Values above the representable range
// are rejected by the reader.
inline void append_varuint(Bytes& out, std::uint64_t value) {
    do {
        std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7Fu);
        value >>= 7;
        if (value != 0) byte |= 0x80u;
        out.push_back(byte);
    } while (value != 0);
}

inline void append_bytes(Bytes& out, const std::uint8_t* data, std::size_t size) {
    if (size == 0) return;
    out.insert(out.end(), data, data + size);
}

inline void append_bytes(Bytes& out, const Bytes& data) {
    append_bytes(out, data.data(), data.size());
}

inline void append_string(Bytes& out, const std::string& value) {
    append_varuint(out, value.size());
    append_bytes(out, reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
}

inline void append_zeros(Bytes& out, std::size_t count) {
    out.insert(out.end(), count, 0);
}

inline void align_up(Bytes& out, std::size_t alignment, std::uint8_t fill = 0) {
    if (alignment == 0) return;
    const std::size_t remainder = out.size() % alignment;
    if (remainder != 0) out.insert(out.end(), alignment - remainder, fill);
}

inline void write_u32_at(Bytes& out, std::size_t offset, std::uint32_t value) {
    if (offset + 4 > out.size()) return;
    for (int shift = 0; shift < 32; shift += 8) {
        out[offset + static_cast<std::size_t>(shift / 8)] =
            static_cast<std::uint8_t>((value >> shift) & 0xFFu);
    }
}

inline std::uint64_t fnv1a64(const std::uint8_t* data, std::size_t size) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

inline std::uint64_t fnv1a64(const Bytes& data) {
    return fnv1a64(data.data(), data.size());
}

class Reader {
public:
    Reader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

    explicit Reader(const Bytes& data) : Reader(data.data(), data.size()) {}

    bool ok() const { return failed_ == false; }
    bool failed() const { return failed_; }
    std::size_t position() const { return position_; }
    std::size_t size() const { return size_; }
    std::size_t remaining() const { return position_ <= size_ ? size_ - position_ : 0; }

    std::uint8_t u8() {
        if (!require(1)) return 0;
        return data_[position_++];
    }

    std::uint16_t u16() {
        if (!require(2)) return 0;
        const std::uint16_t value = static_cast<std::uint16_t>(data_[position_]) |
                                    (static_cast<std::uint16_t>(data_[position_ + 1]) << 8);
        position_ += 2;
        return value;
    }

    std::uint32_t u32() {
        if (!require(4)) return 0;
        std::uint32_t value = 0;
        for (int shift = 0; shift < 32; shift += 8) {
            value |= static_cast<std::uint32_t>(data_[position_++]) << shift;
        }
        return value;
    }

    std::uint64_t u64() {
        if (!require(8)) return 0;
        std::uint64_t value = 0;
        for (int shift = 0; shift < 64; shift += 8) {
            value |= static_cast<std::uint64_t>(data_[position_++]) << shift;
        }
        return value;
    }

    double f64() {
        const std::uint64_t bits = u64();
        if (failed_) return 0.0;
        double value = 0.0;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    std::uint64_t varuint() {
        std::uint64_t value = 0;
        for (int index = 0; index < 10; ++index) {
            if (!require(1)) return 0;
            const std::uint8_t byte = data_[position_++];
            value |= static_cast<std::uint64_t>(byte & 0x7Fu) << (index * 7);
            if ((byte & 0x80u) == 0) {
                if (index == 9 && (byte & 0x7Fu) > 1) {
                    fail();
                    return 0;
                }
                return value;
            }
        }
        fail();
        return 0;
    }

    bool bytes(std::size_t count, Bytes& out) {
        if (!require(count)) return false;
        out.assign(data_ + position_, data_ + position_ + count);
        position_ += count;
        return true;
    }

    bool skip(std::size_t count) {
        if (!require(count)) return false;
        position_ += count;
        return true;
    }

    bool align(std::size_t alignment) {
        if (alignment == 0) return true;
        const std::size_t remainder = position_ % alignment;
        const std::size_t padding = remainder == 0 ? 0 : alignment - remainder;
        return skip(padding);
    }

    void fail() { failed_ = true; }

private:
    bool require(std::size_t count) {
        if (failed_ || count > size_ - position_) {
            failed_ = true;
            return false;
        }
        return true;
    }

    const std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t position_ = 0;
    bool failed_ = false;
};

} // namespace rc::format

#endif
