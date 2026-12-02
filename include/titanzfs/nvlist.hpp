#pragma once

#include "titanzfs/types.hpp"
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <span>
#include <optional>

namespace titanzfs {

// ============================================================================
// ZFS Binary NVList Encoder / Decoder (for Vdev Label vdev_phys config)
// ============================================================================

inline constexpr uint8_t  NV_ENCODE_NATIVE     = 0;
inline constexpr uint8_t  NV_ENCODE_XDR        = 1;
inline constexpr uint8_t  NV_LITTLE_ENDIAN     = 1;
inline constexpr uint32_t NV_VERSION           = 0;
inline constexpr uint32_t NV_UNIQUE_NAME       = 1;

inline constexpr uint32_t NV_TYPE_UINT64       = 8;
inline constexpr uint32_t NV_TYPE_STRING       = 9;
inline constexpr uint32_t NV_TYPE_NVLIST       = 19;
inline constexpr uint32_t NV_TYPE_NVLIST_ARRAY = 20;

inline constexpr uint32_t NV_MAX_DEPTH         = 16;
inline constexpr uint32_t NV_MAX_PAIRS         = 4096;
inline constexpr uint32_t NV_MAX_ARRAY_ELEMS   = 1024;
inline constexpr uint32_t NV_MAX_STRING_LEN    = 65536;

class NvList {
public:
    struct Entry {
        uint32_t type{0};
        uint64_t u64Val{0};
        std::string strVal;
        std::shared_ptr<NvList> nvlVal;
        std::vector<NvList> nvlArrayVal;
    };

    void setUint64(const std::string& key, uint64_t val) {
        Entry e{};
        e.type = NV_TYPE_UINT64;
        e.u64Val = val;
        entries_[key] = std::move(e);
    }

    void setString(const std::string& key, std::string val) {
        Entry e{};
        e.type = NV_TYPE_STRING;
        e.strVal = std::move(val);
        entries_[key] = std::move(e);
    }

    void setNvList(const std::string& key, NvList val) {
        Entry e{};
        e.type = NV_TYPE_NVLIST;
        e.nvlVal = std::make_shared<NvList>(std::move(val));
        entries_[key] = std::move(e);
    }

    void setNvListArray(const std::string& key, std::vector<NvList> vals) {
        Entry e{};
        e.type = NV_TYPE_NVLIST_ARRAY;
        e.nvlArrayVal = std::move(vals);
        entries_[key] = std::move(e);
    }

    [[nodiscard]] bool has(const std::string& key) const {
        return entries_.contains(key);
    }

    [[nodiscard]] std::optional<uint64_t> getUint64(const std::string& key) const {
        auto it = entries_.find(key);
        if (it == entries_.end() || it->second.type != NV_TYPE_UINT64) return std::nullopt;
        return it->second.u64Val;
    }

    [[nodiscard]] std::optional<std::string> getString(const std::string& key) const {
        auto it = entries_.find(key);
        if (it == entries_.end() || it->second.type != NV_TYPE_STRING) return std::nullopt;
        return it->second.strVal;
    }

    [[nodiscard]] const NvList* getNvList(const std::string& key) const {
        auto it = entries_.find(key);
        if (it == entries_.end() || it->second.type != NV_TYPE_NVLIST || !it->second.nvlVal) return nullptr;
        return it->second.nvlVal.get();
    }

    [[nodiscard]] const std::vector<NvList>* getNvListArray(const std::string& key) const {
        auto it = entries_.find(key);
        if (it == entries_.end() || it->second.type != NV_TYPE_NVLIST_ARRAY) return nullptr;
        return &it->second.nvlArrayVal;
    }

    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }

    // Encode top-level NVList including 4-byte encoding header
    [[nodiscard]] std::vector<uint8_t> encode() const {
        std::vector<uint8_t> out;
        out.reserve(512);
        // 4-byte ZFS nvlist stream header
        out.push_back(NV_ENCODE_NATIVE);
        out.push_back(NV_LITTLE_ENDIAN);
        out.push_back(0);
        out.push_back(0);
        encodeBody(out);
        return out;
    }

    // Decode top-level NVList from raw bytes (ignoring trailing label padding)
    static bool decode(std::span<const uint8_t> buf, NvList& out) {
        out = NvList{};
        if (buf.size() < 20) return false; // 4B stream hdr + 8B nvl hdr + 8B terminator
        if (buf[0] != NV_ENCODE_NATIVE && buf[0] != NV_ENCODE_XDR) return false;
        if (buf[1] != NV_LITTLE_ENDIAN) return false;

        size_t cursor = 4;
        size_t totalPairsBudget = 16384;
        return decodeBody(buf, cursor, out, 0, totalPairsBudget);
    }

private:
    static void appendU32(std::vector<uint8_t>& out, uint32_t v) {
        const size_t off = out.size();
        out.resize(off + sizeof(v));
        std::memcpy(out.data() + off, &v, sizeof(v));
    }

    static void appendU64(std::vector<uint8_t>& out, uint64_t v) {
        const size_t off = out.size();
        out.resize(off + sizeof(v));
        std::memcpy(out.data() + off, &v, sizeof(v));
    }

    static void appendPaddedBytes(std::vector<uint8_t>& out, const void* data, size_t len) {
        const size_t padded = (len + 3ULL) & ~3ULL;
        const size_t off = out.size();
        out.resize(off + padded, 0);
        if (len > 0) {
            std::memcpy(out.data() + off, data, len);
        }
    }

    static bool readU32(std::span<const uint8_t> buf, size_t& cursor, uint32_t& out) {
        if (buf.size() - cursor < sizeof(uint32_t)) return false;
        std::memcpy(&out, buf.data() + cursor, sizeof(uint32_t));
        cursor += sizeof(uint32_t);
        return true;
    }

    static bool readU64(std::span<const uint8_t> buf, size_t& cursor, uint64_t& out) {
        if (buf.size() - cursor < sizeof(uint64_t)) return false;
        std::memcpy(&out, buf.data() + cursor, sizeof(uint64_t));
        cursor += sizeof(uint64_t);
        return true;
    }

    void encodeBody(std::vector<uint8_t>& out) const {
        appendU32(out, NV_VERSION);
        appendU32(out, NV_UNIQUE_NAME);

        for (const auto& [key, entry] : entries_) {
            const size_t pairStart = out.size();
            appendU32(out, 0); // encoded_size placeholder
            appendU32(out, 0); // decoded_size placeholder

            const uint32_t nameLen = static_cast<uint32_t>(key.size());
            appendU32(out, nameLen);
            appendU32(out, entry.type);

            uint32_t nelem = 1;
            if (entry.type == NV_TYPE_NVLIST_ARRAY) {
                nelem = static_cast<uint32_t>(entry.nvlArrayVal.size());
            }
            appendU32(out, nelem);
            appendPaddedBytes(out, key.data(), key.size());

            switch (entry.type) {
                case NV_TYPE_UINT64:
                    appendU64(out, entry.u64Val);
                    break;
                case NV_TYPE_STRING:
                    appendU32(out, static_cast<uint32_t>(entry.strVal.size()));
                    appendPaddedBytes(out, entry.strVal.data(), entry.strVal.size());
                    break;
                case NV_TYPE_NVLIST:
                    if (entry.nvlVal) {
                        entry.nvlVal->encodeBody(out);
                    } else {
                        NvList emptyNvl;
                        emptyNvl.encodeBody(out);
                    }
                    break;
                case NV_TYPE_NVLIST_ARRAY:
                    for (const auto& elem : entry.nvlArrayVal) {
                        elem.encodeBody(out);
                    }
                    break;
                default:
                    break;
            }

            const uint32_t encodedSize = static_cast<uint32_t>(out.size() - pairStart);
            std::memcpy(out.data() + pairStart, &encodedSize, sizeof(encodedSize));
            std::memcpy(out.data() + pairStart + 4, &encodedSize, sizeof(encodedSize));
        }

        // Pair list terminator: encoded_size = 0, decoded_size = 0
        appendU32(out, 0);
        appendU32(out, 0);
    }

    static bool decodeBody(std::span<const uint8_t> buf, size_t& cursor, NvList& out, uint32_t depth,
                           size_t& totalPairsBudget) {
        if (depth > NV_MAX_DEPTH) return false;
        uint32_t version = 0;
        uint32_t nvflag = 0;
        if (!readU32(buf, cursor, version) || !readU32(buf, cursor, nvflag)) return false;
        if (version != NV_VERSION) return false;

        uint32_t pairCount = 0;
        while (true) {
            const size_t pairStart = cursor;
            uint32_t encodedSize = 0;
            uint32_t decodedSize = 0;
            if (!readU32(buf, cursor, encodedSize) || !readU32(buf, cursor, decodedSize)) return false;
            if (encodedSize == 0 && decodedSize == 0) {
                return true; // Clean terminator
            }
            if (++pairCount > NV_MAX_PAIRS) return false;
            if (totalPairsBudget == 0) return false;
            --totalPairsBudget;
            if (encodedSize < 20 || encodedSize > buf.size() - pairStart) return false;
            const size_t pairEnd = pairStart + encodedSize;
            std::span<const uint8_t> pairBuf = buf.subspan(0, pairEnd);

            uint32_t nameLen = 0;
            uint32_t dataType = 0;
            uint32_t nelem = 0;
            if (!readU32(pairBuf, cursor, nameLen) ||
                !readU32(pairBuf, cursor, dataType) ||
                !readU32(pairBuf, cursor, nelem)) {
                return false;
            }
            if (nameLen > NV_MAX_STRING_LEN) return false;
            const size_t paddedNameLen = (static_cast<size_t>(nameLen) + 3ULL) & ~3ULL;
            if (paddedNameLen > pairEnd - cursor) return false;

            std::string key(reinterpret_cast<const char*>(pairBuf.data() + cursor), nameLen);
            cursor += paddedNameLen;

            switch (dataType) {
                case NV_TYPE_UINT64: {
                    uint64_t val = 0;
                    if (!readU64(pairBuf, cursor, val)) return false;
                    out.setUint64(key, val);
                    break;
                }
                case NV_TYPE_STRING: {
                    uint32_t strLen = 0;
                    if (!readU32(pairBuf, cursor, strLen) || strLen > NV_MAX_STRING_LEN) return false;
                    const size_t paddedStrLen = (static_cast<size_t>(strLen) + 3ULL) & ~3ULL;
                    if (paddedStrLen > pairEnd - cursor) return false;
                    std::string val(reinterpret_cast<const char*>(pairBuf.data() + cursor), strLen);
                    cursor += paddedStrLen;
                    out.setString(key, std::move(val));
                    break;
                }
                case NV_TYPE_NVLIST: {
                    NvList nested;
                    if (!decodeBody(pairBuf, cursor, nested, depth + 1, totalPairsBudget)) return false;
                    out.setNvList(key, std::move(nested));
                    break;
                }
                case NV_TYPE_NVLIST_ARRAY: {
                    if (nelem > NV_MAX_ARRAY_ELEMS) return false;
                    std::vector<NvList> arr;
                    arr.reserve(std::min<uint32_t>(nelem, 64u));
                    for (uint32_t i = 0; i < nelem; ++i) {
                        NvList elem;
                        if (!decodeBody(pairBuf, cursor, elem, depth + 1, totalPairsBudget)) return false;
                        arr.push_back(std::move(elem));
                    }
                    out.setNvListArray(key, std::move(arr));
                    break;
                }
                default:
                    // Skip unknown types safely to pairEnd
                    cursor = pairEnd;
                    break;
            }

            if (cursor > pairEnd) return false;
            cursor = pairEnd;
        }
    }

    std::map<std::string, Entry> entries_;
};

} // namespace titanzfs
