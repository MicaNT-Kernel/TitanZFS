#pragma once

#include <cstdint>
#include <cstddef>
#include <span>
#include <string>
#include <vector>
#include <memory>
#include <array>
#include <algorithm>
#include <chrono>

namespace titanzfs {

// ============================================================================
// Constants & Architectural Signatures
// ============================================================================

inline constexpr uint64_t UBERBLOCK_MAGIC      = 0x00BAB10C00BAB10CULL; // Canonical ZFS Uberblock magic
inline constexpr uint64_t UBERBLOCK_MAGIC_LE   = 0x00BAB10CULL;
inline constexpr uint64_t ZEC_MAGIC            = 0x210DA7AB10C7A11ULL;  // ZFS End-of-Block Checksum (zio_eck_t) magic
inline constexpr uint64_t SPA_VERSION          = 5000;                  // Feature flags / NT implementation
inline constexpr size_t   UBERBLOCK_SIZE       = 1024;                  // Standard 1KB Uberblock
inline constexpr size_t   UBERBLOCK_RING_SLOTS = 128;                   // 128-slot cyclical ring
inline constexpr size_t   ZFS_BLOCK_SIZE       = 4096;                  // Physical 4KB sector/block unit (ashift=12)
inline constexpr uint32_t ZFS_DEFAULT_RECORDSIZE = 16384;               // Default 16KB logical file record size
inline constexpr size_t   SPA_MAXBLOCKSIZE     = 16 * 1024 * 1024;      // 16MB maximum record

// Canonical OpenZFS 4x Vdev Label Geometry (256 KiB each: L0, L1 at start; L2, L3 at end)
inline constexpr uint64_t VDEV_LABEL_SIZE           = 256ULL * 1024;    // 256 KiB per label
inline constexpr uint32_t VDEV_LABEL_COUNT          = 4;                // L0, L1, L2, L3
inline constexpr uint64_t VDEV_LABEL_START_BYTES    = 2 * VDEV_LABEL_SIZE; // 512 KiB (L0 + L1)
inline constexpr uint64_t VDEV_LABEL_END_BYTES      = 2 * VDEV_LABEL_SIZE; // 512 KiB (L2 + L3)
inline constexpr uint64_t VDEV_PHYS_OFFSET          = 16ULL * 1024;     // 16 KiB into label (after 8K blank + 8K boot)
inline constexpr uint64_t VDEV_PHYS_SIZE            = 112ULL * 1024;    // 112 KiB nvlist + 40B zio_eck_t
inline constexpr uint64_t VDEV_UBERBLOCK_OFFSET     = 128ULL * 1024;    // 128 KiB into label
inline constexpr uint64_t VDEV_UBERBLOCK_RING_BYTES = 128ULL * 1024;    // 128 * 1 KiB uberblock ring

inline constexpr uint64_t VdevAlignedSize(uint64_t totalBytes) noexcept {
    return totalBytes & ~(VDEV_LABEL_SIZE - 1ULL);
}

inline constexpr uint64_t VdevLabelOffset(uint64_t totalBytes, uint32_t labelIndex) noexcept {
    const uint64_t aligned = VdevAlignedSize(totalBytes);
    switch (labelIndex) {
        case 0:  return 0;
        case 1:  return VDEV_LABEL_SIZE;
        case 2:  return (aligned >= VDEV_LABEL_END_BYTES) ? (aligned - VDEV_LABEL_END_BYTES) : 0;
        case 3:  return (aligned >= VDEV_LABEL_SIZE)      ? (aligned - VDEV_LABEL_SIZE)      : 0;
        default: return 0;
    }
}

// ============================================================================
// Status Codes (freestanding & NT compatible)
// ============================================================================

enum class Status : uint32_t {
    Success               = 0x00000000,
    NoSuchDevice          = 0xC000000E,
    AccessDenied          = 0xC0000022,
    BufferTooSmall        = 0xC0000023,
    ObjectNameNotFound    = 0xC0000034,
    ObjectNameCollision   = 0xC0000035,
    DataChecksumError     = 0xC00002EB,
    DeviceError           = 0xC000009C,
    DiskFull              = 0xC000007F,
    VolumeNotMounted      = 0xC00000A1,
    MediaWriteProtected   = 0xC00000A2,
    InvalidParameter      = 0xC000000D,
    NotImplemented        = 0xC0000002
};

// ============================================================================
// VDEV Topologies & Health States
// ============================================================================

enum class VdevState : uint32_t {
    Unknown  = 0,
    Closed   = 1,
    Offline  = 2,
    Removed  = 3,
    CantOpen = 4,
    Faulted  = 5,
    Degraded = 6,
    Online   = 7
};

inline const char* ToString(VdevState state) noexcept {
    switch (state) {
        case VdevState::Online:   return "ONLINE";
        case VdevState::Degraded: return "DEGRADED";
        case VdevState::Faulted:  return "FAULTED";
        case VdevState::Offline:  return "OFFLINE";
        case VdevState::Removed:  return "REMOVED";
        case VdevState::CantOpen: return "UNAVAIL";
        case VdevState::Closed:   return "CLOSED";
        default:                  return "UNKNOWN";
    }
}

// ============================================================================
// 256-Bit Checksum Container (Fletcher-4)
// ============================================================================

struct alignas(8) Checksum256 {
    uint64_t words[4]{ 0, 0, 0, 0 };

    constexpr bool operator==(const Checksum256& other) const noexcept {
        return words[0] == other.words[0] &&
               words[1] == other.words[1] &&
               words[2] == other.words[2] &&
               words[3] == other.words[3];
    }

    constexpr bool operator!=(const Checksum256& other) const noexcept {
        return !(*this == other);
    }

    [[nodiscard]] constexpr bool isZero() const noexcept {
        return (words[0] | words[1] | words[2] | words[3]) == 0;
    }
};

// ============================================================================
// BlockPointer Property Bitmasks & DMU Object Types
// ============================================================================

inline constexpr uint64_t BP_CKSUM_SHIFT = 8;
inline constexpr uint64_t BP_CKSUM_MASK  = 0x000000000000FF00ULL;
inline constexpr uint64_t BP_CKSUM_OFF       = 0;
inline constexpr uint64_t BP_CKSUM_FLETCHER4 = 1;
inline constexpr uint64_t BP_CKSUM_SHA256    = 2;

inline constexpr uint64_t BP_TYPE_SHIFT  = 16;
inline constexpr uint64_t BP_TYPE_MASK   = 0x0000000000FF0000ULL;

inline constexpr uint64_t BP_LEVEL_SHIFT = 24;
inline constexpr uint64_t BP_LEVEL_MASK  = 0x00000000FF000000ULL;

enum class DmuObjectType : uint8_t {
    None             = 0,
    PlainFile        = 1,
    Directory        = 2,
    IndirectBlock    = 3,
    MosRoot          = 4,
    SpaceMap         = 5,
    DatasetDir       = 6,
    SnapshotDir      = 7,
    Objset           = 8,
    DnodeArray       = 9,
    ZapDir           = 10
};

#pragma pack(push, 1)

// ============================================================================
// End-of-Block Checksum Tail (zio_eck_t) - 40 Bytes
// ============================================================================

struct ZioEck {
    uint64_t    magic{0};     // ZEC_MAGIC (8B)
    Checksum256 checksum{};   // 256-bit Fletcher-4 (32B)
};
static_assert(sizeof(ZioEck) == 40, "ZioEck must be exactly 40 bytes");

// ============================================================================
// Data Virtual Address (DVA) - 16 bytes
// ============================================================================

struct Dva {
    uint64_t asize_grid_vdev{0}; // [63]=gang, [62:56]=grid, [55:32]=asize (4KiB blocks), [31:0]=vdev (8B)
    uint64_t offset{0};          // byte offset within vdev (8B)

    [[nodiscard]] constexpr uint32_t getVdev() const noexcept {
        return static_cast<uint32_t>(asize_grid_vdev & 0xFFFFFFFFULL);
    }
    [[nodiscard]] constexpr uint32_t getAsize() const noexcept {
        return static_cast<uint32_t>((asize_grid_vdev >> 32) & 0xFFFFFFULL);
    }
    constexpr void set(uint32_t vdev, uint32_t asize, uint64_t off) noexcept {
        asize_grid_vdev = (static_cast<uint64_t>(asize & 0xFFFFFFULL) << 32) | (vdev & 0xFFFFFFFFULL);
        offset = off;
    }
};
static_assert(sizeof(Dva) == 16, "Dva must be exactly 16 bytes");

// ============================================================================
// Block Pointer (blkptr_t) - 128 Bytes
// ============================================================================

struct BlockPointer {
    Dva         dva[3]{};        // Up to 3 redundant physical locations (48B)
    uint64_t    props{0};        // [7:0]=Comp, [15:8]=Cksum, [23:16]=Type, [31:24]=Level (8B)
    uint64_t    padding[3]{0};   // [0]=lsize (logical bytes), [1]=psize (physical payload bytes), [2]=reserved (24B)
    uint64_t    birthTxg{0};     // Transaction Group when committed (8B)
    uint64_t    fillCount{0};    // Number of non-zero children blocks (8B)
    Checksum256 checksum{};      // 256-bit Fletcher-4 Checksum (32B)
    // Total size: 48 + 8 + 24 + 8 + 8 + 32 = 128 bytes

    [[nodiscard]] constexpr bool isHole() const noexcept {
        return dva[0].getAsize() == 0;
    }
};
static_assert(sizeof(BlockPointer) == 128, "BlockPointer must be exactly 128 bytes");

inline constexpr size_t DN_NBLKPTR = 3;
inline constexpr size_t INDIRECT_BLKPTRS_PER_BLOCK = ZFS_BLOCK_SIZE / sizeof(BlockPointer); // 32

// ============================================================================
// On-Disk DMU Dnode (dnode_phys_t) - 512 Bytes
// ============================================================================

struct DnodePhys {
    uint64_t     objectId{0};                    // 8B: Unique DMU object ID within dataset
    uint8_t      type{0};                        // 1B: DmuObjectType (PlainFile / Directory)
    uint8_t      indBlkShift{12};                // 1B: log2(indirect block bytes) = 12 (4 KiB)
    uint8_t      nLevels{1};                     // 1B: 1=direct L0, 2=L1 indirect, 3=L2 double-indirect
    uint8_t      nBlkPtr{DN_NBLKPTR};            // 1B: Number of direct block pointers (3)
    uint8_t      checksumType{1};                // 1B: BP_CKSUM_FLETCHER4
    uint8_t      compressType{1};                // 1B: Compression policy
    uint16_t     flags{0};                       // 2B: Object flags
    uint32_t     dataBlkSize{ZFS_DEFAULT_RECORDSIZE}; // 4B: Logical record size (bytes)
    uint32_t     reserved0{0};                   // 4B
    uint64_t     logicalSize{0};                 // 8B: Exact file size in bytes
    uint64_t     maxBlkId{0};                    // 8B: Number of logical data blocks
    uint64_t     birthTxg{0};                    // 8B: Birth TXG
    uint64_t     modTxg{0};                      // 8B: Last modification TXG
    uint64_t     usedBytes{0};                   // 8B: Physical allocated bytes
    BlockPointer blkptr[DN_NBLKPTR]{};           // 384B: 3x 128-byte block pointers
    uint8_t      bonus[64]{0};                   // 64B: POSIX/NT bonus metadata
};
static_assert(sizeof(DnodePhys) == 512, "DnodePhys must be exactly 512 bytes");

// ============================================================================
// Uberblock (uberblock_t) - 1024 Bytes with Embedded ZioEck Checksum Tail
// ============================================================================

struct Uberblock {
    uint64_t     magic{0};         // 0x00BAB10C (8B)
    uint64_t     version{0};       // 5000 (NT Implementation) (8B)
    uint64_t     txg{0};           // Monotonically increasing Transaction Group (8B)
    uint64_t     guidSum{0};       // XOR sum of all participating top-level VDEVs (8B)
    uint64_t     timestamp{0};     // Epoch seconds (8B)
    BlockPointer rootBp{};         // 128-byte Root MOS Block Pointer (128B)
    uint64_t     checkpointTxg{0}; // Checkpoint TXG (8B)
    uint8_t      reserved[1024 - 48 - sizeof(BlockPointer) - sizeof(ZioEck)]{0}; // 808B
    ZioEck       eck{};            // 40B Fletcher-4 self-checksum tail
};
static_assert(sizeof(Uberblock) == 1024, "Uberblock must be exactly 1024 bytes");

#pragma pack(pop)

// ============================================================================
// BlockPointer Property Accessor Helpers
// ============================================================================

inline constexpr uint64_t GetChecksumType(const BlockPointer& bp) noexcept {
    return (bp.props & BP_CKSUM_MASK) >> BP_CKSUM_SHIFT;
}
inline constexpr void SetChecksumType(BlockPointer& bp, uint64_t cksumType) noexcept {
    bp.props = (bp.props & ~BP_CKSUM_MASK) | ((cksumType << BP_CKSUM_SHIFT) & BP_CKSUM_MASK);
}

inline constexpr DmuObjectType GetObjectType(const BlockPointer& bp) noexcept {
    return static_cast<DmuObjectType>((bp.props & BP_TYPE_MASK) >> BP_TYPE_SHIFT);
}
inline constexpr void SetObjectType(BlockPointer& bp, DmuObjectType objType) noexcept {
    bp.props = (bp.props & ~BP_TYPE_MASK) | ((static_cast<uint64_t>(objType) << BP_TYPE_SHIFT) & BP_TYPE_MASK);
}

inline constexpr uint8_t GetBlockLevel(const BlockPointer& bp) noexcept {
    return static_cast<uint8_t>((bp.props & BP_LEVEL_MASK) >> BP_LEVEL_SHIFT);
}
inline constexpr void SetBlockLevel(BlockPointer& bp, uint8_t level) noexcept {
    bp.props = (bp.props & ~BP_LEVEL_MASK) | ((static_cast<uint64_t>(level) << BP_LEVEL_SHIFT) & BP_LEVEL_MASK);
}

inline constexpr uint64_t GetLogicalSize(const BlockPointer& bp) noexcept {
    return bp.padding[0];
}
inline constexpr void SetLogicalSize(BlockPointer& bp, uint64_t lsize) noexcept {
    bp.padding[0] = lsize;
}

inline constexpr uint64_t GetPhysicalSize(const BlockPointer& bp) noexcept {
    return bp.padding[1];
}
inline constexpr void SetPhysicalSize(BlockPointer& bp, uint64_t psize) noexcept {
    bp.padding[1] = psize;
}

// ============================================================================
// Abstract Block Device Interface
// ============================================================================

class IBlockDevice {
public:
    virtual ~IBlockDevice() = default;
    [[nodiscard]] virtual uint64_t getBlockSize() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getTotalBlocks() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getTotalBytes() const noexcept {
        return getBlockSize() * getTotalBlocks();
    }
    virtual Status readBlocks(uint64_t lba, uint64_t count, void* buffer) = 0;
    virtual Status writeBlocks(uint64_t lba, uint64_t count, const void* buffer) = 0;
    virtual Status flush() { return Status::Success; }
    [[nodiscard]] virtual bool isOnline() const noexcept = 0;
    virtual void setOnline(bool online) noexcept = 0;
    [[nodiscard]] virtual const std::string& getDeviceName() const noexcept = 0;
};

} // namespace titanzfs
