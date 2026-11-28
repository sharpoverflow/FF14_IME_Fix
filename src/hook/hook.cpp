// ============================================================================
//  FF14IMEHook.dll —— 注入到 ffxiv_dx11.exe, 拦截 IME 全角设置
//
//  原理:
//   游戏(以及许多日式游戏)在运行时会调用 imm32!ImmSetConversionStatus
//   把输入法设置成全角模式, 该状态会被输入法"记住", 传染到其它程序/explorer。
//  本 DLL 在游戏进程内做 IAT 挂钩, 把 fdwConversion 里的"全角"位
//  (IME_CMODE_FULLSHAPE = 0x8) 剥离后再放行:
//
//    1. IAT 挂钩 —— 把"主程序模块及其同目录模块"导入表里的
//                   imm32!ImmSetConversionStatus / ImmGetConversionStatus
//                   指向本 DLL 的替代函数(游戏自己静态导入了 imm32,
//                   它的全角调用全部经由这条路径, 见侦察结论)。
//    注: 不做 EAT(导出表)挂钩 —— x64 下导出项是 32 位 RVA, 无法指向
//        数十 GB 之外的 DLL, 硬改会导致 GetProcAddress 返回坏地址(实测崩溃)。
//
//  另附一个 watchdog 线程: 每 1 秒检查本进程所有顶层窗口的输入法状态,
//  若发现全角(可能是走了其它未拦截的通道)则立即复位为半角(兜底)。
//
//  日志写入与 DLL 同目录的 FF14IMEHook.log (UTF-8)。
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <imm.h>

#include <cstdio>
#include <cstdarg>
#include <cwchar>
#include <cstring>
#include <string>

#pragma comment(lib, "imm32.lib")   // watchdog 线程直接使用 Imm* API

// ============================================================================
//  日志: 追加写入 <dll目录>\FF14IMEHook.log, UTF-8 编码
// ============================================================================
static wchar_t g_logPath[MAX_PATH];
static SRWLOCK g_logLock = SRWLOCK_INIT;

static void HookLog(const wchar_t* fmt, ...)
{
    wchar_t msg[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _countof(msg), _TRUNCATE, fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[1280];
    swprintf_s(line, _countof(line), L"[%02u-%02u %02u:%02u:%02u.%03u] %ls\r\n",
               st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);

    char u8[2600];
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, u8, (int)sizeof(u8), nullptr, nullptr);
    if (n <= 1) return;

    AcquireSRWLockExclusive(&g_logLock);
    HANDLE hf = CreateFileW(g_logPath, FILE_APPEND_DATA,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE)
    {
        DWORD w;
        WriteFile(hf, u8, (DWORD)n - 1, &w, nullptr);
        CloseHandle(hf);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

// ============================================================================
//  挂钩表
// ============================================================================
typedef BOOL(WINAPI* ImmSetConversionStatusFn)(HIMC, DWORD, DWORD);
typedef BOOL(WINAPI* ImmGetConversionStatusFn)(HIMC, LPDWORD, LPDWORD);

static ImmSetConversionStatusFn g_realSet = nullptr;
static ImmGetConversionStatusFn g_realGet = nullptr;

static volatile LONG g_setCalls = 0;
static volatile LONG g_strippedSet = 0;
static volatile LONG g_getCalls = 0;
static volatile LONG g_strippedGet = 0;

// --- 替代 ImmSetConversionStatus: 剥离全角位 ---
static BOOL WINAPI Hook_ImmSetConversionStatus(HIMC hIMC, DWORD fdwConversion, DWORD fdwSentence)
{
    DWORD conv = fdwConversion;
    bool strip = (fdwConversion & IME_CMODE_FULLSHAPE) != 0;
    if (strip)
        conv = fdwConversion & ~(DWORD)IME_CMODE_FULLSHAPE;   // 0x8 = 全角位

    BOOL r = g_realSet ? g_realSet(hIMC, conv, fdwSentence) : FALSE;

    LONG n = InterlockedIncrement(&g_setCalls);
    if (strip) InterlockedIncrement(&g_strippedSet);

    HookLog(L"[hook] ImmSetConversionStatus(hIMC=%p, conv=0x%04X->0x%04X%s, sent=0x%04X) 结果=%d | 累计%ld次 已剥离%ld次",
            hIMC, fdwConversion, conv, strip ? L" <== 全角被剥离" : L"", fdwSentence,
            (int)r, n, g_strippedSet);
    return r;
}

// --- 替代 ImmGetConversionStatus: 若读到全角也顺手清掉 ---
static BOOL WINAPI Hook_ImmGetConversionStatus(HIMC hIMC, LPDWORD lpdwConversion, LPDWORD lpdwSentence)
{
    BOOL r = g_realGet ? g_realGet(hIMC, lpdwConversion, lpdwSentence) : FALSE;
    if (r && lpdwConversion && (*lpdwConversion & IME_CMODE_FULLSHAPE))
    {
        *lpdwConversion &= ~(DWORD)IME_CMODE_FULLSHAPE;
        InterlockedIncrement(&g_strippedGet);
        LONG n = InterlockedIncrement(&g_getCalls);
        HookLog(L"[hook] ImmGetConversionStatus 读到全角, 已改为半角返回 | 累计%ld次", n);
    }
    return r;
}

struct HookSlot
{
    const char* name;
    void* fn;
};

static const HookSlot kHooks[] = {
    { "ImmSetConversionStatus", (void*)&Hook_ImmSetConversionStatus },
    { "ImmGetConversionStatus", (void*)&Hook_ImmGetConversionStatus },
};

// ============================================================================
//  IAT 挂钩: 扫描一个模块的导入表, 把 imm32 的两个函数替换成我们的
//  返回: 替换掉的 thunk 数量
// ============================================================================
static int PatchModuleImports(HMODULE hMod)
{
    if (!hMod) return 0;
    BYTE* base = (BYTE*)hMod;

    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;

    DWORD impRva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!impRva) return 0;

    int patched = 0;
    IMAGE_IMPORT_DESCRIPTOR* desc = (IMAGE_IMPORT_DESCRIPTOR*)(base + impRva);
    for (; desc->Name != 0; desc++)
    {
        const char* dllName = (const char*)(base + desc->Name);
        if (_stricmp(dllName, "imm32.dll") != 0) continue;

        DWORD ofRva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
        IMAGE_THUNK_DATA64* oft = (IMAGE_THUNK_DATA64*)(base + ofRva);
        IMAGE_THUNK_DATA64* ft = (IMAGE_THUNK_DATA64*)(base + desc->FirstThunk);

        for (int i = 0; i < 4096; i++)
        {
            ULONGLONG va = oft[i].u1.AddressOfData;
            if (!va) break;
            if (va & IMAGE_ORDINAL_FLAG64) continue;          // 按序号导入, 跳过

            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + (DWORD)va);
            for (const HookSlot& h : kHooks)
            {
                if (strcmp(h.name, (const char*)ibn->Name) != 0) continue;

                ULONGLONG* slot = &ft[i].u1.Function;
                DWORD oldProt;
                VirtualProtect(slot, sizeof(ULONGLONG), PAGE_READWRITE, &oldProt);
                *slot = (ULONGLONG)(ULONG_PTR)h.fn;
                VirtualProtect(slot, sizeof(ULONGLONG), oldProt, &oldProt);
                patched++;
                break;
            }
        }
    }
    return patched;
}

// ============================================================================
//  说明: 不做 EAT(导出表)挂钩。x64 下导出表项是 32 位 RVA, 只能表达 imm32
//  基址 ±2GB 内的地址, 而我们的 DLL 与 imm32.dll 往往相隔数十 GB, 改写后
//  GetProcAddress 会返回错误地址导致崩溃(实测已踩坑)。
//  本游戏是直接静态导入 imm32(见侦察日志), IAT 挂钩已完整覆盖其调用路径。
//
//  watchdog 线程: 每 1 秒检查本进程窗口的输入法状态, 发现全角立即复位
//  (兜底: 万一还有别的通道把状态改成全角, 也能在 1 秒内纠正)
// ============================================================================
static volatile LONG g_watchEvents = 0;

static BOOL CALLBACK EnumWndProc(HWND hwnd, LPARAM lp)
{
    DWORD pid = (DWORD)lp;
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid != pid) return TRUE;

    // ImmGetContext 等不在挂钩表里, 可以直接调; 转换状态读写走真实指针(避免递归)
    HIMC imc = ImmGetContext(hwnd);
    if (!imc) return TRUE;

    DWORD conv = 0, sent = 0;
    if (g_realGet && g_realGet(imc, &conv, &sent) && (conv & IME_CMODE_FULLSHAPE))
    {
        DWORD conv2 = conv & ~(DWORD)IME_CMODE_FULLSHAPE;
        BOOL r = g_realSet ? g_realSet(imc, conv2, sent) : FALSE;
        LONG ev = InterlockedIncrement(&g_watchEvents);
        HookLog(L"[watch] 窗口 %p 处于全角(0x%04X), 已复位为 0x%04X (%s, 累计%ld次)",
                hwnd, conv, conv2, r ? L"成功" : L"失败", ev);
    }
    ImmReleaseContext(hwnd, imc);
    return TRUE;
}

static volatile bool g_stopWatch = false;

static DWORD WINAPI WatchThread(LPVOID)
{
    DWORD pid = GetCurrentProcessId();
    while (!g_stopWatch)
    {
        Sleep(1000);
        EnumWindows(EnumWndProc, (LPARAM)pid);
    }
    return 0;
}

// ============================================================================
//  DllMain
// ============================================================================
static bool g_attachedOnce = false;

BOOL APIENTRY DllMain(HMODULE hDll, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        if (g_attachedOnce) return TRUE;   // 重复加载去重
        g_attachedOnce = true;

        // 日志路径 = dll 所在目录
        GetModuleFileNameW(hDll, g_logPath, MAX_PATH);
        wchar_t* p = wcsrchr(g_logPath, L'\\');
        if (p) p[1] = 0;
        wcscat_s(g_logPath, L"FF14IMEHook.log");

        wchar_t procPath[MAX_PATH] = { 0 };
        GetModuleFileNameW(nullptr, procPath, MAX_PATH);

        HookLog(L"==============================================================");
        HookLog(L" FF14IMEHook 注入完成: pid=%lu", GetCurrentProcessId());
        HookLog(L" 进程: %ls", procPath);

        // 确保 imm32.dll 已加载并取得真实函数地址(必须在 EAT 挂钩之前!)
        HMODULE imm = GetModuleHandleW(L"imm32.dll");
        if (!imm) imm = LoadLibraryW(L"imm32.dll");
        if (!imm)
        {
            HookLog(L"!! 无法加载 imm32.dll, err=%u, 挂钩失败", GetLastError());
            return TRUE;
        }
        g_realSet = (ImmSetConversionStatusFn)GetProcAddress(imm, "ImmSetConversionStatus");
        g_realGet = (ImmGetConversionStatusFn)GetProcAddress(imm, "ImmGetConversionStatus");
        HookLog(L" imm32.dll=%p | 真实 ImmSetConversionStatus=%p | 真实 ImmGetConversionStatus=%p",
                (void*)imm, (void*)g_realSet, (void*)g_realGet);

        // 1) IAT 挂钩: 只挂钩"主程序模块 + 与主程序同目录的模块"。
        //    (ffxiv_dx11.exe 自身就静态导入了 imm32, 全角调用全部从它发出;
        //     不碰 MSCTF.dll 等系统模块, 避免干扰系统组件。)
        wchar_t mainExe[MAX_PATH];
        GetModuleFileNameW(nullptr, mainExe, MAX_PATH);
        wchar_t* slash = wcsrchr(mainExe, L'\\');
        if (slash) *slash = 0;                      // mainExe = 主程序所在目录

        int modCount = 0, skippedSys = 0, thunkCount = 0;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32,
                                               GetCurrentProcessId());
        if (snap != INVALID_HANDLE_VALUE)
        {
            MODULEENTRY32W me;
            me.dwSize = sizeof(me);
            for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me))
            {
                modCount++;
                bool isMain = (me.hModule == GetModuleHandleW(nullptr));
                wchar_t dir[MAX_PATH];
                wcscpy_s(dir, me.szExePath);
                wchar_t* d = wcsrchr(dir, L'\\');
                if (d) *d = 0;
                if (!isMain && _wcsicmp(dir, mainExe) != 0)
                {
                    skippedSys++;
                    continue;
                }
                int n = PatchModuleImports(me.hModule);
                if (n > 0)
                {
                    thunkCount += n;
                    HookLog(L" [iat] %ls : 已替换 %d 个 imm32 导入", me.szModule, n);
                }
            }
            CloseHandle(snap);
        }
        HookLog(L" IAT 汇总: 共 %d 个模块, 钩挂 %d 个, 跳过系统/无关模块 %d 个, 替换 %d 个导入指向",
                modCount, modCount - skippedSys, skippedSys, thunkCount);

        // 2) watchdog 兜底线程
        CreateThread(nullptr, 0, WatchThread, nullptr, 0, nullptr);
        HookLog(L" watchdog 已启动。之后游戏每次调用 ImmSetConversionStatus 都会被记录。");
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        g_stopWatch = true;
        if (g_attachedOnce)
            HookLog(L"== 卸载 / 进程退出 ==");
    }
    return TRUE;
}
