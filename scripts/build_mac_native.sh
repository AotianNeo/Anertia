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
    echo "  DRIVER_VERSION        INF DriverVer version string (default: 1.2.2.0)"
    echo "  GO_WIN7_ROOT          go-legacy-win7 GOROOT for Win7-compatible x64 EXEs (default: \$HOME/sdk/go-legacy-win7-1.27.5-1)"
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
DRIVER_VERSION="${DRIVER_VERSION:-1.2.2.0}"
GO_WIN7_ROOT="${GO_WIN7_ROOT:-${HOME}/sdk/go-legacy-win7-1.27.5-1}"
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

  CLANG_BIN="$(resolve_tool \
    "/opt/homebrew/opt/llvm/bin/clang" \
    "/usr/local/opt/llvm/bin/clang" \
    "$(command -v clang 2>/dev/null || true)")" || CLANG_BIN=""

  CLANGXX_BIN="$(resolve_tool \
    "/opt/homebrew/opt/llvm/bin/clang++" \
    "/usr/local/opt/llvm/bin/clang++" \
    "$(command -v clang++ 2>/dev/null || true)")" || CLANGXX_BIN=""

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

  LLVM_OBJDUMP="$(resolve_tool \
    "/opt/homebrew/opt/llvm/bin/llvm-objdump" \
    "/usr/local/opt/llvm/bin/llvm-objdump" \
    "$(command -v llvm-objdump 2>/dev/null || true)")" || LLVM_OBJDUMP=""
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
# 2.5 Zero-UCRT msvcrt.dll Sysroot (llvm-mingw-20261202-msvcrt) for Win7 x64 GUI
# ------------------------------------------------------------------------------
LLVM_MINGW_TAG="20261202"
LLVM_MINGW_ZIP="${CACHE_ROOT}/llvm-mingw-${LLVM_MINGW_TAG}-msvcrt-x86_64.zip"
LLVM_MINGW_SYSROOT="${CACHE_ROOT}/llvm-mingw-msvcrt"
LLVM_MINGW_CC_WRAP="${LLVM_MINGW_SYSROOT}/bin-mac/cc"
LLVM_MINGW_CXX_WRAP="${LLVM_MINGW_SYSROOT}/bin-mac/cxx"

ensure_llvm_mingw_msvcrt() {
  if [ ! -f "${LLVM_MINGW_SYSROOT}/x86_64-w64-mingw32/lib/libmsvcrt.a" ] || \
     [ ! -d "${LLVM_MINGW_SYSROOT}/include/c++/v1" ]; then
    if [ ! -s "${LLVM_MINGW_ZIP}" ]; then
      echo "[msvcrt-sysroot] Downloading llvm-mingw-${LLVM_MINGW_TAG}-msvcrt-x86_64.zip ..."
      curl -fsSL --retry 3 --retry-delay 2 \
        "https://github.com/mstorsjo/llvm-mingw/releases/download/${LLVM_MINGW_TAG}/llvm-mingw-${LLVM_MINGW_TAG}-msvcrt-x86_64.zip" \
        -o "${LLVM_MINGW_ZIP}.part"
      mv -f "${LLVM_MINGW_ZIP}.part" "${LLVM_MINGW_ZIP}"
    fi
    echo "[msvcrt-sysroot] Extracting x86_64 msvcrt headers & libraries ..."
    rm -rf "${LLVM_MINGW_SYSROOT}.tmp"
    mkdir -p "${LLVM_MINGW_SYSROOT}.tmp"
    unzip -qo "${LLVM_MINGW_ZIP}" \
      "llvm-mingw-${LLVM_MINGW_TAG}-msvcrt-x86_64/x86_64-w64-mingw32/*" \
      "llvm-mingw-${LLVM_MINGW_TAG}-msvcrt-x86_64/include/*" \
      "llvm-mingw-${LLVM_MINGW_TAG}-msvcrt-x86_64/lib/clang/*/lib/windows/*x86_64*" \
      -d "${LLVM_MINGW_SYSROOT}.tmp"
    rm -rf "${LLVM_MINGW_SYSROOT}"
    mv "${LLVM_MINGW_SYSROOT}.tmp/llvm-mingw-${LLVM_MINGW_TAG}-msvcrt-x86_64" "${LLVM_MINGW_SYSROOT}"
    rm -rf "${LLVM_MINGW_SYSROOT}.tmp"
  fi

  local res_dir host_res
  res_dir="$(find "${LLVM_MINGW_SYSROOT}/lib/clang" -mindepth 1 -maxdepth 1 -type d | sort | tail -n 1)"
  host_res="$("${CLANG_BIN}" --print-resource-dir)"
  mkdir -p "${res_dir}/lib/x86_64-w64-windows-gnu" "${LLVM_MINGW_SYSROOT}/bin-mac"
  ln -sf ../windows/libclang_rt.builtins-x86_64.a "${res_dir}/lib/x86_64-w64-windows-gnu/libclang_rt.builtins.a"
  ln -sfn "${host_res}/include" "${res_dir}/include"

  cat > "${LLVM_MINGW_CC_WRAP}" <<EOF
#!/usr/bin/env bash
exec "${CLANG_BIN}" --target=x86_64-w64-mingw32 --sysroot="${LLVM_MINGW_SYSROOT}" -resource-dir="${res_dir}" -fuse-ld=lld -rtlib=compiler-rt -unwindlib=libunwind -Wno-unused-command-line-argument -isystem "${LLVM_MINGW_SYSROOT}/include" -L"${LLVM_MINGW_SYSROOT}/x86_64-w64-mingw32/lib" "\$@"
EOF
  cat > "${LLVM_MINGW_CXX_WRAP}" <<EOF
#!/usr/bin/env bash
exec "${CLANGXX_BIN}" --target=x86_64-w64-mingw32 --sysroot="${LLVM_MINGW_SYSROOT}" -resource-dir="${res_dir}" -fuse-ld=lld -rtlib=compiler-rt -unwindlib=libunwind -stdlib=libc++ -Wno-unused-command-line-argument -isystem "${LLVM_MINGW_SYSROOT}/include/c++/v1" -isystem "${LLVM_MINGW_SYSROOT}/include" -L"${LLVM_MINGW_SYSROOT}/x86_64-w64-mingw32/lib" -static-libstdc++ -static-libgcc "\$@"
EOF
  chmod +x "${LLVM_MINGW_CC_WRAP}" "${LLVM_MINGW_CXX_WRAP}"
}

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
  local target_triple machine_flag go_arch wdk_pkg km_arch_dir subsys_flag boff_name
  local arch_defs=()
  local nt_defs=()

  if [ "${arch}" = "arm64" ]; then
    target_triple="aarch64-pc-windows-msvc"
    arch_defs=("-D_ARM64_" "-DARM64")
    nt_defs=("-DWINNT=1" "-D_WIN32_WINNT=0x0A00" "-DNTDDI_VERSION=0x0A000006" "-DPOOL_NX_OPTIN=1")
    machine_flag="ARM64"
    subsys_flag="/SUBSYSTEM:NATIVE,10.00"
    boff_name="bufferoverflowfastfailk.lib"
    go_arch="arm64"
    wdk_pkg="${PKGS_DIR}/Microsoft.Windows.WDK.arm64"
  else
    target_triple="x86_64-pc-windows-msvc"
    arch_defs=("-D_AMD64_" "-DAMD64")
    nt_defs=("-DWINNT=1" "-D_WIN32_WINNT=0x0601" "-DNTDDI_VERSION=0x06010000")
    machine_flag="X64"
    subsys_flag="/SUBSYSTEM:NATIVE,6.01"
    boff_name="bufferoverflowk.lib"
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
  lib_boff="$(resolve_ci_file "${km_arch_dir}" "${boff_name}")"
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
      "${nt_defs[@]}" \
      -Wframe-larger-than=1024 \
      -Wno-nonportable-include-path -Wno-pragma-pack -Wno-microsoft-anon-tag \
      -imsvc "${wdk_km_inc}" \
      -imsvc "${wdk_shared_inc}" \
      -imsvc "${SDK_SHARED_INC}" \
      -imsvc "${wdk_crt_inc}" \
      "-Fo${obj}" -- "${src}" &
    compile_pids+=("$!")
  done

  # Select Go toolchain: use go-legacy-win7 for Windows x64 (Win7 SP1..Win11), system go for ARM64
  local go_bin="go"
  local go_env_goroot=""
  if [ "${SKIP_GO:-0}" != "1" ] && [ "${arch}" = "x64" ]; then
    if [ ! -x "${GO_WIN7_ROOT}/bin/go" ]; then
      echo "Error: Win7-compatible x64 Go toolchain not found at '${GO_WIN7_ROOT}/bin/go'." >&2
      echo "Install thongtech/go-legacy-win7 v1.27.5-1 into '${GO_WIN7_ROOT}' or set GO_WIN7_ROOT." >&2
      exit 1
    fi
    go_bin="${GO_WIN7_ROOT}/bin/go"
    go_env_goroot="${GO_WIN7_ROOT}"
  fi

  # Build Windows Go binaries concurrently while clang-cl compiles the C files!
  local go_pid=""
  if [ "${SKIP_GO:-0}" != "1" ]; then
    (
      cd "${ROOT_DIR}/cmd"
      if [ -n "${go_env_goroot}" ]; then
        GOROOT="${go_env_goroot}" GOTOOLCHAIN=local CGO_ENABLED=0 GOOS=windows GOARCH="${go_arch}" \
          "${go_bin}" build -trimpath -ldflags="-s -w" -o "${dist_dir}/" ./anertia-ctl ./anertia-svc
      else
        CGO_ENABLED=0 GOOS=windows GOARCH="${go_arch}" \
          "${go_bin}" build -trimpath -ldflags="-s -w" -o "${dist_dir}/" ./anertia-ctl ./anertia-svc
      fi
    ) &
    go_pid="$!"
  fi

  local pid
  for pid in "${compile_pids[@]}"; do
    wait "${pid}"
  done

  local unsigned_sys="${obj_dir}/anertia.unsigned.sys"
  local signed_sys="${dist_dir}/anertia.sys"

  echo "=== [${arch}] Linking ${signed_sys} (${subsys_flag} /INTEGRITYCHECK) ==="
  "${LLD_LINK}" \
    /nologo \
    /DRIVER \
    "${subsys_flag}" \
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

  echo "=== [${arch}] Auditing PE header, Win7 binary compatibility & ml_cache zero-FP ==="
  python3 - "${unsigned_sys}" "${arch}" <<'PY'
import struct, sys
path, arch = sys.argv[1], sys.argv[2]
data = open(path, 'rb').read()
pe_off = struct.unpack_from('<I', data, 0x3C)[0]
machine = struct.unpack_from('<H', data, pe_off + 4)[0]
opt_off = pe_off + 24
magic = struct.unpack_from('<H', data, opt_off)[0]
subsys_maj, subsys_min = struct.unpack_from('<HH', data, opt_off + 48)
subsys, dll_char = struct.unpack_from('<HH', data, opt_off + 68)
exp_machine = 0xAA64 if arch == 'arm64' else 0x8664
exp_ver = (10, 0) if arch == 'arm64' else (6, 1)
if machine != exp_machine or magic != 0x020B or subsys != 1 or (dll_char & 0x0080) == 0 or (subsys_maj, subsys_min) != exp_ver:
    raise SystemExit(f"[{arch}] Invalid kernel PE header on {path}: machine=0x{machine:04x} magic=0x{magic:04x} subsys={subsys} ver={subsys_maj}.{subsys_min} dllChar=0x{dll_char:04x}")
print(f"  [PASS] [{arch}] PE header verified: Machine=0x{machine:04X} Subsystem=NATIVE ({subsys_maj}.{subsys_min:02d}) FORCE_INTEGRITY=True")
PY
  if [ -n "${LLVM_OBJDUMP}" ]; then
    if [ "${arch}" = "x64" ]; then
      if "${LLVM_OBJDUMP}" -p "${unsigned_sys}" | grep -qE '\b(ExAllocatePool2|ExDefaultNonPagedPoolType)\b'; then
        echo "Error: [x64] Win7-incompatible kernel import found in ${unsigned_sys}!" >&2
        "${LLVM_OBJDUMP}" -p "${unsigned_sys}" | grep -E '\b(ExAllocatePool2|ExDefaultNonPagedPoolType)\b' >&2
        exit 1
      fi
      if "${LLVM_OBJDUMP}" -d "${unsigned_sys}" | grep -qE '\bint[[:space:]]+(\$0x29|0x29|29h)\b'; then
        echo "Error: [x64] Win7-incompatible int 0x29 (__fastfail) instruction found in ${unsigned_sys}!" >&2
        "${LLVM_OBJDUMP}" -d "${unsigned_sys}" | grep -E '\bint[[:space:]]+(\$0x29|0x29|29h)\b' | head -n 10 >&2
        exit 1
      fi
      if "${LLVM_OBJDUMP}" -d "${obj_dir}/ml_cache.obj" | grep -iqE '\b(xmm[0-9]+|ymm[0-9]+|zmm[0-9]+|mm[0-7]|st\([0-7]\)|fadd|fsub|fmul|fdiv|movss|movsd|movaps|movups|movdqa|movdqu)\b'; then
        echo "Error: [x64] Forbidden FP/SSE/AVX instruction found in ${obj_dir}/ml_cache.obj!" >&2
        exit 1
      fi
      echo "  [PASS] [x64] Win7 SP1 binary audit passed: 0 ExAllocatePool2, 0 int 0x29 (__fastfail), 0 FP/SSE/AVX in ml_cache.obj"
    else
      if "${LLVM_OBJDUMP}" -d "${obj_dir}/ml_cache.obj" | grep -iqE '^[[:space:]]*[0-9a-f]+:[[:space:]]+[0-9a-f]{8}[[:space:]]+(fadd|fsub|fmul|fdiv|fmov|fcmp|fcvt|scvtf|ucvtf|dup|movi|ld[1-4]|st[1-4])\b'; then
        echo "Error: [arm64] Forbidden FP/NEON instruction found in ${obj_dir}/ml_cache.obj!" >&2
        exit 1
      fi
      echo "  [PASS] [arm64] ml_cache.obj zero-FP/NEON audit passed"
    fi
  fi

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
    if [ "${arch}" = "x64" ]; then
      ensure_llvm_mingw_msvcrt
      (
        cd "${ROOT_DIR}/cmd"
        GOROOT="${go_env_goroot}" GOTOOLCHAIN=local CGO_ENABLED=1 GOOS=windows GOARCH="${go_arch}" \
          CC="${LLVM_MINGW_CC_WRAP}" \
          CXX="${LLVM_MINGW_CXX_WRAP}" \
          "${go_bin}" build -trimpath -ldflags="-H=windowsgui -s -w -extldflags=-Wl,--subsystem,windows" -o "${unsigned_setup}" ./anertia-gui
      )
    else
      local zig_target="aarch64-windows-gnu"
      (
        cd "${ROOT_DIR}/cmd"
        CGO_ENABLED=1 GOOS=windows GOARCH="${go_arch}" \
          CC="zig cc -target ${zig_target}" \
          CXX="zig c++ -target ${zig_target}" \
          "${go_bin}" build -trimpath -ldflags="-H=windowsgui -s -w -extldflags=-Wl,--subsystem,windows" -o "${unsigned_setup}" ./anertia-gui
      )
    fi
    clean_gui_payload

    "${OSSLSIGNCODE}" sign \
      -pkcs12 "${CERT_PFX}" \
      -pass "${PFX_PASS}" \
      -n "Anertia Zero-Inertia Kernel Engine Setup v1.2.2" \
      -h sha256 \
      -in "${unsigned_setup}" \
      -out "${signed_setup}" >/dev/null

    "${OSSLSIGNCODE}" verify \
      -CAfile "${CERT_PEM}" \
      -in "${signed_setup}" >/dev/null

    if [ "${arch}" = "x64" ] && [ -n "${LLVM_OBJDUMP}" ]; then
      local exe_check
      for exe_check in "${dist_dir}/anertia-ctl.exe" "${dist_dir}/anertia-svc.exe" "${signed_setup}"; do
        python3 - "${exe_check}" <<'PY'
import struct, sys
p = sys.argv[1]
d = open(p, 'rb').read()
pe = struct.unpack_from('<I', d, 0x3C)[0]
maj, mn = struct.unpack_from('<HH', d, pe + 24 + 48)
if maj > 6 or (maj == 6 and mn > 1):
    raise SystemExit(f"[x64] Win7-incompatible SubsystemVersion {maj}.{mn} on {p} (must be <= 6.01)")
PY
        if "${LLVM_OBJDUMP}" -p "${exe_check}" | grep -iqE 'DLL Name:[[:space:]]*(bcryptprimitives\.dll|api-ms-win-core-synch-l1-2-0\.dll|api-ms-win-crt-|ucrtbase\.dll|libstdc\+\+|libgcc|libwinpthread|libc\+\+\.dll|libunwind\.dll)'; then
          echo "Error: [x64] Win7-incompatible or non-Windows DLL import in ${exe_check}!" >&2
          "${LLVM_OBJDUMP}" -p "${exe_check}" | grep -i 'DLL Name:' >&2
          exit 1
        fi
      done
      echo "  [PASS] [x64] User-space Win7 import audit passed (SubsysVer <= 6.01; 0 UCRT / bcryptprimitives / synch / non-Windows runtime DLLs)"
    fi
  fi

  echo "=== [${arch}] Package ready: ${dist_dir} (Cert SHA1: ${CERT_THUMBPRINT}) ==="
  ls -lh "${dist_dir}"
}

for arch in "${TARGET_ARCHS[@]}"; do
  build_one_arch "${arch}"
done
