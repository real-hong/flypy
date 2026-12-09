# Flypy 功能规格与系统架构设计文档

本文档详细阐述 **Flypy**（C++23 零外部依赖标准小鹤双拼输入法）的产品功能规格、分层模块架构、核心算法、二进制数据结构、前端通信协议以及面向 **CentOS 7（无 `sudo` 权限）** 的底层可移植性设计。

---

## 1. 设计目标与工程约束

| 维度 | 设计指标与约束边界 |
| :--- | :--- |
| **语言与标准** | 标准 **C++23**（`-std=c++23`，无编译器私有语法扩展），少量 GNU 汇编（`.incbin` 静态资源嵌入）。 |
| **目标运行环境** | **CentOS 7 (`x86_64`)**：Linux Kernel `3.10.0`、`glibc 2.17`、**SELinux `Enforcing`**，同时兼容所有现代 Linux 发行版（Ubuntu / Debian / Fedora / Rocky / AlmaLinux）。 |
| **权限模型** | **100% 免 `sudo` / 免 `root`**：无需安装系统级 RPM 包、无需写 `/usr` 或 `/etc`、无需后台特权守护进程，所有配置与词库均落盘于 `$HOME`（`~/.config/flypy` 与 `~/.local/share/flypy`）。 |
| **外部库依赖** | **零第三方 C/C++ 库依赖**：编译期与运行期均不依赖 `libX11`、`ibus`、`fcitx`、`freetype2`、`fontconfig`、`harfbuzz`、`sqlite3`、`zlib` 或 `boost`。 |
| **交付形态** | ① **单文件完全静态可执行程序**（`dist/flypy`，`x86-64-baseline` ISA，直接 `scp` 即用）；<br>② **CentOS 7 本机免 `sudo` 源码自举脚本**（`scripts/bootstrap_centos7_nosudo.sh`）。 |

---

## 2. 功能全景矩阵

### 2.1 多前端运行模式

`flypy` 将全部前端整合于单一可执行文件的 6 个子命令中：

1. **`flypy shell`（SSH / 终端透明 PTY 包装器）**
   - 在任意远程 SSH 终端或本地控制台中包裹 `$SHELL`（或指定命令如 `flypy shell -- vim note.md`），无需 X11 环境即可在 `bash`、`vim`、`neovim`、`tmux`、`python` 等终端程序中输入中文。
   - 支持底部独立状态栏渲染预编辑串与候选词（自动将子进程可见行数缩减为 `rows - 1` 并拦截重写 ANSI 滚动区指令），亦可通过 `--no-status-bar` 切换为静默盲打模式。
2. **`flypy xim`（原生 X11 桌面 / VNC / `ssh -X` 图形输入法服务端）**
   - 直接通过 UNIX Domain Socket 或 TCP Socket 实现 X11 核心协议与 XIM（X Input Method）协议，兼容 GTK2/GTK3（`GTK_IM_MODULE=xim`）、Qt4/Qt5/Qt6（`QT_IM_MODULE=xim`）及原生 Xlib 应用（`XMODIFIERS=@im=flypy`，如 `xterm`、Tkinter）。
   - 自带跟随光标的圆角暗色/亮色（`--dark` / `--light`）悬浮候选词窗口，自动加载系统或用户目录下的 TrueType 矢量中文字体（`.ttf` / `.ttc`），无矢量字体时无缝回退至内置点阵字库。
3. **`flypy query`（三向编码教学与反查工具）**
   - 输入**汉字或词句**（如 `flypy query 小鹤双拼`）：输出标准全拼、小鹤双拼连打码、声母简拼及逐字多音字拆解；
   - 输入**全拼**（如 `flypy query shuang`）：输出对应小鹤双拼键位及记忆口诀；
   - 输入**双拼编码**（如 `flypy query xnheulpb`）：输出整句解码与候选词列表。
4. **`flypy pipe`（JSON-Lines 进程间通信引擎）**
   - 通过 `stdin`/`stdout` 提供低延迟、行分隔的 JSON IPC 接口，便于直接作为 Vim/Neovim/Emacs/VSCode Remote 插件后端。
5. **`flypy repl`（交互式命令行调试台）**
   - 在纯标准输入输出下逐行模拟按键序列、检视分段预编辑串、候选分页与状态切换。
6. **`flypy doctor`（运行环境一键诊断）**
   - 自动检测内核版本、无 `sudo` 权限路径可写性、内置系统词库与用户词库状态、TrueType 矢量字体发现路径、`$DISPLAY` 与 `~/.Xauthority` Cookie 匹配状态。

### 2.2 输入法核心体验特性

- **完整标准小鹤双拼方案**：
  - 翘舌声母映射（`zh -> v`、`ch -> i`、`sh -> u`）与 26 键韵母矩阵完整覆盖全部 410+ 规范汉语拼音音节；
  - 零声母规则：单字母双击（`aa/oo/ee`）、双字母直打（`ai/ei/ao/ou/er/an/en`，同时兼容韵母键形式 `ad/ew/ac/oz/aj/ef`）、三字母首字母+韵母键（`ang -> ah`、`eng -> eg`）；
  - 隔音符 `'` 手动切分消歧（如区分零声母边界）。
- **整词声母简拼（2~8 字）**：
  - 无需输入隔音符即可直接输入多字词声母首键（如 `xhup -> 小鹤双拼`、`rgvn -> 人工智能`），与全码候选在同一概率空间内统一排序。
- **整句二元语法（Bigram Beam Viterbi）解码**：
  - 基于 12.2 万词条词库与 20 万条有符号二元语法转移边（含 KenLM Unigram Backoff 回退权重与多音字罕见读音惩罚），自动消歧同音句（如 `pcdekk -> 跑得快`、`zduiyici -> 再试一次`、`zojtdk -> 做决定`）。
- **上下文延续分步选词与无损回退**：
  - 长句输入中用数字键先选定前段词（如输入 `xnheulpb` 先选 `小鹤`）后，解码剩余编码 `ulpb` 时自动继承已选词 `小鹤` 的 Bigram 语境；此时按 `Backspace` 优先无损撤销上一步选词而非整串清空。
- **动态词频提升与试用期自造词（User Learning）**：
  - 用户手动选词或分步组合成 $2 \sim 4$ 字新短语后自动记入用户词典（新造词以 `hits = 1` 试用期温和权重起步，二次确认后快速升至首选）；
  - 编码态支持通过 `Ctrl+1..9` 或 `Ctrl+Delete` 一键删除误造词并写入墓碑防复活。
- **智能中英文标点与数字语境识别**：
  - 中文态下自动映射全角标点（`，。？！；：《》【】……——、￥`），并维护左右双引号 `“”` 与单引号 `‘’` 成对闭合状态；
  - 紧跟数字输入 `.`、`:`、`/` 时自动输出半角 ASCII（如 `3.14`、`192.168.1.1`、`12:30`），不打断版本号、IP 与时间输入。
- **无缝中英混输**：
  - 中文态下以**大写字母**起手（如 `CentOS7`、`C++23`、`X86_64`）自动进入 `TempEnglish` 临时英文缓冲；
  - 支持 `Ctrl+Space`、`Ctrl+\`，以及 X11 前端下的**单击 `Shift`（`< 250ms` 无组合键防抖）**快速切换中英文。

---

## 3. 整体分层架构与模块拓扑

### 3.1 系统分层架构图

```mermaid
flowchart TD
    subgraph Offline["离线与构建期数据管线 (tools/)"]
        RAW["data/lexicon.tsv (122,588 词)<br/>data/bigrams.tsv (200,000 Bigrams)"]
        DGEN["tools/dict_gen.cpp<br/>纯 C++23 词典编译器"]
        FONTBIN["data/fallback_font_16.bin<br/>9,800 字 Regular 16x16 点阵"]
        SYSDICT["flypy_sys.dict (FLYP v2)<br/>扁平 Trie + CSR Bigram + CRC32"]
        RAW --> DGEN --> SYSDICT
    end

    subgraph Embedded["只读嵌入式资源层 (src/embedded_resources.*)"]
        INCBIN[".incbin 16B 对齐 .rodata 段<br/>+ .note.GNU-stack RW 标记"]
        SYSDICT --> INCBIN
        FONTBIN --> INCBIN
    end

    subgraph Core["核心输入法引擎层 (src/core/)"]
        PLAT["platform_nosudo<br/>无 NSS 路径/主机解析 · CRC32 · 时钟"]
        UTF8["utf8<br/>严格 UTF-8 编解码与码点计数"]
        SP["shuangpin<br/>26x26 键位矩阵 · 音节切分 Lattice"]
        DICT["dictionary<br/>零拷贝 SystemDictionary<br/>防抖原子合并 UserDictionary"]
        DEC["decoder<br/>Top-6 Bigram Beam Viterbi 解码"]
        PUNCT["punctuation<br/>成对引号状态机 · 数字小数点自适应"]
        CFG["config<br/>~/.config/flypy/config.ini 解析"]
        SESS["ime_session<br/>四态输入状态机 · 分步选词栈"]
    end

    subgraph UI["图形字库与渲染层 (src/ui/)"]
        FE["font_engine<br/>TrueType/TTC 非零环绕抗锯齿光栅器<br/>+ 逐码点 16x16 点阵回退"]
        CR["candidate_renderer<br/>圆角候选窗排版 · 边缘翻转<br/>16/24/32bpp ZPixmap 像素打包"]
        FE --> CR
    end

    subgraph Frontends["多模态前端层 (src/frontend/)"]
        XIMW["xim/x11_wire<br/>原生 Socket X11 核心协议 & Xauthority"]
        XIMP["xim/xim_protocol<br/>XIM X/ 帧编解码 (LE/BE 自适应)"]
        XIMS["xim/xim_server<br/>XIM 服务端 · IBus 共存 · 悬浮窗管理"]
        PTY["pty/pty_shell<br/>/dev/ptmx 伪终端 · 双向缓冲<br/>DECSTBM 底部状态栏 · 粘贴直通保护"]
        CLI["cli/cli_runner<br/>query · pipe (JSON-Lines) · repl · doctor"]
        XIMW --> XIMS
        XIMP --> XIMS
    end

    INCBIN --> DICT
    INCBIN --> FE
    PLAT --> DICT
    PLAT --> XIMW
    UTF8 --> DEC
    UTF8 --> FE
    SP --> DICT
    SP --> DEC
    DICT --> DEC
    DEC --> SESS
    PUNCT --> SESS
    CFG --> SESS
    SESS --> XIMS
    CR --> XIMS
    SESS --> PTY
    SESS --> CLI
```

### 3.2 代码目录与核心文件职责

| 模块路径 | 核心职责说明 |
| :--- | :--- |
| `src/main.cpp` | 统一 CLI 入口、参数解析、嵌入式词典/字库初始化及子命令分发。 |
| `src/embedded_resources.{S,hpp,cpp}` | 通过 `.incbin` 将 `flypy_sys.dict` 与 `fallback_font_16.bin` 以 16 字节对齐嵌入 `.rodata`，显式声明非可执行栈段。 |
| `src/core/platform_nosudo.{hpp,cpp}` | 对齐安全的大小端读写模板（`read_le`/`read_be`）、IEEE 802.3 CRC32、无 NSS 的 `$HOME`/`/etc/passwd` 与 `/etc/hosts` 解析器。 |
| `src/core/utf8.{hpp,cpp}` | 零异常 UTF-8 码点流式解码、编码、校验与字符切片工具。 |
| `src/core/shuangpin.{hpp,cpp}` | 标准小鹤双拼表、全拼<->双拼双向转换、无隔音符有向无环切分图（Syllable Lattice）构建、64 位声母简拼键打包。 |
| `src/core/dictionary.{hpp,cpp}` | `FLYP` v2 零拷贝只读系统词典（内存视图 / `mmap`）与支持多进程增量合并、墓碑防复活的 `UserDictionary`。 |
| `src/core/decoder.{hpp,cpp}` | Top-6 Bigram Beam Viterbi 整句解码、全跨度精确词/简拼词统一排序、前缀联想补全及三向编码解释器。 |
| `src/core/punctuation.{hpp,cpp}` | 中文全角标点映射、成对单双引号翻转状态机及数字上下文半角符号直通。 |
| `src/core/config.{hpp,cpp}` | 用户态 `config.ini` 轻量解析器（页大小、主题、字号、默认中英态、简拼开关等）。 |
| `src/core/ime_session.{hpp,cpp}` | 与前端解耦的纯函数式按键处理状态机（`process_key(KeyEvent) -> ProcessResult`）。 |
| `src/ui/font_engine.{hpp,cpp}` | 纯 C++23 TrueType (`.ttf`/`.ttc`) 轮廓解析与 4× 超采样抗锯齿光栅器 + 内置 `FF16` 点阵逐字回退与字形缓存。 |
| `src/ui/candidate_renderer.{hpp,cpp}` | 悬浮候选框几何测量、屏幕越界自动翻转、RGBA 软件合成及 X11 多色深（`RGB565`/`BGRX8888` 等）像素重打包。 |
| `src/frontend/xim/x11_wire.{hpp,cpp}` | 零 `libX11` 的 X11 Core Wire 客户端（握手、`.Xauthority` 解析、Atom/Property/Selection/Window/GC/`PutImage`、KeySym 映射）。 |
| `src/frontend/xim/xim_protocol.{hpp,cpp}` | XIM 协议帧读写器及 `XIM_CONNECT`、`XIM_OPEN`、`XIM_QUERY_EXTENSION`、`XIM_CREATE_IC`、`XIM_FORWARD_EVENT`、`XIM_COMMIT` 消息构造。 |
| `src/frontend/xim/xim_server.{hpp,cpp}` | XIM 事件循环、`XIM_SERVERS` 非破坏式注册、256KB `PropModeAppend` 大包传输、单击 `Shift` 检测及悬浮窗渲染生命周期。 |
| `src/frontend/pty/pty_shell.{hpp,cpp}` | 免 `libutil` 的 `/dev/ptmx` 伪终端包装器、非阻塞双向缓冲、内联 `DECSTBM` 状态栏保护、Bracketed/Burst 粘贴直通检测。 |
| `src/frontend/cli/cli_runner.{hpp,cpp}` | `query`、`pipe`（JSON-Lines）、`repl`、`doctor` 四个命令前端实现。 |
| `tools/dict_gen.cpp` | 构建期纯 C++23 词典编译器：由 `data/lexicon.tsv` 与 `data/bigrams.tsv` 生成紧凑二进制 `flypy_sys.dict`。 |
| `tools/extract_offline_data.py` | 离线语料提取脚本（仅开发维护词表时使用，构建 `flypy` 时无需 Python）。 |

---

## 4. 核心引擎设计详解

### 4.1 小鹤双拼编码与音节切分图（`shuangpin`）

1. **音节体系与编译期查表**：
   - 所有规范无调拼音音节分配紧凑 `SyllableId`（`uint16_t`）；
   - 双拼 2 键组合 $(c_1, c_2) \in [a..z]^2$ 存在合法一对多映射（例如小鹤双拼中 `l + o` 同时对应 `lo` 与 `luo`；`k` 同时承载 `ing` 与 `uai`，通过声母相容性消歧，如 `d+k -> ding`、`g+k -> guai`、`k+k -> kuai`）。
2. **原始字节偏移切分图（Raw-Offset Syllable Lattice）**：
   - 用户连续输入无隔音符编码串 $S[0..N)$ 时，切分器在每个字节位置 $i \in [0, N)$ 生成所有合法有向边 $i \to j$：
     - **标准 2 键双拼边**（$j = i + 2$）：产出 1~2 个候选 `SyllableId`；
     - **显式隔音符边**（当 $S[j] = \text{'}$ 时吃掉隔音符并强制在此处断开音节）；
     - **末尾单键声母前缀边**（$j = N = i + 1$）：用于奇数长度输入时的实时候选预览（如仅敲入 `x` 或 `xnh` 时即时展示以该声母延续的高频词）。
3. **64 位声母简拼键（Packed Abbreviation Key）**：
   - 对长度 $K \in [2, 8]$ 的纯声母键序列（包括 `v -> zh`、`i -> ch`、`u -> sh`），按每字符 5 bit 打包为唯一 `uint64_t` 整数键，支持在有序简拼索引表上进行 $O(\log M)$ 二分检索。

### 4.2 零拷贝二进制词典格式 `FLYP` v2（`dictionary`）

构建期 `flypy_dict_gen` 将明文 TSV 编译为单一连续只读二进制映像 `flypy_sys.dict`，其头部 `BinaryDictHeader` 固定 80 字节（16 字节对齐）：

```text
+-----------------------------------------------------------------------+
| BinaryDictHeader (80 Bytes, Magic = "FLYP" 0x50594C46, Version = 2)   |
|   word_count (122,588) | vocab_count (115,386) | payload_crc32        |
|   10 x Section Byte Offsets                                           |
+-----------------------------------------------------------------------+
| 1. BinaryWordRecord[word_count] (20 Bytes each)                       |
|    utf8_offset | syl_offset | vocab_id | log10_prob_centi (int16)     |
|    backoff_centi (int16) | utf8_len | syl_len | flags                 |
+-----------------------------------------------------------------------+
| 2. Flat Syllable Trie:                                                |
|    - BinaryTrieNode[trie_node_count] (16B: edge_begin/end, word_b/e)  |
|    - BinaryTrieEdge[trie_edge_count] (8B: sorted syllable_id -> node) |
|    - WordId[trie_word_id_count]      (4B: sorted descending by prob)  |
+-----------------------------------------------------------------------+
| 3. Sorted Initial Abbreviation Index:                                 |
|    - BinaryAbbrevEntry[abbrev_count] (16B: packed_key, word_id, score)|
+-----------------------------------------------------------------------+
| 4. Reverse UTF-8 Index (sorted WordId[] by UTF-8 lexical order)       |
+-----------------------------------------------------------------------+
| 5. CSR Signed Bigram Graph:                                           |
|    - uint32_t bigram_row_offsets[vocab_count + 1]                     |
|    - BigramEdge[bigram_edge_count] (sorted target_vocab_id, int16 Δ)  |
+-----------------------------------------------------------------------+
| 6. SyllableId Pool (uint16_t[]) & Contiguous UTF-8 String Pool        |
+-----------------------------------------------------------------------+
```

- **零拷贝与对齐安全**：运行时 `SystemDictionary::load_from_memory()` 直接引用 `.rodata` 段切片（零堆内存分配、毫秒内完成 CRC32 校验），所有字段访问通过 `std::memcpy` 封装的 `read_le<T>()` 读取，在 `UBSan` 与严格对齐架构下零未定义行为。
- **有符号量化压缩**：一元对数概率 $\log_{10} P(w)$、KenLM 回退权重 $\beta(w)$ 与二元转移增量 $\Delta(w_{i-1}, w_i)$ 均以 $0.01$（centi-log10）为单位量化为有符号 `int16_t`，兼顾紧凑体积（总静态二进制 strip 后仅 ~10.6 MB）与解码精度。

### 4.3 Top-6 Bigram Beam Viterbi 解码器（`decoder`）

给定未消费的双拼子串 $S[\text{cursor}..N)$ 及上文语境 $(w_{\text{prev}}, \beta_{\text{prev}})$：

1. **词网格（Word Lattice）构建**：
   - 从每个起点 $i$ 出发沿音节切分图同步游走 `SystemDictionary` 的扁平 Trie（最多跨度 `kMaxSpanSyllables = 8` 个音节），收集匹配的词条并融合 `UserDictionary` 中的精确匹配与自学习词。
2. **有符号 Bigram + KenLM Backoff 转移打分**：
   - 从前驱词 $u$ 转移到当前词 $v$ 的路径增量得分为：
     $$\text{StepScore}(u \to v) = \log_{10} P(v) + \text{UserBoost}(v) + \begin{cases} \Delta(u, v), & \text{若 CSR 表中存在边 } (u, v) \\ \beta(u), & \text{否则采用 KenLM 回退权重} \end{cases}$$
   - 对非首选罕见多音字读音（离线提取阶段已施加异读降权）自然抑制同音误召回（如避免罕见异读字压过常用词）。
3. **Beam Viterbi 动态规划（`kBeamWidth = 6`）**：
   - 在每个字节终点 $j \in [1, M]$ 维护按 `(last_vocab_id)` 去重后的前 6 条最优局部路径，在保证微秒级延迟（单次按键解码 `< 0.3 ms`）的同时保留全局最优整句组合。
4. **多粒度候选组装策略**：
   - **首位**：Viterbi 最优整句候选（当整句覆盖全部输入且优于单段碎片词时置顶）；
   - **全跨度池（`full_span_pool`）**：覆盖完整输入的精确词（`ExactWord`）与整词声母简拼（`AbbrevWord`）按真实对数概率统一排序（确保 `xhup -> 小鹤双拼` 排在零散单字拼合路径之前）；
   - **前缀补全与分段短词**：长编码下的前缀联想词（`PrefixWord`）以及用于分步选词的首段高频词与全部可达单字（覆盖 9,500+ 核心与 ExtB 汉字，按频序翻页可达，绝不截断单字集）。

### 4.4 输入会话状态机（`ime_session`）

```mermaid
stateDiagram-v2
    [*] --> IdleChinese : default_chinese_mode = true
    [*] --> DirectEnglish : default_chinese_mode = false

    IdleChinese --> Composing : 小写字母 a..z
    IdleChinese --> TempEnglish : 大写字母 A..Z
    IdleChinese --> IdleChinese : 中文标点映射 / 数字自适应标点
    IdleChinese --> DirectEnglish : Ctrl+Space / Ctrl+\ / ShiftTap

    Composing --> Composing : a..z / ' / 翻页(- = PgUp PgDn) / 分步选词 / Backspace撤销选词
    Composing --> IdleChinese : Space / 1..9 选完末段 / Enter(原文上屏) / Esc(清空)
    Composing --> DirectEnglish : ShiftTap(提交原始英文并切英文态) / Ctrl+Space

    TempEnglish --> TempEnglish : 任意可打印 ASCII / Backspace(非空)
    TempEnglish --> IdleChinese : Space / Enter(原样上屏) / Esc / Backspace(删空)

    DirectEnglish --> IdleChinese : Ctrl+Space / Ctrl+\ / ShiftTap
```

### 4.5 多进程安全的用户自学习词库（`UserDictionary`）

针对用户在多个 SSH 会话或同时开启 `flypy xim` 与 `flypy shell` 的并发场景，`UserDictionary` 拒绝粗暴的全量覆盖写：
- **增量计数器分离**：每条记录维护 `base_hits`（上次从磁盘同步的基准次数）与 `pending_delta`（当前进程未落盘的净增量）；
- **合并刷新（Read-Modify-Atomic-Swap）**：`flush()` 时先检查磁盘文件 `(mtime, size)`，若其它进程已更新词库则先重读最新磁盘基准，再线性叠加本进程的 `pending_delta` 与删除墓碑 `pending_tombstones_`，最后写入同目录 `.tmp.<pid>` 并执行 `rename()` 原子替换（兼容无 `flock` 的企业级 NFS `$HOME`）；
- **3 秒防抖落盘**：高频打字期间仅标记内存 `dirty_`，由事件循环空闲超时（`flush_if_due(now, 3000ms)`）或会话正常退出统一刷盘，零磁盘卡顿。

---

## 5. 前端与 UI 渲染子系统设计

### 5.1 纯 C++23 字体引擎与悬浮候选窗渲染器（`src/ui/`）

1. **双层混合字体引擎（`FontEngine`）**：
   - **主路径（TrueType `.ttf` / `.ttc` 矢量轮廓）**：直接 `mmap` 字体文件，解析 SFNT 目录与 TTC Collection Header，支持 `cmap` Format 4（BMP）与 Format 12（含 CJK ExtB 全平面），递归展开 `glyf` 简单字形与带 $2\times 2$ 仿射矩阵的复合字形（Composite Glyphs），将二次贝塞尔曲线自适应细分为线段后通过**非零环绕数规则（Non-Zero Winding Rule）**进行 4× 垂直×水平超采样抗锯齿光栅化；自动探测 `$FLYPY_FONT`、`~/.local/share/fonts` 及 CentOS 7 常见中文字体（`wqy-microhei.ttc`、`wqy-zenhei.ttc`、`NotoSansCJK`、`DroidSansFallback` 等）。
   - **兜底路径（内置 `FF16` 16×16 点阵包）**：当无系统矢量字体、或某一生僻码点在当前 `.ttf` 中缺字（`glyph_id == 0`）时，**逐码点**无缝回退至嵌入式 9,800 字 `Regular` 字重点阵并按当前字号双线性/最近邻缩放，确保任何极简服务器环境下绝不出现豆腐块（`□`）。
2. **多色深悬浮窗渲染器（`CandidateRenderer`）**：
   - 双行紧凑排版：第一行渲染已选前缀 + 带下划线高亮的音节切分预编辑串 + 页码指示 `[1/4]`；第二行横向渲染 `1.候选词` 标签（首选圆角高亮底色，用户自学习词附加角标提示）；
   - **屏幕边界自适应翻转**：当光标靠近屏幕底部或右边缘时，自动将弹窗翻转至光标上方并向左收敛，防止候选框被屏幕裁切；
   - **动态 X11 Visual 像素打包**：根据根窗口 `X11PixelFormatSpec`（`red_mask`/`green_mask`/`blue_mask`/`bits_per_pixel`/`image_byte_order`）动态将内部 32-bit RGBA 画布打包为 32bpp `BGRX`、24bpp 紧凑字节流或 VNC 常见的 **16bpp `RGB565`** `ZPixmap`。

### 5.2 零 `libX11` 原生 X11 Wire & XIM 服务端（`src/frontend/xim/`）

```mermaid
sequenceDiagram
    participant App as X11 应用 (gedit / xterm / Qt)
    participant XSrv as Xorg Server (:0 / ssh -X)
    participant Fly as flypy xim (Userspace)

    Fly->>XSrv: Connect UNIX/TCP + MIT-MAGIC-COOKIE-1 (.Xauthority)
    Fly->>XSrv: GrabServer -> 读取并合并根窗口 XIM_SERVERS (+ @server=flypy) -> UngrabServer
    App->>XSrv: SelectionRequest (LOCALE / TRANSPORT = "@transport=X/")
    XSrv->>Fly: SelectionRequest Event
    Fly->>XSrv: ChangeProperty + SendEvent(SelectionNotify)
    App->>Fly: ClientMessage (_XIM_XCONNECT)
    App->>Fly: XIM_CONNECT / XIM_OPEN / XIM_CREATE_IC (XNSpotLocation)
    loop 每次按键交互
        App->>Fly: XIM_FORWARD_EVENT (XKeyEvent, 含 >20B PropModeAppend 大包)
        Fly->>Fly: KeyCode->KeySym (剔除 NumLock) -> ImeSession::process_key()
        alt 处于组词态且有候选更新
            Fly->>XSrv: ConfigureWindow + PutImage(ZPixmap 悬浮候选框)
            Fly->>App: XIM_SYNC_REPLY (吞掉原始按键)
        else 选词/空格提交中文
            Fly->>XSrv: UnmapWindow (隐藏候选框)
            Fly->>App: XIM_COMMIT (UTF-8 / COMPOUND_TEXT) + XIM_SYNC_REPLY
        else 未拦截按键 (方向键/快捷键/英文态)
            Fly->>App: XIM_FORWARD_EVENT (原样回传按键) + XIM_SYNC_REPLY
        end
    end
```

关键工程细节：
- **与系统 IBus / Fcitx 和平共存**：启动时在 `GrabServer` 保护下读取根窗口原有的 `XIM_SERVERS` Atom 数组，验证存活 owner 后将 `@server=flypy` **合并追加**而非覆盖，退出时仅移除自身 Atom。
- **`ssh -X` / `ssh -Y` 转发透明兼容**：完整解析 `DISPLAY`（`:0`、`unix:10.0`、`localhost:10.0`、`host:0`）与二进制 `~/.Xauthority` 记录（同时匹配 `FamilyLocal` `uname.nodename` 与 `FamilyInternet` `127.0.0.1`/`::1`）。
- **`PropModeAppend` 粘包防丢帧**：客户端连续快速发送超过 20 字节的 XIM 属性帧时，`Xorg` 会将多帧追加到同一窗口属性中；`xim_server` 单次读取上限达 256 KB 并按 XIM 帧头长度循环切片消费，杜绝高速打字丢键。

### 5.3 免 `sudo` 终端 PTY 透明包装器（`src/frontend/pty/`）

1. **Linux 3.10 原生 `/dev/ptmx` 分配**：直接打开 `/dev/ptmx`，通过 `ioctl(TIOCSPTLCK, 0)` 解锁与 `ioctl(TIOCGPTN)` 获取 `/dev/pts/<N>` 路径，不依赖 `libutil.so` 也不使用 Linux 4.13 才引入的 `TIOCGPTPEER`。
2. **无死锁双向非阻塞缓冲**：主事件循环仅使用单线程 `poll()`，维护 `to_child_buf_` 与 `to_stdout_buf_` 两个用户态弹性队列，按 `POLLOUT` 按需排空，即使在 `cat` 粘贴 128 KB 突发洪峰下也绝不发生父子双向管道写满死锁。
3. **底部独立候选栏与内联 `DECSTBM` 重写**：
   - 向子进程汇报 `TIOCSWINSZ.ws_row = real_rows - 1`，将最后一行 `real_rows` 保留给 `[鹤|中]` 状态与候选词栏；
   - 流式 ANSI CSI 解析器实时扫描子进程（如 `vim`、`less`、`top`）输出的滚动区重置指令 `\e[r` 或越界 `\e[top;botr` 以及清屏 `\e[2J`，将其**内联改写**为 `\e[1;(real_rows-1)r`，并在每次刷新状态栏时使用 `DECSC`/`DECRC`（`\e7` / `\e8`）保存恢复子进程光标。
4. **粘贴防误触双保险**：
   - 识别标准 Bracketed Paste（`\e[200~ ... \e[201~`），期间所有字符原样直通子进程；
   - 在 `IdleChinese` 空闲态下，若单次 `read()` 收到 `> 1` 字节的可打印 ASCII 突发块（未开启 Bracketed Paste 的旧终端右键粘贴 URL/命令），自动判定为粘贴流并原样透传，绝不误吞为双拼按键。

### 5.4 `flypy pipe` JSON-Lines IPC 协议

外部编辑器插件启动 `flypy pipe` 子进程后，每向 `stdin` 写入一行 JSON 指令，`stdout` 立即刷新一行 JSON 状态响应：

- **请求示例**：
  ```json
  {"op":"keys","keys":"xnheulpb "}
  {"op":"key","key":"Backspace"}
  {"op":"toggle"}
  {"op":"reset"}
  {"op":"quit"}
  ```
- **响应格式**：
  ```json
  {"ok":true,"handled":true,"mode":"zh","committed":"小鹤双拼","preedit":"","page":0,"total_pages":0,"candidates":[]}
  ```

---

## 6. CentOS 7 免 `sudo` 可移植性与安全合规设计

在现代高版本 GCC/glibc 构建机上编译 `-static` 二进制放到 CentOS 7（`Linux 3.10.0` + `glibc 2.17` + `SELinux Enforcing`）运行，通常存在四大致命陷阱，`flypy` 针对每一项均做了体系化根治：

1. **根治静态 `glibc` 的 NSS `dlopen` 崩溃陷阱**：
   - 若静态链接了 `getpwuid`、`getaddrinfo` 或 `gethostbyname`，高版本 `libc.a` 运行时仍会尝试 `dlopen("/lib64/libnss_files.so.2")`，加载 CentOS 7 的 `glibc 2.17` `.so` 立即导致 ABI 冲突段错误（`SIGSEGV`）。
   - `platform_nosudo.cpp` 实现了纯文件态 `$HOME` / `/etc/passwd` 解析与 `/etc/hosts` + IPv4/IPv6 字面量解析，并在构建脚本中通过 `nm` 强制断言最终二进制**零 NSS 符号**。
2. **严守 Linux 3.10 系统调用包络**：
   - 不调用 `getrandom`（Linux 3.17+）、`memfd_create`（3.17+）、`statx`（4.11+）、`TIOCGPTPEER`（4.13+）或 `arc4random`；并且通过基于 `seccomp-bpf` 的 `execve` 前系统调用沙箱在自动化测试中强制拦截验证。
3. **严守 `x86-64-baseline` 指令集基线**：
   - 静态构建强制指定 `-march=x86-64 -mtune=generic`，`readelf -n` 验证 `x86 ISA needed: x86-64-baseline`，可在任何支持 64 位的老至 Xeon Nehalem / Sandy Bridge 服务器与云主机虚拟机上运行。
4. **严守 SELinux `Enforcing` 非可执行栈约束**：
   - 手写汇编 `src/embedded_resources.S` 末尾显式包含 `.section .note.GNU-stack,"",@progbits`，确保最终 ELF 的 `PT_GNU_STACK` 权限为 `RW`（绝不退化为 `RWE`），避免在 CentOS 7 `SELinux Enforcing`（`allow_execstack=off`）下启动时报 `Permission denied`。
