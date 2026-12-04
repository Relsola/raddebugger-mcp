#include "mcp.h"

#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <wchar.h>

enum { MAX_MESSAGE_SIZE = 64 * 1024 };

static bool find_default_debugger(char out[WIN_PATH_CAP])
{
    wchar_t path[WIN_PATH_CAP];
    DWORD length = GetEnvironmentVariableW(L"RADDBG_EXE", path, WIN_PATH_CAP);
    if (length) {
        char configured[WIN_PATH_CAP];
        return length < WIN_PATH_CAP && win_utf8(path, configured, sizeof(configured)) &&
               win_path(configured, false, out);
    }
    length = SearchPathW(nullptr, L"raddbg.exe", nullptr, WIN_PATH_CAP, path, nullptr);
    if (length && length < WIN_PATH_CAP && win_utf8(path, out, WIN_PATH_CAP)) {
        return true;
    }
    return win_path("D:/code/raddebugger/raddbg.exe", false, out);
}

static bool parse_port(const wchar_t *text, uint16_t *port)
{
    wchar_t *end = nullptr;
    unsigned long value = wcstoul(text, &end, 10);
    if (text == end || *end || value == 0 || value > UINT16_MAX) {
        return false;
    }
    *port = (uint16_t)value;
    return true;
}

static bool options(int argc, wchar_t **argv, RadSession *rad)
{
    for (int i = 1; i < argc; ++i) {
        if (i + 1 == argc) {
            return false;
        }
        if (!wcscmp(argv[i], L"--port")) {
            if (!parse_port(argv[++i], &rad->launch_port)) {
                return false;
            }
        } else if (!wcscmp(argv[i], L"--raddbg")) {
            char path[WIN_PATH_CAP];
            if (!win_utf8(argv[++i], path, sizeof(path)) ||
                !win_path(path, false, rad->executable)) {
                return false;
            }
        } else {
            return false;
        }
    }
    return rad->executable[0] || find_default_debugger(rad->executable);
}

int wmain(int argc, wchar_t **argv)
{
    static const char usage[] =
        "raddebugger-mcp [--raddbg <raddbg.exe>] [--port <1-65535>]\n"
        "RADDBG_EXE can supply the debugger path. Each launch selects an available port by default.\n";
    if (argc == 2 && !wcscmp(argv[1], L"--help")) {
        fputs(usage, stdout);
        return 0;
    }

    McpServer server = {0};
    if (!options(argc, argv, &server.rad)) {
        fputs("Invalid options or RAD Debugger executable not found.\n", stderr);
        fputs(usage, stderr);
        return 2;
    }
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);

    char message[MAX_MESSAGE_SIZE];
    size_t length = 0;
    bool oversized = false, ok = true;
    for (int ch; ok && (ch = getchar()) != EOF;) {
        if (ch == '\n') {
            ok = oversized ? mcp_oversized_request() : mcp_request(&server, message, length);
            length = 0;
            oversized = false;
        } else if (length < sizeof(message)) {
            message[length++] = (char)ch;
        } else {
            oversized = true;
        }
    }
    if (ok && (length || oversized)) {
        ok = oversized ? mcp_oversized_request() : mcp_request(&server, message, length);
    }
    rad_close(&server.rad);
    return ok && !ferror(stdin) ? 0 : 1;
}
