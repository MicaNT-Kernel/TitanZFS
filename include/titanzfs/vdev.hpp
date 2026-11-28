#pragma once

#include "titanzfs/types.hpp"
#include "titanzfs/fletcher4.hpp"
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace titanzfs {

class IVdev {
public:
    virtual ~IVdev() = default;
    [[nodiscard]] virtual uint64_t getGuid() const noexcept = 0;
    [[nodiscard]] virtual const std::string& getName() const noexcept = 0;
    [[nodiscard]] virtual VdevState getState() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getTotalCapacity() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getAvailableCapacity() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getReadErrors() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getWriteErrors() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getChecksumErrors() const noexcept = 0;

    virtual Status read(uint64_t offset, size_t size, void* buffer, const Checksum256* verifyChecksum = nullptr) = 0;
    virtual Status write(uint64_t offset, size_t size, const void* buffer) = 0;
    virtual Status flush() { return Status::Success; }
};

// ============================================================================
// Disk Leaf VDEV
// ============================================================================

class DiskVdev : public IVdev {
public:
    DiskVdev(uint64_t guid, std::string name, std::shared_ptr<IBlockDevice> dev)
        : guid_(guid), name_(std::move(name)), dev_(std::move(dev)) {}

    [[nodiscard]] uint64_t getGuid() const noexcept override { return guid_; }
    [[nodiscard]] const std::string& getName() const noexcept override { return name_; }
    
    [[nodiscard]] VdevState getState() const noexcept override {
        if (!dev_ || !dev_->isOnline()) return VdevState::Faulted;
        return state_;
    }

    void setState(VdevState s) noexcept { state_ = s; }

    [[nodiscard]] uint64_t getTotalCapacity() const noexcept override {
        return dev_ ? dev_->getTotalBytes() : 0;
    }

    [[nodiscard]] uint64_t getAvailableCapacity() const noexcept override {
        return getTotalCapacity();
    }

    [[nodiscard]] uint64_t getReadErrors() const noexcept override { return readErrors_; }
    [[nodiscard]] uint64_t getWriteErrors() const noexcept override { return writeErrors_; }
    [[nodiscard]] uint64_t getChecksumErrors() const noexcept override { return checksumErrors_; }

    Status read(uint64_t offset, size_t size, void* buffer, const Checksum256* verifyChecksum = nullptr) override {
        if (size == 0) return Status::Success;
        if (!buffer) return Status::InvalidParameter;
        if (!dev_ || !dev_->isOnline() || state_ == VdevState::Faulted) {
            ++readErrors_;
            return Status::NoSuchDevice;
        }

        const uint64_t bs = dev_->getBlockSize();
        if (bs == 0) {
            ++readErrors_;
            return Status::DeviceError;
        }
        if (offset > UINT64_MAX - size) {
            return Status::InvalidParameter;
        }

        const uint64_t lba = offset / bs;
        const uint64_t byteOffset = offset % bs;
        if (size > UINT64_MAX - byteOffset || byteOffset + size > UINT64_MAX - (bs - 1)) {
            return Status::InvalidParameter;
        }
        const uint64_t blocks = (byteOffset + size + bs - 1) / bs;
        if (blocks > SIZE_MAX / bs) {
            return Status::InvalidParameter;
        }

        std::vector<uint8_t> temp(static_cast<size_t>(blocks * bs));
        Status st = dev_->readBlocks(lba, blocks, temp.data());
        if (st != Status::Success) {
            ++readErrors_;
            return st;
        }

        std::memcpy(buffer, temp.data() + byteOffset, size);

        if (verifyChecksum && !verifyChecksum->isZero()) {
            std::span<const uint8_t> span(reinterpret_cast<const uint8_t*>(buffer), size);
            if (!Fletcher4::Verify(span, *verifyChecksum)) {
                ++checksumErrors_;
                return Status::DataChecksumError;
            }
        }

        return Status::Success;
    }

    Status write(uint64_t offset, size_t size, const void* buffer) override {
        if (size == 0) return Status::Success;
        if (!buffer) return Status::InvalidParameter;
        if (!dev_ || !dev_->isOnline() || state_ == VdevState::Faulted) {
            ++writeErrors_;
            return Status::NoSuchDevice;
        }

        const uint64_t bs = dev_->getBlockSize();
        if (bs == 0) {
            ++writeErrors_;
            return Status::DeviceError;
        }
        if (offset > UINT64_MAX - size) {
            return Status::InvalidParameter;
        }

        const uint64_t lba = offset / bs;
        const uint64_t byteOffset = offset % bs;
        if (size > UINT64_MAX - byteOffset || byteOffset + size > UINT64_MAX - (bs - 1)) {
            return Status::InvalidParameter;
        }
        const uint64_t blocks = (byteOffset + size + bs - 1) / bs;
        if (blocks > SIZE_MAX / bs) {
            return Status::InvalidParameter;
        }

        if (byteOffset == 0 && size == blocks * bs) {
            Status st = dev_->writeBlocks(lba, blocks, buffer);
            if (st != Status::Success) ++writeErrors_;
            return st;
        }

        std::vector<uint8_t> temp(static_cast<size_t>(blocks * bs));
        Status st = dev_->readBlocks(lba, blocks, temp.data());
        if (st != Status::Success) {
            ++readErrors_;
            return st;
        }

        std::memcpy(temp.data() + byteOffset, buffer, size);
        st = dev_->writeBlocks(lba, blocks, temp.data());
        if (st != Status::Success) ++writeErrors_;
        return st;
    }

    Status flush() override {
        if (!dev_ || !dev_->isOnline() || state_ == VdevState::Faulted) {
            return Status::NoSuchDevice;
        }
        return dev_->flush();
    }

    [[nodiscard]] std::shared_ptr<IBlockDevice> getBlockDevice() const noexcept {
        return dev_;
    }

private:
    uint64_t guid_{0};
    std::string name_;
    std::shared_ptr<IBlockDevice> dev_;
    VdevState state_{VdevState::Online};
    uint64_t readErrors_{0};
    uint64_t writeErrors_{0};
    uint64_t checksumErrors_{0};
};

// ============================================================================
// N-Way Mirror VDEV with Self-Healing Verification
// ============================================================================

class MirrorVdev : public IVdev {
public:
    MirrorVdev(uint64_t guid, std::string name)
        : guid_(guid), name_(std::move(name)) {}

    void addChild(std::shared_ptr<IVdev> child) {
        children_.push_back(std::move(child));
    }

    [[nodiscard]] const std::vector<std::shared_ptr<IVdev>>& getChildren() const noexcept {
        return children_;
    }

    [[nodiscard]] uint64_t getGuid() const noexcept override { return guid_; }
    [[nodiscard]] const std::string& getName() const noexcept override { return name_; }

    [[nodiscard]] VdevState getState() const noexcept override {
        if (children_.empty()) return VdevState::Offline;
        size_t healthy = 0;
        for (const auto& c : children_) {
            if (c->getState() == VdevState::Online) ++healthy;
        }
        if (healthy == children_.size()) return VdevState::Online;
        if (healthy > 0) return VdevState::Degraded;
        return VdevState::Faulted;
    }

    [[nodiscard]] uint64_t getTotalCapacity() const noexcept override {
        uint64_t minCap = UINT64_MAX;
        for (const auto& c : children_) {
            minCap = std::min(minCap, c->getTotalCapacity());
        }
        return (minCap == UINT64_MAX) ? 0 : minCap;
    }

    [[nodiscard]] uint64_t getAvailableCapacity() const noexcept override {
        return getTotalCapacity();
    }

    [[nodiscard]] uint64_t getReadErrors() const noexcept override {
        uint64_t sum = 0;
        for (const auto& c : children_) sum += c->getReadErrors();
        return sum;
    }

    [[nodiscard]] uint64_t getWriteErrors() const noexcept override {
        uint64_t sum = 0;
        for (const auto& c : children_) sum += c->getWriteErrors();
        return sum;
    }

    [[nodiscard]] uint64_t getChecksumErrors() const noexcept override {
        uint64_t sum = 0;
        for (const auto& c : children_) sum += c->getChecksumErrors();
        return sum;
    }

    Status read(uint64_t offset, size_t size, void* buffer, const Checksum256* verifyChecksum = nullptr) override {
        if (children_.empty()) return Status::NoSuchDevice;

        std::vector<size_t> corruptChildren;
        bool readSuccess = false;

        for (size_t i = 0; i < children_.size(); ++i) {
            size_t idx = (readIndex_ + i) % children_.size();
            auto& child = children_[idx];

            if (child->getState() == VdevState::Faulted) continue;

            Status st = child->read(offset, size, buffer, verifyChecksum);
            if (st == Status::Success) {
                readSuccess = true;
                readIndex_ = (readIndex_ + 1) % children_.size();
                break;
            } else if (st == Status::DataChecksumError) {
                corruptChildren.push_back(idx);
            }
        }

        if (readSuccess) {
            // Self-Healing Read Repair: Write verified good data back to corrupted mirror branches
            for (size_t badIdx : corruptChildren) {
                children_[badIdx]->write(offset, size, buffer);
            }
            return Status::Success;
        }

        return Status::DataChecksumError;
    }

    Status write(uint64_t offset, size_t size, const void* buffer) override {
        if (children_.empty()) return Status::NoSuchDevice;

        size_t successCount = 0;
        for (auto& child : children_) {
            if (child->getState() == VdevState::Faulted) continue;
            if (child->write(offset, size, buffer) == Status::Success) {
                ++successCount;
            }
        }
        return (successCount > 0) ? Status::Success : Status::DeviceError;
    }

    Status flush() override {
        if (children_.empty()) return Status::NoSuchDevice;
        size_t successCount = 0;
        for (auto& child : children_) {
            if (child->getState() == VdevState::Faulted) continue;
            if (child->flush() == Status::Success) ++successCount;
        }
        return (successCount > 0) ? Status::Success : Status::DeviceError;
    }

private:
    uint64_t guid_{0};
    std::string name_;
    std::vector<std::shared_ptr<IVdev>> children_;
    size_t readIndex_{0};
};

// ============================================================================
// RAID-Z1 Dynamic Single Parity VDEV (N+1 XOR Reconstruction)
// ============================================================================

class Raidz1Vdev : public IVdev {
public:
    Raidz1Vdev(uint64_t guid, std::string name)
        : guid_(guid), name_(std::move(name)) {}

    void addChild(std::shared_ptr<IVdev> child) {
        children_.push_back(std::move(child));
    }

    [[nodiscard]] const std::vector<std::shared_ptr<IVdev>>& getChildren() const noexcept {
        return children_;
    }

    [[nodiscard]] uint64_t getGuid() const noexcept override { return guid_; }
    [[nodiscard]] const std::string& getName() const noexcept override { return name_; }

    [[nodiscard]] VdevState getState() const noexcept override {
        if (children_.size() < 3) return VdevState::Faulted;
        size_t healthy = 0;
        for (const auto& c : children_) {
            if (c->getState() == VdevState::Online) ++healthy;
        }
        if (healthy == children_.size()) return VdevState::Online;
        if (healthy == children_.size() - 1) return VdevState::Degraded;
        return VdevState::Faulted;
    }

    [[nodiscard]] uint64_t getTotalCapacity() const noexcept override {
        if (children_.size() < 3) return 0;
        uint64_t minCap = UINT64_MAX;
        for (const auto& c : children_) {
            minCap = std::min(minCap, c->getTotalCapacity());
        }
        return (minCap == UINT64_MAX) ? 0 : minCap * (children_.size() - 1);
    }

    [[nodiscard]] uint64_t getAvailableCapacity() const noexcept override {
        return getTotalCapacity();
    }

    [[nodiscard]] uint64_t getReadErrors() const noexcept override {
        uint64_t sum = 0;
        for (const auto& c : children_) sum += c->getReadErrors();
        return sum;
    }

    [[nodiscard]] uint64_t getWriteErrors() const noexcept override {
        uint64_t sum = 0;
        for (const auto& c : children_) sum += c->getWriteErrors();
        return sum;
    }

    [[nodiscard]] uint64_t getChecksumErrors() const noexcept override {
        uint64_t sum = 0;
        for (const auto& c : children_) sum += c->getChecksumErrors();
        return sum;
    }

    Status read(uint64_t offset, size_t size, void* buffer, const Checksum256* verifyChecksum = nullptr) override {
        if (size == 0) return Status::Success;
        if (!buffer) return Status::InvalidParameter;
        if (children_.size() < 3) return Status::NoSuchDevice;
        if (offset > UINT64_MAX - size) return Status::InvalidParameter;

        const size_t numDisks = children_.size();
        const size_t numDataDisks = numDisks - 1;
        const uint64_t stripeColSize = 4096;
        const uint64_t stripePayloadSize = stripeColSize * numDataDisks;

        std::vector<uint8_t> assembled(size, 0);
        size_t done = 0;

        while (done < size) {
            const uint64_t curOffset = offset + done;
            const uint64_t stripeIndex = curOffset / stripePayloadSize;
            const uint64_t offsetWithinStripe = curOffset % stripePayloadSize;
            const size_t dataCol = static_cast<size_t>(offsetWithinStripe / stripeColSize);
            const uint64_t colByteOffset = offsetWithinStripe % stripeColSize;
            const size_t chunk = std::min<size_t>(size - done, static_cast<size_t>(stripeColSize - colByteOffset));

            const size_t parityDisk = static_cast<size_t>(stripeIndex % numDisks);
            const size_t targetDisk = (parityDisk + 1 + dataCol) % numDisks;
            const uint64_t diskOffset = stripeIndex * stripeColSize + colByteOffset;

            const bool singleChunk = (done == 0 && chunk == size);
            const Checksum256* chunkCs = singleChunk ? verifyChecksum : nullptr;

            auto& targetVdev = children_[targetDisk];
            bool chunkOk = false;
            if (targetVdev->getState() == VdevState::Online) {
                if (targetVdev->read(diskOffset, chunk, assembled.data() + done, chunkCs) == Status::Success) {
                    chunkOk = true;
                }
            }

            if (!chunkOk) {
                // Degraded Mode: Reconstruct missing disk chunk via XOR parity
                std::vector<uint8_t> reconBuf(chunk, 0);
                std::vector<uint8_t> blockBuf(chunk, 0);
                for (size_t d = 0; d < numDisks; ++d) {
                    if (d == targetDisk) continue;
                    auto& other = children_[d];
                    if (other->getState() != VdevState::Online) {
                        return Status::DeviceError; // Double failure - cannot reconstruct single parity
                    }

                    Status st = other->read(diskOffset, chunk, blockBuf.data(), nullptr);
                    if (st != Status::Success) return Status::DeviceError;

                    for (size_t b = 0; b < chunk; ++b) {
                        reconBuf[b] ^= blockBuf[b];
                    }
                }
                std::memcpy(assembled.data() + done, reconBuf.data(), chunk);
            }

            done += chunk;
        }

        if (verifyChecksum && !verifyChecksum->isZero()) {
            std::span<const uint8_t> span(assembled.data(), size);
            if (!Fletcher4::Verify(span, *verifyChecksum)) {
                return Status::DataChecksumError;
            }
        }

        std::memcpy(buffer, assembled.data(), size);
        return Status::Success;
    }

    Status write(uint64_t offset, size_t size, const void* buffer) override {
        if (size == 0) return Status::Success;
        if (!buffer) return Status::InvalidParameter;
        if (children_.size() < 3) return Status::NoSuchDevice;
        if (offset > UINT64_MAX - size) return Status::InvalidParameter;

        const size_t numDisks = children_.size();
        const size_t numDataDisks = numDisks - 1;
        const uint64_t stripeColSize = 4096;
        const uint64_t stripePayloadSize = stripeColSize * numDataDisks;

        const auto* srcBytes = reinterpret_cast<const uint8_t*>(buffer);
        size_t done = 0;

        while (done < size) {
            const uint64_t curOffset = offset + done;
            const uint64_t stripeIndex = curOffset / stripePayloadSize;
            const uint64_t offsetWithinStripe = curOffset % stripePayloadSize;
            const size_t dataCol = static_cast<size_t>(offsetWithinStripe / stripeColSize);
            const uint64_t colByteOffset = offsetWithinStripe % stripeColSize;
            const size_t chunk = std::min<size_t>(size - done, static_cast<size_t>(stripeColSize - colByteOffset));

            const size_t parityDisk = static_cast<size_t>(stripeIndex % numDisks);
            const size_t targetDisk = (parityDisk + 1 + dataCol) % numDisks;
            const uint64_t diskOffset = stripeIndex * stripeColSize + colByteOffset;

            // Read old data and parity blocks; fail immediately on RMW read errors
            std::vector<uint8_t> oldData(chunk, 0);
            Status stOldData = children_[targetDisk]->read(diskOffset, chunk, oldData.data(), nullptr);
            if (stOldData != Status::Success) {
                return Status::DeviceError;
            }

            std::vector<uint8_t> oldParity(chunk, 0);
            Status stOldParity = children_[parityDisk]->read(diskOffset, chunk, oldParity.data(), nullptr);
            if (stOldParity != Status::Success) {
                return Status::DeviceError;
            }

            // New Parity = Old Parity ^ Old Data ^ New Data
            std::vector<uint8_t> newParity(chunk);
            const uint8_t* newBytes = srcBytes + done;
            for (size_t i = 0; i < chunk; ++i) {
                newParity[i] = oldParity[i] ^ oldData[i] ^ newBytes[i];
            }

            Status stData = children_[targetDisk]->write(diskOffset, chunk, newBytes);
            if (stData != Status::Success) {
                return Status::DeviceError;
            }

            Status stParity = children_[parityDisk]->write(diskOffset, chunk, newParity.data());
            if (stParity != Status::Success) {
                return Status::DeviceError;
            }

            done += chunk;
        }

        return Status::Success;
    }

    Status flush() override {
        if (children_.size() < 3) return Status::NoSuchDevice;
        for (auto& child : children_) {
            if (child->getState() == VdevState::Online) {
                child->flush();
            }
        }
        return Status::Success;
    }

private:
    uint64_t guid_{0};
    std::string name_;
    std::vector<std::shared_ptr<IVdev>> children_;
};

} // namespace titanzfs
