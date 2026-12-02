#include <iostream>
#include <vector>
#include <string>
#include <cstring>
#include <filesystem>
#include "titanzfs/titanzfs.hpp"
#include "titanzfs/win32_device.hpp"
#include "titanzfs/compression.hpp"
#include "titanzfs/metaslab.hpp"
#include "titanzfs/ipc.hpp"

#ifdef _WIN32
#include "titanzfs/winfsp_bridge.hpp"
#endif

#define TEST_CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::cerr << "\n[TEST FAILURE] Expression failed: " #cond " (line " << __LINE__ << ")\n"; \
            std::exit(1); \
        } \
    } while (0)

// In-Memory Block Device for testing
class MockBlockDevice : public titanzfs::IBlockDevice {
public:
    MockBlockDevice(std::string name, uint64_t totalBlocks, uint64_t blockSize = 4096)
        : name_(std::move(name)), totalBlocks_(totalBlocks), blockSize_(blockSize), storage_(totalBlocks * blockSize, 0) {}

    [[nodiscard]] uint64_t getBlockSize() const noexcept override { return blockSize_; }
    [[nodiscard]] uint64_t getTotalBlocks() const noexcept override { return totalBlocks_; }

    titanzfs::Status readBlocks(uint64_t lba, uint64_t count, void* buffer) override {
        if (!online_) return titanzfs::Status::NoSuchDevice;
        if (lba + count > totalBlocks_) return titanzfs::Status::InvalidParameter;
        std::memcpy(buffer, storage_.data() + (lba * blockSize_), count * blockSize_);
        return titanzfs::Status::Success;
    }

    titanzfs::Status writeBlocks(uint64_t lba, uint64_t count, const void* buffer) override {
        if (!online_) return titanzfs::Status::NoSuchDevice;
        if (lba + count > totalBlocks_) return titanzfs::Status::InvalidParameter;
        std::memcpy(storage_.data() + (lba * blockSize_), buffer, count * blockSize_);
        return titanzfs::Status::Success;
    }

    [[nodiscard]] bool isOnline() const noexcept override { return online_; }
    void setOnline(bool online) noexcept override { online_ = online; }
    [[nodiscard]] const std::string& getDeviceName() const noexcept override { return name_; }

    void corruptByte(uint64_t offset, uint8_t xorMask = 0xFF) {
        if (offset < storage_.size()) {
            storage_[offset] ^= xorMask;
        }
    }

private:
    std::string name_;
    uint64_t totalBlocks_;
    uint64_t blockSize_;
    bool online_{true};
    std::vector<uint8_t> storage_;
};

int main() {
    std::cout << "========================================================================\n";
    std::cout << "        TitanZFS Native C++23 Standalone Test Suite                     \n";
    std::cout << "========================================================================\n\n";

    // ------------------------------------------------------------------------
    // Test 1: Fletcher-4 256-bit Checksum Engine & Bit-Flip Sensitivity
    // ------------------------------------------------------------------------
    std::cout << "[TEST 1] Fletcher-4 256-Bit Checksumming... ";
    {
        std::vector<uint8_t> block(4096, 0x5A);
        titanzfs::Checksum256 cs1 = titanzfs::Fletcher4::Compute(block);
        TEST_CHECK(!cs1.isZero());

        titanzfs::Checksum256 cs2 = titanzfs::Fletcher4::Compute(block);
        TEST_CHECK(cs1 == cs2);

        // Bit flip detection
        block[1337] ^= 0x01;
        titanzfs::Checksum256 cs3 = titanzfs::Fletcher4::Compute(block);
        TEST_CHECK(cs1 != cs3);
        TEST_CHECK(!titanzfs::Fletcher4::Verify(block, cs1));
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 2: Uberblock Ring & Monotonic TXG Progression
    // ------------------------------------------------------------------------
    std::cout << "[TEST 2] 128-Slot Uberblock Ring & Monotonic TXG... ";
    {
        auto dev = std::make_shared<MockBlockDevice>("UberblockDev", 1024);
        auto vdev = std::make_shared<titanzfs::DiskVdev>(0x01, "vdev0", dev);
        titanzfs::ZfsPool pool("testpool", vdev);

        TEST_CHECK(pool.getCurrentTxg() == 1);
        TEST_CHECK(pool.getActiveUberblock().magic == titanzfs::UBERBLOCK_MAGIC_LE);

        for (uint64_t i = 2; i <= 200; ++i) {
            titanzfs::Status st = pool.syncTransactionGroup();
            TEST_CHECK(st == titanzfs::Status::Success);
            TEST_CHECK(pool.getCurrentTxg() == i);
            TEST_CHECK(pool.getActiveUberblock().txg == i);
        }
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 3: Mirror VDEV & Transparent Self-Healing Read Failover
    // ------------------------------------------------------------------------
    std::cout << "[TEST 3] Mirror VDEV & Transparent Read Self-Healing... ";
    {
        auto devA = std::make_shared<MockBlockDevice>("MirrorA", 2048);
        auto devB = std::make_shared<MockBlockDevice>("MirrorB", 2048);

        auto vA = std::make_shared<titanzfs::DiskVdev>(0x10, "dA", devA);
        auto vB = std::make_shared<titanzfs::DiskVdev>(0x20, "dB", devB);

        auto mirror = std::make_shared<titanzfs::MirrorVdev>(0x30, "mirror-0");
        mirror->addChild(vA);
        mirror->addChild(vB);

        std::vector<uint8_t> payload(4096, 0x42);
        titanzfs::Checksum256 expectedCs = titanzfs::Fletcher4::Compute(payload);

        titanzfs::Status st = mirror->write(0, payload.size(), payload.data());
        TEST_CHECK(st == titanzfs::Status::Success);

        // Corrupt MirrorA's underlying disk
        devA->corruptByte(100);

        // Read through Mirror with checksum verification - must self-heal via MirrorB
        std::vector<uint8_t> readBuf(4096, 0);
        st = mirror->read(0, 4096, readBuf.data(), &expectedCs);
        TEST_CHECK(st == titanzfs::Status::Success);
        TEST_CHECK(readBuf == payload);

        // Verify that MirrorA was repaired in-place by self-healing logic
        std::vector<uint8_t> repairCheck(4096, 0);
        st = vA->read(0, 4096, repairCheck.data(), &expectedCs);
        TEST_CHECK(st == titanzfs::Status::Success);
        TEST_CHECK(repairCheck == payload);
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 4: RAID-Z1 Dynamic Single Parity & XOR Degraded Reconstruction
    // ------------------------------------------------------------------------
    std::cout << "[TEST 4] RAID-Z1 Single Parity & XOR Rebuild... ";
    {
        auto d0 = std::make_shared<MockBlockDevice>("Disk0", 4096);
        auto d1 = std::make_shared<MockBlockDevice>("Disk1", 4096);
        auto d2 = std::make_shared<MockBlockDevice>("Disk2", 4096);

        auto v0 = std::make_shared<titanzfs::DiskVdev>(0x101, "v0", d0);
        auto v1 = std::make_shared<titanzfs::DiskVdev>(0x102, "v1", d1);
        auto v2 = std::make_shared<titanzfs::DiskVdev>(0x103, "v2", d2);

        auto rz = std::make_shared<titanzfs::Raidz1Vdev>(0x200, "raidz1-0");
        rz->addChild(v0);
        rz->addChild(v1);
        rz->addChild(v2);

        TEST_CHECK(rz->getState() == titanzfs::VdevState::Online);

        std::vector<uint8_t> data(4096);
        for (size_t i = 0; i < 4096; ++i) data[i] = static_cast<uint8_t>(i & 0xFF);
        titanzfs::Checksum256 cs = titanzfs::Fletcher4::Compute(data);

        titanzfs::Status st = rz->write(0, data.size(), data.data());
        TEST_CHECK(st == titanzfs::Status::Success);

        // Simulate complete drive failure of Disk1
        d1->setOnline(false);
        TEST_CHECK(rz->getState() == titanzfs::VdevState::Degraded);

        // Read degraded data - must reconstruct missing blocks via XOR parity
        std::vector<uint8_t> reconData(4096, 0);
        st = rz->read(0, 4096, reconData.data(), &cs);
        TEST_CHECK(st == titanzfs::Status::Success);
        TEST_CHECK(reconData == data);
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 5: DMU Datasets, CoW Snapshots & Atomic Rollbacks
    // ------------------------------------------------------------------------
    std::cout << "[TEST 5] DMU Datasets, CoW Snapshots & Rollbacks... ";
    {
        titanzfs::ZfsDataset ds("tank/work");
        ds.createFile("/project.txt", false, 1);

        const std::string v1 = "Version 1.0 Initial Data";
        ds.writeFile("/project.txt", v1.data(), v1.size(), 1);

        // Snapshot @snap1
        titanzfs::Status st = ds.createSnapshot("snap1", 1);
        TEST_CHECK(st == titanzfs::Status::Success);

        // Modify file in v2
        const std::string v2 = "Version 2.0 Corrupted Data";
        ds.writeFile("/project.txt", v2.data(), v2.size(), 2);

        char readBuf[128]{0};
        size_t bytesRead = 0;
        ds.readFile("/project.txt", readBuf, sizeof(readBuf), bytesRead);
        TEST_CHECK(std::string(readBuf, bytesRead) == v2);

        // Atomic Rollback to @snap1
        st = ds.rollbackSnapshot("snap1");
        TEST_CHECK(st == titanzfs::Status::Success);

        std::memset(readBuf, 0, sizeof(readBuf));
        ds.readFile("/project.txt", readBuf, sizeof(readBuf), bytesRead);
        TEST_CHECK(std::string(readBuf, bytesRead) == v1);
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 6: Win32 Raw / Sparse Block Device Direct I/O
    // ------------------------------------------------------------------------
    std::cout << "[TEST 6] Win32 Raw / Sparse Block Device I/O... ";
    {
        const std::string testFile = "titanzfs_test_disk.raw";
        auto dev = titanzfs::CreateWin32BlockDevice("testdev", testFile, 4096, 4 * 1024 * 1024);
        TEST_CHECK(dev->isOnline());
        TEST_CHECK(dev->getTotalBlocks() > 0);

        std::vector<uint8_t> writeData(4096, 0xAB);
        titanzfs::Status st = dev->writeBlocks(10, 1, writeData.data());
        TEST_CHECK(st == titanzfs::Status::Success);

        std::vector<uint8_t> readData(4096, 0);
        st = dev->readBlocks(10, 1, readData.data());
        TEST_CHECK(st == titanzfs::Status::Success);
        TEST_CHECK(readData == writeData);

        dev.reset(); // close handle
        std::error_code ec;
        std::filesystem::remove(testFile, ec);
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 7: Metaslab Atomic Extent Allocation, Free Coalescing & Replay
    // ------------------------------------------------------------------------
    std::cout << "[TEST 7] Metaslab Extent Allocation & Spacemap Persistence... ";
    {
        auto mockDev = std::make_shared<MockBlockDevice>("SmDev", 8192);
        auto mockVdev = std::make_shared<titanzfs::DiskVdev>(0x99, "mockVdev", mockDev);

        titanzfs::Metaslab ms(1, 1024, 4096, 256 * 1024);
        TEST_CHECK(ms.getFreeBlocks() == 4096);

        uint64_t b1 = 0, b2 = 0;
        TEST_CHECK(ms.allocate(100, b1));
        TEST_CHECK(b1 == 1024);
        TEST_CHECK(ms.allocate(200, b2));
        TEST_CHECK(b2 == 1124);
        TEST_CHECK(ms.getFreeBlocks() == 4096 - 300);

        // Sync to VDEV
        TEST_CHECK(ms.sync(*mockVdev, 1) == titanzfs::Status::Success);
        size_t count = ms.getPersistedRecordCount();
        TEST_CHECK(count == 2);

        // Free first extent
        TEST_CHECK(ms.free(b1, 100));
        TEST_CHECK(ms.getFreeBlocks() == 4096 - 200);
        TEST_CHECK(ms.sync(*mockVdev, 2) == titanzfs::Status::Success);

        // Replay space map from disk into a fresh Metaslab instance
        titanzfs::Metaslab reloadedMs(1, 1024, 4096, 256 * 1024);
        TEST_CHECK(reloadedMs.load(*mockVdev, 3) == titanzfs::Status::Success);
        TEST_CHECK(reloadedMs.getFreeBlocks() == ms.getFreeBlocks());
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 8: Fast Compression (LZ4, RLE, and 87.5% Threshold)
    // ------------------------------------------------------------------------
    std::cout << "[TEST 8] Fast LZ4 / RLE Compression & 87.5% Threshold... ";
    {
        // 1. All zero block -> RLE
        std::vector<uint8_t> zeroBlock(4096, 0);
        std::vector<uint8_t> compPayload;
        uint64_t compType = 0;
        TEST_CHECK(titanzfs::CompressionEngine::CompressBlock(zeroBlock, compPayload, compType) == titanzfs::Status::Success);
        TEST_CHECK(compType == titanzfs::BP_COMP_RLE);
        TEST_CHECK(compPayload.size() == 9);

        std::vector<uint8_t> decomp(4096, 0xFF);
        TEST_CHECK(titanzfs::CompressionEngine::DecompressBlock(compPayload, decomp, compType) == titanzfs::Status::Success);
        TEST_CHECK(decomp == zeroBlock);

        // 2. Highly compressible repeated text -> LZ4
        std::string pattern = "TitanZFS Native C++23 Storage Engine for Windows NT! ";
        std::vector<uint8_t> textBlock(4096);
        for (size_t i = 0; i < 4096; ++i) textBlock[i] = pattern[i % pattern.size()];

        compPayload.clear();
        TEST_CHECK(titanzfs::CompressionEngine::CompressBlock(textBlock, compPayload, compType) == titanzfs::Status::Success);
        TEST_CHECK(compType == titanzfs::BP_COMP_LZ4);
        TEST_CHECK(compPayload.size() < 4096 * 875 / 1000); // Exceeds 87.5% threshold

        decomp.assign(4096, 0);
        TEST_CHECK(titanzfs::CompressionEngine::DecompressBlock(compPayload, decomp, compType) == titanzfs::Status::Success);
        TEST_CHECK(decomp == textBlock);

        // 3. Incompressible random data -> BP_COMP_OFF (87.5% threshold check)
        std::vector<uint8_t> randomBlock(4096);
        uint32_t seed = 0x87654321;
        for (size_t i = 0; i < 4096; ++i) {
            seed = seed * 1664525U + 1013904223U;
            randomBlock[i] = static_cast<uint8_t>((seed >> 16) & 0xFF);
        }
        compPayload.clear();
        TEST_CHECK(titanzfs::CompressionEngine::CompressBlock(randomBlock, compPayload, compType) == titanzfs::Status::Success);
        TEST_CHECK(compType == titanzfs::BP_COMP_OFF);
        TEST_CHECK(compPayload.size() == 4096);
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 9: ZFS Send / Recv Stream Serialization & Bit-Flip Rejection
    // ------------------------------------------------------------------------
    std::cout << "[TEST 9] ZFS Send / Recv Stream Serialization... ";
    {
        titanzfs::ZfsDataset sourceDs("tank/prod");
        sourceDs.createFile("kernel.sys", false, 1);
        std::vector<uint8_t> kdata(8192, 0xEE);
        sourceDs.writeFile("kernel.sys", kdata.data(), kdata.size(), 1);

        sourceDs.createFile("config.ini", false, 1);
        std::string cfg = "pool=tank\ncompression=lz4\nchecksum=fletcher4\n";
        sourceDs.writeFile("config.ini", cfg.data(), cfg.size(), 1);

        TEST_CHECK(sourceDs.createSnapshot("backup1", 1) == titanzfs::Status::Success);

        // Serialize stream
        std::vector<uint8_t> stream;
        TEST_CHECK(sourceDs.sendSnapshot("backup1", stream) == titanzfs::Status::Success);
        TEST_CHECK(stream.size() >= 10);

        // Ingest into target dataset
        titanzfs::ZfsDataset targetDs("tank/replica");
        TEST_CHECK(targetDs.receiveStream(stream) == titanzfs::Status::Success);
        TEST_CHECK(targetDs.fileExists("kernel.sys"));
        TEST_CHECK(targetDs.fileExists("config.ini"));

        char buf[128]{0};
        size_t br = 0;
        targetDs.readFile("config.ini", buf, sizeof(buf), br);
        TEST_CHECK(std::string(buf, br) == cfg);

        // Test corruption / bit-flip detection on stream
        stream[stream.size() - 5] ^= 0x42;
        titanzfs::ZfsDataset corruptTarget("tank/corrupt");
        TEST_CHECK(corruptTarget.receiveStream(stream) == titanzfs::Status::DataChecksumError);
    }
    std::cout << "PASSED\n";

#ifdef _WIN32
    // ------------------------------------------------------------------------
    // Test 10: WinFsp Userland Filesystem Interface Check
    // ------------------------------------------------------------------------
    std::cout << "[TEST 10] WinFsp Userland Filesystem Interface... ";
    {
        auto& fsp = titanzfs::WinFspApi::Get();
        if (fsp.isAvailable()) {
            TEST_CHECK(fsp.Create != nullptr);
            TEST_CHECK(fsp.SetMountPoint != nullptr);
            TEST_CHECK(fsp.StartDispatcher != nullptr);
            TEST_CHECK(fsp.StopDispatcher != nullptr);
        }
    }
    std::cout << "PASSED\n";
#endif

    // ------------------------------------------------------------------------
    // Test 11: High-Speed Named Pipe / Domain Socket IPC Subsystem
    // ------------------------------------------------------------------------
    std::cout << "[TEST 11] High-Speed Named Pipe IPC Subsystem... ";
    {
        titanzfs::IpcServer server;
        TEST_CHECK(server.start([](uint32_t cmd, const std::string& req, std::string& resp) -> int {
            if (cmd == titanzfs::IpcCmdPing) {
                resp = "PONG";
                return 0;
            }
            if (cmd == titanzfs::IpcCmdCliPass) {
                resp = "CLI_OK:" + req;
                return 0;
            }
            return -1;
        }));

        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        TEST_CHECK(titanzfs::IpcClient::isServerRunning());

        std::string pingResp;
        int code = titanzfs::IpcClient::send(titanzfs::IpcCmdPing, "", pingResp);
        TEST_CHECK(code == 0);
        TEST_CHECK(pingResp == "PONG");

        std::string cliResp;
        code = titanzfs::IpcClient::send(titanzfs::IpcCmdCliPass, "zfs snapshot tank/data@test", cliResp);
        TEST_CHECK(code == 0);
        TEST_CHECK(cliResp == "CLI_OK:zfs snapshot tank/data@test");

        server.stop();
        TEST_CHECK(!server.isRunning());
    }
    std::cout << "PASSED\n";

#ifdef _WIN32
    // ------------------------------------------------------------------------
    // Test 12: Virtual .zfs/snapshot File Navigation & Immutability
    // ------------------------------------------------------------------------
    std::cout << "[TEST 12] Virtual .zfs/snapshot Navigation & Immutability... ";
    {
        auto ds = std::make_shared<titanzfs::ZfsDataset>("tank/test_snap");
        std::string originalContent = "TitanZFS Native NT Filesystem";
        ds->createFile("document.txt", false, 1);
        ds->writeFile("document.txt", originalContent.data(), originalContent.size(), 1);

        TEST_CHECK(ds->createSnapshot("snap_v1", 1) == titanzfs::Status::Success);

        // Modify active file
        std::string modifiedContent = "Overwritten in active dataset";
        ds->writeFile("document.txt", modifiedContent.data(), modifiedContent.size(), 2);

        titanzfs::WinFspMountSession session;
        session.setDataset(ds);

        // Verify root .zfs virtual directory
        titanzfs::FSP_FSCTL_FILE_INFO fi{};
        session.populateFileInfo(".zfs", &fi);
        TEST_CHECK((fi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);

        session.populateFileInfo(".zfs/snapshot", &fi);
        TEST_CHECK((fi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);

        session.populateFileInfo(".zfs/snapshot/snap_v1", &fi);
        TEST_CHECK((fi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);

        // Verify file in snapshot has original size and read-only attribute
        session.populateFileInfo(".zfs/snapshot/snap_v1/document.txt", &fi);
        TEST_CHECK(fi.FileSize == originalContent.size());
        TEST_CHECK((fi.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0);

        // Verify active file has modified size
        session.populateFileInfo("document.txt", &fi);
        TEST_CHECK(fi.FileSize == modifiedContent.size());
    }
    std::cout << "PASSED\n";
#endif

    // ------------------------------------------------------------------------
    // Test 13: Hardening Regressions - LZ4 Tiny Inputs & Malformed Offsets
    // ------------------------------------------------------------------------
    std::cout << "[TEST 13] LZ4 Tiny Inputs (<12B) & Malformed Offsets... ";
    {
        for (size_t sz = 0; sz <= 16; ++sz) {
            std::vector<uint8_t> raw;
            raw.reserve(sz);
            for (size_t i = 0; i < sz; ++i) raw.push_back(static_cast<uint8_t>(0x30 + i));
            std::vector<uint8_t> comp;
            titanzfs::CompressionEngine::CompressLZ4(raw, comp);
            std::vector<uint8_t> decomp(sz, 0xFF);
            TEST_CHECK(titanzfs::CompressionEngine::DecompressLZ4(comp, decomp));
            TEST_CHECK(decomp == raw);
        }
        // Offset == 0 and offset > written bytes must be cleanly rejected
        std::vector<uint8_t> badZeroOff = { 0x10, 0x41, 0x00, 0x00 };
        std::vector<uint8_t> out(16, 0);
        TEST_CHECK(!titanzfs::CompressionEngine::DecompressLZ4(badZeroOff, out));

        std::vector<uint8_t> badHugeOff = { 0x10, 0x41, 0xFF, 0x00 };
        TEST_CHECK(!titanzfs::CompressionEngine::DecompressLZ4(badHugeOff, out));
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 14: Hardening Regressions - Unaligned DiskVdev, Empty Mirror, RAID-Z1 Multi-Stripe
    // ------------------------------------------------------------------------
    std::cout << "[TEST 14] Unaligned DiskVdev, Empty Mirror & RAID-Z1 Multi-Stripe... ";
    {
        // Unaligned cross-block read/write (offset 3000, size 2000 spans block 0 and block 1)
        auto dev = std::make_shared<MockBlockDevice>("UnalignDev", 128, 4096);
        auto vdev = std::make_shared<titanzfs::DiskVdev>(0x777, "u0", dev);
        std::vector<uint8_t> pattern(2000);
        for (size_t i = 0; i < pattern.size(); ++i) pattern[i] = static_cast<uint8_t>((i * 13 + 7) & 0xFF);
        TEST_CHECK(vdev->write(3000, pattern.size(), pattern.data()) == titanzfs::Status::Success);
        std::vector<uint8_t> readBack(2000, 0);
        auto cs = titanzfs::Fletcher4::Compute(pattern);
        TEST_CHECK(vdev->read(3000, readBack.size(), readBack.data(), &cs) == titanzfs::Status::Success);
        TEST_CHECK(readBack == pattern);

        // Zero blockSize guard & overflow guard
        auto zeroBsDev = std::make_shared<MockBlockDevice>("ZeroBS", 0, 0);
        auto zeroVdev = std::make_shared<titanzfs::DiskVdev>(0x778, "z0", zeroBsDev);
        uint8_t dummy = 0;
        TEST_CHECK(zeroVdev->read(0, 1, &dummy) == titanzfs::Status::DeviceError);
        TEST_CHECK(vdev->read(UINT64_MAX - 10, 20, readBack.data()) == titanzfs::Status::InvalidParameter);

        // Empty mirror must be Offline, never Online
        titanzfs::MirrorVdev emptyMirror(0x888, "empty-mirror");
        TEST_CHECK(emptyMirror.getState() == titanzfs::VdevState::Offline);

        // RAID-Z1 multi-stripe (> 2 * 4096 bytes) read/write + degraded reconstruction + RMW error check
        auto d0 = std::make_shared<MockBlockDevice>("RZ0", 256, 4096);
        auto d1 = std::make_shared<MockBlockDevice>("RZ1", 256, 4096);
        auto d2 = std::make_shared<MockBlockDevice>("RZ2", 256, 4096);
        titanzfs::Raidz1Vdev rz(0x900, "raidz1-multi");
        rz.addChild(std::make_shared<titanzfs::DiskVdev>(0x901, "r0", d0));
        rz.addChild(std::make_shared<titanzfs::DiskVdev>(0x902, "r1", d1));
        rz.addChild(std::make_shared<titanzfs::DiskVdev>(0x903, "r2", d2));

        std::vector<uint8_t> multiData(12288); // Spans 3 stripe columns across 2 stripes
        for (size_t i = 0; i < multiData.size(); ++i) multiData[i] = static_cast<uint8_t>((i * 29 + 3) & 0xFF);
        auto multiCs = titanzfs::Fletcher4::Compute(multiData);
        TEST_CHECK(rz.write(1024, multiData.size(), multiData.data()) == titanzfs::Status::Success);

        // Degrade d2 and reconstruct entire multi-stripe span via parity
        d2->setOnline(false);
        std::vector<uint8_t> reconMulti(multiData.size(), 0);
        TEST_CHECK(rz.read(1024, reconMulti.size(), reconMulti.data(), &multiCs) == titanzfs::Status::Success);
        TEST_CHECK(reconMulti == multiData);

        // RMW write must fail cleanly when a disk required for parity update is offline
        TEST_CHECK(rz.write(1024, multiData.size(), multiData.data()) == titanzfs::Status::DeviceError);
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 15: Hardening Regressions - receiveStream Wraparound, Metaslab, Cache & Fletcher-4 Scrub
    // ------------------------------------------------------------------------
    std::cout << "[TEST 15] Stream Wraparound, Metaslab Guards, Cache & Fletcher-4 Scrub... ";
    {
        // 1. Crafted ZfsStream with payloadSize wraparound and >256 MiB uncompressedSize
        std::vector<uint8_t> badStream(sizeof(titanzfs::ZfsStreamHeader) + sizeof(titanzfs::ZfsStreamFileRecord), 0);
        titanzfs::ZfsStreamHeader hdr{};
        hdr.magic = 0x5A46535354524D31ULL;
        hdr.fileCount = 1;
        hdr.streamBirthTxg = 1;
        titanzfs::ZfsStreamFileRecord rec{};
        rec.pathLength = 4;
        rec.payloadSize = UINT64_MAX - 1; // Would wraparound cursor + pathLength + payloadSize!
        rec.uncompressedSize = 512ULL * 1024 * 1024;
        std::memcpy(badStream.data() + sizeof(hdr), &rec, sizeof(rec));
        hdr.streamChecksum = titanzfs::Fletcher4::Compute(
            std::span<const uint8_t>(badStream.data() + sizeof(hdr), sizeof(rec)));
        std::memcpy(badStream.data(), &hdr, sizeof(hdr));
        titanzfs::ZfsDataset recvDs("tank/wraptest");
        TEST_CHECK(recvDs.receiveStream(badStream) != titanzfs::Status::Success);

        // 2. Metaslab double-free rejection & log overflow & load() bounds
        auto smDev = std::make_shared<MockBlockDevice>("SmGuardDev", 4096, 4096);
        auto smVdev = std::make_shared<titanzfs::DiskVdev>(0x555, "smv", smDev);
        titanzfs::Metaslab ms(0, 1024, 512, 256 * 1024, 64); // 64 bytes = max 4 SpaceMapRecords
        uint64_t blk = 0;
        TEST_CHECK(ms.allocate(10, blk));
        TEST_CHECK(ms.free(blk, 10));
        TEST_CHECK(!ms.free(blk, 10)); // Double-free MUST fail!
        TEST_CHECK(ms.sync(*smVdev, 1) == titanzfs::Status::Success); // 2 records used
        TEST_CHECK(ms.allocate(10, blk));
        TEST_CHECK(ms.free(blk, 10));
        TEST_CHECK(ms.allocate(10, blk)); // 3 dirty + 2 persisted = 5 > 4 max records
        TEST_CHECK(ms.sync(*smVdev, 2) == titanzfs::Status::DiskFull);
        TEST_CHECK(ms.load(*smVdev, 1000000) == titanzfs::Status::InvalidParameter);

        // 3. Real Fletcher-4 checksum scrubPool() on MirrorVdev (detects & self-heals bit-rot!)
        auto mDevA = std::make_shared<MockBlockDevice>("ScrubA", 512, 4096);
        auto mDevB = std::make_shared<MockBlockDevice>("ScrubB", 512, 4096);
        auto mvA = std::make_shared<titanzfs::DiskVdev>(0xA1, "scrubA", mDevA);
        auto mvB = std::make_shared<titanzfs::DiskVdev>(0xA2, "scrubB", mDevB);
        auto mirror = std::make_shared<titanzfs::MirrorVdev>(0xA0, "scrub-mirror");
        mirror->addChild(mvA);
        mirror->addChild(mvB);
        titanzfs::ZfsPool scrubPool("scrubtank", mirror);
        std::vector<uint8_t> vBlock(4096, 0xCC);
        TEST_CHECK(scrubPool.writeVerifiedBlock(4096 * 64, vBlock) == titanzfs::Status::Success);
        mDevA->corruptByte(4096 * 64 + 123, 0xFF);
        uint64_t scrubbed = 0, repaired = 0;
        TEST_CHECK(scrubPool.scrubPool(scrubbed, repaired) == titanzfs::Status::Success);
        TEST_CHECK(scrubbed > 0);
        TEST_CHECK(repaired >= 1);
        TEST_CHECK(mvA->getChecksumErrors() >= 1);

        // Single-disk bit-rot detected by scrubPool() with DataChecksumError
        auto sDev = std::make_shared<MockBlockDevice>("SingleScrub", 256, 4096);
        auto sVdev = std::make_shared<titanzfs::DiskVdev>(0xB1, "single", sDev);
        titanzfs::ZfsPool singlePool("singletank", sVdev);
        TEST_CHECK(singlePool.writeVerifiedBlock(4096 * 40, vBlock) == titanzfs::Status::Success);
        sDev->corruptByte(4096 * 40 + 7, 0x01);
        TEST_CHECK(singlePool.scrubPool(scrubbed, repaired) == titanzfs::Status::DataChecksumError);

        // 4. Truncated/oversized zpool.cache rejected safely
        const std::string badCachePath = "bad_zpool_test.cache";
        {
            std::ofstream ofs(badCachePath, std::ios::binary | std::ios::trunc);
            uint64_t magic = 0x5A504F4F4C434831ULL;
            uint32_t bogusCount = 999999999u;
            ofs.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
            ofs.write(reinterpret_cast<const char*>(&bogusCount), sizeof(bogusCount));
        }
        TEST_CHECK(!titanzfs::TitanZfsSubsystem::Get().loadCache(badCachePath));
        std::error_code ec;
        std::filesystem::remove(badCachePath, ec);

        // 5. IPC oversized payload rejected client-side
        std::string hugeReq(titanzfs::MAX_IPC_PAYLOAD_SIZE + 16, 'A');
        std::string ipcResp;
        TEST_CHECK(titanzfs::IpcClient::send(titanzfs::IpcCmdPing, hugeReq, ipcResp) == -1);
    }
    std::cout << "PASSED\n";

#ifdef _WIN32
    // ------------------------------------------------------------------------
    // Test 16: Hardening Regressions - WinFsp 2.1 ABI & Callback Semantics
    // ------------------------------------------------------------------------
    std::cout << "[TEST 16] WinFsp 2.1 ABI Layout & Callback Semantics... ";
    {
        static_assert(offsetof(titanzfs::_FSP_FILE_SYSTEM, UserContext) == 8);
        static_assert(offsetof(titanzfs::FSP_FSCTL_VOLUME_PARAMS, FileSystemName) == 424);
        static_assert(sizeof(titanzfs::FSP_FSCTL_VOLUME_PARAMS) == 504);
        static_assert(offsetof(titanzfs::FSP_FSCTL_DIR_INFO, FileInfo) == 8);
        static_assert(offsetof(titanzfs::FSP_FSCTL_DIR_INFO, FileNameBuf) == 104);
        static_assert(sizeof(titanzfs::FSP_FILE_SYSTEM_INTERFACE) == 64 * sizeof(void*));

        auto pDev = std::make_shared<MockBlockDevice>("VolDev", 4096, 4096); // 16 MiB
        auto pVdev = std::make_shared<titanzfs::DiskVdev>(0xC1, "v0", pDev);
        auto pool = std::make_shared<titanzfs::ZfsPool>("volpool", pVdev);
        pool->createDataset("volpool/data");
        auto ds = pool->getDataset("volpool/data");

        titanzfs::WinFspMountSession sess;
        sess.setDataset(ds);
        sess.setPool(pool);
        titanzfs::FSP_FILE_SYSTEM fakeFs{};
        fakeFs.UserContext = &sess;

        // CbGetVolumeInfo must report real pool capacity (16 MiB, not hardcoded 128 GiB)
        titanzfs::FSP_FSCTL_VOLUME_INFO vinfo{};
        TEST_CHECK(titanzfs::WinFspMountSession::CbGetVolumeInfo(&fakeFs, &vinfo) == STATUS_SUCCESS);
        TEST_CHECK(vinfo.TotalSize == 4096ULL * 4096ULL);

        // CbGetSecurityByName must return STATUS_OBJECT_NAME_NOT_FOUND for missing file
        wchar_t missingName[] = L"\\does_not_exist.txt";
        UINT32 attrs = 0;
        SIZE_T sdSize = 0;
        TEST_CHECK(titanzfs::WinFspMountSession::CbGetSecurityByName(&fakeFs, missingName, &attrs, nullptr, &sdSize) == STATUS_OBJECT_NAME_NOT_FOUND);

        // CbCreate must succeed once and return STATUS_OBJECT_NAME_COLLISION on duplicate
        wchar_t fileName[] = L"\\hello.txt";
        PVOID fctx = nullptr;
        titanzfs::FSP_FSCTL_FILE_INFO fi{};
        TEST_CHECK(titanzfs::WinFspMountSession::CbCreate(&fakeFs, fileName, 0, 0, FILE_ATTRIBUTE_NORMAL, nullptr, 0, &fctx, &fi) == STATUS_SUCCESS);
        TEST_CHECK(fctx != nullptr);
        PVOID fctxDup = nullptr;
        TEST_CHECK(titanzfs::WinFspMountSession::CbCreate(&fakeFs, fileName, 0, 0, FILE_ATTRIBUTE_NORMAL, nullptr, 0, &fctxDup, &fi) == STATUS_OBJECT_NAME_COLLISION);

        // CbWrite WriteToEndOfFile (with Offset == UINT64_MAX) + ConstrainedIo (no extend)
        char msg1[] = "Hello";
        ULONG xfer = 0;
        TEST_CHECK(titanzfs::WinFspMountSession::CbWrite(&fakeFs, fctx, msg1, UINT64_MAX, 5, TRUE, FALSE, &xfer, &fi) == STATUS_SUCCESS);
        TEST_CHECK(xfer == 5 && fi.FileSize == 5);

        char msg2[] = "World!";
        TEST_CHECK(titanzfs::WinFspMountSession::CbWrite(&fakeFs, fctx, msg2, 3, 6, FALSE, TRUE, &xfer, &fi) == STATUS_SUCCESS);
        TEST_CHECK(xfer == 2 && fi.FileSize == 5); // ConstrainedIo clamped at EOF!

        // CbRead EOF must return STATUS_END_OF_FILE
        char rbuf[16]{};
        TEST_CHECK(titanzfs::WinFspMountSession::CbRead(&fakeFs, fctx, rbuf, 5, 10, &xfer) == STATUS_END_OF_FILE);
        TEST_CHECK(xfer == 0);
        TEST_CHECK(titanzfs::WinFspMountSession::CbRead(&fakeFs, fctx, rbuf, 0, 10, &xfer) == STATUS_SUCCESS);
        TEST_CHECK(xfer == 5 && std::memcmp(rbuf, "HelWo", 5) == 0);

        titanzfs::WinFspMountSession::CbClose(&fakeFs, fctx);
    }
    std::cout << "PASSED\n";
#endif

    // ------------------------------------------------------------------------
    // Test 17: 4x Vdev Labels (L0-L3), NVList Config & Corrupt Uberblock Fallback
    // ------------------------------------------------------------------------
    std::cout << "[TEST 17] 4x Vdev Labels (L0-L3), NVList & Corrupt Uberblock Recovery... ";
    {
        auto dev = std::make_shared<titanzfs::MemoryBlockDevice>("LabelDev", 2048, 4096); // 8 MiB
        auto vdev = std::make_shared<titanzfs::DiskVdev>(0x1701, "vdev-lbl", dev);

        uint64_t txgBeforeMut = 0;
        uint64_t txgAfterMut = 0;
        uint64_t savedPoolGuid = 0;
        {
            auto pool = titanzfs::ZfsPool::createPool("lblpool", vdev);
            TEST_CHECK(pool != nullptr);
            savedPoolGuid = pool->getPoolGuid();
            TEST_CHECK(pool->createDataset("lblpool/cfg") == titanzfs::Status::Success);
            auto ds = pool->getDataset("lblpool/cfg");
            TEST_CHECK(ds != nullptr);
            const std::string v1 = "Stable Committed State TXG-N";
            TEST_CHECK(ds->writeFile("state.txt", v1.data(), v1.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            txgBeforeMut = pool->getCurrentTxg();

            // Verify ALL 4 Vdev Labels (L0, L1 at start; L2, L3 at end) have valid NVList + ZioEck + Uberblock at txg % 128
            const uint64_t totalBytes = dev->getTotalBytes();
            const uint64_t slot = txgBeforeMut % titanzfs::UBERBLOCK_RING_SLOTS;
            for (uint32_t lbl = 0; lbl < titanzfs::VDEV_LABEL_COUNT; ++lbl) {
                const uint64_t lblOff = titanzfs::VdevLabelOffset(totalBytes, lbl);
                std::vector<uint8_t> phys(static_cast<size_t>(titanzfs::VDEV_PHYS_SIZE));
                TEST_CHECK(dev->readRawBytes(lblOff + titanzfs::VDEV_PHYS_OFFSET, phys));
                TEST_CHECK(titanzfs::Fletcher4::VerifyZioEck(phys));

                titanzfs::NvList nvl;
                std::span<const uint8_t> nvlSpan(phys.data(), phys.size() - sizeof(titanzfs::ZioEck));
                TEST_CHECK(titanzfs::NvList::decode(nvlSpan, nvl));
                TEST_CHECK(nvl.getString("name").value_or("") == "lblpool");
                TEST_CHECK(nvl.getUint64("version").value_or(0) == titanzfs::SPA_VERSION);
                TEST_CHECK(nvl.getUint64("pool_guid").value_or(0) == savedPoolGuid);
                TEST_CHECK(nvl.getNvList("vdev_tree") != nullptr);

                std::vector<uint8_t> ubBuf(titanzfs::UBERBLOCK_SIZE);
                TEST_CHECK(dev->readRawBytes(lblOff + titanzfs::VDEV_UBERBLOCK_OFFSET + slot * titanzfs::UBERBLOCK_SIZE, ubBuf));
                TEST_CHECK(titanzfs::Fletcher4::VerifyZioEck(ubBuf));
                titanzfs::Uberblock ub{};
                std::memcpy(&ub, ubBuf.data(), sizeof(ub));
                TEST_CHECK(ub.magic == titanzfs::UBERBLOCK_MAGIC_LE);
                TEST_CHECK(ub.txg == txgBeforeMut);
                TEST_CHECK(!ub.rootBp.isHole());
            }

            // Now commit TXG N+1 with modified data
            const std::string v2 = "Unstable Future State TXG-N+1";
            TEST_CHECK(ds->writeFile("state.txt", v2.data(), v2.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            txgAfterMut = pool->getCurrentTxg();
            TEST_CHECK(txgAfterMut == txgBeforeMut + 1);
        }

        // Corrupt TXG N+1 uberblock across ALL 4 labels (L0-L3) to simulate torn/corrupted newest commit
        const uint64_t totalBytes = dev->getTotalBytes();
        const uint64_t badSlot = txgAfterMut % titanzfs::UBERBLOCK_RING_SLOTS;
        for (uint32_t lbl = 0; lbl < titanzfs::VDEV_LABEL_COUNT; ++lbl) {
            const uint64_t ubOff = titanzfs::VdevLabelOffset(totalBytes, lbl) +
                                   titanzfs::VDEV_UBERBLOCK_OFFSET + badSlot * titanzfs::UBERBLOCK_SIZE;
            dev->corruptByte(ubOff + 24, 0x55);
        }

        // Cold import must skip corrupted TXG N+1 uberblocks and recover TXG N cleanly!
        auto vdevCold = std::make_shared<titanzfs::DiskVdev>(0x1701, "vdev-lbl-cold", dev);
        titanzfs::Status importSt = titanzfs::Status::DeviceError;
        auto imported = titanzfs::ZfsPool::importPool(vdevCold, &importSt);
        TEST_CHECK(importSt == titanzfs::Status::Success && imported != nullptr);
        TEST_CHECK(imported->getName() == "lblpool");
        TEST_CHECK(imported->getPoolGuid() == savedPoolGuid);
        TEST_CHECK(imported->getCurrentTxg() == txgBeforeMut);

        auto dsCold = imported->getDataset("lblpool/cfg");
        TEST_CHECK(dsCold != nullptr);
        std::vector<uint8_t> recovered;
        TEST_CHECK(dsCold->readFile("state.txt", recovered) == titanzfs::Status::Success);
        TEST_CHECK(std::string(recovered.begin(), recovered.end()) == "Stable Committed State TXG-N");
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 18: Full Cold-Remount Persistence on MemoryBlockDevice
    //          (Datasets, Nested Dirs, Small & >64 KiB Multi-Block Files, LZ4, Rename, CoW Snapshots)
    // ------------------------------------------------------------------------
    std::cout << "[TEST 18] Cold-Remount Persistence on MemoryBlockDevice... ";
    {
        auto memDev = std::make_shared<titanzfs::MemoryBlockDevice>("MemPersist0", 4096, 4096); // 16 MiB

        // Prepare deterministic payloads: small, >64 KiB compressible (LZ4 + L1 indirect), >64 KiB incompressible (L1 indirect)
        const std::string smallV1 = "Small config v1: checksum=fletcher4\n";
        const std::string smallV2 = "Small config v2: OVERWRITTEN after snapshot!\n";

        std::vector<uint8_t> bigCompV1(96 * 1024); // 96 KiB (>64 KiB, 6x 16 KiB blocks -> L1 indirect + LZ4!)
        const std::string rep = "TitanZFS-Persistent-CoW-Merkle-Tree-Block-Payload-2026! ";
        for (size_t i = 0; i < bigCompV1.size(); ++i) {
            bigCompV1[i] = static_cast<uint8_t>(rep[i % rep.size()]);
        }

        std::vector<uint8_t> bigCompV2(80 * 1024); // 80 KiB overwritten live version
        const std::string rep2 = "LIVE-POST-SNAPSHOT-DATA-9876543210-ZFS-COW! ";
        for (size_t i = 0; i < bigCompV2.size(); ++i) {
            bigCompV2[i] = static_cast<uint8_t>(rep2[i % rep2.size()]);
        }

        std::vector<uint8_t> bigRandom(88 * 1024); // 88 KiB (>64 KiB incompressible -> L1 indirect + raw!)
        uint32_t rng = 0x13579BDFu;
        for (size_t i = 0; i < bigRandom.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            bigRandom[i] = static_cast<uint8_t>((rng >> 16) & 0xFF);
        }

        uint64_t expectedTxg = 0;
        uint64_t expectedFreeBlocks = 0;
        uint64_t expectedAllocBlocks = 0;

        {
            auto vdev = std::make_shared<titanzfs::DiskVdev>(0x1801, "mem0", memDev);
            auto pool = titanzfs::ZfsPool::createPool("memtank", vdev);
            TEST_CHECK(pool != nullptr);

            TEST_CHECK(pool->createDataset("memtank/work") == titanzfs::Status::Success);
            TEST_CHECK(pool->createDataset("memtank/archive") == titanzfs::Status::Success);
            auto work = pool->getDataset("memtank/work");
            auto arch = pool->getDataset("memtank/archive");
            TEST_CHECK(work != nullptr && arch != nullptr);
            work->setMountPoint("Z:");

            // Nested directories
            TEST_CHECK(work->createDirectory("projects", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(work->createDirectory("projects/kernel", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(work->createDirectory("projects/kernel/drivers", pool->getCurrentTxg()) == titanzfs::Status::Success);

            // Files before snapshot
            TEST_CHECK(work->writeFile("projects/config.ini", smallV1.data(), smallV1.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(work->writeFile("projects/kernel/big_text.log", bigCompV1.data(), bigCompV1.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(work->writeFile("projects/kernel/drivers/temp_del.txt", "delete me later", 15, pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(work->writeFile("projects/old_name.txt", "renamed payload", 15, pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(arch->writeFile("random_blob.bin", bigRandom.data(), bigRandom.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);

            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);

            // Verify >64 KiB files genuinely created L1 indirect blocks on disk!
            std::vector<titanzfs::BlockPointer> dataBps, indBps;
            TEST_CHECK(work->getFileBlockPointers("projects/kernel/big_text.log", dataBps, &indBps) == titanzfs::Status::Success);
            TEST_CHECK(dataBps.size() == 6); // 96 KiB / 16 KiB = 6 blocks
            TEST_CHECK(indBps.size() >= 1);  // L1 indirect block allocated!
            TEST_CHECK(titanzfs::GetCompressionType(dataBps[0]) == titanzfs::BP_COMP_LZ4);

            // Take CoW snapshot @before_edits
            TEST_CHECK(work->createSnapshot("before_edits", pool->getCurrentTxg()) == titanzfs::Status::Success);

            // Mutate live dataset: overwrite small & >64 KiB file, delete file, rename file
            TEST_CHECK(work->writeFile("projects/config.ini", smallV2.data(), smallV2.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(work->writeFile("projects/kernel/big_text.log", bigCompV2.data(), bigCompV2.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(work->removeFile("projects/kernel/drivers/temp_del.txt") == titanzfs::Status::Success);
            TEST_CHECK(work->renameFile("projects/old_name.txt", "projects/new_name.txt", pool->getCurrentTxg()) == titanzfs::Status::Success);

            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            expectedTxg = pool->getCurrentTxg();
            expectedFreeBlocks = pool->getMetaslabGroup()->getTotalFreeBlocks();
            expectedAllocBlocks = pool->getMetaslabGroup()->getTotalAllocatedBlocks();
            TEST_CHECK(expectedAllocBlocks > 0);
            // Pool object completely destroyed when leaving this scope!
        }

        // Cold import into a brand-new ZfsPool purely from memDev
        titanzfs::Status importSt = titanzfs::Status::DeviceError;
        auto coldPool = titanzfs::ZfsPool::importPoolFromDevices({ memDev }, &importSt);
        TEST_CHECK(importSt == titanzfs::Status::Success && coldPool != nullptr);
        TEST_CHECK(coldPool->getName() == "memtank");
        TEST_CHECK(coldPool->getCurrentTxg() == expectedTxg);
        TEST_CHECK(coldPool->getMetaslabGroup()->getTotalFreeBlocks() == expectedFreeBlocks);
        TEST_CHECK(coldPool->getMetaslabGroup()->getTotalAllocatedBlocks() == expectedAllocBlocks);

        auto coldWork = coldPool->getDataset("memtank/work");
        auto coldArch = coldPool->getDataset("memtank/archive");
        TEST_CHECK(coldWork != nullptr && coldArch != nullptr);
        TEST_CHECK(coldWork->getMountPoint() == "Z:");

        // Nested directories preserved
        TEST_CHECK(coldWork->isDirectory("projects"));
        TEST_CHECK(coldWork->isDirectory("projects/kernel"));
        TEST_CHECK(coldWork->isDirectory("projects/kernel/drivers"));

        // Deleted & renamed paths accurate in live dataset
        TEST_CHECK(!coldWork->fileExists("projects/kernel/drivers/temp_del.txt"));
        TEST_CHECK(!coldWork->fileExists("projects/old_name.txt"));
        TEST_CHECK(coldWork->fileExists("projects/new_name.txt"));

        std::vector<uint8_t> buf;
        TEST_CHECK(coldWork->readFile("projects/new_name.txt", buf) == titanzfs::Status::Success);
        TEST_CHECK(std::string(buf.begin(), buf.end()) == "renamed payload");

        // Live files match exact post-overwrite bytes
        TEST_CHECK(coldWork->readFile("projects/config.ini", buf) == titanzfs::Status::Success);
        TEST_CHECK(std::string(buf.begin(), buf.end()) == smallV2);

        TEST_CHECK(coldWork->readFile("projects/kernel/big_text.log", buf) == titanzfs::Status::Success);
        TEST_CHECK(buf == bigCompV2);

        TEST_CHECK(coldArch->readFile("random_blob.bin", buf) == titanzfs::Status::Success);
        TEST_CHECK(buf == bigRandom);

        // CoW Snapshot @before_edits preserves exact pre-overwrite bytes & pre-delete file!
        TEST_CHECK(coldWork->snapshotFileExists("before_edits", "projects/kernel/drivers/temp_del.txt"));
        TEST_CHECK(coldWork->readSnapshotFile("before_edits", "projects/kernel/drivers/temp_del.txt", buf) == titanzfs::Status::Success);
        TEST_CHECK(std::string(buf.begin(), buf.end()) == "delete me later");

        TEST_CHECK(coldWork->readSnapshotFile("before_edits", "projects/config.ini", buf) == titanzfs::Status::Success);
        TEST_CHECK(std::string(buf.begin(), buf.end()) == smallV1);

        TEST_CHECK(coldWork->readSnapshotFile("before_edits", "projects/kernel/big_text.log", buf) == titanzfs::Status::Success);
        TEST_CHECK(buf == bigCompV1);

        // Scrub the cold-imported pool -> 0 errors!
        uint64_t scrubbed = 0, repaired = 0, detected = 0;
        TEST_CHECK(coldPool->scrubPool(scrubbed, repaired, detected) == titanzfs::Status::Success);
        TEST_CHECK(scrubbed > 10 && repaired == 0 && detected == 0);
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 19: Full Cold-Remount Persistence on Real FileBlockDevice
    // ------------------------------------------------------------------------
    std::cout << "[TEST 19] Cold-Remount Persistence on Real FileBlockDevice... ";
    {
        const std::string imgPath = "titanzfs_cold_persist_test.img";
        {
            std::error_code ec;
            std::filesystem::remove(imgPath, ec);
        }

        const std::string liveText = "Live file after snapshot on real FileBlockDevice!";
        const std::string snapText = "Original pre-snapshot file on real FileBlockDevice!";
        std::vector<uint8_t> bigFile(104 * 1024); // 104 KiB (>64 KiB, multi-block with L1 indirect)
        for (size_t i = 0; i < bigFile.size(); ++i) {
            bigFile[i] = static_cast<uint8_t>(((i * 37) ^ (i >> 5)) & 0xFF);
        }
        std::vector<uint8_t> bigFileV2(72 * 1024, 0x7A);
        for (size_t i = 0; i < bigFileV2.size(); i += 17) bigFileV2[i] = static_cast<uint8_t>(i & 0xFF);

        uint64_t savedTxg = 0;
        {
            auto fdev = std::make_shared<titanzfs::FileBlockDevice>("file0", imgPath, 4096, 16ULL * 1024 * 1024);
            TEST_CHECK(fdev->isOnline());
            auto vdev = std::make_shared<titanzfs::DiskVdev>(0x1901, "file-vdev0", fdev);
            auto pool = titanzfs::ZfsPool::createPool("filetank", vdev);
            TEST_CHECK(pool != nullptr);

            TEST_CHECK(pool->createDataset("filetank/prod") == titanzfs::Status::Success);
            auto ds = pool->getDataset("filetank/prod");
            TEST_CHECK(ds->createDirectory("etc", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(ds->createDirectory("etc/zfs", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(ds->writeFile("etc/zfs/note.txt", snapText.data(), snapText.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(ds->writeFile("etc/zfs/payload.bin", bigFile.data(), bigFile.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(ds->writeFile("etc/zfs/ephemeral.tmp", "bye", 3, pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);

            TEST_CHECK(ds->createSnapshot("snap_disk", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(ds->writeFile("etc/zfs/note.txt", liveText.data(), liveText.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(ds->writeFile("etc/zfs/payload.bin", bigFileV2.data(), bigFileV2.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(ds->removeFile("etc/zfs/ephemeral.tmp") == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            savedTxg = pool->getCurrentTxg();
            // FileBlockDevice & ZfsPool completely closed and destroyed here!
        }

        // Reopen raw file in a brand-new FileBlockDevice & cold-import via openPool/importPoolFromDevices
        {
            auto fdevCold = std::make_shared<titanzfs::FileBlockDevice>("file0-cold", imgPath, 4096, 0);
            TEST_CHECK(fdevCold->isOnline());
            TEST_CHECK(fdevCold->getTotalBytes() == 16ULL * 1024 * 1024);

            titanzfs::Status st = titanzfs::Status::DeviceError;
            auto coldPool = titanzfs::ZfsPool::importPoolFromDevices({ fdevCold }, &st);
            TEST_CHECK(st == titanzfs::Status::Success && coldPool != nullptr);
            TEST_CHECK(coldPool->getName() == "filetank");
            TEST_CHECK(coldPool->getCurrentTxg() == savedTxg);

            auto ds = coldPool->getDataset("filetank/prod");
            TEST_CHECK(ds != nullptr);
            TEST_CHECK(ds->isDirectory("etc") && ds->isDirectory("etc/zfs"));
            TEST_CHECK(!ds->fileExists("etc/zfs/ephemeral.tmp"));

            std::vector<uint8_t> out;
            TEST_CHECK(ds->readFile("etc/zfs/note.txt", out) == titanzfs::Status::Success);
            TEST_CHECK(std::string(out.begin(), out.end()) == liveText);
            TEST_CHECK(ds->readFile("etc/zfs/payload.bin", out) == titanzfs::Status::Success);
            TEST_CHECK(out == bigFileV2);

            TEST_CHECK(ds->readSnapshotFile("snap_disk", "etc/zfs/note.txt", out) == titanzfs::Status::Success);
            TEST_CHECK(std::string(out.begin(), out.end()) == snapText);
            TEST_CHECK(ds->readSnapshotFile("snap_disk", "etc/zfs/payload.bin", out) == titanzfs::Status::Success);
            TEST_CHECK(out == bigFile);
            TEST_CHECK(ds->snapshotFileExists("snap_disk", "etc/zfs/ephemeral.tmp"));

            uint64_t scrubbed = 0, repaired = 0, detected = 0;
            TEST_CHECK(coldPool->scrubPool(scrubbed, repaired, detected) == titanzfs::Status::Success);
            TEST_CHECK(scrubbed > 0 && repaired == 0 && detected == 0);
        }

        std::error_code ec;
        std::filesystem::remove(imgPath, ec);
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 20: Multi-Session Persistence Across 3 Cold Imports with Advancing TXGs
    // ------------------------------------------------------------------------
    std::cout << "[TEST 20] Multi-Session Persistence Across 3 Cold Imports (Advancing TXGs)... ";
    {
        auto dev = std::make_shared<titanzfs::MemoryBlockDevice>("MultiSessDev", 4096, 4096); // 16 MiB
        uint64_t txg1 = 0, txg2 = 0, txg3 = 0, txg4 = 0;

        // Session 1: Initial creation
        {
            auto pool = titanzfs::ZfsPool::createPool("sesspool", std::make_shared<titanzfs::DiskVdev>(0x2001, "s0", dev));
            TEST_CHECK(pool->createDataset("sesspool/ds1") == titanzfs::Status::Success);
            auto ds1 = pool->getDataset("sesspool/ds1");
            TEST_CHECK(ds1->writeFile("gen.txt", "session-1", 9, pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            txg1 = pool->getCurrentTxg();
            TEST_CHECK(txg1 >= 2);
        }

        // Cold Import #1 -> Session 2 mutations
        {
            auto pool = titanzfs::ZfsPool::importPoolFromDevices({ dev });
            TEST_CHECK(pool != nullptr && pool->getCurrentTxg() == txg1);
            auto ds1 = pool->getDataset("sesspool/ds1");
            TEST_CHECK(ds1 != nullptr);
            std::vector<uint8_t> d;
            TEST_CHECK(ds1->readFile("gen.txt", d) == titanzfs::Status::Success);
            TEST_CHECK(std::string(d.begin(), d.end()) == "session-1");

            TEST_CHECK(ds1->createSnapshot("s1", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(ds1->writeFile("gen.txt", "session-2", 9, pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->createDataset("sesspool/ds2") == titanzfs::Status::Success);
            auto ds2 = pool->getDataset("sesspool/ds2");
            std::vector<uint8_t> data70k(70 * 1024, 0x33);
            TEST_CHECK(ds2->writeFile("chunk.dat", data70k.data(), data70k.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            txg2 = pool->getCurrentTxg();
            TEST_CHECK(txg2 > txg1);
        }

        // Cold Import #2 -> Session 3 mutations
        {
            auto pool = titanzfs::ZfsPool::importPoolFromDevices({ dev });
            TEST_CHECK(pool != nullptr && pool->getCurrentTxg() == txg2);
            auto ds1 = pool->getDataset("sesspool/ds1");
            TEST_CHECK(ds1 != nullptr);
            TEST_CHECK(ds1->createSnapshot("s2", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(ds1->writeFile("gen.txt", "session-3-final", 15, pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            txg3 = pool->getCurrentTxg();
            TEST_CHECK(txg3 > txg2);
        }

        // Cold Import #3 -> Verify complete history & allocate more on TXG 4
        {
            auto pool = titanzfs::ZfsPool::importPoolFromDevices({ dev });
            TEST_CHECK(pool != nullptr && pool->getCurrentTxg() == txg3);
            auto ds1 = pool->getDataset("sesspool/ds1");
            auto ds2 = pool->getDataset("sesspool/ds2");
            TEST_CHECK(ds1 != nullptr && ds2 != nullptr);

            std::vector<uint8_t> d;
            TEST_CHECK(ds1->readFile("gen.txt", d) == titanzfs::Status::Success);
            TEST_CHECK(std::string(d.begin(), d.end()) == "session-3-final");
            TEST_CHECK(ds1->readSnapshotFile("s1", "gen.txt", d) == titanzfs::Status::Success);
            TEST_CHECK(std::string(d.begin(), d.end()) == "session-1");
            TEST_CHECK(ds1->readSnapshotFile("s2", "gen.txt", d) == titanzfs::Status::Success);
            TEST_CHECK(std::string(d.begin(), d.end()) == "session-2");
            TEST_CHECK(ds2->readFile("chunk.dat", d) == titanzfs::Status::Success);
            TEST_CHECK(d.size() == 70 * 1024 && d[0] == 0x33 && d.back() == 0x33);

            // Commit one more TXG to verify allocator stays healthy across cold imports
            TEST_CHECK(ds1->writeFile("post_import.txt", "ok", 2, pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            txg4 = pool->getCurrentTxg();
            TEST_CHECK(txg4 == txg3 + 1);

            uint64_t scrubbed = 0, repaired = 0, detected = 0;
            TEST_CHECK(pool->scrubPool(scrubbed, repaired, detected) == titanzfs::Status::Success);
            TEST_CHECK(detected == 0 && repaired == 0 && scrubbed > 0);
        }
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 21: Real Raw-Disk Bit-Rot Detection on Single-Disk Pool via scrubPool()
    // ------------------------------------------------------------------------
    std::cout << "[TEST 21] Raw-Disk Bit-Rot Detection on Single-Disk Pool (Data & Indirect)... ";
    {
        auto dev = std::make_shared<titanzfs::MemoryBlockDevice>("RotSingleDev", 4096, 4096); // 16 MiB
        std::vector<uint8_t> bigPayload(80 * 1024); // 5x 16 KiB blocks -> L1 indirect + L0 data
        for (size_t i = 0; i < bigPayload.size(); ++i) bigPayload[i] = static_cast<uint8_t>((i * 53 + 11) & 0xFF);

        uint64_t dataBlockOffset = 0;
        uint64_t indBlockOffset = 0;

        {
            auto vdev = std::make_shared<titanzfs::DiskVdev>(0x2101, "single0", dev);
            auto pool = titanzfs::ZfsPool::createPool("rotpool", vdev);
            TEST_CHECK(pool->createDataset("rotpool/data") == titanzfs::Status::Success);
            auto ds = pool->getDataset("rotpool/data");
            ds->setCompressionEnabled(false); // Store raw blocks for deterministic offset inspection
            TEST_CHECK(ds->writeFile("critical.bin", bigPayload.data(), bigPayload.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);

            std::vector<titanzfs::BlockPointer> dataBps, indBps;
            TEST_CHECK(ds->getFileBlockPointers("critical.bin", dataBps, &indBps) == titanzfs::Status::Success);
            TEST_CHECK(dataBps.size() == 5 && indBps.size() == 1);
            dataBlockOffset = dataBps[2].dva[0].offset;
            indBlockOffset = indBps[0].dva[0].offset;

            // Baseline scrub is 100% clean
            uint64_t scrubbed = 0, repaired = 0, detected = 0;
            TEST_CHECK(pool->scrubPool(scrubbed, repaired, detected) == titanzfs::Status::Success);
            TEST_CHECK(detected == 0 && repaired == 0);

            // Inject raw bit-rot directly into L0 data block #2 on the backing IBlockDevice!
            dev->corruptByte(dataBlockOffset + 512, 0x80);

            // Direct readFile() must catch the Fletcher-4 mismatch!
            std::vector<uint8_t> rd;
            TEST_CHECK(ds->readFile("critical.bin", rd) == titanzfs::Status::DataChecksumError);

            // scrubPool() must detect the corrupted L0 data block!
            TEST_CHECK(pool->scrubPool(scrubbed, repaired, detected) == titanzfs::Status::DataChecksumError);
            TEST_CHECK(detected >= 1 && repaired == 0);
        }

        // Cold-importing a pool with an isolated corrupted data block must still succeed so scrubPool() can report it!
        {
            auto coldPool = titanzfs::ZfsPool::importPoolFromDevices({ dev });
            TEST_CHECK(coldPool != nullptr);
            uint64_t scrubbed = 0, repaired = 0, detected = 0;
            TEST_CHECK(coldPool->scrubPool(scrubbed, repaired, detected) == titanzfs::Status::DataChecksumError);
            TEST_CHECK(detected >= 1);

            // Also corrupt the L1 indirect metadata block and confirm scrubPool() flags it too
            dev->corruptByte(indBlockOffset + 16, 0x01);
            TEST_CHECK(coldPool->scrubPool(scrubbed, repaired, detected) == titanzfs::Status::DataChecksumError);
            TEST_CHECK(detected >= 1);
        }
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 22: Real 2-Disk Mirror Self-Healing (Read Failover + Scrub Repair + 0-Error Re-Scrub)
    // ------------------------------------------------------------------------
    std::cout << "[TEST 22] 2-Disk Mirror Bit-Rot Read Failover & Scrub Self-Healing... ";
    {
        auto disk0 = std::make_shared<titanzfs::MemoryBlockDevice>("MirDisk0", 4096, 4096); // 16 MiB
        auto disk1 = std::make_shared<titanzfs::MemoryBlockDevice>("MirDisk1", 4096, 4096); // 16 MiB

        std::vector<uint8_t> alphaData(80 * 1024); // 80 KiB multi-block (L1 indirect + 5x L0)
        for (size_t i = 0; i < alphaData.size(); ++i) alphaData[i] = static_cast<uint8_t>((i * 19 + 5) & 0xFF);

        std::vector<uint8_t> betaData(24 * 1024); // 24 KiB (2x direct L0)
        for (size_t i = 0; i < betaData.size(); ++i) betaData[i] = static_cast<uint8_t>((i * 41 + 9) & 0xFF);

        uint64_t alphaBlk0Off = 0;
        uint64_t alphaBlk3Off = 0;
        uint64_t alphaIndOff = 0;
        uint64_t betaBlk0Off = 0;

        {
            auto v0 = std::make_shared<titanzfs::DiskVdev>(0x2201, "disk0", disk0);
            auto v1 = std::make_shared<titanzfs::DiskVdev>(0x2202, "disk1", disk1);
            auto mirror = std::make_shared<titanzfs::MirrorVdev>(0x2200, "mirror-0");
            mirror->addChild(v0);
            mirror->addChild(v1);

            auto pool = titanzfs::ZfsPool::createPool("mirtank", mirror);
            TEST_CHECK(pool->createDataset("mirtank/vault") == titanzfs::Status::Success);
            auto ds = pool->getDataset("mirtank/vault");
            ds->setCompressionEnabled(false);
            TEST_CHECK(ds->writeFile("alpha.bin", alphaData.data(), alphaData.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(ds->writeFile("beta.bin", betaData.data(), betaData.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            TEST_CHECK(ds->createSnapshot("golden", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);

            std::vector<titanzfs::BlockPointer> aDataBps, aIndBps, bDataBps;
            TEST_CHECK(ds->getFileBlockPointers("alpha.bin", aDataBps, &aIndBps) == titanzfs::Status::Success);
            TEST_CHECK(ds->getFileBlockPointers("beta.bin", bDataBps, nullptr) == titanzfs::Status::Success);
            TEST_CHECK(aDataBps.size() == 5 && aIndBps.size() == 1 && bDataBps.size() == 2);

            alphaBlk0Off = aDataBps[0].dva[0].offset;
            alphaBlk3Off = aDataBps[3].dva[0].offset;
            alphaIndOff  = aIndBps[0].dva[0].offset;
            betaBlk0Off  = bDataBps[0].dva[0].offset;
        }

        // Corrupt raw bytes on disk 0 across data blocks, L1 indirect block, AND Vdev Label L0!
        disk0->corruptByte(alphaBlk0Off + 77, 0xFF);
        disk0->corruptByte(alphaBlk3Off + 300, 0xAA);
        disk0->corruptByte(alphaIndOff  + 40, 0x55);
        disk0->corruptByte(betaBlk0Off  + 1024, 0x0F);
        disk0->corruptByte(titanzfs::VDEV_PHYS_OFFSET + 32, 0xCC); // Corrupt L0 vdev_phys NVList on disk 0!

        // Cold-import the 2-disk Mirror pool from {disk0, disk1}
        titanzfs::Status impSt = titanzfs::Status::DeviceError;
        auto coldMirrorPool = titanzfs::ZfsPool::importPoolFromDevices({ disk0, disk1 }, &impSt);
        TEST_CHECK(impSt == titanzfs::Status::Success && coldMirrorPool != nullptr);
        TEST_CHECK(coldMirrorPool->getName() == "mirtank");

        auto coldDs = coldMirrorPool->getDataset("mirtank/vault");
        TEST_CHECK(coldDs != nullptr);

        // 1. Reading corrupted files transparently returns 100% uncorrupted bytes via healthy disk 1!
        std::vector<uint8_t> readAlpha, readBeta;
        TEST_CHECK(coldDs->readFile("alpha.bin", readAlpha) == titanzfs::Status::Success);
        TEST_CHECK(readAlpha == alphaData);
        TEST_CHECK(coldDs->readFile("beta.bin", readBeta) == titanzfs::Status::Success);
        TEST_CHECK(readBeta == betaData);

        // Re-corrupt betaBlk0Off on disk 0 (in case round-robin read already healed it) so scrubPool MUST repair it!
        disk0->corruptByte(betaBlk0Off + 2048, 0xF0);

        // 2. First scrubPool() detects corruption on disk 0 and self-heals disk 0 from disk 1!
        uint64_t scrubbed1 = 0, repaired1 = 0, detected1 = 0;
        TEST_CHECK(coldMirrorPool->scrubPool(scrubbed1, repaired1, detected1) == titanzfs::Status::Success);
        TEST_CHECK(scrubbed1 > 0);
        TEST_CHECK(detected1 == 0);
        TEST_CHECK(repaired1 >= 2); // At least L0 label + betaBlk0 (and any unhealed alpha blocks)!

        // 3. Verify disk 0 raw bytes now match disk 1 at every corrupted sector!
        auto verifySectorMatch = [&](uint64_t off) {
            std::vector<uint8_t> b0(4096), b1(4096);
            TEST_CHECK(disk0->readRawBytes(off, b0));
            TEST_CHECK(disk1->readRawBytes(off, b1));
            TEST_CHECK(b0 == b1);
        };
        verifySectorMatch(alphaBlk0Off);
        verifySectorMatch(alphaBlk3Off);
        verifySectorMatch(alphaIndOff);
        verifySectorMatch(betaBlk0Off);

        // 4. Second scrubPool() reports 0 errors detected and 0 errors repaired!
        uint64_t scrubbed2 = 0, repaired2 = 0, detected2 = 0;
        TEST_CHECK(coldMirrorPool->scrubPool(scrubbed2, repaired2, detected2) == titanzfs::Status::Success);
        TEST_CHECK(scrubbed2 == scrubbed1);
        TEST_CHECK(repaired2 == 0);
        TEST_CHECK(detected2 == 0);

        // 5. Cold-import from ONLY the healed disk 0 alone (without disk 1!) and verify 100% clean scrub & reads!
        {
            auto soloDisk0Vdev = std::make_shared<titanzfs::DiskVdev>(0x2201, "healed-disk0", disk0);
            titanzfs::Status soloSt = titanzfs::Status::DeviceError;
            auto soloPool = titanzfs::ZfsPool::importPool(soloDisk0Vdev, &soloSt);
            TEST_CHECK(soloSt == titanzfs::Status::Success && soloPool != nullptr);
            auto soloDs = soloPool->getDataset("mirtank/vault");
            TEST_CHECK(soloDs != nullptr);
            std::vector<uint8_t> soloAlpha, soloBeta, soloSnap;
            TEST_CHECK(soloDs->readFile("alpha.bin", soloAlpha) == titanzfs::Status::Success && soloAlpha == alphaData);
            TEST_CHECK(soloDs->readFile("beta.bin", soloBeta) == titanzfs::Status::Success && soloBeta == betaData);
            TEST_CHECK(soloDs->readSnapshotFile("golden", "alpha.bin", soloSnap) == titanzfs::Status::Success && soloSnap == alphaData);

            uint64_t sSolo = 0, rSolo = 0, dSolo = 0;
            TEST_CHECK(soloPool->scrubPool(sSolo, rSolo, dSolo) == titanzfs::Status::Success);
            TEST_CHECK(rSolo == 0 && dSolo == 0);
        }
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 23: File-Backed 2-Disk Mirror Self-Healing & Degraded RAID-Z1 Cold Import
    // ------------------------------------------------------------------------
    std::cout << "[TEST 23] FileBlockDevice 2-Disk Mirror Self-Healing & RAID-Z1 Cold Import... ";
    {
        // Part A: 2-disk Mirror self-healing across real FileBlockDevice raw image files
        const std::string mImg0 = "titanzfs_mirror_heal_0.img";
        const std::string mImg1 = "titanzfs_mirror_heal_1.img";
        {
            std::error_code ec;
            std::filesystem::remove(mImg0, ec);
            std::filesystem::remove(mImg1, ec);
        }

        std::vector<uint8_t> mirPayload(72 * 1024);
        for (size_t i = 0; i < mirPayload.size(); ++i) mirPayload[i] = static_cast<uint8_t>((i * 67 + 13) & 0xFF);
        uint64_t targetBlkOff = 0;

        {
            auto f0 = std::make_shared<titanzfs::FileBlockDevice>("mf0", mImg0, 4096, 8ULL * 1024 * 1024);
            auto f1 = std::make_shared<titanzfs::FileBlockDevice>("mf1", mImg1, 4096, 8ULL * 1024 * 1024);
            auto mir = std::make_shared<titanzfs::MirrorVdev>(0x2300, "mirror-0");
            mir->addChild(std::make_shared<titanzfs::DiskVdev>(0x2301, mImg0, f0));
            mir->addChild(std::make_shared<titanzfs::DiskVdev>(0x2302, mImg1, f1));

            auto pool = titanzfs::ZfsPool::createPool("fmirtank", mir);
            TEST_CHECK(pool->createDataset("fmirtank/data") == titanzfs::Status::Success);
            auto ds = pool->getDataset("fmirtank/data");
            ds->setCompressionEnabled(false);
            TEST_CHECK(ds->writeFile("mirror_file.bin", mirPayload.data(), mirPayload.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);

            std::vector<titanzfs::BlockPointer> bps;
            TEST_CHECK(ds->getFileBlockPointers("mirror_file.bin", bps, nullptr) == titanzfs::Status::Success);
            TEST_CHECK(bps.size() >= 5);
            targetBlkOff = bps[1].dva[0].offset;
        }

        // Reopen files fresh, inject raw bit-rot into file 0, cold-import, read via file 1, scrub & heal file 0!
        {
            auto f0 = std::make_shared<titanzfs::FileBlockDevice>("mf0-cold", mImg0, 4096, 0);
            auto f1 = std::make_shared<titanzfs::FileBlockDevice>("mf1-cold", mImg1, 4096, 0);
            TEST_CHECK(f0->corruptByte(targetBlkOff + 100, 0xFF) == titanzfs::Status::Success);

            auto coldPool = titanzfs::ZfsPool::importPoolFromDevices({ f0, f1 });
            TEST_CHECK(coldPool != nullptr && coldPool->getName() == "fmirtank");
            auto ds = coldPool->getDataset("fmirtank/data");
            TEST_CHECK(ds != nullptr);

            std::vector<uint8_t> out;
            TEST_CHECK(ds->readFile("mirror_file.bin", out) == titanzfs::Status::Success);
            TEST_CHECK(out == mirPayload);

            // Re-corrupt a byte on disk 0 and verify scrubPool repairs it and second scrub reports 0 errors
            TEST_CHECK(f0->corruptByte(targetBlkOff + 200, 0xAA) == titanzfs::Status::Success);
            uint64_t s1 = 0, r1 = 0, d1 = 0;
            TEST_CHECK(coldPool->scrubPool(s1, r1, d1) == titanzfs::Status::Success);
            TEST_CHECK(r1 >= 1 && d1 == 0);

            uint64_t s2 = 0, r2 = 0, d2 = 0;
            TEST_CHECK(coldPool->scrubPool(s2, r2, d2) == titanzfs::Status::Success);
            TEST_CHECK(r2 == 0 && d2 == 0);
        }

        {
            std::error_code ec;
            std::filesystem::remove(mImg0, ec);
            std::filesystem::remove(mImg1, ec);
        }

        // Part B: 3-disk RAID-Z1 persistent cold import & degraded 1-disk-offline read
        auto r0 = std::make_shared<titanzfs::MemoryBlockDevice>("RZCold0", 1024, 4096); // 4 MiB each -> 8 MiB usable
        auto r1 = std::make_shared<titanzfs::MemoryBlockDevice>("RZCold1", 1024, 4096);
        auto r2 = std::make_shared<titanzfs::MemoryBlockDevice>("RZCold2", 1024, 4096);
        const std::string rzText = "RAID-Z1 Persistent Cold-Imported Parity-Protected Payload!";
        {
            auto rz = std::make_shared<titanzfs::Raidz1Vdev>(0x2310, "raidz1-0");
            rz->addChild(std::make_shared<titanzfs::DiskVdev>(0x2311, "r0", r0));
            rz->addChild(std::make_shared<titanzfs::DiskVdev>(0x2312, "r1", r1));
            rz->addChild(std::make_shared<titanzfs::DiskVdev>(0x2313, "r2", r2));
            auto pool = titanzfs::ZfsPool::createPool("rztank", rz);
            TEST_CHECK(pool->createDataset("rztank/store") == titanzfs::Status::Success);
            auto ds = pool->getDataset("rztank/store");
            TEST_CHECK(ds->writeFile("parity.txt", rzText.data(), rzText.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
        }
        {
            auto rzCold = std::make_shared<titanzfs::Raidz1Vdev>(0x2310, "raidz1-cold");
            rzCold->addChild(std::make_shared<titanzfs::DiskVdev>(0x2311, "r0", r0));
            rzCold->addChild(std::make_shared<titanzfs::DiskVdev>(0x2312, "r1", r1));
            rzCold->addChild(std::make_shared<titanzfs::DiskVdev>(0x2313, "r2", r2));

            // Take disk 1 completely offline BEFORE cold import!
            r1->setOnline(false);
            TEST_CHECK(rzCold->getState() == titanzfs::VdevState::Degraded);

            auto coldPool = titanzfs::ZfsPool::importPool(rzCold);
            TEST_CHECK(coldPool != nullptr && coldPool->getName() == "rztank");
            auto ds = coldPool->getDataset("rztank/store");
            TEST_CHECK(ds != nullptr);
            std::vector<uint8_t> out;
            TEST_CHECK(ds->readFile("parity.txt", out) == titanzfs::Status::Success);
            TEST_CHECK(std::string(out.begin(), out.end()) == rzText);
        }
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 24: Wave-10 Multi-TXG CoW Merkle-Tree (L0/L1/L2) Overwrite/Truncate/
    //          Delete & Free-Space Reclamation Stress (Fletcher-4 & SHA-256)
    // ------------------------------------------------------------------------
    std::cout << "[TEST 24] Wave-10 Multi-TXG CoW Merkle-Tree (L0/L1/L2) & Space-Map Reclamation... ";
    {
        // 1. Verify FIPS 180-4 SHA-256 test vectors ("abc" and "")
        {
            const std::string abc = "abc";
            auto csAbc = titanzfs::Sha256::Compute(std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(abc.data()), abc.size()));
            TEST_CHECK(csAbc.words[0] == 0xba7816bf8f01cfeaULL);
            TEST_CHECK(csAbc.words[1] == 0x414140de5dae2223ULL);
            TEST_CHECK(csAbc.words[2] == 0xb00361a396177a9cULL);
            TEST_CHECK(csAbc.words[3] == 0xb410ff61f20015adULL);
            TEST_CHECK(titanzfs::Sha256::Verify(std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(abc.data()), abc.size()), csAbc));

            auto csEmpty = titanzfs::Sha256::Compute(std::span<const uint8_t>{});
            TEST_CHECK(csEmpty.words[0] == 0xe3b0c44298fc1c14ULL);
            TEST_CHECK(csEmpty.words[1] == 0x9afbf4c8996fb924ULL);
            TEST_CHECK(csEmpty.words[2] == 0x27ae41e4649b934cULL);
            TEST_CHECK(csEmpty.words[3] == 0xa495991b7852b855ULL);
        }

        auto makePattern = [](size_t len, uint32_t seed) {
            std::vector<uint8_t> buf(len);
            uint64_t x = static_cast<uint64_t>(seed) * 0x9E3779B97F4A7C15ULL ^ 0xA5A5A5A55A5A5A5AULL;
            for (size_t i = 0; i < len; ++i) {
                x ^= x << 13;
                x ^= x >> 7;
                x ^= x << 17;
                buf[i] = static_cast<uint8_t>(x & 0xFF);
            }
            return buf;
        };

        auto checkSpaceMapInvariant = [](const titanzfs::ZfsPool& pool) {
            const uint64_t allocated = pool.getMetaslabGroup()->getTotalAllocatedBlocks();
            const uint64_t live = pool.getLiveExtentBlockCount();
            const uint64_t deferred = pool.getDeferredFreeBlockCount();
            TEST_CHECK(allocated == live + deferred);
        };

        // 32 MiB device (8192 * 4 KiB blocks)
        auto dev = std::make_shared<titanzfs::MemoryBlockDevice>("W10CoWDev", 8192, 4096);
        uint64_t baselineAllocated = 0;
        uint64_t baselineLive = 0;
        uint64_t baselineDeferred = 0;
        std::map<std::string, std::vector<uint8_t>> expectedFletcher;
        std::map<std::string, std::vector<uint8_t>> expectedSha256;
        std::vector<uint8_t> snapL2Expected;

        {
            auto vdev = std::make_shared<titanzfs::DiskVdev>(0x2401, "w10-cow", dev);
            auto pool = titanzfs::ZfsPool::createPool("w10tank", vdev);
            TEST_CHECK(pool != nullptr);
            TEST_CHECK(pool->createDataset("w10tank/fletcher") == titanzfs::Status::Success);
            TEST_CHECK(pool->createDataset("w10tank/sha256") == titanzfs::Status::Success);

            auto dsF4 = pool->getDataset("w10tank/fletcher");
            auto dsSha = pool->getDataset("w10tank/sha256");
            TEST_CHECK(dsF4 != nullptr && dsSha != nullptr);
            dsF4->setRecordSize(4096);
            dsF4->setCompressionEnabled(false);
            dsF4->setChecksumType(titanzfs::BP_CKSUM_FLETCHER4);
            dsSha->setRecordSize(4096);
            dsSha->setCompressionEnabled(false);
            dsSha->setChecksumType(titanzfs::BP_CKSUM_SHA256);

            // Sync 4 empty-dataset TXGs so steady-state CoW baseline stabilizes (MOS + SpaceMap + DatasetDir)
            // Drain 6 TXGs: 2 TXGs reclaim deleted user L0/L1/L2 extents, and 2 more reclaim
            // the temporarily expanded multi-block SpaceMapPhys that carried the large deferred-free list!
            for (int t = 0; t < 6; ++t) {
                TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
                checkSpaceMapInvariant(*pool);
            }
            baselineAllocated = pool->getMetaslabGroup()->getTotalAllocatedBlocks();
            baselineLive = pool->getLiveExtentBlockCount();
            baselineDeferred = pool->getDeferredFreeBlockCount();
            TEST_CHECK(baselineAllocated > 0 && baselineAllocated == baselineLive + baselineDeferred);

            // TXG A: Populate L0 (<=12 KiB), L1 (72-128 KiB), and L2 (>384 KiB = 104 blocks -> 4 L1 + 1 L2!)
            const std::vector<std::pair<std::string, size_t>> initialSpecs = {
                { "l0_small_0.bin",   4096 },
                { "l0_small_1.bin",  11776 }, // 3 direct blocks -> nLevels == 1
                { "l1_med_0.bin",    73728 }, // 18 blocks (>64 KiB) -> nLevels == 2
                { "l1_med_1.bin",   135168 }, // 33 blocks (2 L1 indirect blocks) -> nLevels == 2
                { "l1_med_2.bin",    81920 }, // 20 blocks -> nLevels == 2
                { "l2_deep_0.bin",  425984 }, // 104 blocks (>384 KiB, 4 L1 + 1 L2!) -> nLevels == 3
                { "l2_deep_1.bin",  401408 }  // 98 blocks (>384 KiB, 4 L1 + 1 L2!) -> nLevels == 3
            };

            uint32_t seed = 100;
            for (const auto& [fname, fsz] : initialSpecs) {
                auto pF4 = makePattern(fsz, seed++);
                auto pSha = makePattern(fsz, seed++);
                TEST_CHECK(dsF4->writeFile(fname, pF4.data(), pF4.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
                TEST_CHECK(dsSha->writeFile(fname, pSha.data(), pSha.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
                expectedFletcher[fname] = std::move(pF4);
                expectedSha256[fname] = std::move(pSha);
            }
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            checkSpaceMapInvariant(*pool);

            // Verify exact Merkle tree depths (L0=1, L1=2, L2=3) and checksum types on both datasets
            const auto& f4Files = dsF4->getFiles();
            const auto& shaFiles = dsSha->getFiles();
            TEST_CHECK(f4Files.at("l0_small_1.bin").dnode.nLevels == 1);
            TEST_CHECK(f4Files.at("l1_med_1.bin").dnode.nLevels == 2);
            TEST_CHECK(f4Files.at("l2_deep_0.bin").dnode.nLevels == 3);
            TEST_CHECK(shaFiles.at("l0_small_1.bin").dnode.nLevels == 1);
            TEST_CHECK(shaFiles.at("l1_med_1.bin").dnode.nLevels == 2);
            TEST_CHECK(shaFiles.at("l2_deep_0.bin").dnode.nLevels == 3);
            TEST_CHECK(shaFiles.at("l2_deep_0.bin").dnode.checksumType == titanzfs::BP_CKSUM_SHA256);

            std::vector<titanzfs::BlockPointer> shaL0, shaInd;
            TEST_CHECK(dsSha->getFileBlockPointers("l2_deep_0.bin", shaL0, &shaInd) == titanzfs::Status::Success);
            TEST_CHECK(shaL0.size() == 104);
            TEST_CHECK(shaInd.size() == 5); // 1 L2 + 4 L1 indirect blocks
            for (const auto& bp : shaL0) TEST_CHECK(titanzfs::GetChecksumType(bp) == titanzfs::BP_CKSUM_SHA256);
            for (const auto& bp : shaInd) TEST_CHECK(titanzfs::GetChecksumType(bp) == titanzfs::BP_CKSUM_SHA256);

            std::vector<titanzfs::BlockPointer> f4L0, f4Ind;
            TEST_CHECK(dsF4->getFileBlockPointers("l2_deep_0.bin", f4L0, &f4Ind) == titanzfs::Status::Success);
            TEST_CHECK(f4L0.size() == 104 && f4Ind.size() == 5);
            for (const auto& bp : f4L0) TEST_CHECK(titanzfs::GetChecksumType(bp) == titanzfs::BP_CKSUM_FLETCHER4);
            for (const auto& bp : f4Ind) TEST_CHECK(titanzfs::GetChecksumType(bp) == titanzfs::BP_CKSUM_FLETCHER4);

            // Snapshot SHA-256 dataset while l2_deep_0.bin is intact
            snapL2Expected = expectedSha256.at("l2_deep_0.bin");
            TEST_CHECK(dsSha->createSnapshot("snap_l2", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            checkSpaceMapInvariant(*pool);

            // Multi-TXG CoW overwrite, shrink (L2 -> L0), grow (L0 -> L2), truncate-to-zero, delete & recreate!
            for (int round = 0; round < 5; ++round) {
                // Shrink L2 file -> L0 (8 KiB) on even rounds, grow back -> L2 (412 KiB) on odd rounds
                const size_t deepSz = (round % 2 == 0) ? 8192 : 421888;
                auto newF4Deep = makePattern(deepSz, 1000 + round * 10);
                auto newShaDeep = makePattern(deepSz, 2000 + round * 10);
                TEST_CHECK(dsF4->writeFile("l2_deep_0.bin", newF4Deep.data(), newF4Deep.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
                TEST_CHECK(dsSha->writeFile("l2_deep_0.bin", newShaDeep.data(), newShaDeep.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
                expectedFletcher["l2_deep_0.bin"] = std::move(newF4Deep);
                expectedSha256["l2_deep_0.bin"] = std::move(newShaDeep);

                // Grow l0_small_0.bin into L1 (>64 KiB) or L2 (>384 KiB) and back
                const size_t smallSz = (round == 2) ? 405504 : ((round % 2 == 0) ? 77824 : 6144);
                auto newF4Small = makePattern(smallSz, 3000 + round * 10);
                auto newShaSmall = makePattern(smallSz, 4000 + round * 10);
                TEST_CHECK(dsF4->writeFile("l0_small_0.bin", newF4Small.data(), newF4Small.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
                TEST_CHECK(dsSha->writeFile("l0_small_0.bin", newShaSmall.data(), newShaSmall.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
                expectedFletcher["l0_small_0.bin"] = std::move(newF4Small);
                expectedSha256["l0_small_0.bin"] = std::move(newShaSmall);

                // Truncate l1_med_2.bin to 0 bytes on round 1, then repopulate on round 2
                if (round == 1) {
                    TEST_CHECK(dsF4->writeFile("l1_med_2.bin", nullptr, 0, pool->getCurrentTxg()) == titanzfs::Status::Success);
                    TEST_CHECK(dsSha->writeFile("l1_med_2.bin", nullptr, 0, pool->getCurrentTxg()) == titanzfs::Status::Success);
                    expectedFletcher["l1_med_2.bin"].clear();
                    expectedSha256["l1_med_2.bin"].clear();
                } else if (round == 2) {
                    auto repF4 = makePattern(90112, 5000);
                    auto repSha = makePattern(90112, 5001);
                    TEST_CHECK(dsF4->writeFile("l1_med_2.bin", repF4.data(), repF4.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
                    TEST_CHECK(dsSha->writeFile("l1_med_2.bin", repSha.data(), repSha.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
                    expectedFletcher["l1_med_2.bin"] = std::move(repF4);
                    expectedSha256["l1_med_2.bin"] = std::move(repSha);
                }

                // Delete l2_deep_1.bin on round 1, recreate it on round 3
                if (round == 1) {
                    TEST_CHECK(dsF4->deleteFile("l2_deep_1.bin") == titanzfs::Status::Success);
                    TEST_CHECK(dsSha->deleteFile("l2_deep_1.bin") == titanzfs::Status::Success);
                    expectedFletcher.erase("l2_deep_1.bin");
                    expectedSha256.erase("l2_deep_1.bin");
                } else if (round == 3) {
                    auto recF4 = makePattern(413696, 6000);
                    auto recSha = makePattern(413696, 6001);
                    TEST_CHECK(dsF4->writeFile("l2_deep_1.bin", recF4.data(), recF4.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
                    TEST_CHECK(dsSha->writeFile("l2_deep_1.bin", recSha.data(), recSha.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
                    expectedFletcher["l2_deep_1.bin"] = std::move(recF4);
                    expectedSha256["l2_deep_1.bin"] = std::move(recSha);
                }

                TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
                checkSpaceMapInvariant(*pool);
            }
        }

        // Cold Re-import #1: verify persisted checksum types, all files, snapshot, scrub, then delete all & reclaim!
        {
            auto vdevCold = std::make_shared<titanzfs::DiskVdev>(0x2401, "w10-cow-cold1", dev);
            titanzfs::Status st = titanzfs::Status::DeviceError;
            auto pool = titanzfs::ZfsPool::importPool(vdevCold, &st);
            TEST_CHECK(st == titanzfs::Status::Success && pool != nullptr);
            checkSpaceMapInvariant(*pool);

            auto dsF4 = pool->getDataset("w10tank/fletcher");
            auto dsSha = pool->getDataset("w10tank/sha256");
            TEST_CHECK(dsF4 != nullptr && dsSha != nullptr);
            TEST_CHECK(dsF4->getChecksumType() == titanzfs::BP_CKSUM_FLETCHER4);
            TEST_CHECK(dsSha->getChecksumType() == titanzfs::BP_CKSUM_SHA256);

            for (const auto& [fname, exp] : expectedFletcher) {
                std::vector<uint8_t> got;
                TEST_CHECK(dsF4->readFile(fname, got) == titanzfs::Status::Success);
                TEST_CHECK(got == exp);
            }
            for (const auto& [fname, exp] : expectedSha256) {
                std::vector<uint8_t> got;
                TEST_CHECK(dsSha->readFile(fname, got) == titanzfs::Status::Success);
                TEST_CHECK(got == exp);
            }

            // Snapshot must still hold the original 416 KiB SHA-256 L2 payload bit-for-bit!
            std::vector<uint8_t> snapGot;
            TEST_CHECK(dsSha->readSnapshotFile("snap_l2", "l2_deep_0.bin", snapGot) == titanzfs::Status::Success);
            TEST_CHECK(snapGot == snapL2Expected);

            uint64_t scrubbed = 0, repaired = 0, detected = 0;
            TEST_CHECK(pool->scrubPool(scrubbed, repaired, detected) == titanzfs::Status::Success);
            TEST_CHECK(scrubbed > 200 && repaired == 0 && detected == 0);

            // Delete snapshot and ALL files in both datasets, then drain 3 TXGs to reclaim every single block!
            TEST_CHECK(dsSha->destroySnapshot("snap_l2") == titanzfs::Status::Success);
            for (const auto& [fname, _] : expectedFletcher) {
                TEST_CHECK(dsF4->deleteFile(fname) == titanzfs::Status::Success);
            }
            for (const auto& [fname, _] : expectedSha256) {
                TEST_CHECK(dsSha->deleteFile(fname) == titanzfs::Status::Success);
            }
            // Drain 6 TXGs: 2 TXGs reclaim deleted user L0/L1/L2 extents, and 2 more reclaim
            // the temporarily expanded multi-block SpaceMapPhys that carried the large deferred-free list!
            for (int t = 0; t < 6; ++t) {
                TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
                checkSpaceMapInvariant(*pool);
            }
            TEST_CHECK(pool->getLiveExtentBlockCount() == baselineLive);
            TEST_CHECK(pool->getDeferredFreeBlockCount() == baselineDeferred);
            TEST_CHECK(pool->getMetaslabGroup()->getTotalAllocatedBlocks() == baselineAllocated);
        }

        // Cold Re-import #2: verify zero space-map leaks persisted cleanly on disk
        {
            auto vdevCold2 = std::make_shared<titanzfs::DiskVdev>(0x2401, "w10-cow-cold2", dev);
            titanzfs::Status st = titanzfs::Status::DeviceError;
            auto pool = titanzfs::ZfsPool::importPool(vdevCold2, &st);
            TEST_CHECK(st == titanzfs::Status::Success && pool != nullptr);
            checkSpaceMapInvariant(*pool);
            TEST_CHECK(pool->getLiveExtentBlockCount() == baselineLive);
            TEST_CHECK(pool->getDeferredFreeBlockCount() == baselineDeferred);
            TEST_CHECK(pool->getMetaslabGroup()->getTotalAllocatedBlocks() == baselineAllocated);

            uint64_t scrubbed = 0, repaired = 0, detected = 0;
            TEST_CHECK(pool->scrubPool(scrubbed, repaired, detected) == titanzfs::Status::Success);
            TEST_CHECK(repaired == 0 && detected == 0);
        }
    }
    std::cout << "PASSED\n";

    // ------------------------------------------------------------------------
    // Test 25: Wave-10 2-Disk Mirror Simultaneous Label/Uberblock/Data Bit-Rot
    //          Self-Healing + Malformed ZfsSendStream & Binary NvList Fuzzing
    // ------------------------------------------------------------------------
    std::cout << "[TEST 25] Wave-10 2-Disk Mirror Bit-Rot Fuzz/Heal & SendStream/NvList Fuzzing... ";
    {
        auto xorshift64 = [](uint64_t& state) -> uint64_t {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            return state;
        };

        // ---- Part A: 2-Disk Mirror Simultaneous L0-L3 Label + Uberblock Ring + L0/L1/L2 Bit-Rot ----
        constexpr uint64_t kMirBlocks = 6144; // 24 MiB per disk
        constexpr uint64_t kMirBytes = kMirBlocks * 4096ULL;
        auto disk0 = std::make_shared<titanzfs::MemoryBlockDevice>("W10Mir0", kMirBlocks, 4096);
        auto disk1 = std::make_shared<titanzfs::MemoryBlockDevice>("W10Mir1", kMirBlocks, 4096);

        std::vector<uint8_t> f4Payload(81920);   // 20 * 4 KiB -> L1 indirect, Fletcher-4
        std::vector<uint8_t> shaPayload(413696); // 101 * 4 KiB -> L2 double-indirect, SHA-256!
        {
            uint64_t st = 0xCAFEBABE12345678ULL;
            for (auto& b : f4Payload) b = static_cast<uint8_t>(xorshift64(st) & 0xFF);
            for (auto& b : shaPayload) b = static_cast<uint8_t>(xorshift64(st) & 0xFF);
        }

        uint64_t latestTxg = 0;
        std::vector<titanzfs::BlockPointer> f4L0Bps, f4IndBps, shaL0Bps, shaIndBps;
        std::vector<uint8_t> validSendStream;
        std::vector<uint8_t> validNvListBytes;

        {
            auto mir = std::make_shared<titanzfs::MirrorVdev>(0x2500, "w10-mirror");
            mir->addChild(std::make_shared<titanzfs::DiskVdev>(0x2501, "w10-d0", disk0));
            mir->addChild(std::make_shared<titanzfs::DiskVdev>(0x2502, "w10-d1", disk1));
            auto pool = titanzfs::ZfsPool::createPool("w10mir", mir);
            TEST_CHECK(pool != nullptr);

            TEST_CHECK(pool->createDataset("w10mir/f4") == titanzfs::Status::Success);
            TEST_CHECK(pool->createDataset("w10mir/sha") == titanzfs::Status::Success);
            auto dsF4 = pool->getDataset("w10mir/f4");
            auto dsSha = pool->getDataset("w10mir/sha");
            dsF4->setRecordSize(4096);
            dsF4->setCompressionEnabled(false);
            dsF4->setChecksumType(titanzfs::BP_CKSUM_FLETCHER4);
            dsSha->setRecordSize(4096);
            dsSha->setCompressionEnabled(false);
            dsSha->setChecksumType(titanzfs::BP_CKSUM_SHA256);

            // Commit multiple TXGs so historical uberblock ring slots are populated
            TEST_CHECK(dsF4->writeFile("f4_l1.bin", f4Payload.data(), f4Payload.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);

            TEST_CHECK(dsSha->writeFile("sha_l2.bin", shaPayload.data(), shaPayload.size(), pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(dsSha->createSnapshot("snap_base", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);

            TEST_CHECK(dsF4->createSnapshot("snap_f4", pool->getCurrentTxg()) == titanzfs::Status::Success);
            TEST_CHECK(pool->syncTransactionGroup() == titanzfs::Status::Success);
            latestTxg = pool->getCurrentTxg();
            TEST_CHECK(latestTxg >= 4);

            TEST_CHECK(dsF4->getFileBlockPointers("f4_l1.bin", f4L0Bps, &f4IndBps) == titanzfs::Status::Success);
            TEST_CHECK(dsSha->getFileBlockPointers("sha_l2.bin", shaL0Bps, &shaIndBps) == titanzfs::Status::Success);
            TEST_CHECK(f4L0Bps.size() == 20 && f4IndBps.size() == 1);
            TEST_CHECK(shaL0Bps.size() == 101 && shaIndBps.size() == 5); // 1 L2 + 4 L1

            // Export a valid send stream & label NVList as seed corpora for Part B fuzzing
            TEST_CHECK(dsF4->sendSnapshot("snap_f4", validSendStream) == titanzfs::Status::Success);
            TEST_CHECK(!validSendStream.empty());

            titanzfs::NvList cfg;
            TEST_CHECK(titanzfs::ZfsPool::readLabelConfig(*mir, cfg) == titanzfs::Status::Success);
            validNvListBytes = cfg.encode();
            TEST_CHECK(!validNvListBytes.empty());
        }

        const uint64_t activeSlot = latestTxg % titanzfs::UBERBLOCK_RING_SLOTS;
        const uint64_t prevSlot = (latestTxg - 1) % titanzfs::UBERBLOCK_RING_SLOTS;
        const uint64_t unusedSlot = (latestTxg + 17) % titanzfs::UBERBLOCK_RING_SLOTS;

        auto corruptRegion = [&](const std::shared_ptr<titanzfs::MemoryBlockDevice>& d, uint64_t off, uint8_t xorMask) {
            d->corruptByte(off, xorMask);
        };

        // 1. Corrupt Vdev Label vdev_phys across BOTH legs simultaneously (including BOTH L0 labels!)
        //    Surviving good copies: disk0 L1/L3, disk1 L2
        corruptRegion(disk0, titanzfs::VdevLabelOffset(kMirBytes, 0) + titanzfs::VDEV_PHYS_OFFSET + 32, 0x5A);
        corruptRegion(disk0, titanzfs::VdevLabelOffset(kMirBytes, 2) + titanzfs::VDEV_PHYS_OFFSET + 64, 0xA5);
        corruptRegion(disk1, titanzfs::VdevLabelOffset(kMirBytes, 0) + titanzfs::VDEV_PHYS_OFFSET + 40, 0xFF);
        corruptRegion(disk1, titanzfs::VdevLabelOffset(kMirBytes, 1) + titanzfs::VDEV_PHYS_OFFSET + 80, 0x3C);
        corruptRegion(disk1, titanzfs::VdevLabelOffset(kMirBytes, 3) + titanzfs::VDEV_PHYS_OFFSET + 96, 0xC3);

        // 2. Corrupt active Uberblock across BOTH legs simultaneously (including BOTH L0 active uberblocks!)
        //    Surviving good copies: disk0 L2, disk1 L1/L3
        corruptRegion(disk0, titanzfs::VdevLabelOffset(kMirBytes, 0) + titanzfs::VDEV_UBERBLOCK_OFFSET + activeSlot * titanzfs::UBERBLOCK_SIZE + 16, 0x77);
        corruptRegion(disk0, titanzfs::VdevLabelOffset(kMirBytes, 1) + titanzfs::VDEV_UBERBLOCK_OFFSET + activeSlot * titanzfs::UBERBLOCK_SIZE + 24, 0x88);
        corruptRegion(disk0, titanzfs::VdevLabelOffset(kMirBytes, 3) + titanzfs::VDEV_UBERBLOCK_OFFSET + activeSlot * titanzfs::UBERBLOCK_SIZE + 32, 0x99);
        corruptRegion(disk1, titanzfs::VdevLabelOffset(kMirBytes, 0) + titanzfs::VDEV_UBERBLOCK_OFFSET + activeSlot * titanzfs::UBERBLOCK_SIZE + 16, 0x66);
        corruptRegion(disk1, titanzfs::VdevLabelOffset(kMirBytes, 2) + titanzfs::VDEV_UBERBLOCK_OFFSET + activeSlot * titanzfs::UBERBLOCK_SIZE + 48, 0x55);

        // 3. Corrupt historical Uberblock slot & inject bit-rot into an unused Uberblock slot
        corruptRegion(disk0, titanzfs::VdevLabelOffset(kMirBytes, 1) + titanzfs::VDEV_UBERBLOCK_OFFSET + prevSlot * titanzfs::UBERBLOCK_SIZE + 20, 0xAA);
        corruptRegion(disk1, titanzfs::VdevLabelOffset(kMirBytes, 3) + titanzfs::VDEV_UBERBLOCK_OFFSET + prevSlot * titanzfs::UBERBLOCK_SIZE + 20, 0xBB);
        corruptRegion(disk0, titanzfs::VdevLabelOffset(kMirBytes, 2) + titanzfs::VDEV_UBERBLOCK_OFFSET + unusedSlot * titanzfs::UBERBLOCK_SIZE + 10, 0x42);

        // 4. Simultaneously corrupt disjoint L0, L1, and L2 data/indirect blocks across Disk 0 and Disk 1
        //    (Fletcher-4 AND SHA-256!)
        corruptRegion(disk0, f4L0Bps[0].dva[0].offset + 17, 0xFE);
        corruptRegion(disk1, f4L0Bps[5].dva[0].offset + 250, 0xED);
        corruptRegion(disk0, f4IndBps[0].dva[0].offset + 64, 0xDC);

        corruptRegion(disk0, shaL0Bps[0].dva[0].offset + 33, 0xCB);
        corruptRegion(disk1, shaL0Bps[40].dva[0].offset + 512, 0xBA);
        corruptRegion(disk0, shaL0Bps[99].dva[0].offset + 1024, 0xA9);
        corruptRegion(disk1, shaIndBps[0].dva[0].offset + 16, 0x98); // L2 double-indirect block on disk1!
        corruptRegion(disk0, shaIndBps[2].dva[0].offset + 48, 0x87); // L1 indirect block on disk0!

        // Cold import from raw devices despite L0 destroyed on BOTH disks!
        {
            titanzfs::Status impSt = titanzfs::Status::DeviceError;
            auto coldPool = titanzfs::ZfsPool::importPoolFromDevices({ disk0, disk1 }, &impSt);
            TEST_CHECK(impSt == titanzfs::Status::Success && coldPool != nullptr);
            TEST_CHECK(coldPool->getCurrentTxg() == latestTxg);

            auto dsF4 = coldPool->getDataset("w10mir/f4");
            auto dsSha = coldPool->getDataset("w10mir/sha");
            TEST_CHECK(dsF4 != nullptr && dsSha != nullptr);
            TEST_CHECK(dsSha->getChecksumType() == titanzfs::BP_CKSUM_SHA256);

            // Transparent mirror failover reads must return 100% bit-exact data for BOTH algorithms
            std::vector<uint8_t> gotF4, gotSha, gotSnap;
            TEST_CHECK(dsF4->readFile("f4_l1.bin", gotF4) == titanzfs::Status::Success && gotF4 == f4Payload);
            TEST_CHECK(dsSha->readFile("sha_l2.bin", gotSha) == titanzfs::Status::Success && gotSha == shaPayload);
            TEST_CHECK(dsSha->readSnapshotFile("snap_base", "sha_l2.bin", gotSnap) == titanzfs::Status::Success && gotSnap == shaPayload);

            // Inject fresh post-read bit-rot on BOTH legs so scrubPool MUST repair Fletcher-4 & SHA-256 blocks
            corruptRegion(disk0, f4L0Bps[2].dva[0].offset + 99, 0x11);
            corruptRegion(disk1, f4L0Bps[9].dva[0].offset + 77, 0x22);
            corruptRegion(disk0, shaL0Bps[12].dva[0].offset + 55, 0x33);
            corruptRegion(disk1, shaL0Bps[75].dva[0].offset + 88, 0x44);
            corruptRegion(disk1, shaIndBps[1].dva[0].offset + 32, 0x55);

            // First scrub repairs EVERY corrupted label, uberblock ring slot, indirect block & data block
            uint64_t scrubbed1 = 0, repaired1 = 0, detected1 = 0;
            TEST_CHECK(coldPool->scrubPool(scrubbed1, repaired1, detected1) == titanzfs::Status::Success);
            TEST_CHECK(detected1 == 0);
            TEST_CHECK(repaired1 >= 18); // 5 vdev_phys + 5 active UBs + 2 hist UBs + 1 unused UB + >=5 data/ind blocks!

            // Verify raw byte-for-byte equality across ALL 4 Vdev Labels (vdev_phys + full 128-slot UB ring)
            for (uint32_t lbl = 0; lbl < titanzfs::VDEV_LABEL_COUNT; ++lbl) {
                const uint64_t lblOff = titanzfs::VdevLabelOffset(kMirBytes, lbl);
                std::vector<uint8_t> p0(static_cast<size_t>(titanzfs::VDEV_PHYS_SIZE));
                std::vector<uint8_t> p1(static_cast<size_t>(titanzfs::VDEV_PHYS_SIZE));
                TEST_CHECK(disk0->readRawBytes(lblOff + titanzfs::VDEV_PHYS_OFFSET, p0));
                TEST_CHECK(disk1->readRawBytes(lblOff + titanzfs::VDEV_PHYS_OFFSET, p1));
                TEST_CHECK(p0 == p1);

                std::vector<uint8_t> r0(static_cast<size_t>(titanzfs::VDEV_UBERBLOCK_RING_BYTES));
                std::vector<uint8_t> r1(static_cast<size_t>(titanzfs::VDEV_UBERBLOCK_RING_BYTES));
                TEST_CHECK(disk0->readRawBytes(lblOff + titanzfs::VDEV_UBERBLOCK_OFFSET, r0));
                TEST_CHECK(disk1->readRawBytes(lblOff + titanzfs::VDEV_UBERBLOCK_OFFSET, r1));
                TEST_CHECK(r0 == r1);
            }

            // Verify raw byte-for-byte equality at all corrupted data & indirect blocks
            auto verifyEqualBlock = [&](uint64_t off) {
                std::vector<uint8_t> b0(4096), b1(4096);
                TEST_CHECK(disk0->readRawBytes(off, b0));
                TEST_CHECK(disk1->readRawBytes(off, b1));
                TEST_CHECK(b0 == b1);
            };
            verifyEqualBlock(f4L0Bps[0].dva[0].offset);
            verifyEqualBlock(f4L0Bps[2].dva[0].offset);
            verifyEqualBlock(f4L0Bps[5].dva[0].offset);
            verifyEqualBlock(f4L0Bps[9].dva[0].offset);
            verifyEqualBlock(f4IndBps[0].dva[0].offset);
            verifyEqualBlock(shaL0Bps[0].dva[0].offset);
            verifyEqualBlock(shaL0Bps[12].dva[0].offset);
            verifyEqualBlock(shaL0Bps[40].dva[0].offset);
            verifyEqualBlock(shaL0Bps[75].dva[0].offset);
            verifyEqualBlock(shaL0Bps[99].dva[0].offset);
            verifyEqualBlock(shaIndBps[0].dva[0].offset);
            verifyEqualBlock(shaIndBps[1].dva[0].offset);
            verifyEqualBlock(shaIndBps[2].dva[0].offset);

            // Second scrub must report 0 errors detected and 0 repairs needed
            uint64_t scrubbed2 = 0, repaired2 = 0, detected2 = 0;
            TEST_CHECK(coldPool->scrubPool(scrubbed2, repaired2, detected2) == titanzfs::Status::Success);
            TEST_CHECK(scrubbed2 == scrubbed1 && repaired2 == 0 && detected2 == 0);
        }

        // Cold-import BOTH healed disks independently solo (no mirror partner!)
        for (int leg = 0; leg < 2; ++leg) {
            auto soloVdev = std::make_shared<titanzfs::DiskVdev>(0x2550 + leg, leg == 0 ? "solo0" : "solo1",
                                                                 leg == 0 ? disk0 : disk1);
            titanzfs::Status soloSt = titanzfs::Status::DeviceError;
            auto soloPool = titanzfs::ZfsPool::importPool(soloVdev, &soloSt);
            TEST_CHECK(soloSt == titanzfs::Status::Success && soloPool != nullptr);
            TEST_CHECK(soloPool->getCurrentTxg() == latestTxg);

            std::vector<uint8_t> gotF4, gotSha;
            TEST_CHECK(soloPool->getDataset("w10mir/f4")->readFile("f4_l1.bin", gotF4) == titanzfs::Status::Success);
            TEST_CHECK(gotF4 == f4Payload);
            TEST_CHECK(soloPool->getDataset("w10mir/sha")->readFile("sha_l2.bin", gotSha) == titanzfs::Status::Success);
            TEST_CHECK(gotSha == shaPayload);

            uint64_t s = 0, r = 0, d = 0;
            TEST_CHECK(soloPool->scrubPool(s, r, d) == titanzfs::Status::Success);
            TEST_CHECK(r == 0 && d == 0);
        }

        // ---- Part B: Malformed ZfsSendStream & Binary NvList Deterministic PRNG Fuzzing (260+ cases) ----
        uint64_t rng = 0x544954414E5A4653ULL; // "TITANZFS"

        // 1. Targeted NvList OOB-underflow & DoS regression vectors
        {
            // Exact regression for pairEnd - cursor underflow when encodedSize == 20 and NV_TYPE_STRING
            std::vector<uint8_t> underflowNvl = {
                0x01, 0x01, 0x00, 0x00, // encoding=XDR, endian=LE
                0x00, 0x00, 0x00, 0x00, // version=0
                0x00, 0x00, 0x00, 0x01, // flags=UNIQUE_NAME
                0x00, 0x00, 0x00, 0x14, // encodedSize = 20 (ends right after elemCount!)
                0x00, 0x00, 0x00, 0x14, // decodedSize = 20
                0x00, 0x00, 0x00, 0x00, // nameLen = 0 (padded 0)
                0x00, 0x00, 0x00, 0x09, // type = NV_TYPE_STRING
                0x00, 0x00, 0x00, 0x01, // elemCount = 1  <-- pairEnd is HERE!
                0x00, 0x00, 0x00, 0xFF, // trailing bytes past pairEnd (would previously be read as strLen!)
                0x41, 0x42, 0x43, 0x44
            };
            titanzfs::NvList out;
            TEST_CHECK(!titanzfs::NvList::decode(underflowNvl, out));

            // Huge NV_TYPE_NVLIST_ARRAY elemCount bomb
            std::vector<uint8_t> arrayBomb = {
                0x01, 0x01, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x01,
                0x00, 0x00, 0x00, 0x18, // encodedSize = 24
                0x00, 0x00, 0x00, 0x18,
                0x00, 0x00, 0x00, 0x01, // nameLen = 1
                0x61, 0x00, 0x00, 0x00, // "a" + pad
                0x00, 0x00, 0x00, 0x14, // NV_TYPE_NVLIST_ARRAY
                0xFF, 0xFF, 0xFF, 0xFF  // 4 billion elements
            };
            TEST_CHECK(!titanzfs::NvList::decode(arrayBomb, out));
        }

        // 2. 130 deterministic PRNG fuzz cases against binary NvList::decode
        for (int iter = 0; iter < 130; ++iter) {
            std::vector<uint8_t> buf;
            if (iter < 75 && !validNvListBytes.empty()) {
                // Mutate real encoded pool config NVList (bit flips, truncations, size-field corruptions)
                buf = validNvListBytes;
                const uint64_t mode = xorshift64(rng) % 4;
                if (mode == 0 && buf.size() > 8) {
                    buf.resize(static_cast<size_t>(xorshift64(rng) % buf.size()));
                } else if (mode == 1) {
                    const size_t flips = 1 + static_cast<size_t>(xorshift64(rng) % 12);
                    for (size_t f = 0; f < flips; ++f) {
                        buf[static_cast<size_t>(xorshift64(rng) % buf.size())] ^=
                            static_cast<uint8_t>(1u << (xorshift64(rng) % 8));
                    }
                } else if (mode == 2 && buf.size() >= 20) {
                    // Overwrite a 4-byte BE integer at a 4-byte boundary with an adversarial length/type
                    const size_t pos = static_cast<size_t>((xorshift64(rng) % (buf.size() / 4)) * 4);
                    const uint32_t evilVals[] = { 0u, 1u, 16u, 20u, 0x7FFFFFFFu, 0xFFFFFFFFu };
                    const uint32_t v = evilVals[xorshift64(rng) % 6];
                    buf[pos + 0] = static_cast<uint8_t>((v >> 24) & 0xFF);
                    buf[pos + 1] = static_cast<uint8_t>((v >> 16) & 0xFF);
                    buf[pos + 2] = static_cast<uint8_t>((v >> 8) & 0xFF);
                    buf[pos + 3] = static_cast<uint8_t>(v & 0xFF);
                } else {
                    const size_t extra = static_cast<size_t>(xorshift64(rng) % 128);
                    for (size_t e = 0; e < extra; ++e) buf.push_back(static_cast<uint8_t>(xorshift64(rng) & 0xFF));
                }
            } else {
                // Pure random fuzz buffer (0..1024 bytes)
                const size_t len = static_cast<size_t>(xorshift64(rng) % 1025);
                buf.resize(len);
                for (size_t i = 0; i < len; ++i) buf[i] = static_cast<uint8_t>(xorshift64(rng) & 0xFF);
            }
            titanzfs::NvList parsed;
            (void)titanzfs::NvList::decode(buf, parsed);
        }

        // 3. Targeted malformed ZfsSendStream cases (valid Fletcher-4 header checksum, bad semantic payload!)
        auto stampStream = [](std::vector<uint8_t>& buf) {
            if (buf.size() < sizeof(titanzfs::ZfsStreamHeader)) return;
            titanzfs::ZfsStreamHeader hdr{};
            std::memcpy(&hdr, buf.data(), sizeof(hdr));
            hdr.streamChecksum = titanzfs::Fletcher4::Compute(
                std::span<const uint8_t>(buf.data() + sizeof(hdr), buf.size() - sizeof(hdr)));
            std::memcpy(buf.data(), &hdr, sizeof(hdr));
        };

        {
            titanzfs::ZfsDataset sink("fuzz/sink");
            // Case 1: pathLength == 0
            {
                std::vector<uint8_t> s(sizeof(titanzfs::ZfsStreamHeader) + sizeof(titanzfs::ZfsStreamFileRecord), 0);
                titanzfs::ZfsStreamHeader h{}; h.magic = 0x5A46535354524D31ULL; h.fileCount = 1; h.streamBirthTxg = 2;
                titanzfs::ZfsStreamFileRecord r{}; r.pathLength = 0; r.isDirectory = 0;
                std::memcpy(s.data(), &h, sizeof(h));
                std::memcpy(s.data() + sizeof(h), &r, sizeof(r));
                stampStream(s);
                TEST_CHECK(sink.receiveStream(s) != titanzfs::Status::Success);
            }
            // Case 2: directory with non-zero payloadSize
            {
                std::vector<uint8_t> s(sizeof(titanzfs::ZfsStreamHeader) + sizeof(titanzfs::ZfsStreamFileRecord) + 4, 0);
                titanzfs::ZfsStreamHeader h{}; h.magic = 0x5A46535354524D31ULL; h.fileCount = 1; h.streamBirthTxg = 2;
                titanzfs::ZfsStreamFileRecord r{}; r.pathLength = 3; r.isDirectory = 1; r.payloadSize = 1; r.uncompressedSize = 1;
                std::memcpy(s.data(), &h, sizeof(h));
                std::memcpy(s.data() + sizeof(h), &r, sizeof(r));
                s[sizeof(h) + sizeof(r) + 0] = 'd';
                s[sizeof(h) + sizeof(r) + 1] = 'i';
                s[sizeof(h) + sizeof(r) + 2] = 'r';
                stampStream(s);
                TEST_CHECK(sink.receiveStream(s) != titanzfs::Status::Success);
            }
            // Case 3: payloadSize > 0 with uncompressedSize == 0
            {
                std::vector<uint8_t> s(sizeof(titanzfs::ZfsStreamHeader) + sizeof(titanzfs::ZfsStreamFileRecord) + 5, 0);
                titanzfs::ZfsStreamHeader h{}; h.magic = 0x5A46535354524D31ULL; h.fileCount = 1; h.streamBirthTxg = 2;
                titanzfs::ZfsStreamFileRecord r{}; r.pathLength = 1; r.payloadSize = 4; r.uncompressedSize = 0; r.compType = titanzfs::BP_COMP_LZ4;
                r.payloadChecksum = titanzfs::Fletcher4::Compute(std::span<const uint8_t>(s.data() + sizeof(h) + sizeof(r) + 1, 4));
                std::memcpy(s.data(), &h, sizeof(h));
                std::memcpy(s.data() + sizeof(h), &r, sizeof(r));
                s[sizeof(h) + sizeof(r)] = 'x';
                stampStream(s);
                TEST_CHECK(sink.receiveStream(s) != titanzfs::Status::Success);
            }
            // Case 4: malformed RLE payload with valid payloadChecksum & streamChecksum
            {
                std::vector<uint8_t> badRle = { 0x00, 0x41 }; // run == 0 must be rejected!
                std::vector<uint8_t> s(sizeof(titanzfs::ZfsStreamHeader) + sizeof(titanzfs::ZfsStreamFileRecord) + 1 + badRle.size(), 0);
                titanzfs::ZfsStreamHeader h{}; h.magic = 0x5A46535354524D31ULL; h.fileCount = 1; h.streamBirthTxg = 2;
                titanzfs::ZfsStreamFileRecord r{}; r.pathLength = 1; r.payloadSize = badRle.size(); r.uncompressedSize = 16;
                r.compType = titanzfs::BP_COMP_RLE;
                r.payloadChecksum = titanzfs::Fletcher4::Compute(badRle);
                std::memcpy(s.data(), &h, sizeof(h));
                std::memcpy(s.data() + sizeof(h), &r, sizeof(r));
                s[sizeof(h) + sizeof(r)] = 'r';
                std::memcpy(s.data() + sizeof(h) + sizeof(r) + 1, badRle.data(), badRle.size());
                stampStream(s);
                TEST_CHECK(sink.receiveStream(s) != titanzfs::Status::Success);
            }
        }

        // 4. 130 deterministic PRNG fuzz cases against ZfsDataset::receiveStream (raw + checksum-stamped)
        for (int iter = 0; iter < 130; ++iter) {
            std::vector<uint8_t> stream;
            if (iter < 80 && !validSendStream.empty()) {
                stream = validSendStream;
                const uint64_t mode = xorshift64(rng) % 4;
                if (mode == 0 && stream.size() > 16) {
                    stream.resize(static_cast<size_t>(xorshift64(rng) % stream.size()));
                } else if (mode == 1) {
                    const size_t flips = 1 + static_cast<size_t>(xorshift64(rng) % 16);
                    for (size_t f = 0; f < flips; ++f) {
                        stream[static_cast<size_t>(xorshift64(rng) % stream.size())] ^=
                            static_cast<uint8_t>(1u << (xorshift64(rng) % 8));
                    }
                    // Half the time re-stamp valid Fletcher-4 streamChecksum to penetrate deep into record/decompressor parsing!
                    if (iter % 2 == 0) stampStream(stream);
                } else if (mode == 2 && stream.size() >= sizeof(titanzfs::ZfsStreamHeader) + sizeof(titanzfs::ZfsStreamFileRecord)) {
                    // Mutate record fields directly and re-stamp header checksum
                    titanzfs::ZfsStreamFileRecord r{};
                    std::memcpy(&r, stream.data() + sizeof(titanzfs::ZfsStreamHeader), sizeof(r));
                    switch (xorshift64(rng) % 5) {
                        case 0: r.pathLength = static_cast<uint32_t>(xorshift64(rng)); break;
                        case 1: r.uncompressedSize = xorshift64(rng); break;
                        case 2: r.payloadSize = xorshift64(rng); break;
                        case 3: r.compType = xorshift64(rng) % 8; break;
                        default: r.isDirectory = static_cast<uint32_t>(xorshift64(rng)); break;
                    }
                    std::memcpy(stream.data() + sizeof(titanzfs::ZfsStreamHeader), &r, sizeof(r));
                    stampStream(stream);
                } else {
                    const size_t cut = sizeof(titanzfs::ZfsStreamHeader) +
                                       static_cast<size_t>(xorshift64(rng) % (stream.size() - sizeof(titanzfs::ZfsStreamHeader) + 1));
                    stream.resize(cut);
                    stampStream(stream);
                }
            } else {
                const size_t len = static_cast<size_t>(xorshift64(rng) % 2048);
                stream.resize(len);
                for (size_t i = 0; i < len; ++i) stream[i] = static_cast<uint8_t>(xorshift64(rng) & 0xFF);
                if (iter % 3 == 0 && len >= sizeof(titanzfs::ZfsStreamHeader)) {
                    titanzfs::ZfsStreamHeader h{};
                    h.magic = 0x5A46535354524D31ULL;
                    h.fileCount = 1 + (xorshift64(rng) % 5);
                    h.streamBirthTxg = 2;
                    std::memcpy(stream.data(), &h, sizeof(h));
                    stampStream(stream);
                }
            }
            titanzfs::ZfsDataset fuzzDs("fuzz/stream");
            (void)fuzzDs.receiveStream(stream);
        }
    }
    std::cout << "PASSED\n";

    std::cout << "\n------------------------------------------------------------------------\n";
    std::cout << "All TitanZFS standalone production unit tests passed successfully!\n";
    std::cout << "------------------------------------------------------------------------\n";
    return 0;
}
