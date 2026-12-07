#pragma once

#include <windows.h>
#include <string>

namespace WorkerPipe {

inline constexpr DWORD MaxMessageBytes = 16 * 1024 * 1024;
inline constexpr ULONGLONG NoDeadline = 0;
inline constexpr char ReadyMessage[] = "steam-worker/1 READY";
inline constexpr char DllFailurePrefix[] = "steam-worker/1 DLL ";

// Keep the event and the caller's buffer alive until cancellation completes.
class PendingIo {
public:
    PendingIo() { operation.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~PendingIo() { if (operation.hEvent) CloseHandle(operation.hEvent); }
    PendingIo(const PendingIo&) = delete;
    PendingIo& operator=(const PendingIo&) = delete;

    DWORD Complete(HANDLE pipe, BOOL completed, ULONGLONG deadline, DWORD& transferred,
                   HANDLE process = nullptr)
    {
        if (completed) {
            transferred = static_cast<DWORD>(operation.InternalHigh);
            return ERROR_SUCCESS;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_IO_PENDING) return error;

        HANDLE events[] = { operation.hEvent, process };
        const ULONGLONG now = GetTickCount64();
        const DWORD remaining = deadline == NoDeadline ? INFINITE
            : deadline > now ? static_cast<DWORD>(deadline - now) : 0;
        const DWORD wait = WaitForMultipleObjects(process ? 2 : 1, events, FALSE, remaining);
        if (wait == WAIT_OBJECT_0) {
            return GetOverlappedResult(pipe, &operation, &transferred, FALSE)
                ? ERROR_SUCCESS : GetLastError();
        }

        const DWORD waitError = wait == WAIT_TIMEOUT ? ERROR_TIMEOUT
            : wait == WAIT_OBJECT_0 + 1 ? ERROR_BROKEN_PIPE : GetLastError();
        CancelIoEx(pipe, &operation);
        GetOverlappedResult(pipe, &operation, &transferred, TRUE);
        return waitError;
    }

    OVERLAPPED operation{};
};

inline DWORD ReadExact(HANDLE pipe, ULONGLONG deadline, void* output, DWORD size,
                       HANDLE process)
{
    auto* buffer = static_cast<char*>(output);
    while (size > 0) {
        if (deadline != NoDeadline && GetTickCount64() >= deadline) return ERROR_TIMEOUT;
        PendingIo io;
        if (!io.operation.hEvent) return GetLastError();
        DWORD bytes = 0;
        const BOOL completed = ReadFile(pipe, buffer, size, nullptr, &io.operation);
        const DWORD error = io.Complete(pipe, completed, deadline, bytes, process);
        if (error != ERROR_SUCCESS) return error;
        if (bytes == 0) return ERROR_BROKEN_PIPE;
        buffer += bytes;
        size -= bytes;
    }
    return ERROR_SUCCESS;
}

inline DWORD WriteExact(HANDLE pipe, ULONGLONG deadline, const void* input, DWORD size,
                        HANDLE process)
{
    if (GetTickCount64() >= deadline) return ERROR_TIMEOUT;
    PendingIo io;
    if (!io.operation.hEvent) return GetLastError();
    DWORD bytes = 0;
    const BOOL completed = WriteFile(pipe, input, size, nullptr, &io.operation);
    const DWORD error = io.Complete(pipe, completed, deadline, bytes, process);
    if (error != ERROR_SUCCESS) return error;
    return bytes == size ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
}

// Each frame consists of a little-endian 32-bit byte count followed by its payload.
inline DWORD ReadMessage(HANDLE pipe, ULONGLONG deadline, std::string& message,
                         HANDLE process = nullptr)
{
    message.clear();
    DWORD size = 0;
    const DWORD error = ReadExact(pipe, deadline, &size, sizeof(size), process);
    if (error != ERROR_SUCCESS) return error;
    if (size == 0 || size > MaxMessageBytes) return ERROR_INVALID_DATA;
    message.resize(size);
    return ReadExact(pipe, deadline, message.data(), size, process);
}

inline DWORD WriteMessage(HANDLE pipe, ULONGLONG deadline, const std::string& message,
                          HANDLE process = nullptr)
{
    if (message.empty() || message.size() > MaxMessageBytes) return ERROR_INVALID_DATA;
    const DWORD size = static_cast<DWORD>(message.size());
    const DWORD error = WriteExact(pipe, deadline, &size, sizeof(size), process);
    if (error != ERROR_SUCCESS) return error;
    return WriteExact(pipe, deadline, message.data(), size, process);
}

}
