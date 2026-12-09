#!/usr/bin/env bash
# Builds a 100% static, zero-dependency single-file `flypy` binary compatible with
# CentOS 7 (x86_64, Linux 3.10.0, glibc 2.17, SELinux Enforcing) and enforces 4 binary safety gates.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build-static"
DIST_DIR="${ROOT_DIR}/dist"

echo "=== [1/5] Configuring Release Static Build (-static -march=x86-64 -mtune=generic) ==="
cmake -B "${BUILD_DIR}" -S "${ROOT_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DFLYPY_BUILD_STATIC=ON \
    -DFLYPY_BUILD_TESTS=ON

echo "=== [2/5] Compiling Static Binary and Static Test Suite ==="
cmake --build "${BUILD_DIR}" -j

UNSTRIPPED_BIN="${BUILD_DIR}/flypy"

echo "=== [3/5] Auditing CentOS 7 Binary Safety Gates ==="

# Gate 1: Zero dynamic shared-library dependencies
DYN_OUT="$(LC_ALL=C readelf -d "${UNSTRIPPED_BIN}" 2>&1 || true)"
if ! grep -q "no dynamic section" <<<"${DYN_OUT}"; then
    echo "[GATE 1 FAILED] Expected static binary with no dynamic section, got:" >&2
    echo "${DYN_OUT}" >&2
    exit 1
fi
echo "  [PASS] Gate 1: Zero dynamic shared-library (.so) dependencies"

# Gate 2: Minimum Linux Kernel ABI <= 3.10.0 & baseline x86-64 ISA requirement
NOTE_OUT="$(LC_ALL=C readelf -n "${UNSTRIPPED_BIN}" 2>/dev/null)"
ABI_VER="$(awk -F'ABI: ' '/OS: Linux, ABI: / {print $2}' <<<"${NOTE_OUT}" | awk '{print $1}' | head -n1)"
if [[ -z "${ABI_VER}" ]]; then
    echo "[GATE 2 FAILED] Missing NT_GNU_ABI_TAG note!" >&2
    exit 1
fi
IFS='.' read -r ABI_MAJ ABI_MIN ABI_PATCH _ <<<"${ABI_VER}"
ABI_PATCH="${ABI_PATCH:-0}"
if (( ABI_MAJ > 3 || (ABI_MAJ == 3 && ABI_MIN > 10) || (ABI_MAJ == 3 && ABI_MIN == 10 && ABI_PATCH > 0) )); then
    echo "[GATE 2 FAILED] Kernel ABI ${ABI_VER} exceeds CentOS 7 Linux 3.10.0!" >&2
    exit 1
fi
if grep -q "x86 ISA needed:" <<<"${NOTE_OUT}"; then
    if grep -E "x86 ISA needed:.*x86-64-v[234]" <<<"${NOTE_OUT}"; then
        echo "[GATE 2 FAILED] Non-baseline x86-64-v2/v3/v4 ISA required!" >&2
        grep "x86 ISA needed:" <<<"${NOTE_OUT}" >&2
        exit 1
    fi
    ISA_REPORT="x86-64-baseline (verified via NT_GNU_PROPERTY_TYPE_0)"
else
    if ! grep -q -- "-march=x86-64" "${BUILD_DIR}/CMakeFiles/flypy.dir/flags.make" 2>/dev/null; then
        echo "[GATE 2 FAILED] Missing x86 ISA note and -march=x86-64 compile flag not confirmed!" >&2
        exit 1
    fi
    ISA_REPORT="x86-64-baseline (verified via compile flags)"
fi
echo "  [PASS] Gate 2: Linux Kernel ABI = ${ABI_VER} (<= 3.10.0), x86 ISA needed = ${ISA_REPORT}"

# Gate 3: Non-executable stack (GNU_STACK == RW, never RWE) for CentOS 7 SELinux Enforcing
STACK_LINE="$(LC_ALL=C readelf -lW "${UNSTRIPPED_BIN}" | grep "GNU_STACK" || true)"
if [[ -z "${STACK_LINE}" ]] || grep -q "RWE" <<<"${STACK_LINE}"; then
    echo "[GATE 3 FAILED] Executable stack (RWE) detected — would be blocked by CentOS 7 SELinux!" >&2
    echo "${STACK_LINE}" >&2
    exit 1
fi
echo "  [PASS] Gate 3: PT_GNU_STACK is non-executable (RW, CentOS 7 SELinux safe)"

# Gate 4: Zero static glibc NSS symbols in final binary + zero dlopen/iconv_open/arc4random/post-3.10 syscalls in flypy objects
# (Note: glibc 2.34+ crt/rtld_static_init always defines passive __dlopen stub, so check all NSS entrypoints/loaders
#  including *_r reentrant variants on final binary, and check forbidden symbols on all flypy archives & objects!)
NM_ALL_OUT="$(LC_ALL=C nm "${UNSTRIPPED_BIN}")"
FORBIDDEN_NSS="$(grep -E '(^|[^[:alnum:]_])(getaddrinfo|getnameinfo|gethostby(name|addr)|getpw(uid|nam|ent)|getgr(gid|nam|ent)|initgroups|getgrouplist|__nss_(lookup|database|module|passwd|group|hosts|next|configure))' <<<"${NM_ALL_OUT}" || true)"
if [[ -n "${FORBIDDEN_NSS}" ]]; then
    echo "[GATE 4 FAILED] Forbidden glibc NSS symbols linked into static binary:" >&2
    echo "${FORBIDDEN_NSS}" >&2
    exit 1
fi

MAIN_OBJ="$(find "${BUILD_DIR}/CMakeFiles/flypy.dir" -name 'main.cpp.o' -print -quit)"
if [[ ! -f "${BUILD_DIR}/libflypy_core.a" || ! -f "${BUILD_DIR}/libflypy_embedded.a" || -z "${MAIN_OBJ}" || ! -f "${MAIN_OBJ}" ]]; then
    echo "[GATE 4 FAILED] Expected compiled flypy archives/objects missing under ${BUILD_DIR}!" >&2
    exit 1
fi
NM_OWN_UNDEF="$(LC_ALL=C nm -u "${BUILD_DIR}/libflypy_core.a" "${BUILD_DIR}/libflypy_embedded.a" "${MAIN_OBJ}")"
FORBIDDEN_OWN="$(grep -E '(^|[^[:alnum:]_])(dlopen|__libc_dlopen_mode|iconv_open|arc4random|getrandom|memfd_create|statx|clone3|openat2|close_range|faccessat2|getaddrinfo|getnameinfo|gethostby|getpw|getgr|initgroups|getgrouplist)' <<<"${NM_OWN_UNDEF}" || true)"
if [[ -n "${FORBIDDEN_OWN}" ]]; then
    echo "[GATE 4 FAILED] Forbidden NSS/dlopen/iconv_open/arc4random/post-3.10 symbols referenced by flypy objects:" >&2
    echo "${FORBIDDEN_OWN}" >&2
    exit 1
fi
echo "  [PASS] Gate 4: Zero NSS symbols in static binary & zero dlopen/iconv/arc4random/post-3.10 symbols in flypy code"

echo "=== [4/5] Running Full Test Suite (including pre-execve Linux 3.10 seccomp-bpf) on Static Binary ==="
ctest --test-dir "${BUILD_DIR}" --output-on-failure -V

echo "=== [5/5] Packaging Portable CentOS 7 Distribution ==="
mkdir -p "${DIST_DIR}/flypy-centos7-x86_64"
cp -f "${UNSTRIPPED_BIN}" "${DIST_DIR}/flypy"
strip --strip-unneeded "${DIST_DIR}/flypy"
chmod 0755 "${DIST_DIR}/flypy"

cp -f "${DIST_DIR}/flypy" "${DIST_DIR}/flypy-centos7-x86_64/flypy"
cp -f "${ROOT_DIR}/README.md" "${DIST_DIR}/flypy-centos7-x86_64/README.md" 2>/dev/null || true

cat > "${DIST_DIR}/flypy-centos7-x86_64/enable-xim-env.sh" <<'EOF'
# Source this file in ~/.bashrc or ~/.xprofile for X11 GUI apps (no sudo required):
export XMODIFIERS="@im=flypy"
export GTK_IM_MODULE="xim"
export QT_IM_MODULE="xim"
EOF

tar -C "${DIST_DIR}" -czf "${DIST_DIR}/flypy-centos7-x86_64.tar.gz" flypy-centos7-x86_64

echo "Portable binary ready:"
ls -lh "${DIST_DIR}/flypy" "${DIST_DIR}/flypy-centos7-x86_64.tar.gz"
file "${DIST_DIR}/flypy"
