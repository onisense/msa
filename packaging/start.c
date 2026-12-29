/* "MotorStorm Launcher.exe": starts launcher.py with the Python that lies beside it. */
#include <windows.h>
#include <wchar.h>

int WINAPI wWinMain(HINSTANCE me, HINSTANCE before, PWSTR line, int show)
{
    (void)me; (void)before; (void)line; (void)show;
    static wchar_t home[32768], cmd[32768], exe[32768];
    GetModuleFileNameW(NULL, home, 32768);
    wchar_t* const end = wcsrchr(home, L'\\');
    if (end) *end = 0;
    SetCurrentDirectoryW(home);
    SetEnvironmentVariableW(L"PYTHONNOUSERSITE", L"1");
    SetEnvironmentVariableW(L"PYTHONHOME", NULL);
    SetEnvironmentVariableW(L"PYTHONPATH", NULL);
    swprintf(exe, 32768, L"%ls\\python\\pythonw.exe", home);
    swprintf(cmd, 32768, L"\"%ls\" -X utf8 \"%ls\\launcher.py\"", exe, home);
    if (!IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE)) {
        MessageBoxW(NULL, L"This port needs a processor with AVX2 (Intel Haswell / AMD Ryzen or later).", L"MotorStorm Apocalypse", MB_ICONERROR);
        return 1;
    }
    STARTUPINFOW s = { .cb = sizeof s };
    PROCESS_INFORMATION p;
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, home, &s, &p)) {
        MessageBoxW(NULL, L"The python folder is missing. Unpack the whole archive into one folder and start the launcher there.", L"MotorStorm Apocalypse", MB_ICONERROR);
        return 1;
    }
    /* the launcher closes at once only when something is wrong with it: say so instead of doing nothing */
    if (WaitForSingleObject(p.hProcess, 4000) == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(p.hProcess, &code);
        if (code) MessageBoxW(NULL, L"The launcher could not start. Run \"python\\python.exe -X utf8 launcher.py\" in this folder to see why.", L"MotorStorm Apocalypse", MB_ICONERROR);
    }
    return 0;
}
