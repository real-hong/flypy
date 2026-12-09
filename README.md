# Flypy — C++23 零外部依赖小鹤双拼输入法（CentOS 7 免 sudo 兼容）

`flypy` 是一个使用现代 **C++23** 从零实现的轻量级、自包含**标准小鹤双拼（Xiaohe Shuangpin）**输入法系统。专为无 `sudo` 权限的 **CentOS 7 (`x86_64`, Linux 3.10, `glibc 2.17`, SELinux Enforcing)** 及现代 Linux 桌面与远程 SSH 服务器环境打造。

## 核心特性

1. **单一可执行文件、零第三方库依赖**：
   - 编译期与运行期均不依赖 `libX11-devel`、`ibus-devel`、`fcitx`、`freetype-devel`、`sqlite` 或 `boost`。
   - 内置 12.2 万词条（覆盖 GB2312 全部 6,763 字 + 语料 8,156 单字 + 781 ExtB 扩展汉字 + 8.8 万高频词组）、20 万条有符号 CSR 二元语法（Bigram + KenLM Unigram Backoff + 多音字异读惩罚）以及 9,800 字 `Regular` 字重 16x16 高清回退点阵字库（全部通过 `.incbin` 16 字节对齐嵌入只读数据段）。
2. **全场景免 `sudo` 双前端**：
   - **`flypy shell`（纯 SSH / 终端透明包装器）**：基于 `/dev/ptmx` 非阻塞伪终端与双向环形缓冲，预留独立底部候选状态栏（`TIOCSWINSZ rows-1` + 内联 `DECSTBM` 滚动区隔离），内置 Bracketed Paste 与突发粘贴直通保护，可在任意远程 SSH 会话的 `bash` / `vim` / `tmux` 中直接盲打中文。
   - **`flypy xim`（X11 桌面 / VNC / `ssh -X` 输入法服务）**：原生 Socket 实现 X11 核心协议与 XIM `X/` 协议，内置非零环绕数 TrueType (`.ttf`/`.ttc`) 简单/复合字形抗锯齿光栅器 + 逐码点点阵回退，非破坏式合并 `XIM_SERVERS`（与系统原有 IBus 共存），支持光标跟随、屏幕底边自动翻转、16bpp VNC `RGB565` 色深与单击 `Shift` 中英切换。
   - **`flypy query` / `flypy pipe` / `flypy repl` / `flypy doctor`**：支持汉字/全拼/双拼三向编码反查、JSON-Lines 编辑器插件管道协议与运行环境一键体检。
3. **智能整句解码与自学习**：
   - **Top-6 Bigram Beam Viterbi 解码**：精准消歧同音结构（如 `pcdekk -> 跑得快`、`zduiyici -> 再试一次`、`zojtdk -> 做决定`），支持无隔音符整词声母简拼（如 `xhup -> 小鹤双拼`、`rgvn -> 人工智能`）；
   - **上下文延续分步选词与防抖原子用户词库**：分步选词自动延续前驱词 Bigram 语境并支持 `Backspace` 无损撤销选词；用户词频与 $2 \sim 4$ 字自学习短语通过防抖 + `pending_delta` 多进程线性合并原子落盘至 `~/.local/share/flypy/user_dict.tsv`（对企业 NFS `$HOME` 友好）。

---

## 小鹤双拼键位速查表

- **翘舌声母**：`zh -> V`，`ch -> I`，`sh -> U`（其余单字母声母保持不变）
- **零声母规则**：
  - 单字母音节双击：`a -> aa`，`o -> oo`，`e -> ee`
  - 双字母音节原样：`ai, ei, ao, ou, er, an, en`（兼容 `ad, ew, ac, oz, aj, ef`）
  - 三字母音节首字母 + 韵母键：`ang -> ah`，`eng -> eg`

| 键 | 韵母 | 键 | 韵母 | 键 | 韵母 | 键 | 韵母 | 键 | 韵母 |
| :-: | :--- | :-: | :--- | :-: | :--- | :-: | :--- | :-: | :--- |
| **Q** | `iu` | **W** | `ei` | **E** | `e` | **R** | `uan/üan` | **T** | `ue/üe` |
| **Y** | `un/ün` | **U** | `u (sh)` | **I** | `i (ch)` | **O** | `o/uo` | **P** | `ie` |
| **A** | `a` | **S** | `ong/iong` | **D** | `ai` | **F** | `en` | **G** | `eng` |
| **H** | `ang` | **J** | `an` | **K** | `ing/uai` | **L** | `iang/uang` | **Z** | `ou` |
| **X** | `ia/ua` | **C** | `ao` | **V** | `ü/ui (zh)` | **B** | `in` | **N** | `iao` |
| **M** | `ian` | | | | | | | | |

---

## CentOS 7 免 `sudo` 部署与构建指南

### 方式一：构建零依赖静态便携单文件（推荐，直接 `scp` 到 CentOS 7 即用）

在现代 Linux 构建机上执行：

```bash
./scripts/build_portable_centos7.sh
```

脚本会自动产出 `dist/flypy` 与 `dist/flypy-centos7-x86_64.tar.gz`，并强制校验四道 CentOS 7 兼容门禁（零 `.so` 依赖、`NT_GNU_ABI_TAG <= 3.10.0` & `x86-64-baseline`、`PT_GNU_STACK == RW` 兼容 SELinux、零 NSS/`dlopen` 符号）。将单一文件 `dist/flypy` 拷贝到 CentOS 7 的 `~/bin/flypy` 即可直接运行。

### 方式二：在 CentOS 7 本机无 `sudo` 从源码构建

若需直接在 CentOS 7 普通用户账号下编译源码：

```bash
./scripts/bootstrap_centos7_nosudo.sh
```

该脚本会在 `$HOME/.local/flypy-toolchain` 用户目录拉起带 `sysroot_linux-64=2.17` 的 GCC 14 + CMake（若环境已有 C++23 编译器则直接使用），并以 `-static-libstdc++ -static-libgcc` 编译安装至 `~/bin/flypy`。

---

## 使用说明

### 1. 纯 SSH 远程终端模式（`flypy shell`）

```bash
~/bin/flypy shell
# 或直接包装指定程序：
~/bin/flypy shell -- vim notes.md
```

- **中英切换**：`Ctrl+Space` 或 `Ctrl+\`
- **选词与翻页**：`Space` 首选上屏，`1-5`（最高可配 `1-9`）数字选词，`-`/`=` 或 `[`/`]` 或 `PgUp`/`PgDn` 翻页，`Backspace` 优先撤销分步选词
- **临时英文**：大写字母开头（如 `CentOS7`、`C++23`、`X86-64`）进入临时英文缓冲，按 `Space` 或 `Enter` 原样上屏
- **删除误造词**：编码态下按 `Ctrl+1..9`（或 `Ctrl+Delete` 删除高亮项）

### 2. X11 桌面 / VNC / `ssh -X` 模式（`flypy xim`）

```bash
~/bin/flypy xim &
export XMODIFIERS="@im=flypy"
export GTK_IM_MODULE="xim"
export QT_IM_MODULE="xim"
gedit # 或任意 GTK / Qt / X11 应用程序
```

- 除 `Ctrl+Space` 外，X11 前端额外支持**单击 `Shift`（`< 250ms`）**切换中英文（编码态单击 `Shift` 会将已敲英文直接上屏并切至英文态）。

### 3. 编码速查、环境自检与 JSON 管道

```bash
~/bin/flypy query 小鹤双拼
~/bin/flypy query shuang
~/bin/flypy query lo
~/bin/flypy doctor
~/bin/flypy pipe
```

### 4. 用户配置文件（`~/.config/flypy/config.ini`）

```ini
page_size = 5
default_chinese_mode = true
full_width_punctuation = true
enable_abbrev = true
pty_esc_switches_to_english = false
dark_theme = true
font_pixel_size = 18
# font_path = /usr/share/fonts/wqy-microhei/wqy-microhei.ttc
```

---

## 自动化测试验证

```bash
# Debug + ASan/UBSan 全量单元与 E2E 测试（含真实 libX11 互操作与 Linux 3.10 seccomp 仿真）
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DFLYPY_ENABLE_SANITIZERS=ON
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure -V
```

---

## 详细设计文档与测试文档

- **[功能规格与系统架构设计文档 (docs/ARCHITECTURE.md)](docs/ARCHITECTURE.md)**：详述分层模块拓扑、`FLYP` v2 零拷贝二进制词典布局、Top-6 Bigram Beam Viterbi 解码公式、四态会话状态机、多进程增量合并用户词库、纯 C++23 TrueType/点阵混合光栅器、零 `libX11` 原生 XIM 协议栈、`/dev/ptmx` 底部状态栏隔离以及 CentOS 7 免 `sudo` 可移植设计。
- **[测试体系与实机验证文档 (docs/TESTING.md)](docs/TESTING.md)**：详述 5 层测试金字塔、7 大套件 25 项自动化测试用例规格、静态 ELF 四道安全门禁（零 `.so` / `ABI<=3.10` / `PT_GNU_STACK=RW` / 零 NSS）、`pre-execve` Linux 3.10 `seccomp-bpf` 系统调用仿真，以及 CentOS 7 KVM 虚拟机（SSH 终端与 X11 图形桌面）无 `sudo` 实机验收流程。
