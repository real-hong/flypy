#!/usr/bin/env bash
# Native user-space (NO SUDO) C++23 toolchain bootstrap & source build script for CentOS 7.
#
# On CentOS 7 (glibc 2.17, default GCC 4.8.5 / CMake 2.8.12):
#   1. Detects if current PATH already has a C++23-capable compiler (GCC 13+ / Clang 17+) & CMake 3.16+.
#   2. Otherwise installs a lightweight user-space Micromamba environment under
#      $HOME/.local/flypy-toolchain with GCC 14 + sysroot_linux-64=2.17 + CMake.
#   3. Compiles `flypy` natively against CentOS 7's glibc 2.17 using `-static-libstdc++ -static-libgcc`
#      (zero root privileges, zero third-party -devel RPMs needed!) and installs into $HOME/bin/flypy.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TOOLCHAIN_ROOT="${FLYPY_TOOLCHAIN_DIR:-${HOME}/.local/flypy-toolchain}"
INSTALL_BIN_DIR="${FLYPY_INSTALL_DIR:-${HOME}/bin}"
BUILD_DIR="${ROOT_DIR}/build-centos7-native"

has_cxx23_compiler() {
    local cxx="${CXX:-g++}"
    command -v "${cxx}" >/dev/null 2>&1 || return 1
    echo '
    #include <expected>
    #include <span>
    #include <bit>
    int main() { std::expected<int, int> x = 42; return *x - 42; }
    ' | "${cxx}" -std=c++23 -x c++ - -o /tmp/flypy_cxx23_probe_$$ >/dev/null 2>&1 || return 1
    rm -f /tmp/flypy_cxx23_probe_$$
    return 0
}

has_modern_cmake() {
    command -v cmake >/dev/null 2>&1 || return 1
    local ver
    ver="$(cmake --version | awk 'NR==1 {print $3}')"
    IFS='.' read -r maj min _ <<<"${ver}"
    (( maj > 3 || (maj == 3 && min >= 16) ))
}

if ! has_cxx23_compiler || ! has_modern_cmake; then
    echo "[Bootstrap] System compiler/CMake on CentOS 7 lacks C++23 or CMake >= 3.16."
    echo "[Bootstrap] Preparing user-space toolchain in ${TOOLCHAIN_ROOT} (no sudo required)..."
    mkdir -p "${TOOLCHAIN_ROOT}/bin"

    MAMBA_BIN="${TOOLCHAIN_ROOT}/bin/micromamba"
    if [[ ! -x "${MAMBA_BIN}" ]]; then
        curl -Ls https://micro.mamba.pm/api/micromamba/linux-64/latest | \
            tar -xvj -C "${TOOLCHAIN_ROOT}/bin" --strip-components=1 bin/micromamba
    fi

    ENV_PREFIX="${TOOLCHAIN_ROOT}/env-cos7-cxx23"
    if [[ ! -x "${ENV_PREFIX}/bin/x86_64-conda-linux-gnu-g++" ]]; then
        "${MAMBA_BIN}" create -y -p "${ENV_PREFIX}" -c conda-forge \
            "gxx_linux-64>=14" \
            "sysroot_linux-64=2.17" \
            "cmake>=3.26" \
            "make"
    fi

    export PATH="${ENV_PREFIX}/bin:${PATH}"
    export CC="${ENV_PREFIX}/bin/x86_64-conda-linux-gnu-gcc"
    export CXX="${ENV_PREFIX}/bin/x86_64-conda-linux-gnu-g++"
fi

echo "[Build] Using CXX=${CXX:-g++} ($(${CXX:-g++} --version | head -n1))"
echo "[Build] Using CMake ($(cmake --version | head -n1))"

cmake -B "${BUILD_DIR}" -S "${ROOT_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DFLYPY_STATIC_LIBSTDCPP=ON \
    -DFLYPY_BUILD_TESTS=ON

cmake --build "${BUILD_DIR}" -j
ctest --test-dir "${BUILD_DIR}" --output-on-failure

mkdir -p "${INSTALL_BIN_DIR}"
cp -f "${BUILD_DIR}/flypy" "${INSTALL_BIN_DIR}/flypy"
chmod 0755 "${INSTALL_BIN_DIR}/flypy"

echo ""
echo "[Success] Installed ${INSTALL_BIN_DIR}/flypy (no sudo used!)."
echo "  - Run in SSH terminal: ${INSTALL_BIN_DIR}/flypy shell"
echo "  - Run environment check: ${INSTALL_BIN_DIR}/flypy doctor"
