/*
 * Duke12PortBuilder.exe: starts the builder GUI with the Python bundled next to it,
 *   <folder>\python\pythonw.exe <folder>\app\build_port_gui.py
 * Built by package_gui.py with llvm-mingw. No console window (GUI subsystem).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR args, int show)
{
    (void)inst; (void)prev; (void)args; (void)show;
    wchar_t dir[MAX_PATH], py[MAX_PATH + 32], cmd[3 * MAX_PATH + 64];
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        MessageBoxW(NULL, L"Couldn't find my own folder.", L"Duke Nukem 1+2 Port Builder", MB_ICONERROR);
        return 1;
    }
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (slash)
        *slash = 0;
    swprintf(py, sizeof py / sizeof *py, L"%ls\\python\\pythonw.exe", dir);
    swprintf(cmd, sizeof cmd / sizeof *cmd, L"\"%ls\" \"%ls\\app\\build_port_gui.py\"", py, dir);

    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(py, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) {
        MessageBoxW(NULL, L"Couldn't start python\\pythonw.exe. Unzip the whole folder and run "
                          L"Duke12PortBuilder.exe from there.",
                    L"Duke Nukem 1+2 Port Builder", MB_ICONERROR);
        return 1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
