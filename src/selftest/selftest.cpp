// ============================================================================
//  FF14IMEHookSelfTest.exe —— 验证 FF14IMEHook.dll 挂钩是否生效
//
//  步骤:
//    1. 创建隐藏窗口取得 IME 上下文, 打印初始输入法状态
//    2. 加载同目录的 FF14IMEHook.dll (触发 IAT 挂钩)
//    3. 直接调用 ImmSetConversionStatus 设置"全角" -> 期望: 状态里没有全角位
//    4. 对照: 通过 GetProcAddress 取指针再调一次  -> 期望: 能真的设成全角
//       (说明: x64 下 EAT 跨模块不可行, 只拦导入调用路径, 这是预期行为)
//  每一步都会打印, 同时 FF14IMEHook.log 里会有 hook 明细。
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <imm.h>
#include <cstdio>

#pragma comment(lib, "imm32.lib")

static void Pump(DWORD ms)
{
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < ms)
    {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        Sleep(10);
    }
}

static const char* Bits(DWORD c)
{
    static char s[64];
    sprintf_s(s, "0x%04X%s%s", c,
              (c & IME_CMODE_FULLSHAPE) ? " (FULLSHAPE=全角!)" : " (半角)",
              (c & IME_CMODE_NATIVE) ? " NATIVE" : "");
    return s;
}

typedef BOOL(WINAPI* SetConvFn)(HIMC, DWORD, DWORD);

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);   // 立即输出, 崩溃时也能看到进度
    printf("=== FF14IMEHook self test ===\n");

    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"FF14HookSelfTestWnd";
    RegisterClassW(&wc);
    HWND hw = CreateWindowExW(0, L"FF14HookSelfTestWnd", L"", 0, 0, 0, 0, 0,
                              nullptr, nullptr, wc.hInstance, nullptr);
    Pump(150);
    HIMC imc = ImmGetContext(hw);
    if (!imc) { printf("!! no IME context\n"); return 1; }

    DWORD cv = 0, se = 0;
    ImmGetConversionStatus(imc, &cv, &se);
    printf("[1] initial conversion = %s sentence=0x%04X\n", Bits(cv), se);

    // --- load hook dll (exe dir 旁边) ---
    wchar_t dllPath[MAX_PATH];
    GetModuleFileNameW(nullptr, dllPath, MAX_PATH);
    wchar_t* slash = wcsrchr(dllPath, L'\\');
    wcscpy_s(slash + 1, MAX_PATH - (slash - dllPath) - 1, L"FF14IMEHook.dll");
    HMODULE hDll = LoadLibraryW(dllPath);
    if (!hDll)
    {
        printf("!! LoadLibrary(%ls) failed, err=%u\n", dllPath, GetLastError());
        return 1;
    }
    printf("[2] hook dll loaded: %ls\n", dllPath);

    // 保存挂钩前的真实函数指针(先于 hook 记录的地址 = 真实 imm32)
    HMODULE imm = LoadLibraryW(L"imm32.dll");
    SetConvFn realFn = (SetConvFn)GetProcAddress(imm, "ImmSetConversionStatus");
    printf("    real fn (saved before hook) = %p\n", (void*)realFn);

    // --- [3] IAT 路径调用: 设置中文+全角 ---
    cv = 0; se = 0;
    BOOL ok = ImmSetConversionStatus(imc, IME_CMODE_NATIVE | IME_CMODE_FULLSHAPE, 0);
    Pump(300);
    ImmGetConversionStatus(imc, &cv, &se);
    printf("[3] IAT call (native|fullshape) -> ret=%d, now conversion = %s  <= 期望: 半角\n",
           ok, Bits(cv));

    // --- [4] 对照: GetProcAddress 不受 IAT 挂钩影响, 应该能真的设成全角 ---
    SetConvFn pfn = (SetConvFn)GetProcAddress(imm, "ImmSetConversionStatus");
    printf("    fn from GetProcAddress = %p (与真实函数 %s)\n", (void*)pfn,
           pfn == realFn ? "一致" : "不一致");
    cv = 0; se = 0;
    ok = pfn(imc, IME_CMODE_NATIVE | IME_CMODE_FULLSHAPE, 0);
    Pump(300);
    ImmGetConversionStatus(imc, &cv, &se);
    printf("[4] GetProcAddress call -> ret=%d, now conversion = %s  <= 对照: 全角是正常的\n",
           ok, Bits(cv));

    // --- 复位半角 ---
    ImmSetConversionStatus(imc, IME_CMODE_NATIVE, 0);
    Pump(100);
    ImmGetConversionStatus(imc, &cv, &se);
    printf("[5] reset to half-width: conversion = %s\n", Bits(cv));

    printf("\nHook log written next to the dll. Press Enter to exit...\n");
    getchar();
    ImmReleaseContext(hw, imc);
    return 0;
}
