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

// ============================================================================
// Clean-Room ISO C++23 FIPS 180-4 SHA-256 Checksum Engine (256-Bit)
// ============================================================================

class Sha256 {
public:
    static Checksum256 Compute(std::span<const uint8_t> data) noexcept {
        static constexpr uint32_t K[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
        };

        uint32_t h[8] = {
            0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
            0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
        };

        auto rotr = [](uint32_t x, uint32_t n) noexcept -> uint32_t {
            return (x >> n) | (x << (32u - n));
        };

        auto processBlock = [&](const uint8_t blk[64]) noexcept {
            uint32_t w[64]{};
            for (size_t i = 0; i < 16; ++i) {
                w[i] = (static_cast<uint32_t>(blk[i * 4]) << 24) |
                       (static_cast<uint32_t>(blk[i * 4 + 1]) << 16) |
                       (static_cast<uint32_t>(blk[i * 4 + 2]) << 8) |
                       static_cast<uint32_t>(blk[i * 4 + 3]);
            }
            for (size_t i = 16; i < 64; ++i) {
                const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
                const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
                w[i] = w[i - 16] + s0 + w[i - 7] + s1;
            }

            uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
            uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];

            for (size_t i = 0; i < 64; ++i) {
                const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
                const uint32_t ch = (e & f) ^ ((~e) & g);
                const uint32_t temp1 = hh + S1 + ch + K[i] + w[i];
                const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
                const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                const uint32_t temp2 = S0 + maj;

                hh = g; g = f; f = e; e = d + temp1;
                d = c; c = b; b = a; a = temp1 + temp2;
            }

            h[0] += a; h[1] += b; h[2] += c; h[3] += d;
            h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
        };

        const uint8_t* ptr = data.data();
        const size_t totalLen = data.size();
        size_t offset = 0;
        while (totalLen - offset >= 64) {
            processBlock(ptr + offset);
            offset += 64;
        }

        uint8_t tail[64]{};
        const size_t rem = totalLen - offset;
        if (rem > 0) {
            std::memcpy(tail, ptr + offset, rem);
        }
        tail[rem] = 0x80u;
        if (rem >= 56) {
            processBlock(tail);
            std::memset(tail, 0, sizeof(tail));
        }
        const uint64_t bitLen = static_cast<uint64_t>(totalLen) * 8ULL;
        for (size_t i = 0; i < 8; ++i) {
            tail[56 + i] = static_cast<uint8_t>((bitLen >> (56 - i * 8)) & 0xFFu);
        }
        processBlock(tail);

        // Pack 8x32-bit big-endian SHA-256 digest words into 4x64-bit Checksum256 words (standard ZFS layout)
        Checksum256 cs{};
        for (size_t i = 0; i < 4; ++i) {
            cs.words[i] = (static_cast<uint64_t>(h[i * 2]) << 32) | static_cast<uint64_t>(h[i * 2 + 1]);
        }
        return cs;
    }

    static bool Verify(std::span<const uint8_t> data, const Checksum256& expected) noexcept {
        return Compute(data) == expected;
    }
};

class ChecksumEngine {
public:
    static Checksum256 Compute(std::span<const uint8_t> data, uint64_t cksumType) noexcept {
        if (cksumType == BP_CKSUM_SHA256) {
            return Sha256::Compute(data);
        }
        return Fletcher4::Compute(data);
    }

    static bool Verify(std::span<const uint8_t> data, const Checksum256& expected, uint64_t cksumType) noexcept {
        if (cksumType == BP_CKSUM_SHA256) {
            return Sha256::Verify(data, expected);
        }
        if (cksumType == BP_CKSUM_FLETCHER4 || cksumType == BP_CKSUM_OFF) {
            return Fletcher4::Verify(data, expected);
        }
        return false;
    }
};

} // namespace titanzfs
