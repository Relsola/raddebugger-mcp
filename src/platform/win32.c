#include "platform/win32.h"

#include <iphlpapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

bool win_utf8(const wchar_t *text, char *out, size_t capacity)
{
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, out,
                               (int)capacity, nullptr, nullptr) != 0;
}

bool win_utf16(const char *text, wchar_t *out, size_t capacity)
{
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, out,
                              (int)capacity) != 0;
}

bool win_path(const char *path, bool directory, char out[WIN_PATH_CAP])
{
    wchar_t wide[WIN_PATH_CAP], absolute[WIN_PATH_CAP];
    if (!win_utf16(path, wide, WIN_PATH_CAP)) {
        return false;
    }
    DWORD length = GetFullPathNameW(wide, WIN_PATH_CAP, absolute, nullptr);
    if (length == 0 || length >= WIN_PATH_CAP) {
        return false;
    }
    DWORD attributes = GetFileAttributesW(absolute);
    return attributes != INVALID_FILE_ATTRIBUTES &&
           ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory &&
           win_utf8(absolute, out, WIN_PATH_CAP);
}

static bool append_char(char **out, const char *limit, char ch)
{
    if (*out == limit) {
        return false;
    }
    *(*out)++ = ch;
    return true;
}

bool win_args(const char *const *args, char *out, size_t capacity)
{
    const char *limit = out + capacity - 1;
    for (size_t i = 0; args[i]; ++i) {
        if ((i && !append_char(&out, limit, ' ')) || !append_char(&out, limit, '"')) {
            return false;
        }
        const char *p = args[i];
        for (;;) {
            size_t slashes = 0;
            while (*p == '\\') {
                ++slashes;
                ++p;
            }
            // The Windows argument parser halves runs of backslashes before a quote.
            size_t count = (*p == '"' || *p == '\0') ? slashes * 2 : slashes;
            for (size_t j = 0; j < count; ++j) {
                if (!append_char(&out, limit, '\\')) {
                    return false;
                }
            }
            if (*p == '\0') {
                break;
            }
            if ((*p == '"' && !append_char(&out, limit, '\\')) ||
                !append_char(&out, limit, *p++)) {
                return false;
            }
        }
        if (!append_char(&out, limit, '"')) {
            return false;
        }
    }
    *out = '\0';
    return true;
}

bool win_make_session_directory(char out[WIN_PATH_CAP])
{
    wchar_t temp[WIN_PATH_CAP], path[WIN_PATH_CAP];
    DWORD length = GetTempPathW(WIN_PATH_CAP, temp);
    if (length == 0 || length >= WIN_PATH_CAP) {
        return false;
    }
    int written = swprintf(path, WIN_PATH_CAP, L"%lsraddebugger-mcp-%lu-%llu", temp,
                           GetCurrentProcessId(), GetTickCount64());
    if (written <= 0 || !CreateDirectoryW(path, nullptr)) {
        return false;
    }
    if (!win_utf8(path, out, WIN_PATH_CAP)) {
        out[0] = '\0';
        RemoveDirectoryW(path);
        return false;
    }
    return true;
}

void win_delete_file(const char *path)
{
    wchar_t wide[WIN_PATH_CAP];
    if (win_utf16(path, wide, WIN_PATH_CAP)) {
        DeleteFileW(wide);
    }
}

void win_remove_directory(const char *path)
{
    wchar_t wide[WIN_PATH_CAP];
    if (win_utf16(path, wide, WIN_PATH_CAP)) {
        RemoveDirectoryW(wide);
    }
}

static HANDLE open_null(void)
{
    SECURITY_ATTRIBUTES security = {sizeof(security), nullptr, TRUE};
    return CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &security, OPEN_EXISTING, 0, nullptr);
}

static bool spawn(const char *const *args, const char *cwd, HANDLE input, HANDLE output,
                  WinProcess *child, DWORD *error)
{
    char joined[WIN_COMMAND_CAP];
    wchar_t command[WIN_COMMAND_CAP], image[WIN_PATH_CAP], dir[WIN_PATH_CAP];
    if (!win_args(args, joined, sizeof(joined)) ||
        !win_utf16(joined, command, WIN_COMMAND_CAP) ||
        !win_utf16(args[0], image, WIN_PATH_CAP) ||
        (cwd && !win_utf16(cwd, dir, WIN_PATH_CAP))) {
        *error = ERROR_INVALID_PARAMETER;
        return false;
    }

    STARTUPINFOEXW startup = {0};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input;
    startup.StartupInfo.hStdOutput = output;
    startup.StartupInfo.hStdError = output;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    startup.lpAttributeList = malloc(size);
    if (!startup.lpAttributeList) {
        *error = ERROR_NOT_ENOUGH_MEMORY;
        return false;
    }
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) {
        *error = GetLastError();
        free(startup.lpAttributeList);
        return false;
    }
    HANDLE handles[] = {input, output};
    SIZE_T bytes = input == output ? sizeof(HANDLE) : sizeof(handles);
    PROCESS_INFORMATION info = {0};
    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW;
    if (child->job) {
        flags |= CREATE_SUSPENDED;
    }
    bool created = UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                             PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                             handles, bytes, nullptr, nullptr) &&
                   CreateProcessW(image, command, nullptr, nullptr, TRUE, flags, nullptr,
                                  cwd ? dir : nullptr, &startup.StartupInfo, &info);
    if (!created) {
        *error = GetLastError();
    }
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    if (!created) {
        return false;
    }

    bool started = !child->job ||
                   (AssignProcessToJobObject(child->job, info.hProcess) &&
                    ResumeThread(info.hThread) != (DWORD)-1);
    if (!started) {
        *error = GetLastError();
        TerminateProcess(info.hProcess, 1);
        WaitForSingleObject(info.hProcess, 1000);
        CloseHandle(info.hProcess);
    } else {
        child->handle = info.hProcess;
        child->pid = info.dwProcessId;
    }
    CloseHandle(info.hThread);
    return started;
}

bool win_start(const char *const *args, const char *cwd, WinProcess *process, DWORD *error)
{
    process->job = CreateJobObjectW(nullptr, nullptr);
    if (!process->job) {
        *error = GetLastError();
        return false;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(process->job, JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits))) {
        *error = GetLastError();
        win_close(process);
        return false;
    }
    HANDLE null_file = open_null();
    if (null_file == INVALID_HANDLE_VALUE) {
        *error = GetLastError();
        win_close(process);
        return false;
    }
    bool started = spawn(args, cwd, null_file, null_file, process, error);
    CloseHandle(null_file);
    if (!started) {
        win_close(process);
    }
    return started;
}

static bool read_output(HANDLE pipe, WinProcess *process, DWORD timeout_ms, char *out,
                        size_t capacity, DWORD *error)
{
    ULONGLONG deadline = GetTickCount64() + timeout_ms;
    size_t length = 0;
    for (;;) {
        DWORD available = 0;
        bool pipe_open = PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr);
        if (!pipe_open && GetLastError() != ERROR_BROKEN_PIPE) {
            *error = GetLastError();
            return false;
        }
        if (available) {
            if (available >= capacity - length) {
                *error = ERROR_BUFFER_OVERFLOW;
                return false;
            }
            DWORD count = 0;
            if (!ReadFile(pipe, out + length, available, &count, nullptr)) {
                *error = GetLastError();
                return false;
            }
            length += count;
            continue;
        }
        if (!pipe_open && !win_alive(process)) {
            DWORD exit_code = 0;
            GetExitCodeProcess(process->handle, &exit_code);
            out[length] = '\0';
            if (exit_code != 0) {
                *error = ERROR_PROCESS_ABORTED;
                return false;
            }
            return true;
        }
        if (GetTickCount64() >= deadline) {
            *error = WAIT_TIMEOUT;
            return false;
        }
        Sleep(8);
    }
}

bool win_capture(const char *const *args, DWORD timeout_ms, char *out, size_t capacity,
                 DWORD *error)
{
    WinProcess helper = {0};
    out[0] = '\0';
    SECURITY_ATTRIBUTES security = {sizeof(security), nullptr, TRUE};
    HANDLE reader = nullptr, writer = nullptr;
    if (!CreatePipe(&reader, &writer, &security, 0)) {
        *error = GetLastError();
        return false;
    }
    HANDLE input = open_null();
    bool result = false;
    if (input == INVALID_HANDLE_VALUE || !SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0)) {
        *error = GetLastError();
    } else if (spawn(args, nullptr, input, writer, &helper, error)) {
        CloseHandle(writer);
        writer = nullptr;
        result = read_output(reader, &helper, timeout_ms, out, capacity, error);
        if (!result && win_alive(&helper)) {
            TerminateProcess(helper.handle, 1);
            WaitForSingleObject(helper.handle, 1000);
        }
    }
    if (input != INVALID_HANDLE_VALUE) {
        CloseHandle(input);
    }
    if (writer) {
        CloseHandle(writer);
    }
    CloseHandle(reader);
    win_close(&helper);
    return result;
}

bool win_choose_tcp_port(uint16_t *port, DWORD *error)
{
    WSADATA winsock;
    int status = WSAStartup(MAKEWORD(2, 2), &winsock);
    if (status) {
        *error = (DWORD)status;
        return false;
    }

    SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (probe == INVALID_SOCKET) {
        *error = (DWORD)WSAGetLastError();
        WSACleanup();
        return false;
    }
    SOCKADDR_IN address = {.sin_family = AF_INET};
    int length = sizeof(address);
    bool chosen = bind(probe, (const SOCKADDR *)&address, sizeof(address)) == 0 &&
                  getsockname(probe, (SOCKADDR *)&address, &length) == 0;
    if (chosen) {
        *port = ntohs(address.sin_port);
    } else {
        *error = (DWORD)WSAGetLastError();
    }
    closesocket(probe);
    WSACleanup();
    return chosen;
}

bool win_tcp_owner(uint16_t port, DWORD *pid, DWORD *error)
{
    *pid = 0;
    DWORD size = 0;
    DWORD result = GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    for (int attempt = 0; result == ERROR_INSUFFICIENT_BUFFER && attempt < 3; ++attempt) {
        MIB_TCPTABLE_OWNER_PID *listeners = malloc(size);
        if (!listeners) {
            *error = ERROR_NOT_ENOUGH_MEMORY;
            return false;
        }
        result = GetExtendedTcpTable(listeners, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
        if (result == NO_ERROR) {
            for (DWORD i = 0; i < listeners->dwNumEntries; ++i) {
                const MIB_TCPROW_OWNER_PID *entry = &listeners->table[i];
                if (ntohs((u_short)entry->dwLocalPort) != port) {
                    continue;
                }
                if (*pid && *pid != entry->dwOwningPid) {
                    result = ERROR_ADDRESS_ALREADY_ASSOCIATED;
                    break;
                }
                *pid = entry->dwOwningPid;
            }
        }
        free(listeners);
    }
    *error = result;
    return result == NO_ERROR;
}

bool win_open_rad(DWORD pid, const char *executable, WinProcess *process, DWORD *error)
{
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!handle) {
        *error = GetLastError();
        return false;
    }
    wchar_t image[WIN_PATH_CAP], expected[WIN_PATH_CAP];
    DWORD length = WIN_PATH_CAP;
    if (!QueryFullProcessImageNameW(handle, 0, image, &length) ||
        !win_utf16(executable, expected, WIN_PATH_CAP) || _wcsicmp(image, expected) != 0) {
        *error = ERROR_INVALID_NAME;
        CloseHandle(handle);
        return false;
    }
    process->handle = handle;
    process->pid = pid;
    return true;
}

bool win_alive(const WinProcess *process)
{
    return process->handle && WaitForSingleObject(process->handle, 0) == WAIT_TIMEOUT;
}

void win_close(WinProcess *process)
{
    if (process->job) {
        CloseHandle(process->job);
        if (process->handle) {
            WaitForSingleObject(process->handle, 2000);
        }
    }
    if (process->handle) {
        CloseHandle(process->handle);
    }
    *process = (WinProcess){0};
}
