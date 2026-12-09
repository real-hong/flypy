---
description: Project build, testing, C++23 coding standards, and CentOS 7 no-sudo ABI/portability rules for Flypy.
---

# AGENTS.md — Flypy Workspace Rules

`flypy` is a zero-dependency **C++23** standard Xiaohe Shuangpin (`小鹤双拼`) input method with native X11 XIM (`flypy xim`), SSH/terminal PTY (`flypy shell`), and CLI/JSON-IPC (`query`, `pipe`, `repl`, `doctor`) frontends. Every change must remain compatible with **unprivileged (no-`sudo`) CentOS 7 (`x86_64`, Linux `3.10.0`, `glibc 2.17`, `SELinux Enforcing`)** as well as modern Linux distributions.

---

## 1. Non-Negotiable Portability & Architecture Red Lines

1. **Zero External Runtime/Build Library Dependencies**:
   - Never add third-party libraries (`libX11`, `xcb`, `ibus`, `fcitx`, `freetype`, `fontconfig`, `harfbuzz`, `sqlite`, `zlib`, `boost`, `libutil`) to `flypy_core`, `flypy_dict_gen`, or `flypy`.
   - Host `libX11` is allowed **only** in `flypy_tests` guarded by `#ifdef FLYPY_HAS_HOST_LIBX11` when `NOT FLYPY_BUILD_STATIC`.
2. **Zero Static `glibc` NSS / `dlopen` Symbols**:
   - Never call `getpwuid`, `getpwnam`, `getgrgid`, `getgrnam`, `initgroups`, `getaddrinfo`, `gethostbyname`, `dlopen`, `iconv_open`, or `arc4random` in `src/` or `tools/`. Static `glibc` NSS calls `dlopen("libnss_*.so")` at runtime and crashes with `SIGSEGV` against CentOS 7's `glibc 2.17`.
   - Always use `get_home_dir()`, `get_xdg_config_dir()`, `get_xdg_data_dir()`, and `resolve_host_nosudo()` from `src/core/platform_nosudo.hpp`.
3. **Strict Linux 3.10 Kernel Syscall Envelope**:
   - Never use post-Linux-3.10 syscalls (`x86_64` syscall `nr >= 314`, including `getrandom`, `memfd_create`, `statx`, `TIOCGPTPEER`, `clone3`, `openat2`, `close_range`, `faccessat2`).
   - Allocate pseudo-terminals exclusively through `allocate_pty_nosudo()` (`/dev/ptmx` + `TIOCSPTLCK` + `TIOCGPTN`).
4. **SELinux `Enforcing` & Baseline x86-64 ISA**:
   - Every `.S` assembly source (`src/embedded_resources.S`) **must** end with `.section .note.GNU-stack,"",@progbits` so `PT_GNU_STACK` stays `RW` (never `RWE`).
   - Static portable builds must compile with `-march=x86-64 -mtune=generic` (`x86-64-baseline`, no mandatory AVX/SSE4.2).
5. **100% Userspace Operation (No `sudo`)**:
   - Runtime writes belong strictly under `$XDG_CONFIG_HOME/flypy` (`~/.config/flypy`) and `$XDG_DATA_HOME/flypy` (`~/.local/share/flypy`). Tests must isolate writes under `/tmp`.

---

## 2. Build, Test & Verification Commands

### Daily Development (Debug + ASan + UBSan) — Run After Every C++ Change
```bash
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DFLYPY_ENABLE_SANITIZERS=ON
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure -V
```

### Filtered Unit / E2E Test Execution
`flypy_tests` uses a custom zero-dependency test runner supporting `--filter=<substring>`:
```bash
./build-asan/flypy_tests --filter=Shuangpin
./build-asan/flypy_tests --filter=DictionaryAndDecoder
./build-asan/flypy_tests --filter=SessionAndPunct
./build-asan/flypy_tests --filter=UiRenderer
./build-asan/flypy_tests --filter=E2EPtyAndPipe
./build-asan/flypy_tests --filter=E2EXim
./build-asan/flypy_tests --filter=CentOS7AbiSeccomp
```

### Portable CentOS 7 Static Binary & 4 Binary Safety Gates
Run whenever modifying `CMakeLists.txt`, `src/embedded_resources.*`, `src/core/platform_nosudo.*`, syscall usage, or packaging:
```bash
./scripts/build_portable_centos7.sh
```
This builds `dist/flypy` and `dist/flypy-centos7-x86_64.tar.gz`, runs the static test suite (including pre-`execve` Linux 3.10 `seccomp-bpf` enforcement), and enforces all 4 ELF safety gates:
- **Gate 1**: `readelf -d` reports `no dynamic section`.
- **Gate 2**: `readelf -n` reports `NT_GNU_ABI_TAG <= 3.10.0` and `x86 ISA needed: x86-64-baseline`.
- **Gate 3**: `readelf -lW` reports `GNU_STACK` as `RW` (not `RWE`).
- **Gate 4**: `nm` confirms zero NSS symbols in `flypy` and zero `dlopen`/`iconv_open`/`arc4random` references in `flypy` objects.

### CentOS 7 Native No-Sudo Bootstrap & Data Pipeline
- Native CentOS 7 source build without root: `./scripts/bootstrap_centos7_nosudo.sh` (uses `-DFLYPY_STATIC_LIBSTDCPP=ON`).
- Modifying `data/lexicon.tsv` or `data/bigrams.tsv` automatically triggers `flypy_dict_gen` (`FLYP` v2 binary compilation) and re-assembles `src/embedded_resources.S`. Only run `python3 tools/extract_offline_data.py` when regenerating raw TSV lexicons or `data/fallback_font_16.bin`.

---

## 3. Repository Layout & Critical Invariants

- `src/core/`: Frontend-agnostic engine (`platform_nosudo`, `utf8`, `shuangpin`, `dictionary`, `decoder`, `punctuation`, `config`, `ime_session`). Must never depend on X11 or PTY headers.
- `src/ui/`: `font_engine` (TrueType/TTC non-zero winding 4x supersampled rasterizer + per-codepoint 16x16 `FF16` fallback) and `candidate_renderer` (screen-edge flip + 16/24/32bpp `ZPixmap` packing).
- `src/frontend/xim/`: Raw socket X11 Core Wire (`x11_wire`), XIM `X/` framing (`xim_protocol`, both little- and big-endian clients), and `xim_server`.
  - **Invariant**: Always merge `@server=flypy` into root `XIM_SERVERS` under `GrabServer` (never overwrite existing `@server=ibus`), and read up to 256 KB per `GetProperty` so `PropModeAppend` bursts never drop frames.
- `src/frontend/pty/`: `pty_shell` transparent terminal wrapper.
  - **Invariant**: Keep `master_fd` and `outer_in_fd` non-blocking with `to_child_buf_` / `to_stdout_buf_` queues (deadlock-free under 128 KB floods), clamp child `DECSTBM` (`\x1b[r`) to `1..(real_rows - 1)` when status bar is active, and preserve Bracketed Paste + idle single-read Burst-Paste passthrough.
- `src/frontend/cli/`: `cli_runner` (`query`, `pipe` JSON-Lines IPC, `repl`, `doctor`).
- `UserDictionary` (`src/core/dictionary.*`): Preserve `base_hits + pending_delta` separation, `pending_tombstones_`, 3s debounced flush, and same-directory `.tmp.<pid>` atomic `rename()` for multi-process and NFS `$HOME` safety.

---

## 4. C++23 Coding Standards

- **Language & Compiler Flags**: ISO C++23 (`-std=c++23`, `CMAKE_CXX_EXTENSIONS OFF`); all code must compile with zero warnings under `-Wall -Wextra -Wpedantic` and pass ASan + UBSan cleanly.
- **Formatting & Naming**:
  - 4-space indentation, `#pragma once` in all `.hpp` files, all symbols inside `namespace flypy` (internal translation-unit helpers in anonymous `namespace {}`).
  - Types/enums: `PascalCase`; functions/variables: `snake_case`; private member fields: `trailing_underscore_`; compile-time constants: `kPascalCase` (`inline constexpr`).
- **Error Handling & Memory Safety**:
  - Use `[[nodiscard]] std::expected<T, std::string>` or `std::optional<T>` for recoverable I/O, wire protocol, font, and dictionary parsing failures; do not throw exceptions across module boundaries.
  - Never `reinterpret_cast` unaligned binary buffers (`FLYP` dictionary records, SFNT/TTF tables, X11/XIM packets, `.Xauthority`); always use `read_le<T>()`, `read_be<T>()`, `write_le<T>()`, and `write_be<T>()` (`std::memcpy` + `std::byteswap`).
  - Wrap raw OS handles (`fd_`, `mmap_addr_`, X11 window/GC IDs) in RAII types with copy disabled (`= delete`).
- **Testing Expectations**:
  - Register new tests in `tests/test_*.cpp` using `FLYPY_TEST(Suite, Name)` and `EXPECT_*` / `ASSERT_*` macros from `tests/test_framework.hpp`.
  - Any bug fix in Shuangpin parsing, Viterbi decoding, XIM wire framing, or PTY stream filtering must include a regression test.

---

## 5. Deep-Dive Reference Documentation

Read these documents on demand when modifying specific subsystems (linked via standard Markdown to avoid inlining into the always-on rules budget):
- Architecture, binary `FLYP` v2 layout, Viterbi scoring formulas, and XIM/PTY state machines: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- Full 25-case test matrix, binary gate internals, and local CentOS 7 KVM VM test harness: [docs/TESTING.md](docs/TESTING.md)
