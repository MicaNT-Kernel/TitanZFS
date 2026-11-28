#pragma once

#include "titanzfs/types.hpp"
#include "titanzfs/vdev.hpp"
#include <map>
#include <vector>
#include <memory>
#include <cstdint>
#include <algorithm>
#include <iostream>

namespace titanzfs {

// ============================================================================
// Space Map Entry (Atomic Extent Log) - 16 Bytes on-disk
// ============================================================================

#pragma pack(push, 1)
struct SpaceMapRecord {
    uint64_t offsetBlocks{0}; // LBA block offset relative to metaslab start
    uint32_t lengthBlocks{0}; // Length of the extent in blocks
    uint16_t action{0};       // 0 = ALLOCATE, 1 = FREE
    uint16_t reserved{0};
};
static_assert(sizeof(SpaceMapRecord) == 16, "SpaceMapRecord must be exactly 16 bytes");
#pragma pack(pop)

inline constexpr uint16_t SM_ALLOC = 0;
inline constexpr uint16_t SM_FREE  = 1;

// ============================================================================
// Metaslab: Manages Free Space & Extents for a VDEV Region
// ============================================================================

class Metaslab {
public:
    static constexpr uint64_t DEFAULT_SPACEMAP_MAX_BYTES = 64 * 1024; // 64 KiB dedicated log area

    Metaslab(uint64_t id, uint64_t startBlock, uint64_t totalBlocks, uint64_t onDiskSmOffset,
             uint64_t smMaxBytes = DEFAULT_SPACEMAP_MAX_BYTES)
        : id_(id), startBlock_(startBlock), totalBlocks_(totalBlocks),
          onDiskSmOffset_(onDiskSmOffset), smMaxBytes_(smMaxBytes) {
        // Initially, the entire metaslab is one contiguous free extent
        freeTree_[startBlock_] = totalBlocks_;
        freeBlocks_ = totalBlocks_;
    }

    [[nodiscard]] uint64_t getId() const noexcept { return id_; }
    [[nodiscard]] uint64_t getStartBlock() const noexcept { return startBlock_; }
    [[nodiscard]] uint64_t getTotalBlocks() const noexcept { return totalBlocks_; }
    [[nodiscard]] uint64_t getFreeBlocks() const noexcept { return freeBlocks_; }
    [[nodiscard]] uint64_t getAllocatedBlocks() const noexcept { return totalBlocks_ - freeBlocks_; }
    [[nodiscard]] uint64_t getSpacemapDiskOffset() const noexcept { return onDiskSmOffset_; }
    [[nodiscard]] uint64_t getSpacemapMaxBytes() const noexcept { return smMaxBytes_; }

    // ------------------------------------------------------------------------
    // Allocate (First-Fit with Extent Splitting)
    // ------------------------------------------------------------------------
    bool allocate(uint64_t requestedBlocks, uint64_t& outBlock) {
        if (requestedBlocks == 0 || requestedBlocks > UINT32_MAX || freeBlocks_ < requestedBlocks) return false;

        for (auto it = freeTree_.begin(); it != freeTree_.end(); ++it) {
            uint64_t extStart = it->first;
            uint64_t extLen = it->second;

            if (extLen >= requestedBlocks) {
                outBlock = extStart;

                // Record allocation in transaction dirty log
                SpaceMapRecord rec{
                    .offsetBlocks = outBlock - startBlock_,
                    .lengthBlocks = static_cast<uint32_t>(requestedBlocks),
                    .action = SM_ALLOC,
                    .reserved = 0
                };
                dirtyRecords_.push_back(rec);

                // Update in-memory free tree
                freeTree_.erase(it);
                if (extLen > requestedBlocks) {
                    freeTree_[extStart + requestedBlocks] = extLen - requestedBlocks;
                }
                freeBlocks_ -= requestedBlocks;
                return true;
            }
        }
        return false;
    }

    // ------------------------------------------------------------------------
    // Free (with Double-Free Guard & Extent Coalescing)
    // ------------------------------------------------------------------------
    bool free(uint64_t block, uint64_t blocksToFree) {
        if (blocksToFree == 0 || blocksToFree > UINT32_MAX ||
            block < startBlock_ ||
            (block - startBlock_) > totalBlocks_ ||
            blocksToFree > totalBlocks_ - (block - startBlock_)) {
            return false;
        }

        const uint64_t freeEnd = block + blocksToFree;

        // Guard against double-free or overlapping free extents
        auto nextIt = freeTree_.upper_bound(block);
        if (nextIt != freeTree_.begin()) {
            auto prevIt = std::prev(nextIt);
            if (prevIt->first + prevIt->second > block) {
                return false; // Overlaps already-free preceding extent (double-free)
            }
        }
        if (nextIt != freeTree_.end() && nextIt->first < freeEnd) {
            return false; // Overlaps already-free succeeding extent (double-free)
        }

        // Record free in transaction dirty log
        SpaceMapRecord rec{
            .offsetBlocks = block - startBlock_,
            .lengthBlocks = static_cast<uint32_t>(blocksToFree),
            .action = SM_FREE,
            .reserved = 0
        };
        dirtyRecords_.push_back(rec);

        // Insert and coalesce with adjacent free blocks
        uint64_t newStart = block;
        uint64_t newLen = blocksToFree;

        if (nextIt != freeTree_.begin()) {
            auto prev = std::prev(nextIt);
            if (prev->first + prev->second == block) {
                newStart = prev->first;
                newLen += prev->second;
                freeTree_.erase(prev);
            }
        }

        auto succIt = freeTree_.find(freeEnd);
        if (succIt != freeTree_.end()) {
            newLen += succIt->second;
            freeTree_.erase(succIt);
        }

        freeTree_[newStart] = newLen;
        freeBlocks_ += blocksToFree;
        return true;
    }

    // ------------------------------------------------------------------------
    // Sync Space Map Log to On-Disk VDEV (bounded within reserved log region)
    // ------------------------------------------------------------------------
    Status sync(IVdev& vdev, uint64_t currentTxg) {
        (void)currentTxg;
        if (dirtyRecords_.empty()) return Status::Success;

        const size_t maxRecords = static_cast<size_t>(smMaxBytes_ / sizeof(SpaceMapRecord));
        if (persistedRecordCount_ > maxRecords || dirtyRecords_.size() > maxRecords - persistedRecordCount_) {
            return Status::DiskFull; // Guard against overflowing dedicated spacemap log region
        }

        const size_t bytesToWrite = dirtyRecords_.size() * sizeof(SpaceMapRecord);
        const uint64_t writeOffset = onDiskSmOffset_ + (static_cast<uint64_t>(persistedRecordCount_) * sizeof(SpaceMapRecord));

        Status st = vdev.write(writeOffset, bytesToWrite, dirtyRecords_.data());
        if (st == Status::Success) {
            persistedRecordCount_ += dirtyRecords_.size();
            dirtyRecords_.clear();
        }
        return st;
    }

    // ------------------------------------------------------------------------
    // Load and Replay Space Map Log from Disk
    // ------------------------------------------------------------------------
    Status load(IVdev& vdev, size_t recordCount) {
        const size_t maxRecords = static_cast<size_t>(smMaxBytes_ / sizeof(SpaceMapRecord));
        if (recordCount > maxRecords) {
            return Status::InvalidParameter;
        }

        // Reset in-memory free tree: assume all free initially
        freeTree_.clear();
        freeTree_[startBlock_] = totalBlocks_;
        freeBlocks_ = totalBlocks_;
        dirtyRecords_.clear();
        persistedRecordCount_ = 0;

        if (recordCount == 0) return Status::Success;

        std::vector<SpaceMapRecord> records(recordCount);
        Status st = vdev.read(onDiskSmOffset_, recordCount * sizeof(SpaceMapRecord), records.data(), nullptr);
        if (st != Status::Success) return st;

        // Replay space map records with checked bounds
        for (const auto& r : records) {
            if (r.lengthBlocks == 0 ||
                r.offsetBlocks > totalBlocks_ ||
                r.lengthBlocks > totalBlocks_ - r.offsetBlocks) {
                return Status::InvalidParameter;
            }
            const uint64_t absBlock = startBlock_ + r.offsetBlocks;
            if (r.action == SM_ALLOC) {
                auto it = freeTree_.upper_bound(absBlock);
                if (it != freeTree_.begin()) {
                    --it;
                    if (it->first <= absBlock &&
                        (it->second >= (absBlock - it->first)) &&
                        (it->second - (absBlock - it->first)) >= r.lengthBlocks) {
                        uint64_t origStart = it->first;
                        uint64_t origLen = it->second;
                        freeTree_.erase(it);

                        if (absBlock > origStart) {
                            freeTree_[origStart] = absBlock - origStart;
                        }
                        uint64_t tailStart = absBlock + r.lengthBlocks;
                        uint64_t tailLen = (origStart + origLen) - tailStart;
                        if (tailLen > 0) {
                            freeTree_[tailStart] = tailLen;
                        }
                        freeBlocks_ -= r.lengthBlocks;
                    }
                }
            } else if (r.action == SM_FREE) {
                if (free(absBlock, r.lengthBlocks)) {
                    if (!dirtyRecords_.empty()) dirtyRecords_.pop_back();
                }
            }
        }

        persistedRecordCount_ = recordCount;
        return Status::Success;
    }

    [[nodiscard]] size_t getPersistedRecordCount() const noexcept {
        return persistedRecordCount_;
    }

    [[nodiscard]] const std::map<uint64_t, uint64_t>& getFreeTree() const noexcept {
        return freeTree_;
    }

private:
    uint64_t id_{0};
    uint64_t startBlock_{0};
    uint64_t totalBlocks_{0};
    uint64_t onDiskSmOffset_{0};
    uint64_t smMaxBytes_{DEFAULT_SPACEMAP_MAX_BYTES};
    uint64_t freeBlocks_{0};
    size_t persistedRecordCount_{0};

    std::map<uint64_t, uint64_t> freeTree_; // [startBlock -> lengthBlocks]
    std::vector<SpaceMapRecord> dirtyRecords_;
};

// ============================================================================
// Metaslab Group: Allocator across all metaslabs in a VDEV
// ============================================================================

class MetaslabGroup {
public:
    explicit MetaslabGroup(uint64_t totalBlocks, uint64_t blocksPerMetaslab = 16384) // 64MB metaslabs by default (16384 * 4KB)
        : totalBlocks_(totalBlocks), blocksPerMetaslab_(blocksPerMetaslab) {
        initializeMetaslabs();
    }

    bool allocate(uint64_t blocks, uint64_t& outBlock) {
        // Iterate through metaslabs to find one with sufficient free space
        for (auto& ms : metaslabs_) {
            if (ms->allocate(blocks, outBlock)) {
                return true;
            }
        }
        return false;
    }

    bool free(uint64_t block, uint64_t blocks) {
        for (auto& ms : metaslabs_) {
            if (block >= ms->getStartBlock() && block < ms->getStartBlock() + ms->getTotalBlocks()) {
                return ms->free(block, blocks);
            }
        }
        return false;
    }

    Status sync(IVdev& vdev, uint64_t currentTxg) {
        for (auto& ms : metaslabs_) {
            Status st = ms->sync(vdev, currentTxg);
            if (st != Status::Success) return st;
        }
        return Status::Success;
    }

    [[nodiscard]] uint64_t getTotalFreeBlocks() const noexcept {
        uint64_t freeSum = 0;
        for (const auto& ms : metaslabs_) freeSum += ms->getFreeBlocks();
        return freeSum;
    }

    [[nodiscard]] const std::vector<std::shared_ptr<Metaslab>>& getMetaslabs() const noexcept {
        return metaslabs_;
    }

private:
    void initializeMetaslabs() {
        constexpr uint64_t kReservedBlocks = 1024; // First 4 MiB reserved for uberblocks + spacemaps
        constexpr uint64_t kSpacemapBaseOffset = 256 * 1024;
        constexpr uint64_t kSpacemapRegionLimit = kReservedBlocks * ZFS_BLOCK_SIZE; // 4 MiB
        constexpr uint64_t kPerMetaslabLogBytes = Metaslab::DEFAULT_SPACEMAP_MAX_BYTES;
        constexpr uint64_t kMaxMetaslabsInReservedArea =
            (kSpacemapRegionLimit - kSpacemapBaseOffset) / kPerMetaslabLogBytes; // 60

        const uint64_t safeBpm = blocksPerMetaslab_ ? blocksPerMetaslab_ : 16384;
        uint64_t metaslabCount = std::max<uint64_t>(1, totalBlocks_ / safeBpm);
        if (metaslabCount > kMaxMetaslabsInReservedArea) {
            metaslabCount = kMaxMetaslabsInReservedArea;
        }

        uint64_t currentStart = kReservedBlocks;
        uint64_t usablePerMetaslab = (totalBlocks_ > currentStart) ? (totalBlocks_ - currentStart) / metaslabCount : 100;

        for (uint64_t i = 0; i < metaslabCount; ++i) {
            uint64_t smOffset = kSpacemapBaseOffset + (i * kPerMetaslabLogBytes);
            metaslabs_.push_back(std::make_shared<Metaslab>(i, currentStart, usablePerMetaslab, smOffset, kPerMetaslabLogBytes));
            currentStart += usablePerMetaslab;
        }
    }

    uint64_t totalBlocks_{0};
    uint64_t blocksPerMetaslab_{16384};
    std::vector<std::shared_ptr<Metaslab>> metaslabs_;
};

} // namespace titanzfs
