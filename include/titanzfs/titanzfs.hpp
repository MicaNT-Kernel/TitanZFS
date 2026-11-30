#pragma once

#include "titanzfs/types.hpp"
#include "titanzfs/fletcher4.hpp"
#include "titanzfs/nvlist.hpp"
#include "titanzfs/vdev.hpp"
#include "titanzfs/dmu.hpp"
#include "titanzfs/spa.hpp"
#include "titanzfs/win32_device.hpp"
#include <fstream>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <vector>
#include <map>
#include <memory>
#include <mutex>

namespace titanzfs {

// ============================================================================
// Global Pool Registry (Subsystem Singleton) & Persistent Cache
// ============================================================================

class TitanZfsSubsystem {
public:
    static constexpr uint32_t MAX_CACHE_POOLS            = 128;
    static constexpr uint32_t MAX_CACHE_NAME_LEN         = 4096;
    static constexpr uint32_t MAX_CACHE_DEVS_PER_POOL    = 256;
    static constexpr uint32_t MAX_CACHE_DATASETS_PER_POOL = 1024;
    static constexpr uint32_t MAX_CACHE_SNAPS_PER_DS     = 1024;
    static constexpr uint64_t MAX_CACHE_STREAM_BYTES     = 256ULL * 1024 * 1024;

    static TitanZfsSubsystem& Get() noexcept {
        static TitanZfsSubsystem instance;
        return instance;
    }

    static std::string getDefaultCachePath() {
        const char* envPath = std::getenv("TITANZFS_CACHE");
        if (envPath && envPath[0] != '\0') {
            return std::string(envPath);
        }
        return "zpool.cache";
    }

    Status registerPool(std::shared_ptr<ZfsPool> pool) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        if (!pool) return Status::InvalidParameter;
        if (pools_.contains(pool->getName())) return Status::ObjectNameCollision;
        pools_[pool->getName()] = std::move(pool);
        return Status::Success;
    }

    [[nodiscard]] std::shared_ptr<ZfsPool> getPool(const std::string& name) const {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto it = pools_.find(name);
        return (it != pools_.end()) ? it->second : nullptr;
    }

    [[nodiscard]] const std::map<std::string, std::shared_ptr<ZfsPool>>& getPools() const noexcept {
        return pools_;
    }

    Status destroyPool(const std::string& name) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        auto it = pools_.find(name);
        if (it == pools_.end()) return Status::ObjectNameNotFound;
        pools_.erase(it);
        if (pools_.empty()) {
            std::remove(getDefaultCachePath().c_str());
        } else {
            saveCache();
        }
        return Status::Success;
    }

    bool saveCache(const std::string& cachePath = "") {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        const std::string path = cachePath.empty() ? getDefaultCachePath() : cachePath;
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;

        const uint64_t magic = 0x5A504F4F4C434831ULL; // "ZPOOLCH1"
        ofs.write(reinterpret_cast<const char*>(&magic), sizeof(magic));

        const uint32_t poolCount = static_cast<uint32_t>(pools_.size());
        ofs.write(reinterpret_cast<const char*>(&poolCount), sizeof(poolCount));

        for (const auto& [pname, pool] : pools_) {
            std::lock_guard<std::recursive_mutex> poolLock(pool->getMutex());

            uint32_t nameLen = static_cast<uint32_t>(pname.size());
            ofs.write(reinterpret_cast<const char*>(&nameLen), sizeof(nameLen));
            ofs.write(pname.data(), nameLen);

            std::string vtype = pool->getVdevType();
            uint32_t vtypeLen = static_cast<uint32_t>(vtype.size());
            ofs.write(reinterpret_cast<const char*>(&vtypeLen), sizeof(vtypeLen));
            ofs.write(vtype.data(), vtypeLen);

            const auto devPaths = pool->getDevicePaths();
            uint32_t devCount = static_cast<uint32_t>(devPaths.size());
            ofs.write(reinterpret_cast<const char*>(&devCount), sizeof(devCount));
            for (const auto& p : devPaths) {
                uint32_t pLen = static_cast<uint32_t>(p.size());
                ofs.write(reinterpret_cast<const char*>(&pLen), sizeof(pLen));
                ofs.write(p.data(), pLen);
            }

            uint64_t curTxg = pool->getCurrentTxg();
            ofs.write(reinterpret_cast<const char*>(&curTxg), sizeof(curTxg));

            const auto& datasets = pool->getDatasets();
            uint32_t dsCount = static_cast<uint32_t>(datasets.size());
            ofs.write(reinterpret_cast<const char*>(&dsCount), sizeof(dsCount));

            for (const auto& [dsName, ds] : datasets) {
                std::lock_guard<std::recursive_mutex> dsLock(ds->getMutex());

                uint32_t dsNameLen = static_cast<uint32_t>(dsName.size());
                ofs.write(reinterpret_cast<const char*>(&dsNameLen), sizeof(dsNameLen));
                ofs.write(dsName.data(), dsNameLen);

                std::vector<uint8_t> activeStream;
                ds->sendSnapshot("$ACTIVE$", activeStream);
                uint64_t actSize = activeStream.size();
                ofs.write(reinterpret_cast<const char*>(&actSize), sizeof(actSize));
                if (actSize > 0) {
                    ofs.write(reinterpret_cast<const char*>(activeStream.data()), static_cast<std::streamsize>(actSize));
                }

                const auto& snaps = ds->getSnapshots();
                uint32_t snapCount = static_cast<uint32_t>(snaps.size());
                ofs.write(reinterpret_cast<const char*>(&snapCount), sizeof(snapCount));

                for (const auto& [snapName, _] : snaps) {
                    uint32_t sLen = static_cast<uint32_t>(snapName.size());
                    ofs.write(reinterpret_cast<const char*>(&sLen), sizeof(sLen));
                    ofs.write(snapName.data(), sLen);

                    std::vector<uint8_t> snapStream;
                    ds->sendSnapshot(snapName, snapStream);
                    uint64_t sSize = snapStream.size();
                    ofs.write(reinterpret_cast<const char*>(&sSize), sizeof(sSize));
                    if (sSize > 0) {
                        ofs.write(reinterpret_cast<const char*>(snapStream.data()), static_cast<std::streamsize>(sSize));
                    }
                }
            }
        }
        return ofs.good();
    }

    bool loadCache(const std::string& cachePath = "", bool eagerReadFileData = true) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        const std::string path = cachePath.empty() ? getDefaultCachePath() : cachePath;
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) return false;

        auto readExact = [&](void* dst, size_t len) -> bool {
            if (len == 0) return true;
            ifs.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(len));
            return ifs.good() && static_cast<size_t>(ifs.gcount()) == len;
        };

        auto readBoundedString = [&](std::string& out, uint32_t maxLen) -> bool {
            uint32_t len = 0;
            if (!readExact(&len, sizeof(len)) || len > maxLen) return false;
            out.assign(len, '\0');
            return readExact(out.data(), len);
        };

        uint64_t magic = 0;
        if (!readExact(&magic, sizeof(magic)) || magic != 0x5A504F4F4C434831ULL) {
            return false;
        }

        uint32_t poolCount = 0;
        if (!readExact(&poolCount, sizeof(poolCount)) || poolCount > MAX_CACHE_POOLS) {
            return false;
        }

        std::map<std::string, std::shared_ptr<ZfsPool>> loadedPools;

        for (uint32_t p = 0; p < poolCount; ++p) {
            std::string pname;
            if (!readBoundedString(pname, MAX_CACHE_NAME_LEN) || pname.empty()) return false;

            std::string vtype;
            if (!readBoundedString(vtype, MAX_CACHE_NAME_LEN)) return false;

            uint32_t devCount = 0;
            if (!readExact(&devCount, sizeof(devCount)) || devCount > MAX_CACHE_DEVS_PER_POOL) {
                return false;
            }

            std::vector<std::string> devPaths;
            devPaths.reserve(devCount);
            std::vector<std::shared_ptr<IVdev>> childVdevs;
            childVdevs.reserve(devCount);

            for (uint32_t d = 0; d < devCount; ++d) {
                std::string dpath;
                if (!readBoundedString(dpath, MAX_CACHE_NAME_LEN)) return false;
                devPaths.push_back(dpath);

                auto blkDev = CreateWin32BlockDevice(dpath, dpath, 4096, 64 * 1024 * 1024);
                childVdevs.push_back(std::make_shared<DiskVdev>(0x500 + d, dpath, blkDev));
            }

            std::shared_ptr<IVdev> rootVdev;
            if (vtype == "raidz1" && childVdevs.size() >= 3) {
                auto rz = std::make_shared<Raidz1Vdev>(0x300, "raidz1-0");
                for (auto& c : childVdevs) rz->addChild(c);
                rootVdev = rz;
            } else if (vtype == "mirror" && !childVdevs.empty()) {
                auto mir = std::make_shared<MirrorVdev>(0x200, "mirror-0");
                for (auto& c : childVdevs) mir->addChild(c);
                rootVdev = mir;
            } else if (!childVdevs.empty()) {
                rootVdev = childVdevs[0];
            }

            // Prefer real cold-import from on-disk ZFS Vdev Labels + Uberblock + MOS if present
            Status importSt = Status::DataChecksumError;
            auto pool = rootVdev ? ZfsPool::importPool(rootVdev, &importSt, eagerReadFileData) : nullptr;
            const bool importedFromDisk = (pool != nullptr && importSt == Status::Success);
            if (!importedFromDisk) {
                pool = std::make_shared<ZfsPool>(pname, rootVdev);
            }
            pool->setVdevType(vtype);
            pool->setDevicePaths(devPaths);

            uint64_t curTxg = 0;
            if (!readExact(&curTxg, sizeof(curTxg))) return false;

            uint32_t dsCount = 0;
            if (!readExact(&dsCount, sizeof(dsCount)) || dsCount > MAX_CACHE_DATASETS_PER_POOL) {
                return false;
            }

            for (uint32_t dsIdx = 0; dsIdx < dsCount; ++dsIdx) {
                std::string dsName;
                if (!readBoundedString(dsName, MAX_CACHE_NAME_LEN)) return false;

                if (!importedFromDisk) {
                    pool->createDataset(dsName);
                }
                auto ds = pool->getDataset(dsName);

                uint64_t actSize = 0;
                if (!readExact(&actSize, sizeof(actSize)) || actSize > MAX_CACHE_STREAM_BYTES) {
                    return false;
                }
                if (actSize > 0) {
                    std::vector<uint8_t> actBuf(static_cast<size_t>(actSize));
                    if (!readExact(actBuf.data(), static_cast<size_t>(actSize))) return false;
                    if (!importedFromDisk && ds) ds->receiveStream(actBuf);
                }

                uint32_t snapCount = 0;
                if (!readExact(&snapCount, sizeof(snapCount)) || snapCount > MAX_CACHE_SNAPS_PER_DS) {
                    return false;
                }
                for (uint32_t s = 0; s < snapCount; ++s) {
                    std::string sName;
                    if (!readBoundedString(sName, MAX_CACHE_NAME_LEN)) return false;

                    uint64_t sSize = 0;
                    if (!readExact(&sSize, sizeof(sSize)) || sSize > MAX_CACHE_STREAM_BYTES) {
                        return false;
                    }
                    std::vector<uint8_t> sBuf(static_cast<size_t>(sSize));
                    if (sSize > 0) {
                        if (!readExact(sBuf.data(), static_cast<size_t>(sSize))) return false;
                    }
                    if (!importedFromDisk && ds) {
                        ds->receiveSnapshotStream(sName, curTxg, sBuf);
                    }
                }
            }

            loadedPools[pname] = std::move(pool);
        }

        for (auto& [pname, pool] : loadedPools) {
            pools_[pname] = std::move(pool);
        }
        return true;
    }

private:
    TitanZfsSubsystem() = default;
    mutable std::recursive_mutex mutex_;
    std::map<std::string, std::shared_ptr<ZfsPool>> pools_;
};

} // namespace titanzfs
