#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_WIN="$(cd "${SCRIPT_DIR}/.." && pwd)"
WORK_DIR="${WORK_DIR:-$HOME/edkii_tb522_work}"
MU_DIR="${WORK_DIR}/mu_aloha_platforms"
OUT_DIR="${REPO_WIN}/output"

DEVICE_SPEC="${DEVICE:-}"
CLEAN_BUILD="${CLEAN_BUILD:-1}"

usage() {
    cat <<EOF
Usage: $(basename "$0") [--device <soc>/<device>] [--clean | --incremental] [--list-devices]

Options:
  --device <soc>/<device>  Build the device profile at config/devices/<soc>/<device>.json
                           (default: \${BUILD_SOC:-sm8750}/\${TARGET_DEVICE:-lenovo-tb522})
  --clean                  Force clean sync & rebuild (CLEAN_BUILD=1)
  --incremental            Incremental rebuild preserving Build/<Pkg> when safe (CLEAN_BUILD=0)
  --list-devices           List available <soc>/<device> profiles and exit
  -h, --help               Show this help message
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --device)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --device requires an argument (<soc>/<device>)" >&2
                exit 2
            fi
            DEVICE_SPEC="$2"
            shift 2
            ;;
        --list-devices)
            python3 "${SCRIPT_DIR}/device_config.py" --list
            exit 0
            ;;
        --clean)
            CLEAN_BUILD=1
            shift
            ;;
        --incremental)
            CLEAN_BUILD=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [ -z "${DEVICE_SPEC}" ]; then
    DEVICE_SPEC="${BUILD_SOC:-sm8750}/${TARGET_DEVICE:-lenovo-tb522}"
fi

eval "$(python3 "${SCRIPT_DIR}/device_config.py" --device "${DEVICE_SPEC}" --shell-env)"

BUILD_SOC="${CFG_SOC}"
TARGET_DEVICE="${CFG_DEVICE}"
BUILD_TARGET="${BUILD_TARGET:-DEBUG}"
BUILD_FLAVOR="${BUILD_FLAVOR:-nosb}"
BUILD_VARIANT="${BUILD_VARIANT:-$(printf '%s_%s' "${BUILD_FLAVOR}" "${BUILD_TARGET}" | tr '[:upper:]' '[:lower:]')}"
COMMON_OUT="${OUT_DIR}/target/common"
PRODUCT_OUT="${OUT_DIR}/target/product/${BUILD_SOC}/${TARGET_DEVICE}/${BUILD_VARIANT}"
IMAGES_OUT="${PRODUCT_OUT}/images"
INTERMEDIATES_OUT="${PRODUCT_OUT}/intermediates"
MU_ALOHA_COMMIT="${MU_ALOHA_COMMIT:-14ef986c8dd29dd82ef3067a1ebaa9cdd02450c1}"
CLO_ABL_REPO="${CLO_ABL_REPO:-https://git.codelinaro.org/clo/la/abl/tianocore/edk2.git}"
CLO_ABL_TAG="${CLO_ABL_TAG:-KERNEL.PLATFORM.4.0.r1-15000-kernel.0}"
CLO_ABL_COMMIT="${CLO_ABL_COMMIT:-c63d5920b04d93c182adeb764d8befa796406ae6}"
CLO_DIR="${WORK_DIR}/clo_abl_edk2"
EXPORT_PATCH="${EXPORT_PATCH:-1}"

mkdir -p "${WORK_DIR}/.nuget/packages" "${OUT_DIR}" "${COMMON_OUT}" "${IMAGES_OUT}" "${INTERMEDIATES_OUT}"
export TMPDIR="${TMPDIR:-/tmp}"
export NUGET_PACKAGES="${WORK_DIR}/.nuget/packages"
REAL_CLANG_BIN="${CLANG_BIN:-/usr/lib/llvm-14/bin/}"
export CLANG_BIN="${REAL_CLANG_BIN}"
export CLANGPDB_BIN="${CLANGPDB_BIN:-${CLANG_BIN}}"
export PATH="${CLANG_BIN%/}:${WORK_DIR}/bin:${PATH}"

for tool in clang lld-link llvm-objcopy; do
    if [ ! -x "${REAL_CLANG_BIN%/}/${tool}" ]; then
        echo "ERROR: Required LLVM tool missing or not executable: ${REAL_CLANG_BIN%/}/${tool}" >&2
        exit 1
    fi
done
echo "=== PABL-FB Build: ${BUILD_SOC}/${TARGET_DEVICE} (${CFG_PACKAGE}, ${BUILD_VARIANT}) ==="
echo "Using LLVM toolchain: $("${REAL_CLANG_BIN%/}/clang" --version | head -n 1)"

# shellcheck disable=SC1091
source "${WORK_DIR}/venv/bin/activate"

if [ "${ENABLE_CCACHE:-0}" -eq 1 ]; then
    if command -v ccache >/dev/null 2>&1; then
        CCACHE_BIN="$(command -v ccache)"
        CCACHE_WRAPPER_DIR="${WORK_DIR}/ccache-toolchain"
        export CCACHE_DIR="${CCACHE_DIR:-${WORK_DIR}/.ccache}"
        export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-1G}"
        export CCACHE_COMPILERCHECK="${CCACHE_COMPILERCHECK:-content}"
        export CCACHE_BASEDIR="${CCACHE_BASEDIR:-${WORK_DIR}}"
        mkdir -p "${CCACHE_DIR}" "${CCACHE_WRAPPER_DIR}"
        for tool_path in "${REAL_CLANG_BIN%/}"/*; do
            [ -e "${tool_path}" ] || continue
            ln -sfn "${tool_path}" "${CCACHE_WRAPPER_DIR}/$(basename "${tool_path}")"
        done
        rm -f "${CCACHE_WRAPPER_DIR}/clang"
        cat > "${CCACHE_WRAPPER_DIR}/clang" <<EOF
#!/usr/bin/env bash
exec "${CCACHE_BIN}" "${REAL_CLANG_BIN%/}/clang" "\$@"
EOF
        chmod +x "${CCACHE_WRAPPER_DIR}/clang"
        export CLANG_BIN="${CCACHE_WRAPPER_DIR}/"
        export CLANGPDB_BIN="${CCACHE_WRAPPER_DIR}/"
        export PATH="${CCACHE_WRAPPER_DIR}:${PATH}"
        echo "Using ccache: ${CCACHE_BIN} (dir=${CCACHE_DIR}, max=${CCACHE_MAXSIZE})"
    else
        echo "WARN: ENABLE_CCACHE=1 but ccache is not installed; using LLVM directly." >&2
    fi
fi

retry_cmd() {
    local attempt=1
    local max_attempts=3
    while true; do
        if "$@"; then
            return 0
        fi
        if [ "${attempt}" -ge "${max_attempts}" ]; then
            echo "ERROR: command failed after ${max_attempts} attempts: $*" >&2
            return 1
        fi
        echo "WARN: attempt ${attempt}/${max_attempts} failed; retrying in 10s..." >&2
        attempt=$((attempt + 1))
        sleep 10
    done
}

ACTUAL_MU_COMMIT="$(git -C "${MU_DIR}" rev-parse HEAD)"
if [ "${ACTUAL_MU_COMMIT}" != "${MU_ALOHA_COMMIT}" ]; then
    echo "ERROR: ${MU_DIR} HEAD (${ACTUAL_MU_COMMIT}) != pinned (${MU_ALOHA_COMMIT})" >&2
    exit 1
fi

if [ ! -d "${CLO_DIR}/QcomModulePkg" ] || \
   [ "$(git -C "${CLO_DIR}" rev-parse HEAD 2>/dev/null || true)" != "${CLO_ABL_COMMIT}" ]; then
    echo "[0/6] Cloning CLO ABL baseline (${CLO_ABL_TAG}) into ${CLO_DIR}..."
    rm -rf "${CLO_DIR}"
    retry_cmd env GIT_TERMINAL_PROMPT=0 git clone --depth 1 --branch "${CLO_ABL_TAG}" \
        "${CLO_ABL_REPO}" "${CLO_DIR}"
fi
ACTUAL_CLO_COMMIT="$(git -C "${CLO_DIR}" rev-parse HEAD)"
if [ "${ACTUAL_CLO_COMMIT}" != "${CLO_ABL_COMMIT}" ]; then
    echo "ERROR: ${CLO_DIR} HEAD (${ACTUAL_CLO_COMMIT}) != pinned (${CLO_ABL_COMMIT})" >&2
    exit 1
fi

cd "${MU_DIR}"

if [ ! -d "${WORK_DIR}/mu_libufdt" ]; then
    echo "[0/6] Caching mu_aloha_platforms LibUfdt..."
    git checkout HEAD -- Platforms/QcomModulePkg/Library/LibUfdt
    cp -a Platforms/QcomModulePkg/Library/LibUfdt "${WORK_DIR}/mu_libufdt"
fi

NEED_CLEAN=0
if [ "${CLEAN_BUILD}" -eq 1 ] || \
   [ ! -d "Silicon/QC/${CFG_SILICON}" ] || \
   [ ! -d "Platforms/${CFG_PACKAGE}" ]; then
    NEED_CLEAN=1
fi

NEED_QCOM_SYNC=0
if [ "${NEED_CLEAN}" -eq 1 ] || \
   [ ! -f "Platforms/QcomModulePkg/.clo_tag" ] || \
   [ "$(cat Platforms/QcomModulePkg/.clo_tag)" != "${CLO_ABL_TAG}" ]; then
    NEED_QCOM_SYNC=1
fi

sync_qcom_clo_baseline() {
    echo "      Replacing Platforms/QcomModulePkg with CLO ${CLO_ABL_TAG} baseline..."
    rm -rf Platforms/QcomModulePkg
    mkdir -p Platforms/QcomModulePkg
    if command -v rsync >/dev/null 2>&1; then
        rsync -a \
            --exclude='Library/OpenDice' \
            --exclude='Library/aes' \
            --exclude='Library/lz4' \
            --exclude='Library/FastbootLib/FastbootSSL' \
            --exclude='Application/LinuxLoader/hibernation' \
            --exclude='build.config.*' \
            "${CLO_DIR}/QcomModulePkg/" Platforms/QcomModulePkg/
    else
        cp -a "${CLO_DIR}/QcomModulePkg/." Platforms/QcomModulePkg/
        rm -rf Platforms/QcomModulePkg/Library/OpenDice \
               Platforms/QcomModulePkg/Library/aes \
               Platforms/QcomModulePkg/Library/lz4 \
               Platforms/QcomModulePkg/Library/FastbootLib/FastbootSSL \
               Platforms/QcomModulePkg/Application/LinuxLoader/hibernation \
               Platforms/QcomModulePkg/build.config.*
    fi
    rm -rf Platforms/QcomModulePkg/Library/LibUfdt
    cp -a "${WORK_DIR}/mu_libufdt" Platforms/QcomModulePkg/Library/LibUfdt
    printf '%s\n' "${CLO_ABL_TAG}" > Platforms/QcomModulePkg/.clo_tag
}

echo "[0.5/6] Building freestanding AArch64 no_avb_preinit helper..."
PREINIT_SRC="${REPO_WIN}/scripts/no_avb_preinit.c"
PREINIT_ELF="${WORK_DIR}/no_avb_preinit.elf"
PREINIT_HDR_TMP="${WORK_DIR}/NoAvbPreInitBlob.h.tmp"
PREINIT_HDR_DST="${REPO_WIN}/src_overlay/Platforms/QcomModulePkg/Library/BootLib/NoAvbPreInitBlob.h"
aarch64-linux-gnu-gcc -nostdlib -static -Os -ffreestanding -fno-builtin \
    -fno-pie -no-pie -fno-stack-protector -fno-ident \
    -fno-asynchronous-unwind-tables -fno-unwind-tables \
    -Wl,-e,_start,-z,max-page-size=4096,--build-id=none,-s \
    -o "${PREINIT_ELF}" "${PREINIT_SRC}"
UNDEF_SYMS="$(aarch64-linux-gnu-nm -u "${PREINIT_ELF}" | wc -l)"
if [ "${UNDEF_SYMS}" -ne 0 ]; then
    echo "ERROR: ${PREINIT_ELF} has ${UNDEF_SYMS} undefined symbols!" >&2
    aarch64-linux-gnu-nm -u "${PREINIT_ELF}" >&2
    exit 1
fi
python3 - "${PREINIT_ELF}" "${PREINIT_HDR_TMP}" <<'EOF'
import sys
elf_path, hdr_path = sys.argv[1], sys.argv[2]
data = open(elf_path, "rb").read()
lines = [
    "/* Auto-generated from scripts/no_avb_preinit.c - DO NOT EDIT BY HAND */",
    "#ifndef __NO_AVB_PREINIT_BLOB_H__",
    "#define __NO_AVB_PREINIT_BLOB_H__",
    "",
    f"STATIC CONST UINT8 mNoAvbPreInitElf[{len(data)}] = {{",
]
for i in range(0, len(data), 12):
    chunk = ", ".join(f"0x{b:02X}" for b in data[i:i + 12])
    comma = "," if (i + 12) < len(data) else ""
    lines.append(f"  {chunk}{comma}")
lines.extend([
    "};",
    "",
    "#endif /* __NO_AVB_PREINIT_BLOB_H__ */",
    "",
])
with open(hdr_path, "wb") as f:
    f.write("\n".join(lines).encode("ascii"))
EOF
if [ ! -f "${PREINIT_HDR_DST}" ] || ! cmp -s "${PREINIT_HDR_TMP}" "${PREINIT_HDR_DST}"; then
    cp -f "${PREINIT_HDR_TMP}" "${PREINIT_HDR_DST}"
    echo "      Updated NoAvbPreInitBlob.h ($(wc -c < "${PREINIT_ELF}") bytes)."
else
    echo "      NoAvbPreInitBlob.h unchanged ($(wc -c < "${PREINIT_ELF}") bytes)."
fi

echo "[0.6/6] Generating FastbootVersionInfo.h (VERSION + commit count + Git SHA1)..."
FB_VER_TMP="${WORK_DIR}/FastbootVersionInfo.h.tmp"
FB_VER_DST="${REPO_WIN}/src_overlay/Platforms/QcomModulePkg/Library/BootLib/FastbootVersionInfo.h"
IS_SHALLOW="$(git -C "${REPO_WIN}" -c safe.directory="${REPO_WIN}" rev-parse --is-shallow-repository 2>/dev/null || echo "true")"
if [ "${IS_SHALLOW}" = "true" ] && [ "${ALLOW_SHALLOW_VERSION:-0}" != "1" ]; then
    echo "ERROR: Shallow git clone detected; fetch-depth=0 is required for commit-count versionCode (or set ALLOW_SHALLOW_VERSION=1)." >&2
    exit 1
fi
PABL_FB_VERSION_CODE="${PABL_FB_VERSION_CODE:-$(git -C "${REPO_WIN}" -c safe.directory="${REPO_WIN}" rev-list --count HEAD 2>/dev/null || echo "")}"
if ! echo "${PABL_FB_VERSION_CODE}" | grep -Eq '^[1-9][0-9]*$'; then
    echo "ERROR: Invalid PABL_FB_VERSION_CODE '${PABL_FB_VERSION_CODE}' (expected positive integer from git rev-list --count HEAD)." >&2
    exit 1
fi
if [ -n "${PABL_FB_VERSION_NAME:-}" ]; then
    VER_NAME_RAW="${PABL_FB_VERSION_NAME}"
elif [ -f "${REPO_WIN}/VERSION" ]; then
    VER_NAME_RAW="$(tr -d '\r\n' < "${REPO_WIN}/VERSION" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')"
else
    echo "ERROR: Missing ${REPO_WIN}/VERSION file." >&2
    exit 1
fi
if ! echo "${VER_NAME_RAW}" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+(-(rc[0-9]+|dev|beta))?$'; then
    echo "ERROR: Invalid VERSION '${VER_NAME_RAW}' (expected vx.y.z[-rc1|-rc2|-dev|-beta])." >&2
    exit 1
fi
PABL_FB_VERSION_NAME="${VER_NAME_RAW}"
GIT_SHA1="$(git -C "${REPO_WIN}" -c safe.directory="${REPO_WIN}" rev-parse --short HEAD 2>/dev/null || echo "unknown")"
BUILD_DATE="$(date '+%Y-%m-%d')"
PABL_FB_VERSION_STR="${PABL_FB_VERSION_NAME} (#${PABL_FB_VERSION_CODE}, ${GIT_SHA1}, ${BUILD_DATE})"
cat > "${FB_VER_TMP}" <<EOF
/* Auto-generated by scripts/build.sh - DO NOT EDIT BY HAND */
#ifndef __FASTBOOT_VERSION_INFO_H__
#define __FASTBOOT_VERSION_INFO_H__

#define PABL_FB_VERSION_CODE     ${PABL_FB_VERSION_CODE}U
#define PABL_FB_VERSION_CODE_STR "${PABL_FB_VERSION_CODE}"
#define PABL_FB_VERSION_NAME     "${PABL_FB_VERSION_NAME}"
#define PABL_FB_GIT_SHA1         "${GIT_SHA1}"
#define PABL_FB_BUILD_DATE       "${BUILD_DATE}"
#define PABL_FB_VERSION_STR      "${PABL_FB_VERSION_STR}"

#endif /* __FASTBOOT_VERSION_INFO_H__ */
EOF
if [ ! -f "${FB_VER_DST}" ] || ! cmp -s "${FB_VER_TMP}" "${FB_VER_DST}"; then
    cp -f "${FB_VER_TMP}" "${FB_VER_DST}"
    echo "      Updated FastbootVersionInfo.h: ${PABL_FB_VERSION_STR}"
else
    echo "      FastbootVersionInfo.h unchanged: ${PABL_FB_VERSION_STR}"
fi

echo "[0.7/6] Generating PABL i18n string tables and 24x24 1-bit CJK glyph subset..."
python3 "${REPO_WIN}/scripts/gen_pabl_i18n.py" \
    --input "${REPO_WIN}/src_overlay/Platforms/QcomModulePkg/Resources/pabl_i18n.json" \
    --ids-out "${REPO_WIN}/src_overlay/Platforms/QcomModulePkg/Include/Library/PablI18nIds.h" \
    --data-out "${REPO_WIN}/src_overlay/Platforms/QcomModulePkg/Library/PablI18nLib/PablI18nData.h"

if [ "${NEED_CLEAN}" -eq 1 ]; then
    echo "[1/6] Clean sync: Silicon/QC/${CFG_SILICON}, ${CFG_PACKAGE}, QcomModulePkg (${CLO_ABL_TAG}), Build/${CFG_PACKAGE}, and src_overlay..."
    if [ "${CFG_SILICON_SEED_FROM}" = "git_checkout" ]; then
        rm -rf "Platforms/${CFG_PACKAGE}" "Build/${CFG_PACKAGE}"
        git checkout HEAD -- "Platforms/${CFG_PACKAGE}" "Silicon/QC/${CFG_SILICON}"
    elif [ -n "${CFG_SILICON_SEED_FROM}" ]; then
        rm -rf "Silicon/QC/${CFG_SILICON}/QcomPkg" "Platforms/${CFG_PACKAGE}" "Build/${CFG_PACKAGE}"
        mkdir -p "Silicon/QC/${CFG_SILICON}"
        cp -a "${CFG_SILICON_SEED_FROM}" "Silicon/QC/${CFG_SILICON}/QcomPkg"
    else
        rm -rf "Platforms/${CFG_PACKAGE}" "Silicon/QC/${CFG_SILICON}" "Build/${CFG_PACKAGE}"
    fi
    sync_qcom_clo_baseline
    if command -v rsync >/dev/null 2>&1; then
        rsync -a --exclude=patches "${REPO_WIN}/src_overlay/." .
    else
        cp -a "${REPO_WIN}/src_overlay/." .
        rm -rf "${MU_DIR}/patches"
    fi
else
    echo "[1/6] Incremental sync: updating changed files from src_overlay (keeping Build/${CFG_PACKAGE} if target matches)..."
    if [ "${NEED_QCOM_SYNC}" -eq 1 ]; then
        sync_qcom_clo_baseline
    fi
    if command -v rsync >/dev/null 2>&1; then
        rsync -a --exclude=patches "${REPO_WIN}/src_overlay/." .
    else
        cp -au "${REPO_WIN}/src_overlay/." .
        rm -rf "${MU_DIR}/patches"
    fi
fi

if [ "${EXPORT_PATCH}" -eq 1 ]; then
    echo "[2/6] Exporting QcomModulePkg patch (delta vs CLO ${CLO_ABL_TAG})..."
    mkdir -p "${REPO_WIN}/src_overlay/patches"
    PATCH_TMP="$(mktemp)"
    : > "${PATCH_TMP}"
    if [ -d "${REPO_WIN}/src_overlay/Platforms/QcomModulePkg" ]; then
        while IFS= read -r rel; do
            clo_f="${CLO_DIR}/QcomModulePkg/${rel}"
            cur_f="Platforms/QcomModulePkg/${rel}"
            if [ -f "${clo_f}" ]; then
                diff -u --label "a/QcomModulePkg/${rel}" --label "b/QcomModulePkg/${rel}" "${clo_f}" "${cur_f}" >> "${PATCH_TMP}" || [ $? -eq 1 ]
            else
                diff -u --label "a/QcomModulePkg/${rel}" --label "b/QcomModulePkg/${rel}" /dev/null "${cur_f}" >> "${PATCH_TMP}" || [ $? -eq 1 ]
            fi
        done < <(cd "${REPO_WIN}/src_overlay/Platforms/QcomModulePkg" && find . -type f | sed 's|^\./||' | sort)
    fi
    mv -f "${PATCH_TMP}" "${REPO_WIN}/src_overlay/patches/qcom_fastboot_esp_menu.patch"
else
    echo "[2/6] Skipping QcomModulePkg patch export (EXPORT_PATCH=${EXPORT_PATCH})."
fi

echo "[3/6] Initializing required submodules..."
SUBMODS=(
    "Binaries"
    "Common/MU_OEM_SAMPLE"
    "Common/MU"
    "Features/CONFIG"
    "Features/DFCI"
    "MU_BASECORE"
    "Platforms/OpensslPkg/Library/OpensslLib/openssl"
    "Platforms/MbedTlsPkg/Library/MbedTlsLib/mbedtls"
    "Platforms/CranePkg"
)
if [ -n "${CFG_EXTRA_SUBMODULES}" ]; then
    for extra_sm in ${CFG_EXTRA_SUBMODULES}; do
        SUBMODS+=("${extra_sm}")
    done
fi
NEED_SETUP=0
for sm in "${SUBMODS[@]}"; do
    if [ ! -e "${sm}/.git" ]; then
        NEED_SETUP=1
        break
    fi
done

if [ "${NEED_SETUP}" -eq 1 ]; then
    if ! python3 "${CFG_PLATFORM_BUILD}" --setup; then
        echo "stuart --setup returned non-zero; falling back to per-submodule init..."
        for sm in "${SUBMODS[@]}"; do
            if [ ! -e "${sm}/.git" ]; then
                git submodule update --init --depth 1 "${sm}" || git submodule update --init "${sm}"
            fi
        done
        git submodule update --init --recursive --depth 1 MU_BASECORE Common/MU Common/MU_OEM_SAMPLE Features/CONFIG Features/DFCI || \
            git submodule update --init --recursive MU_BASECORE Common/MU Common/MU_OEM_SAMPLE Features/CONFIG Features/DFCI
    fi
fi

echo "[4/6] Running stuart_update (if extdeps missing) and checking BaseTools..."
if [ ! -d "MU_BASECORE/BaseTools/Bin/Mu-Basetools_extdep" ] || [ "${FORCE_UPDATE:-0}" -eq 1 ]; then
    python3 "${CFG_PLATFORM_BUILD}" --update
fi
if [ ! -x "MU_BASECORE/BaseTools/Source/C/bin/GenFv" ]; then
    make -C MU_BASECORE/BaseTools -j"$(nproc)"
fi

echo "[5/6] Building BootShim (mode=${CFG_BOOTSHIM_MODE}, UEFI_BASE=${CFG_BOOTSHIM_BASE}, UEFI_SIZE=${CFG_BOOTSHIM_SIZE})..."
BOOTSHIM_SPEC="${CFG_BOOTSHIM_MODE}:${CFG_BOOTSHIM_BASE}:${CFG_BOOTSHIM_SIZE}:${CFG_BOOTSHIM_SRC}"
BOOTSHIM_SPEC_FILE="BootShim/.last_bootshim_spec"
BOOTSHIM_BIN="BootShim/BootShim.bin"
if [ "${CFG_BOOTSHIM_MODE}" = "custom_asm" ]; then
    mkdir -p "Build/${CFG_PACKAGE}"
    "${REAL_CLANG_BIN%/}/clang" --target=aarch64-linux-gnu -c \
        "${CFG_BOOTSHIM_SRC}" \
        -o "Build/${CFG_PACKAGE}/BootShim_custom.elf" \
        -DUEFI_BASE="${CFG_BOOTSHIM_BASE}" -DUEFI_SIZE="${CFG_BOOTSHIM_SIZE}"
    "${REAL_CLANG_BIN%/}/llvm-objcopy" -O binary \
        "Build/${CFG_PACKAGE}/BootShim_custom.elf" "Build/${CFG_PACKAGE}/BootShim_custom.bin"
    BOOTSHIM_BIN="Build/${CFG_PACKAGE}/BootShim_custom.bin"
else
    if [ "${NEED_CLEAN}" -eq 0 ] && [ -f "BootShim/BootShim.bin" ] && \
       [ -f "${BOOTSHIM_SPEC_FILE}" ] && \
       [ "$(cat "${BOOTSHIM_SPEC_FILE}")" = "${BOOTSHIM_SPEC}" ]; then
        echo "Incremental mode: BootShim/BootShim.bin matches ${BOOTSHIM_SPEC}, skipping BootShim rebuild."
    else
        chmod +x build_boot_shim.sh
        ./build_boot_shim.sh -b "${CFG_BOOTSHIM_BASE}" -s "${CFG_BOOTSHIM_SIZE}"
        printf '%s\n' "${BOOTSHIM_SPEC}" > "${BOOTSHIM_SPEC_FILE}"
    fi
fi
ls -la "${BOOTSHIM_BIN}"

echo "[6/6] Building ${CFG_PACKAGE} for ${TARGET_DEVICE} (BootImg v${CFG_BOOTIMG_HV})..."
LAST_DEV_FILE="Build/${CFG_PACKAGE}/.last_target_device"
if [ -d "Build/${CFG_PACKAGE}" ]; then
    if [ "${NEED_CLEAN}" -eq 1 ]; then
        rm -rf "Build/${CFG_PACKAGE}"
    elif [ ! -f "${LAST_DEV_FILE}" ] || [ "$(cat "${LAST_DEV_FILE}")" != "${TARGET_DEVICE}" ]; then
        echo "Target device switched ($(cat "${LAST_DEV_FILE}" 2>/dev/null || echo 'unknown') -> ${TARGET_DEVICE}); cleaning Build/${CFG_PACKAGE} to prevent stale AutoGen/OemPlatformLib cache..."
        rm -rf "Build/${CFG_PACKAGE}"
    fi
fi

python3 "${CFG_PLATFORM_BUILD}" "TARGET=${BUILD_TARGET}" "TARGET_DEVICE=${TARGET_DEVICE}"
mkdir -p "Build/${CFG_PACKAGE}"
printf '%s\n' "${TARGET_DEVICE}" > "${LAST_DEV_FILE}"

FD_PATH="Build/${CFG_PACKAGE}/${BUILD_TARGET}_CLANGPDB/FV/${CFG_FD_FILENAME}"
if [ ! -f "${FD_PATH}" ]; then
    echo "ERROR: Expected FD not found: ${FD_PATH}" >&2
    exit 1
fi
cp -f "${FD_PATH}" "${INTERMEDIATES_OUT}/${CFG_INTERM_FD}"
if [ -n "${CFG_INTERM_DTB_SRC}" ] && [ -f "${CFG_INTERM_DTB_SRC}" ]; then
    cp -f "${CFG_INTERM_DTB_SRC}" "${INTERMEDIATES_OUT}/${CFG_INTERM_DTB_DST}"
fi

PACKED_IMG="Build/${CFG_PACKAGE}/${TARGET_DEVICE}_v${CFG_BOOTIMG_HV}.img"
if [ "${CFG_BOOTIMG_PAYLOAD_MODE}" = "gzip_shim_fd_plus_dtb" ]; then
    if [ -z "${CFG_BOOTIMG_APPEND_DTB}" ] || [ ! -f "${CFG_BOOTIMG_APPEND_DTB}" ]; then
        echo "ERROR: Missing append_dtb for gzip_shim_fd_plus_dtb: ${CFG_BOOTIMG_APPEND_DTB}" >&2
        exit 1
    fi
    PAYLOAD_BIN="Build/${CFG_PACKAGE}/${TARGET_DEVICE}_payload.bin"
    python3 - "${BOOTSHIM_BIN}" "${FD_PATH}" "${CFG_BOOTIMG_APPEND_DTB}" "${PAYLOAD_BIN}" <<'EOF'
import gzip, sys
shim = open(sys.argv[1], "rb").read()
fd = open(sys.argv[2], "rb").read()
dtb = open(sys.argv[3], "rb").read()
gz = gzip.compress(shim + fd, compresslevel=9)
with open(sys.argv[4], "wb") as f:
    f.write(gz)
    f.write(dtb)
EOF
    python3 PythonLibs/mkbootimg.py \
        --header_version "${CFG_BOOTIMG_HV}" \
        --kernel "${PAYLOAD_BIN}" \
        -o "${PACKED_IMG}" \
        --pagesize "${CFG_BOOTIMG_PAGESIZE}" \
        --os_version "${CFG_BOOTIMG_OS_VER}" \
        --os_patch_level "${CFG_BOOTIMG_OS_PATCH}"
else
    python3 PythonLibs/mkbootimg.py \
        --header_version "${CFG_BOOTIMG_HV}" \
        --kernel "Build/${CFG_PACKAGE}/bootpayload.bin" \
        -o "${PACKED_IMG}" \
        --pagesize "${CFG_BOOTIMG_PAGESIZE}" \
        --os_version "${CFG_BOOTIMG_OS_VER}" \
        --os_patch_level "${CFG_BOOTIMG_OS_PATCH}"
fi

# Clean stale legacy flat outputs in output/
rm -f "${OUT_DIR}"/uefi_tb522_nosb_v*.img \
      "${OUT_DIR}/uefi_rm10_repro_v3.img" \
      "${OUT_DIR}"/SM8750_EFI_*_NOSB.fd \
      "${OUT_DIR}/tb522_sm8750_mojito.dtb" \
      "${OUT_DIR}/pabl_ota_bridge.zip" \
      "${OUT_DIR}/update.json" \
      "${OUT_DIR}/verification_report.json" 2>/dev/null || true

cp -f "${PACKED_IMG}" "${IMAGES_OUT}/${CFG_OUTPUT_IMG}"

if [ "${BUILD_MODULE:-1}" -eq 1 ]; then
    echo "[7/7] Building Android OTA Bridge module (if NDK available)..."
    if [ -n "${NDK_BIN:-}" ] || \
       [ -d "/home/user/ndk/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin" ] || \
       [ -n "${ANDROID_NDK_LATEST_HOME:-}" ] || \
       [ -n "${ANDROID_NDK_HOME:-}" ] || \
       [ -d "/usr/local/lib/android/sdk/ndk" ]; then
        bash "${REPO_WIN}/android_ota/build_module.sh"
        cp -f "${REPO_WIN}/android_ota/output/pabl_ota_bridge.zip" "${COMMON_OUT}/pabl_ota_bridge.zip"
    else
        echo "WARN: Android NDK not found; skipping android_ota/build_module.sh." >&2
    fi
fi

GEN_UPDATE_JSON="${GENERATE_UPDATE_JSON:-${CFG_RELEASE_GEN_UPDATE_JSON}}"
if [ "${GEN_UPDATE_JSON}" -eq 1 ]; then
    echo "[8/8] Generating ${PRODUCT_OUT}/update.json..."
    python3 "${REPO_WIN}/scripts/generate_update_json.py" \
        --device-spec "${CFG_SOC}/${CFG_DEVICE}" \
        --pabl-img "${IMAGES_OUT}/${CFG_OUTPUT_IMG}" \
        --out "${PRODUCT_OUT}/update.json"
fi

echo "=== BUILD COMPLETE (${BUILD_SOC}/${TARGET_DEVICE}) ==="
echo "Images:        ${IMAGES_OUT}"
ls -lh "${IMAGES_OUT}"
echo "Intermediates: ${INTERMEDIATES_OUT}"
ls -lh "${INTERMEDIATES_OUT}"
echo "Common:        ${COMMON_OUT}"
ls -lh "${COMMON_OUT}"
if [ -f "${PRODUCT_OUT}/update.json" ]; then
    echo "Manifest:      ${PRODUCT_OUT}/update.json"
fi
