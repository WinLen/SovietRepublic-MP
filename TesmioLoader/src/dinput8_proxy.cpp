// SPDX-License-Identifier: GPL-3.0-only
// dinput8.dll proxy auto-loader for Workers & Resources: Soviet Republic.
//
// When placed alongside SOVIET64.exe, Windows loads this DLL automatically
// when the player clicks "Play" in Steam (via C3DDLL64.dll -> DINPUT8.dll).
// Before the engine initializes DirectX / DirectInput, it locates and loads
// tesmioloader.dll (preferring the subscribed Steam Workshop folder
// steamapps\workshop\content\784150\3823543010 if present, or local
// TesmioLoader\build\tesmioloader.dll), so no external .bat or launcher is
// ever needed to play Co-op!

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>
#include <cstdio>
#include <cstring>

typedef HRESULT (WINAPI *Fn_DirectInput8Create)(
    HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID* ppvOut, LPUNKNOWN punkOuter);
typedef HRESULT (WINAPI *Fn_CreateDXGIFactory1)(REFIID riid, void** ppFactory);

static HMODULE g_realDinput8 = nullptr;
static Fn_DirectInput8Create g_origDirectInput8Create = nullptr;
static Fn_CreateDXGIFactory1 g_origCreateDXGIFactory1 = nullptr;
static volatile LONG g_loaderInitialized = 0;

static bool FileExistsA(const char* path)
{
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES) && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static bool IsUnderSteamAppsCommon(const char* gameDir)
{
    if (!gameDir || !gameDir[0]) return false;
    char norm[MAX_PATH] = {};
    size_t j = 0;
    for (size_t i = 0; gameDir[i] && j + 1 < sizeof(norm); ++i, ++j) {
        char c = gameDir[i];
        if (c == '/') c = '\\';
        else if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
        norm[j] = c;
    }
    norm[j] = '\0';
    return strstr(norm, "\\steamapps\\common\\") != nullptr;
}

static void AppendCandidateDirUnique(char candidates[][MAX_PATH], int maxCandidates,
                                     int* ioCount, const char* dir)
{
    if (!dir || !dir[0] || !ioCount || *ioCount >= maxCandidates) return;
    char fullDir[MAX_PATH] = {};
    const char* cmpDir = GetFullPathNameA(dir, MAX_PATH, fullDir, nullptr) ? fullDir : dir;
    for (int i = 0; i < *ioCount; ++i) {
        char existingFull[MAX_PATH] = {};
        const char* cmpExisting = GetFullPathNameA(candidates[i], MAX_PATH, existingFull, nullptr)
            ? existingFull : candidates[i];
        if (_stricmp(cmpDir, cmpExisting) == 0) return;
    }
    strncpy_s(candidates[*ioCount], MAX_PATH, cmpDir, _TRUNCATE);
    ++(*ioCount);
}

static bool IsSoviet64Process()
{
    char exePath[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exePath, MAX_PATH)) return false;
    const char* base = strrchr(exePath, '\\');
    base = base ? (base + 1) : exePath;
    return _stricmp(base, "SOVIET64.exe") == 0;
}

static void BootLogf(const char* gameDir, bool rotate, const char* fmt, ...)
{
    char logPath[MAX_PATH] = {};
    _snprintf_s(logPath, sizeof(logPath), _TRUNCATE, "%s\\RepublicMP_Diagnostics.log", gameDir);
    if (rotate) {
        char prevPath[MAX_PATH] = {};
        _snprintf_s(prevPath, sizeof(prevPath), _TRUNCATE, "%s\\RepublicMP_Diagnostics.prev.log", gameDir);
        CopyFileA(logPath, prevPath, FALSE);
        DeleteFileA(logPath);
    }
    HANDLE h = CreateFileA(logPath, FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    char body[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[2300];
    int n = _snprintf_s(line, sizeof(line), _TRUNCATE,
                        "[%04d-%02d-%02d %02d:%02d:%02d.%03d] [TID:%05lu] [BOOT   ] %s\r\n",
                        st.wYear, st.wMonth, st.wDay,
                        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                        (unsigned long)GetCurrentThreadId(), body);
    if (n > 0) {
        DWORD written = 0;
        WriteFile(h, line, (DWORD)n, &written, nullptr);
        FlushFileBuffers(h);
    }
    CloseHandle(h);
}

static void EnsureLoaderIni(const char* buildDir, const char* exePath)
{
    char iniPath[MAX_PATH] = {};
    _snprintf_s(iniPath, sizeof(iniPath), _TRUNCATE, "%s\\tesmioloader.ini", buildDir);
    WritePrivateProfileStringA("tesmioloader", "version", "b0.3.6", iniPath);
    WritePrivateProfileStringA("tesmioloader", "game_exe", exePath, iniPath);
    WritePrivateProfileStringA("tesmioloader", "plugins", "1", iniPath);
    WritePrivateProfileStringA("tesmioloader", "vfs", "0", iniPath);
    WritePrivateProfileStringA("tesmioloader", "save_manifest", "0", iniPath);
    WritePrivateProfileStringA("tesmioloader", "version_check", "1", iniPath);
    WritePrivateProfileStringA("tesmioloader", "menu_patch", "1", iniPath);
    WritePrivateProfileStringA("tesmioloader", "menu_tag", "RepublicMP Co-op", iniPath);
    WritePrivateProfileStringA("plugins", "RepublicMP", "1", iniPath);
}

static void EnsureTesmioLoaderLoaded()
{
    if (!IsSoviet64Process())
        return;

    if (InterlockedCompareExchange(&g_loaderInitialized, 1, 0) != 0)
        return;

    // If launched via tesmiolauncher.exe, tesmioloader.dll is already in memory.
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    char gameDir[MAX_PATH] = {};
    strncpy_s(gameDir, exePath, _TRUNCATE);
    if (char* slash = strrchr(gameDir, '\\')) *slash = '\0';

    if (GetModuleHandleA("tesmioloader.dll") || GetModuleHandleA("RepublicMP.dll")) {
        BootLogf(gameDir, false, "dinput8.dll: tesmioloader.dll/RepublicMP.dll already in memory (launched via tesmiolauncher)");
        return;
    }

    BootLogf(gameDir, true, "dinput8.dll: Direct Steam launch detected for %s", exePath);

    char candidateBuildDirs[10][MAX_PATH] = {};
    int numCandidates = 0;

    char envLoaderDir[MAX_PATH] = {};
    DWORD envLen = GetEnvironmentVariableA("REPUBLICMP_LOADER_DIR", envLoaderDir, MAX_PATH);
    if (envLen > 0 && envLen < MAX_PATH) {
        AppendCandidateDirUnique(candidateBuildDirs, 10, &numCandidates, envLoaderDir);
    }

    char preferLocalEnv[16] = {};
    const bool forceLocalFirst =
        (GetEnvironmentVariableA("REPUBLICMP_PREFER_LOCAL_LOADER", preferLocalEnv, sizeof(preferLocalEnv)) > 0 &&
         preferLocalEnv[0] == '1');

    char localFlatLoader[MAX_PATH] = {}, localFlatRmp[MAX_PATH] = {};
    _snprintf_s(localFlatLoader, sizeof(localFlatLoader), _TRUNCATE, "%s\\tesmioloader.dll", gameDir);
    _snprintf_s(localFlatRmp, sizeof(localFlatRmp), _TRUNCATE, "%s\\plugins\\RepublicMP.dll", gameDir);
    const bool hasCompleteFlatTestbed = FileExistsA(localFlatLoader) && FileExistsA(localFlatRmp);

    // In isolated non-SteamApps testbeds (e.g. local\test-host & local\test-client) that carry both
    // tesmioloader.dll and plugins\RepublicMP.dll, prefer the testbed's own binaries even when
    // ..\..\workshop\content\784150 is junctioned for third-party Workshop asset resolution.
    if (forceLocalFirst || (hasCompleteFlatTestbed && !IsUnderSteamAppsCommon(gameDir))) {
        char localBuildDir[MAX_PATH] = {};
        _snprintf_s(localBuildDir, sizeof(localBuildDir), _TRUNCATE, "%s\\TesmioLoader\\build", gameDir);
        char localBuildRmp[MAX_PATH] = {};
        _snprintf_s(localBuildRmp, sizeof(localBuildRmp), _TRUNCATE, "%s\\plugins\\RepublicMP.dll", localBuildDir);
        if (FileExistsA(localBuildRmp)) {
            AppendCandidateDirUnique(candidateBuildDirs, 10, &numCandidates, localBuildDir);
        }
        AppendCandidateDirUnique(candidateBuildDirs, 10, &numCandidates, gameDir);
    }

    // 1. Primary public Steam Workshop item 3823543010 (steamapps\workshop\content\784150\3823543010\TesmioLoader\build)
    {
        char wsPrimary[MAX_PATH] = {};
        _snprintf_s(wsPrimary, sizeof(wsPrimary), _TRUNCATE,
                    "%s\\..\\..\\workshop\\content\\784150\\3823543010\\TesmioLoader\\build", gameDir);
        AppendCandidateDirUnique(candidateBuildDirs, 10, &numCandidates, wsPrimary);
    }

    // 2. Friends-Only mirror Steam Workshop item 3834234182
    {
        char wsMirror[MAX_PATH] = {};
        _snprintf_s(wsMirror, sizeof(wsMirror), _TRUNCATE,
                    "%s\\..\\..\\workshop\\content\\784150\\3834234182\\TesmioLoader\\build", gameDir);
        AppendCandidateDirUnique(candidateBuildDirs, 10, &numCandidates, wsMirror);
    }

    // 3. Local TesmioLoader\build inside game directory
    {
        char localBuild[MAX_PATH] = {};
        _snprintf_s(localBuild, sizeof(localBuild), _TRUNCATE, "%s\\TesmioLoader\\build", gameDir);
        AppendCandidateDirUnique(candidateBuildDirs, 10, &numCandidates, localBuild);
    }

    // 4. Game root directory itself (only if plugins\RepublicMP.dll is present, so a legacy
    //    foreign tesmioloader.dll without RepublicMP is not mistaken for a RepublicMP build)
    if (hasCompleteFlatTestbed) {
        AppendCandidateDirUnique(candidateBuildDirs, 10, &numCandidates, gameDir);
    }

    // Also scan any other folder inside workshop\content\784150\*
    char wsWildcard[MAX_PATH] = {};
    _snprintf_s(wsWildcard, sizeof(wsWildcard), _TRUNCATE, "%s\\..\\..\\workshop\\content\\784150\\*", gameDir);
    WIN32_FIND_DATAA fd = {};
    HANDLE hFind = FindFirstFileA(wsWildcard, &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != '.') {
                char extraWs[MAX_PATH] = {};
                _snprintf_s(extraWs, sizeof(extraWs), _TRUNCATE,
                            "%s\\..\\..\\workshop\\content\\784150\\%s\\TesmioLoader\\build\\tesmioloader.dll",
                            gameDir, fd.cFileName);
                if (FileExistsA(extraWs)) {
                    char extraDir[MAX_PATH] = {};
                    _snprintf_s(extraDir, sizeof(extraDir), _TRUNCATE,
                                "%s\\..\\..\\workshop\\content\\784150\\%s\\TesmioLoader\\build",
                                gameDir, fd.cFileName);
                    AppendCandidateDirUnique(candidateBuildDirs, 10, &numCandidates, extraDir);
                }
            }
        } while (FindNextFileA(hFind, &fd));
        FindClose(hFind);
    }

    // Final fallback: bare gameDir if nothing else matched
    AppendCandidateDirUnique(candidateBuildDirs, 10, &numCandidates, gameDir);

    for (int i = 0; i < numCandidates; ++i) {
        char dllPath[MAX_PATH] = {};
        _snprintf_s(dllPath, sizeof(dllPath), _TRUNCATE, "%s\\tesmioloader.dll", candidateBuildDirs[i]);
        BootLogf(gameDir, false, "dinput8.dll: Checking candidate [%d]: %s (exists=%d)",
                 i, dllPath, (int)FileExistsA(dllPath));
        if (FileExistsA(dllPath)) {
            // Auto-sync custom sidebar icons (mp_icon_*.png) from the mod root into gameDir\media_soviet\editor
            char iconWild[MAX_PATH] = {};
            _snprintf_s(iconWild, sizeof(iconWild), _TRUNCATE,
                        "%s\\..\\..\\media_soviet\\editor\\mp_icon_*.png", candidateBuildDirs[i]);
            WIN32_FIND_DATAA ifd = {};
            HANDLE hIcon = FindFirstFileA(iconWild, &ifd);
            if (hIcon != INVALID_HANDLE_VALUE) {
                do {
                    if (!(ifd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                        char srcIcon[MAX_PATH] = {}, dstIcon[MAX_PATH] = {};
                        _snprintf_s(srcIcon, sizeof(srcIcon), _TRUNCATE,
                                    "%s\\..\\..\\media_soviet\\editor\\%s", candidateBuildDirs[i], ifd.cFileName);
                        _snprintf_s(dstIcon, sizeof(dstIcon), _TRUNCATE,
                                    "%s\\media_soviet\\editor\\%s", gameDir, ifd.cFileName);
                        CopyFileA(srcIcon, dstIcon, FALSE);
                    }
                } while (FindNextFileA(hIcon, &ifd));
                FindClose(hIcon);
            }

            EnsureLoaderIni(candidateBuildDirs[i], exePath);
            HMODULE hForeign = GetModuleHandleA("multiplayer.dll");
            if (hForeign) {
                char foreignPath[MAX_PATH] = {};
                GetModuleFileNameA(hForeign, foreignPath, MAX_PATH);
                BootLogf(gameDir, false, "dinput8.dll: WARN conflicting multiplayer.dll already loaded at %p (%s)",
                         (void*)hForeign, foreignPath[0] ? foreignPath : "?");
            }
            BootLogf(gameDir, false, "dinput8.dll: Loading %s (preloaded_conflict=%d)",
                     dllPath, hForeign ? 1 : 0);
            HMODULE hLoaded = LoadLibraryA(dllPath);
            if (!hLoaded) {
                BootLogf(gameDir, false, "dinput8.dll: LoadLibraryA(%s) failed (err=%lu)",
                         dllPath, (unsigned long)GetLastError());
            }
            break;
        }
    }
}

static HRESULT WINAPI HookedCreateDXGIFactory1(REFIID riid, void** ppFactory)
{
    EnsureTesmioLoaderLoaded();
    return g_origCreateDXGIFactory1(riid, ppFactory);
}

static void PatchIatCreateDXGI(HMODULE mod)
{
    if (!mod) return;
    BYTE* base = (BYTE*)mod;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir->VirtualAddress) return;

    IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir->VirtualAddress);
    for (; imp->Name; imp++) {
        if (_stricmp((const char*)(base + imp->Name), "dxgi.dll") != 0) continue;
        DWORD nameRva = imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk;
        IMAGE_THUNK_DATA* oft = (IMAGE_THUNK_DATA*)(base + nameRva);
        IMAGE_THUNK_DATA* ft  = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; oft->u1.AddressOfData; oft++, ft++) {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + oft->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, "CreateDXGIFactory1") == 0) {
                DWORD prot = 0;
                if (VirtualProtect(&ft->u1.Function, sizeof(void*), PAGE_READWRITE, &prot)) {
                    if (!g_origCreateDXGIFactory1)
                        g_origCreateDXGIFactory1 = (Fn_CreateDXGIFactory1)ft->u1.Function;
                    ft->u1.Function = (ULONG_PTR)HookedCreateDXGIFactory1;
                    VirtualProtect(&ft->u1.Function, sizeof(void*), prot, &prot);
                }
                return;
            }
        }
    }
}

extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(
    HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID* ppvOut, LPUNKNOWN punkOuter)
{
    EnsureTesmioLoaderLoaded();

    if (!g_realDinput8) {
        char sysDir[MAX_PATH] = {};
        GetSystemDirectoryA(sysDir, MAX_PATH);
        char realPath[MAX_PATH] = {};
        _snprintf_s(realPath, sizeof(realPath), _TRUNCATE, "%s\\dinput8.dll", sysDir);
        g_realDinput8 = LoadLibraryA(realPath);
        if (g_realDinput8) {
            g_origDirectInput8Create = (Fn_DirectInput8Create)GetProcAddress(g_realDinput8, "DirectInput8Create");
        }
    }
    if (!g_origDirectInput8Create) return E_FAIL;
    return g_origDirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID)
{
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        if (IsSoviet64Process()) {
            PatchIatCreateDXGI(GetModuleHandleA(nullptr));
            PatchIatCreateDXGI(GetModuleHandleA("C3DDLL64.dll"));
        }
    }
    return TRUE;
}
