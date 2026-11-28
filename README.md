# FF14 IME Fix · 启动器 V3

面向 Windows x64 的《最终幻想 XIV》输入法修复工具，主要面向 Windows 自带的微软拼音。当游戏让输入法切换到全角，打出来的数字、字母或符号可能变成 `１２３ＡＢＣ！`。本项目拦截游戏进程中与全角相关的输入法操作，尽量保持 `123ABC!` 的半角状态。中文输入和候选词仍由你原来的输入法处理。

**适用范围**　启动器文件为 `FFXIVBootV3.exe`，游戏进程为 `ffxiv_dx11.exe`。V3 指启动器代际。

**玩家入口**　下载 GitHub Releases 中的 `FF14IMEFix-LauncherV3-win-x64.zip`，按压缩包里的中文《部署教程》操作。把 `FF14IMEFix.exe` 和 `FF14IMEHook.dll` 放到 `FFXIVBootV3.exe` 旁边，之后从 `FF14IMEFix.exe` 进入游戏。 [部署教程](docs/V3-Setup-Guide.txt)

本项目是第三方工具，会把一个 DLL 加载进正在运行的游戏进程。是否适合使用，以所在区服的用户协议和运营规则为准。 

## 工作原理

### 1. 全角状态从哪里来

Windows 的输入法管理器（IMM）用一个位掩码表示输入法转换模式。`IME_CMODE_FULLSHAPE`（`0x0008`）控制全角，其他位表示本地语言等选项。本项目处理的是游戏通过 `ImmSetConversionStatus` 设置这个全角位的情况。至于为什么游戏要强行设置输入法为全角, 尚不明确。 输入法如何保留或恢复转换状态取决于 Windows、具体输入法和焦点切换。 [Microsoft 的转换模式定义](https://learn.microsoft.com/en-us/windows/win32/intl/ime-conversion-mode-values) · [Windows 的 IME 状态模型](https://learn.microsoft.com/en-us/windows/win32/w8cookbook/ime-mode-model-changed-from-per-user-to-per-thread)

### 2. 启动器和游戏如何衔接

1. `FF14IMEFix.exe` 以自身目录为基准查找 `FFXIVBootV3.exe` 和 `FF14IMEHook.dll`，用 Windows 命名互斥锁维持单实例。程序以管理员权限启动，以便访问可能也在管理员权限下运行的游戏进程。
2. 启动器和游戏都未运行时，守护程序从同目录打开 V3 启动器。检测到其中任意一个已运行时，直接进入监控。高级用法 `--no-boot` 可跳过自动打开启动器，仍要求同目录存在 `FFXIVBootV3.exe`。
3. 守护循环按可执行文件名枚举 `ffxiv_dx11.exe`。每轮常规等待约 200 毫秒。新游戏进程至少稳定 400 毫秒后，守护程序请求 Windows 把同目录的 Hook DLL 加载进该进程。它检查游戏的模块列表确认 DLL 已加载，并按进程记录结果，同一 PID 最多发起 20 次加载尝试。
4. 守护程序约每秒扫描一次启动器目录和子目录中的进程，包括 `Launcher3Modules` 下运行的组件。启动器、相关进程和游戏都退出后，保持约 20 秒的等待期，期间出现新进程就取消退出计时。游戏全部退出及守护程序结束时，它会通过自身隐藏窗口尝试把可访问的输入法状态复位为半角。

实现入口位于 `wWinMain`。 [守护程序源码](src/watcher/watcher.cpp)

### 3. DLL 如何修改输入法状态

Windows 的 PE 模块通过导入地址表（IAT）保存静态导入函数的运行时地址。DLL 加载时检查游戏主模块和同目录内已加载的模块，把这些模块里指向 `imm32.dll` 的两个目标导入改为调用本项目的函数。修改发生在游戏进程的内存中。 [Microsoft 的 PE 文件格式说明](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format)

| 路径 | 处理方式 |
| --- | --- |
| 游戏调用 `ImmSetConversionStatus` | 清除转换参数里的全角位，再调用原始 Windows 函数。其他转换位和句子模式参数原样传递。 |
| 游戏调用 `ImmGetConversionStatus` | 先从原始 Windows 函数取得状态，成功时清除返回给游戏的全角位。这一步只影响返回值。 |
| 窗口状态检查 | 后台线程约每秒检查一次当前进程的顶层窗口。读到全角时，通过原始 Windows 函数尝试清除实际状态。 |

例如，转换值为 `0x0009` 时，清除 `0x0008` 得到 `0x0001`。本地语言位得到保留，因此清除全角位和关闭中文输入是两件不同的事。

IAT 的作用范围是被替换的静态导入。通过 `GetProcAddress` 动态取得的函数地址仍指向原来的实现，窗口检查负责捕捉这类调用可能留下的全角状态。窗口必须有可访问的输入法上下文，且具体输入法需要支持转换模式读写。DLL 已加载、IAT 找到了目标导入、输入法接受了状态变更，是日志里需要分别确认的三个结果。 [Hook 实现](src/hook/hook.cpp) · [Microsoft 的 IMM API 说明](https://learn.microsoft.com/en-us/windows/win32/api/imm/nf-imm-immsetconversionstatus)

## 仓库结构

```text
FF14_IME_Fix/
├── README.md
├── FF14IME_Fix.sln             Visual Studio 解决方案
├── build.bat                   构建 Release | x64
├── projects/                   三个 C++ 工程和共用构建设置
├── src/
│   ├── watcher/watcher.cpp      启动器联动、进程监控和日志
│   ├── hook/hook.cpp            输入法状态拦截和窗口检查
│   └── selftest/selftest.cpp    本地 Hook 诊断程序
├── docs/V3-Setup-Guide.txt      随发布压缩包分发的中文部署教程
└── scripts/package-release.ps1 构建并生成玩家下载的 ZIP
```

`build/` 是编译产物目录，`dist/` 是发布包目录，`local-backup/` 可存放本地旧文件。这些目录已加入 Git 忽略规则。

## 编译、诊断和发布

使用 Visual Studio 2022 或 Build Tools 2022，安装 **使用 C++ 的桌面开发**、**MSVC v143 x64/x86 生成工具**以及 **Windows 10 或 11 SDK**。可在 Visual Studio 中打开 `FF14IME_Fix.sln` 并选择 `Release | x64`，也可在仓库根目录执行以下命令。

```powershell
.\build.bat
```

产物位于 `build\Release\`。Release 使用静态 MSVC 运行库（`/MT`），这两个发布文件无需另装 Visual C++ 运行库。 [Microsoft 的运行库选项](https://learn.microsoft.com/en-us/cpp/build/reference/md-mt-ld-use-run-time-library)

在有中文输入法的 Windows 桌面上，可运行 `build\Release\FF14IMEHookSelfTest.exe` 查看 DLL 加载和输入法调用。检查同目录的 `FF14IMEHook.log`，关注 `[iat]` 行和 `0x0009->0x0001` 之类的转换记录。自测里的动态调用对照也经由已被拦截的读取函数显示状态，因此屏幕显示半角不能单独证明实际状态。实际兼容性仍需在对应的 V3 启动器和输入法上确认。

生成玩家发布包时，在仓库根目录执行以下命令。

```powershell
powershell -NoProfile -ExecutionPolicy RemoteSigned -File .\scripts\package-release.ps1
```

脚本会构建 Release、生成 `dist\FF14IMEFix-LauncherV3-win-x64.zip`，并输出 SHA-256 校验值。ZIP 内含 `FF14IMEFix.exe`、`FF14IMEHook.dll` 和 `V3-Setup-Guide.txt`。

源码提交到 GitHub 后，在对应提交上创建 Release，将 `dist` 下的 ZIP 上传为附件，并把 SHA-256 写入发布说明。玩家只需下载这个附件。 [GitHub Releases 发布步骤](https://docs.github.com/en/repositories/releasing-projects-on-github/managing-releases-in-a-repository)

## 日志与反馈

| 日志 | 用途 |
| --- | --- |
| `FF14IMEFix.log` | 修复程序启动、发现的进程、DLL 加载尝试和退出原因。 |
| `FF14IMEHook.log` | 游戏内 DLL 初始化、IAT 匹配、全角位拦截和窗口状态检查。 |

日志以 UTF-8 追加写入启动器目录。反馈时附上 Windows 版本、输入法名称、复现步骤和当次的相关日志。日志可能带有本机路径，公开前可遮去用户名及安装路径。
