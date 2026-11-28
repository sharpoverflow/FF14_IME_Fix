// ============================================================================
//  FF14IMEFix.exe —— FFXIV IME 全角问题守护程序 (静默无窗口版)
//
//  功能:
//   1. 启动时自动调起同目录的 FFXIVBootV3.exe(启动器, 若尚未运行)
//   2. 后台轮询检测游戏进程 ffxiv_dx11.exe, 发现后向其注入 FF14IMEHook.dll
//   3. hook DLL 负责把游戏设置 IME 全角的调用改成半角(见 src/hook/hook.cpp)
//   4. 持续监控"启动器家族 + 游戏"的存活:
//      - 按进程路径跟踪启动器, 包括 Launcher3Modules 子目录下的进程。
//      - 启动器与游戏都关闭后, 再等 20 秒(启动链可能有短暂空窗)才退出。
//   5. 附带: 游戏退出时尝试把输入法复位为半角(尽力而为)
//
//  模式: 静默无窗口(无控制台/无托盘/无界面), 全程后台运行;
//        日志写入同目录 FF14IMEFix.log (UTF-8), 便于排障。
//        启动器缺失等致命错误会弹一个 MessageBox 提示。
//
//  用法: 把 FF14IMEFix.exe 与 FF14IMEHook.dll 放在 FFXIVBootV3.exe 旁边双击。
//        双击时 Windows 会弹出 UAC 申请管理员权限(清单 requireAdministrator,
//        因为游戏进程可能是高完整性级别, 不提权无法注入)。
//        命令行参数 --no-boot 可禁止自动启动启动器(仅监控/注入已存在的进程)。
//        要手动结束: 任务管理器结束 FF14IMEFix.exe(平时游戏+启动器都关了
//        它会在 20 秒宽限期后自行退出)。
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <imm.h>

#include <cstdio>
#include <cstdarg>
#include <cwchar>
#include <string>
#include <vector>
#include <set>
#include <map>

#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "psapi.lib")

using std::wstring;

static const wchar_t* GAME_EXE = L"ffxiv_dx11.exe";
static const wchar_t* BOOT_EXE = L"FFXIVBootV3.exe";
static const wchar_t* HOOK_DLL = L"FF14IMEHook.dll";

static wstring g_exeDir;          // 本 exe 所在目录(约定 = 启动器目录)
static wstring g_bootPath;
static wstring g_hookDllPath;
static wstring g_hookLogPath;     // FF14IMEHook.log, 用于回显 hook 内部日志
static wstring g_logPath;         // FF14IMEFix.log, 本程序自己的日志
static SRWLOCK g_logLock = SRWLOCK_INIT;

// ---------------------------------------------------------------------------
// 日志: 追加写入 <exe目录>\FF14IMEFix.log (UTF-8); 同时发 OutputDebugString
// ---------------------------------------------------------------------------
static void Log(const wchar_t* fmt, ...)
{
    wchar_t msg[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _countof(msg), _TRUNCATE, fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[1280];
    swprintf_s(line, _countof(line), L"[%02u:%02u:%02u.%03u] %ls\r\n",
               st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);

    AcquireSRWLockExclusive(&g_logLock);
    HANDLE hf = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE)
    {
        char u8[2600];
        int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, u8, (int)sizeof(u8), nullptr, nullptr);
        if (n > 1)
        {
            DWORD w;
            WriteFile(hf, u8, (DWORD)n - 1, &w, nullptr);
        }
        CloseHandle(hf);
    }
    ReleaseSRWLockExclusive(&g_logLock);
    OutputDebugStringW(line);
}

static bool FileExistsW(const wchar_t* path)
{
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

// ---------------------------------------------------------------------------
// 隐藏窗口: 仅用于持有本进程的 IME 上下文(无窗口的话取不到 HIMC)
// ---------------------------------------------------------------------------
static HWND g_hiddenWnd = nullptr;
static const wchar_t* kHiddenCls = L"FF14IMEFixHiddenWnd";

static LRESULT CALLBACK HiddenWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return DefWindowProcW(h, m, w, l);
}

static void CreateHiddenWindow()
{
    WNDCLASSW wc = {};
    wc.lpfnWndProc = HiddenWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kHiddenCls;
    RegisterClassW(&wc);
    g_hiddenWnd = CreateWindowExW(0, kHiddenCls, L"FF14IMEFix", 0,
                                  0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
}

static void PumpHiddenMessages()
{
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

// ---------------------------------------------------------------------------
// 进程查找 (按 exe 名, 不区分大小写)
// ---------------------------------------------------------------------------
static std::vector<DWORD> FindProcessIds(const wchar_t* exeName)
{
    std::vector<DWORD> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, exeName) == 0) out.push_back(pe.th32ProcessID);
    CloseHandle(snap);
    return out;
}

// ---------------------------------------------------------------------------
// 获取进程完整路径
// ---------------------------------------------------------------------------
static wstring GetProcessPath(DWORD pid)
{
    wstring out;
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return out;
    wchar_t buf[MAX_PATH];
    DWORD n = MAX_PATH;
    if (QueryFullProcessImageNameW(hp, 0, buf, &n)) out.assign(buf, n);
    CloseHandle(hp);
    return out;
}

// ---------------------------------------------------------------------------
// 启动器家族扫描
// 可执行文件位于本程序目录或其子目录的进程都计入, 游戏本体与自身除外。
// 检测到进程时返回 true, 并给出最多 6 个进程样例。
// ---------------------------------------------------------------------------
static bool ScanLauncherFamily(const wstring& exeDir, const wstring& gameExePath,
                               std::vector<wstring>* names)
{
    bool alive = false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
    {
        if (pe.th32ProcessID == GetCurrentProcessId()) continue;       // 排除自身
        wstring p = GetProcessPath(pe.th32ProcessID);
        if (p.empty()) continue;
        if (_wcsicmp(p.c_str(), gameExePath.c_str()) == 0) continue;   // 排除游戏本体

        // 路径必须在本程序目录下(带目录边界, 不区分大小写)
        if (_wcsnicmp(p.c_str(), exeDir.c_str(), exeDir.size()) != 0) continue;
        if (p.size() > exeDir.size() && p[exeDir.size()] != L'\\') continue;
        if (p.size() == exeDir.size()) continue;

        alive = true;
        if (names && names->size() < 6)
            names->push_back(std::wstring(pe.szExeFile) + L" (" + p.substr(exeDir.size() + 1) + L")");
    }
    CloseHandle(snap);
    return alive;
}

// ---------------------------------------------------------------------------
// 判断某进程是否已加载了指定名字的 DLL(用于确认注入成功, 防止重复注入)
// ---------------------------------------------------------------------------
static bool ModuleLoadedIn(DWORD pid, const wchar_t* baseName)
{
    HANDLE hp = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!hp) return false;
    bool found = false;
    HMODULE mods[1024];
    DWORD cb = 0;
    if (EnumProcessModulesEx(hp, mods, sizeof(mods), &cb, LIST_MODULES_ALL))
    {
        int n = (int)(cb / sizeof(HMODULE));
        if (n > 1024) n = 1024;
        for (int i = 0; i < n; i++)
        {
            wchar_t buf[MAX_PATH];
            if (GetModuleBaseNameW(hp, mods[i], buf, MAX_PATH) && _wcsicmp(buf, baseName) == 0)
            { found = true; break; }
        }
    }
    CloseHandle(hp);
    return found;
}

// ---------------------------------------------------------------------------
// 注入: CreateRemoteThread + LoadLibraryW
// 返回 true 表示远程线程已正常结束(不代表 DLL 一定加载成功, 需再查模块表)
// ---------------------------------------------------------------------------
static bool InjectDll(DWORD pid, const wstring& dllPath, wstring& detail)
{
    wchar_t tmp[256];

    HANDLE hp = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                            PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                            FALSE, pid);
    if (!hp)
    {
        swprintf_s(tmp, L"OpenProcess 失败, err=%u", GetLastError());
        detail = tmp;
        return false;
    }

    SIZE_T cb = (dllPath.size() + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(hp, nullptr, cb, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem)
    {
        swprintf_s(tmp, L"VirtualAllocEx 失败, err=%u", GetLastError());
        detail = tmp;
        CloseHandle(hp);
        return false;
    }

    HANDLE ht = nullptr;
    if (WriteProcessMemory(hp, mem, dllPath.c_str(), cb, nullptr))
    {
        FARPROC fn = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
        ht = CreateRemoteThread(hp, nullptr, 0, (LPTHREAD_START_ROUTINE)fn, mem, 0, nullptr);
    }
    if (!ht)
    {
        swprintf_s(tmp, L"CreateRemoteThread 失败, err=%u", GetLastError());
        detail = tmp;
        VirtualFreeEx(hp, mem, 0, MEM_RELEASE);
        CloseHandle(hp);
        return false;
    }

    DWORD wr = WaitForSingleObject(ht, 12000);
    DWORD ec = 0;
    GetExitCodeThread(ht, &ec);
    if (wr == WAIT_OBJECT_0)
    {
        // 注意: x64 下远程线程的返回值会被截断成 32 位, 不能当作模块句柄用,
        // 只把它当作"线程已跑完"的信号; 是否成功以模块枚举结果为准。
        swprintf_s(tmp, L"远程线程已结束 (exit=0x%08X)", ec);
        detail = tmp;
        CloseHandle(ht);
        VirtualFreeEx(hp, mem, 0, MEM_RELEASE);
        CloseHandle(hp);
        return true;
    }

    // 超时: 远程线程可能仍在初始化, 内存/句柄先不释放(避免崩溃), 稍后由模块检查兜底
    swprintf_s(tmp, L"等待远程线程超时(线程仍存活), 稍后由模块检查兜底");
    detail = tmp;
    CloseHandle(ht);
    CloseHandle(hp);
    return true;
}

// ---------------------------------------------------------------------------
// 轮询等待某进程加载指定 DLL (最多 ms 毫秒)
// ---------------------------------------------------------------------------
static bool WaitModuleLoaded(DWORD pid, DWORD ms)
{
    DWORD t0 = (DWORD)GetTickCount64();
    do
    {
        if (ModuleLoadedIn(pid, HOOK_DLL)) return true;
        Sleep(80);
    } while (GetTickCount64() - t0 < ms);
    return ModuleLoadedIn(pid, HOOK_DLL);
}

// ---------------------------------------------------------------------------
// 读 hook DLL 写的日志尾部若干行, 回显到本程序日志
// ---------------------------------------------------------------------------
static void PrintHookLogTail(int maxLines)
{
    HANDLE hf = CreateFileW(g_hookLogPath.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(hf, &sz))
    {
        CloseHandle(hf);
        return;
    }
    const DWORD chunk = 64 * 1024;
    DWORD want = (DWORD)(sz.QuadPart > chunk ? chunk : sz.QuadPart);
    if (sz.QuadPart > want)
    {
        LARGE_INTEGER off;
        off.QuadPart = -(LONGLONG)want;
        SetFilePointerEx(hf, off, nullptr, FILE_END);
    }
    std::vector<char> buf(want + 1, 0);
    DWORD rd = 0;
    ReadFile(hf, buf.data(), want, &rd, nullptr);
    CloseHandle(hf);
    if (rd == 0) return;

    int wlen = MultiByteToWideChar(CP_UTF8, 0, buf.data(), (int)rd, nullptr, 0);
    if (wlen <= 0) return;
    std::vector<wchar_t> wbuf(wlen + 1);
    MultiByteToWideChar(CP_UTF8, 0, buf.data(), (int)rd, wbuf.data(), wlen);
    wstring ws(wbuf.data(), (size_t)wlen);

    // 按行拆分, 只保留最后 maxLines 行
    std::vector<wstring> lines;
    size_t p = 0;
    while (p <= ws.size())
    {
        size_t e = ws.find(L'\n', p);
        wstring ln = (e == wstring::npos) ? ws.substr(p) : ws.substr(p, e - p);
        if (!ln.empty() && ln.back() == L'\r') ln.pop_back();
        if (!ln.empty()) lines.push_back(ln);
        if (e == wstring::npos) break;
        p = e + 1;
    }
    size_t start = (lines.size() > (size_t)maxLines) ? lines.size() - maxLines : 0;
    for (size_t i = start; i < lines.size(); i++)
        Log(L"  [hook] %ls", lines[i].c_str());
}

// ---------------------------------------------------------------------------
// 尝试把输入法复位为半角(游戏退出后, 尽力清理残留的全角状态)
// ---------------------------------------------------------------------------
static void ResetImeToHalfWidth()
{
    if (!g_hiddenWnd) return;
    HIMC imc = ImmGetContext(g_hiddenWnd);
    if (!imc)
    {
        Log(L"[ime] 本进程没有输入法上下文(未启用中文输入法?), 跳过清理");
        return;
    }
    DWORD conv = 0, sent = 0;
    if (ImmGetConversionStatus(imc, &conv, &sent))
    {
        DWORD c2 = conv;
        if (conv & IME_CMODE_FULLSHAPE) c2 = conv & ~(DWORD)IME_CMODE_FULLSHAPE;
        BOOL r = ImmSetConversionStatus(imc, c2, sent);
        Log(L"[ime] 输入法 conv=0x%04X -> 0x%04X, 复位%s", conv, c2, r ? L"成功" : L"失败");
    }
    else
    {
        Log(L"[ime] 读取输入法状态失败, err=%u", GetLastError());
    }
    ImmReleaseContext(g_hiddenWnd, imc);
}

// ---------------------------------------------------------------------------
// 自动启动启动器
// ---------------------------------------------------------------------------
static bool LaunchBoot(wstring& err)
{
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);

    BOOL ok = CreateProcessW(g_bootPath.c_str(), nullptr, nullptr, nullptr, FALSE, 0,
                             nullptr, g_exeDir.c_str(), &si, &pi);
    if (ok)
    {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        Log(L"已启动启动器 %ls (pid=%lu)", BOOT_EXE, pi.dwProcessId);
        return true;
    }
    wchar_t tmp[256];
    swprintf_s(tmp, L"启动 %ls 失败, err=%u", BOOT_EXE, GetLastError());
    err = tmp;
    return false;
}

// ---------------------------------------------------------------------------
// 主流程
// ---------------------------------------------------------------------------
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR lpCmdLine, int)
{
    // 取本程序目录
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    g_exeDir = buf;
    size_t slash = g_exeDir.find_last_of(L'\\');
    if (slash != wstring::npos) g_exeDir.erase(slash);

    g_bootPath    = g_exeDir + L"\\" + BOOT_EXE;
    g_hookDllPath = g_exeDir + L"\\" + HOOK_DLL;
    g_hookLogPath = g_exeDir + L"\\FF14IMEHook.log";
    g_logPath     = g_exeDir + L"\\FF14IMEFix.log";
    wstring gameExePath = g_exeDir + L"\\game\\" + GAME_EXE;   // 游戏本体的完整路径

    // 单实例保护
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\FF14IMEFix_SingleInstance");
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS)
    {
        Log(L"另一个 FF14IMEFix 实例已在运行, 本实例退出。");
        return 1;
    }

    Log(L"===============================================================");
    Log(L"  FF14 IME Fix  (FFXIV 全角修复守护程序, 静默模式)");
    Log(L"===============================================================");
    Log(L"  exe 目录    : %ls", g_exeDir.c_str());
    Log(L"  本程序日志  : %ls", g_logPath.c_str());
    Log(L"  启动器      : %ls", BOOT_EXE);
    Log(L"  游戏进程    : %ls", GAME_EXE);
    Log(L"  退出条件    : 启动器家族(本目录下的进程)+游戏 都关闭后 20 秒退出");
    Log(L"  hook DLL    : %ls (%s)", HOOK_DLL, FileExistsW(g_hookDllPath.c_str()) ? L"存在" : L"缺失!");

    // 命令行参数: --no-boot 禁止自动启动启动器
    bool noBoot = (wcsstr(lpCmdLine, L"--no-boot") != nullptr);
    if (noBoot)
        Log(L"[参数] 已指定 --no-boot, 不自动启动启动器, 只做监控。");

    // 隐藏窗口(IME 上下文用)
    CreateHiddenWindow();

    // 先看一眼当前 IME 状态(方便对照)
    ResetImeToHalfWidth();

    if (!FileExistsW(g_bootPath.c_str()))
    {
        Log(L"[错误] 找不到启动器: %ls", g_bootPath.c_str());
        const wstring message = wstring(L"找不到 ") + BOOT_EXE +
            L"!\n请把 FF14IMEFix.exe 与 FF14IMEHook.dll 放在 " + BOOT_EXE + L" 所在目录后重新运行。";
        MessageBoxW(nullptr, message.c_str(), L"FF14 IME Fix", MB_OK | MB_ICONERROR);
        return 2;
    }

    // ---- 自动调起启动器: 启动器与游戏都没在运行时才启动 ----
    std::vector<DWORD> boot0 = FindProcessIds(BOOT_EXE);
    std::vector<DWORD> game0 = FindProcessIds(GAME_EXE);
    if (!noBoot && !boot0.empty())
    {
        Log(L"检测到 %ls 已在运行 (pid=%lu), 跳过自动启动。", BOOT_EXE, boot0[0]);
    }
    else if (!noBoot && !game0.empty())
    {
        Log(L"检测到 %ls 已在运行 (pid=%lu), 跳过自动启动启动器, 直接进入注入流程。",
            GAME_EXE, game0[0]);
    }
    else if (!noBoot)
    {
        wstring err;
        if (!LaunchBoot(err)) Log(L"[错误] %ls", err.c_str());
    }

    // ---- 主监控循环 ----
    std::set<DWORD> prevBootPids, prevGamePids;     // 上一次快照(用于边沿日志)
    std::set<DWORD> injected;                        // 已成功注入的 pid
    std::map<DWORD, std::pair<DWORD, int>> injectState; // pid -> (首次发现时刻, 尝试次数)
    bool familyPrev = false;                         // 启动器家族上一轮状态(边沿日志用)

    Log(L"开始监控: 等待游戏 %ls 出现...", GAME_EXE);

    bool gameEverSeen = false;
    while (true)
    {
        std::vector<DWORD> bootPids = FindProcessIds(BOOT_EXE);
        std::vector<DWORD> gamePids = FindProcessIds(GAME_EXE);
        std::set<DWORD> bootSet(bootPids.begin(), bootPids.end());
        std::set<DWORD> gameSet(gamePids.begin(), gamePids.end());
        DWORD now = (DWORD)GetTickCount64();

        // --- 边沿日志: 启动器 ---
        if (prevBootPids.empty() && !bootSet.empty())
            Log(L"启动器 %ls 已运行 (pid=%lu)。", BOOT_EXE, *bootSet.begin());
        else if (!prevBootPids.empty() && bootSet.empty())
            Log(L"启动器 %ls 已退出。", BOOT_EXE);

        // --- 边沿日志: 游戏进程 ---
        for (DWORD pid : gameSet)
            if (!prevGamePids.count(pid))
            {
                Log(L">>> 检测到游戏进程 %ls (pid=%lu), 准备注入 hook ...", GAME_EXE, pid);
                gameEverSeen = true;
                injectState[pid] = { now, 0 };
            }
        for (DWORD pid : prevGamePids)
            if (!gameSet.count(pid))
                Log(L"<<< 游戏进程 pid=%lu 已退出。", pid);
        if (!prevGamePids.empty() && gameSet.empty() && gameEverSeen)
        {
            Log(L"游戏进程已全部退出, 尝试清理输入法残留状态...");
            ResetImeToHalfWidth();
        }

        // --- 注入流程: 每个新游戏进程等 400ms(让进程初始化稳定)后开始尝试 ---
        for (DWORD pid : gameSet)
        {
            if (injected.count(pid)) continue;

            auto it = injectState.find(pid);
            if (it == injectState.end()) continue;
            DWORD firstSeen = it->second.first;
            int& attempts = it->second.second;

            if (now - firstSeen < 400) continue;          // 先等进程稳定
            if (attempts >= 20) continue;                  // 放弃, 只在日志里说明
            if (attempts > 0 && now - firstSeen < attempts * 1500u) continue; // 重试间隔

            // 已加载说明注入成功(可能上一次超时但其实已经加载)
            if (ModuleLoadedIn(pid, HOOK_DLL))
            {
                Log(L"[注入] pid=%lu 已加载 %ls (确认成功)。", pid, HOOK_DLL);
                injected.insert(pid);
                Sleep(400);
                PrintHookLogTail(14);
                continue;
            }

            attempts++;
            Log(L"[注入] 对 pid=%lu 发起第 %d 次注入...", pid, attempts);
            wstring detail;
            bool done = InjectDll(pid, g_hookDllPath, detail);
            Log(L"[注入] pid=%lu 第 %d 次: %ls", pid, attempts, detail.c_str());

            if (done && WaitModuleLoaded(pid, 2500))
            {
                Log(L"[注入] pid=%lu 注入成功! (模块已加载)", pid);
                injected.insert(pid);
                Sleep(500);
                PrintHookLogTail(16);   // 回显 hook 内部日志, 确认拦截生效
            }
            else if (done)
            {
                Log(L"[注入] pid=%lu 模块暂未出现, %d 秒后重试(共 20 次)。", pid, (attempts < 20) ? 1 : 0);
            }
        }

        // --- 启动器家族扫描(每 1 秒一次, 需要枚举进程完整路径, 略重) ---
        static DWORD lastFamilyScan = 0;
        static bool familyAlive = false;   // 家族扫描结果(每 1s 刷新, 其余 tick 沿用)
        if (now - lastFamilyScan >= 1000)
        {
            lastFamilyScan = now;
            std::vector<wstring> famNames;
            familyAlive = ScanLauncherFamily(g_exeDir, gameExePath, &famNames);
            if (familyAlive && !familyPrev)
            {
                wstring joined;
                for (const wstring& s : famNames)
                {
                    if (!joined.empty()) joined += L", ";
                    joined += s;
                }
                Log(L"检测到启动器进程: %ls", joined.c_str());
            }
            else if (!familyAlive && familyPrev)
            {
                Log(L"启动器进程已全部退出。");
            }
            familyPrev = familyAlive;
        }

        // --- 退出条件: 启动器家族与游戏都不在运行 ---
        // 两者都不在时先等 20 秒(启动链/退出过程可能有短暂空窗),
        // 期间任一目标进程重新出现则取消退出计时。
        const DWORD EXIT_GRACE_MS = 20000;
        static DWORD absentSince = 0;          // 0 = 尚未开始计时
        // 家族扫描未完成首次结果前不开始计时(避免启动瞬间误报倒计时)
        bool scanReady = lastFamilyScan != 0;
        if (scanReady && bootSet.empty() && !familyAlive && gameSet.empty())
        {
            if (absentSince == 0)
            {
                absentSince = now;
                Log(L"启动器与 %ls 都不在运行, %u 秒后自动退出(期间有进程出现则继续值守)。",
                    GAME_EXE, EXIT_GRACE_MS / 1000);
            }
            else if (now - absentSince >= EXIT_GRACE_MS)
            {
                Log(L"已持续 %u 秒没有启动器/游戏进程, 守护程序退出。", EXIT_GRACE_MS / 1000);
                break;
            }
        }
        else
        {
            absentSince = 0;                    // 目标进程出现, 取消退出计时
        }

        prevBootPids.swap(bootSet);
        prevGamePids.swap(gameSet);
        PumpHiddenMessages();
        Sleep(200);
    }

    ResetImeToHalfWidth();
    if (g_hiddenWnd) DestroyWindow(g_hiddenWnd);
    Log(L"FF14 IME Fix 已退出。hook 日志: %ls", g_hookLogPath.c_str());
    Sleep(300);
    return 0;
}
