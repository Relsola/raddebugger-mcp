#pragma once

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stddef.h>
#include <stdint.h>

enum { WIN_PATH_CAP = 4096, WIN_COMMAND_CAP = 32768 };

typedef struct {
    HANDLE handle;
    HANDLE job;
    DWORD pid;
} WinProcess;

bool win_utf8(const wchar_t *text, char *out, size_t capacity);
bool win_utf16(const char *text, wchar_t *out, size_t capacity);
bool win_path(const char *path, bool directory, char out[WIN_PATH_CAP]);
bool win_args(const char *const *args, char *out, size_t capacity);
bool win_make_session_directory(char out[WIN_PATH_CAP]);
void win_delete_file(const char *path);
void win_remove_directory(const char *path);

bool win_start(const char *const *args, const char *cwd, WinProcess *process, DWORD *error);
bool win_capture(const char *const *args, DWORD timeout_ms, char *out, size_t capacity,
                 DWORD *error);
bool win_choose_tcp_port(uint16_t *port, DWORD *error);
bool win_tcp_owner(uint16_t port, DWORD *pid, DWORD *error);
bool win_open_rad(DWORD pid, const char *executable, WinProcess *process, DWORD *error);
bool win_alive(const WinProcess *process);
void win_close(WinProcess *process);
