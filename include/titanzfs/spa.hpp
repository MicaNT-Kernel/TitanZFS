#pragma once

#include "titanzfs/types.hpp"
#include "titanzfs/fletcher4.hpp"
#include "titanzfs/compression.hpp"
#include "titanzfs/nvlist.hpp"
#include "titanzfs/vdev.hpp"
#include "titanzfs/dmu.hpp"
#include "titanzfs/metaslab.hpp"
#include <vector>
#include <memory>
#include <map>
#include <set>
#include <string>
#include <mutex>
#include <ctime>
#include <cstring>
#include <algorithm>
#include <utility>

namespace titanzfs {

// ============================================================================
// On-Disk SPA / MOS / DSL / ZPL Binary Structures
// ============================================================================

inline constexpr uint64_t MOS_ROOT_MAGIC      = 0x5A46534D4F533031ULL; // "ZFSMOS01"
inline constexpr uint64_t SPACEMAP_PHYS_MAGIC = 0x5A4653534D415031ULL; // "ZFSSMAP1"
inline constexpr uint64_t DATASET_DIR_MAGIC   = 0x5A46534453445231ULL; // "ZFSDSDR1"
inline constexpr uint64_t SNAPSHOT_DIR_MAGIC  = 0x5A4653534E415031ULL; // "ZFSSNAP1"
inline constexpr uint64_t OBJSET_PHYS_MAGIC   = 0x5A46534F424A5331ULL; // "ZFSOBJS1"
inline constexpr uint64_t ZAP_DIR_MAGIC       = 0x5A46535A41503031ULL; // "ZFSZAP01"

inline constexpr uint64_t MAX_ONDISK_DATASETS  = 4096ULL;
inline constexpr uint64_t MAX_ONDISK_SNAPSHOTS = 4096ULL;
inline constexpr uint64_t MAX_ONDISK_OBJECTS   = 1000000ULL;
inline constexpr uint64_t MAX_ONDISK_EXTENTS   = 1000000ULL;

#pragma pack(push, 1)

struct MosRootPhys {
    uint64_t     magic{MOS_ROOT_MAGIC};
    uint64_t     version{SPA_VERSION};
    uint64_t     poolGuid{0};
    uint64_t     txg{0};
    uint64_t     nextObjectId{1};
    uint64_t     datasetCount{0};
    uint64_t     metaslabCount{0};
    uint64_t     dataStartBlock{0};
    uint64_t     dataEndBlock{0};
    uint64_t     nextDatasetId{1};
    BlockPointer spaceMapBp{};
    BlockPointer datasetDirBp{};
    char         poolName[128]{};
    char         vdevType[32]{};
    uint8_t      reserved[16]{};
};
static_assert(sizeof(MosRootPhys) == 512, "MosRootPhys must be exactly 512 bytes");

struct SpaceMapPhysHeader {
    uint64_t magic{SPACEMAP_PHYS_MAGIC};
    uint64_t metaslabCount{0};
    uint64_t readyToFreeCount{0};
    uint64_t pendingFreeCount{0};
};
static_assert(sizeof(SpaceMapPhysHeader) == 32, "SpaceMapPhysHeader must be 32 bytes");

struct MetaslabDescPhys {
    uint64_t id{0};
    uint64_t startBlock{0};
    uint64_t totalBlocks{0};
    uint64_t freeExtentCount{0};
};
static_assert(sizeof(MetaslabDescPhys) == 32, "MetaslabDescPhys must be 32 bytes");

struct DiskExtentPhys {
    uint64_t startBlock{0};
    uint64_t lengthBlocks{0};
};
static_assert(sizeof(DiskExtentPhys) == 16, "DiskExtentPhys must be 16 bytes");

struct DatasetDirHeader {
    uint64_t magic{DATASET_DIR_MAGIC};
    uint64_t datasetCount{0};
};
static_assert(sizeof(DatasetDirHeader) == 16, "DatasetDirHeader must be 16 bytes");

struct DatasetEntryPhys {
    uint64_t     datasetId{0};
    uint64_t     creationTxg{1};
    uint64_t     snapshotCount{0};
    uint32_t     nameLen{0};
    uint32_t     mountPointLen{0};
    uint32_t     compressionEnabled{1};
    uint32_t     recordSize{ZFS_DEFAULT_RECORDSIZE};
    BlockPointer activeObjsetBp{};
    BlockPointer snapshotDirBp{};
};
static_assert(sizeof(DatasetEntryPhys) == 296, "DatasetEntryPhys must be 296 bytes");

struct SnapshotDirHeader {
    uint64_t magic{SNAPSHOT_DIR_MAGIC};
    uint64_t snapshotCount{0};
};
static_assert(sizeof(SnapshotDirHeader) == 16, "SnapshotDirHeader must be 16 bytes");

struct SnapshotEntryPhys {
    uint64_t     snapTxg{0};
    uint32_t     nameLen{0};
    uint32_t     reserved{0};
    BlockPointer objsetBp{};
};
static_assert(sizeof(SnapshotEntryPhys) == 144, "SnapshotEntryPhys must be 144 bytes");

struct ObjsetPhys {
    uint64_t     magic{OBJSET_PHYS_MAGIC};
    uint64_t     txg{0};
    uint64_t     objectCount{0};
    uint64_t     reserved{0};
    BlockPointer dnodeArrayBp{};
    BlockPointer zapDirBp{};
};
static_assert(sizeof(ObjsetPhys) == 288, "ObjsetPhys must be 288 bytes");

struct ZapDirHeader {
    uint64_t magic{ZAP_DIR_MAGIC};
    uint64_t entryCount{0};
};
static_assert(sizeof(ZapDirHeader) == 16, "ZapDirHeader must be 16 bytes");

struct ZapEntryPhys {
    uint64_t objectId{0};
    uint32_t isDirectory{0};
    uint32_t pathLen{0};
};
static_assert(sizeof(ZapEntryPhys) == 16, "ZapEntryPhys must be 16 bytes");

#pragma pack(pop)

struct TrackedBlockChecksum {
    size_t size{0};
    Checksum256 checksum{};
};

// ============================================================================
// ZFS Storage Pool Allocator (SPA) — Full Persistent On-Disk CoW Engine
// ============================================================================

class ZfsPool {
    struct ImportTag {};

public:
    // Create and format a brand-new persistent ZFS pool on rootVdev (writes L0-L3 labels + TXG 1)
    ZfsPool(std::string name, std::shared_ptr<IVdev> rootVdev)
        : name_(std::move(name)), rootVdev_(std::move(rootVdev)) {
        detectVdevTypeAndGuid();
        initializeMetaslabs();
        initializeOnDiskPool();
    }

    // Convenience factory for creating a new pool
    static std::shared_ptr<ZfsPool> createPool(std::string name, std::shared_ptr<IVdev> rootVdev, Status* outStatus = nullptr) {
        if (!rootVdev || name.empty()) {
            if (outStatus) *outStatus = Status::InvalidParameter;
            return nullptr;
        }
        auto pool = std::make_shared<ZfsPool>(std::move(name), std::move(rootVdev));
        if (outStatus) *outStatus = Status::Success;
        return pool;
    }

    // Cold Import / Open / Mount purely from backing Vdev/IBlockDevice(s) with ZERO RAM state
    static std::shared_ptr<ZfsPool> importPool(std::shared_ptr<IVdev> rootVdev, Status* outStatus = nullptr,
                                               bool eagerReadFileData = true) {
        auto setSt = [&](Status s) { if (outStatus) *outStatus = s; };
        if (!rootVdev) {
            setSt(Status::NoSuchDevice);
            return nullptr;
        }
        const uint64_t totalBytes = rootVdev->getTotalCapacity();
        if (totalBytes < VDEV_LABEL_COUNT * VDEV_LABEL_SIZE) {
            setSt(Status::InvalidParameter);
            return nullptr;
        }

        // 1. Scan all 4 Vdev Labels (L0, L1, L2, L3) across all mirror legs if applicable
        std::vector<IVdev*> scanTargets;
        if (auto mir = std::dynamic_pointer_cast<MirrorVdev>(rootVdev)) {
            for (const auto& c : mir->getChildren()) {
                if (c && c->getState() != VdevState::Faulted) scanTargets.push_back(c.get());
            }
        }
        if (scanTargets.empty()) {
            scanTargets.push_back(rootVdev.get());
        }

        NvList validConfig;
        bool hasValidConfig = false;
        std::vector<Uberblock> candidates;

        std::vector<uint8_t> physBuf(static_cast<size_t>(VDEV_PHYS_SIZE));
        std::vector<uint8_t> ubRingBuf(static_cast<size_t>(VDEV_UBERBLOCK_RING_BYTES));

        for (IVdev* target : scanTargets) {
            const uint64_t devBytes = target->getTotalCapacity();
            if (devBytes < VDEV_LABEL_COUNT * VDEV_LABEL_SIZE) continue;

            for (uint32_t lbl = 0; lbl < VDEV_LABEL_COUNT; ++lbl) {
                const uint64_t lblOff = VdevLabelOffset(devBytes, lbl);

                // Read & Fletcher-4 verify vdev_phys NVList
                if (target->read(lblOff + VDEV_PHYS_OFFSET, physBuf.size(), physBuf.data(), nullptr) == Status::Success) {
                    if (Fletcher4::VerifyZioEck(physBuf)) {
                        NvList parsed;
                        std::span<const uint8_t> nvlSpan(physBuf.data(), physBuf.size() - sizeof(ZioEck));
                        if (NvList::decode(nvlSpan, parsed) && parsed.getString("name").has_value()) {
                            if (!hasValidConfig) {
                                validConfig = std::move(parsed);
                                hasValidConfig = true;
                            }
                        }
                    }
                }

                // Scan all 128 Uberblock ring slots, skipping any corrupted uberblocks
                if (target->read(lblOff + VDEV_UBERBLOCK_OFFSET, ubRingBuf.size(), ubRingBuf.data(), nullptr) == Status::Success) {
                    for (size_t slot = 0; slot < UBERBLOCK_RING_SLOTS; ++slot) {
                        std::span<const uint8_t> ubSpan(ubRingBuf.data() + (slot * UBERBLOCK_SIZE), UBERBLOCK_SIZE);
                        Uberblock ub{};
                        std::memcpy(&ub, ubSpan.data(), sizeof(Uberblock));
                        if (ub.magic != UBERBLOCK_MAGIC_LE && ub.magic != UBERBLOCK_MAGIC) continue;
                        if (ub.version != SPA_VERSION || ub.txg == 0) continue;
                        if (!Fletcher4::VerifyZioEck(ubSpan)) continue; // Corrupt uberblock skipped!
                        candidates.push_back(ub);
                    }
                }
            }
        }

        if (candidates.empty()) {
            setSt(Status::DataChecksumError);
            return nullptr;
        }

        // Deduplicate & sort candidates by descending TXG (highest valid TXG first)
        std::sort(candidates.begin(), candidates.end(), [](const Uberblock& a, const Uberblock& b) {
            if (a.txg != b.txg) return a.txg > b.txg;
            return a.timestamp > b.timestamp;
        });

        // Try candidates from highest TXG downward until MOS + SpaceMap + DatasetDir verify cleanly
        for (size_t ci = 0; ci < candidates.size(); ++ci) {
            const Uberblock& ub = candidates[ci];
            if (ci > 0 &&
                candidates[ci - 1].txg == ub.txg &&
                candidates[ci - 1].rootBp.dva[0].offset == ub.rootBp.dva[0].offset &&
                candidates[ci - 1].rootBp.checksum == ub.rootBp.checksum) {
                continue; // Identical duplicate from sibling label
            }

            if (ub.rootBp.isHole()) continue;

            // Read & verify MOS root block
            std::vector<uint8_t> mosBytes;
            if (readBlockRaw(*rootVdev, ub.rootBp, mosBytes) != Status::Success || mosBytes.size() < sizeof(MosRootPhys)) {
                continue;
            }
            MosRootPhys mos{};
            std::memcpy(&mos, mosBytes.data(), sizeof(MosRootPhys));
            if (mos.magic != MOS_ROOT_MAGIC || mos.version != SPA_VERSION) continue;
            if (mos.datasetCount > MAX_ONDISK_DATASETS) continue;

            // Read & verify SpaceMap block
            std::vector<uint8_t> smBytes;
            if (mos.spaceMapBp.isHole() || readBlockRaw(*rootVdev, mos.spaceMapBp, smBytes) != Status::Success) {
                continue;
            }

            // Read & verify DatasetDir block
            std::vector<uint8_t> dsDirBytes;
            if (mos.datasetDirBp.isHole() || readBlockRaw(*rootVdev, mos.datasetDirBp, dsDirBytes) != Status::Success) {
                continue;
            }

            // Construct empty pool instance for hydration
            std::string poolName = readFixedString(mos.poolName, sizeof(mos.poolName));
            if (poolName.empty() && hasValidConfig) {
                if (auto n = validConfig.getString("name")) poolName = *n;
            }
            std::string vtype = readFixedString(mos.vdevType, sizeof(mos.vdevType));

            auto pool = std::shared_ptr<ZfsPool>(new ZfsPool(ImportTag{}, std::move(poolName), rootVdev));
            pool->poolGuid_ = mos.poolGuid;
            pool->vdevType_ = vtype.empty() ? pool->inferVdevType() : vtype;
            pool->currentTxg_ = ub.txg;
            pool->nextObjectId_ = std::max<uint64_t>(1, mos.nextObjectId);
            pool->nextDatasetId_ = std::max<uint64_t>(1, mos.nextDatasetId);
            pool->uberblocks_.assign(UBERBLOCK_RING_SLOTS, Uberblock{});
            pool->activeUberblockIndex_ = static_cast<size_t>(ub.txg % UBERBLOCK_RING_SLOTS);
            pool->uberblocks_[pool->activeUberblockIndex_] = ub;

            // Reconstruct device paths from NVList if available
            if (hasValidConfig) {
                if (const NvList* tree = validConfig.getNvList("vdev_tree")) {
                    if (const auto* children = tree->getNvListArray("children")) {
                        for (const auto& c : *children) {
                            if (auto p = c.getString("path")) pool->devPaths_.push_back(*p);
                        }
                    } else if (auto p = tree->getString("path")) {
                        pool->devPaths_.push_back(*p);
                    }
                }
            }

            // Reconstruct MetaslabGroup & deferred free queues from SpaceMapPhys
            if (pool->hydrateSpaceMap(mos, smBytes) != Status::Success) {
                continue;
            }

            // Track MOS + SpaceMap + DatasetDir as live extents
            pool->recordExtent(pool->prevLiveExtents_, ub.rootBp);
            pool->recordExtent(pool->prevLiveExtents_, mos.spaceMapBp);
            pool->recordExtent(pool->prevLiveExtents_, mos.datasetDirBp);

            // Reconstruct all Datasets, Snapshots, Directories, Files & live extent map
            if (pool->hydrateDatasets(dsDirBytes, eagerReadFileData) != Status::Success) {
                continue;
            }

            setSt(Status::Success);
            return pool;
        }

        setSt(Status::DataChecksumError);
        return nullptr;
    }

    static std::shared_ptr<ZfsPool> openPool(std::shared_ptr<IVdev> rootVdev, Status* outStatus = nullptr) {
        return importPool(std::move(rootVdev), outStatus);
    }

    static std::shared_ptr<ZfsPool> mount(std::shared_ptr<IVdev> rootVdev, Status* outStatus = nullptr) {
        return importPool(std::move(rootVdev), outStatus);
    }

    // Automatically inspect Vdev Labels on raw IBlockDevice(s), rebuild Vdev topology from NVList, and cold-import
    static std::shared_ptr<ZfsPool> importPoolFromDevices(
        const std::vector<std::shared_ptr<IBlockDevice>>& devices,
        Status* outStatus = nullptr
    ) {
        auto setSt = [&](Status s) { if (outStatus) *outStatus = s; };
        if (devices.empty()) {
            setSt(Status::NoSuchDevice);
            return nullptr;
        }

        // Read NVList config from the first online device with a valid label
        NvList config;
        bool foundConfig = false;
        for (const auto& dev : devices) {
            if (!dev || !dev->isOnline()) continue;
            auto tmpVdev = std::make_shared<DiskVdev>(0, dev->getDeviceName(), dev);
            if (readLabelConfig(*tmpVdev, config) == Status::Success) {
                foundConfig = true;
                break;
            }
        }

        std::string vdevType = "disk";
        uint64_t rootGuid = 0x500;
        std::vector<uint64_t> childGuids;

        if (foundConfig) {
            if (const NvList* tree = config.getNvList("vdev_tree")) {
                if (auto t = tree->getString("type")) vdevType = *t;
                if (auto g = tree->getUint64("guid")) rootGuid = *g;
                if (const auto* children = tree->getNvListArray("children")) {
                    for (const auto& c : *children) {
                        childGuids.push_back(c.getUint64("guid").value_or(0));
                    }
                }
            }
        } else if (devices.size() == 2) {
            vdevType = "mirror";
        } else if (devices.size() >= 3) {
            vdevType = "raidz1";
        }

        std::shared_ptr<IVdev> rootVdev;
        if (vdevType == "mirror" && devices.size() >= 2) {
            auto mir = std::make_shared<MirrorVdev>(rootGuid, "mirror-0");
            for (size_t i = 0; i < devices.size(); ++i) {
                const uint64_t cguid = (i < childGuids.size() && childGuids[i] != 0) ? childGuids[i] : (0x401 + i);
                mir->addChild(std::make_shared<DiskVdev>(cguid, devices[i]->getDeviceName(), devices[i]));
            }
            rootVdev = mir;
        } else if ((vdevType == "raidz" || vdevType == "raidz1") && devices.size() >= 3) {
            auto rz = std::make_shared<Raidz1Vdev>(rootGuid, "raidz1-0");
            for (size_t i = 0; i < devices.size(); ++i) {
                const uint64_t cguid = (i < childGuids.size() && childGuids[i] != 0) ? childGuids[i] : (0x301 + i);
                rz->addChild(std::make_shared<DiskVdev>(cguid, devices[i]->getDeviceName(), devices[i]));
            }
            rootVdev = rz;
        } else {
            const uint64_t dguid = (!childGuids.empty() && childGuids[0] != 0) ? childGuids[0] : rootGuid;
            rootVdev = std::make_shared<DiskVdev>(dguid, devices[0]->getDeviceName(), devices[0]);
        }

        return importPool(rootVdev, outStatus);
    }

    // Inspect a Vdev's labels (L0-L3) and decode the first Fletcher-4-valid NVList pool configuration
    static Status readLabelConfig(IVdev& vdev, NvList& outConfig) {
        std::vector<IVdev*> targets;
        if (auto* mir = dynamic_cast<MirrorVdev*>(&vdev)) {
            for (const auto& c : mir->getChildren()) {
                if (c && c->getState() != VdevState::Faulted) targets.push_back(c.get());
            }
        }
        if (targets.empty()) {
            targets.push_back(&vdev);
        }

        std::vector<uint8_t> physBuf(static_cast<size_t>(VDEV_PHYS_SIZE));
        for (IVdev* target : targets) {
            const uint64_t totalBytes = target->getTotalCapacity();
            if (totalBytes < VDEV_LABEL_COUNT * VDEV_LABEL_SIZE) continue;
            for (uint32_t lbl = 0; lbl < VDEV_LABEL_COUNT; ++lbl) {
                const uint64_t lblOff = VdevLabelOffset(totalBytes, lbl);
                if (target->read(lblOff + VDEV_PHYS_OFFSET, physBuf.size(), physBuf.data(), nullptr) != Status::Success) {
                    continue;
                }
                if (!Fletcher4::VerifyZioEck(physBuf)) continue;
                std::span<const uint8_t> nvlSpan(physBuf.data(), physBuf.size() - sizeof(ZioEck));
                if (NvList::decode(nvlSpan, outConfig)) {
                    return Status::Success;
                }
            }
        }
        return Status::DataChecksumError;
    }

    [[nodiscard]] std::recursive_mutex& getMutex() const noexcept { return mutex_; }
    [[nodiscard]] const std::string& getName() const noexcept { return name_; }
    [[nodiscard]] uint64_t getPoolGuid() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return poolGuid_;
    }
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
        labelsConfigDirty_ = true;
    }
    [[nodiscard]] std::vector<std::string> getDevicePaths() const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return devPaths_;
    }
    void setDevicePaths(std::vector<std::string> paths) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        devPaths_ = std::move(paths);
        labelsConfigDirty_ = true;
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

    // ========================================================================
    // Real CoW Transaction Group (TXG) Commit Engine
    // ========================================================================
    Status syncTransactionGroup() {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!rootVdev_) return Status::NoSuchDevice;

        const uint64_t nextTxg = currentTxg_ + 1;

        // Handle tiny (<= 1 MiB) test devices with no usable data space between L0/L1 and L2/L3
        if (!metaslabGroup_ || metaslabGroup_->getTotalUsableBlocks() == 0) {
            Uberblock ub{};
            ub.magic = UBERBLOCK_MAGIC_LE;
            ub.version = SPA_VERSION;
            ub.txg = nextTxg;
            ub.guidSum = computeGuidSum();
            ub.timestamp = static_cast<uint64_t>(std::time(nullptr));
            sealUberblock(ub);

            Status st = writeUberblockToAllLabels(ub);
            if (st != Status::Success && rootVdev_->getTotalCapacity() >= sizeof(Uberblock)) {
                const uint64_t slotOff = (nextTxg % UBERBLOCK_RING_SLOTS) * UBERBLOCK_SIZE;
                st = rootVdev_->write(slotOff, sizeof(Uberblock), &ub);
            }
            if (st != Status::Success) return st;

            currentTxg_ = nextTxg;
            activeUberblockIndex_ = static_cast<size_t>(currentTxg_ % UBERBLOCK_RING_SLOTS);
            uberblocks_[activeUberblockIndex_] = ub;
            rootVdev_->flush();
            return Status::Success;
        }

        return commitTxgInternal(nextTxg);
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

    [[nodiscard]] uint64_t getLiveExtentBlockCount() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        uint64_t total = 0;
        for (const auto& [startBlk, cnt] : prevLiveExtents_) {
            (void)startBlk;
            total += cnt;
        }
        return total;
    }

    [[nodiscard]] uint64_t getDeferredFreeBlockCount() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        uint64_t total = 0;
        for (const auto& [startBlk, cnt] : readyToFree_) {
            (void)startBlk;
            total += cnt;
        }
        for (const auto& [startBlk, cnt] : pendingFree_) {
            (void)startBlk;
            total += cnt;
        }
        return total;
    }

    // Dataset Management
    Status createDataset(const std::string& dsName) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (dsName.empty()) return Status::InvalidParameter;
        if (datasets_.contains(dsName)) return Status::ObjectNameCollision;
        auto ds = std::make_shared<ZfsDataset>(dsName);
        ds->setDatasetId(nextDatasetId_++);
        ds->setCreationTxg(currentTxg_);
        attachDatasetCallbacks(*ds);
        datasets_[dsName] = std::move(ds);
        return Status::Success;
    }

    Status destroyDataset(const std::string& dsName) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto it = datasets_.find(dsName);
        if (it == datasets_.end()) return Status::ObjectNameNotFound;
        datasets_.erase(it);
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

    // Direct Fletcher-4 verified read of a committed Dnode's full logical payload
    Status readDnodeData(const DnodePhys& dnode, std::vector<uint8_t>& outData) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!rootVdev_) return Status::NoSuchDevice;
        return readDnodeDataRaw(*rootVdev_, dnode, outData);
    }

    // Retrieve all L0 data BlockPointers (and optional L1/L2 indirect BlockPointers) of a Dnode
    Status collectDnodeBlockPointers(const DnodePhys& dnode,
                                     std::vector<BlockPointer>& outL0Bps,
                                     std::vector<BlockPointer>* outIndirectBps = nullptr) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!rootVdev_) return Status::NoSuchDevice;
        return collectDnodeBpsRaw(*rootVdev_, dnode, outL0Bps, outIndirectBps);
    }

    // ========================================================================
    // Real On-Disk Bit-Rot Scrub & 2-Disk Mirror Self-Healing Engine
    // ========================================================================
    Status scrubPool(uint64_t& blocksScrubbed, uint64_t& errorsRepaired) {
        uint64_t errorsDetected = 0;
        return scrubPool(blocksScrubbed, errorsRepaired, errorsDetected);
    }

    Status scrubPool(uint64_t& blocksScrubbed, uint64_t& errorsRepaired, uint64_t& errorsDetected) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        blocksScrubbed = 0;
        errorsRepaired = 0;
        errorsDetected = 0;

        if (!rootVdev_) return Status::NoSuchDevice;

        Status overallStatus = Status::Success;
        auto mirrorVdev = std::dynamic_pointer_cast<MirrorVdev>(rootVdev_);

        auto scrubExternalCsBlock = [&](uint64_t offset, size_t size, const Checksum256& expectedCs,
                                        uint64_t cksumType, std::vector<uint8_t>* outGoodBytes) -> Status {
            if (size == 0) return Status::Success;
            if (mirrorVdev) {
                const auto& children = mirrorVdev->getChildren();
                std::vector<uint8_t> goodBuf(size);
                bool foundGood = false;
                std::vector<size_t> corruptLegs;

                for (size_t i = 0; i < children.size(); ++i) {
                    if (children[i]->getState() == VdevState::Faulted) continue;
                    std::vector<uint8_t> legBuf(size);
                    Status st = (cksumType == BP_CKSUM_SHA256)
                        ? children[i]->read(offset, size, legBuf.data(), nullptr)
                        : children[i]->read(offset, size, legBuf.data(), &expectedCs);
                    if (st == Status::Success && cksumType == BP_CKSUM_SHA256) {
                        if (!Sha256::Verify(legBuf, expectedCs)) {
                            st = Status::DataChecksumError;
                        }
                    }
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
                        if (children[badIdx]->write(offset, size, goodBuf.data()) == Status::Success) {
                            ++errorsRepaired;
                        } else {
                            ++errorsDetected;
                            overallStatus = Status::DeviceError;
                        }
                    }
                    if (outGoodBytes) *outGoodBytes = std::move(goodBuf);
                    return Status::Success;
                } else {
                    ++errorsDetected;
                    overallStatus = Status::DataChecksumError;
                    return Status::DataChecksumError;
                }
            } else {
                std::vector<uint8_t> buf(size);
                const uint64_t cksumErrsBefore = rootVdev_->getChecksumErrors();
                Status st = (cksumType == BP_CKSUM_SHA256)
                    ? rootVdev_->read(offset, size, buf.data(), nullptr)
                    : rootVdev_->read(offset, size, buf.data(), &expectedCs);
                const uint64_t cksumErrsAfter = rootVdev_->getChecksumErrors();
                if (st == Status::Success && cksumType == BP_CKSUM_SHA256) {
                    if (!Sha256::Verify(buf, expectedCs)) {
                        st = Status::DataChecksumError;
                    }
                }

                if (st == Status::Success) {
                    ++blocksScrubbed;
                    if (cksumErrsAfter > cksumErrsBefore) {
                        errorsRepaired += (cksumErrsAfter - cksumErrsBefore);
                    }
                    if (outGoodBytes) *outGoodBytes = std::move(buf);
                    return Status::Success;
                } else {
                    ++errorsDetected;
                    overallStatus = (st == Status::DataChecksumError) ? Status::DataChecksumError : st;
                    return st;
                }
            }
        };

        // 1. Scrub all 4 Vdev Labels (L0-L3: vdev_phys NVList + full 128-slot Uberblock Ring)
        //    with cross-mirror AND cross-label redundancy self-healing!
        const uint64_t totalBytes = rootVdev_->getTotalCapacity();
        if (totalBytes >= VDEV_LABEL_COUNT * VDEV_LABEL_SIZE) {
            std::vector<IVdev*> legs;
            if (mirrorVdev) {
                for (const auto& c : mirrorVdev->getChildren()) {
                    if (c && c->getState() != VdevState::Faulted) legs.push_back(c.get());
                }
            } else {
                legs.push_back(rootVdev_.get());
            }

            if (!legs.empty()) {
                // 1a. Vdev Label vdev_phys NVList across all (leg, L0..L3)
                std::vector<uint8_t> goodPhysBuf;
                std::vector<std::pair<IVdev*, uint64_t>> corruptPhysLocs;
                for (uint32_t lbl = 0; lbl < VDEV_LABEL_COUNT; ++lbl) {
                    for (IVdev* leg : legs) {
                        const uint64_t legBytes = leg->getTotalCapacity();
                        if (legBytes < VDEV_LABEL_COUNT * VDEV_LABEL_SIZE) continue;
                        const uint64_t off = VdevLabelOffset(legBytes, lbl) + VDEV_PHYS_OFFSET;
                        std::vector<uint8_t> physBuf(static_cast<size_t>(VDEV_PHYS_SIZE));
                        Status st = leg->read(off, physBuf.size(), physBuf.data(), nullptr);
                        NvList parsedCheck;
                        const bool ok = (st == Status::Success) &&
                                        Fletcher4::VerifyZioEck(physBuf) &&
                                        NvList::decode(std::span<const uint8_t>(physBuf.data(), physBuf.size() - sizeof(ZioEck)), parsedCheck) &&
                                        parsedCheck.getString("name").has_value();
                        if (ok) {
                            if (goodPhysBuf.empty()) goodPhysBuf = std::move(physBuf);
                        } else if (st == Status::Success) {
                            corruptPhysLocs.emplace_back(leg, off);
                        }
                    }
                }
                if (!goodPhysBuf.empty()) {
                    blocksScrubbed += VDEV_LABEL_COUNT;
                    for (const auto& [leg, off] : corruptPhysLocs) {
                        if (leg->write(off, goodPhysBuf.size(), goodPhysBuf.data()) == Status::Success) {
                            ++errorsRepaired;
                        } else {
                            ++errorsDetected;
                            overallStatus = Status::DeviceError;
                        }
                    }
                } else {
                    errorsDetected += VDEV_LABEL_COUNT;
                    overallStatus = Status::DataChecksumError;
                }

                // 1b. Full 128-slot Uberblock Ring across all (leg, L0..L3)
                const size_t activeSlot = static_cast<size_t>(currentTxg_ % UBERBLOCK_RING_SLOTS);
                struct RingCopy {
                    IVdev* leg{nullptr};
                    uint64_t ringBaseOff{0};
                    std::vector<uint8_t> ringBuf;
                };
                std::vector<RingCopy> rings;
                rings.reserve(legs.size() * VDEV_LABEL_COUNT);
                for (uint32_t lbl = 0; lbl < VDEV_LABEL_COUNT; ++lbl) {
                    for (IVdev* leg : legs) {
                        const uint64_t legBytes = leg->getTotalCapacity();
                        if (legBytes < VDEV_LABEL_COUNT * VDEV_LABEL_SIZE) continue;
                        RingCopy rc;
                        rc.leg = leg;
                        rc.ringBaseOff = VdevLabelOffset(legBytes, lbl) + VDEV_UBERBLOCK_OFFSET;
                        rc.ringBuf.resize(static_cast<size_t>(VDEV_UBERBLOCK_RING_BYTES));
                        if (leg->read(rc.ringBaseOff, rc.ringBuf.size(), rc.ringBuf.data(), nullptr) == Status::Success) {
                            rings.push_back(std::move(rc));
                        }
                    }
                }

                // Active uberblock slot (mandatory valid & matching currentTxg_)
                std::vector<uint8_t> goodActiveUb;
                std::vector<size_t> corruptActiveRings;
                for (size_t rIdx = 0; rIdx < rings.size(); ++rIdx) {
                    std::span<const uint8_t> ubSpan(rings[rIdx].ringBuf.data() + activeSlot * UBERBLOCK_SIZE, UBERBLOCK_SIZE);
                    Uberblock ub{};
                    std::memcpy(&ub, ubSpan.data(), sizeof(Uberblock));
                    const bool ok = Fletcher4::VerifyZioEck(ubSpan) &&
                                    (ub.magic == UBERBLOCK_MAGIC_LE || ub.magic == UBERBLOCK_MAGIC) &&
                                    ub.version == SPA_VERSION &&
                                    ub.txg == currentTxg_;
                    if (ok) {
                        if (goodActiveUb.empty()) goodActiveUb.assign(ubSpan.begin(), ubSpan.end());
                    } else {
                        corruptActiveRings.push_back(rIdx);
                    }
                }
                if (!goodActiveUb.empty()) {
                    blocksScrubbed += VDEV_LABEL_COUNT;
                    for (size_t rIdx : corruptActiveRings) {
                        const uint64_t off = rings[rIdx].ringBaseOff + static_cast<uint64_t>(activeSlot) * UBERBLOCK_SIZE;
                        if (rings[rIdx].leg->write(off, goodActiveUb.size(), goodActiveUb.data()) == Status::Success) {
                            ++errorsRepaired;
                        } else {
                            ++errorsDetected;
                            overallStatus = Status::DeviceError;
                        }
                    }
                } else {
                    errorsDetected += VDEV_LABEL_COUNT;
                    overallStatus = Status::DataChecksumError;
                }

                // Non-active historical / unused Uberblock Ring slots: heal any bit-rot from sibling copies
                for (size_t slot = 0; slot < UBERBLOCK_RING_SLOTS; ++slot) {
                    if (slot == activeSlot) continue;
                    bool anyNonZero = false;
                    bool anyAllZero = false;
                    uint64_t bestTxg = 0;
                    std::vector<uint8_t> bestSlotUb;

                    for (const auto& rc : rings) {
                        std::span<const uint8_t> ubSpan(rc.ringBuf.data() + slot * UBERBLOCK_SIZE, UBERBLOCK_SIZE);
                        if (CompressionEngine::IsAllZero(ubSpan)) {
                            anyAllZero = true;
                            continue;
                        }
                        anyNonZero = true;
                        Uberblock ub{};
                        std::memcpy(&ub, ubSpan.data(), sizeof(Uberblock));
                        if (Fletcher4::VerifyZioEck(ubSpan) &&
                            (ub.magic == UBERBLOCK_MAGIC_LE || ub.magic == UBERBLOCK_MAGIC) &&
                            ub.version == SPA_VERSION && ub.txg > 0 && ub.txg <= currentTxg_) {
                            if (bestSlotUb.empty() || ub.txg > bestTxg) {
                                bestTxg = ub.txg;
                                bestSlotUb.assign(ubSpan.begin(), ubSpan.end());
                            }
                        }
                    }

                    if (!anyNonZero) continue; // Unused slot across all labels/legs

                    std::vector<uint8_t> canonicalSlot;
                    if (!bestSlotUb.empty()) {
                        canonicalSlot = std::move(bestSlotUb);
                    } else if (anyAllZero) {
                        canonicalSlot.assign(UBERBLOCK_SIZE, 0);
                    } else {
                        continue;
                    }

                    for (const auto& rc : rings) {
                        const uint8_t* ptr = rc.ringBuf.data() + slot * UBERBLOCK_SIZE;
                        if (std::memcmp(ptr, canonicalSlot.data(), UBERBLOCK_SIZE) != 0) {
                            const uint64_t off = rc.ringBaseOff + static_cast<uint64_t>(slot) * UBERBLOCK_SIZE;
                            if (rc.leg->write(off, UBERBLOCK_SIZE, canonicalSlot.data()) == Status::Success) {
                                ++errorsRepaired;
                            } else {
                                ++errorsDetected;
                                overallStatus = Status::DeviceError;
                            }
                        }
                    }
                }
            }
        }

        // 2. Full On-Disk Merkle Tree Scrub starting from active Uberblock::rootBp
        std::set<uint64_t> scrubbedOffsets;

        auto scrubBp = [&](const BlockPointer& bp, std::vector<uint8_t>* outLogical) -> Status {
            if (bp.isHole()) {
                if (outLogical) outLogical->clear();
                return Status::Success;
            }
            const uint32_t asizeBlocks = bp.dva[0].getAsize();
            const uint64_t physBytes = static_cast<uint64_t>(asizeBlocks) * ZFS_BLOCK_SIZE;
            const uint64_t lsize = GetLogicalSize(bp);
            const uint64_t psize = GetPhysicalSize(bp);
            const uint64_t cksumType = GetChecksumType(bp);
            if (physBytes == 0 || physBytes > SPA_MAXBLOCKSIZE || psize > physBytes || lsize > SPA_MAXBLOCKSIZE) {
                ++errorsDetected;
                overallStatus = Status::DataChecksumError;
                return Status::DataChecksumError;
            }

            const uint64_t off = bp.dva[0].offset;
            Checksum256 expectedCs = bp.checksum;
            std::vector<uint8_t> physBuf;

            if (!scrubbedOffsets.contains(off)) {
                scrubbedOffsets.insert(off);
                Status st = scrubExternalCsBlock(off, static_cast<size_t>(physBytes), expectedCs, cksumType, &physBuf);
                if (st != Status::Success) return st;
            } else if (outLogical) {
                // Already verified & healed earlier in this scrub; read clean copy to continue tree traversal
                return readBlockRaw(*rootVdev_, bp, *outLogical);
            }

            if (outLogical) {
                outLogical->resize(static_cast<size_t>(lsize));
                std::span<const uint8_t> payloadSpan(physBuf.data(), static_cast<size_t>(psize));
                Status decSt = CompressionEngine::DecompressBlock(payloadSpan, *outLogical, GetCompressionType(bp));
                if (decSt != Status::Success) {
                    ++errorsDetected;
                    overallStatus = Status::DataChecksumError;
                    return decSt;
                }
            }
            return Status::Success;
        };

        auto scrubDnodeBlocks = [&](const DnodePhys& dnode) {
            if (dnode.maxBlkId == 0 || dnode.logicalSize == 0) return;
            if (dnode.nLevels == 1) {
                for (size_t i = 0; i < DN_NBLKPTR; ++i) {
                    BlockPointer bp = dnode.blkptr[i];
                    if (!bp.isHole()) scrubBp(bp, nullptr);
                }
            } else if (dnode.nLevels == 2) {
                for (size_t i = 0; i < DN_NBLKPTR; ++i) {
                    BlockPointer l1Bp = dnode.blkptr[i];
                    if (l1Bp.isHole()) continue;
                    std::vector<uint8_t> l1Bytes;
                    if (scrubBp(l1Bp, &l1Bytes) == Status::Success) {
                        const size_t count = l1Bytes.size() / sizeof(BlockPointer);
                        for (size_t j = 0; j < count; ++j) {
                            BlockPointer l0Bp{};
                            std::memcpy(&l0Bp, l1Bytes.data() + j * sizeof(BlockPointer), sizeof(BlockPointer));
                            if (!l0Bp.isHole()) scrubBp(l0Bp, nullptr);
                        }
                    }
                }
            } else if (dnode.nLevels == 3) {
                for (size_t i = 0; i < DN_NBLKPTR; ++i) {
                    BlockPointer l2Bp = dnode.blkptr[i];
                    if (l2Bp.isHole()) continue;
                    std::vector<uint8_t> l2Bytes;
                    if (scrubBp(l2Bp, &l2Bytes) == Status::Success) {
                        const size_t l1Count = l2Bytes.size() / sizeof(BlockPointer);
                        for (size_t j = 0; j < l1Count; ++j) {
                            BlockPointer l1Bp{};
                            std::memcpy(&l1Bp, l2Bytes.data() + j * sizeof(BlockPointer), sizeof(BlockPointer));
                            if (l1Bp.isHole()) continue;
                            std::vector<uint8_t> l1Bytes;
                            if (scrubBp(l1Bp, &l1Bytes) == Status::Success) {
                                const size_t l0Count = l1Bytes.size() / sizeof(BlockPointer);
                                for (size_t k = 0; k < l0Count; ++k) {
                                    BlockPointer l0Bp{};
                                    std::memcpy(&l0Bp, l1Bytes.data() + k * sizeof(BlockPointer), sizeof(BlockPointer));
                                    if (!l0Bp.isHole()) scrubBp(l0Bp, nullptr);
                                }
                            }
                        }
                    }
                }
            }
        };

        auto scrubObjset = [&](const BlockPointer& objsetBp) {
            if (objsetBp.isHole()) return;
            std::vector<uint8_t> objBytes;
            if (scrubBp(objsetBp, &objBytes) != Status::Success || objBytes.size() < sizeof(ObjsetPhys)) {
                return;
            }
            ObjsetPhys obj{};
            std::memcpy(&obj, objBytes.data(), sizeof(ObjsetPhys));
            if (obj.magic != OBJSET_PHYS_MAGIC) {
                ++errorsDetected;
                overallStatus = Status::DataChecksumError;
                return;
            }
            if (!obj.zapDirBp.isHole()) {
                scrubBp(obj.zapDirBp, nullptr);
            }
            if (!obj.dnodeArrayBp.isHole()) {
                std::vector<uint8_t> dnBytes;
                if (scrubBp(obj.dnodeArrayBp, &dnBytes) == Status::Success) {
                    const size_t dnCount = dnBytes.size() / sizeof(DnodePhys);
                    for (size_t i = 0; i < dnCount; ++i) {
                        DnodePhys dn{};
                        std::memcpy(&dn, dnBytes.data() + i * sizeof(DnodePhys), sizeof(DnodePhys));
                        scrubDnodeBlocks(dn);
                    }
                }
            }
        };

        const Uberblock activeUb = uberblocks_[activeUberblockIndex_];
        if (!activeUb.rootBp.isHole()) {
            std::vector<uint8_t> mosBytes;
            if (scrubBp(activeUb.rootBp, &mosBytes) == Status::Success && mosBytes.size() >= sizeof(MosRootPhys)) {
                MosRootPhys mos{};
                std::memcpy(&mos, mosBytes.data(), sizeof(MosRootPhys));
                if (mos.magic == MOS_ROOT_MAGIC) {
                    if (!mos.spaceMapBp.isHole()) {
                        scrubBp(mos.spaceMapBp, nullptr);
                    }
                    if (!mos.datasetDirBp.isHole()) {
                        std::vector<uint8_t> dsDirBytes;
                        if (scrubBp(mos.datasetDirBp, &dsDirBytes) == Status::Success &&
                            dsDirBytes.size() >= sizeof(DatasetDirHeader)) {
                            DatasetDirHeader ddh{};
                            std::memcpy(&ddh, dsDirBytes.data(), sizeof(ddh));
                            size_t cursor = sizeof(ddh);
                            if (ddh.magic == DATASET_DIR_MAGIC && ddh.datasetCount <= MAX_ONDISK_DATASETS) {
                                for (uint64_t d = 0; d < ddh.datasetCount; ++d) {
                                    if (dsDirBytes.size() - cursor < sizeof(DatasetEntryPhys)) break;
                                    DatasetEntryPhys ent{};
                                    std::memcpy(&ent, dsDirBytes.data() + cursor, sizeof(ent));
                                    cursor += sizeof(ent);
                                    const size_t strBytes = static_cast<size_t>(ent.nameLen) + static_cast<size_t>(ent.mountPointLen);
                                    if (strBytes > dsDirBytes.size() - cursor) break;
                                    cursor += strBytes;

                                    scrubObjset(ent.activeObjsetBp);

                                    if (!ent.snapshotDirBp.isHole()) {
                                        std::vector<uint8_t> snapDirBytes;
                                        if (scrubBp(ent.snapshotDirBp, &snapDirBytes) == Status::Success &&
                                            snapDirBytes.size() >= sizeof(SnapshotDirHeader)) {
                                            SnapshotDirHeader sdh{};
                                            std::memcpy(&sdh, snapDirBytes.data(), sizeof(sdh));
                                            size_t scursor = sizeof(sdh);
                                            if (sdh.magic == SNAPSHOT_DIR_MAGIC && sdh.snapshotCount <= MAX_ONDISK_SNAPSHOTS) {
                                                for (uint64_t s = 0; s < sdh.snapshotCount; ++s) {
                                                    if (snapDirBytes.size() - scursor < sizeof(SnapshotEntryPhys)) break;
                                                    SnapshotEntryPhys sent{};
                                                    std::memcpy(&sent, snapDirBytes.data() + scursor, sizeof(sent));
                                                    scursor += sizeof(sent);
                                                    if (sent.nameLen > snapDirBytes.size() - scursor) break;
                                                    scursor += sent.nameLen;
                                                    scrubObjset(sent.objsetBp);
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // 3. Verify any explicitly tracked blocks (registered via writeVerifiedBlock / registerBlockChecksum)
        for (const auto& [off, tracked] : blockChecksums_) {
            if (tracked.size == 0 || scrubbedOffsets.contains(off)) continue;
            scrubbedOffsets.insert(off);
            scrubExternalCsBlock(off, tracked.size, tracked.checksum, BP_CKSUM_FLETCHER4, nullptr);
        }

        if (errorsRepaired > 0) {
            rootVdev_->flush();
        }
        return overallStatus;
    }

private:
    ZfsPool(ImportTag, std::string name, std::shared_ptr<IVdev> rootVdev)
        : name_(std::move(name)), rootVdev_(std::move(rootVdev)) {}

    static std::string readFixedString(const char* buf, size_t maxLen) {
        size_t len = 0;
        while (len < maxLen && buf[len] != '\0') ++len;
        return std::string(buf, len);
    }

    Status refreshVdevLabelConfigs() {
        if (!rootVdev_) return Status::NoSuchDevice;
        const uint64_t totalBytes = rootVdev_->getTotalCapacity();
        if (totalBytes < VDEV_LABEL_COUNT * VDEV_LABEL_SIZE) return Status::Success;

        const NvList cfg = buildPoolConfigNvList();
        const std::vector<uint8_t> encodedNvl = cfg.encode();
        if (encodedNvl.size() > VDEV_PHYS_SIZE - sizeof(ZioEck)) {
            return Status::BufferTooSmall;
        }

        std::vector<uint8_t> physBuf(static_cast<size_t>(VDEV_PHYS_SIZE), 0);
        std::memcpy(physBuf.data(), encodedNvl.data(), encodedNvl.size());
        Fletcher4::SealZioEck(physBuf);

        for (uint32_t lbl = 0; lbl < VDEV_LABEL_COUNT; ++lbl) {
            const uint64_t lblOff = VdevLabelOffset(totalBytes, lbl);
            Status st = rootVdev_->write(lblOff + VDEV_PHYS_OFFSET, physBuf.size(), physBuf.data());
            if (st != Status::Success) return st;
        }
        labelsConfigDirty_ = false;
        return Status::Success;
    }

    [[nodiscard]] std::string inferVdevType() const {
        if (!rootVdev_) return "stripe";
        if (std::dynamic_pointer_cast<MirrorVdev>(rootVdev_)) return "mirror";
        if (std::dynamic_pointer_cast<Raidz1Vdev>(rootVdev_)) return "raidz1";
        return "disk";
    }

    void detectVdevTypeAndGuid() {
        vdevType_ = inferVdevType();
        // Deterministic yet unique-per-pool GUID derived from pool name + root vdev GUID + timestamp
        uint64_t h = 0xCBF29CE484222325ULL;
        for (unsigned char c : name_) {
            h ^= c;
            h *= 0x100000001B3ULL;
        }
        h ^= (rootVdev_ ? rootVdev_->getGuid() : 0x1337ULL);
        h ^= static_cast<uint64_t>(std::time(nullptr)) << 16;
        poolGuid_ = (h == 0) ? 0x5A4653504F4F4C01ULL : h;
    }

    [[nodiscard]] uint64_t computeGuidSum() const noexcept {
        if (!rootVdev_) return 0x1337ULL;
        uint64_t sum = rootVdev_->getGuid();
        if (auto mir = std::dynamic_pointer_cast<MirrorVdev>(rootVdev_)) {
            for (const auto& c : mir->getChildren()) sum ^= c->getGuid();
        } else if (auto rz = std::dynamic_pointer_cast<Raidz1Vdev>(rootVdev_)) {
            for (const auto& c : rz->getChildren()) sum ^= c->getGuid();
        }
        return sum;
    }

    void attachDatasetCallbacks(ZfsDataset& ds) {
        // Note: callbacks reference `this` pool; ZfsDataset is owned by ZfsPool::datasets_.
        // Using raw pointer avoids shared_ptr reference cycles while ZfsPool owns its datasets.
        ZfsPool* poolPtr = this;
        ds.setDiskCallbacks(
            [poolPtr](const DnodePhys& dn, std::vector<uint8_t>& out) -> Status {
                return poolPtr->readDnodeData(dn, out);
            },
            [poolPtr](const DnodePhys& dn, std::vector<BlockPointer>& outL0, std::vector<BlockPointer>* outInd) -> Status {
                return poolPtr->collectDnodeBlockPointers(dn, outL0, outInd);
            }
        );
    }

    static void sealUberblock(Uberblock& ub) noexcept {
        std::span<uint8_t> ubBytes(reinterpret_cast<uint8_t*>(&ub), sizeof(Uberblock));
        Fletcher4::SealZioEck(ubBytes);
    }

    // Build real ZFS NVList pool & vdev_tree configuration
    [[nodiscard]] NvList buildPoolConfigNvList() const {
        NvList cfg;
        cfg.setUint64("version", SPA_VERSION);
        cfg.setString("name", name_);
        cfg.setUint64("state", 0); // POOL_STATE_ACTIVE
        cfg.setUint64("txg", currentTxg_);
        cfg.setUint64("pool_guid", poolGuid_);
        cfg.setUint64("top_guid", rootVdev_ ? rootVdev_->getGuid() : 0);
        cfg.setUint64("guid", rootVdev_ ? rootVdev_->getGuid() : 0);
        cfg.setUint64("vdev_children", 1);

        NvList vdevTree;
        const std::string treeType = (vdevType_ == "stripe") ? "disk" : vdevType_;
        vdevTree.setString("type", treeType);
        vdevTree.setUint64("id", 0);
        vdevTree.setUint64("guid", rootVdev_ ? rootVdev_->getGuid() : 0);
        vdevTree.setUint64("ashift", 12);
        vdevTree.setUint64("asize", metaslabGroup_ ? (metaslabGroup_->getTotalUsableBlocks() * ZFS_BLOCK_SIZE) : 0);

        if (auto mir = std::dynamic_pointer_cast<MirrorVdev>(rootVdev_)) {
            vdevTree.setString("type", "mirror");
            std::vector<NvList> kids;
            const auto& children = mir->getChildren();
            for (size_t i = 0; i < children.size(); ++i) {
                NvList child;
                child.setString("type", "disk");
                child.setUint64("id", i);
                child.setUint64("guid", children[i]->getGuid());
                child.setString("path", (i < devPaths_.size()) ? devPaths_[i] : children[i]->getName());
                child.setUint64("ashift", 12);
                kids.push_back(std::move(child));
            }
            vdevTree.setNvListArray("children", std::move(kids));
        } else if (auto rz = std::dynamic_pointer_cast<Raidz1Vdev>(rootVdev_)) {
            vdevTree.setString("type", "raidz1");
            vdevTree.setUint64("nparity", 1);
            std::vector<NvList> kids;
            const auto& children = rz->getChildren();
            for (size_t i = 0; i < children.size(); ++i) {
                NvList child;
                child.setString("type", "disk");
                child.setUint64("id", i);
                child.setUint64("guid", children[i]->getGuid());
                child.setString("path", (i < devPaths_.size()) ? devPaths_[i] : children[i]->getName());
                child.setUint64("ashift", 12);
                kids.push_back(std::move(child));
            }
            vdevTree.setNvListArray("children", std::move(kids));
        } else if (rootVdev_) {
            vdevTree.setString("path", !devPaths_.empty() ? devPaths_[0] : rootVdev_->getName());
        }

        cfg.setNvList("vdev_tree", std::move(vdevTree));
        return cfg;
    }

    // Write all 4 Vdev Labels (L0, L1 at start; L2, L3 at end) with NVList + ZioEck + clean Uberblock Ring
    Status writeInitialVdevLabels() {
        if (!rootVdev_) return Status::NoSuchDevice;
        const uint64_t totalBytes = rootVdev_->getTotalCapacity();
        if (totalBytes < VDEV_LABEL_COUNT * VDEV_LABEL_SIZE) {
            return Status::DiskFull;
        }

        const NvList cfg = buildPoolConfigNvList();
        const std::vector<uint8_t> encodedNvl = cfg.encode();
        if (encodedNvl.size() > VDEV_PHYS_SIZE - sizeof(ZioEck)) {
            return Status::BufferTooSmall;
        }

        // Assemble full 256 KiB label template (zeroed boot/uberblock areas + sealed vdev_phys)
        std::vector<uint8_t> labelBuf(static_cast<size_t>(VDEV_LABEL_SIZE), 0);
        std::memcpy(labelBuf.data() + VDEV_PHYS_OFFSET, encodedNvl.data(), encodedNvl.size());
        std::span<uint8_t> physSpan(labelBuf.data() + VDEV_PHYS_OFFSET, static_cast<size_t>(VDEV_PHYS_SIZE));
        Fletcher4::SealZioEck(physSpan);

        for (uint32_t lbl = 0; lbl < VDEV_LABEL_COUNT; ++lbl) {
            const uint64_t lblOff = VdevLabelOffset(totalBytes, lbl);
            Status st = rootVdev_->write(lblOff, labelBuf.size(), labelBuf.data());
            if (st != Status::Success) return st;
        }
        return Status::Success;
    }

    Status writeUberblockToAllLabels(const Uberblock& ub) {
        if (!rootVdev_) return Status::NoSuchDevice;
        const uint64_t totalBytes = rootVdev_->getTotalCapacity();
        if (totalBytes < VDEV_LABEL_COUNT * VDEV_LABEL_SIZE) {
            return Status::DiskFull;
        }
        const uint64_t slot = ub.txg % UBERBLOCK_RING_SLOTS;
        for (uint32_t lbl = 0; lbl < VDEV_LABEL_COUNT; ++lbl) {
            const uint64_t off = VdevLabelOffset(totalBytes, lbl) + VDEV_UBERBLOCK_OFFSET + (slot * UBERBLOCK_SIZE);
            Status st = rootVdev_->write(off, sizeof(Uberblock), &ub);
            if (st != Status::Success) return st;
        }
        return Status::Success;
    }

    void initializeMetaslabs() {
        uint64_t totalBlocks = 16384;
        if (rootVdev_ && rootVdev_->getTotalCapacity() > 0) {
            totalBlocks = rootVdev_->getTotalCapacity() / ZFS_BLOCK_SIZE;
        }
        metaslabGroup_ = std::make_shared<MetaslabGroup>(totalBlocks);
    }

    void initializeOnDiskPool() {
        uberblocks_.assign(UBERBLOCK_RING_SLOTS, Uberblock{});
        currentTxg_ = 0;
        activeUberblockIndex_ = 0;

        if (!rootVdev_) {
            currentTxg_ = 1;
            activeUberblockIndex_ = 1;
            uberblocks_[1].magic = UBERBLOCK_MAGIC_LE;
            uberblocks_[1].version = SPA_VERSION;
            uberblocks_[1].txg = 1;
            uberblocks_[1].guidSum = 0x1337ULL;
            uberblocks_[1].timestamp = static_cast<uint64_t>(std::time(nullptr));
            sealUberblock(uberblocks_[1]);
            return;
        }

        // Write clean 4x Vdev Labels (L0-L3)
        (void)writeInitialVdevLabels();

        // Commit initial TXG 1 (MOS + SpaceMap + empty DatasetDir + Uberblock across L0-L3)
        if (metaslabGroup_ && metaslabGroup_->getTotalUsableBlocks() > 0) {
            (void)commitTxgInternal(1);
        } else {
            currentTxg_ = 1;
            Uberblock ub{};
            ub.magic = UBERBLOCK_MAGIC_LE;
            ub.version = SPA_VERSION;
            ub.txg = 1;
            ub.guidSum = computeGuidSum();
            ub.timestamp = static_cast<uint64_t>(std::time(nullptr));
            sealUberblock(ub);
            activeUberblockIndex_ = static_cast<size_t>(1 % UBERBLOCK_RING_SLOTS);
            uberblocks_[activeUberblockIndex_] = ub;
            (void)writeUberblockToAllLabels(ub);
            rootVdev_->flush();
        }
    }

    // ------------------------------------------------------------------------
    // Block-Level CoW Allocator + Fletcher-4 Checksummed Read/Write Primitives
    // ------------------------------------------------------------------------

    static void recordExtent(std::map<uint64_t, uint64_t>& extentMap, const BlockPointer& bp) {
        if (bp.isHole()) return;
        const uint64_t startBlock = bp.dva[0].offset / ZFS_BLOCK_SIZE;
        const uint64_t count = bp.dva[0].getAsize();
        if (count > 0) {
            extentMap[startBlock] = count;
        }
    }

    Status writeBlockAt(uint64_t startBlock, uint64_t asizeBlocks,
                        std::span<const uint8_t> logicalData,
                        DmuObjectType objType, uint8_t level,
                        bool enableCompression, uint64_t birthTxg,
                        BlockPointer& outBp,
                        uint64_t cksumType = BP_CKSUM_FLETCHER4) {
        outBp = BlockPointer{};
        if (logicalData.empty()) return Status::Success;

        std::vector<uint8_t> payload;
        uint64_t compType = BP_COMP_OFF;
        if (enableCompression) {
            CompressionEngine::CompressBlock(logicalData, payload, compType);
        } else {
            payload.assign(logicalData.begin(), logicalData.end());
            compType = BP_COMP_OFF;
        }

        const uint64_t physBytes = asizeBlocks * ZFS_BLOCK_SIZE;
        if (payload.size() > physBytes) return Status::BufferTooSmall;

        std::vector<uint8_t> physBuf(static_cast<size_t>(physBytes), 0);
        std::memcpy(physBuf.data(), payload.data(), payload.size());

        const Checksum256 cs = ChecksumEngine::Compute(physBuf, cksumType);
        const uint64_t byteOffset = startBlock * ZFS_BLOCK_SIZE;

        Status st = rootVdev_->write(byteOffset, physBuf.size(), physBuf.data());
        if (st != Status::Success) return st;

        outBp.dva[0].set(0, static_cast<uint32_t>(asizeBlocks), byteOffset);
        SetCompressionType(outBp, compType);
        SetChecksumType(outBp, cksumType);
        SetObjectType(outBp, objType);
        SetBlockLevel(outBp, level);
        SetLogicalSize(outBp, logicalData.size());
        SetPhysicalSize(outBp, payload.size());
        outBp.birthTxg = birthTxg;
        outBp.fillCount = 1;
        outBp.checksum = cs;
        return Status::Success;
    }

    Status writeNewBlock(std::span<const uint8_t> logicalData,
                         DmuObjectType objType, uint8_t level,
                         bool enableCompression, uint64_t birthTxg,
                         BlockPointer& outBp,
                         std::map<uint64_t, uint64_t>& liveExtents,
                         std::vector<std::pair<uint64_t, uint64_t>>& rollbackAllocs,
                         uint64_t cksumType = BP_CKSUM_FLETCHER4) {
        outBp = BlockPointer{};
        if (logicalData.empty()) return Status::Success;

        std::vector<uint8_t> payload;
        uint64_t compType = BP_COMP_OFF;
        if (enableCompression) {
            CompressionEngine::CompressBlock(logicalData, payload, compType);
        } else {
            payload.assign(logicalData.begin(), logicalData.end());
            compType = BP_COMP_OFF;
        }

        const uint64_t asizeBlocks = (payload.size() + ZFS_BLOCK_SIZE - 1) / ZFS_BLOCK_SIZE;
        uint64_t startBlock = 0;
        if (!metaslabGroup_->allocate(asizeBlocks, startBlock)) {
            return Status::DiskFull;
        }
        rollbackAllocs.emplace_back(startBlock, asizeBlocks);

        std::vector<uint8_t> physBuf(static_cast<size_t>(asizeBlocks * ZFS_BLOCK_SIZE), 0);
        std::memcpy(physBuf.data(), payload.data(), payload.size());

        const Checksum256 cs = ChecksumEngine::Compute(physBuf, cksumType);
        const uint64_t byteOffset = startBlock * ZFS_BLOCK_SIZE;

        Status st = rootVdev_->write(byteOffset, physBuf.size(), physBuf.data());
        if (st != Status::Success) return st;

        outBp.dva[0].set(0, static_cast<uint32_t>(asizeBlocks), byteOffset);
        SetCompressionType(outBp, compType);
        SetChecksumType(outBp, cksumType);
        SetObjectType(outBp, objType);
        SetBlockLevel(outBp, level);
        SetLogicalSize(outBp, logicalData.size());
        SetPhysicalSize(outBp, payload.size());
        outBp.birthTxg = birthTxg;
        outBp.fillCount = 1;
        outBp.checksum = cs;

        liveExtents[startBlock] = asizeBlocks;
        return Status::Success;
    }

    static Status readBlockRaw(IVdev& vdev, const BlockPointer& bp, std::vector<uint8_t>& outData) {
        outData.clear();
        const uint32_t asizeBlocks = bp.dva[0].getAsize();
        const uint64_t lsize = GetLogicalSize(bp);
        const uint64_t psize = GetPhysicalSize(bp);

        if (asizeBlocks == 0) {
            if (lsize > 0 && lsize <= SPA_MAXBLOCKSIZE) {
                outData.assign(static_cast<size_t>(lsize), 0);
            }
            return Status::Success;
        }

        const uint64_t physBytes = static_cast<uint64_t>(asizeBlocks) * ZFS_BLOCK_SIZE;
        if (psize > physBytes || lsize > SPA_MAXBLOCKSIZE || physBytes > SPA_MAXBLOCKSIZE) {
            return Status::InvalidParameter;
        }

        std::vector<uint8_t> physBuf(static_cast<size_t>(physBytes));
        Checksum256 expectedCs = bp.checksum;
        const uint64_t cksumType = GetChecksumType(bp);
        Status st = Status::DataChecksumError;

        if (cksumType == BP_CKSUM_SHA256) {
            if (auto* mir = dynamic_cast<MirrorVdev*>(&vdev)) {
                const auto& children = mir->getChildren();
                std::vector<size_t> corruptLegs;
                bool foundGood = false;
                for (size_t i = 0; i < children.size(); ++i) {
                    if (!children[i] || children[i]->getState() == VdevState::Faulted) continue;
                    std::vector<uint8_t> legBuf(static_cast<size_t>(physBytes));
                    Status legSt = children[i]->read(bp.dva[0].offset, legBuf.size(), legBuf.data(), nullptr);
                    if (legSt == Status::Success && Sha256::Verify(legBuf, expectedCs)) {
                        physBuf = std::move(legBuf);
                        foundGood = true;
                        st = Status::Success;
                        break;
                    }
                    if (legSt == Status::Success) {
                        corruptLegs.push_back(i);
                    }
                }
                if (foundGood) {
                    for (size_t badIdx : corruptLegs) {
                        (void)children[badIdx]->write(bp.dva[0].offset, physBuf.size(), physBuf.data());
                    }
                }
            } else {
                st = vdev.read(bp.dva[0].offset, physBuf.size(), physBuf.data(), nullptr);
                if (st == Status::Success && !Sha256::Verify(physBuf, expectedCs)) {
                    st = Status::DataChecksumError;
                }
            }
        } else if (cksumType == BP_CKSUM_FLETCHER4) {
            st = vdev.read(bp.dva[0].offset, physBuf.size(), physBuf.data(), &expectedCs);
        } else {
            return Status::InvalidParameter;
        }
        if (st != Status::Success) return st;

        outData.resize(static_cast<size_t>(lsize));
        std::span<const uint8_t> payloadSpan(physBuf.data(), static_cast<size_t>(psize));
        return CompressionEngine::DecompressBlock(payloadSpan, outData, GetCompressionType(bp));
    }

    // ------------------------------------------------------------------------
    // Multi-Level Dnode Block Tree Writer / Reader (L0 Direct, L1 & L2 Indirect)
    // ------------------------------------------------------------------------

    Status writeDnodeData(const std::vector<uint8_t>& fileData,
                          uint32_t recordSize,
                          bool compressEnabled,
                          uint64_t birthTxg,
                          DnodePhys& dnode,
                          std::map<uint64_t, uint64_t>& liveExtents,
                          std::vector<std::pair<uint64_t, uint64_t>>& rollbackAllocs,
                          uint64_t cksumType = BP_CKSUM_FLETCHER4) {
        for (size_t i = 0; i < DN_NBLKPTR; ++i) dnode.blkptr[i] = BlockPointer{};
        dnode.logicalSize = fileData.size();
        dnode.dataBlkSize = (recordSize >= ZFS_BLOCK_SIZE && recordSize <= SPA_MAXBLOCKSIZE) ? recordSize : ZFS_DEFAULT_RECORDSIZE;
        dnode.usedBytes = 0;
        dnode.maxBlkId = 0;
        dnode.nLevels = 1;
        dnode.nBlkPtr = DN_NBLKPTR;
        dnode.indBlkShift = 12; // 4096-byte indirect blocks (32 BlockPointers each)
        dnode.checksumType = static_cast<uint8_t>(cksumType);
        dnode.compressType = compressEnabled ? static_cast<uint8_t>(BP_COMP_LZ4) : static_cast<uint8_t>(BP_COMP_OFF);

        if (fileData.empty()) return Status::Success;

        const size_t recSz = dnode.dataBlkSize;
        const size_t numBlocks = (fileData.size() + recSz - 1) / recSz;
        const size_t maxL2Blocks = DN_NBLKPTR * INDIRECT_BLKPTRS_PER_BLOCK * INDIRECT_BLKPTRS_PER_BLOCK;
        if (numBlocks > maxL2Blocks) return Status::InvalidParameter;

        std::vector<BlockPointer> l0Bps(numBlocks);
        uint64_t totalPhysBytes = 0;

        for (size_t b = 0; b < numBlocks; ++b) {
            const size_t off = b * recSz;
            const size_t len = std::min(recSz, fileData.size() - off);
            std::span<const uint8_t> slice(fileData.data() + off, len);
            Status st = writeNewBlock(slice, DmuObjectType::PlainFile, 0, compressEnabled, birthTxg,
                                      l0Bps[b], liveExtents, rollbackAllocs, cksumType);
            if (st != Status::Success) return st;
            totalPhysBytes += static_cast<uint64_t>(l0Bps[b].dva[0].getAsize()) * ZFS_BLOCK_SIZE;
        }

        if (numBlocks <= DN_NBLKPTR) {
            dnode.nLevels = 1;
            for (size_t i = 0; i < numBlocks; ++i) {
                dnode.blkptr[i] = l0Bps[i];
            }
        } else if (numBlocks <= DN_NBLKPTR * INDIRECT_BLKPTRS_PER_BLOCK) {
            dnode.nLevels = 2;
            const size_t numL1 = (numBlocks + INDIRECT_BLKPTRS_PER_BLOCK - 1) / INDIRECT_BLKPTRS_PER_BLOCK;
            for (size_t g = 0; g < numL1; ++g) {
                std::vector<uint8_t> l1Buf(ZFS_BLOCK_SIZE, 0);
                const size_t start = g * INDIRECT_BLKPTRS_PER_BLOCK;
                const size_t cnt = std::min(INDIRECT_BLKPTRS_PER_BLOCK, numBlocks - start);
                for (size_t j = 0; j < cnt; ++j) {
                    std::memcpy(l1Buf.data() + j * sizeof(BlockPointer), &l0Bps[start + j], sizeof(BlockPointer));
                }
                BlockPointer l1Bp{};
                Status st = writeNewBlock(l1Buf, DmuObjectType::IndirectBlock, 1, false, birthTxg,
                                          l1Bp, liveExtents, rollbackAllocs, cksumType);
                if (st != Status::Success) return st;
                l1Bp.fillCount = cnt;
                dnode.blkptr[g] = l1Bp;
                totalPhysBytes += static_cast<uint64_t>(l1Bp.dva[0].getAsize()) * ZFS_BLOCK_SIZE;
            }
        } else {
            dnode.nLevels = 3;
            const size_t numL1 = (numBlocks + INDIRECT_BLKPTRS_PER_BLOCK - 1) / INDIRECT_BLKPTRS_PER_BLOCK;
            std::vector<BlockPointer> l1Bps(numL1);
            for (size_t g = 0; g < numL1; ++g) {
                std::vector<uint8_t> l1Buf(ZFS_BLOCK_SIZE, 0);
                const size_t start = g * INDIRECT_BLKPTRS_PER_BLOCK;
                const size_t cnt = std::min(INDIRECT_BLKPTRS_PER_BLOCK, numBlocks - start);
                for (size_t j = 0; j < cnt; ++j) {
                    std::memcpy(l1Buf.data() + j * sizeof(BlockPointer), &l0Bps[start + j], sizeof(BlockPointer));
                }
                Status st = writeNewBlock(l1Buf, DmuObjectType::IndirectBlock, 1, false, birthTxg,
                                          l1Bps[g], liveExtents, rollbackAllocs, cksumType);
                if (st != Status::Success) return st;
                l1Bps[g].fillCount = cnt;
                totalPhysBytes += static_cast<uint64_t>(l1Bps[g].dva[0].getAsize()) * ZFS_BLOCK_SIZE;
            }

            const size_t numL2 = (numL1 + INDIRECT_BLKPTRS_PER_BLOCK - 1) / INDIRECT_BLKPTRS_PER_BLOCK;
            for (size_t g = 0; g < numL2; ++g) {
                std::vector<uint8_t> l2Buf(ZFS_BLOCK_SIZE, 0);
                const size_t start = g * INDIRECT_BLKPTRS_PER_BLOCK;
                const size_t cnt = std::min(INDIRECT_BLKPTRS_PER_BLOCK, numL1 - start);
                for (size_t j = 0; j < cnt; ++j) {
                    std::memcpy(l2Buf.data() + j * sizeof(BlockPointer), &l1Bps[start + j], sizeof(BlockPointer));
                }
                BlockPointer l2Bp{};
                Status st = writeNewBlock(l2Buf, DmuObjectType::IndirectBlock, 2, false, birthTxg,
                                          l2Bp, liveExtents, rollbackAllocs, cksumType);
                if (st != Status::Success) return st;
                l2Bp.fillCount = cnt;
                dnode.blkptr[g] = l2Bp;
                totalPhysBytes += static_cast<uint64_t>(l2Bp.dva[0].getAsize()) * ZFS_BLOCK_SIZE;
            }
        }

        dnode.maxBlkId = numBlocks;
        dnode.usedBytes = totalPhysBytes;
        return Status::Success;
    }

    static Status collectDnodeBpsRaw(IVdev& vdev, const DnodePhys& dnode,
                                     std::vector<BlockPointer>& outL0Bps,
                                     std::vector<BlockPointer>* outIndirectBps) {
        outL0Bps.clear();
        if (outIndirectBps) outIndirectBps->clear();
        if (dnode.maxBlkId == 0 || dnode.logicalSize == 0) return Status::Success;

        const size_t need = static_cast<size_t>(dnode.maxBlkId);
        if (dnode.nLevels == 1) {
            for (size_t i = 0; i < DN_NBLKPTR && outL0Bps.size() < need; ++i) {
                BlockPointer bp = dnode.blkptr[i];
                if (!bp.isHole()) outL0Bps.push_back(bp);
            }
            return (outL0Bps.size() == need) ? Status::Success : Status::DataChecksumError;
        }
        if (dnode.nLevels == 2) {
            for (size_t i = 0; i < DN_NBLKPTR && outL0Bps.size() < need; ++i) {
                BlockPointer l1Bp = dnode.blkptr[i];
                if (l1Bp.isHole()) continue;
                if (outIndirectBps) outIndirectBps->push_back(l1Bp);
                std::vector<uint8_t> l1Bytes;
                Status st = readBlockRaw(vdev, l1Bp, l1Bytes);
                if (st != Status::Success) return st;
                const size_t cnt = l1Bytes.size() / sizeof(BlockPointer);
                for (size_t j = 0; j < cnt && outL0Bps.size() < need; ++j) {
                    BlockPointer l0Bp{};
                    std::memcpy(&l0Bp, l1Bytes.data() + j * sizeof(BlockPointer), sizeof(BlockPointer));
                    if (!l0Bp.isHole()) outL0Bps.push_back(l0Bp);
                }
            }
            return (outL0Bps.size() == need) ? Status::Success : Status::DataChecksumError;
        }
        if (dnode.nLevels == 3) {
            for (size_t i = 0; i < DN_NBLKPTR && outL0Bps.size() < need; ++i) {
                BlockPointer l2Bp = dnode.blkptr[i];
                if (l2Bp.isHole()) continue;
                if (outIndirectBps) outIndirectBps->push_back(l2Bp);
                std::vector<uint8_t> l2Bytes;
                Status st = readBlockRaw(vdev, l2Bp, l2Bytes);
                if (st != Status::Success) return st;
                const size_t l1Cnt = l2Bytes.size() / sizeof(BlockPointer);
                for (size_t j = 0; j < l1Cnt && outL0Bps.size() < need; ++j) {
                    BlockPointer l1Bp{};
                    std::memcpy(&l1Bp, l2Bytes.data() + j * sizeof(BlockPointer), sizeof(BlockPointer));
                    if (l1Bp.isHole()) continue;
                    if (outIndirectBps) outIndirectBps->push_back(l1Bp);
                    std::vector<uint8_t> l1Bytes;
                    st = readBlockRaw(vdev, l1Bp, l1Bytes);
                    if (st != Status::Success) return st;
                    const size_t l0Cnt = l1Bytes.size() / sizeof(BlockPointer);
                    for (size_t k = 0; k < l0Cnt && outL0Bps.size() < need; ++k) {
                        BlockPointer l0Bp{};
                        std::memcpy(&l0Bp, l1Bytes.data() + k * sizeof(BlockPointer), sizeof(BlockPointer));
                        if (!l0Bp.isHole()) outL0Bps.push_back(l0Bp);
                    }
                }
            }
            return (outL0Bps.size() == need) ? Status::Success : Status::DataChecksumError;
        }
        return Status::InvalidParameter;
    }

    static Status readDnodeDataRaw(IVdev& vdev, const DnodePhys& dnode, std::vector<uint8_t>& outData) {
        outData.clear();
        if (dnode.logicalSize == 0 || dnode.maxBlkId == 0) return Status::Success;
        if (dnode.logicalSize > MAX_ZFS_STREAM_FILE_SIZE) return Status::InvalidParameter;

        std::vector<BlockPointer> l0Bps;
        Status st = collectDnodeBpsRaw(vdev, dnode, l0Bps, nullptr);
        if (st != Status::Success) return st;

        outData.reserve(static_cast<size_t>(dnode.logicalSize));
        for (const auto& bp : l0Bps) {
            std::vector<uint8_t> chunk;
            st = readBlockRaw(vdev, bp, chunk);
            if (st != Status::Success) {
                outData.clear();
                return st;
            }
            if (chunk.size() > dnode.logicalSize - outData.size()) {
                outData.clear();
                return Status::DataChecksumError;
            }
            outData.insert(outData.end(), chunk.begin(), chunk.end());
        }

        if (outData.size() != dnode.logicalSize) {
            outData.clear();
            return Status::DataChecksumError;
        }
        return Status::Success;
    }

    Status recordDnodeLiveExtents(const DnodePhys& dnode, std::map<uint64_t, uint64_t>& liveExtents) const {
        if (dnode.maxBlkId == 0 || dnode.logicalSize == 0) return Status::Success;
        std::vector<BlockPointer> l0Bps;
        std::vector<BlockPointer> indBps;
        Status st = collectDnodeBpsRaw(*rootVdev_, dnode, l0Bps, &indBps);
        if (st != Status::Success) return st;
        for (const auto& bp : indBps) recordExtent(liveExtents, bp);
        for (const auto& bp : l0Bps) recordExtent(liveExtents, bp);
        return Status::Success;
    }

    // ------------------------------------------------------------------------
    // Objset (DnodeArray + ZAP Directory) Serialization & Hydration
    // ------------------------------------------------------------------------

    Status commitFileMapToObjset(std::map<std::string, ZfsFile>& fileMap,
                                 uint32_t recordSize,
                                 bool compressEnabled,
                                 uint64_t txg,
                                 BlockPointer& outObjsetBp,
                                 std::map<uint64_t, uint64_t>& liveExtents,
                                 std::vector<std::pair<uint64_t, uint64_t>>& rollbackAllocs,
                                 uint64_t cksumType = BP_CKSUM_FLETCHER4) {
        std::vector<DnodePhys> dnodes;
        dnodes.reserve(fileMap.size());

        std::vector<uint8_t> zapBuf;
        ZapDirHeader zh{};
        zh.magic = ZAP_DIR_MAGIC;
        zh.entryCount = fileMap.size();
        zapBuf.resize(sizeof(zh));
        std::memcpy(zapBuf.data(), &zh, sizeof(zh));

        for (auto& [path, file] : fileMap) {
            if (file.objectId == 0) {
                file.objectId = nextObjectId_++;
            }

            if (file.dirty || !file.onDiskCommitted) {
                DnodePhys dn{};
                dn.objectId = file.objectId;
                dn.type = static_cast<uint8_t>(file.isDirectory ? DmuObjectType::Directory : DmuObjectType::PlainFile);
                dn.birthTxg = file.birthTxg;
                dn.modTxg = file.modificationTxg;

                if (!file.isDirectory) {
                    Status st = writeDnodeData(file.data, recordSize, compressEnabled, txg, dn, liveExtents, rollbackAllocs, cksumType);
                    if (st != Status::Success) return st;
                }
                file.dnode = dn;
                file.onDiskCommitted = true;
                file.dirty = false;
                file.dataCorrupted = false;
            } else {
                // Unchanged committed file: keep its existing CoW blocks alive!
                if (!file.isDirectory) {
                    Status st = recordDnodeLiveExtents(file.dnode, liveExtents);
                    if (st != Status::Success) return st;
                }
            }

            dnodes.push_back(file.dnode);

            ZapEntryPhys ze{};
            ze.objectId = file.objectId;
            ze.isDirectory = file.isDirectory ? 1u : 0u;
            ze.pathLen = static_cast<uint32_t>(path.size());
            const size_t off = zapBuf.size();
            zapBuf.resize(off + sizeof(ze) + path.size());
            std::memcpy(zapBuf.data() + off, &ze, sizeof(ze));
            if (!path.empty()) {
                std::memcpy(zapBuf.data() + off + sizeof(ze), path.data(), path.size());
            }
        }

        BlockPointer dnodeArrayBp{};
        if (!dnodes.empty()) {
            std::span<const uint8_t> dnSpan(reinterpret_cast<const uint8_t*>(dnodes.data()),
                                            dnodes.size() * sizeof(DnodePhys));
            Status st = writeNewBlock(dnSpan, DmuObjectType::DnodeArray, 0, true, txg,
                                      dnodeArrayBp, liveExtents, rollbackAllocs, cksumType);
            if (st != Status::Success) return st;
        }

        BlockPointer zapDirBp{};
        {
            Status st = writeNewBlock(zapBuf, DmuObjectType::ZapDir, 0, true, txg,
                                      zapDirBp, liveExtents, rollbackAllocs, cksumType);
            if (st != Status::Success) return st;
        }

        ObjsetPhys obj{};
        obj.magic = OBJSET_PHYS_MAGIC;
        obj.txg = txg;
        obj.objectCount = dnodes.size();
        obj.dnodeArrayBp = dnodeArrayBp;
        obj.zapDirBp = zapDirBp;

        std::span<const uint8_t> objSpan(reinterpret_cast<const uint8_t*>(&obj), sizeof(obj));
        return writeNewBlock(objSpan, DmuObjectType::Objset, 0, false, txg,
                             outObjsetBp, liveExtents, rollbackAllocs, cksumType);
    }

    Status recordObjsetLiveExtents(const BlockPointer& objsetBp, std::map<uint64_t, uint64_t>& liveExtents) const {
        if (objsetBp.isHole()) return Status::Success;
        recordExtent(liveExtents, objsetBp);
        std::vector<uint8_t> objBytes;
        Status st = readBlockRaw(*rootVdev_, objsetBp, objBytes);
        if (st != Status::Success || objBytes.size() < sizeof(ObjsetPhys)) return Status::DataChecksumError;
        ObjsetPhys obj{};
        std::memcpy(&obj, objBytes.data(), sizeof(ObjsetPhys));
        if (obj.magic != OBJSET_PHYS_MAGIC) return Status::DataChecksumError;

        recordExtent(liveExtents, obj.zapDirBp);
        recordExtent(liveExtents, obj.dnodeArrayBp);

        if (!obj.dnodeArrayBp.isHole()) {
            std::vector<uint8_t> dnBytes;
            st = readBlockRaw(*rootVdev_, obj.dnodeArrayBp, dnBytes);
            if (st != Status::Success) return st;
            const size_t cnt = dnBytes.size() / sizeof(DnodePhys);
            for (size_t i = 0; i < cnt; ++i) {
                DnodePhys dn{};
                std::memcpy(&dn, dnBytes.data() + i * sizeof(DnodePhys), sizeof(DnodePhys));
                st = recordDnodeLiveExtents(dn, liveExtents);
                if (st != Status::Success) return st;
            }
        }
        return Status::Success;
    }

    // ------------------------------------------------------------------------
    // Master Atomic CoW TXG Commit Implementation
    // ------------------------------------------------------------------------

    Status commitTxgInternal(uint64_t nextTxg) {
        if (labelsConfigDirty_) {
            (void)refreshVdevLabelConfigs();
        }

        // 1. Reclaim 2-TXG-old deferred frees (TXG T-1 remains 100% untouched on disk!)
        for (const auto& [blk, cnt] : readyToFree_) {
            metaslabGroup_->free(blk, cnt);
        }
        readyToFree_.clear();
        std::vector<std::pair<uint64_t, uint64_t>> nextReadyToFree = pendingFree_;

        std::map<uint64_t, uint64_t> newLiveExtents;
        std::vector<std::pair<uint64_t, uint64_t>> rollbackAllocs;

        auto rollbackOnFailure = [&]() {
            for (const auto& [blk, cnt] : rollbackAllocs) {
                metaslabGroup_->free(blk, cnt);
            }
        };

        // 2. Commit all datasets, snapshots, objsets, dnodes & data blocks
        std::vector<uint8_t> dsDirBuf;
        DatasetDirHeader ddh{};
        ddh.magic = DATASET_DIR_MAGIC;
        ddh.datasetCount = datasets_.size();
        dsDirBuf.resize(sizeof(ddh));
        std::memcpy(dsDirBuf.data(), &ddh, sizeof(ddh));

        for (auto& [dsName, ds] : datasets_) {
            std::lock_guard<std::recursive_mutex> dsLock(ds->getMutex());

            if (ds->getDatasetId() == 0) {
                ds->setDatasetId(nextDatasetId_++);
            }

            // Commit snapshots (O(1) reuse for already-committed snapshots!)
            auto& snaps = ds->getSnapshotsMutable();
            const auto& snapTxgs = ds->getSnapshotTxgs();
            auto& snapBps = ds->getSnapshotObjsetBpsMutable();

            BlockPointer snapDirBp{};
            if (!snaps.empty()) {
                std::vector<uint8_t> snapDirBuf;
                SnapshotDirHeader sdh{};
                sdh.magic = SNAPSHOT_DIR_MAGIC;
                sdh.snapshotCount = snaps.size();
                snapDirBuf.resize(sizeof(sdh));
                std::memcpy(snapDirBuf.data(), &sdh, sizeof(sdh));

                for (auto& [snapName, snapFiles] : snaps) {
                    uint64_t snapTxg = nextTxg;
                    auto txgIt = snapTxgs.find(snapName);
                    if (txgIt != snapTxgs.end()) snapTxg = txgIt->second;

                    BlockPointer snapObjBp{};
                    auto bpIt = snapBps.find(snapName);
                    bool canReuse = (bpIt != snapBps.end() && !bpIt->second.isHole());
                    if (canReuse) {
                        for (const auto& [_, sf] : snapFiles) {
                            if (sf.dirty || !sf.onDiskCommitted) {
                                canReuse = false;
                                break;
                            }
                        }
                    }

                    if (canReuse) {
                        snapObjBp = bpIt->second;
                        Status st = recordObjsetLiveExtents(snapObjBp, newLiveExtents);
                        if (st != Status::Success) {
                            rollbackOnFailure();
                            return st;
                        }
                    } else {
                        Status st = commitFileMapToObjset(snapFiles, ds->getRecordSize(), ds->isCompressionEnabled(),
                                                          nextTxg, snapObjBp, newLiveExtents, rollbackAllocs,
                                                          ds->getChecksumType());
                        if (st != Status::Success) {
                            rollbackOnFailure();
                            return st;
                        }
                        snapBps[snapName] = snapObjBp;
                    }

                    SnapshotEntryPhys sent{};
                    sent.snapTxg = snapTxg;
                    sent.nameLen = static_cast<uint32_t>(snapName.size());
                    sent.objsetBp = snapObjBp;

                    const size_t off = snapDirBuf.size();
                    snapDirBuf.resize(off + sizeof(sent) + snapName.size());
                    std::memcpy(snapDirBuf.data() + off, &sent, sizeof(sent));
                    if (!snapName.empty()) {
                        std::memcpy(snapDirBuf.data() + off + sizeof(sent), snapName.data(), snapName.size());
                    }
                }

                Status st = writeNewBlock(snapDirBuf, DmuObjectType::SnapshotDir, 0, true, nextTxg,
                                          snapDirBp, newLiveExtents, rollbackAllocs);
                if (st != Status::Success) {
                    rollbackOnFailure();
                    return st;
                }
            }

            // Commit active dataset Objset (or reuse if clean)
            BlockPointer activeObjBp = ds->getActiveObjsetBp();
            if (!ds->isDirty() && !activeObjBp.isHole()) {
                Status st = recordObjsetLiveExtents(activeObjBp, newLiveExtents);
                if (st != Status::Success) {
                    rollbackOnFailure();
                    return st;
                }
            } else {
                Status st = commitFileMapToObjset(ds->getFilesMutable(), ds->getRecordSize(), ds->isCompressionEnabled(),
                                                  nextTxg, activeObjBp, newLiveExtents, rollbackAllocs,
                                                  ds->getChecksumType());
                if (st != Status::Success) {
                    rollbackOnFailure();
                    return st;
                }
                ds->setActiveObjsetBp(activeObjBp);
                ds->setDirty(false);
            }

            const std::string mp = ds->getMountPoint();
            DatasetEntryPhys ent{};
            ent.datasetId = ds->getDatasetId();
            ent.creationTxg = ds->getCreationTxg();
            ent.snapshotCount = snaps.size();
            ent.nameLen = static_cast<uint32_t>(dsName.size());
            ent.mountPointLen = static_cast<uint32_t>(mp.size());
            ent.compressionEnabled = (ds->isCompressionEnabled() ? 1u : 0u) |
                                     (static_cast<uint32_t>(ds->getChecksumType() & 0xFFu) << 8);
            ent.recordSize = ds->getRecordSize();
            ent.activeObjsetBp = activeObjBp;
            ent.snapshotDirBp = snapDirBp;

            const size_t off = dsDirBuf.size();
            dsDirBuf.resize(off + sizeof(ent) + dsName.size() + mp.size());
            std::memcpy(dsDirBuf.data() + off, &ent, sizeof(ent));
            if (!dsName.empty()) {
                std::memcpy(dsDirBuf.data() + off + sizeof(ent), dsName.data(), dsName.size());
            }
            if (!mp.empty()) {
                std::memcpy(dsDirBuf.data() + off + sizeof(ent) + dsName.size(), mp.data(), mp.size());
            }
        }

        // 3. Write DSL DatasetDir block
        BlockPointer datasetDirBp{};
        {
            Status st = writeNewBlock(dsDirBuf, DmuObjectType::DatasetDir, 0, true, nextTxg,
                                      datasetDirBp, newLiveExtents, rollbackAllocs);
            if (st != Status::Success) {
                rollbackOnFailure();
                return st;
            }
        }

        // 4. Identify obsolete extents from previous TXG (for deferred freeing 2 TXGs later)
        std::vector<std::pair<uint64_t, uint64_t>> nextPendingFree;
        for (const auto& [oldStart, oldCnt] : prevLiveExtents_) {
            auto it = newLiveExtents.find(oldStart);
            if (it == newLiveExtents.end() || it->second != oldCnt) {
                nextPendingFree.emplace_back(oldStart, oldCnt);
            }
        }

        // 5. Pre-allocate SpaceMapPhys and MosRootPhys blocks FIRST so the serialized
        //    SpaceMap accurately reflects ALL allocated blocks including itself & MOS!
        const auto& metaslabs = metaslabGroup_->getMetaslabs();
        size_t maxSmBytes = sizeof(SpaceMapPhysHeader);
        for (const auto& ms : metaslabs) {
            maxSmBytes += sizeof(MetaslabDescPhys) + (ms->getFreeTree().size() + 4) * sizeof(DiskExtentPhys);
        }
        maxSmBytes += (nextReadyToFree.size() + nextPendingFree.size()) * sizeof(DiskExtentPhys);

        const uint64_t smBlocks = std::max<uint64_t>(1, (maxSmBytes + ZFS_BLOCK_SIZE - 1) / ZFS_BLOCK_SIZE);
        uint64_t smStartBlock = 0;
        if (!metaslabGroup_->allocate(smBlocks, smStartBlock)) {
            rollbackOnFailure();
            return Status::DiskFull;
        }
        rollbackAllocs.emplace_back(smStartBlock, smBlocks);
        newLiveExtents[smStartBlock] = smBlocks;

        const uint64_t mosBlocks = 1; // sizeof(MosRootPhys) == 512 <= 4096
        uint64_t mosStartBlock = 0;
        if (!metaslabGroup_->allocate(mosBlocks, mosStartBlock)) {
            rollbackOnFailure();
            return Status::DiskFull;
        }
        rollbackAllocs.emplace_back(mosStartBlock, mosBlocks);
        newLiveExtents[mosStartBlock] = mosBlocks;

        // 6. Serialize FINAL SpaceMapPhys (now including smBlocks & mosBlocks as allocated!)
        std::vector<uint8_t> smBuf;
        smBuf.reserve(maxSmBytes);
        SpaceMapPhysHeader smh{};
        smh.magic = SPACEMAP_PHYS_MAGIC;
        smh.metaslabCount = metaslabs.size();
        smh.readyToFreeCount = nextReadyToFree.size();
        smh.pendingFreeCount = nextPendingFree.size();
        smBuf.resize(sizeof(smh));
        std::memcpy(smBuf.data(), &smh, sizeof(smh));

        for (const auto& ms : metaslabs) {
            const auto& ft = ms->getFreeTree();
            MetaslabDescPhys md{};
            md.id = ms->getId();
            md.startBlock = ms->getStartBlock();
            md.totalBlocks = ms->getTotalBlocks();
            md.freeExtentCount = ft.size();

            const size_t mdOff = smBuf.size();
            smBuf.resize(mdOff + sizeof(md) + ft.size() * sizeof(DiskExtentPhys));
            std::memcpy(smBuf.data() + mdOff, &md, sizeof(md));

            size_t extCursor = mdOff + sizeof(md);
            for (const auto& [extStart, extLen] : ft) {
                DiskExtentPhys de{ extStart, extLen };
                std::memcpy(smBuf.data() + extCursor, &de, sizeof(de));
                extCursor += sizeof(de);
            }
        }

        auto appendExtents = [&](const std::vector<std::pair<uint64_t, uint64_t>>& list) {
            if (list.empty()) return;
            size_t cursor = smBuf.size();
            smBuf.resize(cursor + list.size() * sizeof(DiskExtentPhys));
            for (const auto& [s, l] : list) {
                DiskExtentPhys de{ s, l };
                std::memcpy(smBuf.data() + cursor, &de, sizeof(de));
                cursor += sizeof(de);
            }
        };
        appendExtents(nextReadyToFree);
        appendExtents(nextPendingFree);

        BlockPointer spaceMapBp{};
        {
            Status st = writeBlockAt(smStartBlock, smBlocks, smBuf, DmuObjectType::SpaceMap, 0,
                                     false, nextTxg, spaceMapBp);
            if (st != Status::Success) {
                rollbackOnFailure();
                return st;
            }
        }

        // 7. Write MosRootPhys into pre-allocated mosStartBlock
        MosRootPhys mos{};
        mos.magic = MOS_ROOT_MAGIC;
        mos.version = SPA_VERSION;
        mos.poolGuid = poolGuid_;
        mos.txg = nextTxg;
        mos.nextObjectId = nextObjectId_;
        mos.datasetCount = datasets_.size();
        mos.metaslabCount = metaslabs.size();
        mos.dataStartBlock = metaslabGroup_->getDataStartBlock();
        mos.dataEndBlock = metaslabGroup_->getDataEndBlock();
        mos.nextDatasetId = nextDatasetId_;
        mos.spaceMapBp = spaceMapBp;
        mos.datasetDirBp = datasetDirBp;
        std::strncpy(mos.poolName, name_.c_str(), sizeof(mos.poolName) - 1);
        std::strncpy(mos.vdevType, vdevType_.c_str(), sizeof(mos.vdevType) - 1);

        BlockPointer mosRootBp{};
        {
            std::span<const uint8_t> mosSpan(reinterpret_cast<const uint8_t*>(&mos), sizeof(mos));
            Status st = writeBlockAt(mosStartBlock, mosBlocks, mosSpan, DmuObjectType::MosRoot, 0,
                                     false, nextTxg, mosRootBp);
            if (st != Status::Success) {
                rollbackOnFailure();
                return st;
            }
        }

        // 8. Seal new 1024-byte Uberblock with Fletcher-4 ZioEck and commit to slot (txg % 128) across L0-L3
        Uberblock ub{};
        ub.magic = UBERBLOCK_MAGIC_LE;
        ub.version = SPA_VERSION;
        ub.txg = nextTxg;
        ub.guidSum = computeGuidSum();
        ub.timestamp = static_cast<uint64_t>(std::time(nullptr));
        ub.rootBp = mosRootBp;
        sealUberblock(ub);

        Status ubSt = writeUberblockToAllLabels(ub);
        if (ubSt != Status::Success) {
            rollbackOnFailure();
            return ubSt;
        }

        // Flush backing device(s) to stable storage
        rootVdev_->flush();

        // 9. Commit in-memory state
        currentTxg_ = nextTxg;
        activeUberblockIndex_ = static_cast<size_t>(currentTxg_ % UBERBLOCK_RING_SLOTS);
        uberblocks_[activeUberblockIndex_] = ub;
        readyToFree_ = std::move(nextReadyToFree);
        pendingFree_ = std::move(nextPendingFree);
        prevLiveExtents_ = std::move(newLiveExtents);
        metaslabGroup_->sync(*rootVdev_, currentTxg_);

        return Status::Success;
    }

    // ------------------------------------------------------------------------
    // Cold-Import Hydration Helpers (SpaceMap + Datasets + Snapshots + Files)
    // ------------------------------------------------------------------------

    Status hydrateSpaceMap(const MosRootPhys& mos, const std::vector<uint8_t>& smBytes) {
        if (smBytes.size() < sizeof(SpaceMapPhysHeader)) return Status::DataChecksumError;
        SpaceMapPhysHeader smh{};
        std::memcpy(&smh, smBytes.data(), sizeof(smh));
        if (smh.magic != SPACEMAP_PHYS_MAGIC) return Status::DataChecksumError;
        if (smh.metaslabCount == 0 || smh.metaslabCount > 1024) return Status::DataChecksumError;
        if (smh.readyToFreeCount > MAX_ONDISK_EXTENTS || smh.pendingFreeCount > MAX_ONDISK_EXTENTS) {
            return Status::DataChecksumError;
        }
        const uint64_t maxDeviceBlocks = rootVdev_ ? (rootVdev_->getTotalCapacity() / ZFS_BLOCK_SIZE) : 0;
        if (mos.dataStartBlock >= mos.dataEndBlock || mos.dataEndBlock > maxDeviceBlocks) {
            return Status::DataChecksumError;
        }

        metaslabGroup_ = std::make_shared<MetaslabGroup>(mos.dataStartBlock, mos.dataEndBlock, smh.metaslabCount, true);
        const auto& metaslabs = metaslabGroup_->getMetaslabs();
        if (metaslabs.size() != smh.metaslabCount) return Status::DataChecksumError;

        size_t cursor = sizeof(smh);
        for (uint64_t m = 0; m < smh.metaslabCount; ++m) {
            if (smBytes.size() - cursor < sizeof(MetaslabDescPhys)) return Status::DataChecksumError;
            MetaslabDescPhys md{};
            std::memcpy(&md, smBytes.data() + cursor, sizeof(md));
            cursor += sizeof(md);
            if (md.freeExtentCount > MAX_ONDISK_EXTENTS) return Status::DataChecksumError;
            if (md.freeExtentCount > (smBytes.size() - cursor) / sizeof(DiskExtentPhys)) return Status::DataChecksumError;

            std::vector<std::pair<uint64_t, uint64_t>> extents;
            extents.reserve(static_cast<size_t>(md.freeExtentCount));
            for (uint64_t e = 0; e < md.freeExtentCount; ++e) {
                DiskExtentPhys de{};
                std::memcpy(&de, smBytes.data() + cursor, sizeof(de));
                cursor += sizeof(de);
                extents.emplace_back(de.startBlock, de.lengthBlocks);
            }

            Status st = metaslabs[static_cast<size_t>(m)]->loadFromFreeExtents(extents);
            if (st != Status::Success) return st;
        }

        auto readExtentList = [&](uint64_t cnt, std::vector<std::pair<uint64_t, uint64_t>>& out) -> bool {
            if (cnt > (smBytes.size() - cursor) / sizeof(DiskExtentPhys)) return false;
            out.clear();
            out.reserve(static_cast<size_t>(cnt));
            for (uint64_t i = 0; i < cnt; ++i) {
                DiskExtentPhys de{};
                std::memcpy(&de, smBytes.data() + cursor, sizeof(de));
                cursor += sizeof(de);
                out.emplace_back(de.startBlock, de.lengthBlocks);
            }
            return true;
        };

        if (!readExtentList(smh.readyToFreeCount, readyToFree_)) return Status::DataChecksumError;
        if (!readExtentList(smh.pendingFreeCount, pendingFree_)) return Status::DataChecksumError;
        return Status::Success;
    }

    Status hydrateObjset(const BlockPointer& objsetBp, std::map<std::string, ZfsFile>& outFiles,
                         bool eagerReadFileData = true) {
        outFiles.clear();
        if (objsetBp.isHole()) return Status::Success;

        recordExtent(prevLiveExtents_, objsetBp);
        std::vector<uint8_t> objBytes;
        Status st = readBlockRaw(*rootVdev_, objsetBp, objBytes);
        if (st != Status::Success || objBytes.size() < sizeof(ObjsetPhys)) return Status::DataChecksumError;

        ObjsetPhys obj{};
        std::memcpy(&obj, objBytes.data(), sizeof(obj));
        if (obj.magic != OBJSET_PHYS_MAGIC || obj.objectCount > MAX_ONDISK_OBJECTS) return Status::DataChecksumError;

        // Read DnodeArray into map<objectId, DnodePhys>
        std::map<uint64_t, DnodePhys> dnodeMap;
        if (!obj.dnodeArrayBp.isHole()) {
            recordExtent(prevLiveExtents_, obj.dnodeArrayBp);
            std::vector<uint8_t> dnBytes;
            st = readBlockRaw(*rootVdev_, obj.dnodeArrayBp, dnBytes);
            if (st != Status::Success) return st;
            const size_t dnCount = dnBytes.size() / sizeof(DnodePhys);
            for (size_t i = 0; i < dnCount; ++i) {
                DnodePhys dn{};
                std::memcpy(&dn, dnBytes.data() + i * sizeof(DnodePhys), sizeof(DnodePhys));
                dnodeMap[dn.objectId] = dn;
            }
        }

        // Read ZAP Directory table
        if (obj.zapDirBp.isHole()) return Status::Success;
        recordExtent(prevLiveExtents_, obj.zapDirBp);
        std::vector<uint8_t> zapBytes;
        st = readBlockRaw(*rootVdev_, obj.zapDirBp, zapBytes);
        if (st != Status::Success || zapBytes.size() < sizeof(ZapDirHeader)) return Status::DataChecksumError;

        ZapDirHeader zh{};
        std::memcpy(&zh, zapBytes.data(), sizeof(zh));
        if (zh.magic != ZAP_DIR_MAGIC || zh.entryCount > MAX_ONDISK_OBJECTS) return Status::DataChecksumError;

        size_t cursor = sizeof(zh);
        for (uint64_t i = 0; i < zh.entryCount; ++i) {
            if (zapBytes.size() - cursor < sizeof(ZapEntryPhys)) return Status::DataChecksumError;
            ZapEntryPhys ze{};
            std::memcpy(&ze, zapBytes.data() + cursor, sizeof(ze));
            cursor += sizeof(ze);
            if (ze.pathLen > zapBytes.size() - cursor) return Status::DataChecksumError;

            std::string path(reinterpret_cast<const char*>(zapBytes.data() + cursor), ze.pathLen);
            cursor += ze.pathLen;

            ZfsFile f{};
            f.name = path;
            f.isDirectory = (ze.isDirectory != 0);
            f.objectId = ze.objectId;
            f.onDiskCommitted = true;
            f.dirty = false;

            auto dnIt = dnodeMap.find(ze.objectId);
            if (dnIt != dnodeMap.end()) {
                f.dnode = dnIt->second;
                f.birthTxg = f.dnode.birthTxg;
                f.modificationTxg = f.dnode.modTxg;
                if (!f.isDirectory) {
                    // Record live extents & optionally hydrate ARC cache; tolerate isolated data block bit-rot
                    // so cold-imported pools can still be scrubbed and diagnosed!
                    if (recordDnodeLiveExtents(f.dnode, prevLiveExtents_) == Status::Success) {
                        if (eagerReadFileData) {
                            Status rdSt = readDnodeDataRaw(*rootVdev_, f.dnode, f.data);
                            if (rdSt != Status::Success) {
                                f.data.clear();
                                f.dataCorrupted = true;
                            }
                        }
                    } else {
                        f.dataCorrupted = true;
                    }
                }
            }

            outFiles[path] = std::move(f);
        }

        return Status::Success;
    }

    Status hydrateDatasets(const std::vector<uint8_t>& dsDirBytes, bool eagerReadFileData = true) {
        if (dsDirBytes.size() < sizeof(DatasetDirHeader)) return Status::DataChecksumError;
        DatasetDirHeader ddh{};
        std::memcpy(&ddh, dsDirBytes.data(), sizeof(ddh));
        if (ddh.magic != DATASET_DIR_MAGIC || ddh.datasetCount > MAX_ONDISK_DATASETS) {
            return Status::DataChecksumError;
        }

        size_t cursor = sizeof(ddh);
        for (uint64_t d = 0; d < ddh.datasetCount; ++d) {
            if (dsDirBytes.size() - cursor < sizeof(DatasetEntryPhys)) return Status::DataChecksumError;
            DatasetEntryPhys ent{};
            std::memcpy(&ent, dsDirBytes.data() + cursor, sizeof(ent));
            cursor += sizeof(ent);

            if (ent.nameLen > dsDirBytes.size() - cursor) return Status::DataChecksumError;
            std::string dsName(reinterpret_cast<const char*>(dsDirBytes.data() + cursor), ent.nameLen);
            cursor += ent.nameLen;

            if (ent.mountPointLen > dsDirBytes.size() - cursor) return Status::DataChecksumError;
            std::string mp(reinterpret_cast<const char*>(dsDirBytes.data() + cursor), ent.mountPointLen);
            cursor += ent.mountPointLen;

            auto ds = std::make_shared<ZfsDataset>(dsName);
            ds->setDatasetId(ent.datasetId);
            ds->setCreationTxg(ent.creationTxg);
            ds->setMountPoint(mp);
            ds->setCompressionEnabled((ent.compressionEnabled & 1u) != 0);
            const uint64_t storedCksum = static_cast<uint64_t>((ent.compressionEnabled >> 8) & 0xFFu);
            ds->setChecksumType((storedCksum == BP_CKSUM_SHA256) ? BP_CKSUM_SHA256 : BP_CKSUM_FLETCHER4);
            ds->setRecordSize(ent.recordSize);
            attachDatasetCallbacks(*ds);

            // Hydrate active dataset objset
            Status st = hydrateObjset(ent.activeObjsetBp, ds->getFilesMutable(), eagerReadFileData);
            if (st != Status::Success) return st;
            ds->setActiveObjsetBp(ent.activeObjsetBp);

            // Hydrate all snapshots
            if (!ent.snapshotDirBp.isHole()) {
                recordExtent(prevLiveExtents_, ent.snapshotDirBp);
                std::vector<uint8_t> snapDirBytes;
                st = readBlockRaw(*rootVdev_, ent.snapshotDirBp, snapDirBytes);
                if (st != Status::Success || snapDirBytes.size() < sizeof(SnapshotDirHeader)) {
                    return Status::DataChecksumError;
                }
                SnapshotDirHeader sdh{};
                std::memcpy(&sdh, snapDirBytes.data(), sizeof(sdh));
                if (sdh.magic != SNAPSHOT_DIR_MAGIC || sdh.snapshotCount > MAX_ONDISK_SNAPSHOTS) {
                    return Status::DataChecksumError;
                }

                size_t scursor = sizeof(sdh);
                for (uint64_t s = 0; s < sdh.snapshotCount; ++s) {
                    if (snapDirBytes.size() - scursor < sizeof(SnapshotEntryPhys)) return Status::DataChecksumError;
                    SnapshotEntryPhys sent{};
                    std::memcpy(&sent, snapDirBytes.data() + scursor, sizeof(sent));
                    scursor += sizeof(sent);

                    if (sent.nameLen > snapDirBytes.size() - scursor) return Status::DataChecksumError;
                    std::string snapName(reinterpret_cast<const char*>(snapDirBytes.data() + scursor), sent.nameLen);
                    scursor += sent.nameLen;

                    std::map<std::string, ZfsFile> snapFiles;
                    st = hydrateObjset(sent.objsetBp, snapFiles, eagerReadFileData);
                    if (st != Status::Success) return st;

                    ds->getSnapshotsMutable()[snapName] = std::move(snapFiles);
                    ds->getSnapshotTxgsMutable()[snapName] = sent.snapTxg;
                    ds->getSnapshotObjsetBpsMutable()[snapName] = sent.objsetBp;
                }
            }

            ds->setDirty(false);
            datasets_[dsName] = std::move(ds);
        }

        return Status::Success;
    }

    mutable std::recursive_mutex mutex_;
    std::string name_;
    uint64_t poolGuid_{0};
    std::string vdevType_{"stripe"};
    std::vector<std::string> devPaths_;
    std::shared_ptr<IVdev> rootVdev_;
    uint64_t currentTxg_{1};
    uint64_t nextObjectId_{1};
    uint64_t nextDatasetId_{1};
    size_t activeUberblockIndex_{0};
    std::vector<Uberblock> uberblocks_;
    std::shared_ptr<MetaslabGroup> metaslabGroup_;
    std::map<std::string, std::shared_ptr<ZfsDataset>> datasets_;
    std::map<uint64_t, TrackedBlockChecksum> blockChecksums_;
    std::map<uint64_t, uint64_t> prevLiveExtents_;
    std::vector<std::pair<uint64_t, uint64_t>> readyToFree_;
    std::vector<std::pair<uint64_t, uint64_t>> pendingFree_;
    bool labelsConfigDirty_{false};
};

} // namespace titanzfs
