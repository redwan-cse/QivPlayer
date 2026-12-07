#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
INIT_SRC="${SCRIPT_DIR}/init"
ADBD_SRC="${REPO_ROOT}/guest/tests/qiv_adbd/qiv_adbd.c"
GFX_LIB_DIR="${REPO_ROOT}/guest/libs/qiv_gfx"
GFX_ENC_DIR="${REPO_ROOT}/common/generated/gfx/enc"
GFX_COMPAT_DIR="${REPO_ROOT}/common/include/qiv/gfx/compat"
TRIANGLE_SRC="${REPO_ROOT}/guest/tests/gles_triangle/gles_triangle.cpp"

OUT_DIR="${1:-}"
if [[ -z "${OUT_DIR}" ]]; then
    echo "Usage: $0 <output-staging-dir>" >&2
    exit 2
fi

for tool in busybox cpio gzip find gcc g++ ldd readelf; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "[QivPlayer] Missing required WSL2 initramfs tool: ${tool}" >&2
        exit 1
    fi
done

BUSYBOX_BIN="$(command -v busybox)"
if ldd "${BUSYBOX_BIN}" >/dev/null 2>&1; then
    echo "[QivPlayer] ERROR: ${BUSYBOX_BIN} is dynamically linked; install busybox-static." >&2
    exit 1
fi

STAGE_DIR="${HOME}/qiv-build/initramfs-root"
OBJ_DIR="${HOME}/qiv-build/guest-gfx-obj"
rm -rf "${STAGE_DIR}" "${OBJ_DIR}"
mkdir -p "${STAGE_DIR}"/{bin,sbin,usr/bin,usr/sbin,usr/lib,lib,lib64,proc,sys,dev,tmp,mnt/sys,mnt/data}
mkdir -p "${OBJ_DIR}" "${OUT_DIR}"

cp "${BUSYBOX_BIN}" "${STAGE_DIR}/bin/busybox"
chmod 0755 "${STAGE_DIR}/bin/busybox"
ln -sf busybox "${STAGE_DIR}/bin/sh"

echo "[QivPlayer] Compiling static guest qiv_adbd..."
gcc -O2 -static -std=gnu11 -Wall -Wextra -Werror \
    -I"${REPO_ROOT}/common/include" \
    "${ADBD_SRC}" \
    -o "${STAGE_DIR}/bin/qiv_adbd"
chmod 0755 "${STAGE_DIR}/bin/qiv_adbd"
if ldd "${STAGE_DIR}/bin/qiv_adbd" >/dev/null 2>&1; then
    echo "[QivPlayer] ERROR: qiv_adbd is dynamically linked; static binary required." >&2
    exit 1
fi

echo "[QivPlayer] Compiling static guest qiv_wifi_connect (nl80211 virt_wifi test helper)..."
gcc -O2 -static -std=gnu11 -Wall -Wextra -Werror \
    "${SCRIPT_DIR}/qiv_wifi_connect.c" \
    -o "${STAGE_DIR}/bin/qiv_wifi_connect"
chmod 0755 "${STAGE_DIR}/bin/qiv_wifi_connect"

echo "[QivPlayer] Compiling emugen-backed guest libEGL_qiv.so, libGLESv2_qiv.so, and gles_triangle..."
ENC_OBJS=()
for src in \
    renderControl_qiv_enc.cpp \
    renderControl_qiv_client_context.cpp \
    egl_qiv_enc.cpp \
    egl_qiv_client_context.cpp \
    gles2_qiv_enc.cpp \
    gles2_qiv_client_context.cpp; do
    obj="${OBJ_DIR}/${src%.cpp}.o"
    g++ -O2 -fPIC -std=c++23 \
        -Wno-unused-parameter -Wno-unused-variable -Wno-unused-function -Wno-sign-compare -Wno-format \
        -I"${REPO_ROOT}/common/include" \
        -I"${GFX_COMPAT_DIR}" \
        -I"${GFX_ENC_DIR}" \
        -c "${GFX_ENC_DIR}/${src}" -o "${obj}"
    ENC_OBJS+=("${obj}")
done

g++ -O2 -shared -fPIC -std=c++23 -Wall -Wextra -Werror \
    -static-libstdc++ -static-libgcc \
    -I"${REPO_ROOT}/common/include" \
    -I"${GFX_COMPAT_DIR}" \
    -I"${GFX_ENC_DIR}" \
    -I"${GFX_LIB_DIR}/include" \
    -I"${GFX_LIB_DIR}" \
    "${GFX_LIB_DIR}/qiv_asg_client.cpp" \
    "${GFX_LIB_DIR}/libEGL_qiv.cpp" \
    "${ENC_OBJS[@]}" \
    -Wl,-soname,libEGL_qiv.so \
    -o "${STAGE_DIR}/usr/lib/libEGL_qiv.so"

g++ -O2 -shared -fPIC -std=c++23 -Wall -Wextra -Werror \
    -static-libstdc++ -static-libgcc \
    -I"${REPO_ROOT}/common/include" \
    -I"${GFX_COMPAT_DIR}" \
    -I"${GFX_ENC_DIR}" \
    -I"${GFX_LIB_DIR}/include" \
    -I"${GFX_LIB_DIR}" \
    "${GFX_LIB_DIR}/libGLESv2_qiv.cpp" \
    "${GFX_LIB_DIR}/gl_client_state.cpp" \
    -L"${STAGE_DIR}/usr/lib" -lEGL_qiv -Wl,-rpath,/usr/lib \
    -Wl,-soname,libGLESv2_qiv.so \
    -o "${STAGE_DIR}/usr/lib/libGLESv2_qiv.so"

g++ -O2 -std=c++20 -Wall -Wextra -Werror \
    -static-libstdc++ -static-libgcc \
    -I"${GFX_LIB_DIR}/include" \
    "${TRIANGLE_SRC}" \
    -L"${STAGE_DIR}/usr/lib" -lEGL_qiv -lGLESv2_qiv -Wl,-rpath,/usr/lib \
    -o "${STAGE_DIR}/bin/gles_triangle"
chmod 0755 "${STAGE_DIR}/bin/gles_triangle" "${STAGE_DIR}/usr/lib/libEGL_qiv.so" "${STAGE_DIR}/usr/lib/libGLESv2_qiv.so"

# Verify gles_triangle genuinely dynamically links libEGL_qiv.so and libGLESv2_qiv.so.
NEEDED_OUT="$(readelf -d "${STAGE_DIR}/bin/gles_triangle")"
if ! printf '%s\n' "${NEEDED_OUT}" | grep -q 'libEGL_qiv.so' || \
   ! printf '%s\n' "${NEEDED_OUT}" | grep -q 'libGLESv2_qiv.so'; then
    echo "[QivPlayer] ERROR: gles_triangle must dynamically link libEGL_qiv.so and libGLESv2_qiv.so" >&2
    exit 1
fi

# Bundle minimal glibc runtime loader & shared libraries required by gles_triangle.
stage_elf_deps() {
    local bin="$1"
    local lib
    while IFS= read -r lib; do
        [[ -z "${lib}" || ! -f "${lib}" ]] && continue
        [[ "${lib}" == "${STAGE_DIR}"* ]] && continue
        local dst="${STAGE_DIR}${lib}"
        mkdir -p "$(dirname "${dst}")"
        cp -L -f "${lib}" "${dst}"
    done < <(LD_LIBRARY_PATH="${STAGE_DIR}/usr/lib" ldd "${bin}" | awk '/=> \//{print $3} /^\t\//{print $1}')
}
stage_elf_deps "${STAGE_DIR}/bin/gles_triangle"
stage_elf_deps "${STAGE_DIR}/usr/lib/libEGL_qiv.so"
stage_elf_deps "${STAGE_DIR}/usr/lib/libGLESv2_qiv.so"

# Stage iproute2 /usr/sbin/ip so virt_wifi netlink link creation works in kernel tests.
if [[ -x /usr/sbin/ip ]]; then
    cp -L -f /usr/sbin/ip "${STAGE_DIR}/sbin/ip"
    chmod 0755 "${STAGE_DIR}/sbin/ip"
    stage_elf_deps "${STAGE_DIR}/sbin/ip"
fi

cat > "${STAGE_DIR}/bin/logcat" <<'EOF'
#!/bin/sh
exec /bin/busybox dmesg
EOF
chmod 0755 "${STAGE_DIR}/bin/logcat"

tr -d '\r' < "${INIT_SRC}" > "${STAGE_DIR}/init"
chmod 0755 "${STAGE_DIR}/init"

OUT_ARCHIVE="${OUT_DIR}/initramfs.cpio.gz"
(
    cd "${STAGE_DIR}"
    find . -print0 | cpio --null -o --format=newc --quiet | gzip -9 > "${OUT_ARCHIVE}"
)

echo "[QivPlayer] Verifying initramfs /init console redirect precedes QIV_PHASE1_READY..."
EXTRACTED_INIT="$(gzip -dc "${OUT_ARCHIVE}" | cpio -i --to-stdout init 2>/dev/null)"
REDIR_LINE="$(printf '%s\n' "${EXTRACTED_INIT}" | grep -n '^exec </dev/console >/dev/console 2>&1$' | head -n1 | cut -d: -f1 || true)"
READY_LINE="$(printf '%s\n' "${EXTRACTED_INIT}" | grep -n '^echo "QIV_PHASE1_READY"$' | head -n1 | cut -d: -f1 || true)"
if [[ -z "${REDIR_LINE}" || -z "${READY_LINE}" || "${REDIR_LINE}" -ge "${READY_LINE}" ]]; then
    echo "[QivPlayer] ERROR: initramfs ./init must redirect /dev/console before QIV_PHASE1_READY (redir=${REDIR_LINE:-none}, ready=${READY_LINE:-none})." >&2
    exit 1
fi

echo "[QivPlayer] Initramfs staged to ${OUT_ARCHIVE}:"
ls -lh "${OUT_ARCHIVE}"
