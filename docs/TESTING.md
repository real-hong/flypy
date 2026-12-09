# Flypy 测试体系与实机验证文档

本文档详述 `flypy` 的多层级自动化测试架构、全部 **7 大测试套件 / 25 个核心测试场景** 的覆盖细节、静态二进制 CentOS 7 四道安全门禁，以及基于本地 **CentOS 7 KVM 虚拟机（无 `sudo` 普通账户 + X11 图形桌面）** 的端到端实机验证流程。

---

## 1. 测试验证金字塔

`flypy` 采用零第三方依赖的自研 C++23 测试框架（`tests/test_framework.hpp`），测试运行器启动时自动将 `XDG_CONFIG_HOME` 与 `XDG_DATA_HOME` 隔离至 `/tmp/flypy_ut_<pid>`，绝不污染宿主机真实 `$HOME`。

```mermaid
flowchart TD
    L1["L1: 核心算法与数据结构单元测试<br/>小鹤双拼 410+ 音节 · 9,500+ 汉字可达性 · Bigram Viterbi · 成对标点 · 用户词库并发合并"]
    L2["L2: UI 渲染与混合字体光栅测试<br/>9,800 字点阵非空审计 · TrueType 非零环绕/复合字形 · 越界翻转 · 16/24/32bpp 像素打包"]
    L3["L3: 多前端协议与高并发 E2E 测试<br/>真实 /dev/ptmx PTY · 128KB 双向洪峰防死锁 · MiniX11Broker + 宿主机 libX11.so.6 真实 XOpenIM"]
    L4["L4: CentOS 7 静态二进制门禁与内核仿真<br/>4 道 ELF 门禁 (零 .so / ABI<=3.10 / GNU_STACK=RW / 零 NSS) + pre-execve Linux 3.10 seccomp-bpf"]
    L5["L5: CentOS 7 KVM 虚拟机无 sudo 实机验收<br/>Kernel 3.10.0-1127.el7 + glibc 2.17 + SELinux Enforcing (SSH 终端 + X11 桌面 gedit/xterm)"]

    L1 --> L2 --> L3 --> L4 --> L5
```

---

## 2. 快速运行指南

### 2.1 Debug + ASan / UBSan 内存与未定义行为全量测试（推荐日常开发）

开启 `AddressSanitizer` 与 `UndefinedBehaviorSanitizer`（若宿主机装有 `libX11`，自动启用第 25 项真实 `libX11.so.6` 互操作测试）：

```bash
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DFLYPY_ENABLE_SANITIZERS=ON
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure -V
```

### 2.2 按套件或用例名过滤单测

`flypy_tests` 支持 `--filter=<子串>` 参数快速定位特定模块：

```bash
# 仅运行小鹤双拼键位与切分测试
./build-asan/flypy_tests --filter=Shuangpin

# 仅运行 X11 / XIM 端到端协议与真实 libX11 互操作测试
./build-asan/flypy_tests --filter=E2EXim

# 仅运行 Linux 3.10 seccomp-bpf 系统调用包络测试
./build-asan/flypy_tests --filter=CentOS7AbiSeccomp
```

### 2.3 全静态 CentOS 7 便携构建 + 四道二进制安全门禁 + 静态测试套件

一键编译 `dist/flypy`，自动审计 ELF 安全门禁并在静态二进制上跑通全部静态测试套件：

```bash
./scripts/build_portable_centos7.sh
```

---

## 3. 自动化测试套件与用例清单（7 大套件 / 25 项用例）

### 3.1 `Shuangpin` — 小鹤双拼方案与切分图测试（`tests/test_shuangpin.cpp`）

| 用例名称 | 验证内容与断言点 |
| :--- | :--- |
| `AllCanonicalSyllablesRoundTrip` | 遍历全部 410+ 标准汉语拼音音节，验证 `全拼 -> 小鹤双拼 -> 全拼集合` 100% 闭环无遗漏。 |
| `Official26KeyMnemonicMatrix` | 逐键校验官方小鹤双拼 26 键声母/韵母口诀表（`v=zh/ui/ü`、`i=ch`、`u=sh`、`k=ing/uai`、`l=iang/uang`、`s=ong/iong` 等）及声韵相容性约束。 |
| `ZeroInitialsAliasesAndLoMultiSyllable` | 验证零声母标准码（`aa/oo/ee/ai/ei/ao/ou/er/an/en/ah/eg`）、韵母键兼容别名（`ad/ew/ac/oz/aj/ef`）以及一对多双拼码 `lo -> {lo, luo}` 同时召回。 |
| `RawOffsetLatticeAndAbbreviationPacking` | 验证无隔音符长串的字节偏移 DAG 构建、隔音符 `'` 强制切分边界，以及 2~8 字声母简拼 64-bit `packed_key` 唯一性与冲突隔离。 |

### 3.2 `DictionaryAndDecoder` — 词典、二元语法解码与用户自学习测试（`tests/test_dictionary_and_decoder.cpp`）

| 用例名称 | 验证内容与断言点 |
| :--- | :--- |
| `BinaryCorruptionAndCrc32Detection` | 篡改二进制词典魔数、版本号、越界偏移或翻转任意 1 bit 载荷，断言 `SystemDictionary::load_from_memory()` 精确捕获 CRC32 / 结构错误并返回 `std::unexpected`（零崩溃）。 |
| `All9500EmbeddedCoreAndExtBHanziReachable` | 遍历嵌入式系统词库全部 **9,500+ 单字**（含 GB2312 全部 6,763 字及 CJK ExtB 4 字节 UTF-8 扩展汉字），输入其双拼码断言 100% 可在候选列表中翻页命中。 |
| `HeteronymPenaltyAndSignedBigramDisambiguation` | 验证多音字罕见读音降权（避免罕见异读字污染常用双拼首位）以及有符号 CSR Bigram + KenLM Backoff 跨词消歧。 |
| `RealSentenceCorpusAccuracyBenchmark` | 在典型易混同音短句基准集（如 `xnheulpb -> 小鹤双拼`、`xhup -> 小鹤双拼`、`pcdekk -> 跑得快`、`zduiyici -> 再试一次`、`zojtdk -> 做决定` 等）断言整句首选命中率。 |
| `PartialSelectionBigramContextAndApostropheUndo` | 验证长句分步选词向后传递已选词的 `vocab_id` Bigram 上下文，且按 `Backspace` 优先弹出 `PartialSelection` 栈无损回退选词。 |
| `UserDictProbationaryAutoLearnConcurrentDeltaMergeAndDelete` | 验证：① $2 \sim 4$ 字自动组词以 `hits=1` 试用期温和加权起步、二次确认晋升首选；② **两个独立 `UserDictionary` 实例并发修改同一磁盘文件**时，`base_hits + pending_delta` 线性合并零丢数；③ 删除词条写入墓碑 `pending_tombstones_`，并发同步绝不复活已删误造词。 |

### 3.3 `SessionAndPunct` — 会话状态机与智能标点测试（`tests/test_session_and_punct.cpp`）

| 用例名称 | 验证内容与断言点 |
| :--- | :--- |
| `OutOfPageDigitIsSafeNoOp` | 当前页仅有 $k < 5$ 个候选词时误按超出范围的数字键，断言安全忽略且不破坏当前组词缓冲。 |
| `TempEnglishHandlesDigitsHyphensAndDots` | 中文态下大写字母起手输入 `CentOS7`、`C++23`、`X86-64`、`v1.2.3`，按空格或回车完整原样提交并自动回到中文空闲态。 |
| `SmartDigitDecimalIpAndTimeVsChinesePunct` | 验证中文句末 `.` 输出 `。`，但紧跟数字输入 `3.14`、`192.168.1.1`、`12:30` 时自动切换为半角 `.` 与 `:`。 |
| `FullChinesePunctuationAndQuotePairing` | 验证全套中文标点转换及双引号 `“...”`、单引号 `‘...’` 跨词组输入的奇偶配对闭合状态机。 |
| `BracketPagingVsIdleBracketsAndModeToggles` | 验证 `[` / `]`、`-` / `=` 在组词态下作为翻页键，在空闲态下正常输出 `【】` 等标点；验证 `ToggleMode` 与 `ShiftTap` 状态切换。 |

### 3.4 `UiRenderer` — 混合字体光栅与多色深候选框渲染测试（`tests/test_ui_renderer.cpp`）

| 用例名称 | 验证内容与断言点 |
| :--- | :--- |
| `Embedded9800RegularGlyphs100PercentNonEmptyAndDetailed` | 逐一光栅化内置 `fallback_font_16.bin` 全部 **9,800 个字形**，断言 100% 非空且常用复杂汉字覆盖率满足 `Regular` 清晰笔画密度阈值。 |
| `TrueTypeNonZeroWindingCompositeAndPerCodepointFallback` | 加载真实系统 TrueType/TTC 字体，验证简单轮廓与复合字形（Composite Glyph）非零环绕抗锯齿渲染；对字体缺失码点断言无缝逐字回退至内置 16×16 点阵。 |
| `PopupGeometryFlipAndMultiDepthPixelPacking` | 验证光标位于屏幕右下角边缘时悬浮窗自动向上/向左翻转不越界；验证 32bpp `BGRX`、24bpp 及 VNC **16bpp `RGB565`** 像素位掩码打包精度。 |

### 3.5 `E2EPtyAndPipe` — 伪终端包装器与 CLI 子进程端到端测试（`tests/test_e2e_pty_and_pipe.cpp`）

| 用例名称 | 验证内容与断言点 |
| :--- | :--- |
| `JsonPipeQueryAndDoctorSubprocesses` | 真实 `fork` + `execv` 拉起 `flypy query`、`flypy doctor`、`flypy pipe` 子进程，验证 JSON-Lines 连续双拼输入、中英切换与标准退出码。 |
| `PtyChineseTypingBracketedPasteBurstPasteAndExitCode` | 分配真实外层 `/dev/ptmx` 驱动 `flypy shell`，同时验证：① 子进程可见窗口行数精准缩减为 `rows - 1`（`23 80`）；② 逐键输入 `xnheulpb ` 与 `pcdekk ` 输出精确 UTF-8；③ 中文态下发送 Bracketed Paste（`\e[200~https://...\e[201~`）与 16 字节突发粘贴块（Burst-Paste）100% 原样直通不被吃键；④ 精确透传子进程退出码（`42`）。 |
| `Bidirectional128KBFloodDeadlockFreeAndInlineDecstbmRewrite` | 向 `flypy shell` 包装的回显子进程单次灌入 **128 KB 双向高并发数据洪峰**，断言在 4 秒时限内零丢包、零死锁排空，且子进程输出的 `\e[r` 被内联重写为 `\e[1;23r`。 |

### 3.6 `E2EXim` — X11 核心协议、XIM 协议与真实 `libX11` 互操作测试（`tests/test_e2e_xim.cpp`）

测试文件内置了一个不依赖 `Xvfb` 或宿主桌面环境的轻量多客户端 X11 核心协议交换机 **`MiniX11Broker`**，覆盖三大深度端到端场景：

| 用例名称 | 验证内容与断言点 |
| :--- | :--- |
| `SshForwardingXauthorityAndDisplayParser` | 验证 `:0`、`unix:10.0`、`localhost:10.0`、`127.0.0.1:11.0` 等 `DISPLAY` 解析，以及二进制 `.Xauthority` 文件中 `FamilyLocal` / `FamilyInternet` `MIT-MAGIC-COOKIE-1` 精确提取。 |
| `IbusCoexistenceBigEndianClientNumLockCapsLockAndShiftDebounce` | 验证：① 根窗口已有 `@server=ibus` 时启动 `flypy xim` 非破坏式共存、退出时仅清理 `@server=flypy`；② **大端序（Big-Endian `'B'`）** XIM 客户端跨字节序通信与 `>20B` `PropModeAppend` 粘包连续帧解析；③ 开启 `NumLock`（`Mod2Mask`）时数字选词正常、开启 `CapsLock` 时大写直出、长按 `Shift`（`>300ms`）或 `Shift+字母` 组合键绝不误触发单击 `Shift` 切换。 |
| `LiveHostLibX11XOpenImAndXutf8LookupStringInterop` | 直接动态链接宿主机真实 **`/usr/lib64/libX11.so.6`**，调用标准 Xlib API `XSetLocaleModifiers("@im=flypy")` -> `XOpenIM` -> `XCreateIC` -> `XFilterEvent` -> `Xutf8LookupString`，驱动 `flypy xim` 完成真实双拼选词与 UTF-8 字符串上屏。 |

### 3.7 `CentOS7AbiSeccomp` — Linux 3.10 内核系统调用沙箱仿真（`tests/test_centos7_abi_seccomp.cpp`）

| 用例名称 | 验证内容与断言点 |
| :--- | :--- |
| `PreExecveLinux310SyscallEnvelopeFullWorkflow` | 在子进程调用 **`execv(flypy)` 之前**安装 `seccomp-bpf` 过滤器，对所有 `x86_64` 系统调用号 **`nr >= 314`**（即 Linux 3.10 之后新增的 `getrandom`、`rseq`、`statx`、`clone3`、`memfd_create`、`close_range`、`openat2` 等全部现代系统调用）强制返回 `ENOSYS`。在此严苛沙箱下完整跑通 `flypy doctor`、`flypy query`、`flypy pipe` 整句解码与用户词库原子落盘，证明包括静态 `glibc` 启动代码（`_start`）在内零高版本内核依赖。 |

---

## 4. 静态便携二进制四道安全门禁（`scripts/build_portable_centos7.sh`）

每次打包 `dist/flypy` 时，构建脚本都会通过 `readelf` 与 `nm` 执行以下四项硬性门禁检查，任一不通过立即中止构建：

1. **Gate 1 — 零动态库依赖**：`readelf -d` 必须输出 `no dynamic section`（不依赖任何 `.so`）。
2. **Gate 2 — 内核 ABI 与 CPU 指令集基线**：`readelf -n` 校验 `NT_GNU_ABI_TAG <= 3.10.0`，且 `x86 ISA needed` 为 `x86-64-baseline`（不含 `x86-64-v2/v3/v4` 硬性依赖）。
3. **Gate 3 — SELinux 非可执行栈**：`readelf -lW` 校验 `PT_GNU_STACK` 标志位为 `RW`（严禁 `RWE`），确保在 CentOS 7 `SELinux Enforcing` 下直接执行不被拒绝。
4. **Gate 4 — 零静态 NSS / `dlopen` 污染**：`nm` 审计最终静态符号表中不存在 `getaddrinfo`、`gethostby*`、`getpw*`、`getgr*`、`__nss_*`，且 `flypy` 编译产物不引用 `dlopen`、`iconv_open` 或 `arc4random`。

---

## 5. CentOS 7 KVM 虚拟机无 `sudo` 实机测试指南（`vm-centos7/`）

项目工作区下的 `vm-centos7/`（已加入 `.gitignore`）提供了一套免宿主机 `sudo` 的用户态 QEMU/KVM **CentOS Linux 7 (`3.10.0-1127.el7.x86_64`, `glibc 2.17`, `SELinux Enforcing`)** 完整实机测试环境，内置无任何 `sudo` 权限的普通测试账号 `testuser`（密码 `test1234`）。

### 5.1 终端模式一键自动化实机回归

```bash
# 1. 后台启动 CentOS 7 虚拟机
./vm-centos7/start-vm.sh

# 2. 以无 sudo 账户 testuser 在真实 CentOS 7 内运行 5 大项端到端验收脚本
./vm-centos7/ssh-testuser.sh "bash ~/verify_in_centos7.sh"
```

`verify_in_centos7.sh` 在虚拟机内部自动核验：
1. 操作系统版本（CentOS 7）、内核（`3.10.0`）、`glibc 2.17`、`SELinux Enforcing` 及当前用户无 `sudo` / 非 `wheel` 组身份；
2. `flypy doctor` 与 `flypy query 小鹤双拼` 在真实 CentOS 7 下的输出与路径权限；
3. `flypy pipe` 与 `flypy repl` 的双拼全码、声母简拼、整句二元语法解码、智能引号配对及 XFS 文件系统下 `user_dict.tsv` 持久化；
4. CentOS 7 原生 `/dev/ptmx` 伪终端下的 `flypy shell` 实时中文打字上屏与突发粘贴直通（Burst-Paste Passthrough）。

### 5.2 X11 图形桌面 GUI 交互测试（`flypy xim` 悬浮候选框）

```bash
# 一键弹出 QEMU GTK 图形桌面窗口（自动以无 sudo 的 testuser 进入桌面并启动 flypy xim）
./vm-centos7/open-gui.sh

# 或通过宿主机 KDE krdc 连接虚拟机 VNC 桌面 (127.0.0.1:5907)
./vm-centos7/open-gui.sh --vnc
```

进入桌面后，已自动开启 **`flypy xim --dark`**（加载文泉驿微米黑 `/usr/share/fonts/wqy-microhei/wqy-microhei.ttc`）并打开 **`gedit`**（验证 GTK3 `GTK_IM_MODULE=xim`）与 **`xterm`**（验证原生 Xlib `XMODIFIERS=@im=flypy`），直接敲击键盘即可观察光标跟随悬浮候选框与上屏效果。

测试完毕后执行优雅关机：

```bash
./vm-centos7/stop-vm.sh
```
