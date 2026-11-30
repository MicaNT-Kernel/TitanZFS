#pragma once

#include "titanzfs/types.hpp"
#include <string>
#include <vector>
#include <functional>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sddl.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <poll.h>
#endif

namespace titanzfs {

// ============================================================================
// IPC Commands & Wire Protocol
// ============================================================================

inline constexpr uint64_t IPC_MAGIC = 0x5A46534950433031ULL; // "ZFSIPC01"
inline constexpr uint32_t MAX_IPC_PAYLOAD_SIZE = 1048576u;   // 1 MiB DoS cap

enum IpcCommand : uint32_t {
    IpcCmdPing          = 0,
    IpcCmdCliPass       = 1, // Full CLI command pass (e.g., "zpool create tank ...")
    IpcCmdZpoolStatus   = 2,
    IpcCmdZpoolList     = 3,
    IpcCmdZpoolCreate   = 4,
    IpcCmdZpoolScrub    = 5,
    IpcCmdZpoolDestroy  = 6,
    IpcCmdZfsList       = 7,
    IpcCmdZfsCreate     = 8,
    IpcCmdZfsSnapshot   = 9,
    IpcCmdZfsRollback   = 10,
    IpcCmdZfsMount      = 11,
    IpcCmdZfsUnmount    = 12,
    IpcCmdServiceStatus = 13,
    IpcCmdSyncTxg       = 14
};

#pragma pack(push, 1)
struct IpcHeader {
    uint64_t magic{IPC_MAGIC};
    uint32_t command{0};
    uint32_t payloadLength{0};
};

struct IpcResponseHeader {
    uint64_t magic{IPC_MAGIC};
    uint32_t statusCode{0};
    uint32_t payloadLength{0};
};
#pragma pack(pop)

using IpcHandler = std::function<int(uint32_t cmd, const std::string& request, std::string& response)>;

// ============================================================================
// IPC Client
// ============================================================================

class IpcClient {
public:
    static bool isServerRunning(uint32_t timeoutMs = 150) {
#ifdef _WIN32
        const wchar_t* pipeName = L"\\\\.\\pipe\\titanzfs_ipc";
        if (WaitNamedPipeW(pipeName, timeoutMs)) {
            return true;
        }
        DWORD err = GetLastError();
        return (err == ERROR_SEM_TIMEOUT || err == ERROR_PIPE_BUSY || err == ERROR_ACCESS_DENIED);
#else
        (void)timeoutMs;
        const char* sockPath = "/tmp/titanzfs_ipc.sock";
        int s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s < 0) return false;
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sockPath, sizeof(addr.sun_path) - 1);
        bool ok = (connect(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
        close(s);
        return ok;
#endif
    }

    static int send(uint32_t cmd, const std::string& request, std::string& response, uint32_t timeoutMs = 5000) {
        if (request.size() > MAX_IPC_PAYLOAD_SIZE) {
            return -1;
        }

#ifdef _WIN32
        const wchar_t* pipeName = L"\\\\.\\pipe\\titanzfs_ipc";
        if (!WaitNamedPipeW(pipeName, timeoutMs)) {
            if (GetLastError() != ERROR_PIPE_BUSY) return -1;
            if (!WaitNamedPipeW(pipeName, timeoutMs)) return -1;
        }

        HANDLE hPipe = CreateFileW(
            pipeName,
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr
        );

        if (hPipe == INVALID_HANDLE_VALUE) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            hPipe = CreateFileW(pipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (hPipe == INVALID_HANDLE_VALUE) return -1;
        }

        IpcHeader reqHdr{
            .magic = IPC_MAGIC,
            .command = cmd,
            .payloadLength = static_cast<uint32_t>(request.size())
        };

        auto writeExact = [&](const void* data, DWORD len) -> bool {
            const auto* p = static_cast<const uint8_t*>(data);
            DWORD total = 0;
            while (total < len) {
                DWORD chunk = 0;
                if (!WriteFile(hPipe, p + total, len - total, &chunk, nullptr) || chunk == 0) {
                    return false;
                }
                total += chunk;
            }
            return true;
        };

        auto readExact = [&](void* data, DWORD len) -> bool {
            auto* p = static_cast<uint8_t*>(data);
            DWORD total = 0;
            while (total < len) {
                DWORD chunk = 0;
                if (!ReadFile(hPipe, p + total, len - total, &chunk, nullptr) || chunk == 0) {
                    return false;
                }
                total += chunk;
            }
            return true;
        };

        if (!writeExact(&reqHdr, sizeof(reqHdr))) {
            CloseHandle(hPipe);
            return -1;
        }

        if (!request.empty() && !writeExact(request.data(), static_cast<DWORD>(request.size()))) {
            CloseHandle(hPipe);
            return -1;
        }

        IpcResponseHeader respHdr{};
        if (!readExact(&respHdr, sizeof(respHdr)) ||
            respHdr.magic != IPC_MAGIC ||
            respHdr.payloadLength > MAX_IPC_PAYLOAD_SIZE) {
            CloseHandle(hPipe);
            return -1;
        }

        response.clear();
        if (respHdr.payloadLength > 0) {
            response.resize(respHdr.payloadLength);
            if (!readExact(response.data(), respHdr.payloadLength)) {
                response.clear();
                CloseHandle(hPipe);
                return -1;
            }
        }

        CloseHandle(hPipe);
        return static_cast<int>(respHdr.statusCode);
#else
        (void)timeoutMs;
        const char* sockPath = "/tmp/titanzfs_ipc.sock";
        int s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s < 0) return -1;

        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sockPath, sizeof(addr.sun_path) - 1);

        if (connect(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
            close(s);
            return -1;
        }

        IpcHeader reqHdr{
            .magic = IPC_MAGIC,
            .command = cmd,
            .payloadLength = static_cast<uint32_t>(request.size())
        };

        if (::write(s, &reqHdr, sizeof(reqHdr)) != sizeof(reqHdr)) {
            close(s);
            return -1;
        }

        if (!request.empty()) {
            size_t totalW = 0;
            while (totalW < request.size()) {
                ssize_t n = ::write(s, request.data() + totalW, request.size() - totalW);
                if (n <= 0) {
                    close(s);
                    return -1;
                }
                totalW += static_cast<size_t>(n);
            }
        }

        IpcResponseHeader respHdr{};
        if (::read(s, &respHdr, sizeof(respHdr)) != sizeof(respHdr) ||
            respHdr.magic != IPC_MAGIC ||
            respHdr.payloadLength > MAX_IPC_PAYLOAD_SIZE) {
            close(s);
            return -1;
        }

        response.clear();
        if (respHdr.payloadLength > 0) {
            response.resize(respHdr.payloadLength);
            size_t total = 0;
            while (total < respHdr.payloadLength) {
                ssize_t n = ::read(s, response.data() + total, respHdr.payloadLength - total);
                if (n <= 0) {
                    response.clear();
                    close(s);
                    return -1;
                }
                total += static_cast<size_t>(n);
            }
        }

        close(s);
        return static_cast<int>(respHdr.statusCode);
#endif
    }
};

// ============================================================================
// IPC Server
// ============================================================================

class IpcServer {
public:
    IpcServer() = default;
    ~IpcServer() { stop(); }

    bool start(IpcHandler handler) {
        if (running_) return true;
        handler_ = std::move(handler);
        running_ = true;
#ifdef _WIN32
        hStopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hStopEvent_) {
            running_ = false;
            return false;
        }
#endif
        serverThread_ = std::thread(&IpcServer::listenLoop, this);
        return true;
    }

    void stop() {
        if (!running_) return;
        running_ = false;

#ifdef _WIN32
        if (hStopEvent_) {
            SetEvent(hStopEvent_);
        }
#endif

        if (serverThread_.joinable()) {
            serverThread_.join();
        }
#ifdef _WIN32
        if (hStopEvent_) {
            CloseHandle(hStopEvent_);
            hStopEvent_ = nullptr;
        }
#else
        unlink("/tmp/titanzfs_ipc.sock");
#endif
    }

    [[nodiscard]] bool isRunning() const noexcept { return running_; }

private:
#ifdef _WIN32
    static bool readExactOverlapped(HANDLE hPipe, void* buf, DWORD len, HANDLE hStopEvent) {
        auto* p = static_cast<uint8_t*>(buf);
        DWORD total = 0;
        while (total < len) {
            OVERLAPPED ov{};
            ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!ov.hEvent) return false;

            DWORD chunk = 0;
            BOOL ok = ReadFile(hPipe, p + total, len - total, &chunk, &ov);
            if (!ok) {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE waitHandles[2] = { ov.hEvent, hStopEvent };
                    DWORD wr = WaitForMultipleObjects(2, waitHandles, FALSE, 5000);
                    if (wr != WAIT_OBJECT_0) {
                        CancelIo(hPipe);
                        GetOverlappedResult(hPipe, &ov, &chunk, TRUE);
                        CloseHandle(ov.hEvent);
                        return false;
                    }
                    ok = GetOverlappedResult(hPipe, &ov, &chunk, FALSE);
                }
            }
            CloseHandle(ov.hEvent);
            if (!ok || chunk == 0) return false;
            total += chunk;
        }
        return true;
    }

    static bool writeExactOverlapped(HANDLE hPipe, const void* buf, DWORD len, HANDLE hStopEvent) {
        const auto* p = static_cast<const uint8_t*>(buf);
        DWORD total = 0;
        while (total < len) {
            OVERLAPPED ov{};
            ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!ov.hEvent) return false;

            DWORD chunk = 0;
            BOOL ok = WriteFile(hPipe, p + total, len - total, &chunk, &ov);
            if (!ok) {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE waitHandles[2] = { ov.hEvent, hStopEvent };
                    DWORD wr = WaitForMultipleObjects(2, waitHandles, FALSE, 5000);
                    if (wr != WAIT_OBJECT_0) {
                        CancelIo(hPipe);
                        GetOverlappedResult(hPipe, &ov, &chunk, TRUE);
                        CloseHandle(ov.hEvent);
                        return false;
                    }
                    ok = GetOverlappedResult(hPipe, &ov, &chunk, FALSE);
                }
            }
            CloseHandle(ov.hEvent);
            if (!ok || chunk == 0) return false;
            total += chunk;
        }
        return true;
    }
#endif

    void listenLoop() {
#ifdef _WIN32
        const wchar_t* pipeName = L"\\\\.\\pipe\\titanzfs_ipc";

        // Explicit Admin + LocalSystem DACL (protected against unprivileged access)
        PSECURITY_DESCRIPTOR pSD = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;GA;;;SY)(A;;GA;;;BA)",
                SDDL_REVISION_1,
                &pSD,
                nullptr)) {
            return;
        }

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = pSD;
        sa.bInheritHandle = FALSE;

        HANDLE hPipe = CreateNamedPipeW(
            pipeName,
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            65536,
            65536,
            1000,
            &sa
        );
        LocalFree(pSD);

        if (hPipe == INVALID_HANDLE_VALUE) {
            return;
        }

        while (running_) {
            OVERLAPPED connOv{};
            connOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!connOv.hEvent) break;

            BOOL connected = ConnectNamedPipe(hPipe, &connOv);
            if (!connected) {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE waitHandles[2] = { connOv.hEvent, hStopEvent_ };
                    DWORD wr = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
                    if (wr != WAIT_OBJECT_0 || !running_) {
                        CancelIo(hPipe);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &connOv, &dummy, TRUE);
                        CloseHandle(connOv.hEvent);
                        break;
                    }
                    DWORD dummy = 0;
                    connected = GetOverlappedResult(hPipe, &connOv, &dummy, FALSE);
                } else if (err == ERROR_PIPE_CONNECTED) {
                    connected = TRUE;
                }
            }
            CloseHandle(connOv.hEvent);

            if (!connected) {
                if (!running_) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            if (!running_) {
                DisconnectNamedPipe(hPipe);
                break;
            }

            IpcHeader reqHdr{};
            if (readExactOverlapped(hPipe, &reqHdr, sizeof(reqHdr), hStopEvent_) &&
                reqHdr.magic == IPC_MAGIC &&
                reqHdr.payloadLength <= MAX_IPC_PAYLOAD_SIZE) {
                std::string requestStr;
                bool payloadOk = true;
                if (reqHdr.payloadLength > 0) {
                    requestStr.resize(reqHdr.payloadLength);
                    payloadOk = readExactOverlapped(hPipe, requestStr.data(), reqHdr.payloadLength, hStopEvent_);
                }

                if (payloadOk) {
                    std::string responseStr;
                    int statusCode = 0;
                    if (handler_) {
                        statusCode = handler_(reqHdr.command, requestStr, responseStr);
                    }
                    if (responseStr.size() > MAX_IPC_PAYLOAD_SIZE) {
                        responseStr.resize(MAX_IPC_PAYLOAD_SIZE);
                    }

                    IpcResponseHeader respHdr{
                        .magic = IPC_MAGIC,
                        .statusCode = static_cast<uint32_t>(statusCode),
                        .payloadLength = static_cast<uint32_t>(responseStr.size())
                    };

                    if (writeExactOverlapped(hPipe, &respHdr, sizeof(respHdr), hStopEvent_) && !responseStr.empty()) {
                        writeExactOverlapped(hPipe, responseStr.data(), static_cast<DWORD>(responseStr.size()), hStopEvent_);
                    }
                    FlushFileBuffers(hPipe);
                }
            }

            DisconnectNamedPipe(hPipe);
        }

        CloseHandle(hPipe);
#else
        const char* sockPath = "/tmp/titanzfs_ipc.sock";
        unlink(sockPath);

        int serverFd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (serverFd < 0) return;

        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sockPath, sizeof(addr.sun_path) - 1);

        if (bind(serverFd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
            close(serverFd);
            return;
        }

        if (listen(serverFd, 10) < 0) {
            close(serverFd);
            return;
        }

        while (running_) {
            struct pollfd pfd{ .fd = serverFd, .events = POLLIN, .revents = 0 };
            int pollRet = poll(&pfd, 1, 500);
            if (pollRet <= 0 || !(pfd.revents & POLLIN)) continue;

            int clientFd = accept(serverFd, nullptr, nullptr);
            if (clientFd < 0) continue;

            IpcHeader reqHdr{};
            if (::read(clientFd, &reqHdr, sizeof(reqHdr)) == sizeof(reqHdr) &&
                reqHdr.magic == IPC_MAGIC &&
                reqHdr.payloadLength <= MAX_IPC_PAYLOAD_SIZE) {
                std::string reqStr;
                bool payloadOk = true;
                if (reqHdr.payloadLength > 0) {
                    reqStr.resize(reqHdr.payloadLength);
                    size_t total = 0;
                    while (total < reqHdr.payloadLength) {
                        ssize_t n = ::read(clientFd, reqStr.data() + total, reqHdr.payloadLength - total);
                        if (n <= 0) {
                            payloadOk = false;
                            break;
                        }
                        total += static_cast<size_t>(n);
                    }
                }

                if (payloadOk) {
                    std::string respStr;
                    int statusCode = 0;
                    if (handler_) {
                        statusCode = handler_(reqHdr.command, reqStr, respStr);
                    }
                    if (respStr.size() > MAX_IPC_PAYLOAD_SIZE) {
                        respStr.resize(MAX_IPC_PAYLOAD_SIZE);
                    }

                    IpcResponseHeader respHdr{
                        .magic = IPC_MAGIC,
                        .statusCode = static_cast<uint32_t>(statusCode),
                        .payloadLength = static_cast<uint32_t>(respStr.size())
                    };

                    if (::write(clientFd, &respHdr, sizeof(respHdr)) > 0 && !respStr.empty()) {
                        ssize_t writtenPayload = ::write(clientFd, respStr.data(), respStr.size());
                        (void)writtenPayload;
                    }
                }
            }
            close(clientFd);
        }
        close(serverFd);
        unlink(sockPath);
#endif
    }

    std::atomic<bool> running_{false};
    std::thread serverThread_;
    IpcHandler handler_;
#ifdef _WIN32
    HANDLE hStopEvent_{nullptr};
#endif
};

} // namespace titanzfs
