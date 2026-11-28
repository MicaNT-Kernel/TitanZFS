#pragma once

#include "titanzfs/types.hpp"
#include <cstring>

namespace titanzfs {

class Fletcher4 {
public:
    // Pure ISO C++23 Fletcher-4 Checksum Engine (4x 64-bit accumulators over 32-bit words)
    static Checksum256 Compute(std::span<const uint8_t> data) noexcept {
        uint64_t a = 0;
        uint64_t b = 0;
        uint64_t c = 0;
        uint64_t d = 0;

        const size_t wordCount = data.size() / sizeof(uint32_t);
        const uint8_t* ptr = data.data();

        for (size_t i = 0; i < wordCount; ++i) {
            uint32_t w = 0;
            std::memcpy(&w, ptr + (i * sizeof(uint32_t)), sizeof(uint32_t));
            a += w;
            b += a;
            c += b;
            d += c;
        }

        // Handle remaining tail bytes if not 4-byte aligned
        const size_t remainder = data.size() % sizeof(uint32_t);
        if (remainder > 0) {
            uint32_t tail = 0;
            const uint8_t* tailPtr = ptr + (wordCount * sizeof(uint32_t));
            for (size_t i = 0; i < remainder; ++i) {
                tail |= static_cast<uint32_t>(tailPtr[i]) << (i * 8);
            }
            a += tail;
            b += a;
            c += b;
            d += c;
        }

        Checksum256 cs;
        cs.words[0] = a;
        cs.words[1] = b;
        cs.words[2] = c;
        cs.words[3] = d;
        return cs;
    }

    static bool Verify(std::span<const uint8_t> data, const Checksum256& expected) noexcept {
        const Checksum256 actual = Compute(data);
        return actual == expected;
    }

    // Compute Fletcher-4 over a self-checksummed block ending with ZioEck (40 bytes),
    // treating the final 32-byte eck.checksum field as zero without mutating or copying the buffer.
    static Checksum256 ComputeZioEckChecksum(std::span<const uint8_t> blockWithEck) noexcept {
        if (blockWithEck.size() < sizeof(ZioEck)) {
            return Checksum256{};
        }
        const size_t checksumStart = blockWithEck.size() - sizeof(Checksum256);
        uint64_t a = 0;
        uint64_t b = 0;
        uint64_t c = 0;
        uint64_t d = 0;

        const uint8_t* ptr = blockWithEck.data();
        const size_t totalWords = blockWithEck.size() / sizeof(uint32_t);
        const size_t nonZeroWords = checksumStart / sizeof(uint32_t);

        for (size_t i = 0; i < nonZeroWords; ++i) {
            uint32_t w = 0;
            std::memcpy(&w, ptr + (i * sizeof(uint32_t)), sizeof(uint32_t));
            a += w;
            b += a;
            c += b;
            d += c;
        }

        // Remaining words in the 32-byte checksum tail are treated as zero
        for (size_t i = nonZeroWords; i < totalWords; ++i) {
            b += a;
            c += b;
            d += c;
        }

        Checksum256 cs;
        cs.words[0] = a;
        cs.words[1] = b;
        cs.words[2] = c;
        cs.words[3] = d;
        return cs;
    }

    // Stamp ZEC_MAGIC and Fletcher-4 checksum into the trailing 40-byte ZioEck of a block
    static void SealZioEck(std::span<uint8_t> blockWithEck) noexcept {
        if (blockWithEck.size() < sizeof(ZioEck)) return;
        const size_t eckOffset = blockWithEck.size() - sizeof(ZioEck);
        ZioEck eck{};
        eck.magic = ZEC_MAGIC;
        std::memcpy(blockWithEck.data() + eckOffset, &eck, sizeof(ZioEck));
        eck.checksum = ComputeZioEckChecksum(blockWithEck);
        std::memcpy(blockWithEck.data() + eckOffset, &eck, sizeof(ZioEck));
    }

    // Verify ZEC_MAGIC and Fletcher-4 checksum of the trailing 40-byte ZioEck of a block
    static bool VerifyZioEck(std::span<const uint8_t> blockWithEck) noexcept {
        if (blockWithEck.size() < sizeof(ZioEck)) return false;
        const size_t eckOffset = blockWithEck.size() - sizeof(ZioEck);
        ZioEck eck{};
        std::memcpy(&eck, blockWithEck.data() + eckOffset, sizeof(ZioEck));
        if (eck.magic != ZEC_MAGIC) return false;
        const Checksum256 actual = ComputeZioEckChecksum(blockWithEck);
        return actual == eck.checksum;
    }
};

} // namespace titanzfs
