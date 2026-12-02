#pragma once

#include "titanzfs/types.hpp"
#include "titanzfs/fletcher4.hpp"
#include "titanzfs/compression.hpp"
#include <map>
#include <vector>
#include <string>
#include <cstring>
#include <iostream>
#include <mutex>
#include <functional>
#include <algorithm>

namespace titanzfs {

inline constexpr uint64_t MAX_ZFS_STREAM_FILE_SIZE  = 256ULL * 1024 * 1024; // 256 MiB per file cap
inline constexpr uint64_t MAX_ZFS_STREAM_FILE_COUNT = 1000000ULL;

struct ZfsFile {
    std::string name;
    std::vector<uint8_t> data;
    bool isDirectory{false};
    uint64_t birthTxg{1};
    uint64_t modificationTxg{1};
    uint64_t objectId{0};
    DnodePhys dnode{};
    bool onDiskCommitted{false};
    bool dirty{true};
    bool dataCorrupted{false};
};

// ============================================================================
// On-Wire Stream Serialization Protocol (zfs send / zfs recv)
// ============================================================================

#pragma pack(push, 1)
struct ZfsStreamHeader {
    uint64_t magic{0x5A46535354524D31ULL}; // "ZFSSTRM1" (Stream signature)
    uint64_t fileCount{0};
    uint64_t streamBirthTxg{0};
    Checksum256 streamChecksum{};
};

struct ZfsStreamFileRecord {
    uint32_t pathLength{0};
    uint32_t isDirectory{0};
    uint64_t uncompressedSize{0};
    uint64_t payloadSize{0};
    uint64_t compType{0};
    Checksum256 payloadChecksum{};
};
#pragma pack(pop)

class ZfsDataset {
public:
    using DnodeReadFn    = std::function<Status(const DnodePhys&, std::vector<uint8_t>&)>;
    using DnodeExtentsFn = std::function<Status(const DnodePhys&, std::vector<BlockPointer>&, std::vector<BlockPointer>*)>;

    explicit ZfsDataset(std::string name) : name_(std::move(name)) {}

    [[nodiscard]] std::recursive_mutex& getMutex() const noexcept { return mutex_; }

    [[nodiscard]] const std::string& getName() const noexcept { return name_; }

    // Pool binding callbacks for direct-from-disk verified DMU reads
    void setDiskCallbacks(DnodeReadFn reader, DnodeExtentsFn extentsFn) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        dnodeReader_ = std::move(reader);
        dnodeExtents_ = std::move(extentsFn);
    }

    // Dataset properties
    [[nodiscard]] uint64_t getDatasetId() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return datasetId_;
    }
    void setDatasetId(uint64_t id) noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        datasetId_ = id;
    }

    [[nodiscard]] uint64_t getCreationTxg() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return creationTxg_;
    }
    void setCreationTxg(uint64_t txg) noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        creationTxg_ = txg;
    }

    [[nodiscard]] bool isCompressionEnabled() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return compressionEnabled_;
    }
    void setCompressionEnabled(bool enabled) noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        compressionEnabled_ = enabled;
        dirty_ = true;
    }

    [[nodiscard]] uint32_t getRecordSize() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return recordSize_;
    }
    void setRecordSize(uint32_t bytes) noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (bytes >= ZFS_BLOCK_SIZE && bytes <= SPA_MAXBLOCKSIZE && (bytes % ZFS_BLOCK_SIZE) == 0) {
            recordSize_ = bytes;
            dirty_ = true;
        }
    }

    [[nodiscard]] uint64_t getChecksumType() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return checksumType_;
    }
    void setChecksumType(uint64_t cksumType) noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (cksumType == BP_CKSUM_FLETCHER4 || cksumType == BP_CKSUM_SHA256) {
            checksumType_ = cksumType;
            dirty_ = true;
        }
    }

    [[nodiscard]] bool isDirty() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return dirty_;
    }
    void setDirty(bool dirty) noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        dirty_ = dirty;
    }

    // ------------------------------------------------------------------------
    // ZPL File & Directory Operations
    // ------------------------------------------------------------------------

    Status createDirectory(const std::string& path, uint64_t currentTxg = 1) {
        return createFile(path, true, currentTxg);
    }

    Status createFile(const std::string& path, bool isDir, uint64_t currentTxg) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (path.empty()) return Status::InvalidParameter;
        if (files_.contains(path)) return Status::ObjectNameCollision;
        files_[path] = ZfsFile{
            .name = path,
            .data = {},
            .isDirectory = isDir,
            .birthTxg = currentTxg,
            .modificationTxg = currentTxg
        };
        dirty_ = true;
        return Status::Success;
    }

    Status writeFile(const std::string& path, const void* buffer, size_t size, uint64_t currentTxg) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (path.empty()) return Status::InvalidParameter;
        if (size > 0 && !buffer) return Status::InvalidParameter;
        if (size > MAX_ZFS_STREAM_FILE_SIZE) return Status::InvalidParameter;

        auto it = files_.find(path);
        if (it == files_.end()) {
            files_[path] = ZfsFile{
                .name = path,
                .data = {},
                .isDirectory = false,
                .birthTxg = currentTxg,
                .modificationTxg = currentTxg
            };
            it = files_.find(path);
        }

        if (it->second.isDirectory) return Status::AccessDenied;

        if (size == 0) {
            it->second.data.clear();
        } else {
            const auto* bytes = reinterpret_cast<const uint8_t*>(buffer);
            it->second.data.assign(bytes, bytes + size);
        }
        it->second.modificationTxg = currentTxg;
        it->second.dirty = true;
        it->second.onDiskCommitted = false;
        it->second.dataCorrupted = false;
        dirty_ = true;
        return Status::Success;
    }

    Status readFile(const std::string& path, void* buffer, size_t bufSize, size_t& bytesRead) const {
        bytesRead = 0;
        DnodePhys dnodeCopy{};
        DnodeReadFn readerCopy;
        bool useDiskRead = false;

        {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            auto it = files_.find(path);
            if (it == files_.end()) return Status::ObjectNameNotFound;
            if (it->second.isDirectory) return Status::AccessDenied;

            if (it->second.onDiskCommitted && !it->second.dirty && dnodeReader_) {
                dnodeCopy = it->second.dnode;
                readerCopy = dnodeReader_;
                useDiskRead = true;
            } else {
                bytesRead = std::min(bufSize, it->second.data.size());
                if (bytesRead > 0 && buffer) {
                    std::memcpy(buffer, it->second.data.data(), bytesRead);
                }
                return Status::Success;
            }
        }

        // Perform Fletcher-4 verified read directly from backing VDEV outside ds mutex (prevents lock inversion)
        if (useDiskRead) {
            std::vector<uint8_t> diskData;
            Status st = readerCopy(dnodeCopy, diskData);
            if (st != Status::Success) {
                return st;
            }
            bytesRead = std::min(bufSize, diskData.size());
            if (bytesRead > 0 && buffer) {
                std::memcpy(buffer, diskData.data(), bytesRead);
            }
            return Status::Success;
        }
        return Status::ObjectNameNotFound;
    }

    // Convenience overload returning exact file bytes (verified from disk when committed)
    Status readFile(const std::string& path, std::vector<uint8_t>& outData) const {
        outData.clear();
        DnodePhys dnodeCopy{};
        DnodeReadFn readerCopy;
        bool useDiskRead = false;

        {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            auto it = files_.find(path);
            if (it == files_.end()) return Status::ObjectNameNotFound;
            if (it->second.isDirectory) return Status::AccessDenied;

            if (it->second.onDiskCommitted && !it->second.dirty && dnodeReader_) {
                dnodeCopy = it->second.dnode;
                readerCopy = dnodeReader_;
                useDiskRead = true;
            } else {
                outData = it->second.data;
                return Status::Success;
            }
        }

        if (useDiskRead) {
            return readerCopy(dnodeCopy, outData);
        }
        return Status::ObjectNameNotFound;
    }

    Status readSnapshotFile(const std::string& snapName, const std::string& path, void* buffer, size_t bufSize, size_t& bytesRead) const {
        bytesRead = 0;
        std::vector<uint8_t> data;
        Status st = readSnapshotFile(snapName, path, data);
        if (st != Status::Success) return st;
        bytesRead = std::min(bufSize, data.size());
        if (bytesRead > 0 && buffer) {
            std::memcpy(buffer, data.data(), bytesRead);
        }
        return Status::Success;
    }

    Status readSnapshotFile(const std::string& snapName, const std::string& path, std::vector<uint8_t>& outData) const {
        outData.clear();
        DnodePhys dnodeCopy{};
        DnodeReadFn readerCopy;
        bool useDiskRead = false;

        {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            auto snapIt = snapshots_.find(snapName);
            if (snapIt == snapshots_.end()) return Status::ObjectNameNotFound;
            auto fit = snapIt->second.find(path);
            if (fit == snapIt->second.end()) return Status::ObjectNameNotFound;
            if (fit->second.isDirectory) return Status::AccessDenied;

            if (fit->second.onDiskCommitted && !fit->second.dirty && dnodeReader_) {
                dnodeCopy = fit->second.dnode;
                readerCopy = dnodeReader_;
                useDiskRead = true;
            } else {
                outData = fit->second.data;
                return Status::Success;
            }
        }

        if (useDiskRead) {
            return readerCopy(dnodeCopy, outData);
        }
        return Status::ObjectNameNotFound;
    }

    [[nodiscard]] bool fileExists(const std::string& path) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return files_.contains(path);
    }

    [[nodiscard]] bool isDirectory(const std::string& path) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto it = files_.find(path);
        return (it != files_.end()) && it->second.isDirectory;
    }

    [[nodiscard]] bool snapshotFileExists(const std::string& snapName, const std::string& path) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto snapIt = snapshots_.find(snapName);
        if (snapIt == snapshots_.end()) return false;
        return snapIt->second.contains(path);
    }

    Status removeFile(const std::string& path) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto it = files_.find(path);
        if (it == files_.end()) return Status::ObjectNameNotFound;
        files_.erase(it);
        dirty_ = true;
        return Status::Success;
    }

    Status deleteFile(const std::string& path) {
        return removeFile(path);
    }

    Status renameFile(const std::string& oldPath, const std::string& newPath,
                      uint64_t currentTxg = 0, bool replaceIfExists = false) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (oldPath.empty() || newPath.empty()) return Status::InvalidParameter;
        if (oldPath == newPath) return Status::Success;

        auto it = files_.find(oldPath);
        if (it == files_.end()) return Status::ObjectNameNotFound;

        if (files_.contains(newPath) && !replaceIfExists) {
            return Status::ObjectNameCollision;
        }

        ZfsFile moved = std::move(it->second);
        const bool wasDir = moved.isDirectory;
        files_.erase(it);

        moved.name = newPath;
        if (currentTxg > 0) {
            moved.modificationTxg = currentTxg;
        }
        files_[newPath] = std::move(moved);

        // If renaming a directory, also relocate all nested descendant entries cleanly
        if (wasDir) {
            const std::string oldPrefix = oldPath + "/";
            const std::string newPrefix = newPath + "/";
            std::vector<std::string> childKeys;
            for (const auto& [k, _] : files_) {
                if (k.rfind(oldPrefix, 0) == 0) {
                    childKeys.push_back(k);
                }
            }
            for (const auto& oldKey : childKeys) {
                auto cit = files_.find(oldKey);
                if (cit == files_.end()) continue;
                std::string newKey = newPrefix + oldKey.substr(oldPrefix.size());
                ZfsFile child = std::move(cit->second);
                files_.erase(cit);
                child.name = newKey;
                if (currentTxg > 0) child.modificationTxg = currentTxg;
                files_[newKey] = std::move(child);
            }
        }

        dirty_ = true;
        return Status::Success;
    }

    // Retrieve on-disk L0 data (and optional L1/L2 indirect) BlockPointers for a committed file
    Status getFileBlockPointers(const std::string& path,
                                std::vector<BlockPointer>& outDataBps,
                                std::vector<BlockPointer>* outIndirectBps = nullptr) const {
        outDataBps.clear();
        if (outIndirectBps) outIndirectBps->clear();

        DnodePhys dnodeCopy{};
        DnodeExtentsFn extentsFnCopy;
        {
            std::lock_guard<std::recursive_mutex> lock(mutex_);
            auto it = files_.find(path);
            if (it == files_.end()) return Status::ObjectNameNotFound;
            if (!it->second.onDiskCommitted || !dnodeExtents_) return Status::InvalidParameter;
            dnodeCopy = it->second.dnode;
            extentsFnCopy = dnodeExtents_;
        }
        return extentsFnCopy(dnodeCopy, outDataBps, outIndirectBps);
    }

    // ------------------------------------------------------------------------
    // O(1) Instantaneous CoW Snapshots
    // ------------------------------------------------------------------------

    Status createSnapshot(const std::string& snapName, uint64_t currentTxg) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (snapName.empty()) return Status::InvalidParameter;
        if (snapshots_.contains(snapName)) return Status::ObjectNameCollision;
        snapshots_[snapName] = files_;
        snapshotTxgs_[snapName] = currentTxg;
        snapshotObjsetBps_.erase(snapName);
        dirty_ = true;
        return Status::Success;
    }

    // Atomic Snapshot Rollback
    Status rollbackSnapshot(const std::string& snapName) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto it = snapshots_.find(snapName);
        if (it == snapshots_.end()) return Status::ObjectNameNotFound;
        files_ = it->second;
        dirty_ = true;
        return Status::Success;
    }

    Status destroySnapshot(const std::string& snapName) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto it = snapshots_.find(snapName);
        if (it == snapshots_.end()) return Status::ObjectNameNotFound;
        snapshots_.erase(it);
        snapshotTxgs_.erase(snapName);
        snapshotObjsetBps_.erase(snapName);
        dirty_ = true;
        return Status::Success;
    }

    [[nodiscard]] const std::map<std::string, std::map<std::string, ZfsFile>>& getSnapshots() const noexcept {
        return snapshots_;
    }

    [[nodiscard]] const std::map<std::string, uint64_t>& getSnapshotTxgs() const noexcept {
        return snapshotTxgs_;
    }

    [[nodiscard]] const std::map<std::string, ZfsFile>& getFiles() const noexcept {
        return files_;
    }

    // Internal mutable accessors used by ZfsPool TXG commit & cold import (caller holds pool + ds mutexes)
    std::map<std::string, ZfsFile>& getFilesMutable() noexcept { return files_; }
    std::map<std::string, std::map<std::string, ZfsFile>>& getSnapshotsMutable() noexcept { return snapshots_; }
    std::map<std::string, uint64_t>& getSnapshotTxgsMutable() noexcept { return snapshotTxgs_; }
    std::map<std::string, BlockPointer>& getSnapshotObjsetBpsMutable() noexcept { return snapshotObjsetBps_; }
    [[nodiscard]] const BlockPointer& getActiveObjsetBp() const noexcept { return activeObjsetBp_; }
    void setActiveObjsetBp(const BlockPointer& bp) noexcept { activeObjsetBp_ = bp; }

    [[nodiscard]] uint64_t getUsedBytes() const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        uint64_t total = 0;
        for (const auto& [_, f] : files_) {
            total += f.onDiskCommitted ? f.dnode.logicalSize : f.data.size();
        }
        return total;
    }

    [[nodiscard]] std::string getMountPoint() const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return mountPoint_;
    }

    void setMountPoint(std::string mp) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        mountPoint_ = std::move(mp);
        dirty_ = true;
    }

    // ------------------------------------------------------------------------
    // ZFS Send: Serialize Snapshot to Compressed, Checksummed Binary Stream
    // ------------------------------------------------------------------------
    Status sendSnapshot(const std::string& snapName, std::vector<uint8_t>& outStream) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        const std::map<std::string, ZfsFile>* pFiles = nullptr;
        uint64_t birthTxg = 1;

        if (snapName.empty() || snapName == "$ACTIVE$") {
            pFiles = &files_;
        } else {
            auto snapIt = snapshots_.find(snapName);
            if (snapIt == snapshots_.end()) return Status::ObjectNameNotFound;
            pFiles = &snapIt->second;
            auto txgIt = snapshotTxgs_.find(snapName);
            if (txgIt != snapshotTxgs_.end()) birthTxg = txgIt->second;
        }

        const auto& snapFiles = *pFiles;
        outStream.clear();

        ZfsStreamHeader hdr{};
        hdr.fileCount = snapFiles.size();
        hdr.streamBirthTxg = birthTxg;

        const size_t hdrOffset = 0;
        outStream.resize(sizeof(ZfsStreamHeader));

        for (const auto& [path, f] : snapFiles) {
            std::vector<uint8_t> loadedData;
            std::span<const uint8_t> rawSpan;
            if (!f.isDirectory) {
                if (!f.data.empty()) {
                    rawSpan = std::span<const uint8_t>(f.data.data(), f.data.size());
                } else if (f.onDiskCommitted && !f.dirty && f.dnode.logicalSize > 0 && dnodeReader_) {
                    Status rdSt = dnodeReader_(f.dnode, loadedData);
                    if (rdSt != Status::Success) return rdSt;
                    rawSpan = std::span<const uint8_t>(loadedData.data(), loadedData.size());
                }
            }

            std::vector<uint8_t> payload;
            uint64_t compType = BP_COMP_OFF;

            if (!f.isDirectory && !rawSpan.empty()) {
                CompressionEngine::CompressBlock(rawSpan, payload, compType);
            }

            Checksum256 payloadCs{};
            if (!payload.empty()) {
                payloadCs = Fletcher4::Compute(payload);
            }

            ZfsStreamFileRecord rec{
                .pathLength = static_cast<uint32_t>(path.size()),
                .isDirectory = f.isDirectory ? 1u : 0u,
                .uncompressedSize = rawSpan.size(),
                .payloadSize = payload.size(),
                .compType = compType,
                .payloadChecksum = payloadCs
            };

            const size_t recOff = outStream.size();
            outStream.resize(recOff + sizeof(rec));
            std::memcpy(outStream.data() + recOff, &rec, sizeof(rec));

            const size_t pathOff = outStream.size();
            outStream.resize(pathOff + path.size());
            if (!path.empty()) {
                std::memcpy(outStream.data() + pathOff, path.data(), path.size());
            }

            if (!payload.empty()) {
                const size_t dataOff = outStream.size();
                outStream.resize(dataOff + payload.size());
                std::memcpy(outStream.data() + dataOff, payload.data(), payload.size());
            }
        }

        std::span<const uint8_t> bodySpan(outStream.data() + sizeof(ZfsStreamHeader), outStream.size() - sizeof(ZfsStreamHeader));
        hdr.streamChecksum = Fletcher4::Compute(bodySpan);
        std::memcpy(outStream.data() + hdrOffset, &hdr, sizeof(ZfsStreamHeader));

        return Status::Success;
    }

    // ------------------------------------------------------------------------
    // ZFS Recv: Ingest & Deserialize Stream with Bit-Flip Verification
    // ------------------------------------------------------------------------
    Status receiveStream(std::span<const uint8_t> inStream) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (inStream.size() < sizeof(ZfsStreamHeader)) return Status::BufferTooSmall;

        ZfsStreamHeader hdr{};
        std::memcpy(&hdr, inStream.data(), sizeof(ZfsStreamHeader));

        if (hdr.magic != 0x5A46535354524D31ULL) return Status::InvalidParameter;
        if (hdr.fileCount > MAX_ZFS_STREAM_FILE_COUNT) return Status::InvalidParameter;

        std::span<const uint8_t> bodySpan(inStream.data() + sizeof(ZfsStreamHeader), inStream.size() - sizeof(ZfsStreamHeader));
        Checksum256 expectedStreamCs = hdr.streamChecksum;
        if (!Fletcher4::Verify(bodySpan, expectedStreamCs)) {
            return Status::DataChecksumError;
        }

        std::map<std::string, ZfsFile> parsedFiles;
        uint64_t cumulativeUncompressedBytes = 0;
        size_t cursor = sizeof(ZfsStreamHeader);
        for (uint64_t i = 0; i < hdr.fileCount; ++i) {
            if (inStream.size() - cursor < sizeof(ZfsStreamFileRecord)) {
                return Status::BufferTooSmall;
            }

            ZfsStreamFileRecord rec{};
            std::memcpy(&rec, inStream.data() + cursor, sizeof(rec));
            cursor += sizeof(rec);

            if (rec.pathLength == 0 || rec.pathLength > 4096 || rec.pathLength > inStream.size() - cursor) {
                return Status::InvalidParameter;
            }
            const size_t remainingAfterPath = (inStream.size() - cursor) - rec.pathLength;
            if (rec.payloadSize > remainingAfterPath) {
                return Status::BufferTooSmall;
            }
            if (rec.uncompressedSize > MAX_ZFS_STREAM_FILE_SIZE) {
                return Status::InvalidParameter;
            }
            if (rec.uncompressedSize > MAX_ZFS_STREAM_FILE_SIZE - cumulativeUncompressedBytes) {
                return Status::InvalidParameter;
            }
            if ((rec.payloadSize == 0 && rec.uncompressedSize > 0) ||
                (rec.payloadSize > 0 && rec.uncompressedSize == 0)) {
                return Status::InvalidParameter;
            }
            if (rec.isDirectory != 0 && (rec.payloadSize > 0 || rec.uncompressedSize > 0)) {
                return Status::InvalidParameter;
            }

            std::string path(reinterpret_cast<const char*>(inStream.data() + cursor), rec.pathLength);
            cursor += rec.pathLength;

            std::vector<uint8_t> fileData;
            if (rec.payloadSize > 0) {
                std::span<const uint8_t> payloadSpan(inStream.data() + cursor, static_cast<size_t>(rec.payloadSize));
                Checksum256 expectedPayloadCs = rec.payloadChecksum;
                if (!Fletcher4::Verify(payloadSpan, expectedPayloadCs)) {
                    return Status::DataChecksumError;
                }

                fileData.resize(static_cast<size_t>(rec.uncompressedSize));
                Status decompSt = CompressionEngine::DecompressBlock(payloadSpan, fileData, rec.compType);
                if (decompSt != Status::Success) return decompSt;

                cursor += static_cast<size_t>(rec.payloadSize);
                cumulativeUncompressedBytes += rec.uncompressedSize;
            }

            parsedFiles[path] = ZfsFile{
                .name = path,
                .data = std::move(fileData),
                .isDirectory = (rec.isDirectory != 0),
                .birthTxg = hdr.streamBirthTxg,
                .modificationTxg = hdr.streamBirthTxg
            };
        }

        for (auto& [p, f] : parsedFiles) {
            files_[p] = std::move(f);
        }
        dirty_ = true;
        return Status::Success;
    }

    Status receiveSnapshotStream(const std::string& snapName, uint64_t snapTxg, std::span<const uint8_t> inStream) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (inStream.empty()) {
            snapshots_[snapName] = {};
            snapshotTxgs_[snapName] = snapTxg;
            snapshotObjsetBps_.erase(snapName);
            dirty_ = true;
            return Status::Success;
        }
        ZfsDataset tmp("tmp");
        Status st = tmp.receiveStream(inStream);
        if (st != Status::Success) return st;
        snapshots_[snapName] = tmp.getFiles();
        snapshotTxgs_[snapName] = snapTxg;
        snapshotObjsetBps_.erase(snapName);
        dirty_ = true;
        return Status::Success;
    }

private:
    mutable std::recursive_mutex mutex_;
    std::string name_;
    std::string mountPoint_{};
    uint64_t datasetId_{0};
    uint64_t creationTxg_{1};
    bool compressionEnabled_{true};
    uint32_t recordSize_{ZFS_DEFAULT_RECORDSIZE};
    uint64_t checksumType_{BP_CKSUM_FLETCHER4};
    bool dirty_{true};
    BlockPointer activeObjsetBp_{};
    std::map<std::string, ZfsFile> files_;
    std::map<std::string, std::map<std::string, ZfsFile>> snapshots_;
    std::map<std::string, uint64_t> snapshotTxgs_;
    std::map<std::string, BlockPointer> snapshotObjsetBps_;
    DnodeReadFn dnodeReader_;
    DnodeExtentsFn dnodeExtents_;
};

} // namespace titanzfs
