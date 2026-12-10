#!/usr/bin/env bash
# ==============================================================================
# Anertia — Pure Native macOS Zero-Wine WDK Cross-Compiler & Signer
#
# Cross-compiles, links (/DRIVER /SUBSYSTEM:NATIVE /INTEGRITYCHECK), and
# Authenticode-signs BOTH ARM64 (aarch64-pc-windows-msvc) and x64
# (x86_64-pc-windows-msvc) anertia.sys + companion Windows Go tools
# (anertia-ctl.exe, anertia-svc.exe) + single-file Win32/WinPE GUI installers
# (Anertia-Setup-arm64.exe, Anertia-Setup-x64.exe) directly on Apple Silicon /
# Intel macOS in ~1-2 seconds — zero Wine, zero Mono, zero NuGet CLI!
#
# Usage:
#   ./scripts/build_mac_native.sh [arm64|x64|all]   (default: all)
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

TARGET_MODE="${1:-all}"
case "${TARGET_MODE}" in
  arm64|ARM64) TARGET_ARCHS=("arm64") ;;
  x64|X64|amd64|AMD64) TARGET_ARCHS=("x64") ;;
  all|ALL) TARGET_ARCHS=("arm64" "x64") ;;
  -h|--help)
    echo "Usage: $0 [arm64|x64|all]"
    echo "Env overrides:"
    echo "  ANERTIA_WDK_CACHE     Cache dir for WDK/SDK NuGet & test cert (default: \$HOME/.cache/anertia-wdk)"
    echo "  DRIVER_VERSION        INF DriverVer version string (default: 1.2.1.0)"
    echo "  SKIP_GO               Set to 1 to skip building Go .exe tools (default: 0)"
    exit 0
    ;;
  *)
    echo "Error: unknown target '${TARGET_MODE}'. Expected: arm64 | x64 | all" >&2
    exit 1
    ;;
esac

CACHE_ROOT="${ANERTIA_WDK_CACHE:-${HOME}/.cache/anertia-wdk}"
NUPKG_DIR="${CACHE_ROOT}/nupkg"
PKGS_DIR="${CACHE_ROOT}/pkgs"
CERT_DIR="${CACHE_ROOT}/cert"
DRIVER_VERSION="${DRIVER_VERSION:-1.2.1.0}"
PFX_PASS="${ANERTIA_PFX_PASS:-anertia}"
GUI_PAYLOAD_DIR="${ROOT_DIR}/cmd/anertia-gui/payload"

clean_gui_payload() {
  if [ -d "${GUI_PAYLOAD_DIR}" ]; then
    rm -f \
      "${GUI_PAYLOAD_DIR}"/*.sys \
      "${GUI_PAYLOAD_DIR}"/*.exe \
      "${GUI_PAYLOAD_DIR}"/*.inf \
      "${GUI_PAYLOAD_DIR}"/*.cer \
      "${GUI_PAYLOAD_DIR}"/*.cat
  fi
}
trap clean_gui_payload EXIT

# ------------------------------------------------------------------------------
# 1. Resolve / Auto-Install Native macOS LLVM + LLD + osslsigncode Toolchain
# ------------------------------------------------------------------------------
resolve_tool() {
  local cand
  for cand in "$@"; do
    if [ -n "${cand}" ] && [ -x "${cand}" ]; then
      printf '%s\n' "${cand}"
      return 0
    fi
  done
  return 1
}

find_toolchain() {
  CLANG_CL="$(resolve_tool \
    "/opt/homebrew/opt/llvm/bin/clang-cl" \
    "/usr/local/opt/llvm/bin/clang-cl" \
    "$(command -v clang-cl 2>/dev/null || true)")" || CLANG_CL=""

  LLD_LINK="$(resolve_tool \
    "/opt/homebrew/opt/llvm/bin/lld-link" \
    "/opt/homebrew/opt/lld/bin/lld-link" \
    "/opt/homebrew/bin/lld-link" \
    "/usr/local/opt/lld/bin/lld-link" \
    "/usr/local/opt/llvm/bin/lld-link" \
    "$(command -v lld-link 2>/dev/null || true)")" || LLD_LINK=""

  OSSLSIGNCODE="$(resolve_tool \
    "/opt/homebrew/bin/osslsigncode" \
    "/usr/local/bin/osslsigncode" \
    "$(command -v osslsigncode 2>/dev/null || true)")" || OSSLSIGNCODE=""
}

find_toolchain

if [ -z "${CLANG_CL}" ] || [ -z "${LLD_LINK}" ] || [ -z "${OSSLSIGNCODE}" ]; then
  if ! command -v brew >/dev/null 2>&1; then
    echo "Error: missing native toolchain (clang-cl='${CLANG_CL}', lld-link='${LLD_LINK}', osslsigncode='${OSSLSIGNCODE}') and Homebrew not found." >&2
    exit 1
  fi
  MISSING_FORMULAS=()
  [ -z "${CLANG_CL}" ]     && MISSING_FORMULAS+=("llvm")
  [ -z "${LLD_LINK}" ]     && MISSING_FORMULAS+=("lld")
  [ -z "${OSSLSIGNCODE}" ] && MISSING_FORMULAS+=("osslsigncode")
  echo "[toolchain] Installing missing Homebrew formulas: ${MISSING_FORMULAS[*]} ..."
  brew install "${MISSING_FORMULAS[@]}"
  find_toolchain
fi

if [ -z "${CLANG_CL}" ] || [ -z "${LLD_LINK}" ] || [ -z "${OSSLSIGNCODE}" ]; then
  echo "Error: failed to locate clang-cl, lld-link, or osslsigncode after brew install." >&2
  exit 1
fi

OPENSSL_BIN="$(resolve_tool \
  "/opt/homebrew/opt/openssl@3/bin/openssl" \
  "/opt/homebrew/bin/openssl" \
  "/usr/local/opt/openssl@3/bin/openssl" \
  "$(command -v openssl 2>/dev/null || true)")"

for req_cmd in curl unzip go; do
  if ! command -v "${req_cmd}" >/dev/null 2>&1; then
    echo "Error: required command '${req_cmd}' not found in PATH." >&2
    exit 1
  fi
done

# ------------------------------------------------------------------------------
# 2. Zero-Mono / Zero-NuGet-CLI Official Microsoft WDK & SDK Fetcher
#    (.nupkg packages from NuGet v2 API are standard ZIP archives)
# ------------------------------------------------------------------------------
mkdir -p "${NUPKG_DIR}" "${PKGS_DIR}" "${CERT_DIR}"

pkg_ready() {
  local pkg="$1"
  local base="${PKGS_DIR}/${pkg}/c"
  case "${pkg}" in
    Microsoft.Windows.WDK.x64)
      compgen -G "${base}/Include/*/km/ntddk.h" >/dev/null &&
      compgen -G "${base}/Lib/*/km/x64/ntoskrnl.lib" >/dev/null
      ;;
    Microsoft.Windows.WDK.arm64)
      compgen -G "${base}/Include/*/km/ntddk.h" >/dev/null &&
      (compgen -G "${base}/Lib/*/km/ARM64/ntoskrnl.lib" >/dev/null ||
       compgen -G "${base}/Lib/*/km/arm64/ntoskrnl.lib" >/dev/null)
      ;;
    Microsoft.Windows.SDK.CPP)
      compgen -G "${base}/Include/*/shared/ntdef.h" >/dev/null
      ;;
  esac
}

fetch_and_extract_pkg() {
  local pkg="$1"
  local nupkg="${NUPKG_DIR}/${pkg}.nupkg"
  local dest="${PKGS_DIR}/${pkg}"
  if [ ! -s "${nupkg}" ]; then
    echo "[wdk-cache] Downloading ${pkg} from NuGet ..."
    curl -fsSL --retry 3 --retry-delay 2 \
      "https://www.nuget.org/api/v2/package/${pkg}" \
      -o "${nupkg}.part"
    mv -f "${nupkg}.part" "${nupkg}"
  fi
  echo "[wdk-cache] Extracting ${pkg} ..."
  rm -rf "${dest}.tmp"
  mkdir -p "${dest}.tmp"
  unzip -qo "${nupkg}" -d "${dest}.tmp"
  rm -rf "${dest}"
  mv "${dest}.tmp" "${dest}"
}

NEEDED_PKGS=("Microsoft.Windows.SDK.CPP")
for arch in "${TARGET_ARCHS[@]}"; do
  if [ "${arch}" = "arm64" ]; then
    NEEDED_PKGS+=("Microsoft.Windows.WDK.arm64")
  else
    NEEDED_PKGS+=("Microsoft.Windows.WDK.x64")
  fi
done

DL_PIDS=()
for pkg in "${NEEDED_PKGS[@]}"; do
  if ! pkg_ready "${pkg}"; then
    fetch_and_extract_pkg "${pkg}" &
    DL_PIDS+=("$!")
  fi
done
if [ "${#DL_PIDS[@]}" -gt 0 ]; then
  for pid in "${DL_PIDS[@]}"; do
    wait "${pid}"
  done
fi

latest_ver_dir() {
  local parent="$1"
  find "${parent}" -mindepth 1 -maxdepth 1 -type d -name "10.0.*" | sort | tail -n 1
}

SDK_INC_VER_DIR="$(latest_ver_dir "${PKGS_DIR}/Microsoft.Windows.SDK.CPP/c/Include")"
if [ -z "${SDK_INC_VER_DIR}" ] || [ ! -f "${SDK_INC_VER_DIR}/shared/ntdef.h" ]; then
  echo "Error: SDK shared headers (ntdef.h) not found under ${PKGS_DIR}/Microsoft.Windows.SDK.CPP" >&2
  exit 1
fi
SDK_SHARED_INC="${SDK_INC_VER_DIR}/shared"

# ------------------------------------------------------------------------------
# 3. Persistent 5-Year Self-Signed Code-Signing Keypair ($CACHE_ROOT/cert)
# ------------------------------------------------------------------------------
CERT_KEY="${CERT_DIR}/AnertiaTest.key"
CERT_PEM="${CERT_DIR}/AnertiaTest.pem"
CERT_CER="${CERT_DIR}/AnertiaTest.cer"
CERT_PFX="${CERT_DIR}/AnertiaTest.pfx"

if [ ! -s "${CERT_KEY}" ] || [ ! -s "${CERT_PEM}" ] || [ ! -s "${CERT_CER}" ] || [ ! -s "${CERT_PFX}" ]; then
  echo "[cert] Generating persistent 5-year Code-Signing certificate in ${CERT_DIR} ..."
  CNF_TMP="${CERT_DIR}/codesign.cnf"
  cat > "${CNF_TMP}" <<'EOF'
[ req ]
default_bits       = 2048
distinguished_name = req_dn
x509_extensions    = v3_codesign
prompt             = no

[ req_dn ]
CN = Anertia Test Root CA

[ v3_codesign ]
subjectKeyIdentifier   = hash
authorityKeyIdentifier = keyid:always,issuer
keyUsage               = critical, digitalSignature
extendedKeyUsage       = codeSigning
EOF

  "${OPENSSL_BIN}" req -x509 -newkey rsa:2048 -nodes -sha256 -days 1825 \
    -config "${CNF_TMP}" \
    -keyout "${CERT_KEY}" \
    -out "${CERT_PEM}" >/dev/null 2>&1

  "${OPENSSL_BIN}" x509 -in "${CERT_PEM}" -outform DER -out "${CERT_CER}"

  "${OPENSSL_BIN}" pkcs12 -export \
    -inkey "${CERT_KEY}" \
    -in "${CERT_PEM}" \
    -name "Anertia Test Root CA" \
    -passout "pass:${PFX_PASS}" \
    -out "${CERT_PFX}" >/dev/null 2>&1

  chmod 600 "${CERT_KEY}" "${CERT_PFX}"
fi

CERT_THUMBPRINT="$("${OPENSSL_BIN}" x509 -in "${CERT_PEM}" -noout -fingerprint -sha1 | sed 's/^.*=//; s/://g')"

# ------------------------------------------------------------------------------
# 4. Compile, Link, Sign, Cryptographically Verify & Stage Driver Packages
# ------------------------------------------------------------------------------
SOURCES=(
  "${ROOT_DIR}/core/cache_core.c"
  "${ROOT_DIR}/core/ml_cache.c"
  "${ROOT_DIR}/core/cow_log.c"
  "${ROOT_DIR}/core/hotpack.c"
  "${ROOT_DIR}/driver/disk_probe.c"
  "${ROOT_DIR}/driver/io_path.c"
  "${ROOT_DIR}/driver/mem_watch.c"
  "${ROOT_DIR}/driver/ioctl_api.c"
  "${ROOT_DIR}/driver/driver.c"
)

UTC_DATE="$(TZ=UTC date +%m/%d/%Y)"

resolve_ci_file() {
  local dir="$1"
  local want="$2"
  local found
  found="$(find "${dir}" -maxdepth 1 -type f -iname "${want}" | head -n 1)"
  if [ -z "${found}" ]; then
    echo "Error: required library '${want}' not found in ${dir}" >&2
    exit 1
  fi
  printf '%s\n' "${found}"
}

build_one_arch() {
  local arch="$1"
  local target_triple machine_flag go_arch wdk_pkg km_arch_dir
  local arch_defs=()

  if [ "${arch}" = "arm64" ]; then
    target_triple="aarch64-pc-windows-msvc"
    arch_defs=("-D_ARM64_" "-DARM64")
    machine_flag="ARM64"
    go_arch="arm64"
    wdk_pkg="${PKGS_DIR}/Microsoft.Windows.WDK.arm64"
  else
    target_triple="x86_64-pc-windows-msvc"
    arch_defs=("-D_AMD64_" "-DAMD64")
    machine_flag="X64"
    go_arch="amd64"
    wdk_pkg="${PKGS_DIR}/Microsoft.Windows.WDK.x64"
  fi

  local wdk_inc_ver wdk_lib_ver
  wdk_inc_ver="$(latest_ver_dir "${wdk_pkg}/c/Include")"
  wdk_lib_ver="$(latest_ver_dir "${wdk_pkg}/c/Lib")"

  local wdk_km_inc="${wdk_inc_ver}/km"
  local wdk_shared_inc="${wdk_inc_ver}/shared"
  local wdk_crt_inc="${wdk_inc_ver}/km/crt"

  km_arch_dir="$(find "${wdk_lib_ver}/km" -mindepth 1 -maxdepth 1 -type d -iname "${arch}" | head -n 1)"
  if [ -z "${km_arch_dir}" ] || [ ! -f "${wdk_km_inc}/ntddk.h" ]; then
    echo "Error: WDK headers/libs for ${arch} missing under ${wdk_pkg}" >&2
    exit 1
  fi

  local lib_ntoskrnl lib_hal lib_wdmsec lib_boff extra_libs=()
  lib_ntoskrnl="$(resolve_ci_file "${km_arch_dir}" "ntoskrnl.lib")"
  lib_hal="$(resolve_ci_file "${km_arch_dir}" "hal.lib")"
  lib_wdmsec="$(resolve_ci_file "${km_arch_dir}" "wdmsec.lib")"
  lib_boff="$(resolve_ci_file "${km_arch_dir}" "bufferoverflowfastfailk.lib")"
  if [ "${arch}" = "arm64" ]; then
    # WDK ARM64 wdmsec.lib references __security_push_cookie / __security_pop_cookie
    # provided by Microsoft's kernel CRT runtime library libcntpr.lib.
    extra_libs+=("$(resolve_ci_file "${km_arch_dir}" "libcntpr.lib")")
  fi

  local obj_dir="${ROOT_DIR}/build/mac_obj_${arch}"
  local dist_dir="${ROOT_DIR}/dist/mac-${arch}"
  rm -rf "${obj_dir}" "${dist_dir}"
  mkdir -p "${obj_dir}" "${dist_dir}"

  echo "=== [${arch}] Compiling ${#SOURCES[@]} kernel translation units (${target_triple}) ==="
  local objs=()
  local compile_pids=()
  local src base obj
  for src in "${SOURCES[@]}"; do
    base="$(basename "${src}" .c)"
    obj="${obj_dir}/${base}.obj"
    objs+=("${obj}")
    local extra_cc_flags=()
    if [ "${base}" = "ml_cache" ]; then
      if [ "${arch}" = "arm64" ]; then
        extra_cc_flags+=("-mgeneral-regs-only")
      else
        extra_cc_flags+=("-mno-implicit-float" "-mno-sse" "-mno-sse2" "-mno-mmx" "-mno-avx")
      fi
    fi
    "${CLANG_CL}" \
      "--target=${target_triple}" \
      /nologo /c /kernel /W4 /WX /O2 /Oi /GS /Zp8 /Gy /Zl \
      "${arch_defs[@]}" \
      ${extra_cc_flags[@]+"${extra_cc_flags[@]}"} \
      -DWINNT=1 -D_WIN32_WINNT=0x0A00 -DNTDDI_VERSION=0x0A000006 -DPOOL_NX_OPTIN=1 \
      -Wframe-larger-than=1024 \
      -Wno-nonportable-include-path -Wno-pragma-pack -Wno-microsoft-anon-tag \
      -imsvc "${wdk_km_inc}" \
      -imsvc "${wdk_shared_inc}" \
      -imsvc "${SDK_SHARED_INC}" \
      -imsvc "${wdk_crt_inc}" \
      "-Fo${obj}" -- "${src}" &
    compile_pids+=("$!")
  done

  # Build Windows Go binaries concurrently while clang-cl compiles the 8 C files!
  local go_pid=""
  if [ "${SKIP_GO:-0}" != "1" ]; then
    (
      cd "${ROOT_DIR}/cmd"
      CGO_ENABLED=0 GOOS=windows GOARCH="${go_arch}" \
        go build -trimpath -ldflags="-s -w" -o "${dist_dir}/" ./anertia-ctl ./anertia-svc
    ) &
    go_pid="$!"
  fi

  local pid
  for pid in "${compile_pids[@]}"; do
    wait "${pid}"
  done

  local unsigned_sys="${obj_dir}/anertia.unsigned.sys"
  local signed_sys="${dist_dir}/anertia.sys"

  echo "=== [${arch}] Linking ${signed_sys} (/SUBSYSTEM:NATIVE /INTEGRITYCHECK) ==="
  "${LLD_LINK}" \
    /nologo \
    /DRIVER \
    /SUBSYSTEM:NATIVE,10.00 \
    "/MACHINE:${machine_flag}" \
    /ENTRY:GsDriverEntry \
    /INTEGRITYCHECK \
    /NODEFAULTLIB \
    /OPT:REF /OPT:ICF \
    /RELEASE \
    "/MERGE:_TEXT=.text;_PAGE=PAGE" \
    "-out:${unsigned_sys}" \
    "${objs[@]}" \
    "${lib_ntoskrnl}" \
    "${lib_hal}" \
    "${lib_wdmsec}" \
    "${lib_boff}" \
    ${extra_libs[@]+"${extra_libs[@]}"}

  echo "=== [${arch}] Authenticode signing & verifying anertia.sys ==="
  "${OSSLSIGNCODE}" sign \
    -pkcs12 "${CERT_PFX}" \
    -pass "${PFX_PASS}" \
    -n "Anertia Zero-Inertia Kernel Storage Engine" \
    -h sha256 \
    -in "${unsigned_sys}" \
    -out "${signed_sys}" >/dev/null

  "${OSSLSIGNCODE}" verify \
    -CAfile "${CERT_PEM}" \
    -in "${signed_sys}" >/dev/null

  if [ -n "${go_pid}" ]; then
    wait "${go_pid}"
  fi

  # Stage stamped INF, test-signing DER certificate, and helper .cmd / .ps1 scripts
  sed "s|^DriverVer[[:space:]]*=.*$|DriverVer   = ${UTC_DATE},${DRIVER_VERSION}|" \
    "${ROOT_DIR}/driver/anertia.inf" > "${dist_dir}/anertia.inf"
  cp "${CERT_CER}" "${dist_dir}/AnertiaTest.cer"
  cp "${ROOT_DIR}/scripts/"*.cmd "${dist_dir}/"
  cp "${ROOT_DIR}/scripts/"*.ps1 "${dist_dir}/"

  # Build & Authenticode-sign single-file self-contained Setup GUI (Live + WinPE)
  if [ "${SKIP_GO:-0}" != "1" ] && [ -d "${ROOT_DIR}/cmd/anertia-gui" ]; then
    echo "=== [${arch}] Building & signing self-contained GUI installer Anertia-Setup-${arch}.exe ==="
    clean_gui_payload
    mkdir -p "${GUI_PAYLOAD_DIR}"
    cp "${dist_dir}/anertia.sys" \
       "${dist_dir}/anertia-ctl.exe" \
       "${dist_dir}/anertia-svc.exe" \
       "${dist_dir}/anertia.inf" \
       "${dist_dir}/AnertiaTest.cer" \
       "${GUI_PAYLOAD_DIR}/"

    local unsigned_setup="${obj_dir}/Anertia-Setup-${arch}.unsigned.exe"
    local signed_setup="${dist_dir}/Anertia-Setup-${arch}.exe"
    local zig_target="x86_64-windows-gnu"
    if [ "${go_arch}" = "arm64" ]; then
      zig_target="aarch64-windows-gnu"
    fi
    (
      cd "${ROOT_DIR}/cmd"
      CGO_ENABLED=1 GOOS=windows GOARCH="${go_arch}" \
        CC="zig cc -target ${zig_target}" \
        CXX="zig c++ -target ${zig_target}" \
        go build -trimpath -ldflags="-H=windowsgui -s -w -extldflags=-Wl,--subsystem,windows" -o "${unsigned_setup}" ./anertia-gui
    )
    clean_gui_payload

    "${OSSLSIGNCODE}" sign \
      -pkcs12 "${CERT_PFX}" \
      -pass "${PFX_PASS}" \
      -n "Anertia Zero-Inertia Kernel Engine Setup v1.2.1" \
      -h sha256 \
      -in "${unsigned_setup}" \
      -out "${signed_setup}" >/dev/null

    "${OSSLSIGNCODE}" verify \
      -CAfile "${CERT_PEM}" \
      -in "${signed_setup}" >/dev/null
  fi

  echo "=== [${arch}] Package ready: ${dist_dir} (Cert SHA1: ${CERT_THUMBPRINT}) ==="
  ls -lh "${dist_dir}"
}

for arch in "${TARGET_ARCHS[@]}"; do
  build_one_arch "${arch}"
done
