#include <windows.h>
#include <wchar.h>

struct UserPaths {
    wchar_t save[260];
    wchar_t settings[260];
};

struct UserPaths user_paths;
int counter = 7;
int *counter_ptr = &counter;
int *probe_word;
char *boundary_text;
char *null_text = nullptr;

__declspec(noinline) void change_values(void)
{
    wcscpy_s(user_paths.save, 260, L"D:/probe/doa/save.bin");
    wcscpy_s(user_paths.settings, 260, L"D:/probe/doa/settings.bin");
    counter = 41;

    DWORD access = 0;
    if (!VirtualProtect(probe_word, sizeof(*probe_word), PAGE_NOACCESS, &access)) {
        ExitProcess(2);
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, PWSTR command, int show)
{
    (void)instance;
    (void)previous;
    (void)command;
    (void)show;

    SYSTEM_INFO system_info;
    GetSystemInfo(&system_info);
    SIZE_T page_size = system_info.dwPageSize;
    char *pages = VirtualAlloc(nullptr, 2 * page_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    DWORD access = 0;
    if (!pages || !VirtualProtect(pages + page_size, page_size, PAGE_NOACCESS, &access)) {
        return 2;
    }
    probe_word = (int *)pages;
    *probe_word = 73;
    boundary_text = pages + page_size - 3;
    boundary_text[0] = 'o';
    boundary_text[1] = 'k';
    boundary_text[2] = '\0';

    change_values();
    return user_paths.settings[0] != L'D' || null_text != nullptr;
}
