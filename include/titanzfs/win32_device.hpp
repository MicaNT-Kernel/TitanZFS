#pragma once

#include "titanzfs/types.hpp"
#include <string>
#include <vector>
#include <memory>
#include <cstring>
#include <iostream>
#include <mutex>
#include <limits>
#include <cstdlib>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#include <malloc.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <cerrno>
#endif

namespace titanzfs {

// ============================================================================
// Production In-Memory Block Device (Thread-Safe, Raw Byte Access for Testing)
// ============================================================================

class MemoryBlockDevice : public IBlockDevice {
public:
    MemoryBlockDevice(std::string name, uint64_t totalBlocks, uint64_t blockSize = ZFS_BLOCK_SIZE)
        : name_(std::move(name)),
          totalBlocks_(totalBlocks),
          blockSize_(blockSize),
          storage_(static_cast<size_t>(totalBlocks * blockSize), 0) {}

    [[nodiscard]] uint64_t getBlockSize() const noexcept override { return blockSize_; }
    [[nodiscard]] uint64_t getTotalBlocks() const noexcept override { return totalBlocks_; }

    Status readBlocks(uint64_t lba, uint64_t count, void* buffer) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!online_) return Status::NoSuchDevice;
        if (blockSize_ == 0) return Status::DeviceError;
        if (count == 0) return Status::Success;
        if (!buffer) return Status::InvalidParameter;
        if (lba > totalBlocks_ || count > totalBlocks_ - lba) return Status::InvalidParameter;
        if (lba > UINT64_MAX / blockSize_ || count > UINT64_MAX / blockSize_) return Status::InvalidParameter;

        const uint64_t offset = lba * blockSize_;
        const uint64_t bytes = count * blockSize_;
        if (offset > storage_.size() || bytes > storage_.size() - offset) {
            return Status::InvalidParameter;
        }
        std::memcpy(buffer, storage_.data() + offset, static_cast<size_t>(bytes));
        return Status::Success;
    }

    Status writeBlocks(uint64_t lba, uint64_t count, const void* buffer) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!online_) return Status::NoSuchDevice;
        if (blockSize_ == 0) return Status::DeviceError;
        if (count == 0) return Status::Success;
        if (!buffer) return Status::InvalidParameter;
        if (lba > totalBlocks_ || count > totalBlocks_ - lba) return Status::InvalidParameter;
        if (lba > UINT64_MAX / blockSize_ || count > UINT64_MAX / blockSize_) return Status::InvalidParameter;

        const uint64_t offset = lba * blockSize_;
        const uint64_t bytes = count * blockSize_;
        if (offset > storage_.size() || bytes > storage_.size() - offset) {
            return Status::InvalidParameter;
        }
        std::memcpy(storage_.data() + offset, buffer, static_cast<size_t>(bytes));
        return Status::Success;
    }

    Status flush() override {
        return online_ ? Status::Success : Status::NoSuchDevice;
    }

    [[nodiscard]] bool isOnline() const noexcept override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return online_;
    }

    void setOnline(bool online) noexcept override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        online_ = online;
    }

    [[nodiscard]] const std::string& getDeviceName() const noexcept override { return name_; }

    // Direct raw-media corruption/inspection helpers for scrub & self-healing verification
    void corruptByte(uint64_t byteOffset, uint8_t xorMask = 0xFF) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (byteOffset < storage_.size()) {
            storage_[static_cast<size_t>(byteOffset)] ^= xorMask;
        }
    }

    void writeRawBytes(uint64_t byteOffset, std::span<const uint8_t> bytes) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (byteOffset <= storage_.size() && bytes.size() <= storage_.size() - byteOffset) {
            std::memcpy(storage_.data() + byteOffset, bytes.data(), bytes.size());
        }
    }

    bool readRawBytes(uint64_t byteOffset, std::span<uint8_t> out) const {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (byteOffset > storage_.size() || out.size() > storage_.size() - byteOffset) {
            return false;
        }
        std::memcpy(out.data(), storage_.data() + byteOffset, out.size());
        return true;
    }

    [[nodiscard]] size_t rawSize() const noexcept { return storage_.size(); }

private:
    mutable std::mutex ioMutex_;
    std::string name_;
    uint64_t totalBlocks_{0};
    uint64_t blockSize_{ZFS_BLOCK_SIZE};
    bool online_{true};
    std::vector<uint8_t> storage_;
};

// ============================================================================
// Production Win32/POSIX Raw Physical Drive & File-Backed Block Device
// ============================================================================

class Win32BlockDevice : public IBlockDevice {
public:
    Win32BlockDevice(std::string name, std::string targetPath, uint64_t blockSize = 4096, uint64_t fallbackSize = 64 * 1024 * 1024)
        : name_(std::move(name)), targetPath_(std::move(targetPath)), blockSize_(blockSize ? blockSize : 4096) {
        openDevice(fallbackSize);
    }

    ~Win32BlockDevice() override {
        closeDevice();
    }

    // Non-copyable handle ownership
    Win32BlockDevice(const Win32BlockDevice&) = delete;
    Win32BlockDevice& operator=(const Win32BlockDevice&) = delete;

    [[nodiscard]] uint64_t getBlockSize() const noexcept override {
        return blockSize_;
    }

    [[nodiscard]] uint64_t getTotalBlocks() const noexcept override {
        return totalBlocks_;
    }

    [[nodiscard]] bool isOnline() const noexcept override {
        return isOnline_;
    }

    void setOnline(bool online) noexcept override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        isOnline_ = online;
    }

    [[nodiscard]] const std::string& getDeviceName() const noexcept override {
        return name_;
    }

    [[nodiscard]] const std::string& getTargetPath() const noexcept {
        return targetPath_;
    }

    [[nodiscard]] bool isPhysicalDrive() const noexcept {
        return isPhysicalDrive_;
    }

    // ------------------------------------------------------------------------
    // Read Blocks (thread-safe synchronous I/O with alignment bounce buffer)
    // ------------------------------------------------------------------------
    Status readBlocks(uint64_t lba, uint64_t count, void* buffer) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_) return Status::NoSuchDevice;
        if (blockSize_ == 0) return Status::DeviceError;
        if (count == 0) return Status::Success;
        if (!buffer) return Status::InvalidParameter;
        if (lba > totalBlocks_ || count > totalBlocks_ - lba) return Status::InvalidParameter;
        if (lba > UINT64_MAX / blockSize_ || count > UINT64_MAX / blockSize_) return Status::InvalidParameter;

        const uint64_t offset = lba * blockSize_;
        const uint64_t bytesToRead = count * blockSize_;
        if (offset > static_cast<uint64_t>(INT64_MAX) ||
            bytesToRead > static_cast<uint64_t>(INT64_MAX) - offset) {
            return Status::InvalidParameter;
        }

#ifdef _WIN32
        if (handle_ == INVALID_HANDLE_VALUE) return Status::NoSuchDevice;
        if (bytesToRead > static_cast<uint64_t>(MAXDWORD)) return Status::InvalidParameter;

        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(handle_, li, nullptr, FILE_BEGIN)) {
            return Status::DeviceError;
        }

        const bool isAligned = (reinterpret_cast<uintptr_t>(buffer) % blockSize_ == 0);
        if (isAligned || useBufferedFallback_) {
            DWORD bytesRead = 0;
            if (!ReadFile(handle_, buffer, static_cast<DWORD>(bytesToRead), &bytesRead, nullptr) ||
                bytesRead != static_cast<DWORD>(bytesToRead)) {
                return Status::DeviceError;
            }
        } else {
            void* bounce = _aligned_malloc(static_cast<size_t>(bytesToRead), static_cast<size_t>(blockSize_));
            if (!bounce) return Status::DiskFull;

            DWORD bytesRead = 0;
            BOOL ok = ReadFile(handle_, bounce, static_cast<DWORD>(bytesToRead), &bytesRead, nullptr);
            if (ok && bytesRead == static_cast<DWORD>(bytesToRead)) {
                std::memcpy(buffer, bounce, static_cast<size_t>(bytesToRead));
                _aligned_free(bounce);
            } else {
                _aligned_free(bounce);
                return Status::DeviceError;
            }
        }
        return Status::Success;
#else
        if (fd_ < 0) return Status::NoSuchDevice;
        if (bytesToRead > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) return Status::InvalidParameter;
        auto* dst = static_cast<uint8_t*>(buffer);
        size_t done = 0;
        const size_t total = static_cast<size_t>(bytesToRead);
        while (done < total) {
            ssize_t res = pread(fd_, dst + done, total - done, static_cast<off_t>(offset + done));
            if (res < 0) {
                if (errno == EINTR) continue;
                return Status::DeviceError;
            }
            if (res == 0) return Status::DeviceError;
            done += static_cast<size_t>(res);
        }
        return Status::Success;
#endif
    }

    // ------------------------------------------------------------------------
    // Write Blocks (thread-safe synchronous I/O with alignment bounce buffer)
    // ------------------------------------------------------------------------
    Status writeBlocks(uint64_t lba, uint64_t count, const void* buffer) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_) return Status::NoSuchDevice;
        if (blockSize_ == 0) return Status::DeviceError;
        if (count == 0) return Status::Success;
        if (!buffer) return Status::InvalidParameter;
        if (lba > totalBlocks_ || count > totalBlocks_ - lba) return Status::InvalidParameter;
        if (lba > UINT64_MAX / blockSize_ || count > UINT64_MAX / blockSize_) return Status::InvalidParameter;

        const uint64_t offset = lba * blockSize_;
        const uint64_t bytesToWrite = count * blockSize_;
        if (offset > static_cast<uint64_t>(INT64_MAX) ||
            bytesToWrite > static_cast<uint64_t>(INT64_MAX) - offset) {
            return Status::InvalidParameter;
        }

#ifdef _WIN32
        if (handle_ == INVALID_HANDLE_VALUE) return Status::NoSuchDevice;
        if (bytesToWrite > static_cast<uint64_t>(MAXDWORD)) return Status::InvalidParameter;

        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(handle_, li, nullptr, FILE_BEGIN)) {
            return Status::DeviceError;
        }

        const bool isAligned = (reinterpret_cast<uintptr_t>(buffer) % blockSize_ == 0);
        if (isAligned || useBufferedFallback_) {
            DWORD bytesWritten = 0;
            if (!WriteFile(handle_, buffer, static_cast<DWORD>(bytesToWrite), &bytesWritten, nullptr) ||
                bytesWritten != static_cast<DWORD>(bytesToWrite)) {
                return Status::DeviceError;
            }
        } else {
            void* bounce = _aligned_malloc(static_cast<size_t>(bytesToWrite), static_cast<size_t>(blockSize_));
            if (!bounce) return Status::DiskFull;

            std::memcpy(bounce, buffer, static_cast<size_t>(bytesToWrite));
            DWORD bytesWritten = 0;
            BOOL ok = WriteFile(handle_, bounce, static_cast<DWORD>(bytesToWrite), &bytesWritten, nullptr);
            _aligned_free(bounce);
            if (!ok || bytesWritten != static_cast<DWORD>(bytesToWrite)) {
                return Status::DeviceError;
            }
        }
        return Status::Success;
#else
        if (fd_ < 0) return Status::NoSuchDevice;
        if (bytesToWrite > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) return Status::InvalidParameter;
        const auto* src = static_cast<const uint8_t*>(buffer);
        size_t done = 0;
        const size_t total = static_cast<size_t>(bytesToWrite);
        while (done < total) {
            ssize_t res = pwrite(fd_, src + done, total - done, static_cast<off_t>(offset + done));
            if (res < 0) {
                if (errno == EINTR) continue;
                return Status::DeviceError;
            }
            if (res == 0) return Status::DeviceError;
            done += static_cast<size_t>(res);
        }
        return Status::Success;
#endif
    }

    Status flush() override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_) return Status::NoSuchDevice;
#ifdef _WIN32
        if (handle_ == INVALID_HANDLE_VALUE) return Status::NoSuchDevice;
        return FlushFileBuffers(handle_) ? Status::Success : Status::DeviceError;
#else
        if (fd_ < 0) return Status::NoSuchDevice;
        return (fsync(fd_) == 0) ? Status::Success : Status::DeviceError;
#endif
    }

    // Corrupt a single raw byte on the backing file (for real bit-rot verification tests)
    Status corruptByte(uint64_t byteOffset, uint8_t xorMask = 0xFF) {
        if (blockSize_ == 0) return Status::DeviceError;
        const uint64_t lba = byteOffset / blockSize_;
        const uint64_t inBlock = byteOffset % blockSize_;
        std::vector<uint8_t> sec(static_cast<size_t>(blockSize_), 0);
        Status st = readBlocks(lba, 1, sec.data());
        if (st != Status::Success) return st;
        sec[static_cast<size_t>(inBlock)] ^= xorMask;
        st = writeBlocks(lba, 1, sec.data());
        if (st == Status::Success) flush();
        return st;
    }

private:
    void openDevice(uint64_t fallbackSize) {
        std::lock_guard<std::mutex> lock(ioMutex_);
#ifdef _WIN32
        std::wstring wpath;
        if (targetPath_.find(R"(\\.\)") == 0 || targetPath_.find(R"(\??\)") == 0) {
            wpath = std::wstring(targetPath_.begin(), targetPath_.end());
            isPhysicalDrive_ = true;
        } else if (targetPath_.find("PhysicalDrive") == 0) {
            std::string full = R"(\\.\)" + targetPath_;
            wpath = std::wstring(full.begin(), full.end());
            isPhysicalDrive_ = true;
        } else {
            wpath = std::wstring(targetPath_.begin(), targetPath_.end());
            isPhysicalDrive_ = false;
        }

        DWORD flags = FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH;
        DWORD creation = isPhysicalDrive_ ? OPEN_EXISTING : OPEN_ALWAYS;

        handle_ = CreateFileW(
            wpath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            creation,
            flags,
            nullptr
        );

        if (handle_ == INVALID_HANDLE_VALUE) {
            // Fall back without FILE_FLAG_NO_BUFFERING if requested by file system or permissions
            flags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH;
            handle_ = CreateFileW(
                wpath.c_str(),
                GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                creation,
                flags,
                nullptr
            );
            useBufferedFallback_ = true;
        }

        if (handle_ != INVALID_HANDLE_VALUE) {
            isOnline_ = true;
            uint64_t totalBytes = 0;

            if (isPhysicalDrive_) {
                DISK_GEOMETRY_EX geo{};
                DWORD bytesReturned = 0;
                if (DeviceIoControl(handle_, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0, &geo, sizeof(geo), &bytesReturned, nullptr)) {
                    totalBytes = static_cast<uint64_t>(geo.DiskSize.QuadPart);
                    if (geo.Geometry.BytesPerSector > 0) {
                        blockSize_ = geo.Geometry.BytesPerSector;
                    }
                }
                if (totalBytes == 0) {
                    GET_LENGTH_INFORMATION lengthInfo{};
                    if (DeviceIoControl(handle_, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0, &lengthInfo, sizeof(lengthInfo), &bytesReturned, nullptr) &&
                        lengthInfo.Length.QuadPart > 0) {
                        totalBytes = static_cast<uint64_t>(lengthInfo.Length.QuadPart);
                    }
                }
            } else {
                LARGE_INTEGER fileSize{};
                if (GetFileSizeEx(handle_, &fileSize) && fileSize.QuadPart > 0) {
                    totalBytes = static_cast<uint64_t>(fileSize.QuadPart);
                } else {
                    GET_LENGTH_INFORMATION lengthInfo{};
                    DWORD bytesReturned = 0;
                    if (DeviceIoControl(handle_, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0, &lengthInfo, sizeof(lengthInfo), &bytesReturned, nullptr) &&
                        lengthInfo.Length.QuadPart > 0) {
                        totalBytes = static_cast<uint64_t>(lengthInfo.Length.QuadPart);
                    } else if (fallbackSize > 0) {
                        LARGE_INTEGER newSize{};
                        newSize.QuadPart = static_cast<LONGLONG>(fallbackSize);
                        if (SetFilePointerEx(handle_, newSize, nullptr, FILE_BEGIN) && SetEndOfFile(handle_)) {
                            totalBytes = fallbackSize;
                        }
                    }
                }
            }

            if (totalBytes == 0 && !isPhysicalDrive_) totalBytes = fallbackSize;
            totalBlocks_ = (blockSize_ > 0) ? (totalBytes / blockSize_) : 0;
        } else {
            isOnline_ = false;
            totalBlocks_ = 0;
        }
#else
        fd_ = open(targetPath_.c_str(), O_RDWR | O_CREAT, 0644);
        if (fd_ >= 0) {
            isOnline_ = true;
            struct stat st{};
            if (fstat(fd_, &st) == 0 && st.st_size > 0) {
                totalBlocks_ = static_cast<uint64_t>(st.st_size) / blockSize_;
            } else {
                if (ftruncate(fd_, static_cast<off_t>(fallbackSize)) == 0) {
                    totalBlocks_ = fallbackSize / blockSize_;
                } else {
                    totalBlocks_ = 1024;
                }
            }
        } else {
            isOnline_ = false;
            totalBlocks_ = 0;
        }
#endif
    }

    void closeDevice() {
        std::lock_guard<std::mutex> lock(ioMutex_);
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(handle_);
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fd_ >= 0) {
            fsync(fd_);
            close(fd_);
            fd_ = -1;
        }
#endif
        isOnline_ = false;
    }

    mutable std::mutex ioMutex_;
    std::string name_;
    std::string targetPath_;
    uint64_t blockSize_{4096};
    uint64_t totalBlocks_{0};
    bool isOnline_{false};
    bool isPhysicalDrive_{false};

#ifdef _WIN32
    bool useBufferedFallback_{false};
    HANDLE handle_{INVALID_HANDLE_VALUE};
#else
    int fd_{-1};
#endif
};

// Cross-platform alias matching TitanFS naming conventions
using FileBlockDevice = Win32BlockDevice;

// Convenience factory for raw block devices
inline std::shared_ptr<IBlockDevice> CreateWin32BlockDevice(
    std::string name,
    std::string path,
    uint64_t blockSize = 4096,
    uint64_t fallbackSize = 64 * 1024 * 1024
) {
    return std::make_shared<Win32BlockDevice>(std::move(name), std::move(path), blockSize, fallbackSize);
}

} // namespace titanzfs
