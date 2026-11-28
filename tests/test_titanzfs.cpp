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
            std::vector<uint8_t> raw(sz);
            for (size_t i = 0; i < sz; ++i) raw[i] = static_cast<uint8_t>(0x30 + i);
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

    std::cout << "\n------------------------------------------------------------------------\n";
    std::cout << "All TitanZFS standalone production unit tests passed successfully!\n";
    std::cout << "------------------------------------------------------------------------\n";
    return 0;
}
