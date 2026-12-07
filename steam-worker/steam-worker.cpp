#include "steamapi_helper.h"
#include "../worker_pipe.h"
#include <shellapi.h>
#include <iostream>
#include <sstream>
#include <vector>
#include <string>
#include <iomanip>

#ifndef IDR_STEAMDLL
#define IDR_STEAMDLL 101
#endif

bool ExtractResourceToFile(HINSTANCE hInstance, int resourceId, const std::wstring& outPath) {
    HRSRC hRes = FindResourceW(hInstance, MAKEINTRESOURCEW(resourceId), RT_RCDATA);
    if (!hRes) return false;

    DWORD size = SizeofResource(hInstance, hRes);
    HGLOBAL hData = LoadResource(hInstance, hRes);
    if (!hData) return false;

    void* pData = LockResource(hData);
    if (!pData || size == 0) {
        SetLastError(ERROR_RESOURCE_DATA_NOT_FOUND);
        return false;
    }

    HANDLE hFile = CreateFileW(outPath.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    DWORD written = 0;
    const BOOL ok = WriteFile(hFile, pData, size, &written, NULL);
    const DWORD error = !ok ? GetLastError() : ERROR_WRITE_FAULT;
    CloseHandle(hFile);
    if (ok && written == size) return true;
    SetLastError(error);
    return false;
}

DWORD PrepareSteamApiDll(const std::wstring& runtimeDirectory) {
#if defined(_WIN64)
    const wchar_t* dllName = L"steam_api64.dll";
#else
    const wchar_t* dllName = L"steam_api.dll";
#endif

    wchar_t modulePath[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (length == 0) return GetLastError();
    if (length == MAX_PATH) return ERROR_INSUFFICIENT_BUFFER;

    const std::wstring exePath(modulePath, length);
    const std::wstring exeDir = exePath.substr(0, exePath.find_last_of(L"\\/"));
    const std::wstring bundledDll = exeDir + L"\\" + dllName;
    const DWORD bundledAttributes = GetFileAttributesW(bundledDll.c_str());
    if (bundledAttributes != INVALID_FILE_ATTRIBUTES) {
        if (bundledAttributes & FILE_ATTRIBUTE_DIRECTORY) return ERROR_DIRECTORY;
        return SetDllDirectoryW(exeDir.c_str()) ? ERROR_SUCCESS : GetLastError();
    }
    const DWORD bundledError = GetLastError();
    if (bundledError != ERROR_FILE_NOT_FOUND && bundledError != ERROR_PATH_NOT_FOUND)
        return bundledError;

    const std::wstring& dllDir = runtimeDirectory.empty() ? exeDir : runtimeDirectory;
    const std::wstring dllPath = dllDir + L"\\" + dllName;
    const DWORD attributes = GetFileAttributesW(dllPath.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY))
        return ERROR_DIRECTORY;
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return error;
        const std::wstring stagingPath = dllPath + L".tmp";
        if (!ExtractResourceToFile(GetModuleHandleW(nullptr), IDR_STEAMDLL, stagingPath)
            || !MoveFileExW(stagingPath.c_str(), dllPath.c_str(), 0)) {
            const DWORD error = GetLastError();
            DeleteFileW(stagingPath.c_str());
            return error;
        }
    }

    return SetDllDirectoryW(dllDir.c_str()) ? ERROR_SUCCESS : GetLastError();
}

#ifdef _DEBUG
std::vector<std::string> TokenizeCommand(const std::string& input) {
    std::istringstream iss(input);
    std::vector<std::string> tokens;
    std::string token;
    while (iss >> std::quoted(token) || iss >> token) {
        tokens.push_back(token);
    }
    return tokens;
}

#endif

std::string ExecuteCommand(const std::vector<std::string>& tokens) {
    if (tokens.empty()) return R"([{"error":"missing command"}])";

    const std::string& command = tokens[0];
    if (command == "status") {
        return IsSteamAPIInitialized()
            ? R"([{"status":"idle","steam":"initialized"}])"
            : R"([{"status":"idle","steam":"not_initialized"}])";
    }
    if (command == "exit") {
        ShutdownSteamAPI();
        return R"([{"status":"shutting down"}])";
    }

    if (command == "connect" && tokens.size() == 2) {
        int appid = 0;
        try {
            size_t consumed = 0;
            appid = std::stoi(tokens[1], &consumed);
            if (consumed != tokens[1].size() || appid <= 0)
                return R"([{"error":"invalid AppID"}])";
        }
        catch (const std::exception&) {
            return R"([{"error":"invalid AppID"}])";
        }
        if (InitSteamAPI(appid)) {
            return R"([{"status":"connected"}])";
        }
        return R"([{"status":"SteamAPI_Init failed"}])";
    }

    if (!IsSteamAPIInitialized()) {
        return R"([{"status":"SteamAPI not initialized"}])";
    }

    if (command == "list") {
        return GetFileListJSON();
    }
    if (command == "quota") {
        return GetQuotaJSON();
    }
    if (command == "upload" && tokens.size() >= 2) {
        return SteamUploadFile(tokens[1]);
    }
    if (command == "download" && tokens.size() >= 2) {
        return SteamDownloadFile(tokens[1]);
    }
    if (command == "delete" && tokens.size() >= 2) {
        return SteamDeleteFile(tokens[1]);
    }
    if (command == "disconnect") {
        ShutdownSteamAPI();
        return R"([{"status":"disconnected"}])";
    }

    return R"([{"error":"unknown command"}])";
}

std::vector<std::string> ParsePipeCommand(const std::string& message) {
    const size_t end = message.find_last_not_of("\r\n");
    if (end == std::string::npos) return {};
    const std::string command = message.substr(0, end + 1);
    const size_t space = command.find(' ');
    if (space == std::string::npos) return { command };
    // Each file-transfer command carries its existing payload as one argument.
    return { command.substr(0, space), command.substr(space + 1) };
}

int RunPipeSession(const std::wstring& pipeName, const std::wstring& runtimeDirectory) {
    HANDLE pipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return 1;

    const DWORD dllError = PrepareSteamApiDll(runtimeDirectory);
    const std::string hello = dllError == ERROR_SUCCESS ? WorkerPipe::ReadyMessage
        : WorkerPipe::DllFailurePrefix + std::to_string(dllError);
    DWORD error = WorkerPipe::WriteMessage(pipe, GetTickCount64() + 5000, hello);
    if (dllError != ERROR_SUCCESS || error != ERROR_SUCCESS) {
        CloseHandle(pipe);
        return 1;
    }

    for (;;) {
        std::string message;
        error = WorkerPipe::ReadMessage(pipe, WorkerPipe::NoDeadline, message);
        if (error != ERROR_SUCCESS) break;

        const auto tokens = ParsePipeCommand(message);
        std::string response;
        try {
            response = ExecuteCommand(tokens);
        }
        catch (const std::exception&) {
            response = R"([{"error":"worker operation failed"}])";
        }
        error = WorkerPipe::WriteMessage(pipe, GetTickCount64() + 10000, response);
        if (error != ERROR_SUCCESS || (!tokens.empty() && tokens[0] == "exit")) break;
    }

    ShutdownSteamAPI();
    CloseHandle(pipe);
    return 0;
}

int main() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;

    int result = 1;
    if (argc == 4 && std::wstring(argv[1]) == L"--pipe") {
        result = RunPipeSession(argv[2], argv[3]);
    }
#ifdef _DEBUG
    else if (argc == 1 && PrepareSteamApiDll(L"") == ERROR_SUCCESS) {
        std::string input;
        while (std::getline(std::cin, input)) {
            const auto tokens = TokenizeCommand(input);
            if (tokens.empty() || tokens[0] == ".") continue;
            try {
                std::cout << ExecuteCommand(tokens) << '\n';
            }
            catch (const std::exception&) {
                std::cout << R"([{"error":"worker operation failed"}])" << '\n';
            }
            if (tokens[0] == "exit") break;
        }
        ShutdownSteamAPI();
        result = 0;
    }
#endif
    LocalFree(argv);
    return result;
}
