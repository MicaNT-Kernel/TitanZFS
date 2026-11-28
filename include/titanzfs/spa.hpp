#pragma once

#include "titanzfs/types.hpp"
#include "titanzfs/vdev.hpp"
#include "titanzfs/dmu.hpp"
#include "titanzfs/metaslab.hpp"
#include <vector>
#include <memory>
#include <map>
#include <string>
#include <mutex>
#include <ctime>

namespace titanzfs {

struct TrackedBlockChecksum {
    size_t size{0};
    Checksum256 checksum{};
};

class ZfsPool {
public:
    ZfsPool(std::string name, std::shared_ptr<IVdev> rootVdev)
        : name_(std::move(name)), rootVdev_(std::move(rootVdev)) {
        initializeUberblockRing();
        initializeMetaslabs();
    }

    [[nodiscard]] std::recursive_mutex& getMutex() const noexcept { return mutex_; }
    [[nodiscard]] const std::string& getName() const noexcept { return name_; }
    [[nodiscard]] std::shared_ptr<IVdev> getRootVdev() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return rootVdev_;
    }
    [[nodiscard]] std::string getVdevType() const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return vdevType_;
    }
    void setVdevType(std::string t) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        vdevType_ = std::move(t);
    }
    [[nodiscard]] std::vector<std::string> getDevicePaths() const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return devPaths_;
    }
    void setDevicePaths(std::vector<std::string> paths) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        devPaths_ = std::move(paths);
    }
    [[nodiscard]] VdevState getState() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return rootVdev_ ? rootVdev_->getState() : VdevState::Faulted;
    }

    [[nodiscard]] uint64_t getCurrentTxg() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return currentTxg_;
    }

    // Write a block to the pool and record its 256-bit Fletcher-4 checksum for scrub verification
    Status writeVerifiedBlock(uint64_t offset, std::span<const uint8_t> data) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!rootVdev_) return Status::NoSuchDevice;
        if (data.empty()) return Status::InvalidParameter;

        Status st = rootVdev_->write(offset, data.size(), data.data());
        if (st == Status::Success) {
            blockChecksums_[offset] = TrackedBlockChecksum{
                .size = data.size(),
                .checksum = Fletcher4::Compute(data)
            };
        }
        return st;
    }

    void registerBlockChecksum(uint64_t offset, size_t size, const Checksum256& cs) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        blockChecksums_[offset] = TrackedBlockChecksum{ .size = size, .checksum = cs };
    }

    // Synchronize and advance TXG
    Status syncTransactionGroup() {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        ++currentTxg_;

        Uberblock ub{};
        ub.magic = UBERBLOCK_MAGIC_LE;
        ub.version = SPA_VERSION;
        ub.txg = currentTxg_;
        ub.guidSum = rootVdev_ ? rootVdev_->getGuid() : 0x1337;
        ub.timestamp = static_cast<uint64_t>(std::time(nullptr));

        // Advance ring index
        activeUberblockIndex_ = (activeUberblockIndex_ + 1) % UBERBLOCK_RING_SLOTS;
        uberblocks_[activeUberblockIndex_] = ub;

        // Persist Metaslab Space Maps to disk
        if (metaslabGroup_ && rootVdev_) {
            metaslabGroup_->sync(*rootVdev_, currentTxg_);
        }

        // Persist Uberblock to VDEV LBA range and record its Fletcher-4 checksum
        if (rootVdev_) {
            const uint64_t uberblockLbaOffset = activeUberblockIndex_ * UBERBLOCK_SIZE;
            if (rootVdev_->write(uberblockLbaOffset, sizeof(Uberblock), &ub) == Status::Success) {
                std::span<const uint8_t> ubSpan(reinterpret_cast<const uint8_t*>(&ub), sizeof(Uberblock));
                blockChecksums_[uberblockLbaOffset] = TrackedBlockChecksum{
                    .size = sizeof(Uberblock),
                    .checksum = Fletcher4::Compute(ubSpan)
                };
            }
        }

        return Status::Success;
    }

    [[nodiscard]] Uberblock getActiveUberblock() const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return uberblocks_[activeUberblockIndex_];
    }

    // Metaslab Space Management
    bool allocateBlocks(uint64_t count, uint64_t& outBlock) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!metaslabGroup_) return false;
        return metaslabGroup_->allocate(count, outBlock);
    }

    bool freeBlocks(uint64_t block, uint64_t count) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!metaslabGroup_) return false;
        return metaslabGroup_->free(block, count);
    }

    [[nodiscard]] std::shared_ptr<MetaslabGroup> getMetaslabGroup() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return metaslabGroup_;
    }

    // Dataset Management
    Status createDataset(const std::string& dsName) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (datasets_.contains(dsName)) return Status::ObjectNameCollision;
        datasets_[dsName] = std::make_shared<ZfsDataset>(dsName);
        return Status::Success;
    }

    [[nodiscard]] std::shared_ptr<ZfsDataset> getDataset(const std::string& dsName) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto it = datasets_.find(dsName);
        return (it != datasets_.end()) ? it->second : nullptr;
    }

    [[nodiscard]] const std::map<std::string, std::shared_ptr<ZfsDataset>>& getDatasets() const noexcept {
        return datasets_;
    }

    // Pool Scrub Engine: walks checksummed blocks verifying real 256-bit Fletcher-4 checksums
    // Triggers redundant VDEV self-healing (e.g., Mirror/RAID-Z1) when bit-rot is detected.
    Status scrubPool(uint64_t& blocksScrubbed, uint64_t& errorsRepaired) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        blocksScrubbed = 0;
        errorsRepaired = 0;

        if (!rootVdev_) return Status::NoSuchDevice;

        Status overallStatus = Status::Success;

        // 1. Verify every tracked block (Uberblocks and verified data blocks) against its Fletcher-4 checksum
        auto mirrorVdev = std::dynamic_pointer_cast<MirrorVdev>(rootVdev_);
        for (const auto& [off, tracked] : blockChecksums_) {
            if (tracked.size == 0) continue;

            if (mirrorVdev) {
                // Scrub MUST inspect EVERY mirror branch, not just one round-robin leg
                const auto& children = mirrorVdev->getChildren();
                std::vector<uint8_t> goodBuf(tracked.size);
                bool foundGood = false;
                std::vector<size_t> corruptLegs;

                for (size_t i = 0; i < children.size(); ++i) {
                    if (children[i]->getState() == VdevState::Faulted) continue;
                    std::vector<uint8_t> legBuf(tracked.size);
                    Status st = children[i]->read(off, tracked.size, legBuf.data(), &tracked.checksum);
                    if (st == Status::Success) {
                        if (!foundGood) {
                            goodBuf = std::move(legBuf);
                            foundGood = true;
                        }
                    } else if (st == Status::DataChecksumError) {
                        corruptLegs.push_back(i);
                    }
                }

                if (foundGood) {
                    ++blocksScrubbed;
                    for (size_t badIdx : corruptLegs) {
                        if (children[badIdx]->write(off, tracked.size, goodBuf.data()) == Status::Success) {
                            ++errorsRepaired;
                        }
                    }
                } else {
                    overallStatus = Status::DataChecksumError;
                }
            } else {
                std::vector<uint8_t> buf(tracked.size);
                const uint64_t cksumErrsBefore = rootVdev_->getChecksumErrors();

                Status st = rootVdev_->read(off, tracked.size, buf.data(), &tracked.checksum);
                const uint64_t cksumErrsAfter = rootVdev_->getChecksumErrors();

                if (st == Status::Success) {
                    ++blocksScrubbed;
                    if (cksumErrsAfter > cksumErrsBefore) {
                        errorsRepaired += (cksumErrsAfter - cksumErrsBefore);
                    }
                } else if (st == Status::DataChecksumError) {
                    overallStatus = Status::DataChecksumError;
                } else {
                    overallStatus = st;
                }
            }
        }

        // 2. Scan remaining VDEV blocks, computing Fletcher-4 over each block to verify readability
        const uint64_t totalBytes = rootVdev_->getTotalCapacity();
        const uint64_t step = ZFS_BLOCK_SIZE;
        std::vector<uint8_t> buffer(step);

        for (uint64_t off = 0; off + step <= totalBytes; off += step) {
            if (blockChecksums_.contains(off)) {
                continue; // Already verified with stored expected checksum above
            }
            Status st = rootVdev_->read(off, step, buffer.data(), nullptr);
            if (st == Status::Success) {
                volatile Checksum256 cs = Fletcher4::Compute(buffer);
                (void)cs;
                ++blocksScrubbed;
            } else if (st == Status::DataChecksumError) {
                overallStatus = Status::DataChecksumError;
            }
        }

        return overallStatus;
    }

private:
    void initializeUberblockRing() {
        uberblocks_.resize(UBERBLOCK_RING_SLOTS);
        for (size_t i = 0; i < UBERBLOCK_RING_SLOTS; ++i) {
            uberblocks_[i].magic = 0;
            uberblocks_[i].txg = 0;
        }

        currentTxg_ = 1;
        Uberblock& ub = uberblocks_[0];
        ub.magic = UBERBLOCK_MAGIC_LE;
        ub.version = SPA_VERSION;
        ub.txg = currentTxg_;
        ub.guidSum = rootVdev_ ? rootVdev_->getGuid() : 0x1337;
        ub.timestamp = static_cast<uint64_t>(std::time(nullptr));
        activeUberblockIndex_ = 0;

        if (rootVdev_) {
            if (rootVdev_->write(0, sizeof(Uberblock), &ub) == Status::Success) {
                std::span<const uint8_t> ubSpan(reinterpret_cast<const uint8_t*>(&ub), sizeof(Uberblock));
                blockChecksums_[0] = TrackedBlockChecksum{
                    .size = sizeof(Uberblock),
                    .checksum = Fletcher4::Compute(ubSpan)
                };
            }
        }
    }

    void initializeMetaslabs() {
        uint64_t totalBlocks = 16384;
        if (rootVdev_ && rootVdev_->getTotalCapacity() > 0) {
            totalBlocks = rootVdev_->getTotalCapacity() / ZFS_BLOCK_SIZE;
        }
        metaslabGroup_ = std::make_shared<MetaslabGroup>(totalBlocks);
    }

    mutable std::recursive_mutex mutex_;
    std::string name_;
    std::string vdevType_{"stripe"};
    std::vector<std::string> devPaths_;
    std::shared_ptr<IVdev> rootVdev_;
    uint64_t currentTxg_{1};
    size_t activeUberblockIndex_{0};
    std::vector<Uberblock> uberblocks_;
    std::shared_ptr<MetaslabGroup> metaslabGroup_;
    std::map<std::string, std::shared_ptr<ZfsDataset>> datasets_;
    std::map<uint64_t, TrackedBlockChecksum> blockChecksums_;
};

} // namespace titanzfs
